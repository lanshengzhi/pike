// What an MCP server's question to the operator does to the requests around it.
#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;
using pike::testing::FakeMcpHttpServer;

constexpr auto kRequestTimeout = 400ms;

// One server whose questions wait until the test answers them.
struct AskingServer {
  ToolHarness h;
  FakeMcpHttpServer http{h.loop, {.elicitation_tools = true}};
  std::vector<McpElicitationCallback> questions{};
  int withdrawn{0};
  std::map<std::string, ToolOutcome> outcomes{};
  std::optional<McpHost> host{};  // Last: stopping it withdraws questions.

  explicit AskingServer(bool over_http) {
    McpServerDefinition def = over_http
                                  ? MakeHttpMcpServer("srv", http.McpUrl())
                                  : MakeFakeStdioMcpServer("srv", "questions");
    def.stdio.request_timeout = kRequestTimeout;
    def.http.request_timeout = kRequestTimeout;
    auto started = RunOpSync<Result<McpHost>>(
        h.loop,
        [&](auto done) {
          return McpHost::Start(
              h.loop, h.pipeline, McpConfig{.servers = {def}}, std::move(done),
              {.on_elicitation = [this](McpElicitationRequest,
                                        McpElicitationCallback cb) -> AsyncOp {
                const std::size_t at = questions.size();
                questions.push_back(std::move(cb));
                return {.op = 1, .cancel = [this, at]() {
                          ++withdrawn;
                          questions[at] = {};
                        }};
              }});
        },
        10s, Fail(ErrorCode::kTimeout, "McpHost::Start timed out"));
    REQUIRE(started.has_value());
    host.emplace(std::move(*started));
  }

  void Call(const std::string& tool) {
    const std::vector<ToolCallRequest> calls = {
        {.id = tool, .name = "mcp__srv__" + tool, .arguments = "{}"}};
    (void)h.pipeline.StartBatch(calls, [this, tool](auto results) {
      outcomes[tool] = std::move(results.at(0));
    });
  }
  bool Wait(std::move_only_function<bool()> done,
            std::chrono::milliseconds limit = 5s) {
    return PumpUntil(h.loop, [&]() { return done(); }, limit);
  }
  bool WaitForQuestion() {
    return Wait([this]() { return !questions.empty(); });
  }
  // Longer than any request may take.
  void ThinkSlowly() {
    (void)Wait([]() { return false; }, kRequestTimeout * 3);
  }
  void Answer() {
    REQUIRE(questions.back());
    std::exchange(questions.back(), {})(
        McpElicitationResponse{.action = McpElicitationAction::kDecline});
  }
};

}  // namespace

TEST_CASE(
    "MCP elicitation: a request does not time out while the operator thinks") {
  bool over_http = false;
  SUBCASE("stdio") {}
  SUBCASE("HTTP") { over_http = true; }
  AskingServer s{over_http};
  s.Call(over_http ? "protected_action" : "ask");
  REQUIRE(s.WaitForQuestion());
  s.ThinkSlowly();
  CHECK(s.outcomes.empty());
  CHECK(s.withdrawn == 0);
  s.Answer();
  REQUIRE(s.Wait([&]() { return !s.outcomes.empty(); }));
  CHECK(s.outcomes.begin()->second.success);
  CheckHas(s.outcomes.begin()->second.content, "decline");
}

TEST_CASE(
    "MCP elicitation: after the answer the request has its full time again") {
  bool over_http = false;
  SUBCASE("stdio") {}
  SUBCASE("HTTP") { over_http = true; }
  AskingServer s{over_http};
  s.Call("ask_then_hang");
  REQUIRE(s.WaitForQuestion());
  s.ThinkSlowly();
  REQUIRE(s.outcomes.empty());
  s.Answer();
  (void)s.Wait([]() { return false; }, kRequestTimeout / 2);
  CHECK(s.outcomes.empty());
  REQUIRE(s.Wait([&]() { return !s.outcomes.empty(); }));
  CHECK(s.outcomes["ask_then_hang"].error.code == ErrorCode::kTimeout);
}

TEST_CASE(
    "MCP elicitation: a server's other requests wait for the answer too") {
  AskingServer s{false};
  s.Call("ask");
  REQUIRE(s.WaitForQuestion());
  s.Call("hang");
  s.ThinkSlowly();
  CHECK(s.outcomes.empty());
  s.Answer();
  REQUIRE(s.Wait([&]() { return s.outcomes.size() == 2U; }));
  CHECK(s.outcomes["ask"].success);
  CHECK(s.outcomes["hang"].error.code == ErrorCode::kTimeout);
}

TEST_CASE("MCP elicitation: the server can take its question back") {
  SUBCASE("stdio") {
    AskingServer s{false};
    s.Call("ask_and_withdraw");
    REQUIRE(s.Wait([&]() { return !s.outcomes.empty(); }));
    CHECK(s.outcomes["ask_and_withdraw"].content == "withdrawn");
    CHECK(s.questions.size() == 1U);
    CHECK(s.withdrawn == 1);
  }
  SUBCASE("HTTP, once the operator is asked") {
    AskingServer s{true};
    s.Call("protected_action");
    REQUIRE(s.WaitForQuestion());
    REQUIRE(s.http.WithdrawQuestion());
    // Long before the request itself times out.
    CHECK(s.Wait([&]() { return s.withdrawn == 1; }, kRequestTimeout / 2));
    CHECK(s.outcomes.empty());
    // Nobody is asked any more, so the request is on the clock again.
    REQUIRE(s.Wait([&]() { return !s.outcomes.empty(); }));
    CHECK(s.outcomes["protected_action"].error.code == ErrorCode::kTimeout);
  }
  SUBCASE("HTTP, before the operator is asked") {
    AskingServer s{true};
    s.Call("ask_and_withdraw");
    REQUIRE(s.Wait([&]() { return !s.outcomes.empty(); }));
    CHECK(s.questions.empty());
  }
}

TEST_CASE(
    "MCP elicitation: URL mode is refused, because only forms are advertised") {
  bool over_http = false;
  SUBCASE("stdio") {}
  SUBCASE("HTTP") { over_http = true; }
  AskingServer s{over_http};
  s.Call("ask_by_url");
  REQUIRE(
      s.Wait([&]() { return !s.outcomes.empty() || !s.questions.empty(); }));
  CHECK(s.questions.empty());
  CheckHas(s.outcomes["ask_by_url"].content, "-32602");
}
