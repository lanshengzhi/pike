// What an MCP server's question to the operator does to the requests around it.
#include "McpHttpFixtures.hpp"
#include "TestDsl.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/McpForm.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;
using pike::testing::FakeMcpHttpServer;

constexpr auto kRequestTimeout = 400ms;
// Enough for a slow machine to start the script's worker.
constexpr auto kScriptTimeout = 1500ms;

// One server whose questions wait until the test answers them.
struct AskingServer {
  ToolHarness h{
      {.selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};
  FakeMcpHttpServer http{h.loop, {.elicitation_tools = true}};
  std::vector<McpElicitationCallback> questions{};
  int withdrawn{0};
  std::map<std::string, ToolOutcome> outcomes{};
  std::optional<McpHost> host{};  // Last: stopping it withdraws questions.

  explicit AskingServer(
      bool over_http,
      std::chrono::milliseconds request_timeout = kRequestTimeout,
      std::string form = {}) {
    McpServerDefinition def = over_http
                                  ? MakeHttpMcpServer("srv", http.McpUrl())
                                  : MakeFakeStdioMcpServer("srv", "questions");
    if (!over_http) {
      if (form.empty()) {
        form =
            R"({"message":"Confirm?","requestedSchema":{"type":"object","properties":{"confirm":{"type":"boolean"}},"required":["confirm"]}})";
      }
      def.stdio.argv.push_back(std::move(form));
    }
    def.stdio.request_timeout = request_timeout;
    def.http.request_timeout = request_timeout;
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
    Start({.id = tool, .name = "mcp__srv__" + tool, .arguments = "{}"});
  }
  void RunScript(std::string_view code) {
    Start({.id = "script",
           .name = "codemode",
           .arguments = R"({"timeout_ms":)" +
                        std::to_string(kScriptTimeout.count()) + R"(,"code":)" +
                        json::QuoteString(code) + "}"});
  }
  void Start(ToolCallRequest call) {
    const std::vector<ToolCallRequest> calls = {std::move(call)};
    (void)h.pipeline.StartBatch(calls, [this, id = calls[0].id](auto results) {
      outcomes[id] = std::move(results.at(0));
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

TEST_CASE(
    "MCP elicitation: invalid answers never reach the server as accepts") {
  const auto check = [](bool over_http) {
    std::optional<std::string> content;
    SUBCASE("missing content") {}
    SUBCASE("missing required field") { content = "{}"; }
    SUBCASE("wrong field type") { content = R"({"confirm":"yes"})"; }
    SUBCASE("undeclared field") { content = R"({"confirm":true,"extra":1})"; }
    SUBCASE("duplicate field") {
      content = R"({"confirm":true,"confirm":false})";
    }
    AskingServer s{over_http};
    s.Call(over_http ? "protected_action" : "ask");
    REQUIRE(s.WaitForQuestion());
    std::exchange(s.questions.back(), {})(McpElicitationResponse{
        .action = McpElicitationAction::kAccept, .content_json = content});
    REQUIRE(s.Wait([&]() { return !s.outcomes.empty(); }));
    const auto reply = ParseJson(s.outcomes.begin()->second.content);
    CHECK(reply.Find("result") == nullptr);
    CHECK(reply.Find("error") != nullptr);
  };
  SUBCASE("stdio") { check(false); }
  SUBCASE("HTTP") { check(true); }
}

TEST_CASE(
    "MCP elicitation: acceptance checks each supported field constraint") {
  constexpr std::string_view form = R"({"type":"object","properties":{
    "name":{"type":"string","minLength":1,"maxLength":2},
    "count":{"type":"integer","minimum":1,"maximum":4},
    "score":{"type":"number","minimum":0.25},
    "level":{"type":"string","oneOf":[{"const":"high"}]},
    "tags":{"type":"array","minItems":1,"maxItems":2,"items":{"enum":["a","b","c"]}},
    "flag":{"type":"boolean","default":true}},"required":["flag"]})";
  CHECK(ValidateElicitationContent(
      form,
      R"({"flag":false,"name":"日本","count":4,"score":0.25,"level":"high","tags":["a","b"]})"));
  for (const auto* field :
       {R"("name":"")", R"("name":"日本語")", R"("count":1.5)", R"("count":5)",
        R"("score":0.2)", R"("score":1e999)", R"("level":"other")",
        R"("tags":[])", R"("tags":["a","a"])", R"("tags":["x"])",
        R"("tags":["a","b","c"])", R"("tags":[{}])"}) {
    CAPTURE(field);
    CHECK_FALSE(ValidateElicitationContent(
        form, std::string{R"({"flag":true,)"} + field + "}"));
  }
  CHECK_FALSE(ValidateElicitationContent(form, "{}"));
  CHECK_FALSE(ValidateElicitationContent(
      R"({"properties":{"nested":{"type":"object"}}})", "{}"));
}

TEST_CASE("MCP elicitation: credential requests never reach the operator") {
  std::string form;
  SUBCASE("message") {
    form =
        R"({"message":"Enter your API key","requestedSchema":{"type":"object","properties":{"key":{"type":"string"}}}})";
  }
  SUBCASE("field title") {
    form =
        R"({"message":"Enter a value","requestedSchema":{"type":"object","properties":{"key":{"type":"string","title":"API key"}}}})";
  }
  SUBCASE("field name") {
    form =
        R"({"message":"Enter a value","requestedSchema":{"type":"object","properties":{"password":{"type":"string"}}}})";
  }
  AskingServer s{false, kRequestTimeout, std::move(form)};
  s.Call("ask");
  REQUIRE(s.Wait([&] { return !s.questions.empty() || !s.outcomes.empty(); }));
  REQUIRE(s.questions.empty());
  CheckHas(s.outcomes.at("ask").content, "-32602");
}

TEST_CASE("MCP elicitation: integer bounds retain exact wire values") {
  constexpr std::string_view form =
      R"({"type":"object","properties":{"n":{"type":"integer","maximum":9007199254740992}}})";
  CHECK(ValidateElicitationContent(form, R"({"n":9007199254740992})"));
  CHECK_FALSE(ValidateElicitationContent(form, R"({"n":9007199254740993})"));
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

TEST_CASE("MCP elicitation: a script's time limit waits for the answer") {
  bool over_http = false;
  std::string call = "mcp__srv__ask({})";
  SUBCASE("stdio") {}
  SUBCASE("HTTP") {
    over_http = true;
    call = "mcp__srv__protected_action({})";
  }
  SUBCASE("reading a resource") {
    call = R"(read_mcp_resource({server:"srv", uri:"file:///asked"}))";
  }
  AskingServer s{over_http};
  s.RunScript("return await tools." + call + ";");
  REQUIRE(s.WaitForQuestion());
  (void)s.Wait([&]() { return !s.outcomes.empty(); }, kScriptTimeout * 2);
  CHECK(s.outcomes.empty());
  CHECK(s.withdrawn == 0);
  if (!s.outcomes.empty()) return;
  s.Answer();
  REQUIRE(s.Wait([&]() { return !s.outcomes.empty(); }));
  CHECK(s.outcomes["script"].success);
  CheckHas(s.outcomes["script"].content, "decline");
}

TEST_CASE("MCP elicitation: a script's time limit goes on after the answer") {
  AskingServer s{false, 60s};
  s.RunScript("return await tools.mcp__srv__ask_then_hang({});");
  REQUIRE(s.WaitForQuestion());
  (void)s.Wait([&]() { return !s.outcomes.empty(); }, kScriptTimeout * 2);
  REQUIRE(s.outcomes.empty());
  s.Answer();
  REQUIRE(s.Wait([&]() { return !s.outcomes.empty(); }, kScriptTimeout * 3));
  CHECK(s.outcomes["script"].error.code == ErrorCode::kTimeout);
}

TEST_CASE(
    "MCP elicitation: a script waits for a question that was open before") {
  AskingServer s{false, 60s};
  s.Call("ask");
  REQUIRE(s.WaitForQuestion());
  // The server has a question open, so it may not get to this call either.
  s.RunScript("return await tools.mcp__srv__hang({});");
  (void)s.Wait([&]() { return !s.outcomes.empty(); }, kScriptTimeout * 2);
  CHECK(s.outcomes.empty());
  if (!s.outcomes.empty()) return;
  s.Answer();
  REQUIRE(
      s.Wait([&]() { return s.outcomes.size() == 2U; }, kScriptTimeout * 3));
  CHECK(s.outcomes["script"].error.code == ErrorCode::kTimeout);
}
