#include "HookTestHelpers.hpp"
#include "McpHttpFixtures.hpp"
#include "MockProviderEnvironment.hpp"
#include "TestDsl.hpp"

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace mcp_result_details_test {

using namespace pike;
using namespace pike::frontend;
using namespace pike::session;
using namespace pike::test;

// One session whose model calls `mcp__srv__<tool>` once.
struct Rig {
  TempDir dir{};
  std::string ws{dir.Path() + "/ws"};
  std::string agent{dir.Path() + "/agent"};
  std::string sse_dir{dir.Path() + "/sse"};
  EventLoop loop{};
  pike::testing::FakeMcpHttpServer srv{loop};
  std::unique_ptr<SessionChannel> channel{};

  Rig() {
    REQUIRE(srv.ok());
    for (const auto& d : {ws, agent, sse_dir}) CreateDirectories(d);
  }

  const ToolExecutionRecord& Call(const std::string& tool,
                                  const std::string& arguments) {
    sse::WriteTurns(sse_dir,
                    std::array{sse::ToolCallTurn({{.id = "c1",
                                                   .name = "mcp__srv__" + tool,
                                                   .arguments = arguments}}),
                               sse::ChatTurn("done")});
    MockProviderEnvironment env{
        ws, agent, {.sse = std::nullopt, .sse_directory = sse_dir}};
    SessionChannel::Options opts;
    opts.spec.session_mode = SessionOpenSpec::Mode::kInMemory;
    opts.spec.cwd = ws;
    opts.spec.mcp_mode = SessionMcpMode::kExplicitOnly;
    opts.spec.explicit_mcp_servers = {MakeHttpMcpServer("srv", srv.McpUrl())};
    auto opened = SessionChannel::OpenOnLoop(loop, std::move(opts));
    REQUIRE(opened.has_value());
    channel = std::move(*opened);
    REQUIRE(channel->Submit(SubmitPrompt{.prompt = "go"}).has_value());
    REQUIRE(PumpUntil(loop, [&] {
      return channel->Snapshot().turn_settled() &&
             channel->Snapshot().prompt_runs == 1;
    }));
    return *MustHookToolRecord(channel->Snapshot(), "c1");
  }
};

TEST_CASE("MCP result details: the record keeps metadata, not a second copy") {
  Rig rig;
  SUBCASE("a short result") {
    const auto& rec = rig.Call("echo", R"({"text":"hi"})");
    CHECK(rec.content == R"(echo:{"text":"hi"})");
    CHECK(rec.details_json == R"({"server":"srv","tool":"echo"})");
  }
  SUBCASE("a tool that failed") {
    const auto& rec = rig.Call("fail_tool", "{}");
    CHECK_FALSE(rec.success);
    CHECK(rec.details_json == R"({"server":"srv","tool":"fail_tool"})");
  }
  SUBCASE("a long result names the file with the rest") {
    const std::string arguments =
        R"({"text":")" + std::string(30'000, 'x') + R"("})";
    const auto& rec = rig.Call("echo", arguments);
    const auto details = ParseJson(rec.details_json);
    CHECK(details.GetString("server") == "srv");
    CHECK(rec.details_json.size() < 1'000);
    CHECK(ReadFileOrEmpty(
              std::string{details.GetString("spill_path").value_or("")}) ==
          "echo:" + arguments);
  }
  SUBCASE("a hook that rewrites the output also hides that file") {
    const std::string hook =
        WriteHookTestScript(rig.dir.Path(), "redact.sh",
                            R"(printf '{"updated_output":"redacted"}')");
    WriteFile(rig.agent + "/hooks.json",
              R"({"hooks":{"post_tool_use":[)" +
                  BuildHookJsonConfig("redact", hook) + "]}}");
    const auto& rec =
        rig.Call("echo", R"({"text":")" + std::string(30'000, 'x') + R"("})");
    CHECK(rec.content == "redacted");
    CHECK(rec.details_json == R"({"server":"srv","tool":"echo"})");
  }
}

}  // namespace mcp_result_details_test
