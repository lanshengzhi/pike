#include "TestDsl.hpp"
#include "pike/session/CacheWarmer.hpp"
#include "pike/session/SessionCoordinator.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

namespace {

using namespace pike::session;
using namespace std::chrono_literals;

using Clock = CacheWarmerController::Clock;
using TimePoint = CacheWarmerController::TimePoint;
using namespace pike;
using namespace pike::ai;
using namespace pike::test;
using namespace pike::testing;
using namespace pike::tools;

CacheWarmingConfig EnabledConfig() {
  CacheWarmingConfig cfg;
  cfg.enabled = true;
  return cfg;
}

void WaitLoopMs(EventLoop& loop, std::chrono::milliseconds delay) {
  const OpId done = loop.CreateOp();
  ScopedLoopTimer timer{loop};
  timer.ScheduleAfter(delay, [&]() { loop.Complete(done); });
  REQUIRE(loop.RunUntil(done, EventLoop::Now() + delay + 2s).has_value());
}

}  // namespace

TEST_CASE("CacheWarmer: default config is opt-in disabled with safe bounds") {
  const CacheWarmingConfig cfg{};
  CHECK_FALSE(cfg.enabled);
  CHECK(cfg.cache_ttl == 5min);
  CHECK(cfg.lead_time == 30s);
  CHECK(cfg.max_idle_age == 15min);
  CHECK(cfg.max_refreshes_per_idle == 3);
  CHECK(cfg.min_expected_savings_ratio == doctest::Approx(0.15));
  CHECK(cfg.min_prompt_tokens == 4096);
}

TEST_CASE("CacheWarmer: stop conditions return kStop") {
  const CacheWarmingConfig cfg = EnabledConfig();

  SUBCASE("disabled config always returns kStop") {
    const CacheWarmingConfig disabled{};
    const CacheWarmingInput input{
        .prompt_tokens = 32'000,
        .idle_elapsed_ms = 0ms,
        .refreshes_already_sent = 0,
        .cache_read_price_per_m = 0.30,
        .cache_write_price_per_m = 3.75,
        .uncached_input_price_per_m = 3.00,
    };
    const auto decision = EvaluateCacheWarming(input, disabled);
    CHECK(decision.action == CacheWarmingAction::kStop);
    CHECK(decision.reason == "disabled");
  }

  SUBCASE("prompt smaller than min_prompt_tokens returns kStop") {
    const CacheWarmingInput input{
        .prompt_tokens = 4095,
        .idle_elapsed_ms = 30s,
        .refreshes_already_sent = 0,
        .cache_read_price_per_m = 0.30,
        .cache_write_price_per_m = 3.75,
        .uncached_input_price_per_m = 3.00,
    };
    const auto decision = EvaluateCacheWarming(input, cfg);
    CHECK(decision.action == CacheWarmingAction::kStop);
    CHECK(decision.reason == "prompt_below_min_tokens");
  }

  SUBCASE("idle elapsed at or past max_idle_age returns kStop") {
    for (const auto elapsed : {15min, 20min}) {
      const CacheWarmingInput input{
          .prompt_tokens = 20'000,
          .idle_elapsed_ms = elapsed,
          .refreshes_already_sent = 0,
          .cache_read_price_per_m = 0.30,
          .cache_write_price_per_m = 3.75,
          .uncached_input_price_per_m = 3.00,
      };
      const auto decision = EvaluateCacheWarming(input, cfg);
      CHECK(decision.action == CacheWarmingAction::kStop);
      CHECK(decision.reason == "idle_age_exceeded");
    }
  }

  SUBCASE(
      "refreshes_already_sent at or past max_refreshes_per_idle returns "
      "kStop") {
    for (const std::uint32_t sent : {3U, 4U}) {
      const CacheWarmingInput input{
          .prompt_tokens = 20'000,
          .idle_elapsed_ms = 4min,
          .refreshes_already_sent = sent,
          .cache_read_price_per_m = 0.30,
          .cache_write_price_per_m = 3.75,
          .uncached_input_price_per_m = 3.00,
      };
      const auto decision = EvaluateCacheWarming(input, cfg);
      CHECK(decision.action == CacheWarmingAction::kStop);
      CHECK(decision.reason == "max_refreshes_reached");
    }
  }

  SUBCASE("non-positive max_idle_age returns kStop without division by zero") {
    auto zero_idle_cfg = cfg;
    zero_idle_cfg.max_idle_age = 0ms;
    const CacheWarmingInput input{
        .prompt_tokens = 20'000,
        .idle_elapsed_ms = 0ms,
    };
    const auto decision = EvaluateCacheWarming(input, zero_idle_cfg);
    CHECK(decision.action == CacheWarmingAction::kStop);
    CHECK(decision.continuation_probability == doctest::Approx(0.0));
  }
}

