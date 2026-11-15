#include <doctest/doctest.h>

#include <pike/session/ReadModel.hpp>

#include <string>
#include <vector>

namespace {

using pike::session::ActiveToolExecution;
using pike::session::ApplyReadModelPatches;
using pike::session::ApplyReadModelPatch;
using pike::session::AssistantTextDelta;
using pike::session::AssistantTurnRecord;
using pike::session::BranchSwitched;
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionStarted;
using pike::session::PromptAdmitted;
using pike::session::ReadModelBase;
using pike::session::ReadModelPatch;
using pike::session::ReadRecord;
using pike::session::ReadToolStream;
using pike::session::RecoveryPhase;
using pike::session::RecoveryRetryCountdown;
using pike::session::RecoveryRetryScheduled;
using pike::session::RecoveryRetryStarted;
using pike::session::RecordAppended;
using pike::session::RunFinished;
using pike::session::SessionStatus;
using pike::session::ToolCallRecord;
using pike::session::ToolCompleted;
using pike::session::ToolExecutionRecord;
using pike::session::ToolOutputDelta;
using pike::session::ToolPhaseChanged;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;

}  // namespace

TEST_CASE("ReadModel: ordered patches transform a Base into the exact live projection") {
  ReadModelBase base;
  base.session_id = "s-1";

  const std::vector<ReadModelPatch> patches{
      {.revision = 1, .payload = PromptAdmitted{.prompt = "fix it"}},
      {.revision = 2,
       .payload = RecordAppended{
           .record_id = "r-1",
           .parent_id = "",
           .record = UserPromptRecord{.text = "fix it"},
       }},
      {.revision = 3, .payload = AssistantTextDelta{.text = "Check"}},
      {.revision = 4, .payload = AssistantTextDelta{.text = "ing."}},
      {.revision = 5,
       .payload = RecordAppended{
           .record_id = "r-2",
           .parent_id = "r-1",
           .record = AssistantTurnRecord{
               .text = "Checking.",
               .tool_calls = {ToolCallRecord{.id = "c1",
                                            .name = "bash",
                                            .arguments = "{}"}},
           },
       }},
      {.revision = 6,
       .payload = ToolStarted{.tool = ActiveToolExecution{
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
       .payload = ToolCompleted{
           .tool_call_id = "c1",
           .record_id = "r-3",
           .parent_id = "r-2",
           .record = ToolExecutionRecord{
               .tool_call_id = "c1",
               .tool_name = "bash",
               .arguments_json = "{}",
               .success = true,
               .content = "first\n",
           },
       }},
      {.revision = 11,
       .payload = RunFinished{.success = true}},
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
       .payload = BranchSwitched{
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

TEST_CASE("ReadModel: recovery retry and compaction state are recoverable from Base plus Patches") {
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
       .payload = RecordAppended{
           .record_id = "r-boundary",
           .parent_id = "",
           .record = CompactionBoundaryRecord{.summary = "small context",
                                              .compacted_record_count = 2},
       }},
      {.revision = 8, .payload = RunFinished{.success = true}},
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
       .payload = RunFinished{.success = false,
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
       .payload = ToolStarted{.tool = ActiveToolExecution{
                                  .tool_call_id = "c1",
                                  .tool_name = "bash",
                              }}},
      {.revision = 2,
       .payload = ToolOutputDelta{.tool_call_id = "c1",
                                  .stream = ReadToolStream::kStdout,
                                  .text = std::string(pike::session::kToolTailBytes,
                                                      'a')}},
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

TEST_CASE("ReadModel: queued-message patches replay into an exactly settled projection") {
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
      {.revision = 4, .payload = QueuedPromptsChanged{.prompts = follow_up_only}},
      {.revision = 5,
       .payload = RunFinished{.success = false,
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
      *applied, ReadModelPatch{.revision = 6,
                               .payload = QueuedPromptsChanged{}});
  CHECK(cleared.queued_prompts.empty());
  CHECK(cleared.settled());

  // One-patch-at-a-time application is identical to the whole stream.
  ReadModelBase stepwise = base;
  for (const ReadModelPatch& patch : patches) {
    stepwise = ApplyReadModelPatch(stepwise, patch);
  }
  CHECK(stepwise == *applied);
}
