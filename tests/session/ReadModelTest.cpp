#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"

#include <doctest/doctest.h>

#include <pike/ai/ModelRuntime.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::session::ActiveToolExecution;
using pike::session::ApplyReadModelPatch;
using pike::session::ApplyReadModelPatches;
using pike::session::ApplyReadModelPatchInPlace;
using pike::session::AssistantReasoningDelta;
using pike::session::AssistantTextDelta;
using pike::session::AssistantTurnRecord;
using pike::session::BranchSwitched;
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionStarted;
using pike::session::PromptAdmitted;
using pike::session::PromptDelivery;
using pike::session::QueuedPrompt;
using pike::session::QueuedPromptsChanged;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::ReadRecord;
using pike::session::ReadToolStream;
using pike::session::RecordAppended;
using pike::session::RecoveryPhase;
using pike::session::RecoveryRetryCountdown;
using pike::session::RecoveryRetryScheduled;
using pike::session::RecoveryRetryStarted;
using pike::session::RunFinished;
using pike::session::RunOutcome;
using pike::session::SessionClosed;
using pike::session::SessionCommand;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::ToolCompleted;
using pike::session::ToolExecutionRecord;
using pike::session::ToolOutputDelta;
using pike::session::ToolProgressUpdated;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;

struct MirroredStream {
  bool has_base{false};
  std::size_t bases{0};
  std::string failure{};
  ReadModelBase state{};

  void Ingest(const std::vector<ReadModelEvent>& events) {
    for (const ReadModelEvent& event : events) {
      if (const auto* base = std::get_if<ReadModelBase>(&event)) {
        ++bases;
        has_base = true;
        state = *base;
        continue;
      }
      const ReadModelPatch& patch = std::get<ReadModelPatch>(event);
      if (!has_base) {
        failure = "patch before Base";
        return;
      }
      if (patch.revision != state.revision + 1) {
        failure = "revision gap";
        return;
      }
      state = ApplyReadModelPatch(state, patch);
    }
  }
};

}  // namespace