TEST_CASE(
    "CacheWarmer: large prompt shortly after turn warms with positive net "
    "savings") {
  const CacheWarmingConfig cfg = EnabledConfig();

  SUBCASE("explicit model pricing") {
    const CacheWarmingInput input{
        .prompt_tokens = 100'000,
        .idle_elapsed_ms = 4min + 30s,
        .refreshes_already_sent = 0,
        .cache_read_price_per_m = 0.30,
        .cache_write_price_per_m = 3.75,
        .uncached_input_price_per_m = 3.00,
    };
    const auto d = EvaluateCacheWarming(input, cfg);
    CHECK(d.action == CacheWarmingAction::kWarm);
    CHECK(d.warm_cost == doctest::Approx(0.03));
    CHECK(d.miss_cost == doctest::Approx(0.345));
    CHECK(d.continuation_probability == doctest::Approx(std::exp(-0.9)));
    CHECK(d.expected_net_savings ==
          doctest::Approx(d.miss_cost * d.continuation_probability -
                          d.warm_cost));
    CHECK(d.expected_net_savings >
          d.warm_cost * cfg.min_expected_savings_ratio);
  }

  SUBCASE("unknown pricing defaults to standard 10x read-vs-write ratio") {
    const CacheWarmingInput input{
        .prompt_tokens = 4096,
        .idle_elapsed_ms = 1min,
        .refreshes_already_sent = 0,
    };
    const auto d = EvaluateCacheWarming(input, cfg);
    CHECK(d.action == CacheWarmingAction::kWarm);
    CHECK(d.warm_cost > 0.0);
    // Avoided miss penalty is (10x - 1x) = 9x the warm read cost.
    CHECK(d.miss_cost == doctest::Approx(d.warm_cost * 9.0));
    CHECK(d.expected_net_savings >
          d.warm_cost * cfg.min_expected_savings_ratio);
  }

  SUBCASE("partial pricing infers missing side via 10x ratio") {
    const CacheWarmingInput only_read{
        .prompt_tokens = 50'000,
        .idle_elapsed_ms = 1min,
        .cache_read_price_per_m = 0.50,
    };
    const auto d_read = EvaluateCacheWarming(only_read, cfg);
    CHECK(d_read.action == CacheWarmingAction::kWarm);
    CHECK(d_read.warm_cost == doctest::Approx(0.025));
    CHECK(d_read.miss_cost == doctest::Approx(0.225));

    const CacheWarmingInput only_uncached{
        .prompt_tokens = 50'000,
        .idle_elapsed_ms = 1min,
        .uncached_input_price_per_m = 5.00,
    };
    const auto d_uncached = EvaluateCacheWarming(only_uncached, cfg);
    CHECK(d_uncached.action == CacheWarmingAction::kWarm);
    CHECK(d_uncached.warm_cost == doctest::Approx(0.025));
    CHECK(d_uncached.miss_cost == doctest::Approx(0.225));
  }

  SUBCASE("zero cache discount never warms") {
    const CacheWarmingInput no_discount{
        .prompt_tokens = 100'000,
        .idle_elapsed_ms = 0ms,
        .cache_read_price_per_m = 3.00,
        .cache_write_price_per_m = 3.00,
        .uncached_input_price_per_m = 3.00,
    };
    const auto d = EvaluateCacheWarming(no_discount, cfg);
    CHECK(d.action == CacheWarmingAction::kSkip);
    CHECK(d.miss_cost == doctest::Approx(0.0));
    CHECK(d.expected_net_savings == doctest::Approx(-d.warm_cost));
  }
}

