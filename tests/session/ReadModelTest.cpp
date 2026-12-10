#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"

#include <random>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;

template <typename T>
std::shared_ptr<const ConversationRecord> SharedRec(T&& value) {
  return std::make_shared<const ConversationRecord>(std::forward<T>(value));
}

struct MirroredStream {
  bool has_base{false};
  std::string failure{};
  ReadModelBase state{};
  void Ingest(const ReadModelEvent& ev) {
    if (const auto* b = std::get_if<ReadModelBase>(&ev)) {
      has_base = true;
      state = *b;
      return;
    }
    const auto& p = std::get<ReadModelPatch>(ev);
    if (!has_base)
      failure = "patch before Base";
    else if (p.revision != state.revision + 1)
      failure = "revision gap";
    else
      state = ApplyReadModelPatch(state, p);
  }
};

}  // namespace

TEST_CASE("ReadModel: patch algebra, validation, recovery, queues, terminals") {
  SUBCASE("streams assistant/tool activity and active tool progress updates") {
    ReadModelBase base;
    const std::vector<ReadModelPatch> ps{
        {1, PromptAdmitted{.prompt = "hello"}},
        {2, RecordAppended{"r1", "", UserPromptRecord{"hello"}}},
        {3, AssistantReasoningDelta{"think"}},
        {4, AssistantTextDelta{"hi"}},
        {5, ToolStarted{{.tool_call_id = "t1", .tool_name = "bash"}}},
        {6, ToolOutputDelta{"t1", ReadToolStream::kStdout, "out\n"}},
        {7, ToolCompleted{"t1", "r2", "r1",
                          ToolExecutionRecord{.tool_call_id = "t1",
                                              .tool_name = "bash",
                                              .success = true,
                                              .content = "out\n"},
                          "2026-03-01T10:00:02.000Z"}},
    };
    const auto live = ApplyReadModelPatches(base, std::span{ps}.first(6));
    REQUIRE(live.has_value());
    CHECK(live->status == SessionStatus::kRunning);
    CHECK(live->streaming_reasoning == "think");
    CHECK(live->streaming_text == "hi");
    REQUIRE(live->active_tools.size() == 1);
    CHECK(live->active_tools[0].tool_call_id == "t1");
    CHECK(live->active_tools[0].stdout_tail == "out\n");

    const auto app = ApplyReadModelPatches(base, ps);
    REQUIRE(app.has_value());
    CHECK(app->active_cursor == "r2");
    CHECK(app->streaming_text == "hi");
    CHECK(app->active_tools.empty());
    REQUIRE_FALSE(app->records.empty());
    const auto* tool =
        std::get_if<ToolExecutionRecord>(app->records.back().record.get());
    REQUIRE(tool != nullptr);
    CHECK(tool->success);
    CHECK(tool->content == "out\n");

    const std::vector<ReadModelPatch> prog{
        {1, PromptAdmitted{.prompt = "run script"}},
        {2, ToolProgressUpdated{"orphan_before", R"({"calls":[]})"}},
        {3, ToolStarted{{.tool_call_id = "cm_1",
                         .tool_name = "codemode",
                         .arguments_json = R"({"code":"1+1"})"}}},
        {4,
         ToolProgressUpdated{
             "cm_1",
             R"({"nested_calls_total":1,"calls":[{"id":1,"name":"read","status":"running"}]})"}},
        {5,
         ToolProgressUpdated{
             "cm_1",
             R"({"nested_calls_total":1,"calls":[{"id":1,"name":"read","status":"ok","duration_ms":4}]})"}},
        {6,
         ToolCompleted{"cm_1", "r_cm_1", "",
                       ToolExecutionRecord{
                           .tool_call_id = "cm_1",
                           .tool_name = "codemode",
                           .success = true,
                           .content = "2",
                           .details_json = R"({"script_stop":"completed"})"}}},
        {7, ToolProgressUpdated{"cm_1", R"({"late":true})"}},
    };
    CHECK(ApplyReadModelPatches(base, std::span{prog}.first(2))
              ->active_tools.empty());
    const auto m1 = ApplyReadModelPatches(base, std::span{prog}.first(4));
    REQUIRE(m1.has_value());
    REQUIRE(m1->active_tools.size() == 1U);
    CHECK(m1->active_tools[0].tool_call_id == "cm_1");
    CHECK(m1->active_tools[0].progress_json.find("\"running\"") !=
          std::string::npos);
    const auto m2 = ApplyReadModelPatches(base, std::span{prog}.first(5));
    REQUIRE(m2.has_value());
    REQUIRE(m2->active_tools.size() == 1U);
    CHECK(m2->active_tools[0].progress_json.find("\"ok\"") !=
          std::string::npos);
    CHECK(m2->active_tools[0].progress_json.find("\"running\"") ==
          std::string::npos);
    const auto fin = ApplyReadModelPatches(base, prog);
    REQUIRE(fin.has_value());
    CHECK(fin->active_tools.empty());
    ReadModelBase inp = base;
    for (const auto& p : prog) ApplyReadModelPatchInPlace(inp, p);
    CHECK(inp == *fin);
  }

  SUBCASE("recovery, queues, branch switch, labels, settings, and tail cap") {
    ReadModelBase base{.revision = 7,
                       .status = SessionStatus::kRunning,
                       .streaming_text = "hi"};
    const std::vector<ReadModelPatch> ps{
        {8, RecoveryRetryScheduled{1, 2, 50, 50, "RateLimited"}},
        {9, RecoveryRetryCountdown{1, 25}},
        {10, RecoveryRetryStarted{1}},
        {11, CompactionStarted{"proactive"}},
        {12, QueuedPromptsChanged{{{1, PromptDelivery::kSteer, "steer"}}}},
        {13, RunFinished{RunOutcome::kCompleted}},
    };
    const auto bo = ApplyReadModelPatches(base, std::span{ps}.first(2));
    REQUIRE(bo.has_value());
    CHECK(bo->recovery.phase == RecoveryPhase::kRetryScheduled);
    CHECK(bo->recovery.retry_attempt == 1);
    CHECK(bo->recovery.retry_remaining_ms == 25);
    CHECK(bo->streaming_text.empty());
    const auto ret = ApplyReadModelPatch(*bo, ps[2]);
    CHECK(ret.recovery.phase == RecoveryPhase::kIdle);
    CHECK(ApplyReadModelPatch(ret, ps[3]).recovery.phase ==
          RecoveryPhase::kCompacting);
    const auto app = ApplyReadModelPatches(base, ps);
    REQUIRE(app.has_value());
    CHECK(app->revision == 13);
    CHECK(app->streaming_text.empty());
    CHECK(app->active_tools.empty());
    CHECK(app->recovery.phase == RecoveryPhase::kIdle);
    CHECK_FALSE(app->settled());
    REQUIRE(app->queued_prompts.size() == 1);
    CHECK(app->queued_prompts[0].text == "steer");

    ReadModelBase b2{
        .revision = 13,
        .records = {
            {.id = "r1", .record = SharedRec(UserPromptRecord{"hello"})}}};
    config::Settings upd;
    upd.tui.hide_thinking_block = true;
    upd.tui.fullscreen_scrollbar = "always";
    upd.steering_mode = upd.follow_up_mode = config::QueueDeliveryMode::kAll;
    upd.compaction.enabled = upd.retry.enabled = false;
    const std::vector<ReadModelPatch> p2{
        {14, BranchSwitched{"r1", {"r1"}}},
        {15, RecordAppended{"l1", "r1", LabelRecord{"r1", "v1"},
                            "2026-03-01T10:00:03.000Z"}},
        {16, RecordAppended{"m1", "l1", ModelChangeRecord{"openai", "gpt-5"}}},
        {17, SessionSettingsChanged{.session_locator = "/tmp/s.jsonl",
                                    .user_settings = upd}},
        {18, ResourcesReloaded{.resources = {.reload_generation = 2,
                                             .settings = upd},
                               .thinking_level = "high"}},
    };
    const auto a2 = ApplyReadModelPatches(b2, p2);
    REQUIRE(a2.has_value());
    CHECK(a2->revision == 18);
    CHECK(a2->active_cursor == "m1");
    CHECK(a2->provider == "openai");
    CHECK(a2->model == "gpt-5");
    CHECK(a2->thinking_level == "high");
    CHECK(a2->session_locator == "/tmp/s.jsonl");
    CHECK(a2->steering_mode == "all");
    CHECK(a2->follow_up_mode == "all");
    CHECK_FALSE(a2->auto_compaction_enabled);
    CHECK_FALSE(a2->auto_retry_enabled);
    REQUIRE(a2->labels.size() == 1);
    CHECK(a2->labels[0].label == "v1");
    CHECK(ApplyReadModelPatch(
              *a2,
              {19, RecordAppended{"l2", "m1", LabelRecord{"r1", std::nullopt}}})
              .labels.empty());

    ReadModelBase inp{
        .records = {{.id = "r0", .record = SharedRec(UserPromptRecord{"hi"})}}};
    const ReadRecord* ptr = inp.records.data();
    ApplyReadModelPatchInPlace(inp, {1, AssistantTextDelta{"a"}});
    ApplyReadModelPatchInPlace(
        inp, {2, ToolStarted{{.tool_call_id = "t1", .tool_name = "bash"}}});
    ApplyReadModelPatchInPlace(
        inp,
        {3, ToolOutputDelta{"t1", ReadToolStream::kStdout,
                            std::string(kToolTailBytes + 512, 'a') + "TAIL"}});
    ApplyReadModelPatchInPlace(
        inp, {4, ToolOutputDelta{"t1", ReadToolStream::kStdout, "+END"}});
    CHECK(inp.records.data() == ptr);
    REQUIRE(inp.active_tools.size() == 1);
    CHECK(inp.active_tools[0].stdout_tail.size() == kToolTailBytes);
    CHECK(inp.active_tools[0].stdout_tail.ends_with("TAIL+END"));

    // Non-destructive history hydration preserves live run/streaming/tool
    // state.
    inp.status = SessionStatus::kRunning;
    inp.has_deferred_prefix = true;
    inp.queued_prompts.push_back({.text = "queued"});
    ApplyReadModelPatchInPlace(
        inp, {5, SessionHistoryHydrated{
                     .session_name = "hydrated-name",
                     .active_cursor = "r0",
                     .lineage = {"r_old", "r0"},
                     .records = {{.id = "r_old",
                                  .record = SharedRec(UserPromptRecord{"old"})},
                                 {.id = "r0",
                                  .parent_id = "r_old",
                                  .record = SharedRec(UserPromptRecord{"hi"})}},
                     .labels = {{.target_id = "r_old", .label = "bookmark"}}}});
    CHECK_FALSE(inp.has_deferred_prefix);
    CHECK(inp.status == SessionStatus::kRunning);
    CHECK(inp.streaming_text == "a");
    CHECK(inp.active_tools.size() == 1U);
    CHECK(inp.queued_prompts.size() == 1U);
    CHECK(inp.session_name == "hydrated-name");
    CHECK(inp.records.size() == 2U);
    REQUIRE(inp.labels.size() == 1U);
    CHECK(inp.labels[0].label == "bookmark");
  }

  SUBCASE("invalid revisions, terminal transitions, and randomized replay") {
    const ReadModelPatch p1{1, AssistantTextDelta{"first"}};
    struct Bad {
      const char* name;
      std::uint64_t rev;
      std::vector<ReadModelPatch> ps;
    };
    for (const auto& tc : {Bad{"duplicate", 0, {p1, p1}},
                           Bad{"gapped", 0, {{2, AssistantTextDelta{"x"}}}},
                           Bad{"zero", 0, {{0, AssistantTextDelta{"x"}}}},
                           Bad{"stale", 5, {p1}}}) {
      CAPTURE(tc.name);
      CHECK_FALSE(
          ApplyReadModelPatches(ReadModelBase{.revision = tc.rev}, tc.ps)
              .has_value());
    }
    ReadModelBase run{.status = SessionStatus::kRunning,
                      .streaming_text = "partial",
                      .last_error_message = "old"};
    const auto fail = ApplyReadModelPatch(
        run, {1, RunFinished{RunOutcome::kError, "NetworkError", "boom"}});
    CHECK(fail.streaming_text.empty());
    CHECK(fail.last_error_message == "boom");
    const auto ab = ApplyReadModelPatch(
        run, {1, RunFinished{RunOutcome::kAborted, "Cancelled"}});
    CHECK(ab.streaming_text.empty());
    CHECK(ab.last_error_message.empty());
    CHECK(ApplyReadModelPatch(fail, {2, RunFinished{RunOutcome::kCompleted}})
              .last_error_message.empty());
    const auto cls = ApplyReadModelPatch(run, {1, SessionClosed{}});
    CHECK(cls.status == SessionStatus::kClosed);
    CHECK(cls.settled());

    std::mt19937 rng{0x50494B45U};
    ReadModelBase base{.session_id = "s-seed"}, exp = base;
    std::vector<ReadModelPatch> stream;
    for (std::uint64_t rev = 1; rev <= 60; ++rev) {
      ReadModelPatch p{.revision = rev};
      switch (rng() % 5) {
        case 0:
          p.payload = AssistantTextDelta{"t"};
          exp.streaming_text += 't';
          break;
        case 1:
          p.payload = AssistantReasoningDelta{"r"};
          exp.streaming_reasoning += 'r';
          break;
        case 2:
          p.payload =
              QueuedPromptsChanged{{{rev, PromptDelivery::kSteer, "m"}}};
          exp.queued_prompts = {{rev, PromptDelivery::kSteer, "m"}};
          break;
        case 3:
          p.payload = PromptAdmitted{.prompt = "next"};
          exp.status = SessionStatus::kRunning;
          exp.streaming_text.clear();
          exp.streaming_reasoning.clear();
          break;
        default:
          p.payload = RunFinished{RunOutcome::kCompleted};
          exp.status = SessionStatus::kIdle;
          exp.streaming_text.clear();
          exp.streaming_reasoning.clear();
          break;
      }
      ++exp.revision;
      stream.push_back(std::move(p));
      CAPTURE(rev);
      const auto rep = ApplyReadModelPatches(base, stream);
      REQUIRE(rep.has_value());
      CHECK(rep->revision == exp.revision);
      CHECK(rep->streaming_text == exp.streaming_text);
      CHECK(rep->streaming_reasoning == exp.streaming_reasoning);
      CHECK(rep->queued_prompts == exp.queued_prompts);
      CHECK(rep->status == exp.status);
    }
  }
}

