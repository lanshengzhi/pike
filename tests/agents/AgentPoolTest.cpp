#include "TestDsl.hpp"
#include "pike/agents/AgentPool.hpp"

namespace {

using namespace pike;
using namespace pike::test;
using namespace pike::test::sse;

frontend::SessionChannel::Options PoolRuntime() {
  frontend::SessionChannel::Options options{
      .spec =
          {
              .session_mode = session::SessionOpenSpec::Mode::kInMemory,
              .provider = "local",
              .model = "local/one",
              .no_tools = true,
              .no_mcp = true,
              .offline = true,
              .no_context_files = true,
              .system_prompt = "pool test",
              .no_skills = true,
              .no_prompt_templates = true,
              .no_themes = true,
          },
  };
  return options;
}

std::string PoolConfig(std::string_view base_url) {
  return R"({"providers":{"local":{"protocol":"anthropic_messages","base_url":")" +
         std::string{base_url} +
         R"(","models":[{"id":"one","context_window":200000},{"id":"two","context_window":200000}]}}})";
}

testing::HttpResponseScript TextResponse(std::string_view text) {
  return StreamBuilder{}
      .AnthropicMessageStart(11)
      .AnthropicText(0, text)
      .Event("content_block_stop", R"({"type":"content_block_stop","index":0})")
      .AnthropicMessageDelta("end_turn", 7)
      .AnthropicMessageStop()
      .Response();
}

}  // namespace

TEST_CASE("AgentPool: independent tasks return turns, usage, and text") {
  TempDir dir;
  EventLoop loop;
  std::size_t requests = 0;
  testing::LoopbackHttpServer server{loop, [&](std::string_view) {
                                       ++requests;
                                       return TextResponse("pool-ok");
                                     }};
  REQUIRE(server.ok());

  const std::string config = dir.Path() + "/config.json";
  REQUIRE(TryWriteFile(config, PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(), .max_concurrency = 2}};
  REQUIRE(pool.Submit({.id = "a", .prompt = "first"}).has_value());
  REQUIRE(pool.Submit({.id = "b", .prompt = "second"}).has_value());
  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  REQUIRE(drained->size() == 2U);
  for (const auto& result : *drained) {
    CHECK(result.status == agents::AgentStatus::kCompleted);
    CHECK(result.turns == 1U);
    CHECK(result.usage.input == 11);
    CHECK(result.usage.output == 7);
    CHECK(result.usage.total_tokens == 18);
    CHECK(result.text == "pool-ok");
    CHECK(result.error.empty());
  }
  CHECK(requests == 2U);
}

TEST_CASE("AgentPool: bounded concurrency limits simultaneous inference") {
  TempDir dir;
  EventLoop loop;
  std::size_t requests = 0;
  int in_flight = 0;
  int max_in_flight = 0;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view) {
        ++requests;
        ++in_flight;
        max_in_flight = std::max(max_in_flight, in_flight);
        (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{25},
                                      [&] { --in_flight; });
        auto response = TextResponse("bounded");
        response.chunk_delays_ms = {30};
        return response;
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(), .max_concurrency = 2}};
  for (int i = 0; i < 5; ++i) {
    REQUIRE(pool.Submit({.id = std::to_string(i), .prompt = "bounded"})
                .has_value());
  }
  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  CHECK(drained->size() == 5U);
  CHECK(requests == 5U);
  CHECK(max_in_flight == 2);
}

TEST_CASE(
    "AgentPool: failures are isolated and CancelAll aborts active tasks") {
  TempDir dir;
  EventLoop loop;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) -> testing::HttpResponseScript {
        if (request.find("fail-task") != std::string_view::npos) {
          return JsonResponse(
              R"({"type":"error","error":{"type":"api_error","message":"loopback failure"}})",
              500);
        }
        return {.hang = true};
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(), .max_concurrency = 2}};
  REQUIRE(pool.Submit({.id = "failure", .prompt = "fail-task"}).has_value());
  REQUIRE(pool.Submit({.id = "hold-a", .prompt = "hold-task"}).has_value());
  REQUIRE(pool.Submit({.id = "hold-b", .prompt = "hold-task"}).has_value());
  (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{50},
                                [&] { pool.CancelAll(); });

  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  REQUIRE(drained->size() == 3U);
  const auto failed =
      std::ranges::find(*drained, "failure", &agents::AgentResult::id);
  REQUIRE(failed != drained->end());
  CHECK(failed->status == agents::AgentStatus::kError);
  CHECK(failed->turns == 0U);
  CHECK_FALSE(failed->error.empty());
  for (const auto* id : {"hold-a", "hold-b"}) {
    const auto cancelled =
        std::ranges::find(*drained, id, &agents::AgentResult::id);
    REQUIRE(cancelled != drained->end());
    CHECK(cancelled->status == agents::AgentStatus::kAborted);
  }
}

TEST_CASE(
    "AgentPool: warm_prefix_cache gates siblings until leader finishes turn "
    "1") {
  TempDir dir;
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
        auto response = TextResponse("warmed");
        response.chunk_delays_ms = {30};
        return response;
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(),
                          .max_concurrency = 3,
                          .warm_prefix_cache = true,
                          .warm_timeout = std::chrono::seconds{5}}};
  REQUIRE(pool.Submit({.id = "t0", .prompt = "leader"}).has_value());
  REQUIRE(pool.Submit({.id = "t1", .prompt = "sibling-1"}).has_value());
  REQUIRE(pool.Submit({.id = "t2", .prompt = "sibling-2"}).has_value());
  REQUIRE(pool.Submit({.id = "t3", .prompt = "sibling-3"}).has_value());
  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  REQUIRE(drained->size() == 4U);
  CHECK(request_order.size() == 4U);
  CHECK(request_order.front() == "leader");
  CHECK(in_flight_during_first == 1);
  CHECK(max_in_flight_after_first >= 2);
  const auto stats = pool.Stats();
  CHECK(stats.warm_leaders_dispatched == 1U);
  CHECK(stats.warm_groups_completed == 1U);
  CHECK(stats.warm_timeouts == 0U);
}

TEST_CASE("AgentPool: warm_prefix_cache timeout fallback releases siblings") {
  TempDir dir;
  EventLoop loop;
  std::size_t requests = 0;
  testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> testing::HttpResponseScript {
        if (!req.starts_with("POST ")) return JsonResponse("{}", 404);
        ++requests;
        if (req.find("slow-leader") != std::string_view::npos) {
          auto response = TextResponse("slow-done");
          response.chunk_delays_ms = {120};
          return response;
        }
        return TextResponse("sibling-fast");
      }};
  REQUIRE(server.ok());
  REQUIRE(
      TryWriteFile(dir.Path() + "/config.json", PoolConfig(server.BaseUrl())));
  ScopedEnv config_dir{"PIKE_CONFIG_DIR", dir.Path()};
  ScopedEnv workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"0"}};

  agents::AgentPool pool{loop,
                         {.runtime = PoolRuntime(),
                          .max_concurrency = 2,
                          .warm_prefix_cache = true,
                          .warm_timeout = std::chrono::milliseconds{30}}};
  REQUIRE(pool.Submit({.id = "leader", .prompt = "slow-leader"}).has_value());
  REQUIRE(pool.Submit({.id = "sib", .prompt = "sibling"}).has_value());
  auto drained = pool.Drain();
  REQUIRE(drained.has_value());
  REQUIRE(drained->size() == 2U);
  CHECK(requests == 2U);
  const auto stats = pool.Stats();
  CHECK(stats.warm_leaders_dispatched == 1U);
  CHECK(stats.warm_timeouts == 1U);
}
