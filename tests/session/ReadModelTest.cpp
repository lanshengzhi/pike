#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include "ConversationHistory.hpp"
#include "ReadModelBroker.hpp"
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "SessionTestHelpers.hpp"
#include "TempSessionDb.hpp"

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
using pike::session::AssistantReasoningDelta;
using pike::session::AssistantTextDelta;
using pike::session::AssistantTurnRecord;
using pike::session::BranchSwitched;
using pike::session::ClearQueuedPrompts;
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionStarted;
using pike::session::InterruptRequested;
using pike::session::PromptAdmitted;
using pike::session::PromptDelivery;
using pike::session::QueuedPrompt;
using pike::session::QueuedPromptsChanged;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::ReadModelPatchPayload;
using pike::session::ReadRecord;
using pike::session::ReadRecoveryState;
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
using pike::session::ToolCallRecord;
using pike::session::ToolCompleted;
using pike::session::ToolExecutionRecord;
using pike::session::ToolOutputDelta;
using pike::session::ToolPhaseChanged;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;

// Replays one subscription's events onto a Base. Any gap, duplicate revision,
// or patch delivered before the snapshot is recorded as a failure: that is the
// "revision is continuous" and "no Base+Patch duplication" contract.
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
        failure = "revision " + std::to_string(patch.revision) +
                  " does not follow " + std::to_string(state.revision);
        return;
      }
      state = ApplyReadModelPatch(state, patch);
    }
  }
};

template <typename T>
std::size_t CountPayload(const std::vector<ReadModelEvent>& log) {
  std::size_t count = 0;
  for (const ReadModelEvent& event : log) {
    if (const auto* patch = std::get_if<ReadModelPatch>(&event);
        patch != nullptr && std::holds_alternative<T>(patch->payload)) {
      ++count;
    }
  }
  return count;
}

pike::ai::MockTurn TextTurn(std::string text) {
  return pike::ai::MockTurn{
      .events = {
          pike::ai::TextDelta{.text = std::move(text)},
          pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop}}};
}

pike::ai::MockTurn ToolTurn(std::string tool_call_id) {
  return pike::ai::MockTurn{
      .events = {pike::ai::ToolCall{.index = 0,
                                    .id = std::move(tool_call_id),
                                    .name = "bash",
                                    .arguments = R"({"command":"true"})"},
                 pike::ai::StreamFinished{
                     .reason = pike::ai::FinishReason::kToolCalls}}};
}

pike::ai::MockTurn ToolBatchTurn(std::size_t calls) {
  pike::ai::MockTurn turn;
  for (std::size_t i = 0; i < calls; ++i) {
    turn.events.push_back(
        pike::ai::ToolCall{.index = i,
                           .id = "c" + std::to_string(i),
                           .name = "bash",
                           .arguments = R"({"command":"true"})"});
  }
  turn.events.push_back(
      pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kToolCalls});
  return turn;
}

// Deterministic palette for the projection replay: one payload of every class
// that mutates the projection, chosen by a fixed-seed generator.
ReadModelPatchPayload SeededPayload(std::mt19937& rng, std::uint64_t step) {
  const std::string tag = "s" + std::to_string(step);
  switch (rng() % 15) {
    case 0:
      return PromptAdmitted{.prompt = "prompt " + tag};
    case 1: {
      std::vector<QueuedPrompt> prompts;
      const std::size_t count = rng() % 4;
      for (std::size_t i = 0; i < count; ++i) {
        prompts.push_back(QueuedPrompt{
            .id = step * 10 + i,
            .delivery = (rng() % 2) == 0 ? PromptDelivery::kSteer
                                         : PromptDelivery::kFollowUp,
            .text = "queued " + tag + "-" + std::to_string(i),
        });
      }
      return QueuedPromptsChanged{.prompts = std::move(prompts)};
    }
    case 2:
      return AssistantTextDelta{.text = "text " + tag};
    case 3:
      return AssistantReasoningDelta{.text = "reason " + tag};
    case 4:
      return RecordAppended{.record_id = "r" + tag,
                            .parent_id = "r-root",
                            .record = UserPromptRecord{.text = tag}};
    case 5:
      return RecordAppended{
          .record_id = "r" + tag,
          .parent_id = "r-root",
          .record = AssistantTurnRecord{
              .text = tag,
              .reasoning = "reasoning",
              .reasoning_signature = "sig",
              .tool_calls = {ToolCallRecord{
                  .id = "c" + tag, .name = "bash", .arguments = "{}"}},
          }};
    case 6:
      return RecordAppended{
          .record_id = "r" + tag,
          .parent_id = "r-root",
          .record = CompactionBoundaryRecord{.summary = "sum " + tag,
                                             .compacted_record_count = 2}};
    case 7:
      return ToolStarted{.tool = ActiveToolExecution{
                             .tool_call_id = "c" + std::to_string(rng() % 3),
                             .tool_name = "bash",
                             .arguments_json = "{}",
                         }};
    case 8: {
      const std::size_t size = (rng() % 2) == 0
                                   ? std::size_t{7}
                                   : pike::session::kToolTailBytes + 13;
      return ToolOutputDelta{
          .tool_call_id = "c" + std::to_string(rng() % 3),
          .stream = (rng() % 2) == 0 ? ReadToolStream::kStdout
                                     : ReadToolStream::kStderr,
          .text = std::string(size, static_cast<char>('a' + (step % 26))),
      };
    }
    case 9:
      return ToolPhaseChanged{.tool_call_id = "c" + std::to_string(rng() % 3),
                              .running = (rng() % 2) == 0};
    case 10:
      return ToolCompleted{
          .tool_call_id = "c" + std::to_string(rng() % 3),
          .record_id = "r" + tag,
          .parent_id = "r-root",
          .record = ToolExecutionRecord{.tool_call_id = "c" + tag,
                                        .tool_name = "bash",
                                        .arguments_json = "{}",
                                        .success = true,
                                        .content = "ok"}};
    case 11:
      return BranchSwitched{.active_cursor = "r" + tag,
                            .lineage = {"r-root", "r" + tag}};
    case 12:
      switch (rng() % 4) {
        case 0:
          return RecoveryRetryScheduled{.attempt = 1,
                                        .budget = 3,
                                        .delay_ms = 100,
                                        .remaining_ms = 100,
                                        .error_code = "RateLimited"};
        case 1:
          return RecoveryRetryCountdown{.attempt = 1, .remaining_ms = 40};
        case 2:
          return RecoveryRetryStarted{.attempt = 1};
        default:
          return CompactionStarted{.error_code = "ContextLengthExceeded",
                                   .compaction_attempt = 1};
      }
    case 13:
      return InterruptRequested{};
    default: {
      // Cycle the three outcomes so the replay covers the terminal projection
      // of each, matching the new three-valued RunFinished shape.
      static constexpr RunOutcome kCycle[3] = {
          RunOutcome::kCompleted, RunOutcome::kAborted, RunOutcome::kError};
      const RunOutcome outcome = kCycle[rng() % 3];
      return RunFinished{.outcome = outcome,
                         .error_code = outcome == RunOutcome::kCompleted
                                           ? std::string{}
                                           : std::string{"RateLimited"},
                         .error_message = outcome == RunOutcome::kCompleted
                                              ? std::string{}
                                              : std::string{"try again later"}};
    }
  }
}

}  // namespace