TEST_CASE(
    "ReadModel: patch algebra, validation, branch switch, recovery, queues, "
    "and terminal transitions") {
  SUBCASE(
      "streams assistant and tool activity until the tool result is "
      "committed") {
    ReadModelBase base;
    const std::vector<ReadModelPatch> patches{
        {.revision = 1, .payload = PromptAdmitted{.prompt = "hello"}},
        {.revision = 2,
         .payload =
             RecordAppended{.record_id = "r1",
                            .parent_id = "",
                            .record = UserPromptRecord{.text = "hello"}}},
        {.revision = 3, .payload = AssistantReasoningDelta{.text = "think"}},
        {.revision = 4, .payload = AssistantTextDelta{.text = "hi"}},
        {.revision = 5,
         .payload =
             ToolStarted{.tool = ActiveToolExecution{.tool_call_id = "t1",
                                                     .tool_name = "bash"}}},
        {.revision = 6,
         .payload = ToolOutputDelta{.tool_call_id = "t1",
                                    .stream = ReadToolStream::kStdout,
                                    .text = "out\n"}},
        {.revision = 7,
         .payload =
             ToolCompleted{.tool_call_id = "t1",
                           .record_id = "r2",
                           .parent_id = "r1",
                           .record = ToolExecutionRecord{.tool_call_id = "t1",
                                                         .tool_name = "bash",
                                                         .success = true,
                                                         .content = "out\n"},
                           .timestamp = "2026-03-01T10:00:02.000Z"}},
    };
    const auto live = ApplyReadModelPatches(base, std::span{patches}.first(6));
    REQUIRE(live.has_value());
    CHECK(live->status == SessionStatus::kRunning);
    CHECK(live->streaming_reasoning == "think");
    CHECK(live->streaming_text == "hi");
    REQUIRE(live->active_tools.size() == 1);
    CHECK(live->active_tools.front().tool_call_id == "t1");
    CHECK(live->active_tools.front().stdout_tail == "out\n");
    const auto applied = ApplyReadModelPatches(base, patches);
    REQUIRE(applied.has_value());
    CHECK(applied->active_cursor == "r2");
    CHECK(applied->streaming_text == "hi");
    CHECK(applied->active_tools.empty());
    REQUIRE_FALSE(applied->records.empty());
    const auto* tool =
        std::get_if<ToolExecutionRecord>(&applied->records.back().record);
    REQUIRE(tool != nullptr);
    CHECK(tool->success);
    CHECK(tool->content == "out\n");
  }

  SUBCASE(
      "active tool progress updates project latest progress onto active tools "
      "and ignore unknown or completed calls") {
    ReadModelBase base;
    const std::vector<ReadModelPatch> patches{
        {.revision = 1, .payload = PromptAdmitted{.prompt = "run script"}},
        {.revision = 2,
         .payload = ToolProgressUpdated{.tool_call_id = "orphan_before",
                                        .progress_json = R"({"calls":[]})"}},
        {.revision = 3,
         .payload =
             ToolStarted{.tool = ActiveToolExecution{.tool_call_id = "cm_1",
                                                     .tool_name = "codemode",
                                                     .arguments_json =
                                                         R"({"code":"1+1"})"}}},
        {.revision = 4,
         .payload =
             ToolProgressUpdated{
                 .tool_call_id = "cm_1",
                 .progress_json =
                     R"({"nested_calls_total":1,"calls":[{"id":1,"name":"read","status":"running"}]})"}},
        {.revision = 5,
         .payload =
             ToolProgressUpdated{
                 .tool_call_id = "cm_1",
                 .progress_json =
                     R"({"nested_calls_total":1,"calls":[{"id":1,"name":"read","status":"ok","duration_ms":4}]})"}},
        {.revision = 6,
         .payload =
             ToolCompleted{
                 .tool_call_id = "cm_1",
                 .record_id = "r_cm_1",
                 .parent_id = "",
                 .record =
                     ToolExecutionRecord{
                         .tool_call_id = "cm_1",
                         .tool_name = "codemode",
                         .success = true,
                         .content = "2",
                         .details_json = R"({"script_stop":"completed"})"}}},
        {.revision = 7,
         .payload = ToolProgressUpdated{.tool_call_id = "cm_1",
                                        .progress_json = R"({"late":true})"}},
    };

    const auto before_start =
        ApplyReadModelPatches(base, std::span{patches}.first(2));
    REQUIRE(before_start.has_value());
    CHECK(before_start->active_tools.empty());

    const auto mid_first =
        ApplyReadModelPatches(base, std::span{patches}.first(4));
    REQUIRE(mid_first.has_value());
    REQUIRE(mid_first->active_tools.size() == 1U);
    CHECK(mid_first->active_tools[0].tool_call_id == "cm_1");
    CHECK(mid_first->active_tools[0].progress_json.find("\"running\"") !=
          std::string::npos);

    const auto mid_second =
        ApplyReadModelPatches(base, std::span{patches}.first(5));
    REQUIRE(mid_second.has_value());
    REQUIRE(mid_second->active_tools.size() == 1U);
    CHECK(mid_second->active_tools[0].progress_json.find("\"ok\"") !=
          std::string::npos);
    CHECK(mid_second->active_tools[0].progress_json.find("\"running\"") ==
          std::string::npos);

    const auto final_state = ApplyReadModelPatches(base, patches);
    REQUIRE(final_state.has_value());
    CHECK(final_state->active_tools.empty());

    ReadModelBase in_place = base;
    for (const ReadModelPatch& p : patches) {
      ApplyReadModelPatchInPlace(in_place, p);
    }
    CHECK(in_place == *final_state);
  }

  SUBCASE(
      "finishing a run clears transient activity and leaves queued work "
      "visible") {
    ReadModelBase base;
    base.revision = 7;
    base.status = SessionStatus::kRunning;
    base.streaming_text = "hi";
    const std::vector<ReadModelPatch> patches{
        {.revision = 8,
         .payload = RecoveryRetryScheduled{.attempt = 1,
                                           .budget = 2,
                                           .delay_ms = 50,
                                           .remaining_ms = 50,
                                           .error_code = "RateLimited"}},
        {.revision = 9,
         .payload = RecoveryRetryCountdown{.attempt = 1, .remaining_ms = 25}},
        {.revision = 10, .payload = RecoveryRetryStarted{.attempt = 1}},
        {.revision = 11, .payload = CompactionStarted{.reason = "proactive"}},
        {.revision = 12,
         .payload = QueuedPromptsChanged{.prompts = {QueuedPrompt{
                                             .id = 1,
                                             .delivery = PromptDelivery::kSteer,
                                             .text = "steer"}}}},
        {.revision = 13,
         .payload = RunFinished{.outcome = RunOutcome::kCompleted}},
    };
    const auto backoff =
        ApplyReadModelPatches(base, std::span{patches}.first(2));
    REQUIRE(backoff.has_value());
    CHECK(backoff->recovery.phase ==
          pike::session::RecoveryPhase::kRetryScheduled);
    CHECK(backoff->recovery.retry_attempt == 1);
    CHECK(backoff->recovery.retry_remaining_ms == 25);
    CHECK(backoff->streaming_text.empty());
    const auto retry = ApplyReadModelPatch(*backoff, patches[2]);
    CHECK(retry.recovery.phase == pike::session::RecoveryPhase::kIdle);
    const auto compacting = ApplyReadModelPatch(retry, patches[3]);
    CHECK(compacting.recovery.phase ==
          pike::session::RecoveryPhase::kCompacting);
    const auto applied = ApplyReadModelPatches(base, patches);
    REQUIRE(applied.has_value());
    CHECK(applied->revision == patches.back().revision);
    CHECK(applied->streaming_text.empty());
    CHECK(applied->active_tools.empty());
    CHECK(applied->recovery.phase == pike::session::RecoveryPhase::kIdle);
    CHECK_FALSE(applied->settled());
    REQUIRE(applied->queued_prompts.size() == 1);
    CHECK(applied->queued_prompts.front().text == "steer");
  }

  SUBCASE(
      "switches branch, labels a record, and applies model and resource "
      "settings") {
    ReadModelBase base;
    base.revision = 13;
    base.records.push_back(
        {.id = "r1", .record = UserPromptRecord{.text = "hello"}});
    pike::config::Settings updated;
    updated.tui.hide_thinking_block = true;
    updated.tui.fullscreen_scrollbar = "always";
    updated.steering_mode = pike::config::QueueDeliveryMode::kAll;
    updated.follow_up_mode = pike::config::QueueDeliveryMode::kAll;
    updated.compaction.enabled = false;
    updated.retry.enabled = false;
    pike::session::ReadResources reloaded;
    reloaded.reload_generation = 2;
    reloaded.settings = updated;

    const std::vector<ReadModelPatch> patches{
        {.revision = 14,
         .payload = BranchSwitched{.active_cursor = "r1", .lineage = {"r1"}}},
        {.revision = 15,
         .payload = RecordAppended{.record_id = "l1",
                                   .parent_id = "r1",
                                   .record =
                                       pike::session::LabelRecord{
                                           .target_id = "r1", .label = "v1"},
                                   .timestamp = "2026-03-01T10:00:03.000Z"}},
        {.revision = 16,
         .payload = RecordAppended{.record_id = "m1",
                                   .parent_id = "l1",
                                   .record =
                                       pike::session::ModelChangeRecord{
                                           .provider = "openai",
                                           .model_id = "gpt-5"}}},
        {.revision = 17,
         .payload =
             pike::session::SessionSettingsChanged{
                 .session_locator = "/tmp/s.jsonl", .user_settings = updated}},
        {.revision = 18,
         .payload = pike::session::ResourcesReloaded{.resources = reloaded,
                                                     .thinking_level = "high"}},
    };
    const auto applied = ApplyReadModelPatches(base, patches);
    REQUIRE(applied.has_value());
    CHECK(applied->revision == patches.back().revision);
    CHECK(applied->active_cursor == "m1");
    CHECK(applied->provider == "openai");
    CHECK(applied->model == "gpt-5");
    CHECK(applied->thinking_level == "high");
    CHECK(applied->session_locator == "/tmp/s.jsonl");
    CHECK(applied->steering_mode == "all");
    CHECK(applied->follow_up_mode == "all");
    CHECK_FALSE(applied->auto_compaction_enabled);
    CHECK_FALSE(applied->auto_retry_enabled);
    REQUIRE(applied->labels.size() == 1);
    CHECK(applied->labels[0].label == "v1");
    // Clearing a label removes it.
    const ReadModelBase cleared = ApplyReadModelPatch(
        *applied, {.revision = 19,
                   .payload = RecordAppended{
                       .record_id = "l2",
                       .parent_id = "m1",
                       .record = pike::session::LabelRecord{
                           .target_id = "r1", .label = std::nullopt}}});
    CHECK(cleared.labels.empty());
  }

  SUBCASE("rejects zero, duplicate, gapped, and stale revisions") {
    ReadModelBase base;
    const ReadModelPatch first{.revision = 1,
                               .payload = AssistantTextDelta{.text = "first"}};
    const ReadModelPatch duplicate[]{first, first};
    CHECK_FALSE(ApplyReadModelPatches(base, duplicate).has_value());
    CHECK_FALSE(
        ApplyReadModelPatches(
            base,
            std::span<const ReadModelPatch>{std::vector<ReadModelPatch>{
                {.revision = 2, .payload = AssistantTextDelta{.text = "x"}}}})
            .has_value());
    CHECK_FALSE(
        ApplyReadModelPatches(
            base,
            std::span<const ReadModelPatch>{std::vector<ReadModelPatch>{
                {.revision = 0, .payload = AssistantTextDelta{.text = "x"}}}})
            .has_value());
    ReadModelBase ahead = base;
    ahead.revision = 5;
    CHECK_FALSE(ApplyReadModelPatches(ahead, std::span{&first, 1}).has_value());
  }

  SUBCASE(
      "in-place output updates retain history storage and cap the visible tool "
      "tail") {
    ReadModelBase inplace;
    inplace.records.push_back(
        {.id = "r0", .record = UserPromptRecord{.text = "hi"}});
    const ReadRecord* ptr = inplace.records.data();
    ApplyReadModelPatchInPlace(
        inplace, {.revision = 1, .payload = AssistantTextDelta{.text = "a"}});
    ApplyReadModelPatchInPlace(
        inplace, {.revision = 2,
                  .payload = ToolStarted{
                      .tool = {.tool_call_id = "t1", .tool_name = "bash"}}});
    ApplyReadModelPatchInPlace(
        inplace,
        {.revision = 3,
         .payload = ToolOutputDelta{
             .tool_call_id = "t1",
             .stream = ReadToolStream::kStdout,
             .text = std::string(pike::session::kToolTailBytes + 512, 'a') +
                     "TAIL"}});
    ApplyReadModelPatchInPlace(
        inplace, {.revision = 4,
                  .payload = ToolOutputDelta{.tool_call_id = "t1",
                                             .stream = ReadToolStream::kStdout,
                                             .text = "+END"}});
    CHECK(inplace.records.data() == ptr);
    REQUIRE(inplace.active_tools.size() == 1);
    CHECK(inplace.active_tools[0].stdout_tail.size() ==
          pike::session::kToolTailBytes);
    CHECK(inplace.active_tools[0].stdout_tail.ends_with("TAIL+END"));
  }

  SUBCASE("terminal transitions: failed, aborted, completed, and closed") {
    ReadModelBase running;
    running.status = SessionStatus::kRunning;
    running.streaming_text = "partial";
    running.last_error_message = "old";

    const ReadModelBase failed = ApplyReadModelPatch(
        running, {.revision = 1,
                  .payload = RunFinished{.outcome = RunOutcome::kError,
                                         .error_code = "NetworkError",
                                         .error_message = "boom"}});
    CHECK(failed.streaming_text.empty());
    CHECK(failed.last_error_message == "boom");

    const ReadModelBase aborted = ApplyReadModelPatch(
        running, {.revision = 1,
                  .payload = RunFinished{.outcome = RunOutcome::kAborted,
                                         .error_code = "Cancelled"}});
    CHECK(aborted.streaming_text.empty());
    CHECK(aborted.last_error_message.empty());

    const ReadModelBase ok = ApplyReadModelPatch(
        failed, {.revision = 2,
                 .payload = RunFinished{.outcome = RunOutcome::kCompleted}});
    CHECK(ok.last_error_message.empty());

    const ReadModelBase closed = ApplyReadModelPatch(
        running, {.revision = 1, .payload = SessionClosed{}});
    CHECK(closed.status == SessionStatus::kClosed);
    CHECK(closed.settled());
  }

  SUBCASE("fixed-seed randomized patch stream replays deterministically") {
    std::mt19937 rng{0x50494B45U};
    ReadModelBase base;
    base.session_id = "s-seed";
    std::vector<ReadModelPatch> patches;
    ReadModelBase expected = base;
    for (std::uint64_t rev = 1; rev <= 60; ++rev) {
      ReadModelPatch patch{.revision = rev};
      switch (rng() % 5) {
        case 0:
          patch.payload = AssistantTextDelta{.text = "t"};
          expected.streaming_text += 't';
          break;
        case 1:
          patch.payload = AssistantReasoningDelta{.text = "r"};
          expected.streaming_reasoning += 'r';
          break;
        case 2:
          patch.payload = QueuedPromptsChanged{
              .prompts = {QueuedPrompt{.id = rev, .text = "m"}}};
          expected.queued_prompts = {{.id = rev, .text = "m"}};
          break;
        case 3:
          patch.payload = PromptAdmitted{.prompt = "next"};
          expected.status = SessionStatus::kRunning;
          expected.streaming_text.clear();
          expected.streaming_reasoning.clear();
          break;
        default:
          patch.payload = RunFinished{.outcome = RunOutcome::kCompleted};
          expected.status = SessionStatus::kIdle;
          expected.streaming_text.clear();
          expected.streaming_reasoning.clear();
          break;
      }
      ++expected.revision;
      patches.push_back(std::move(patch));

      // Check every prefix so a later run or queue change cannot mask a bad
      // intermediate state.
      CAPTURE(rev);
      const auto replayed = ApplyReadModelPatches(base, patches);
      REQUIRE(replayed.has_value());
      if (!replayed.has_value()) break;
      CHECK(replayed->revision == expected.revision);
      CHECK(replayed->streaming_text == expected.streaming_text);
      CHECK(replayed->streaming_reasoning == expected.streaming_reasoning);
      CHECK(replayed->queued_prompts == expected.queued_prompts);
      CHECK(replayed->status == expected.status);
    }
  }
}

