#include "ConversationHistory.hpp"
#include "ReadModelBroker.hpp"
#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"

#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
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
using pike::session::ReadModelBroker;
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
      "ordered patches, branch switch, labels, settings, and in-place tail "
      "cap") {
    ReadModelBase base;
    base.session_id = "s-alg";
    base.provider = "anthropic";
    base.model = "claude-sonnet";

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
    CHECK(applied->revision == 18);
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
    CHECK(applied->streaming_text.empty());
    CHECK(applied->active_tools.empty());
    CHECK_FALSE(applied->settled());  // Still has queued prompt 1.

    // Clearing a label removes it.
    const ReadModelBase cleared = ApplyReadModelPatch(
        *applied, {.revision = 19,
                   .payload = RecordAppended{
                       .record_id = "l2",
                       .parent_id = "m1",
                       .record = pike::session::LabelRecord{
                           .target_id = "r1", .label = std::nullopt}}});
    CHECK(cleared.labels.empty());

    // Rejects gaps, duplicates, zero revision, and stale base.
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
    CHECK_FALSE(ApplyReadModelPatches(ahead, patches).has_value());

    // In-place patch avoids copying records and bounds tool tail.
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
    ReadModelBase stepwise = base;
    for (std::uint64_t rev = 1; rev <= 60; ++rev) {
      ReadModelPatch p{.revision = rev,
                       .payload = AssistantTextDelta{.text = "x"}};
      switch (rng() % 4) {
        case 0:
          p.payload = AssistantTextDelta{.text = "t"};
          break;
        case 1:
          p.payload = AssistantReasoningDelta{.text = "r"};
          break;
        case 2:
          p.payload = QueuedPromptsChanged{
              .prompts = {QueuedPrompt{.id = rev, .text = "m"}}};
          break;
        default:
          p.payload = RunFinished{.outcome = RunOutcome::kCompleted};
          break;
      }
      stepwise = ApplyReadModelPatch(stepwise, p);
      patches.push_back(std::move(p));
    }
    const auto replayed = ApplyReadModelPatches(base, patches);
    REQUIRE(replayed.has_value());
    CHECK(*replayed == stepwise);
  }
}

TEST_CASE(
    "ReadModelBroker and ReadModelSubscription: live-only, re-entrancy, and "
    "teardown") {
  SUBCASE(
      "live-only subscriptions hoard zero events; queued subscriber "
      "converges") {
    ReadModelBase initial;
    initial.session_id = "s-broker";
    ReadModelBroker broker{initial, 32};

    std::size_t live_zero = 0;
    std::size_t live_sentinel = 0;
    const auto id0 =
        broker.Subscribe(0, [&](const ReadModelEvent&) { ++live_zero; });
    const auto id1 =
        broker.Subscribe(pike::session::kLiveOnlySubscription,
                         [&](const ReadModelEvent&) { ++live_sentinel; });
    const auto poll_id = broker.Subscribe(0, {});

    CHECK(broker.PendingEventCount(id0) == 0);
    CHECK(broker.PendingEventCount(id1) == 0);
    CHECK(broker.PendingEventCount(poll_id) == 1);

    for (int i = 0; i < 15; ++i)
      broker.Publish(AssistantTextDelta{.text = "k"});
    CHECK(live_zero == 16);
    CHECK(live_sentinel == 16);
    CHECK(broker.PendingEventCount(id0) == 0);
    CHECK(broker.Drain(id0).empty());

    MirroredStream mirrored;
    mirrored.Ingest(broker.Drain(poll_id));
    CHECK(mirrored.failure.empty());
    CHECK(mirrored.bases == 1);
    CHECK(mirrored.state == broker.State());
  }

  SUBCASE(
      "nested/re-entrant observer & subscription RAII surviving coordinator "
      "teardown") {
    pike::EventLoop loop;
    pike::tools::ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
    pike::ai::MockScript script;
    script.turns = {pike::test::TextTurn("one"), pike::test::TextTurn("two")};
    pike::ai::MockAdapter adapter{std::move(script)};
    pike::session::ConversationHistory history{"s-sub-raii"};

    pike::session::ReadModelSubscription outliving;
    {
      pike::session::SessionCoordinator coord{
          loop, adapter, pipeline, history, {.model = "mock-model"}};

      MirroredStream nested_mirror;
      pike::session::ReadModelSubscription nested;
      bool started_next = false;
      auto outer = coord.Subscribe(64, [&](const ReadModelEvent& ev) {
        if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
          if (std::holds_alternative<RunFinished>(p->payload) &&
              !started_next) {
            started_next = true;
            nested = coord.Subscribe(64, [&](const ReadModelEvent& nev) {
              nested_mirror.Ingest({nev});
            });
            CHECK(coord.Submit(SessionCommand{SubmitPrompt{"second"}})
                      .has_value());
          }
        }
      });
      REQUIRE(
          pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"first"})
              .has_value());
      CHECK(nested_mirror.failure.empty());
      CHECK(nested_mirror.state == coord.Snapshot());
      nested.Reset();
      outer.Reset();

      int scoped_hits = 0;
      {
        auto scoped =
            coord.Subscribe(64, [&](const ReadModelEvent&) { ++scoped_hits; });
        CHECK(scoped_hits == 1);
      }
      outliving = coord.Subscribe(64);
      CHECK(scoped_hits == 1);
    }
    CHECK(outliving.Drain().empty());
    CHECK_FALSE(outliving.overflowed());
  }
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