TEST_CASE(
    "ReadModel: ordered patches transform a Base into the exact live "
    "projection") {
  ReadModelBase base;
  base.session_id = "s-1";

  const std::vector<ReadModelPatch> patches{
      {.revision = 1, .payload = PromptAdmitted{.prompt = "fix it"}},
      {.revision = 2,
       .payload =
           RecordAppended{
               .record_id = "r-1",
               .parent_id = "",
               .record = UserPromptRecord{.text = "fix it"},
           }},
      {.revision = 3, .payload = AssistantTextDelta{.text = "Check"}},
      {.revision = 4, .payload = AssistantTextDelta{.text = "ing."}},
      {.revision = 5,
       .payload =
           RecordAppended{
               .record_id = "r-2",
               .parent_id = "r-1",
               .record =
                   AssistantTurnRecord{
                       .text = "Checking.",
                       .tool_calls = {ToolCallRecord{
                           .id = "c1", .name = "bash", .arguments = "{}"}},
                   },
           }},
      {.revision = 6,
       .payload = ToolStarted{.tool =
                                  ActiveToolExecution{
                                      .tool_call_id = "c1",
                                      .tool_name = "bash",
                                      .arguments_json = "{}",
                                  }}},
      {.revision = 7,
       .payload = ToolOutputDelta{.tool_call_id = "c1",
                                  .stream = ReadToolStream::kStdout,
                                  .text = "first\n"}},
      {.revision = 8,
       .payload = ToolOutputDelta{.tool_call_id = "c1",
                                  .stream = ReadToolStream::kStderr,
                                  .text = "warn\n"}},
      {.revision = 9,
       .payload = ToolPhaseChanged{.tool_call_id = "c1", .running = false}},
      {.revision = 10,
       .payload =
           ToolCompleted{
               .tool_call_id = "c1",
               .record_id = "r-3",
               .parent_id = "r-2",
               .record =
                   ToolExecutionRecord{
                       .tool_call_id = "c1",
                       .tool_name = "bash",
                       .arguments_json = "{}",
                       .success = true,
                       .content = "first\n",
                   },
           }},
      {.revision = 11,
       .payload = RunFinished{.outcome = RunOutcome::kCompleted}},
  };

  const auto applied = ApplyReadModelPatches(base, patches);
  REQUIRE(applied.has_value());
  CHECK(applied->revision == 11);
  CHECK(applied->session_id == "s-1");
  CHECK(applied->status == SessionStatus::kIdle);
  CHECK(applied->prompt == "fix it");
  CHECK(applied->prompt_runs == 1);
  CHECK(applied->streaming_text.empty());
  CHECK(applied->active_tools.empty());
  REQUIRE(applied->records.size() == 3);
  CHECK(applied->records[0].id == "r-1");
  CHECK(applied->records[2].id == "r-3");

  // Applying one patch at a time is identical to applying the whole stream.
  ReadModelBase stepwise = base;
  for (const ReadModelPatch& patch : patches) {
    stepwise = ApplyReadModelPatch(stepwise, patch);
  }
  CHECK(stepwise == *applied);
}

TEST_CASE("ReadModel: a branch switch patch re-points the cursor and lineage") {
  ReadModelBase base;
  base.active_cursor = "r-2";
  base.lineage = {"r-1", "r-2"};
  base.records = {ReadRecord{.id = "r-1"}, ReadRecord{.id = "r-2"}};

  const std::vector<ReadModelPatch> patches{
      {.revision = 1,
       .payload =
           BranchSwitched{
               .active_cursor = "r-1",
               .lineage = {"r-1"},
           }},
  };
  const auto applied = ApplyReadModelPatches(base, patches);
  REQUIRE(applied.has_value());
  CHECK(applied->active_cursor == "r-1");
  CHECK(applied->lineage == std::vector<std::string>{"r-1"});
  // The branched tree itself is unchanged: a switch only re-points the cursor.
  CHECK(applied->records.size() == 2);
  CHECK(applied->status == SessionStatus::kIdle);
}

TEST_CASE("ReadModel: a gapped or stale patch stream is rejected") {
  ReadModelBase base;
  const std::vector<ReadModelPatch> skipped{
      {.revision = 2, .payload = AssistantTextDelta{.text = "x"}}};
  const auto applied = ApplyReadModelPatches(base, skipped);
  CHECK(!applied.has_value());
  CHECK(applied.error().code == pike::ErrorCode::kInvalidArgument);
}

TEST_CASE(
    "ReadModel: recovery retry and compaction state are recoverable from Base "
    "plus Patches") {
  ReadModelBase base;
  const std::vector<ReadModelPatch> patches{
      {.revision = 1, .payload = PromptAdmitted{.prompt = "go"}},
      {.revision = 2, .payload = AssistantTextDelta{.text = "partial"}},
      {.revision = 3,
       .payload = RecoveryRetryScheduled{.attempt = 1,
                                         .budget = 3,
                                         .delay_ms = 200,
                                         .remaining_ms = 200,
                                         .error_code = "RateLimited"}},
      {.revision = 4,
       .payload = RecoveryRetryCountdown{.attempt = 1, .remaining_ms = 50}},
      {.revision = 5, .payload = RecoveryRetryStarted{.attempt = 1}},
      {.revision = 6,
       .payload = CompactionStarted{.error_code = "ContextLengthExceeded"}},
      {.revision = 7,
       .payload =
           RecordAppended{
               .record_id = "r-boundary",
               .parent_id = "",
               .record = CompactionBoundaryRecord{.summary = "small context",
                                                  .compacted_record_count = 2},
           }},
      {.revision = 8,
       .payload = RunFinished{.outcome = RunOutcome::kCompleted}},
  };

  const auto applied = ApplyReadModelPatches(base, patches);
  REQUIRE(applied.has_value());
  CHECK(applied->recovery.phase == RecoveryPhase::kIdle);
  CHECK(applied->recovery.retry_attempt == 1);
  CHECK(applied->recovery.retry_budget == 3);
  CHECK(applied->recovery.retry_delay_ms == 200);
  CHECK(applied->recovery.retry_remaining_ms == 0);
  CHECK(applied->recovery.compaction_count == 1);
  CHECK(applied->recovery.error_code.empty());
  CHECK(applied->streaming_text.empty());

  // While waiting, the Base alone carries everything a late observer needs.
  ReadModelBase waiting = base;
  for (std::size_t i = 0; i < 4; ++i) {
    waiting = ApplyReadModelPatch(waiting, patches[i]);
  }
  CHECK(waiting.recovery.phase == RecoveryPhase::kRetryScheduled);
  CHECK(waiting.recovery.retry_attempt == 1);
  CHECK(waiting.recovery.retry_remaining_ms == 50);
  CHECK(waiting.streaming_text.empty());

  // A failed run keeps the terminal structured code visible.
  const std::vector<ReadModelPatch> failed{
      {.revision = 1,
       .payload = RunFinished{.outcome = RunOutcome::kError,
                              .error_code = "RateLimited",
                              .error_message = "still limited"}},
  };
  const auto failed_base = ApplyReadModelPatches(base, failed);
  REQUIRE(failed_base.has_value());
  CHECK(failed_base->recovery.error_code == "RateLimited");
}

TEST_CASE("ReadModel: live tool output previews keep a bounded tail") {
  ReadModelBase base;
  std::vector<ReadModelPatch> patches{
      {.revision = 1,
       .payload = ToolStarted{.tool =
                                  ActiveToolExecution{
                                      .tool_call_id = "c1",
                                      .tool_name = "bash",
                                  }}},
      {.revision = 2,
       .payload = ToolOutputDelta{.tool_call_id = "c1",
                                  .stream = ReadToolStream::kStdout,
                                  .text = std::string(
                                      pike::session::kToolTailBytes, 'a')}},
      {.revision = 3,
       .payload = ToolOutputDelta{.tool_call_id = "c1",
                                  .stream = ReadToolStream::kStdout,
                                  .text = "TAIL"}},
  };
  const auto applied = ApplyReadModelPatches(base, patches);
  REQUIRE(applied.has_value());
  REQUIRE(applied->active_tools.size() == 1);
  CHECK(applied->active_tools[0].stdout_tail.size() ==
        pike::session::kToolTailBytes);
  CHECK(applied->active_tools[0].stdout_tail.ends_with("TAIL"));
}

TEST_CASE(
    "ReadModel: queued-message patches replay into an exactly settled "
    "projection") {
  using pike::session::PromptDelivery;
  using pike::session::QueuedPrompt;
  using pike::session::QueuedPromptsChanged;

  ReadModelBase base;
  base.session_id = "s-queue";
  const std::vector<QueuedPrompt> steer_only{
      QueuedPrompt{.id = 1,
                   .delivery = PromptDelivery::kSteer,
                   .text = "steer while tools run"},
  };
  const std::vector<QueuedPrompt> both{
      steer_only[0],
      QueuedPrompt{.id = 2,
                   .delivery = PromptDelivery::kFollowUp,
                   .text = "follow up afterwards"},
  };
  const std::vector<QueuedPrompt> follow_up_only{both[1]};

  const std::vector<ReadModelPatch> patches{
      {.revision = 1, .payload = PromptAdmitted{.prompt = "go"}},
      {.revision = 2, .payload = QueuedPromptsChanged{.prompts = steer_only}},
      {.revision = 3, .payload = QueuedPromptsChanged{.prompts = both}},
      {.revision = 4,
       .payload = QueuedPromptsChanged{.prompts = follow_up_only}},
      {.revision = 5,
       .payload = RunFinished{.outcome = RunOutcome::kAborted,
                              .error_code = "Cancelled",
                              .error_message = "interrupted"}},
  };

  const auto applied = ApplyReadModelPatches(base, patches);
  REQUIRE(applied.has_value());
  CHECK(applied->status == SessionStatus::kIdle);
  CHECK(applied->prompt_runs == 1);
  // The interrupted run left one follow-up queued: idle but NOT settled.
  REQUIRE(applied->queued_prompts.size() == 1);
  CHECK(applied->queued_prompts[0].id == 2);
  CHECK(applied->queued_prompts[0].delivery == PromptDelivery::kFollowUp);
  CHECK(!applied->settled());

  // Mid-run Bases carry the queue, so a late observer needs no earlier patch.
  ReadModelBase mid_run = base;
  for (std::size_t i = 0; i < 3; ++i) {
    mid_run = ApplyReadModelPatch(mid_run, patches[i]);
  }
  CHECK(mid_run.status == SessionStatus::kRunning);
  CHECK(mid_run.queued_prompts == both);
  CHECK(!mid_run.settled());

  // Clearing the queue settles the session.
  const auto cleared = ApplyReadModelPatch(
      *applied,
      ReadModelPatch{.revision = 6, .payload = QueuedPromptsChanged{}});
  CHECK(cleared.queued_prompts.empty());
  CHECK(cleared.settled());

  // One-patch-at-a-time application is identical to the whole stream.
  ReadModelBase stepwise = base;
  for (const ReadModelPatch& patch : patches) {
    stepwise = ApplyReadModelPatch(stepwise, patch);
  }
  CHECK(stepwise == *applied);
}