TEST_CASE(
    "CacheWarmer: idle decay smoothly transitions kWarm -> kSkip -> kStop") {
  const CacheWarmingConfig cfg = EnabledConfig();

  auto eval_at = [&](std::chrono::milliseconds elapsed) {
    return EvaluateCacheWarming(
        CacheWarmingInput{
            .prompt_tokens = 50'000,
            .idle_elapsed_ms = elapsed,
            .refreshes_already_sent = 0,
        },
        cfg);
  };

  const auto d0 = eval_at(0ms);
  const auto d_early = eval_at(4min + 30s);
  const auto d_mid = eval_at(9min);
  const auto d_late = eval_at(13min + 30s);
  const auto d_end = eval_at(15min);

  CHECK(d0.continuation_probability == doctest::Approx(1.0));
  CHECK(d0.continuation_probability > d_early.continuation_probability);
  CHECK(d_early.continuation_probability > d_mid.continuation_probability);
  CHECK(d_mid.continuation_probability > d_late.continuation_probability);
  CHECK(d_late.continuation_probability > d_end.continuation_probability);
  CHECK(d_end.continuation_probability == doctest::Approx(std::exp(-3.0)));

  CHECK(d0.action == CacheWarmingAction::kWarm);
  CHECK(d_early.action == CacheWarmingAction::kWarm);
  CHECK(d_mid.action == CacheWarmingAction::kWarm);
  CHECK(d_late.action == CacheWarmingAction::kSkip);
  CHECK(d_late.reason == "insufficient_expected_savings");
  CHECK(d_end.action == CacheWarmingAction::kStop);
  CHECK(d_end.reason == "idle_age_exceeded");
}