TEST_CASE(
    "ReadModelSubscription: nested re-entrant observer and RAII surviving "
    "coordinator teardown") {
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  pike::ai::MockScript script;
  script.turns = {pike::test::TextTurn("one"), pike::test::TextTurn("two")};
  auto models = pike::ai::ModelRuntime::CreateMock(std::move(script));

  pike::session::ReadModelSubscription outliving;
  {
    auto owned = pike::test::OpenInMemorySession(
        loop, models, pipeline, "s-sub-raii", {.model = "mock-model"});
    auto& coord = *owned;

    MirroredStream nested_mirror;
    pike::session::ReadModelSubscription nested;
    bool started_next = false;
    auto outer = coord.Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (std::holds_alternative<RunFinished>(p->payload) && !started_next) {
          started_next = true;
          nested = coord.Subscribe(
              [&](const ReadModelEvent& nev) { nested_mirror.Ingest({nev}); });
          CHECK(
              coord.Submit(SessionCommand{SubmitPrompt{"second"}}).has_value());
        }
      }
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"first"})
                .has_value());
    CHECK(nested_mirror.failure.empty());
    CHECK(nested_mirror.state == coord.Snapshot());
    nested.Reset();
    outer.Reset();

    int scoped_hits = 0;
    {
      auto scoped =
          coord.Subscribe([&](const ReadModelEvent&) { ++scoped_hits; });
      CHECK(scoped_hits == 1);
    }
    MirroredStream live_mirror;
    auto live = coord.Subscribe(
        [&](const ReadModelEvent& ev) { live_mirror.Ingest({ev}); });
    const auto before_rename = live_mirror.state.revision;
    REQUIRE(coord
                .Submit(SessionCommand{pike::session::SetSessionName{
                    .name = "renamed after unsubscribe"}})
                .has_value());
    CHECK(live_mirror.failure.empty());
    CHECK(live_mirror.state.revision > before_rename);
    CHECK(live_mirror.state.session_name == "renamed after unsubscribe");
    CHECK(scoped_hits == 1);

    outliving = coord.Subscribe({});
  }
  outliving.Reset();
}