TEST_CASE(
    "ReadModel: prompt admission resets run-scoped state but keeps the queue") {
  using pike::session::QueuedPrompt;
  using pike::session::QueuedPromptsChanged;

  ReadModelBase base;
  base.revision = 7;
  base.status = SessionStatus::kIdle;
  base.streaming_text = "stale text";
  base.streaming_reasoning = "stale reasoning";
  base.active_tools = {
      ActiveToolExecution{.tool_call_id = "c0", .tool_name = "bash"}};
  base.recovery = ReadRecoveryState{.phase = RecoveryPhase::kRetryScheduled,
                                    .retry_attempt = 2,
                                    .retry_budget = 3,
                                    .error_code = "RateLimited"};
  base.interrupt_requested = true;
  base.last_error_code = "RateLimited";
  base.last_error_message = "retry later";
  // A follow-up left behind by an interrupted run must survive the next
  // admission: it is still pending work for this session.
  base.queued_prompts = {QueuedPrompt{
      .id = 41, .delivery = PromptDelivery::kFollowUp, .text = "afterwards"}};
  base.prompt_runs = 3;

  const ReadModelBase untouched = base;
  const ReadModelBase next = ApplyReadModelPatch(
      base, ReadModelPatch{.revision = 8,
                           .payload = PromptAdmitted{.prompt = "next prompt"}});

  // The transition function is pure: the input Base is never mutated.
  CHECK(base == untouched);
  CHECK(next.revision == 8);
  CHECK(next.status == SessionStatus::kRunning);
  CHECK(next.prompt == "next prompt");
  CHECK(next.prompt_runs == 4);
  CHECK(next.streaming_text.empty());
  CHECK(next.streaming_reasoning.empty());
  CHECK(next.active_tools.empty());
  CHECK(next.recovery == ReadRecoveryState{});
  CHECK(!next.interrupt_requested);
  CHECK(next.last_error_code.empty());
  CHECK(next.last_error_message.empty());
  CHECK(next.queued_prompts == untouched.queued_prompts);
  CHECK(!next.settled());
}

TEST_CASE(
    "ReadModel: tool lifecycle patches are identity-safe and order-stable") {
  ReadModelBase state;
  std::uint64_t revision = 0;
  const auto publish = [&state, &revision](ReadModelPatchPayload payload) {
    state = ApplyReadModelPatch(
        state,
        ReadModelPatch{.revision = ++revision, .payload = std::move(payload)});
  };

  publish(ToolStarted{.tool = ActiveToolExecution{.tool_call_id = "c1",
                                                  .tool_name = "bash",
                                                  .arguments_json = "{}"}});
  publish(ToolStarted{.tool = ActiveToolExecution{.tool_call_id = "c2",
                                                  .tool_name = "read",
                                                  .arguments_json = "{}"}});
  REQUIRE(state.active_tools.size() == 2);
  // Re-announcing an in-flight call replaces it instead of duplicating it and
  // moves it to the newest slot, so the projection order matches the stream.
  publish(ToolStarted{.tool = ActiveToolExecution{.tool_call_id = "c1",
                                                  .tool_name = "edit",
                                                  .arguments_json = "{}"}});
  REQUIRE(state.active_tools.size() == 2);
  CHECK(state.active_tools[0].tool_call_id == "c2");
  CHECK(state.active_tools[1].tool_call_id == "c1");
  CHECK(state.active_tools[1].tool_name == "edit");

  // Output for an unknown call id is a no-op, but it still consumes a
  // revision: the stream must never silently drop a patch.
  publish(ToolOutputDelta{.tool_call_id = "gone",
                          .stream = ReadToolStream::kStdout,
                          .text = "ignored"});
  CHECK(state.revision == revision);
  publish(ToolPhaseChanged{.tool_call_id = "gone", .running = false});
  CHECK(state.active_tools.size() == 2);

  // stdout and stderr previews are independent.
  publish(ToolOutputDelta{
      .tool_call_id = "c2", .stream = ReadToolStream::kStdout, .text = "out"});
  publish(ToolOutputDelta{
      .tool_call_id = "c2", .stream = ReadToolStream::kStderr, .text = "err"});
  CHECK(state.active_tools[0].stdout_tail == "out");
  CHECK(state.active_tools[0].stderr_tail == "err");

  // Many small writes keep exactly the last kToolTailBytes bytes.
  publish(ToolOutputDelta{
      .tool_call_id = "c2", .stream = ReadToolStream::kStdout, .text = "HEAD"});
  const std::string flood(pike::session::kToolTailBytes, 'a');
  publish(ToolOutputDelta{
      .tool_call_id = "c2", .stream = ReadToolStream::kStdout, .text = flood});
  CHECK(state.active_tools[0].stdout_tail.size() ==
        pike::session::kToolTailBytes);
  CHECK(state.active_tools[0].stdout_tail == flood);
  publish(ToolOutputDelta{
      .tool_call_id = "c2", .stream = ReadToolStream::kStdout, .text = "TAIL"});
  CHECK(state.active_tools[0].stdout_tail.size() ==
        pike::session::kToolTailBytes);
  CHECK(
      state.active_tools[0].stdout_tail.ends_with("aaaa"
                                                  "TAIL"));

  // Completion removes exactly the finished call and appends one record.
  publish(ToolCompleted{.tool_call_id = "c2",
                        .record_id = "r-1",
                        .parent_id = "r-0",
                        .record = ToolExecutionRecord{.tool_call_id = "c2",
                                                      .tool_name = "read",
                                                      .arguments_json = "{}",
                                                      .success = true,
                                                      .content = "out"}});
  REQUIRE(state.active_tools.size() == 1);
  CHECK(state.active_tools[0].tool_call_id == "c1");
  CHECK(state.records.size() == 1);
  CHECK(state.active_cursor == "r-1");
}

