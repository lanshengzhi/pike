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

TEST_CASE(
    "Agents mode E2E: --warm-cache gates siblings until leader finishes turn "
    "1") {
  IsolatedCliEnv cli;
  EventLoop loop;
  std::vector<std::string> request_order;
  int in_flight = 0;
  int in_flight_during_first = 0;
  int max_in_flight_after_first = 0;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        ++in_flight;
        const bool is_first = request_order.empty();
        if (is_first) {
          in_flight_during_first = in_flight;
        } else {
          max_in_flight_after_first =
              std::max(max_in_flight_after_first, in_flight);
        }
        request_order.emplace_back(req.find("leader") != std::string_view::npos
                                       ? "leader"
                                       : "sibling");
        (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{25},
                                      [&] { --in_flight; });
        auto response = StreamBuilder{}
                            .AnthropicMessageStart(11)
                            .AnthropicText(0, "warm-ok")
                            .Event("content_block_stop",
                                   R"({"type":"content_block_stop","index":0})")
                            .AnthropicMessageDelta("end_turn", 5)
                            .AnthropicMessageStop()
                            .Response();
        response.chunk_delays_ms = {30};
        return response;
      }};
  REQUIRE(server.ok());
  cli.WriteConfig(
      R"({"providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
      server.BaseUrl() +
      R"(","models":[{"id":"one","context_window":200000}]}}})");

  const auto run = RunPikeOnLoop(
      loop,
      {"--mode", "agents", "--warm-cache", "--max-concurrency", "3",
       "--provider", "local", "--model", "local/one", "--offline", "--no-mcp",
       "--no-tools", "--no-context-files", "--no-skills",
       "--no-prompt-templates", "--no-themes"},
      cli.Env(), cli.Root(),
      "{\"id\":\"t0\",\"prompt\":\"leader\"}\n"
      "{\"id\":\"t1\",\"prompt\":\"sibling-1\"}\n"
      "{\"id\":\"t2\",\"prompt\":\"sibling-2\"}\n"
      "{\"id\":\"t3\",\"prompt\":\"sibling-3\"}\n");
  CHECK(run.exit_code == 0);
  CHECK(run.stderr_text.empty());
  const auto events = ParseJsonLines(run.stdout_text);
  REQUIRE(events.size() == 4U);
  for (const auto& event : events) {
    CHECK(event.GetString("status") == "completed");
    CHECK(event.GetString("text") == "warm-ok");
  }
  REQUIRE(request_order.size() == 4U);
  CHECK(request_order.front() == "leader");
  CHECK(in_flight_during_first == 1);
  CHECK(max_in_flight_after_first >= 2);
}
