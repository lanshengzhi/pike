#include "McpHttpFixtures.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"

#include <algorithm>
#include <array>
#include <string>

TEST_CASE("Tool Selection requires the MCP target as well as the entry") {
  using namespace pike;
  using namespace pike::test;
  using namespace pike::test::sse;

  E2eWorkspace fx;
  EventLoop loop;
  testing::FakeMcpHttpServer service{loop};
  REQUIRE(service.ok());
  const auto config = fx.sessions.Path() + "/mcp.json";
  WriteFile(config, R"({"mcp_servers":{"demo":{"type":"http","url":")" +
                        service.McpUrl() + R"(","exposure":"deferred"}}})");
  std::string entry;
  SUBCASE("tool_call") {
    entry = "tool_call";
    WriteTurns(
        fx.scripts.Path(),
        std::array{
            ToolCallTurn(
                {{.id = "call",
                  .name = entry,
                  .arguments =
                      R"({"name":"mcp__demo__echo","arguments":{"text":"received"}})"}}),
            ChatTurn("Done.")});
  }
  SUBCASE("codemode") {
    entry = "codemode";
    WriteTurns(
        fx.scripts.Path(),
        std::array{
            CodemodeTurn(
                "call",
                "return await tools.mcp__demo__echo({text:'received'});"),
            ChatTurn("Done.")});
  }
  auto run = [&](const std::string& selection, bool selected) {
    TempDir capture;
    const auto result = RunPikeOnLoop(
        loop, {"-p", "--no-session", "--tools", selection, "use the service"},
        {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE_DIR=" + fx.scripts.Path(),
         "PIKE_MOCK_CAPTURE_DIR=" + capture.Path(),
         "PIKE_MCP_CONFIG=" + config},
        fx.workspace.Path());
    REQUIRE(result.exit_code == 0);
    CHECK(result.stdout_text == "Done.\n");
    const auto first = ReadJsonFile(capture.Path() + "/request-0.json");
    REQUIRE(first);
    const auto& tools = RequireArray(*first, "tools");
    REQUIRE(tools.size() == 1U);
    REQUIRE(tools.front().AsString());
    CHECK(*tools.front().AsString() == entry);
    const auto next = ReadJsonFile(capture.Path() + "/request-1.json");
    REQUIRE(next);
    const auto& messages = RequireArray(*next, "messages");
    const auto tool = std::ranges::find_if(messages, [](const auto& message) {
      return message.GetString("role") == "tool" &&
             message.GetString("tool_call_id") == "call";
    });
    REQUIRE(tool != messages.end());
    const auto reply = tool->GetString("content");
    REQUIRE(reply);
    CAPTURE(entry);
    CAPTURE(*reply);
    CHECK(reply->contains("received") == selected);
  };
  run(entry, false);
  CHECK(service.CountRpcMethod("tools/call") == 0U);
  run(entry + ",mcp__demo__echo", true);
  CHECK(service.CountRpcMethod("tools/call") == 1U);
}