TEST_CASE(
    "ReadModel: terminal patches clear live state and settle the projection") {
  const auto running_state = [] {
    ReadModelBase base;
    base.status = SessionStatus::kRunning;
    base.streaming_text = "partial";
    base.streaming_reasoning = "why";
    base.active_tools = {
        ActiveToolExecution{.tool_call_id = "c1", .tool_name = "bash"}};
    base.interrupt_requested = true;
    base.recovery = ReadRecoveryState{.phase = RecoveryPhase::kRetryScheduled,
                                      .retry_attempt = 1,
                                      .retry_remaining_ms = 120};
    return base;
  };

  SUBCASE("a failed run clears live state but keeps the terminal error") {
    const ReadModelBase base = running_state();
    const ReadModelBase failed = ApplyReadModelPatch(
        base,
        ReadModelPatch{.revision = base.revision + 1,
                       .payload = RunFinished{.outcome = RunOutcome::kError,
                                              .error_code = "RateLimited",
                                              .error_message = "limited"}});
    CHECK(failed.status == SessionStatus::kIdle);
    CHECK(failed.streaming_text.empty());
    CHECK(failed.streaming_reasoning.empty());
    CHECK(failed.active_tools.empty());
    CHECK(!failed.interrupt_requested);
    CHECK(failed.recovery.phase == RecoveryPhase::kIdle);
    CHECK(failed.recovery.retry_remaining_ms == 0);
    CHECK(failed.last_outcome == RunOutcome::kError);
    CHECK(failed.last_error_code == "RateLimited");
    CHECK(failed.last_error_message == "limited");
    CHECK(failed.recovery.error_code == "RateLimited");
    CHECK(failed.settled());
  }

  SUBCASE("an aborted run clears live state and is not a failure") {
    ReadModelBase base = running_state();
    base.last_error_code = "RateLimited";
    base.last_error_message = "stale";
    const ReadModelBase aborted = ApplyReadModelPatch(
        base,
        ReadModelPatch{.revision = base.revision + 1,
                       .payload = RunFinished{
                           .outcome = RunOutcome::kAborted,
                           .error_code = "UpstreamServerError",
                           .error_message = "interrupt raced with a 500"}});
    CHECK(aborted.status == SessionStatus::kIdle);
    CHECK(aborted.streaming_text.empty());
    CHECK(aborted.active_tools.empty());
    CHECK(!aborted.interrupt_requested);
    CHECK(aborted.recovery.phase == RecoveryPhase::kIdle);
    // The outcome is carried; the error projection is cleared because an
    // aborted run is not a failure (ADR-0003).
    CHECK(aborted.last_outcome == RunOutcome::kAborted);
    CHECK(aborted.last_error_code.empty());
    CHECK(aborted.last_error_message.empty());
    CHECK(aborted.recovery.error_code.empty());
    CHECK(aborted.settled());
  }

  SUBCASE("a successful run also clears the previous error") {
    ReadModelBase base = running_state();
    base.last_error_code = "RateLimited";
    base.last_error_message = "stale";
    const ReadModelBase finished = ApplyReadModelPatch(
        base,
        ReadModelPatch{.revision = base.revision + 1,
                       .payload = RunFinished{
                           .outcome = RunOutcome::kCompleted,
                           .finish_reason = pike::ai::FinishReason::kLength}});
    CHECK(finished.status == SessionStatus::kIdle);
    CHECK(finished.last_outcome == RunOutcome::kCompleted);
    CHECK(finished.last_error_code.empty());
    CHECK(finished.last_error_message.empty());
    CHECK(finished.recovery.error_code.empty());
    CHECK(finished.settled());
  }

  SUBCASE("closing clears live state and is settled only with an empty queue") {
    ReadModelBase base = running_state();
    base.revision = 4;
    const ReadModelBase closed = ApplyReadModelPatch(
        base, ReadModelPatch{.revision = 5, .payload = SessionClosed{}});
    CHECK(closed.status == SessionStatus::kClosed);
    CHECK(closed.active_tools.empty());
    CHECK(closed.streaming_text.empty());
    CHECK(closed.settled());
  }

  SUBCASE("an idle run that still has queued work is not settled") {
    ReadModelBase base;
    base.queued_prompts = {QueuedPrompt{
        .id = 9, .delivery = PromptDelivery::kFollowUp, .text = "later"}};
    CHECK(base.status == SessionStatus::kIdle);
    CHECK(!base.settled());
    const ReadModelBase cleared = ApplyReadModelPatch(
        base, ReadModelPatch{.revision = 1, .payload = QueuedPromptsChanged{}});
    CHECK(cleared.settled());
  }
}

TEST_CASE("ReadModel: patch replay rejects gaps, duplicates and stale bases") {
  ReadModelBase base;
  base.session_id = "s-validate";
  const std::vector<ReadModelPatch> valid{
      {.revision = 1, .payload = PromptAdmitted{.prompt = "go"}},
      {.revision = 2, .payload = AssistantTextDelta{.text = "ok"}},
      {.revision = 3,
       .payload = RunFinished{.outcome = RunOutcome::kCompleted}},
  };

  SUBCASE("an empty patch sequence is the identity") {
    const auto applied =
        ApplyReadModelPatches(base, std::span<const ReadModelPatch>{});
    REQUIRE(applied.has_value());
    CHECK(*applied == base);
  }

  SUBCASE("a duplicate revision is rejected, not applied twice") {
    const std::vector<ReadModelPatch> duplicate{valid[0], valid[0]};
    const auto applied = ApplyReadModelPatches(base, duplicate);
    CHECK(!applied.has_value());
    CHECK(applied.error().code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("revision zero never follows revision zero") {
    const std::vector<ReadModelPatch> zero_revision{
        {.revision = 0, .payload = InterruptRequested{}}};
    const auto applied = ApplyReadModelPatches(base, zero_revision);
    CHECK(!applied.has_value());
  }

  SUBCASE("a stream that predates its Base is rejected") {
    ReadModelBase ahead = base;
    ahead.revision = 5;
    const auto applied = ApplyReadModelPatches(ahead, valid);
    REQUIRE(!applied.has_value());
    CHECK(applied.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(applied.error().message.find("does not follow") != std::string::npos);
  }

  SUBCASE("a valid stream equals the stepwise application") {
    const auto applied = ApplyReadModelPatches(base, valid);
    REQUIRE(applied.has_value());
    ReadModelBase stepwise = base;
    for (const ReadModelPatch& patch : valid) {
      stepwise = ApplyReadModelPatch(stepwise, patch);
    }
    CHECK(*applied == stepwise);
  }
}

TEST_CASE(
    "ReadModel: fixed-seed patch streams replay into one deterministic Base") {
  constexpr std::uint64_t kSteps = 200;
  std::mt19937 rng{0x5EEDu};
  std::vector<ReadModelPatch> patches;
  patches.reserve(kSteps);

  ReadModelBase base;
  base.session_id = "s-seeded";
  const ReadModelBase original = base;
  ReadModelBase stepwise = base;
  for (std::uint64_t step = 1; step <= kSteps; ++step) {
    ReadModelPatch patch{.revision = step, .payload = SeededPayload(rng, step)};
    stepwise = ApplyReadModelPatch(stepwise, patch);
    // Every patch advances the projection by exactly one revision.
    CHECK(stepwise.revision == step);
    patches.push_back(std::move(patch));
  }
  // The pure stepwise replay never mutated the input Base.
  CHECK(base == original);

  const auto bulk = ApplyReadModelPatches(base, patches);
  REQUIRE(bulk.has_value());
  CHECK(bulk->revision == kSteps);
  CHECK(*bulk == stepwise);
  // Replaying the same Base plus the same patches is deterministic.
  const auto replay = ApplyReadModelPatches(base, patches);
  REQUIRE(replay.has_value());
  CHECK(*replay == *bulk);

  // Splitting the stream at any point is equivalent to applying it whole.
  for (const std::size_t cut :
       {std::size_t{0}, std::size_t{1}, std::size_t{7}, kSteps / 2, kSteps}) {
    const auto split = static_cast<std::ptrdiff_t>(cut);
    const std::vector<ReadModelPatch> head(patches.begin(),
                                           patches.begin() + split);
    const std::vector<ReadModelPatch> tail(patches.begin() + split,
                                           patches.end());
    CAPTURE(cut);
    const auto head_state = ApplyReadModelPatches(base, head);
    REQUIRE(head_state.has_value());
    const auto whole = ApplyReadModelPatches(*head_state, tail);
    REQUIRE(whole.has_value());
    CHECK(*whole == *bulk);
  }
}

TEST_CASE(
    "ReadModel: work published from an initial-Base observer is not lost") {
  pike::EventLoop loop;
  pike::test::TempSessionDb workspace;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.dir()}};
  pike::ai::MockAdapter adapter{
      pike::ai::MockScript{.turns = {TextTurn("first"), TextTurn("second")}}};
  pike::session::ConversationHistory history{"s-initial-base"};
  pike::session::SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  std::vector<ReadModelEvent> live_log;
  bool submitted = false;
  auto subscription =
      coordinator.Subscribe(64, [&](const ReadModelEvent& event) {
        live_log.push_back(event);
        if (submitted || !std::holds_alternative<ReadModelBase>(event)) {
          return;
        }
        // A frontend that starts work the moment its first Base arrives: the
        // patches published here must still reach this very subscription.
        submitted = true;
        CHECK(
            coordinator.Submit(SessionCommand{SubmitPrompt{"go"}}).has_value());
      });
  REQUIRE(submitted);
  REQUIRE(
      coordinator.Submit(SessionCommand{SubmitPrompt{"again"}}).has_value());

  MirroredStream live;
  live.Ingest(live_log);
  CHECK(live.failure.empty());
  CHECK(live.bases == 1);
  CHECK(live.state == coordinator.Snapshot());
  CHECK(live.state.prompt_runs == 2);
  CHECK(live.state.status == SessionStatus::kIdle);

  // The queued (Drain) path carries the same stream: no revision may be
  // skipped between the initial Base and later patches.
  MirroredStream queued;
  queued.Ingest(subscription.Drain());
  CHECK(queued.failure.empty());
  CHECK(queued.bases == 1);
  CHECK(queued.state == coordinator.Snapshot());
}

TEST_CASE("ReadModel: a RunFinished observer can start the next run in order") {
  pike::EventLoop loop;
  pike::test::TempSessionDb workspace;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.dir()}};
  pike::ai::MockAdapter adapter{
      pike::ai::MockScript{.turns = {TextTurn("first"), TextTurn("second")}}};
  pike::session::ConversationHistory history{"s-chained-run"};
  pike::session::SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  std::vector<ReadModelEvent> log;
  bool chained = false;
  auto subscription =
      coordinator.Subscribe(256, [&](const ReadModelEvent& event) {
        log.push_back(event);
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr || chained ||
            !std::holds_alternative<RunFinished>(patch->payload)) {
          return;
        }
        chained = true;
        // Starting the follow-up run from inside the RunFinished notification
        // nests one publish frame; the outbox must still emit in order.
        CHECK(coordinator.Submit(SessionCommand{SubmitPrompt{"and again"}})
                  .has_value());
      });

  REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"go"}}).has_value());
  REQUIRE(chained);
  CHECK(CountPayload<PromptAdmitted>(log) == 2);
  CHECK(CountPayload<RunFinished>(log) == 2);

  // The nested run is delivered strictly after the RunFinished it reacted to.
  std::size_t first_finished = log.size();
  std::size_t last_admitted = 0;
  // log[0] is the initial Base; every later entry is a Patch.
  for (std::size_t i = 1; i < log.size(); ++i) {
    const auto& patch = std::get<ReadModelPatch>(log[i]);
    if (std::holds_alternative<RunFinished>(patch.payload) &&
        first_finished == log.size()) {
      first_finished = i;
    }
    if (std::holds_alternative<PromptAdmitted>(patch.payload)) {
      last_admitted = i;
    }
  }
  REQUIRE(first_finished < log.size());
  CHECK(first_finished < last_admitted);
  // The nested run's own RunFinished is the last patch of the stream.
  CHECK(std::holds_alternative<RunFinished>(
      std::get<ReadModelPatch>(log.back()).payload));

  MirroredStream live;
  live.Ingest(log);
  CHECK(live.failure.empty());
  CHECK(live.bases == 1);
  CHECK(live.state == coordinator.Snapshot());
  CHECK(live.state.prompt_runs == 2);

  MirroredStream queued;
  queued.Ingest(subscription.Drain());
  CHECK(queued.failure.empty());
  CHECK(queued.state == coordinator.Snapshot());
}