TEST_CASE(
    "ReadModel queries: ComputeSessionStats, ExtractLastAssistantText, "
    "Forkable, ResourceCommands") {
  SUBCASE(
      "ComputeSessionStats aggregates off-branch, resets after compaction, and "
      "respects per-model pricing") {
    ReadModelBase base;
    base.records = {
        {.id = "u1", .record = UserPromptRecord{.text = "old"}},
        {.id = "a1",
         .parent_id = "u1",
         .record =
             AssistantTurnRecord{
                 .text = "old reply",
                 .tool_calls =
                     {{.id = "tc1", .name = "read", .arguments = "{}"}},
                 .model = "gemini-flash",
                 .usage = pike::ai::TokenUsage{.input = 1'000'000,
                                               .output = 1'000'000,
                                               .total_tokens = 2'000'000},
                 .stop_reason = "stop"}},
        {.id = "tr1",
         .parent_id = "a1",
         .record =
             ToolExecutionRecord{
                 .tool_call_id = "tc1", .tool_name = "read", .content = "ok"}},
        {.id = "c1",
         .parent_id = "tr1",
         .record =
             CompactionBoundaryRecord{
                 .summary = "sum",
                 .usage =
                     pike::ai::TokenUsage{
                         .input = 300,
                         .output = 50,
                         .total_tokens = 350,
                         .cost = pike::ai::TokenCost{.total = 0.02}}}},
        {.id = "a_aborted",
         .parent_id = "c1",
         .record =
             AssistantTurnRecord{
                 .model = "claude-opus",
                 .usage = pike::ai::TokenUsage{.input = 100'000,
                                               .output = 10'000,
                                               .total_tokens = 110'000},
                 .stop_reason = "aborted"}},
    };
    base.lineage = {"u1", "a1", "tr1", "c1", "a_aborted"};

    const pike::ai::ModelInfo opus{
        .id = "claude-opus",
        .context_window = 200'000,
        .pricing = pike::ai::ModelPricing{.input_per_million = 15.0,
                                          .output_per_million = 75.0}};
    const auto stats = pike::session::ComputeSessionStats(base, opus);
    CHECK(stats.total_tokens == 2'110'350);
    CHECK_FALSE(
        stats.context_tokens.has_value());  // Compaction + aborted => unknown.
    // Only compaction ($0.02) + opus turn ($2.25); gemini-flash is NOT repriced
    // at opus rate!
    CHECK(stats.has_known_cost);
    CHECK(stats.total_cost_usd == doctest::Approx(2.27));

    // Distinguishes unknown pricing vs explicit $0 free vs provider-reported
    // $0.
    ReadModelBase local;
    local.records = {
        {.id = "a1",
         .record = AssistantTurnRecord{
             .text = "hi",
             .model = "local",
             .usage = pike::ai::TokenUsage{.input = 100, .total_tokens = 100},
             .stop_reason = "stop"}}};
    local.lineage = {"a1"};
    CHECK_FALSE(
        pike::session::ComputeSessionStats(
            local, pike::ai::ModelInfo{.id = "local", .pricing = std::nullopt})
            .has_known_cost);
    CHECK(pike::session::ComputeSessionStats(
              local,
              pike::ai::ModelInfo{
                  .id = "local", .pricing = pike::ai::ModelPricing{0, 0, 0, 0}})
              .has_known_cost);
    std::get<AssistantTurnRecord>(local.records[0].record).usage->cost =
        pike::ai::TokenCost{.total = 0.0, .total_from_provider = true};
    CHECK(
        pike::session::ComputeSessionStats(
            local, pike::ai::ModelInfo{.id = "local", .pricing = std::nullopt})
            .has_known_cost);
  }

  SUBCASE(
      "ExtractLastAssistantText, ListForkableUserMessages, and "
      "ListResourceCommands") {
    ReadModelBase base;
    base.records = {
        {.id = "u_off", .record = UserPromptRecord{.text = "off-branch"}},
        {.id = "u_empty", .record = UserPromptRecord{.text = ""}},
        {.id = "u_main", .record = UserPromptRecord{.text = "main"}},
        {.id = "a1",
         .parent_id = "u_main",
         .record = AssistantTurnRecord{.text = "  trimmed \n",
                                       .stop_reason = "stop"}},
        {.id = "a_tool",
         .parent_id = "a1",
         .record =
             AssistantTurnRecord{.text = "  ", .stop_reason = "tool_calls"}},
        {.id = "a_abort",
         .parent_id = "a_tool",
         .record = AssistantTurnRecord{.text = "", .stop_reason = "aborted"}},
    };
    base.lineage = {"u_main", "a1", "a_tool", "a_abort"};
    CHECK(pike::session::ExtractLastAssistantText(base) ==
          std::optional<std::string>{"trimmed"});

    base.records.push_back(
        {.id = "a_blank",
         .parent_id = "a_abort",
         .record = AssistantTurnRecord{.text = "  ", .stop_reason = "stop"}});
    base.lineage.push_back("a_blank");
    CHECK_FALSE(pike::session::ExtractLastAssistantText(base).has_value());

    const auto forkable = pike::session::ListForkableUserMessages(base);
    REQUIRE(forkable.size() == 2);
    CHECK(forkable[0].entry_id == "u_off");
    CHECK(forkable[1].entry_id == "u_main");

    base.resources.prompt_templates = {
        {.name = "review", .file_path = "/r.md"}};
    base.resources.skills = {{.name = "debug", .file_path = "/d.md"}};
    base.resources.enable_skill_commands = true;
    CHECK(pike::session::ListResourceCommands(base).size() == 2);
    base.resources.enable_skill_commands = false;
    CHECK(pike::session::ListResourceCommands(base).size() == 1);
  }
}