TEST_CASE(
    "CacheWarmerController: schedule, cancel on user activity, and stats "
    "lifecycle") {
  const TimePoint t0{1000s};

  SUBCASE("disabled or undersized turn stays inactive") {
    CacheWarmerController disabled_ctrl{CacheWarmingConfig{}};
    disabled_ctrl.RecordRealTurnCompleted(t0, 50'000);
    CHECK(disabled_ctrl.state() == CacheWarmerController::State::kInactive);
    CHECK_FALSE(disabled_ctrl.NextWarmAt().has_value());
    CHECK(disabled_ctrl.PollDecision(t0 + 5min).action ==
          CacheWarmingAction::kStop);
    CHECK(disabled_ctrl.stats().stops == 0);

    CacheWarmerController small_ctrl{EnabledConfig()};
    small_ctrl.RecordRealTurnCompleted(t0, 1024);
    CHECK(small_ctrl.state() == CacheWarmerController::State::kInactive);
    CHECK_FALSE(small_ctrl.NextWarmAt().has_value());
  }

  SUBCASE("schedules at cache_ttl - lead_time and completes refresh") {
    CacheWarmerController ctrl{EnabledConfig()};
    CHECK(ctrl.state() == CacheWarmerController::State::kInactive);
    CHECK_FALSE(ctrl.NextWarmAt().has_value());

    ctrl.RecordRealTurnCompleted(t0, 20'000);
    CHECK(ctrl.state() == CacheWarmerController::State::kScheduled);
    REQUIRE(ctrl.NextWarmAt().has_value());
    CHECK(*ctrl.NextWarmAt() == t0 + 4min + 30s);

    // Polling before scheduled deadline does not fire or count as a skip.
    const auto early = ctrl.PollDecision(t0 + 2min);
    CHECK(early.action == CacheWarmingAction::kSkip);
    CHECK(early.reason == "before_scheduled_time");
    CHECK(ctrl.state() == CacheWarmerController::State::kScheduled);
    CHECK(ctrl.stats().refreshes_skipped == 0);

    // Polling at NextWarmAt transitions to kRefreshing and clears NextWarmAt.
    const TimePoint t_warm1 = *ctrl.NextWarmAt();
    const auto d1 = ctrl.PollDecision(t_warm1);
    CHECK(d1.action == CacheWarmingAction::kWarm);
    CHECK(ctrl.state() == CacheWarmerController::State::kRefreshing);
    CHECK_FALSE(ctrl.NextWarmAt().has_value());

    // Duplicate poll while refreshing does not double-fire.
    const auto dup = ctrl.PollDecision(t_warm1 + 100ms);
    CHECK(dup.action == CacheWarmingAction::kSkip);
    CHECK(dup.reason == "refresh_in_progress");
    CHECK(ctrl.stats().refreshes_skipped == 0);

    // Completing refresh increments stats and schedules next warm.
    const TimePoint t_done1 = t_warm1 + 500ms;
    ctrl.CompleteRefresh(t_done1, /*succeeded=*/true);
    CHECK(ctrl.stats().refreshes_completed == 1);
    CHECK(ctrl.refreshes_in_idle() == 1);
    CHECK(ctrl.state() == CacheWarmerController::State::kScheduled);
    REQUIRE(ctrl.NextWarmAt().has_value());
    CHECK(*ctrl.NextWarmAt() == t_done1 + 4min + 30s);
  }

  SUBCASE(
      "CancelOnUserActivity stops scheduled and in-flight refreshes "
      "immediately") {
    CacheWarmerController ctrl{EnabledConfig()};
    ctrl.RecordRealTurnCompleted(t0, 20'000);
    REQUIRE(ctrl.state() == CacheWarmerController::State::kScheduled);

    ctrl.CancelOnUserActivity();
    CHECK(ctrl.state() == CacheWarmerController::State::kInactive);
    CHECK_FALSE(ctrl.NextWarmAt().has_value());

    // Cancel while kRefreshing ignores a stale CompleteRefresh callback.
    ctrl.RecordRealTurnCompleted(t0 + 10s, 20'000);
    const TimePoint warm_at = *ctrl.NextWarmAt();
    REQUIRE(ctrl.PollDecision(warm_at).action == CacheWarmingAction::kWarm);
    REQUIRE(ctrl.state() == CacheWarmerController::State::kRefreshing);

    ctrl.CancelOnUserActivity();
    CHECK(ctrl.state() == CacheWarmerController::State::kInactive);
    CHECK_FALSE(ctrl.NextWarmAt().has_value());

    ctrl.CompleteRefresh(warm_at + 1s, /*succeeded=*/true);
    CHECK(ctrl.state() == CacheWarmerController::State::kInactive);
    CHECK(ctrl.stats().refreshes_completed == 0);
  }

  SUBCASE("idle progression tracks skips, max refreshes, and stops") {
    CacheWarmingConfig cfg = EnabledConfig();
    cfg.cache_ttl = 3min;
    cfg.lead_time = 30s;
    cfg.max_idle_age = 15min;
    cfg.max_refreshes_per_idle = 5;

    CacheWarmerController ctrl{cfg};
    ctrl.RecordRealTurnCompleted(t0, 30'000);

    // Warm #1 at 2.5m, #2 at 5.0m, #3 at 7.5m -> all kWarm.
    TimePoint now = t0;
    for (int i = 0; i < 3; ++i) {
      now = *ctrl.NextWarmAt();
      REQUIRE(ctrl.PollDecision(now).action == CacheWarmingAction::kWarm);
      ctrl.CompleteRefresh(now, /*succeeded=*/true);
    }
    CHECK(ctrl.stats().refreshes_completed == 3);
    CHECK(ctrl.state() == CacheWarmerController::State::kScheduled);

    // At 10.0m (ratio 0.667 -> p = exp(-2.0) = 0.135) and 12.5m (ratio 0.833):
    // 10.0m: 9.0 * 0.1353 - 1.0 = +0.218 > 0.15 -> Warm #4!
    now = *ctrl.NextWarmAt();
    REQUIRE(ctrl.PollDecision(now).action == CacheWarmingAction::kWarm);
    ctrl.CompleteRefresh(now, /*succeeded=*/true);
    CHECK(ctrl.stats().refreshes_completed == 4);

    // At 12.5m (ratio 0.833 -> p = exp(-2.5) = 0.082): skips!
    now = *ctrl.NextWarmAt();
    const auto skipped = ctrl.PollDecision(now);
    CHECK(skipped.action == CacheWarmingAction::kSkip);
    CHECK(ctrl.stats().refreshes_skipped == 1);
    CHECK(ctrl.state() == CacheWarmerController::State::kScheduled);

    // At 15.0m: reaches max_idle_age -> kStop.
    now = *ctrl.NextWarmAt();
    const auto stopped = ctrl.PollDecision(now);
    CHECK(stopped.action == CacheWarmingAction::kStop);
    CHECK(stopped.reason == "idle_age_exceeded");
    CHECK(ctrl.state() == CacheWarmerController::State::kInactive);
    CHECK_FALSE(ctrl.NextWarmAt().has_value());
    CHECK(ctrl.stats().stops == 1);
  }

  SUBCASE(
      "reaching max_refreshes_per_idle stops immediately after final "
      "completion") {
    CacheWarmingConfig cfg = EnabledConfig();
    cfg.max_refreshes_per_idle = 2;
    cfg.max_idle_age = 30min;

    CacheWarmerController ctrl{cfg};
    ctrl.RecordRealTurnCompleted(t0, 30'000);

    for (std::uint32_t i = 0; i < 2; ++i) {
      const TimePoint at = *ctrl.NextWarmAt();
      REQUIRE(ctrl.PollDecision(at).action == CacheWarmingAction::kWarm);
      ctrl.CompleteRefresh(at, /*succeeded=*/true);
    }

    CHECK(ctrl.stats().refreshes_completed == 2);
    CHECK(ctrl.stats().stops == 1);
    CHECK(ctrl.state() == CacheWarmerController::State::kInactive);
    CHECK_FALSE(ctrl.NextWarmAt().has_value());

    // Starting a new real turn resets the idle refresh budget.
    ctrl.RecordRealTurnCompleted(t0 + 20min, 30'000);
    CHECK(ctrl.refreshes_in_idle() == 0);
    CHECK(ctrl.state() == CacheWarmerController::State::kScheduled);
    CHECK(ctrl.NextWarmAt().has_value());
  }

  SUBCASE("failed refresh transitions to inactive and increments stops") {
    CacheWarmerController ctrl{EnabledConfig()};
    ctrl.RecordRealTurnCompleted(t0, 20'000);
    const TimePoint at = *ctrl.NextWarmAt();
    REQUIRE(ctrl.PollDecision(at).action == CacheWarmingAction::kWarm);

    ctrl.CompleteRefresh(at + 200ms, /*succeeded=*/false);
    CHECK(ctrl.state() == CacheWarmerController::State::kInactive);
    CHECK_FALSE(ctrl.NextWarmAt().has_value());
    CHECK(ctrl.stats().refreshes_completed == 0);
    CHECK(ctrl.stats().stops == 1);
  }
}

TEST_CASE(
    "CacheWarmer integration: disabled by default sends zero warm requests") {
  SessionTestFixture f;
  SessionTestFixture::Run run{
      f.loop,
      f.pipeline,
      {.turns = {UsageTurn("hello back",
                           TokenUsage{.input = 20'000, .output = 10})}},
      "s-warm-disabled",
      {.system_prompt = "You are a helpful assistant.", .model = "mock"}};

  REQUIRE(PromptSync(f.loop, run.coordinator, "hello").has_value());
  const auto status = run.coordinator.CacheWarmerStatus();
  CHECK(status.state == CacheWarmerController::State::kInactive);
  CHECK_FALSE(status.next_warm_at.has_value());
  CHECK(status.stats == CacheWarmerStats{});

  WaitLoopMs(f.loop, 40ms);
  CHECK(run.models.Inference().RecordedRequests().size() == 1U);
  CHECK(run.coordinator.CacheWarmerStatus().stats == CacheWarmerStats{});
}

TEST_CASE(
    "CacheWarmer integration: replays exact prefix with max_tokens=1 and "
    "leaves history untouched") {
  SUBCASE("mock runtime verifies byte-identical InferenceRequest prefix") {
    SessionTestFixture f;
    CacheWarmingConfig warm_cfg;
    warm_cfg.enabled = true;
    warm_cfg.cache_ttl = 25ms;
    warm_cfg.lead_time = 10ms;
    warm_cfg.max_idle_age = 2s;
    warm_cfg.max_refreshes_per_idle = 2;
    warm_cfg.min_prompt_tokens = 100;

    SessionTestFixture::Run run{
        f.loop,
        f.pipeline,
        {.turns = {UsageTurn("turn-reply",
                             TokenUsage{.input = 8'000, .output = 12}),
                   TextTurn("ignored-warm-1"), TextTurn("ignored-warm-2")}},
        "s-warm-replay",
        {.system_prompt = "Deterministic system prompt.",
         .model = "mock",
         .thinking = ThinkingLevel::kOff,
         .cache_retention = CacheRetention::kShort,
         .cache_warming = warm_cfg}};

    REQUIRE(
        PromptSync(f.loop, run.coordinator, "initial question").has_value());

    const ReadModelBase snapshot_after_turn = run.coordinator.Snapshot();
    const auto initial_status = run.coordinator.CacheWarmerStatus();
    CHECK(initial_status.state == CacheWarmerController::State::kScheduled);
    CHECK(initial_status.next_warm_at.has_value());
    CHECK(initial_status.refreshes_in_idle == 0);

    StreamRecorder recorder{run.coordinator};

    REQUIRE(PumpUntil(
        f.loop,
        [&]() {
          const auto st = run.coordinator.CacheWarmerStatus();
          return st.stats.refreshes_completed == 2 &&
                 st.state == CacheWarmerController::State::kInactive;
        },
        2s));

    const auto final_status = run.coordinator.CacheWarmerStatus();
    CHECK(final_status.stats.refreshes_completed == 2);
    CHECK(final_status.stats.stops == 1);
    CHECK(final_status.refreshes_in_idle == 2);
    CHECK_FALSE(final_status.next_warm_at.has_value());

    const auto recorded = run.models.Inference().RecordedRequests();
    REQUIRE(recorded.size() == 3U);
    const InferenceRequest& real_req = recorded[0];
    for (std::size_t i = 1; i < recorded.size(); ++i) {
      CAPTURE(i);
      const InferenceRequest& warm_req = recorded[i];
      CHECK(warm_req.sampling.max_tokens == std::optional<std::int32_t>{1});
      CHECK(warm_req.model == real_req.model);
      CHECK(warm_req.system == real_req.system);
      CHECK(warm_req.system_suffix == real_req.system_suffix);
      CHECK(warm_req.tools == real_req.tools);
      CHECK(warm_req.messages == real_req.messages);
      CHECK(warm_req.thinking == real_req.thinking);
      CHECK(warm_req.session_id == real_req.session_id);
      CHECK(warm_req.cache == real_req.cache);
    }

    // Warm refreshes must not mutate ReadModel / ConversationHistory or emit
    // patches.
    CHECK(recorder.Captured().patches.empty());
    const ReadModelBase& after_warm = run.coordinator.Snapshot();
    CHECK(after_warm.records == snapshot_after_turn.records);
    CHECK(after_warm.lineage == snapshot_after_turn.lineage);
    CHECK(after_warm.active_cursor == snapshot_after_turn.active_cursor);
    CHECK(after_warm.turn_telemetry == snapshot_after_turn.turn_telemetry);
    CHECK(after_warm.last_outcome == RunOutcome::kCompleted);
    CHECK(run.coordinator.turn_settled());
  }

  SUBCASE("loopback HTTP provider sends max_output_tokens=1 wire payload") {
    EventLoop loop;
    TempDir ws;
    std::vector<std::string> bodies;
    LoopbackHttpServer srv{
        loop, [&](std::string_view raw) {
          const auto sep = raw.find("\r\n\r\n");
          bodies.emplace_back(
              sep == std::string_view::npos ? raw : raw.substr(sep + 4));
          return sse::StreamBuilder{}
              .ResponsesTextDelta("ok")
              .ResponsesCompleted(
                  R"({"usage":{"input_tokens":10000,"output_tokens":8,"input_tokens_details":{"cached_tokens":9000}}})")
              .Response();
        }};
    REQUIRE(srv.ok());
    auto http = HttpClient::Create(loop);
    REQUIRE(http.has_value());
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};

    RuntimeConfig rcfg;
    rcfg.providers["local"] = {
        .protocol = ProviderProtocol::kOpenAiResponses,
        .base_url = srv.BaseUrl() + "/v1",
    };
    rcfg.declared_models["local"] = {{
        .id = "test-model",
        .context_window = 200'000,
        .pricing =
            ModelPricing{
                .input_per_million = 3.00,
                .output_per_million = 15.00,
                .cache_read_per_million = 0.30,
                .cache_write_per_million = 3.75,
            },
    }};
    rcfg.default_model = "local/test-model";
    auto models = ModelRuntime::FromConfig(*http, std::move(rcfg));

    CacheWarmingConfig warm_cfg;
    warm_cfg.enabled = true;
    warm_cfg.cache_ttl = 25ms;
    warm_cfg.lead_time = 10ms;
    warm_cfg.max_idle_age = 2s;
    warm_cfg.max_refreshes_per_idle = 1;
    warm_cfg.min_prompt_tokens = 100;

    auto coord = OpenInMemorySession(loop, models, pipe, "s-warm-http",
                                     {.system_prompt = "Loopback warm test.",
                                      .model = "local/test-model",
                                      .cache_warming = warm_cfg});

    REQUIRE(PromptSync(loop, *coord, "ping").has_value());
    REQUIRE(PumpUntil(
        loop,
        [&]() {
          return coord->CacheWarmerStatus().stats.refreshes_completed == 1;
        },
        2s));

    REQUIRE(bodies.size() == 2U);
    const auto real_json = ParseJson(bodies[0]);
    const auto warm_json = ParseJson(bodies[1]);
    CHECK_FALSE(real_json.Contains("max_output_tokens"));
    CHECK(warm_json.GetInt64("max_output_tokens") == 1);
    CHECK(warm_json.GetString("instructions") ==
          real_json.GetString("instructions"));
    CHECK(warm_json.GetString("prompt_cache_key") ==
          real_json.GetString("prompt_cache_key"));
  }
}

TEST_CASE(
    "CacheWarmer integration: user prompt, error, and destruction cancel "
    "warming cleanly") {
  SUBCASE("submitting prompt before timer fires cancels scheduled warm") {
    EventLoop loop;
    TempDir ws;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    ManualStreamRuntime manual{1};

    CacheWarmingConfig warm_cfg;
    warm_cfg.enabled = true;
    warm_cfg.cache_ttl = 80ms;
    warm_cfg.lead_time = 10ms;
    warm_cfg.max_idle_age = 2s;
    warm_cfg.max_refreshes_per_idle = 2;
    warm_cfg.min_prompt_tokens = 100;

    auto coord =
        OpenInMemorySession(loop, manual.Runtime(), pipe, "s-warm-cancel-sched",
                            {.system_prompt = "System.",
                             .model = "mock",
                             .cache_warming = warm_cfg});

    REQUIRE(coord->Submit(SubmitPrompt{"turn 1"}).has_value());
    REQUIRE(manual.Streams().size() == 1U);
    const OpId op1 = manual.Streams()[0].op;
    manual.EmitEvent(op1, TokenUsage{.input = 5'000, .output = 10});
    manual.CompleteStream(op1, "reply 1");

    REQUIRE(coord->CacheWarmerStatus().state ==
            CacheWarmerController::State::kScheduled);

    // Submit a second prompt before the 70ms warm timer fires.
    REQUIRE(
        coord->Submit(SubmitPrompt{.prompt = "turn 2", .reject_if_busy = true})
            .has_value());
    CHECK(coord->CacheWarmerStatus().state ==
          CacheWarmerController::State::kInactive);
    CHECK_FALSE(coord->CacheWarmerStatus().next_warm_at.has_value());

    // Wait past the original 70ms deadline while turn 2 is still running.
    WaitLoopMs(loop, 90ms);
    CHECK(manual.StartedCount() == 2);
    CHECK(manual.Streams().size() == 1U);
    CHECK(coord->CacheWarmerStatus().stats.refreshes_completed == 0);

    const OpId op2 = manual.Streams()[0].op;
    manual.EmitEvent(op2, TokenUsage{.input = 5'000, .output = 10});
    manual.CompleteStream(op2, "reply 2");
    CHECK(LastAssistantText(coord->Snapshot()) == "reply 2");
    CHECK(coord->CacheWarmerStatus().state ==
          CacheWarmerController::State::kScheduled);
  }

  SUBCASE("submitting prompt while refreshing cancels in-flight warm request") {
    EventLoop loop;
    TempDir ws;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    ManualStreamRuntime manual{10};

    CacheWarmingConfig warm_cfg;
    warm_cfg.enabled = true;
    warm_cfg.cache_ttl = 20ms;
    warm_cfg.lead_time = 5ms;
    warm_cfg.max_idle_age = 2s;
    warm_cfg.max_refreshes_per_idle = 2;
    warm_cfg.min_prompt_tokens = 100;

    auto coord = OpenInMemorySession(loop, manual.Runtime(), pipe,
                                     "s-warm-cancel-inflight",
                                     {.system_prompt = "System.",
                                      .model = "mock",
                                      .cache_warming = warm_cfg});

    REQUIRE(coord->Submit(SubmitPrompt{"turn 1"}).has_value());
    REQUIRE(manual.Streams().size() == 1U);
    const OpId op1 = manual.Streams()[0].op;
    manual.EmitEvent(op1, TokenUsage{.input = 5'000, .output = 10});
    manual.CompleteStream(op1, "reply 1");

    REQUIRE(PumpUntil(loop, [&]() { return manual.StartedCount() == 2; }, 2s));
    REQUIRE(manual.Streams().size() == 1U);
    const OpId warm_op = manual.Streams()[0].op;
    CHECK(coord->CacheWarmerStatus().state ==
          CacheWarmerController::State::kRefreshing);
    CHECK_FALSE(coord->HasActiveWork());

    // User prompt arrives while warm refresh is in-flight; must not fail kBusy.
    REQUIRE(
        coord->Submit(SubmitPrompt{.prompt = "turn 2", .reject_if_busy = true})
            .has_value());
    CHECK(manual.CancelledOps() == std::vector<OpId>{warm_op});
    CHECK(coord->CacheWarmerStatus().state ==
          CacheWarmerController::State::kInactive);
    CHECK(coord->CacheWarmerStatus().stats.refreshes_completed == 0);
    REQUIRE(manual.Streams().size() == 1U);

    const OpId op2 = manual.Streams()[0].op;
    manual.CompleteStream(op2, "reply 2");
    CHECK(LastAssistantText(coord->Snapshot()) == "reply 2");
  }

  SUBCASE("destroying coordinator while refreshing cancels cleanly") {
    EventLoop loop;
    TempDir ws;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    ManualStreamRuntime manual{20};

    CacheWarmingConfig warm_cfg;
    warm_cfg.enabled = true;
    warm_cfg.cache_ttl = 20ms;
    warm_cfg.lead_time = 5ms;
    warm_cfg.max_idle_age = 2s;
    warm_cfg.max_refreshes_per_idle = 2;
    warm_cfg.min_prompt_tokens = 100;

    auto coord =
        OpenInMemorySession(loop, manual.Runtime(), pipe, "s-warm-destroy",
                            {.system_prompt = "System.",
                             .model = "mock",
                             .cache_warming = warm_cfg});

    REQUIRE(coord->Submit(SubmitPrompt{"turn 1"}).has_value());
    const OpId op1 = manual.Streams()[0].op;
    manual.EmitEvent(op1, TokenUsage{.input = 5'000, .output = 10});
    manual.CompleteStream(op1, "reply 1");

    REQUIRE(PumpUntil(loop, [&]() { return manual.StartedCount() == 2; }, 2s));
    const OpId warm_op = manual.Streams()[0].op;
    CHECK(coord->CacheWarmerStatus().state ==
          CacheWarmerController::State::kRefreshing);

    coord.reset();
    CHECK(manual.CancelledOps() == std::vector<OpId>{warm_op});
    WaitLoopMs(loop, 20ms);
  }

  SUBCASE("failed warm refresh stops silently without mutating session error") {
    SessionTestFixture f;
    CacheWarmingConfig warm_cfg;
    warm_cfg.enabled = true;
    warm_cfg.cache_ttl = 20ms;
    warm_cfg.lead_time = 5ms;
    warm_cfg.max_idle_age = 2s;
    warm_cfg.max_refreshes_per_idle = 3;
    warm_cfg.min_prompt_tokens = 100;

    SessionTestFixture::Run run{
        f.loop,
        f.pipeline,
        {.turns = {UsageTurn("ok", TokenUsage{.input = 5'000, .output = 10}),
                   ErrorTurn(ErrorCode::kRateLimited, "429")}},
        "s-warm-fail",
        {.system_prompt = "System.",
         .model = "mock",
         .cache_warming = warm_cfg}};

    REQUIRE(PromptSync(f.loop, run.coordinator, "hi").has_value());
    REQUIRE(PumpUntil(
        f.loop,
        [&]() {
          const auto st = run.coordinator.CacheWarmerStatus();
          return st.stats.stops == 1 &&
                 st.state == CacheWarmerController::State::kInactive;
        },
        2s));

    CHECK(run.coordinator.CacheWarmerStatus().stats.refreshes_completed == 0);
    CHECK_FALSE(run.coordinator.LastRunError().has_value());
    CHECK(run.coordinator.Snapshot().last_outcome == RunOutcome::kCompleted);
  }

  SUBCASE("NewSession cancels scheduled warming cleanly") {
    SessionTestFixture f;
    CacheWarmingConfig warm_cfg;
    warm_cfg.enabled = true;
    warm_cfg.cache_ttl = 40ms;
    warm_cfg.lead_time = 10ms;
    warm_cfg.max_idle_age = 2s;
    warm_cfg.max_refreshes_per_idle = 2;
    warm_cfg.min_prompt_tokens = 100;

    SessionTestFixture::Run run{
        f.loop,
        f.pipeline,
        {.turns = {UsageTurn("ok", TokenUsage{.input = 5'000, .output = 10}),
                   TextTurn("should-not-fire")}},
        "s-warm-new-sess",
        {.system_prompt = "System.",
         .model = "mock",
         .cache_warming = warm_cfg}};

    REQUIRE(PromptSync(f.loop, run.coordinator, "hi").has_value());
    REQUIRE(run.coordinator.CacheWarmerStatus().state ==
            CacheWarmerController::State::kScheduled);

    REQUIRE(run.coordinator.Submit(NewSession{}).has_value());
    CHECK(run.coordinator.CacheWarmerStatus().state ==
          CacheWarmerController::State::kInactive);
    CHECK_FALSE(run.coordinator.CacheWarmerStatus().next_warm_at.has_value());

    WaitLoopMs(f.loop, 50ms);
    CHECK(run.models.Inference().RecordedRequests().size() == 1U);
    CHECK(run.coordinator.CacheWarmerStatus().stats.refreshes_completed == 0);
  }
}