TEST_CASE("ReadModel: a nested subscription never replays a revision twice") {
  pike::EventLoop loop;
  pike::test::TempSessionDb workspace;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.dir()}};
  pike::ai::MockAdapter adapter{
      pike::ai::MockScript{.turns = {ToolTurn("c1"), TextTurn("first answer"),
                                     TextTurn("steered answer")}}};
  pike::session::ConversationHistory history{"s-nested-subscribe"};
  pike::session::SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  std::vector<ReadModelEvent> log;
  std::vector<ReadModelEvent> nested_log;
  std::optional<pike::session::ReadModelSubscription> nested;
  std::uint64_t nested_base_revision = 0;
  bool queued = false;
  auto subscription =
      coordinator.Subscribe(256, [&](const ReadModelEvent& event) {
        log.push_back(event);
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr || queued ||
            !std::holds_alternative<ToolStarted>(patch->payload)) {
          return;
        }
        queued = true;
        // Publish a queue patch reentrantly, then attach a second observer.
        // Its Base already contains that patch, so the outbox must not replay
        // the same revision to it.
        REQUIRE(
            coordinator
                .Submit(SessionCommand{SubmitPrompt{
                    .prompt = "steer now", .delivery = PromptDelivery::kSteer}})
                .has_value());
        nested_base_revision = coordinator.Snapshot().revision;
        nested.emplace(coordinator.Subscribe(
            64, [&nested_log](const ReadModelEvent& inner) {
              nested_log.push_back(inner);
            }));
      });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  REQUIRE(queued);
  REQUIRE(nested.has_value());

  // The nested Base is the revision right after the reentrant queue patch...
  REQUIRE(!nested_log.empty());
  const auto* nested_base = std::get_if<ReadModelBase>(&nested_log.front());
  REQUIRE(nested_base != nullptr);
  CHECK(nested_base->revision == nested_base_revision);
  CHECK(CountPayload<QueuedPromptsChanged>(log) == 2);
  CHECK(CountPayload<ToolStarted>(log) == 1);

  MirroredStream nested_stream;
  nested_stream.Ingest(nested_log);
  CHECK(nested_stream.failure.empty());
  CHECK(nested_stream.bases == 1);
  CHECK(nested_stream.state == coordinator.Snapshot());
  // The queue patch is inside the Base, so only the injection is replayed.
  CHECK(CountPayload<QueuedPromptsChanged>(nested_log) == 1);

  MirroredStream live;
  live.Ingest(log);
  CHECK(live.failure.empty());
  CHECK(live.bases == 1);
  CHECK(live.state == coordinator.Snapshot());
  CHECK(live.state.queued_prompts.empty());
  CHECK(live.state.settled());

  MirroredStream queued_path;
  queued_path.Ingest(subscription.Drain());
  CHECK(queued_path.failure.empty());
  CHECK(queued_path.state == coordinator.Snapshot());
}

TEST_CASE("ReadModel: fixed-seed frontend activity keeps every stream exact") {
  pike::EventLoop loop;
  pike::test::TempSessionDb workspace;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.dir()}};
  pike::ai::MockScript script;
  // Four serial tool calls guarantee enough revisions for every seeded op to
  // fire while the first run is still publishing, so each op lands inside a
  // notification frame.
  script.turns.push_back(ToolBatchTurn(4));
  for (int i = 0; i < 23; ++i) {
    script.turns.push_back(TextTurn("answer " + std::to_string(i)));
  }
  pike::ai::MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-seeded-chaos"};
  pike::session::SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  // One observer overflows and is only drained at the end, one is drained
  // reentrantly from inside the root observer, and the seeded op order decides
  // which frontend action happens at which revision. Fixed inputs, no timing.
  auto starved = coordinator.Subscribe(2);
  auto busy = coordinator.Subscribe(2);
  MirroredStream busy_stream;

  std::mt19937 rng{0xA11CEu};
  std::vector<int> ops;
  ops.reserve(9);
  for (int i = 0; i < 9; ++i) {
    ops.push_back(static_cast<int>(rng() % 5));
  }

  std::vector<std::vector<ReadModelEvent>> logs(1);
  std::vector<pike::session::ReadModelSubscription> attached;
  std::size_t next_op = 0;
  // One scripted frontend action per published revision until the seeded op
  // list is exhausted: every action therefore lands inside a notification.
  std::uint64_t next_trigger = 2;
  [[maybe_unused]] auto root =
      coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
        logs[0].push_back(event);
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr || patch->revision < next_trigger ||
            next_op >= ops.size()) {
          return;
        }
        next_trigger = patch->revision + 1;
        switch (ops[next_op++]) {
          case 0: {
            // A new observer attaches mid-stream and must see a self-contained
            // Base followed by contiguous patches only.
            logs.emplace_back();
            const std::size_t index = logs.size() - 1;
            attached.push_back(coordinator.Subscribe(
                64, [&logs, index](const ReadModelEvent& nested) {
                  logs[index].push_back(nested);
                }));
            break;
          }
          case 1:
            CHECK(
                coordinator
                    .Submit(SessionCommand{SubmitPrompt{
                        .prompt = "steer", .delivery = PromptDelivery::kSteer}})
                    .has_value());
            break;
          case 2:
            CHECK(coordinator
                      .Submit(SessionCommand{
                          SubmitPrompt{.prompt = "follow",
                                       .delivery = PromptDelivery::kFollowUp}})
                      .has_value());
            break;
          case 3:
            CHECK(coordinator.Submit(SessionCommand{ClearQueuedPrompts{}})
                      .has_value());
            break;
          default:
            // A recovering observer drains from inside a notification.
            busy_stream.Ingest(busy.Drain());
            break;
        }
      });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  // The fixed seed reached every scripted frontend action.
  CHECK(next_op == ops.size());
  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);

  // Every observer: exactly one Base, then a contiguous patch stream that
  // lands on the live Snapshot (ApplyReadModelPatches(Base, Patches) == live).
  for (std::size_t i = 0; i < logs.size(); ++i) {
    CAPTURE(i);
    MirroredStream stream;
    stream.Ingest(logs[i]);
    CHECK(stream.failure.empty());
    CHECK(stream.bases == 1);
    CHECK(stream.state == snapshot);
  }
  // The root observer has seen every published revision exactly once.
  CHECK(logs[0].size() == snapshot.revision + 1);

  // The reentrantly drained observer converges too, through every fresh Base
  // the overflow path handed it.
  busy_stream.Ingest(busy.Drain());
  CHECK(busy_stream.failure.empty());
  CHECK(busy_stream.state == snapshot);

  // A starved queue recovers with exactly one fresh Base and no stale patch.
  CHECK(starved.overflowed());
  const std::vector<ReadModelEvent> recovered = starved.Drain();
  REQUIRE(recovered.size() == 1);
  const auto* recovered_base = std::get_if<ReadModelBase>(&recovered[0]);
  REQUIRE(recovered_base != nullptr);
  CHECK(*recovered_base == snapshot);
  CHECK(!starved.overflowed());
  // A drained subscription continues from the recovered revision.
  CHECK(starved.Drain().empty());
}