TEST_CASE("ReadModelSubscription: re-entrant observer and RAII teardown") {
  EventLoop loop;
  tools::ToolPipeline pipe{loop, {.workspace_root = "/tmp"}};
  auto models =
      ModelRuntime::CreateMock({.turns = {TextTurn("one"), TextTurn("two")}});
  ReadModelSubscription outliving;
  {
    auto c = OpenInMemorySession(loop, models, pipe, "s-sub-raii",
                                 {.model = "mock-model"});
    MirroredStream nm;
    ReadModelSubscription nested;
    auto outer = OnFirstPatch<RunFinished>(*c, [&] {
      nested = c->Subscribe([&](const auto& nev) { nm.Ingest(nev); });
      CHECK(c->Submit(SubmitPrompt{"second"}).has_value());
    });
    REQUIRE(PromptSync(loop, *c, "first").has_value());
    CHECK(nm.failure.empty());
    CHECK(nm.state == c->Snapshot());
    nested.Reset();
    outer.Reset();

    int hits = 0;
    {
      auto sc = c->Subscribe([&](const auto&) { ++hits; });
      CHECK(hits == 1);
    }
    MirroredStream lm;
    auto live = c->Subscribe([&](const auto& ev) { lm.Ingest(ev); });
    const auto before = lm.state.revision;
    REQUIRE(c->Submit(SetSessionName{"renamed after unsubscribe"}).has_value());
    CHECK(lm.failure.empty());
    CHECK(lm.state.revision > before);
    CHECK(lm.state.session_name == "renamed after unsubscribe");
    CHECK(hits == 1);
    outliving = c->Subscribe({});
  }
  outliving.Reset();
}

