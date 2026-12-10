#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

}  // namespace

TEST_CASE("Agents mode E2E: JSONL tasks produce one result per task") {
  IsolatedCliEnv cli;
  EventLoop loop;
  testing::LoopbackHttpServer server{
      loop, [](std::string_view) {
        return StreamBuilder{}
            .AnthropicMessageStart(13)
            .AnthropicText(0, "cli-pool-ok")
            .Event("content_block_stop",
                   R"({"type":"content_block_stop","index":0})")
            .AnthropicMessageDelta("end_turn", 5)
            .AnthropicMessageStop()
            .Response();
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() +
      R"(","models":[{"id":"one","context_window":200000}]}}})");

  const auto run =
      RunPikeOnLoop(loop,
                    {"--mode", "agents", "--max-concurrency", "2", "--provider",
                     "local", "--model", "local/one", "--offline", "--no-mcp",
                     "--no-tools", "--no-context-files", "--no-skills",
                     "--no-prompt-templates", "--no-themes"},
                    cli.Env(), cli.Root(),
                    "{\"id\":\"a\",\"prompt\":\"first\"}\n"
                    "{\"id\":\"b\",\"prompt\":\"second\",\"cwd\":\"" +
                        cli.Root() + "\",\"model\":\"local/one\"}\n");
  CHECK(run.exit_code == 0);
  CHECK(run.stderr_text.empty());
  const auto events = ParseJsonLines(run.stdout_text);
  REQUIRE(events.size() == 2U);
  for (const auto* id : {"a", "b"}) {
    const auto result = std::ranges::find(events, id, [](const auto& event) {
      return event.GetString("id").value_or("");
    });
    REQUIRE(result != events.end());
    CHECK(result->GetString("type") == "agent_result");
    CHECK(result->GetString("status") == "completed");
    CHECK(result->GetInt64("turns") == 1);
    CHECK(result->GetString("text") == "cli-pool-ok");
    const auto& usage = RequireField(*result, "usage");
    CHECK(usage.GetInt64("input") == 13);
    CHECK(usage.GetInt64("output") == 5);
    CHECK(usage.GetInt64("total_tokens") == 18);
  }
}
