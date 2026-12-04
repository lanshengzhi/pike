#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/tools/CodemodeDetailsWire.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::ai::FinishReason;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ModelRuntime;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ToolCall;
using pike::session::AssistantTurnRecord;
using pike::session::InterruptRun;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RunFinished;
using pike::session::RunOutcome;
using pike::session::SessionCommand;
using pike::session::SubmitPrompt;
using pike::session::ToolExecutionRecord;
using pike::test::CodemodeCall;
using pike::test::FindRecord;
using pike::test::FindToolRecord;
using pike::test::IsPidAlive;
using pike::test::LastAssistantText;
using pike::test::OpenInMemorySession;
using pike::test::ReadPidFile;
using pike::test::SessionHarness;
using pike::test::StreamRecorder;
using pike::test::SubmitPromptAndWait;
using pike::test::TempDir;
using pike::test::TextTurn;
using pike::test::ToolTurn;
using pike::test::VerifyPatchesMatchSnapshot;
using pike::tools::ToolPipeline;

}  // namespace

TEST_CASE(
    "Session Coordinator: Interrupt during Script Execution aborts nested "
    "calls, preserves partial output and call summary, and settles as "
    "Aborted") {
  pike::EventLoop loop;
  TempDir workspace;
  const std::string artifacts_dir = workspace.Path() + "/artifacts";
  ToolPipeline pipeline{
      loop,
      {
          .workspace_root = workspace.Path(),
          .bash = {.termination_grace = 150ms, .interrupt_settle_wait = 300ms},
          .artifacts_dir = artifacts_dir,
      }};

  const std::string pid_file = workspace.Path() + "/session_abort_nested.pid";
  const std::string script_code =
      "await tools.write({ path: 'written_before_abort.txt', content: "
      "'side-effect-kept' });\n"
      "text('partial-session-output');\n"
      "console.log('partial-session-log');\n"
      "await tools.bash({ command: \"echo $$ > '" +
      pid_file + "'; exec sleep 30\" });\n";

  MockScript script;
  script.turns = {
      MockTurn{.events = {CodemodeCall("cm_abort_1", script_code),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
  };
  auto adapter = ModelRuntime::CreateMock(std::move(script));
  auto owned_coord = OpenInMemorySession(loop, adapter, pipeline, "s-cm-abort",
                                         {.model = "mock-model"});
  auto& coordinator = *owned_coord;

  const pike::OpId done_op = loop.CreateOp();
  std::optional<RunFinished> finished;
  StreamRecorder recorder{
      coordinator, [&loop, done_op, &finished](const ReadModelEvent& ev) {
        if (const auto* patch = std::get_if<ReadModelPatch>(&ev)) {
          if (const auto* rf = std::get_if<RunFinished>(&patch->payload)) {
            finished = *rf;
            loop.Complete(done_op);
          }
        }
      }};

  REQUIRE(
      coordinator.Submit(SessionCommand{SubmitPrompt{.prompt = "run codemode"}})
          .has_value());

  pid_t nested_pid = 0;
  const auto poll_deadline = pike::EventLoop::Now() + 5s;
  std::function<void()> poll_and_interrupt;
  poll_and_interrupt = [&]() {
    if (finished.has_value()) {
      return;
    }
    nested_pid = ReadPidFile(pid_file).value_or(0);
    if (nested_pid > 0 || pike::EventLoop::Now() >= poll_deadline) {
      CHECK(coordinator.Submit(SessionCommand{InterruptRun{}}).has_value());
      return;
    }
    (void)loop.ScheduleTimerAfter(10ms, poll_and_interrupt);
  };
  (void)loop.ScheduleTimerAfter(10ms, poll_and_interrupt);

  REQUIRE(loop.RunUntil(done_op, pike::EventLoop::Now() + 10s).has_value());
  recorder.Reset();

  REQUIRE(finished.has_value());
  CHECK(finished->outcome == RunOutcome::kAborted);
  CHECK(coordinator.Snapshot().last_outcome == RunOutcome::kAborted);
  CHECK(coordinator.Snapshot().active_tools.empty());
  CHECK(pike::test::CountPatches<pike::session::ToolProgressUpdated>(
            recorder.Captured().patches) >= 1U);
  REQUIRE(recorder.Captured().saw_base);
  (void)VerifyPatchesMatchSnapshot(recorder, coordinator.Snapshot());
  REQUIRE(nested_pid > 0);
  CHECK_FALSE(IsPidAlive(nested_pid));

  // Verify side effect from completed nested `write` remained on disk.
  const auto persisted =
      pike::ReadFileToString(workspace.Path() + "/written_before_abort.txt");
  REQUIRE(persisted.has_value());
  CHECK(*persisted == "side-effect-kept");

  // Inspect committed ToolExecutionRecord and AssistantTurnRecord.
  const auto snapshot = coordinator.Snapshot();
  const ToolExecutionRecord* cm_rec = FindToolRecord(snapshot, "cm_abort_1");
  const auto* asst_rec = FindRecord<AssistantTurnRecord>(
      snapshot, [](const AssistantTurnRecord&) { return true; });

  REQUIRE(cm_rec != nullptr);
  if (cm_rec != nullptr) {
    CAPTURE(cm_rec->content);
    CHECK_FALSE(cm_rec->success);
    CHECK(cm_rec->error_code == "Cancelled");
    CHECK(cm_rec->content.find("Error[") == std::string::npos);
    CHECK(cm_rec->content.find("[codemode aborted") != std::string::npos);
    CHECK(cm_rec->content.find("partial-session-output") != std::string::npos);
    CHECK(cm_rec->content.find("partial-session-log") != std::string::npos);
    CHECK(cm_rec->content.find("side effects are not undone") !=
          std::string::npos);
    CHECK(cm_rec->content.find("write") != std::string::npos);
    CHECK(cm_rec->content.find("bash") != std::string::npos);
    CHECK(cm_rec->details_json.find("partial-session-output") ==
          std::string::npos);

    const auto details = pike::test::ParseJson(cm_rec->details_json);
    CHECK(details.GetString("script_stop") == "aborted");
    CHECK(details.GetUint64("nested_calls_total") == 2U);
    CHECK(details.GetUint64("nested_calls_ok") == 1U);
    CHECK(details.GetUint64("nested_calls_cancelled") == 1U);
  }
  REQUIRE(asst_rec != nullptr);
}

TEST_CASE(
    "Session Coordinator: Script Execution failure framing and session-scoped "
    "Output Spill persist cleanly across turns") {
  SessionHarness h{
      MockScript{
          .turns =
              {
                  ToolTurn({CodemodeCall(
                      "cm_oom",
                      "text('before-session-oom');\n"
                      "const b = new Uint8Array(16 * 1024 * 1024);\n")}),
                  ToolTurn({CodemodeCall(
                      "cm_big",
                      "const out = [];\n"
                      "for (let i = 1; i <= 2500; ++i) {\n"
                      "  out.push('SESS-LINE-' + String(i).padStart(4, '0'));\n"
                      "}\n"
                      "return out.join('\\n');\n")}),
                  TextTurn("recovered-and-spilled"),
              }},
      "s-cm-spill-session",
      {.model = "mock-model"},
      {.codemode = {.memory_limit_bytes = std::uint64_t{4} * 1024U * 1024U}}};

  REQUIRE(h.Prompt("test codemode").has_value());
  CHECK(LastAssistantText(h.Snapshot()) == "recovered-and-spilled");

  const ToolExecutionRecord* oom_ptr = h.FindTool("cm_oom");
  const ToolExecutionRecord* big_ptr = h.FindTool("cm_big");
  REQUIRE(oom_ptr != nullptr);
  REQUIRE(big_ptr != nullptr);

  const ToolExecutionRecord& oom = *oom_ptr;
  CAPTURE(oom.content);
  CHECK_FALSE(oom.success);
  CHECK(oom.content.find("Error[") == std::string::npos);
  CHECK(oom.content.find("[codemode memory_limit") != std::string::npos);
  CHECK(oom.content.find("before-session-oom") != std::string::npos);
  {
    const auto details = pike::test::ParseJson(oom.details_json);
    CHECK(details.GetString("script_stop") == "memory_limit");
  }

  const ToolExecutionRecord& big = *big_ptr;
  CAPTURE(big.content);
  CHECK(big.success);
  CHECK_FALSE(big.spilled_output_path.empty());
  CHECK(big.spilled_output_path.find("s-cm-spill-session") !=
        std::string::npos);
  CHECK(big.spilled_output_path.find("cm_big.log") != std::string::npos);
  CHECK(big.content.find("SESS-LINE-0001") != std::string::npos);
  CHECK(big.content.find("SESS-LINE-2500") != std::string::npos);
  CHECK(big.content.find("SESS-LINE-0500") == std::string::npos);
  CHECK(big.details_json.find("SESS-LINE-0001") == std::string::npos);
  {
    const auto details = pike::test::ParseJson(big.details_json);
    CHECK(details.GetString("script_stop") == "completed");
    CHECK(details.GetBool("truncated") == true);
    CHECK(details.GetString("spill_path") == big.spilled_output_path);
    CHECK(details.GetUint64("total_lines") == 2500U);
  }

  // Verify the spilled session file can be read directly via `read`.
  pike::json::Writer read_w;
  read_w.BeginObject();
  read_w.Field("path", big.spilled_output_path);
  read_w.Field("offset", 500);
  read_w.Field("limit", 3);
  read_w.EndObject();
  std::string read_args = read_w.Finish();
  const std::vector<pike::tools::ToolCallRequest> read_calls{
      {.id = "rd_sess_spill",
       .name = "read",
       .arguments = std::move(read_args)},
  };
  const pike::OpId read_done = h.loop.CreateOp();
  std::vector<pike::tools::ToolOutcome> read_outcomes;
  (void)h.pipeline.StartBatch(
      read_calls, [&h, read_done,
                   &read_outcomes](std::vector<pike::tools::ToolOutcome> out) {
        read_outcomes = std::move(out);
        h.loop.Complete(read_done);
      });
  REQUIRE(h.loop.RunUntil(read_done, pike::EventLoop::Now() + 5s).has_value());
  REQUIRE(read_outcomes.size() == 1U);
  CHECK(read_outcomes[0].success);
  CHECK(read_outcomes[0].content.find("SESS-LINE-0500") != std::string::npos);
  CHECK(read_outcomes[0].content.find("SESS-LINE-0502") != std::string::npos);
}

TEST_CASE(
    "Session Coordinator: streams live Script Execution progress through Read "
    "Model with zero orphan active tools") {
  using pike::session::ApplyReadModelPatch;
  using pike::session::ReadModelBase;
  using pike::session::ToolProgressUpdated;
  using pike::session::ToolStarted;
  using pike::tools::codemode::CodemodeDetailsWire;
  using pike::tools::codemode::CodemodeProgressWire;

  const std::string script_code = R"(
    const body = await tools.read({ path: "secret_input.txt" });
    const sh = await tools.bash({ command: "cat secret_input.txt" });
    await tools.write({ path: "out_flag.txt", content: "ok" });
    return "SCRIPT_OUTPUT_MARKER|" + body.trim() + "|" + sh.output.trim();
  )";

  SessionHarness h{
      MockScript{.turns = {ToolTurn({CodemodeCall("cm_live_1", script_code)}),
                           TextTurn("done-live-progress")}},
      "s-cm-live"};
  pike::test::WriteFile(h.workspace.Path() + "/secret_input.txt",
                        "SECRET_FILE_BODY_FROM_DISK");

  std::vector<std::string> started_tool_names;
  std::vector<ToolProgressUpdated> progress_patches;
  ReadModelBase replayed{};
  bool saw_active_progress_in_projection = false;
  bool ever_saw_nested_active_tool = false;

  StreamRecorder recorder{
      h.coordinator, [&](const ReadModelEvent& ev) {
        if (const auto* base = std::get_if<ReadModelBase>(&ev)) {
          replayed = *base;
          return;
        }
        const auto& patch = std::get<ReadModelPatch>(ev);
        replayed = ApplyReadModelPatch(replayed, patch);
        for (const auto& active : replayed.active_tools) {
          if (active.tool_name != "codemode") {
            ever_saw_nested_active_tool = true;
          }
        }
        if (const auto* ts = std::get_if<ToolStarted>(&patch.payload)) {
          started_tool_names.push_back(ts->tool.tool_name);
        } else if (const auto* tp =
                       std::get_if<ToolProgressUpdated>(&patch.payload)) {
          progress_patches.push_back(*tp);
          if (replayed.active_tools.size() == 1U &&
              replayed.active_tools[0].tool_call_id == "cm_live_1" &&
              replayed.active_tools[0].progress_json == tp->progress_json) {
            saw_active_progress_in_projection = true;
          }
        }
      }};

  REQUIRE(h.Prompt("run live progress").has_value());
  recorder.Reset();

  REQUIRE(recorder.Captured().saw_base);
  CHECK_FALSE(ever_saw_nested_active_tool);
  CHECK(started_tool_names == std::vector<std::string>{"codemode"});
  REQUIRE(progress_patches.size() >= 2U);
  CHECK(saw_active_progress_in_projection);

  // Every progress patch must deserialize into body-free CodemodeProgressWire.
  for (const ToolProgressUpdated& tp : progress_patches) {
    CAPTURE(tp.progress_json);
    CHECK(tp.tool_call_id == "cm_live_1");
    CHECK(tp.progress_json.find("SECRET_FILE_BODY_FROM_DISK") ==
          std::string::npos);
    CHECK(tp.progress_json.find("SCRIPT_OUTPUT_MARKER") == std::string::npos);
    const CodemodeProgressWire parsed =
        pike::test::ParseCodemodeProgressJson(tp.progress_json);
    CHECK(parsed.nested_calls_total >= 1U);
  }
  if (!progress_patches.empty()) {
    const CodemodeProgressWire last = pike::test::ParseCodemodeProgressJson(
        progress_patches.back().progress_json);
    CHECK(last.nested_calls_total == 3U);
    CHECK(last.nested_calls_running == 0U);
    CHECK(last.nested_calls_ok == 3U);
    REQUIRE(last.calls.size() == 3U);
    CHECK(last.calls[0].name == "read");
    CHECK(last.calls[1].name == "bash");
    CHECK(last.calls[2].name == "write");
  }

  // Strict ADR-0002 equivalence: Apply(Base, Patches...) == Snapshot().
  const ReadModelBase& snapshot = h.Snapshot();
  (void)VerifyPatchesMatchSnapshot(recorder, snapshot);
  CHECK(snapshot.active_tools.empty());
  CHECK(LastAssistantText(snapshot) == "done-live-progress");

  // Terminal ToolExecutionRecord carries body-free CodemodeDetailsWire.
  const ToolExecutionRecord* cm_rec = h.FindTool("cm_live_1");
  REQUIRE(cm_rec != nullptr);
  if (cm_rec != nullptr) {
    CHECK(cm_rec->details_json.find("SECRET_FILE_BODY_FROM_DISK") ==
          std::string::npos);
    CHECK(cm_rec->details_json.find("SCRIPT_OUTPUT_MARKER") ==
          std::string::npos);
    const CodemodeDetailsWire details =
        pike::test::ParseCodemodeDetailsJson(cm_rec->details_json);
    CHECK(details.script_stop == "completed");
    CHECK(details.nested_calls_total == 3U);
    CHECK(details.nested_calls_ok == 3U);
    REQUIRE(details.calls.size() == 3U);
    CHECK(details.calls[0].name == "read");
    CHECK(details.calls[1].name == "bash");
    CHECK(details.calls[2].name == "write");
  }
}