TEST_CASE(
    "ReadModel: ApplyReadModelPatchInPlace avoids copying records on "
    "streaming deltas and keeps tool tail bounded") {
  ReadModelBase state;
  state.session_id = "s-inplace";
  state.records.push_back(ReadRecord{
      .id = "r-1",
      .parent_id = "",
      .record = UserPromptRecord{.text = "hello"},
  });
  const ReadRecord* records_ptr = state.records.data();

  pike::session::ApplyReadModelPatchInPlace(
      state, ReadModelPatch{.revision = 1,
                            .payload = AssistantTextDelta{.text = "part1"}});
  pike::session::ApplyReadModelPatchInPlace(
      state, ReadModelPatch{.revision = 2,
                            .payload = AssistantTextDelta{.text = "part2"}});
  CHECK(state.records.data() == records_ptr);
  CHECK(state.streaming_text == "part1part2");

  pike::session::ApplyReadModelPatchInPlace(
      state, ReadModelPatch{.revision = 3,
                            .payload = ToolStarted{.tool = ActiveToolExecution{
                                                       .tool_call_id = "t1",
                                                       .tool_name = "bash",
                                                   }}});
  // Single chunk larger than kToolTailBytes retains only the trailing window.
  const std::string oversized =
      std::string(pike::session::kToolTailBytes + 512, 'a') + "TAIL";
  pike::session::ApplyReadModelPatchInPlace(
      state, ReadModelPatch{.revision = 4,
                            .payload = ToolOutputDelta{
                                .tool_call_id = "t1",
                                .stream = ReadToolStream::kStdout,
                                .text = oversized,
                            }});
  CHECK(state.records.data() == records_ptr);
  REQUIRE(state.active_tools.size() == 1);
  CHECK(state.active_tools[0].stdout_tail.size() ==
        pike::session::kToolTailBytes);
  CHECK(state.active_tools[0].stdout_tail.ends_with("TAIL"));

  // Subsequent small chunk rolls the window forward without exceeding the cap.
  pike::session::ApplyReadModelPatchInPlace(
      state, ReadModelPatch{.revision = 5,
                            .payload = ToolOutputDelta{
                                .tool_call_id = "t1",
                                .stream = ReadToolStream::kStdout,
                                .text = "+END",
                            }});
  CHECK(state.active_tools[0].stdout_tail.size() ==
        pike::session::kToolTailBytes);
  CHECK(state.active_tools[0].stdout_tail.ends_with("TAIL+END"));
}

TEST_CASE(
    "ReadModelSubscription unsubscribes on destruction and survives "
    "coordinator teardown") {
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = "/tmp"}};
  pike::ai::MockScript script;
  script.turns = {
      pike::ai::MockTurn{
          .events = {pike::ai::TextDelta{.text = "one"},
                     pike::ai::StreamFinished{
                         .reason = pike::ai::FinishReason::kStop}}},
      pike::ai::MockTurn{
          .events = {pike::ai::TextDelta{.text = "two"},
                     pike::ai::StreamFinished{
                         .reason = pike::ai::FinishReason::kStop}}},
  };
  pike::ai::MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-unsub"};

  pike::session::ReadModelSubscription outliving;
  {
    pike::session::SessionCoordinator coordinator{
        loop, adapter, pipeline, history, {.model = "mock-model"}};

    int scoped_events = 0;
    {
      auto scoped = coordinator.Subscribe(
          64, [&scoped_events](const pike::session::ReadModelEvent&) {
            ++scoped_events;
          });
      CHECK(scoped_events == 1);  // Initial Base event.
    }
    // `scoped` is destroyed; subsequent runs must never invoke its callback.
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                            pike::session::SubmitPrompt{"hi"})
                .has_value());
    CHECK(scoped_events == 1);

    // Move-assignment transfers ownership and unsubscribes cleanly.
    outliving = coordinator.Subscribe(64);
    REQUIRE(pike::test::SubmitPromptAndWait(
                loop, coordinator, pike::session::SubmitPrompt{"again"})
                .has_value());
    CHECK(!outliving.Drain().empty());
  }
  // Coordinator is destroyed before `outliving`: Drain/overflowed/dtor are
  // safe no-ops.
  CHECK(outliving.Drain().empty());
  CHECK(!outliving.overflowed());
}

TEST_CASE(
    "ApplyReadModelPatch updates provider on ModelChangeRecord, "
    "session_locator "
    "and user_settings on SessionSettingsChanged, and settings on "
    "ResourcesReloaded") {
  ReadModelBase base;
  base.provider = "anthropic";
  base.model = "claude-sonnet";
  base.revision = 0;

  pike::config::Settings updated_settings;
  updated_settings.tui.hide_thinking_block = true;
  updated_settings.tui.fullscreen_scrollbar = "always";
  updated_settings.steering_mode = pike::config::QueueDeliveryMode::kAll;
  updated_settings.follow_up_mode = pike::config::QueueDeliveryMode::kAll;
  updated_settings.compaction.enabled = false;
  updated_settings.retry.enabled = false;

  pike::session::ReadResources reloaded_resources;
  reloaded_resources.reload_generation = 2;
  reloaded_resources.settings = updated_settings;

  const std::vector<ReadModelPatch> patches = {
      ReadModelPatch{
          .revision = 1,
          .payload =
              pike::session::SessionSettingsChanged{
                  .session_locator = "/tmp/lazy-session.jsonl",
                  .user_settings = updated_settings,
              },
      },
      ReadModelPatch{
          .revision = 2,
          .payload =
              pike::session::RecordAppended{
                  .record_id = "r1",
                  .parent_id = {},
                  .record =
                      pike::session::ModelChangeRecord{
                          .provider = "openai",
                          .model_id = "gpt-5",
                      },
              },
      },
      ReadModelPatch{
          .revision = 3,
          .payload =
              pike::session::ResourcesReloaded{
                  .resources = reloaded_resources,
                  .thinking_level = "high",
              },
      },
  };

  const auto applied = pike::session::ApplyReadModelPatches(base, patches);
  REQUIRE(applied.has_value());
  CHECK(applied->revision == 3);
  CHECK(applied->session_locator == "/tmp/lazy-session.jsonl");
  CHECK(applied->provider == "openai");
  CHECK(applied->model == "gpt-5");
  CHECK(applied->thinking_level == "high");
  CHECK(applied->resources.settings.tui.hide_thinking_block);
  CHECK(applied->resources.settings.tui.fullscreen_scrollbar == "always");
  CHECK(applied->steering_mode == "all");
  CHECK(applied->follow_up_mode == "all");
  CHECK(!applied->auto_compaction_enabled);
  CHECK(!applied->auto_retry_enabled);
}

