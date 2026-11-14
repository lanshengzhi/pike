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
using pike::session::PromptAdmitted;
using pike::session::ReadModelBase;
using pike::session::ReadModelPatch;
using pike::session::ReadRecord;
using pike::session::ReadToolStream;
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