TEST_CASE("ReadModel queries: stats, last assistant, forkable, commands") {
  SUBCASE("ComputeSessionStats aggregates, resets on compaction, and pricing") {
    ReadModelBase base{
        .lineage = {"u1", "a1", "tr1", "c1", "a_ab"},
        .records = {
            {.id = "u1", .record = SharedRec(UserPromptRecord{"old"})},
            {.id = "a1",
             .parent_id = "u1",
             .record = SharedRec(AssistantTurnRecord{
                 .text = "old reply",
                 .tool_calls = {{"tc1", "read", "{}"}},
                 .model = "gemini-flash",
                 .usage = TokenUsage{.input = 1'000'000,
                                     .output = 1'000'000,
                                     .total_tokens = 2'000'000},
                 .stop_reason = "stop"})},
            {.id = "tr1",
             .parent_id = "a1",
             .record = SharedRec(ToolExecutionRecord{
                 .tool_call_id = "tc1", .tool_name = "read", .content = "ok"})},
            {.id = "c1",
             .parent_id = "tr1",
             .record = SharedRec(CompactionBoundaryRecord{
                 .summary = "sum",
                 .usage = TokenUsage{.input = 300,
                                     .output = 50,
                                     .total_tokens = 350,
                                     .cost = TokenCost{.total = 0.02,
                                                       .total_from_provider =
                                                           true}}})},
            {.id = "a_ab",
             .parent_id = "c1",
             .record = SharedRec(AssistantTurnRecord{
                 .model = "claude-opus",
                 .usage = TokenUsage{.input = 100'000,
                                     .output = 10'000,
                                     .total_tokens = 110'000},
                 .stop_reason = "aborted"})}}};
    const auto st = ComputeSessionStats(
        base, ModelInfo{.id = "claude-opus",
                        .context_window = 200'000,
                        .pricing = ModelPricing{15.0, 75.0, 0.0, 0.0}});
    CHECK(st.total_tokens == 2'110'350);
    CHECK_FALSE(st.context_tokens.has_value());
    CHECK(st.has_known_cost);
    CHECK(st.cost_source == pike::ai::CostSource::kEstimated);
    CHECK(st.total_cost_usd == doctest::Approx(2.27));

    AssistantTurnRecord local_turn{
        .text = "hi",
        .model = "local",
        .usage = TokenUsage{.input = 100, .total_tokens = 100},
        .stop_reason = "stop"};
    ReadModelBase loc{
        .lineage = {"a1"},
        .records = {{.id = "a1", .record = SharedRec(local_turn)}}};
    const auto unknown = ComputeSessionStats(loc, ModelInfo{.id = "local"});
    CHECK_FALSE(unknown.has_known_cost);
    CHECK(unknown.cost_source == pike::ai::CostSource::kUnknown);
    const auto free = ComputeSessionStats(
        loc, ModelInfo{.id = "local", .pricing = ModelPricing{0, 0, 0, 0}});
    CHECK(free.has_known_cost);
    CHECK(free.cost_source == pike::ai::CostSource::kEstimated);
    local_turn.usage->cost =
        TokenCost{.total = 0.0, .total_from_provider = true};
    loc.records[0].record = SharedRec(local_turn);
    const auto provider = ComputeSessionStats(loc, ModelInfo{.id = "local"});
    CHECK(provider.has_known_cost);
    CHECK(provider.cost_source == pike::ai::CostSource::kProvider);
    CHECK_FALSE(provider.list_cost_usd.has_value());
    local_turn.usage->cost = TokenCost{
        .total = 0.0, .total_from_provider = true, .list_total = 0.004};
    loc.records[0].record = SharedRec(local_turn);
    const auto plan = ComputeSessionStats(loc, ModelInfo{.id = "local"});
    CHECK(plan.total_cost_usd == doctest::Approx(0.0));
    CHECK(plan.cost_source == pike::ai::CostSource::kProvider);
    REQUIRE(plan.list_cost_usd.has_value());
    CHECK(*plan.list_cost_usd == doctest::Approx(0.004));
  }

  SUBCASE("ExtractLastAssistantText, Forkable, and ListResourceCommands") {
    ReadModelBase base{
        .lineage = {"u_main", "a1", "a_tool", "a_ab"},
        .records = {
            {.id = "u_off",
             .record = SharedRec(UserPromptRecord{"off-branch"})},
            {.id = "u_empty", .record = SharedRec(UserPromptRecord{""})},
            {.id = "u_main", .record = SharedRec(UserPromptRecord{"main"})},
            {.id = "a1",
             .parent_id = "u_main",
             .record = SharedRec(AssistantTurnRecord{.text = "  trimmed \n",
                                                     .stop_reason = "stop"})},
            {.id = "a_tool",
             .parent_id = "a1",
             .record = SharedRec(AssistantTurnRecord{
                 .text = "  ", .stop_reason = "tool_calls"})},
            {.id = "a_ab",
             .parent_id = "a_tool",
             .record = SharedRec(
                 AssistantTurnRecord{.text = "", .stop_reason = "aborted"})}}};
    CHECK(ExtractLastAssistantText(base) ==
          std::optional<std::string>{"trimmed"});
    base.records.push_back({.id = "a_blank",
                            .parent_id = "a_ab",
                            .record = SharedRec(AssistantTurnRecord{
                                .text = "  ", .stop_reason = "stop"})});
    base.lineage.push_back("a_blank");
    CHECK_FALSE(ExtractLastAssistantText(base).has_value());
    const auto fk = ListForkableUserMessages(base);
    REQUIRE(fk.size() == 2);
    CHECK(fk[0].entry_id == "u_off");
    CHECK(fk[1].entry_id == "u_main");
    base.resources.prompt_templates = {
        {.name = "review", .file_path = "/r.md"}};
    base.resources.skills = {{.name = "debug", .file_path = "/d.md"}};
    base.resources.enable_skill_commands = true;
    const auto all_cmds = ListResourceCommands(base);
    CHECK(all_cmds.size() == 4);
    CHECK(all_cmds[0].name == "plan");
    CHECK(all_cmds[0].source == ResourceCommandSource::kBuiltin);
    CHECK(all_cmds[1].name == "compact");
    CHECK(all_cmds[1].source == ResourceCommandSource::kBuiltin);
    base.resources.enable_skill_commands = false;
    CHECK(ListResourceCommands(base).size() == 3);
  }

  SUBCASE(
      "dual-scope turn telemetry separates latest-call context occupancy from "
      "summed per-turn_id billed usage") {
    const ModelInfo ant_model{
        .id = "claude-sonnet-4-5",
        .provider = "anthropic",
        .context_window = 200000,
        .pricing = ModelPricing{.input_per_million = 3.0,
                                .output_per_million = 15.0,
                                .cache_read_per_million = 0.3,
                                .cache_write_per_million = 3.75,
                                .cache_write_1h_per_million = 6.0}};
    ReadModelBase base{.lineage = {"a0", "c1", "a1", "a2", "a3"},
                       .records = {
                           {.id = "a0",
                            .record = SharedRec(AssistantTurnRecord{
                                .model = "claude-sonnet-4-5",
                                .usage = TokenUsage{.input = 500,
                                                    .output = 50,
                                                    .cache_write = 1000,
                                                    .cache_write_1h = 1000,
                                                    .total_tokens = 1550},
                                .stop_reason = "tool_calls",
                                .timestamp_ms = 1'700'000'000'000LL}),
                            .timestamp = "2023-11-14T22:13:20.000Z",
                            .turn_id = "turn-1"},
                           {.id = "c1",
                            .parent_id = "a0",
                            .record = SharedRec(CompactionBoundaryRecord{
                                .summary = "compacted",
                                .usage = TokenUsage{.input = 3000,
                                                    .output = 200,
                                                    .total_tokens = 3200},
                                .provider = "anthropic",
                                .model = "claude-sonnet-4-5"}),
                            .timestamp = "2023-11-14T22:13:25.000Z",
                            .turn_id = "turn-1"},
                           {.id = "a1",
                            .parent_id = "c1",
                            .record = SharedRec(AssistantTurnRecord{
                                .model = "claude-sonnet-4-5",
                                .usage = TokenUsage{.input = 400,
                                                    .output = 80,
                                                    .cache_read = 600,
                                                    .cache_write = 100,
                                                    .total_tokens = 1180},
                                .stop_reason = "stop",
                                .timestamp_ms = 1'700'000'010'000LL}),
                            .timestamp = "2023-11-14T22:13:30.000Z",
                            .turn_id = "turn-1"},
                           {.id = "a2",
                            .parent_id = "a1",
                            .record = SharedRec(AssistantTurnRecord{
                                .model = "claude-sonnet-4-5",
                                .usage = TokenUsage{.input = 500,
                                                    .output = 10,
                                                    .total_tokens = 510},
                                .stop_reason = "aborted",
                                .timestamp_ms = 1'700'000'020'000LL}),
                            .timestamp = "2023-11-14T22:13:40.000Z",
                            .turn_id = "turn-1"},
                           {.id = "a3",
                            .parent_id = "a2",
                            .record = SharedRec(AssistantTurnRecord{
                                .model = "claude-sonnet-4-5",
                                .usage = TokenUsage{.input = 200,
                                                    .output = 40,
                                                    .total_tokens = 240},
                                .stop_reason = "stop",
                                .timestamp_ms = 1'700'000'030'000LL}),
                            .timestamp = "2023-11-14T22:13:50.000Z",
                            .turn_id = "turn-2"},
                       }};

    const TurnTelemetry t1 =
        ComputeTurnTelemetry(base, "turn-1",
                             {.active_model = ant_model,
                              .protocol = ProviderProtocol::kAnthropicMessages,
                              .cache_retention = CacheRetention::kShort,
                              .reserve_tokens = 16384,
                              .auto_compaction_enabled = true});
    CHECK(t1.turn_id == "turn-1");
    // Context occupancy for turn-1 uses latest non-error/non-aborted call (a1).
    REQUIRE(t1.context_occupancy.has_value());
    CHECK(t1.context_occupancy->used_tokens == 1180);
    CHECK(t1.context_occupancy->max_tokens ==
          std::optional<std::int64_t>{200000});
    CHECK(t1.context_occupancy->auto_compact_threshold ==
          std::optional<std::int64_t>{183616});
    CHECK(t1.context_occupancy->cache_read_tokens == 600);
    CHECK(t1.context_occupancy->cache_write_tokens == 100);
    CHECK(t1.context_occupancy->prompt_cache_ttl_ms ==
          std::optional<std::int64_t>{300'000});
    CHECK(t1.context_occupancy->prompt_cache_expires_at ==
          std::optional<std::string>{"2023-11-14T22:18:30.000Z"});

    // Billed usage for turn-1 sums a0 + c1 + a1 + a2 (NOT a3 which is turn-2).
    CHECK(t1.billed_usage.turn_id == "turn-1");
    CHECK(t1.billed_usage.input_tokens == 500 + 3000 + 400 + 500);
    CHECK(t1.billed_usage.output_tokens == 50 + 200 + 80 + 10);
    CHECK(t1.billed_usage.cache_read_tokens == 600);
    CHECK(t1.billed_usage.cache_write_tokens == 1100);
    CHECK(t1.billed_usage.cache_write_1h_tokens ==
          std::optional<std::int64_t>{1000});
    CHECK(t1.billed_usage.total_tokens == 1550 + 3200 + 1180 + 510);
    CHECK(t1.billed_usage.has_known_cost);

    // Zero cache reads/writes (turn-2 / a3) omits prompt_cache_ttl_ms &
    // prompt_cache_expires_at, and disabling auto_compaction omits
    // auto_compact_threshold.
    const TurnTelemetry t2 =
        ComputeTurnTelemetry(base, "turn-2",
                             {.active_model = ant_model,
                              .protocol = ProviderProtocol::kAnthropicMessages,
                              .cache_retention = CacheRetention::kLong,
                              .reserve_tokens = 16384,
                              .auto_compaction_enabled = false});
    REQUIRE(t2.context_occupancy.has_value());
    CHECK(t2.context_occupancy->used_tokens == 240);
    CHECK(t2.context_occupancy->max_tokens ==
          std::optional<std::int64_t>{200000});
    CHECK_FALSE(t2.context_occupancy->auto_compact_threshold.has_value());
    CHECK_FALSE(t2.context_occupancy->prompt_cache_ttl_ms.has_value());
    CHECK_FALSE(t2.context_occupancy->prompt_cache_expires_at.has_value());

    // Active-branch ComputeContextOccupancy sees a3 (latest post-compaction).
    const auto branch_occ = ComputeContextOccupancy(
        base, {.active_model = ant_model,
               .protocol = ProviderProtocol::kAnthropicMessages,
               .cache_retention = CacheRetention::kShort,
               .reserve_tokens = 16384,
               .auto_compaction_enabled = true});
    REQUIRE(branch_occ.has_value());
    CHECK(branch_occ->used_tokens == 240);
    CHECK(branch_occ->auto_compact_threshold ==
          std::optional<std::int64_t>{183616});

    // TurnTelemetryUpdated patch algebra preserves exact equality.
    ReadModelBase patched = ApplyReadModelPatch(
        ReadModelBase{},
        ReadModelPatch{
            1, TurnTelemetryUpdated{.context_occupancy = t1.context_occupancy,
                                    .turn_telemetry = t1}});
    CHECK(patched.context_occupancy == t1.context_occupancy);
    CHECK(patched.turn_telemetry == t1);
  }

  SUBCASE("turn_id, prompt_dropped projection, and ActiveBranchHasTurn") {
    ReadModelBase base;
    const std::vector<ReadModelPatch> ps{
        {1, PromptAdmitted{.prompt = "hello", .turn_id = "turn-1"}},
        {2, RecordAppended{"u1", "", UserPromptRecord{"hello"},
                           "2026-03-01T10:00:00.000Z", "turn-1"}},
        {3, RunFinished{RunOutcome::kCompleted, "", "", FinishReason::kStop,
                        "turn-1", false}},
        {4, PromptAdmitted{.prompt = "dropped", .turn_id = "turn-2"}},
        {5, RunFinished{RunOutcome::kAborted, "Cancelled", "aborted",
                        FinishReason::kStop, "turn-2", true}},
    };
    const auto mid = ApplyReadModelPatches(base, std::span{ps}.first(2));
    REQUIRE(mid.has_value());
    CHECK(mid->active_turn_id == "turn-1");
    CHECK(ActiveBranchHasTurn(*mid, "turn-1"));

    const auto after_drop = ApplyReadModelPatches(base, ps);
    REQUIRE(after_drop.has_value());
    CHECK(after_drop->active_turn_id.empty());
    CHECK(after_drop->last_turn_id == "turn-2");
    CHECK(after_drop->last_prompt_dropped);
    CHECK(ActiveBranchHasTurn(*after_drop, "turn-1"));
    CHECK_FALSE(ActiveBranchHasTurn(*after_drop, "turn-2"));

    const auto replaced = ApplyReadModelPatch(
        *after_drop, {6, SessionReplaced{.reason = "new", .session_id = "s2"}});
    CHECK(replaced.active_turn_id.empty());
    CHECK(replaced.last_turn_id.empty());
    CHECK_FALSE(replaced.last_prompt_dropped);
  }

  SUBCASE("live AssistantToolCallDelta accumulates and clears on turn commit") {
    ReadModelBase base;
    const std::vector<ReadModelPatch> ps{
        {1, PromptAdmitted{.prompt = "call tool", .turn_id = "turn-tc"}},
        {2, AssistantToolCallDelta{.index = 0,
                                   .id = "tc_1",
                                   .name = "read",
                                   .arguments_delta = R"({"pa)"}},
        {3, AssistantToolCallDelta{.index = 0,
                                   .arguments_delta = R"(th":"a.txt"})"}},
        {4, AssistantToolCallDelta{.index = 1,
                                   .id = "tc_2",
                                   .name = "grep",
                                   .arguments_delta = R"({"pattern":"x"})"}},
    };
    const auto mid = ApplyReadModelPatches(base, ps);
    REQUIRE(mid.has_value());
    REQUIRE(mid->streaming_tool_calls.size() == 2U);
    CHECK(mid->streaming_tool_calls[0].id == "tc_1");
    CHECK(mid->streaming_tool_calls[0].name == "read");
    CHECK(mid->streaming_tool_calls[0].arguments_json == R"({"path":"a.txt"})");
    CHECK(mid->streaming_tool_calls[1].id == "tc_2");
    CHECK(mid->streaming_tool_calls[1].name == "grep");

    const auto committed = ApplyReadModelPatch(
        *mid, {5, RecordAppended{"a1", "", AssistantTurnRecord{.text = "ok"}}});
    CHECK(committed.streaming_tool_calls.empty());
  }

  SUBCASE(
      "planning patches, branch replay, abort rollback, and metadata_only "
      "snapshot projection") {
    ReadModelBase base;
    const std::string todo_json =
        R"({"kind":"todo_list","explanation":"Kickoff","items":[{"id":"t1","text":"Analyze","status":"completed"},{"text":"Build","status":"in_progress"}]})";
    const std::string plan_json =
        R"({"kind":"proposed_plan","plan_id":"call_p1","title":"Phase 1","plan_markdown":"# Plan\n- Step 1\n"})";
    const std::vector<ReadModelPatch> ps{
        {1, PromptAdmitted{.prompt = "plan", .turn_id = "turn-p1"}},
        {2,
         TodoListUpdated{
             .explanation = "Kickoff",
             .items = {{.id = "t1", .text = "Analyze", .status = "completed"},
                       {.text = "Build", .status = "in_progress"}}}},
        {3, ToolCompleted{"call_t1", "r1", "",
                          ToolExecutionRecord{.tool_call_id = "call_t1",
                                              .tool_name = "update_todo",
                                              .success = true,
                                              .content = "Updated",
                                              .details_json = todo_json},
                          "2026-03-01T10:00:01.000Z", "turn-p1"}},
        {4, ProposedPlanDelta{.plan_id = "call_p1",
                              .title = "Phase 1",
                              .markdown_delta = "# Plan\n",
                              .plan_markdown = "# Plan\n",
                              .streaming = true}},
        {5, ProposedPlanDelta{.plan_id = "call_p1",
                              .title = "Phase 1",
                              .markdown_delta = "- Step 1\n",
                              .plan_markdown = "# Plan\n- Step 1\n",
                              .streaming = true}},
        {6, ToolCompleted{"call_p1", "r2", "r1",
                          ToolExecutionRecord{.tool_call_id = "call_p1",
                                              .tool_name = "propose_plan",
                                              .success = true,
                                              .content = "Captured",
                                              .details_json = plan_json},
                          "2026-03-01T10:00:02.000Z", "turn-p1"}},
        {7, ProposedPlanCommitted{.plan_id = "call_p1",
                                  .title = "Phase 1",
                                  .plan_markdown = "# Plan\n- Step 1\n",
                                  .streaming = false}},
        {8, RunFinished{RunOutcome::kCompleted, "", "", FinishReason::kStop,
                        "turn-p1", false}},
    };

    const auto streaming_state =
        ApplyReadModelPatches(base, std::span{ps}.first(5));
    REQUIRE(streaming_state.has_value());
    REQUIRE(streaming_state->todo_list.has_value());
    CHECK(streaming_state->todo_list->explanation == "Kickoff");
    REQUIRE(streaming_state->todo_list->items.size() == 2U);
    CHECK(streaming_state->todo_list->items[0].id == "t1");
    CHECK(streaming_state->todo_list->items[1].status == "in_progress");
    REQUIRE(streaming_state->proposed_plan.has_value());
    CHECK(streaming_state->proposed_plan->plan_id == "call_p1");
    CHECK(streaming_state->proposed_plan->title == "Phase 1");
    CHECK(streaming_state->proposed_plan->plan_markdown ==
          "# Plan\n- Step 1\n");
    CHECK(streaming_state->proposed_plan->streaming);

    const auto committed = ApplyReadModelPatches(base, ps);
    REQUIRE(committed.has_value());
    REQUIRE(committed->proposed_plan.has_value());
    CHECK_FALSE(committed->proposed_plan->streaming);

    // Uncommitted streaming delta reverts to last committed plan on
    // RunFinished.
    const auto mid_abort = ApplyReadModelPatch(
        *committed, {9, ProposedPlanDelta{.plan_id = "call_p2",
                                          .title = "Draft 2",
                                          .markdown_delta = "# Draft",
                                          .plan_markdown = "# Draft",
                                          .streaming = true}});
    REQUIRE(mid_abort.proposed_plan.has_value());
    CHECK(mid_abort.proposed_plan->plan_id == "call_p2");
    CHECK(mid_abort.proposed_plan->streaming);
    const auto after_abort = ApplyReadModelPatch(
        mid_abort, {10, RunFinished{RunOutcome::kAborted, "Cancelled", "stop",
                                    FinishReason::kStop, "turn-p2", false}});
    REQUIRE(after_abort.proposed_plan.has_value());
    CHECK(after_abort.proposed_plan->plan_id == "call_p1");
    CHECK_FALSE(after_abort.proposed_plan->streaming);

    // Branch switch back to r1 clears proposed_plan while keeping todo_list.
    const auto rolled = ApplyReadModelPatch(
        after_abort,
        {11, BranchSwitched{.active_cursor = "r1", .lineage = {"r1"}}});
    CHECK(rolled.todo_list.has_value());
    CHECK_FALSE(rolled.proposed_plan.has_value());

    // Host Protocol metadata_only snapshot projects todo_list and
    // proposed_plan.
    const std::string meta_wire = pike::cli::EncodeHostSnapshotEvent(
        *committed, pike::frontend::HistoryProjection::kMetadataOnly);
    const auto meta_doc = pike::json::Parse(meta_wire);
    REQUIRE(meta_doc.has_value());
    const auto* snap_obj = meta_doc->GetObject("snapshot");
    REQUIRE(snap_obj != nullptr);
    const auto* todo_val = snap_obj->find("todo_list") != snap_obj->end()
                               ? &snap_obj->at("todo_list")
                               : nullptr;
    REQUIRE(todo_val != nullptr);
    CHECK(todo_val->GetString("explanation") == "Kickoff");
    const auto* plan_val = snap_obj->find("proposed_plan") != snap_obj->end()
                               ? &snap_obj->at("proposed_plan")
                               : nullptr;
    REQUIRE(plan_val != nullptr);
    CHECK(plan_val->GetString("plan_id") == "call_p1");
    CHECK(plan_val->GetBool("streaming") == false);

    // Empty session emits explicit null for todo_list and proposed_plan.
    const std::string empty_wire = pike::cli::EncodeHostSnapshotEvent(
        base, pike::frontend::HistoryProjection::kMetadataOnly);
    const auto empty_doc = pike::json::Parse(empty_wire);
    REQUIRE(empty_doc.has_value());
    const auto* empty_snap = empty_doc->GetObject("snapshot");
    REQUIRE(empty_snap != nullptr);
    REQUIRE(empty_snap->contains("todo_list"));
    CHECK(empty_snap->at("todo_list").IsNull());
    REQUIRE(empty_snap->contains("proposed_plan"));
    CHECK(empty_snap->at("proposed_plan").IsNull());

    // Host Protocol patch serialization for all three planning patches.
    const auto todo_ev =
        pike::json::Parse(pike::cli::EncodeHostPatchEvent(ps[1]));
    REQUIRE(todo_ev.has_value());
    const auto* todo_patch = todo_ev->GetObject("patch");
    REQUIRE(todo_patch != nullptr);
    CHECK(todo_patch->at("kind").AsString() != nullptr);
    CHECK(*todo_patch->at("kind").AsString() == "todo_list_updated");

    const auto delta_ev =
        pike::json::Parse(pike::cli::EncodeHostPatchEvent(ps[3]));
    REQUIRE(delta_ev.has_value());
    const auto* delta_patch = delta_ev->GetObject("patch");
    REQUIRE(delta_patch != nullptr);
    CHECK(*delta_patch->at("kind").AsString() == "proposed_plan_delta");
    CHECK(*delta_patch->at("plan_id").AsString() == "call_p1");
    CHECK(*delta_patch->at("markdown_delta").AsString() == "# Plan\n");
    CHECK(*delta_patch->at("plan_markdown").AsString() == "# Plan\n");
    CHECK(delta_patch->at("streaming").AsBool() == true);

    const auto commit_ev =
        pike::json::Parse(pike::cli::EncodeHostPatchEvent(ps[6]));
    REQUIRE(commit_ev.has_value());
    const auto* commit_patch = commit_ev->GetObject("patch");
    REQUIRE(commit_patch != nullptr);
    CHECK(*commit_patch->at("kind").AsString() == "proposed_plan_committed");
    CHECK(*commit_patch->at("plan_id").AsString() == "call_p1");
    CHECK(commit_patch->at("streaming").AsBool() == false);
  }

  SUBCASE(
      "extended BranchSwitched and SessionReplaced patches synchronize full "
      "branch state and encode over Host Protocol") {
    ReadModelBase base{
        .revision = 10,
        .session_name = "Future Branch",
        .provider = "openai",
        .model = "gpt-5",
        .thinking_level = "high",
        .active_cursor = "r2",
        .lineage = {"r1", "r2"},
        .plan_mode = true,
        .todo_list = TodoListState{.explanation = "future",
                                   .items = {{.id = "1",
                                              .text = "future task",
                                              .status = "pending"}}},
        .proposed_plan = ProposedPlanState{.plan_id = "call_future",
                                           .title = "Future Plan",
                                           .plan_markdown = "# Future",
                                           .streaming = false},
    };
    base.recovery.compaction_count = 3U;

    const ReadModelPatch switch_patch{
        11, BranchSwitched{
                .active_cursor = "r1",
                .lineage = {"r1"},
                .session_name = std::string{"Earlier Branch"},
                .provider = std::string{"anthropic"},
                .model = std::string{"claude-sonnet-4"},
                .thinking_level = std::string{"medium"},
                .plan_mode = false,
                .todo_list = TodoListState{.explanation = "earlier",
                                           .items = {{.id = "0",
                                                      .text = "earlier task",
                                                      .status = "completed"}}},
                .proposed_plan = std::nullopt,
                .has_planning_state = true,
                .compaction_count = 1U,
            }};

    const auto after = ApplyReadModelPatch(base, switch_patch);
    CHECK(after.active_cursor == "r1");
    CHECK(after.session_name == "Earlier Branch");
    CHECK(after.provider == "anthropic");
    CHECK(after.model == "claude-sonnet-4");
    CHECK(after.thinking_level == "medium");
    CHECK_FALSE(after.plan_mode);
    REQUIRE(after.todo_list.has_value());
    CHECK(after.todo_list->explanation ==
          std::optional<std::string>{"earlier"});
    CHECK_FALSE(after.proposed_plan.has_value());
    CHECK(after.recovery.compaction_count == 1U);

    // Wire encoding for BranchSwitched includes all hydrated branch fields.
    const auto bs_ev =
        pike::json::Parse(pike::cli::EncodeHostPatchEvent(switch_patch));
    REQUIRE(bs_ev.has_value());
    const auto* bs_patch = bs_ev->GetObject("patch");
    REQUIRE(bs_patch != nullptr);
    CHECK(*bs_patch->at("kind").AsString() == "branch_switched");
    CHECK(*bs_patch->at("session_name").AsString() == "Earlier Branch");
    CHECK(*bs_patch->at("provider").AsString() == "anthropic");
    CHECK(*bs_patch->at("model").AsString() == "claude-sonnet-4");
    CHECK(*bs_patch->at("thinking_level").AsString() == "medium");
    CHECK(bs_patch->at("plan_mode").AsBool() == false);
    REQUIRE(bs_patch->contains("todo_list"));
    CHECK(bs_patch->at("todo_list").IsObject());
    REQUIRE(bs_patch->contains("proposed_plan"));
    CHECK(bs_patch->at("proposed_plan").IsNull());
    REQUIRE(bs_patch->contains("compaction_count"));
    CHECK(bs_patch->at("compaction_count").AsInt64() == 1);

    // SessionReplaced carries compaction_count into ReadModel and wire JSON.
    const ReadModelPatch replace_patch{12, SessionReplaced{
                                               .reason = "resume",
                                               .session_id = "s2",
                                               .compaction_count = 2U,
                                           }};
    const auto replaced = ApplyReadModelPatch(after, replace_patch);
    CHECK(replaced.recovery.compaction_count == 2U);
    const auto sr_ev =
        pike::json::Parse(pike::cli::EncodeHostPatchEvent(replace_patch));
    REQUIRE(sr_ev.has_value());
    const auto* sr_patch = sr_ev->GetObject("patch");
    REQUIRE(sr_patch != nullptr);
    REQUIRE(sr_patch->contains("compaction_count"));
    CHECK(sr_patch->at("compaction_count").AsInt64() == 2);
  }
}