TEST_CASE(
    "ReadModel queries: ComputeSessionStats aggregates all records, resets "
    "context after compaction, and applies pricing fallback") {
  ReadModelBase base;
  base.session_id = "s-stats";
  base.records = {
      ReadRecord{
          .id = "u1",
          .parent_id = "",
          .record = pike::session::UserPromptRecord{.text = "old branch"},
      },
      ReadRecord{
          .id = "a1",
          .parent_id = "u1",
          .record =
              pike::session::AssistantTurnRecord{
                  .text = "old reply",
                  .tool_calls = {pike::session::ToolCallRecord{
                      .id = "tc1", .name = "read", .arguments = "{}"}},
                  .usage =
                      pike::ai::TokenUsage{
                          .input = 1000,
                          .output = 200,
                          .cache_read = 500,
                          .cache_write = 100,
                          .total_tokens = 1800,
                      },
                  .stop_reason = "stop",
              },
      },
      ReadRecord{
          .id = "tr1",
          .parent_id = "a1",
          .record =
              pike::session::ToolExecutionRecord{
                  .tool_call_id = "tc1", .tool_name = "read", .content = "ok"},
      },
      ReadRecord{
          .id = "b1",
          .parent_id = "tr1",
          .record = pike::session::UserBashRecord{.command = "ls"},
      },
      ReadRecord{
          .id = "u2",
          .parent_id = "",
          .record = pike::session::UserPromptRecord{.text = "active branch"},
      },
      ReadRecord{
          .id = "c1",
          .parent_id = "u2",
          .record =
              pike::session::CompactionBoundaryRecord{
                  .summary = "compacted",
                  .usage =
                      pike::ai::TokenUsage{
                          .input = 300,
                          .output = 50,
                          .total_tokens = 350,
                          .cost = pike::ai::TokenCost{.total = 0.02},
                      },
              },
      },
      ReadRecord{
          .id = "a_aborted",
          .parent_id = "c1",
          .record =
              pike::session::AssistantTurnRecord{
                  .text = "",
                  .usage =
                      pike::ai::TokenUsage{.input = 999, .total_tokens = 999},
                  .stop_reason = "aborted",
              },
      },
  };
  // Active lineage ends right after compaction + an aborted turn.
  base.lineage = {"u2", "c1", "a_aborted"};

  pike::ai::ModelInfo model{
      .id = "claude-sonnet",
      .context_window = 200000,
      .pricing =
          pike::ai::ModelPricing{
              .input_per_million = 3.0,
              .output_per_million = 15.0,
              .cache_read_per_million = 0.3,
              .cache_write_per_million = 3.75,
          },
  };

  const pike::session::SessionStats stats =
      pike::session::ComputeSessionStats(base, model);
  // Cumulative counts include off-branch records ("u1", "a1", "tr1", "b1").
  CHECK(stats.user_messages == 2);
  CHECK(stats.assistant_messages == 2);
  CHECK(stats.tool_calls == 1);
  CHECK(stats.tool_results == 1);
  CHECK(stats.bash_commands == 1);
  CHECK(stats.total_messages == 6);
  CHECK(stats.input_tokens == 2299);
  CHECK(stats.output_tokens == 250);
  CHECK(stats.cache_read_tokens == 500);
  CHECK(stats.cache_write_tokens == 100);
  CHECK(stats.total_tokens == 3149);
  CHECK(stats.context_window == 200000);
  // Compaction boundary + aborted turn => active context is unknown (nullopt).
  CHECK(!stats.context_tokens.has_value());
  // Cost combines explicit compaction cost (0.02) + pricing fallback on a1 and
  // a_aborted.
  CHECK(stats.total_cost_usd > 0.02);

  // Adding a post-compaction completed assistant turn populates context_tokens.
  base.records.push_back(ReadRecord{
      .id = "a2",
      .parent_id = "a_aborted",
      .record =
          pike::session::AssistantTurnRecord{
              .text = "done",
              .usage =
                  pike::ai::TokenUsage{
                      .input = 4000, .output = 500, .total_tokens = 4500},
              .stop_reason = "stop",
          },
  });
  base.lineage.push_back("a2");
  const pike::session::SessionStats after =
      pike::session::ComputeSessionStats(base, model);
  REQUIRE(after.context_tokens.has_value());
  CHECK(*after.context_tokens == 4500);
}

TEST_CASE(
    "ReadModel queries: ExtractLastAssistantText, ListForkableUserMessages, "
    "and ListResourceCommands match pi semantics") {
  ReadModelBase base;
  base.records = {
      ReadRecord{
          .id = "u_off",
          .parent_id = "",
          .record =
              pike::session::UserPromptRecord{.text = "off-branch prompt"},
      },
      ReadRecord{
          .id = "u_empty",
          .parent_id = "",
          .record = pike::session::UserPromptRecord{.text = ""},
      },
      ReadRecord{
          .id = "u_main",
          .parent_id = "",
          .record = pike::session::UserPromptRecord{.text = "main prompt"},
      },
      ReadRecord{
          .id = "a_prev",
          .parent_id = "u_main",
          .record =
              pike::session::AssistantTurnRecord{
                  .text = "  trimmed reply \n",
                  .stop_reason = "stop",
              },
      },
      ReadRecord{
          .id = "a_tool",
          .parent_id = "a_prev",
          .record =
              pike::session::AssistantTurnRecord{
                  .text = "   ",
                  .stop_reason = "tool_calls",
              },
      },
      ReadRecord{
          .id = "a_aborted",
          .parent_id = "a_tool",
          .record =
              pike::session::AssistantTurnRecord{
                  .text = "",
                  .stop_reason = "aborted",
              },
      },
  };
  base.lineage = {"u_main", "a_prev", "a_tool", "a_aborted"};

  // Skips aborted and tool_calls turns without substantive text and trims the
  // prior reply.
  const auto last = pike::session::ExtractLastAssistantText(base);
  REQUIRE(last.has_value());
  CHECK(*last == "trimmed reply");

  // A normal stop turn with whitespace-only text terminates the search and
  // returns nullopt rather than walking back to an older reply.
  base.records.push_back(ReadRecord{
      .id = "a_blank_stop",
      .parent_id = "a_tool",
      .record =
          pike::session::AssistantTurnRecord{
              .text = "   \t\n",
              .stop_reason = "stop",
          },
  });
  base.lineage.push_back("a_blank_stop");
  CHECK(!pike::session::ExtractLastAssistantText(base).has_value());

  // ListForkableUserMessages scans all records (including off-branch) and skips
  // empty prompts.
  const auto forkable = pike::session::ListForkableUserMessages(base);
  REQUIRE(forkable.size() == 2);
  CHECK(forkable[0].entry_id == "u_off");
  CHECK(forkable[0].text == "off-branch prompt");
  CHECK(forkable[1].entry_id == "u_main");
  CHECK(forkable[1].text == "main prompt");

  // ListResourceCommands returns prompt templates + skill commands gated by
  // enable_skill_commands.
  base.resources.prompt_templates = {
      pike::session::ReadPromptTemplate{
          .name = "review",
          .description = "Code review",
          .file_path = "/p/review.md",
      },
  };
  base.resources.skills = {
      pike::session::ReadSkill{
          .name = "debug",
          .description = "Debug helper",
          .file_path = "/s/debug/SKILL.md",
      },
  };
  base.resources.enable_skill_commands = true;
  const auto all_cmds = pike::session::ListResourceCommands(base);
  REQUIRE(all_cmds.size() == 2);
  CHECK(all_cmds[0].name == "review");
  CHECK(all_cmds[0].source == pike::session::ResourceCommandSource::kPrompt);
  CHECK(all_cmds[1].name == "skill:debug");
  CHECK(all_cmds[1].source == pike::session::ResourceCommandSource::kSkill);

  base.resources.enable_skill_commands = false;
  const auto prompt_only = pike::session::ListResourceCommands(base);
  REQUIRE(prompt_only.size() == 1);
  CHECK(prompt_only[0].name == "review");
}

TEST_CASE(
    "ReadModel: entry timestamps, UserBashOutputDelta, and "
    "SerializeReadRecordJson") {
  ReadModelBase base;
  base.session_id = "s-ts";

  const std::vector<ReadModelPatch> patches{
      {.revision = 1,
       .payload =
           RecordAppended{
               .record_id = "r1",
               .parent_id = "",
               .record = pike::session::UserPromptRecord{.text = "hello"},
               .timestamp = "2026-03-01T10:00:01.000Z",
           }},
      {.revision = 2,
       .payload =
           pike::session::UserBashOutputDelta{
               .request_id = "req-1",
               .stream = pike::session::ReadToolStream::kStdout,
               .text = "chunk\n",
           }},
      {.revision = 3,
       .payload =
           pike::session::ToolCompleted{
               .tool_call_id = "tc-1",
               .record_id = "r2",
               .parent_id = "r1",
               .record =
                   pike::session::ToolExecutionRecord{
                       .tool_call_id = "tc-1",
                       .tool_name = "bash",
                       .success = true,
                       .content = "ok",
                   },
               .timestamp = "2026-03-01T10:00:02.000Z",
           }},
      {.revision = 4,
       .payload =
           RecordAppended{
               .record_id = "l1",
               .parent_id = "r2",
               .record =
                   pike::session::LabelRecord{.target_id = "r1", .label = "v1"},
               .timestamp = "2026-03-01T10:00:03.000Z",
           }},
      {.revision = 5,
       .payload =
           RecordAppended{
               .record_id = "l2",
               .parent_id = "l1",
               .record =
                   pike::session::LabelRecord{.target_id = "r1", .label = "v2"},
               .timestamp = "2026-03-01T10:00:04.000Z",
           }},
  };

  const auto applied = ApplyReadModelPatches(base, patches);
  REQUIRE(applied.has_value());
  CHECK(applied->revision == 5);
  REQUIRE(applied->records.size() == 4);
  CHECK(applied->records[0].timestamp == "2026-03-01T10:00:01.000Z");
  CHECK(applied->records[1].timestamp == "2026-03-01T10:00:02.000Z");
  REQUIRE(applied->labels.size() == 1);
  CHECK(applied->labels[0].target_id == "r1");
  CHECK(applied->labels[0].label == "v2");
  CHECK(applied->labels[0].timestamp == "2026-03-01T10:00:04.000Z");

  const ReadModelBase cleared = ApplyReadModelPatch(
      *applied,
      ReadModelPatch{
          .revision = 6,
          .payload =
              RecordAppended{
                  .record_id = "l3",
                  .parent_id = "l2",
                  .record = pike::session::LabelRecord{.target_id = "r1",
                                                       .label = std::nullopt},
                  .timestamp = "2026-03-01T10:00:05.000Z",
              },
      });
  CHECK(cleared.labels.empty());

  const std::string encoded =
      pike::session::SerializeReadRecordJson(applied->records[0]);
  glz::generic doc{};
  REQUIRE(!glz::read_json(doc, encoded));
  CHECK(doc["type"].get_string() == "record");
  CHECK(doc["kind"].get_string() == "user");
  CHECK(doc["id"].get_string() == "r1");
  CHECK(doc["parent_id"].get_string().empty());
  CHECK(doc["timestamp"].get_string() == "2026-03-01T10:00:01.000Z");

  const std::string fallback_encoded =
      pike::session::SerializeReadRecordJson(pike::session::ReadRecord{
          .id = "r-epoch",
          .parent_id = "r1",
          .record = pike::session::UserPromptRecord{.text = "fallback"},
      });
  glz::generic fallback_doc{};
  REQUIRE(!glz::read_json(fallback_doc, fallback_encoded));
  CHECK(fallback_doc["timestamp"].get_string() == "1970-01-01T00:00:00.000Z");
  CHECK(fallback_doc["parent_id"].get_string() == "r1");
}

TEST_CASE(
    "ReadModel queries: ComputeSessionStats does not reprice historical turns "
    "from a different model with active_model pricing") {
  ReadModelBase base;
  base.session_id = "s-multi-model-pricing";
  base.records = {
      ReadRecord{
          .id = "a_cheap",
          .parent_id = "",
          .record =
              AssistantTurnRecord{
                  .text = "cheap reply",
                  .model = "gemini-2.5-flash",
                  .usage =
                      pike::ai::TokenUsage{
                          .input = 1'000'000,
                          .output = 1'000'000,
                          .total_tokens = 2'000'000,
                      },
                  .stop_reason = "stop",
              },
      },
      ReadRecord{
          .id = "u_cheap",
          .parent_id = "a_cheap",
          .record =
              pike::session::UsageRecord{
                  .kind = "subagent",
                  .model = "gemini-2.5-flash",
                  .usage = pike::ai::TokenUsage{.input = 500'000,
                                                .total_tokens = 500'000},
              },
      },
      ReadRecord{
          .id = "a_expensive",
          .parent_id = "u_cheap",
          .record =
              AssistantTurnRecord{
                  .model = "claude-opus-4-6",
                  .usage =
                      pike::ai::TokenUsage{
                          .input = 100'000,
                          .output = 10'000,
                          .total_tokens = 110'000,
                      },
                  .stop_reason = "tool_calls",
                  .blocks = {pike::ai::ToolUseBlock{
                      .id = "tc1", .name = "read", .input_json = "{}"}},
              },
      },
  };
  base.lineage = {"a_cheap", "u_cheap", "a_expensive"};

  pike::ai::ModelInfo active_opus{
      .id = "claude-opus-4-6",
      .context_window = 200'000,
      .pricing =
          pike::ai::ModelPricing{
              .input_per_million = 15.0,
              .output_per_million = 75.0,
          },
  };

  const pike::session::SessionStats stats =
      pike::session::ComputeSessionStats(base, active_opus);
  CHECK(stats.total_tokens == 2'610'000);
  CHECK(stats.tool_calls == 1);
  // Only `a_expensive` (100k * $15/M + 10k * $75/M = $1.50 + $0.75 = $2.25)
  // matches active_opus; `a_cheap` and `u_cheap` ("gemini-2.5-flash") are NOT
  // falsely repriced as $90+!
  CHECK(stats.has_known_cost);
  CHECK(stats.total_cost_usd == doctest::Approx(2.25));
}

TEST_CASE(
    "ReadModel queries: ComputeSessionStats distinguishes unknown pricing from "
    "explicit free pricing via has_known_cost") {
  ReadModelBase base;
  base.session_id = "s-unknown-cost";
  base.records = {
      ReadRecord{
          .id = "a1",
          .parent_id = "",
          .record =
              AssistantTurnRecord{
                  .text = "hello",
                  .model = "local-model",
                  .usage =
                      pike::ai::TokenUsage{
                          .input = 1000,
                          .output = 500,
                          .total_tokens = 1500,
                      },
                  .stop_reason = "stop",
              },
      },
  };
  base.lineage = {"a1"};

  // Unknown pricing -> has_known_cost == false, total_cost_usd == 0.0.
  const pike::ai::ModelInfo unknown_price_model{
      .id = "local-model",
      .context_window = 0,
      .pricing = std::nullopt,
  };
  const pike::session::SessionStats unknown_stats =
      pike::session::ComputeSessionStats(base, unknown_price_model);
  CHECK(!unknown_stats.has_known_cost);
  CHECK(unknown_stats.total_cost_usd == doctest::Approx(0.0));
  CHECK(unknown_stats.context_window == 0);

  // Explicit free pricing -> has_known_cost == true, total_cost_usd == 0.0.
  const pike::ai::ModelInfo free_model{
      .id = "local-model",
      .context_window = 32768,
      .pricing = pike::ai::ModelPricing{0.0, 0.0, 0.0, 0.0},
  };
  const pike::session::SessionStats free_stats =
      pike::session::ComputeSessionStats(base, free_model);
  CHECK(free_stats.has_known_cost);
  CHECK(free_stats.total_cost_usd == doctest::Approx(0.0));

  // Explicit provider-reported $0.00 cost -> has_known_cost == true.
  base.records[0].record = AssistantTurnRecord{
      .text = "hello",
      .model = "local-model",
      .usage =
          pike::ai::TokenUsage{
              .input = 1000,
              .output = 500,
              .total_tokens = 1500,
              .cost = pike::ai::TokenCost{.total = 0.0,
                                          .total_from_provider = true},
          },
      .stop_reason = "stop",
  };
  const pike::session::SessionStats provider_zero_stats =
      pike::session::ComputeSessionStats(base, unknown_price_model);
  CHECK(provider_zero_stats.has_known_cost);
  CHECK(provider_zero_stats.total_cost_usd == doctest::Approx(0.0));
}

TEST_CASE(
    "ReadModelBroker: live-only subscriptions hoard zero pending snapshots or "
    "patches and queued subscriptions lazily share initial Base") {
  ReadModelBase initial;
  initial.session_id = "s-broker-lean";
  initial.records.push_back(ReadRecord{
      .id = "r0",
      .record = UserPromptRecord{.text = std::string(8192, 'x')},
  });

  pike::session::ReadModelBroker broker{initial, /*default_capacity=*/32};

  std::size_t zero_cap_events = 0;
  std::size_t sentinel_events = 0;
  const std::uint64_t live_zero_id =
      broker.Subscribe(0, [&](const ReadModelEvent&) { ++zero_cap_events; });
  const std::uint64_t live_sentinel_id =
      broker.Subscribe(pike::session::kLiveOnlySubscription,
                       [&](const ReadModelEvent&) { ++sentinel_events; });
  const std::uint64_t poll_id = broker.Subscribe(0, {});

  CHECK(zero_cap_events == 1);
  CHECK(sentinel_events == 1);
  CHECK(broker.PendingEventCount(live_zero_id) == 0);
  CHECK(broker.PendingEventCount(live_sentinel_id) == 0);
  CHECK(broker.PendingEventCount(poll_id) == 1);

  for (int i = 0; i < 20; ++i) {
    broker.Publish(AssistantTextDelta{.text = "tok"});
  }

  CHECK(zero_cap_events == 21);
  CHECK(sentinel_events == 21);
  CHECK(broker.PendingEventCount(live_zero_id) == 0);
  CHECK(broker.PendingEventCount(live_sentinel_id) == 0);
  CHECK(!broker.Overflowed(live_zero_id));
  CHECK(!broker.Overflowed(live_sentinel_id));
  CHECK(broker.Drain(live_zero_id).empty());
  CHECK(broker.Drain(live_sentinel_id).empty());

  // Polling subscriber still reconstructs the exact initial Base (rev 0) + 20
  // patches to reach the live state.
  MirroredStream polled;
  polled.Ingest(broker.Drain(poll_id));
  CHECK(polled.failure.empty());
  CHECK(polled.bases == 1);
  CHECK(polled.state == broker.State());
}
