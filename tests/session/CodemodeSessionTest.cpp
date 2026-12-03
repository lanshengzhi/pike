#include "SessionTestFixture.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "pike/ai/ModelRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/FileUtils.hpp"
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
using pike::test::OpenInMemorySession;
using pike::test::SubmitPromptAndWait;
using pike::test::TempDir;
using pike::tools::ToolPipeline;

StreamEvent CodemodeCall(std::string id, std::string_view code,
                         std::optional<std::uint64_t> timeout_ms = {}) {
  std::string args;
  if (timeout_ms.has_value()) {
    (void)glz::write_json(glz::obj{"code", code, "timeout_ms", *timeout_ms},
                          args);
  } else {
    (void)glz::write_json(glz::obj{"code", code}, args);
  }
  return ToolCall{
      .index = 0,
      .id = std::move(id),
      .name = "codemode",
      .arguments = std::move(args),
  };
}

pid_t ParsePidFile(const std::string& path) {
  const auto text = pike::ReadFileToString(path);
  if (!text.has_value() || text->empty()) {
    return 0;
  }
  char* end = nullptr;
  const long val = std::strtol(text->c_str(), &end, 10);
  return (end != text->c_str() && val > 0) ? static_cast<pid_t>(val) : 0;
}

bool IsPidDead(pid_t pid) {
  if (pid <= 0) {
    return true;
  }
  return ::kill(pid, 0) == -1 && errno == ESRCH;
}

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
  std::optional<pike::session::ReadModelBase> initial_base;
  std::vector<ReadModelPatch> patches;
  std::size_t progress_patch_count = 0U;
  auto sub =
      coordinator.Subscribe([&loop, done_op, &finished, &initial_base, &patches,
                             &progress_patch_count](const ReadModelEvent& ev) {
        if (const auto* base = std::get_if<pike::session::ReadModelBase>(&ev)) {
          initial_base = *base;
          return;
        }
        const auto* patch = std::get_if<ReadModelPatch>(&ev);
        if (patch == nullptr) {
          return;
        }
        patches.push_back(*patch);
        if (std::holds_alternative<pike::session::ToolProgressUpdated>(
                patch->payload)) {
          ++progress_patch_count;
        }
        if (const auto* rf = std::get_if<RunFinished>(&patch->payload)) {
          finished = *rf;
          loop.Complete(done_op);
        }
      });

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
    nested_pid = ParsePidFile(pid_file);
    if (nested_pid > 0 || pike::EventLoop::Now() >= poll_deadline) {
      CHECK(coordinator.Submit(SessionCommand{InterruptRun{}}).has_value());
      return;
    }
    (void)loop.ScheduleTimerAfter(10ms, poll_and_interrupt);
  };
  (void)loop.ScheduleTimerAfter(10ms, poll_and_interrupt);

  REQUIRE(loop.RunUntil(done_op, pike::EventLoop::Now() + 10s).has_value());
  sub.Reset();

  REQUIRE(finished.has_value());
  CHECK(finished->outcome == RunOutcome::kAborted);
  CHECK(coordinator.Snapshot().last_outcome == RunOutcome::kAborted);
  CHECK(coordinator.Snapshot().active_tools.empty());
  CHECK(progress_patch_count >= 1U);
  REQUIRE(initial_base.has_value());
  if (initial_base.has_value()) {
    const auto applied =
        pike::session::ApplyReadModelPatches(*initial_base, patches);
    REQUIRE(applied.has_value());
    CHECK(*applied == coordinator.Snapshot());
  }
  REQUIRE(nested_pid > 0);
  CHECK(IsPidDead(nested_pid));

  // Verify side effect from completed nested `write` remained on disk.
  const auto persisted =
      pike::ReadFileToString(workspace.Path() + "/written_before_abort.txt");
  REQUIRE(persisted.has_value());
  CHECK(*persisted == "side-effect-kept");

  // Inspect committed ToolExecutionRecord and AssistantTurnRecord.
  const auto snapshot = coordinator.Snapshot();
  const ToolExecutionRecord* cm_rec = nullptr;
  const AssistantTurnRecord* asst_rec = nullptr;
  for (const auto& entry : snapshot.records) {
    if (const auto* tr = std::get_if<ToolExecutionRecord>(&entry.record)) {
      if (tr->tool_call_id == "cm_abort_1") {
        cm_rec = tr;
      }
    } else if (const auto* ar =
                   std::get_if<AssistantTurnRecord>(&entry.record)) {
      asst_rec = ar;
    }
  }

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

    glz::generic details{};
    REQUIRE(!glz::read_json(details, cm_rec->details_json));
    CHECK(details["script_stop"].get_string() == "aborted");
    CHECK(details["nested_calls_total"].as<std::uint64_t>() == 2U);
    CHECK(details["nested_calls_ok"].as<std::uint64_t>() == 1U);
    CHECK(details["nested_calls_cancelled"].as<std::uint64_t>() == 1U);
  }
  REQUIRE(asst_rec != nullptr);
}

TEST_CASE(
    "Session Coordinator: Script Execution failure framing and session-scoped "
    "Output Spill persist cleanly across turns") {
  pike::EventLoop loop;
  TempDir workspace;
  const std::string artifacts_dir = workspace.Path() + "/artifacts";
  ToolPipeline pipeline{
      loop,
      {
          .workspace_root = workspace.Path(),
          .codemode = {.memory_limit_bytes = std::uint64_t{4} * 1024U * 1024U},
          .artifacts_dir = artifacts_dir,
      }};

  MockScript script;
  script.turns = {
      MockTurn{.events = {CodemodeCall(
                              "cm_oom",
                              "text('before-session-oom');\n"
                              "const b = new Uint8Array(16 * 1024 * 1024);\n"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {CodemodeCall(
                              "cm_big",
                              "const out = [];\n"
                              "for (let i = 1; i <= 2500; ++i) {\n"
                              "  out.push('SESS-LINE-' + String(i).padStart(4, "
                              "'0'));\n"
                              "}\n"
                              "return out.join('\\n');\n"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "recovered-and-spilled"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  auto adapter = ModelRuntime::CreateMock(std::move(script));
  auto owned_coord = OpenInMemorySession(
      loop, adapter, pipeline, "s-cm-spill-session", {.model = "mock-model"});
  auto& coordinator = *owned_coord;

  REQUIRE(SubmitPromptAndWait(loop, coordinator,
                              SubmitPrompt{.prompt = "test codemode"})
              .has_value());

  std::unordered_map<std::string, ToolExecutionRecord> records;
  for (const auto& entry : coordinator.Snapshot().records) {
    if (const auto* tr = std::get_if<ToolExecutionRecord>(&entry.record)) {
      records.emplace(tr->tool_call_id, *tr);
    }
  }
  REQUIRE(records.contains("cm_oom"));
  REQUIRE(records.contains("cm_big"));

  const ToolExecutionRecord& oom = records.at("cm_oom");
  CAPTURE(oom.content);
  CHECK_FALSE(oom.success);
  CHECK(oom.content.find("Error[") == std::string::npos);
  CHECK(oom.content.find("[codemode memory_limit") != std::string::npos);
  CHECK(oom.content.find("before-session-oom") != std::string::npos);
  {
    glz::generic details{};
    REQUIRE(!glz::read_json(details, oom.details_json));
    CHECK(details["script_stop"].get_string() == "memory_limit");
  }

  const ToolExecutionRecord& big = records.at("cm_big");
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
    glz::generic details{};
    REQUIRE(!glz::read_json(details, big.details_json));
    CHECK(details["script_stop"].get_string() == "completed");
    CHECK(details["truncated"].get_boolean() == true);
    CHECK(details["spill_path"].get_string() == big.spilled_output_path);
    CHECK(details["total_lines"].as<std::uint64_t>() == 2500U);
  }

  // Verify the spilled session file can be read directly via `read`.
  std::string read_args;
  (void)glz::write_json(
      glz::obj{"path", big.spilled_output_path, "offset", 500, "limit", 3},
      read_args);
  const std::vector<pike::tools::ToolCallRequest> read_calls{
      {.id = "rd_sess_spill",
       .name = "read",
       .arguments = std::move(read_args)},
  };
  const pike::OpId read_done = loop.CreateOp();
  std::vector<pike::tools::ToolOutcome> read_outcomes;
  (void)pipeline.StartBatch(
      read_calls, [&loop, read_done,
                   &read_outcomes](std::vector<pike::tools::ToolOutcome> out) {
        read_outcomes = std::move(out);
        loop.Complete(read_done);
      });
  REQUIRE(loop.RunUntil(read_done, pike::EventLoop::Now() + 5s).has_value());
  REQUIRE(read_outcomes.size() == 1U);
  CHECK(read_outcomes[0].success);
  CHECK(read_outcomes[0].content.find("SESS-LINE-0500") != std::string::npos);
  CHECK(read_outcomes[0].content.find("SESS-LINE-0502") != std::string::npos);
}

TEST_CASE(
    "Session Coordinator: streams live Script Execution progress through Read "
    "Model with zero orphan active tools") {
  using pike::session::ApplyReadModelPatch;
  using pike::session::ApplyReadModelPatches;
  using pike::session::ReadModelBase;
  using pike::session::ToolProgressUpdated;
  using pike::session::ToolStarted;
  using pike::tools::codemode::CodemodeDetailsWire;
  using pike::tools::codemode::CodemodeProgressWire;

  pike::EventLoop loop;
  TempDir workspace;
  pike::test::WriteFile(workspace.Path() + "/secret_input.txt",
                        "SECRET_FILE_BODY_FROM_DISK");
  ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};

  const std::string script_code = R"(
    const body = await tools.read({ path: "secret_input.txt" });
    const sh = await tools.bash({ command: "cat secret_input.txt" });
    await tools.write({ path: "out_flag.txt", content: "ok" });
    return "SCRIPT_OUTPUT_MARKER|" + body.trim() + "|" + sh.output.trim();
  )";

  MockScript script;
  script.turns = {
      MockTurn{.events = {CodemodeCall("cm_live_1", script_code),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "done-live-progress"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  auto adapter = ModelRuntime::CreateMock(std::move(script));
  auto owned_coord = OpenInMemorySession(loop, adapter, pipeline, "s-cm-live",
                                         {.model = "mock-model"});
  auto& coordinator = *owned_coord;

  std::optional<ReadModelBase> initial_base;
  std::vector<ReadModelPatch> patches;
  std::vector<std::string> started_tool_names;
  std::vector<ToolProgressUpdated> progress_patches;
  ReadModelBase replayed{};
  bool saw_active_progress_in_projection = false;
  bool ever_saw_nested_active_tool = false;

  auto sub = coordinator.Subscribe([&](const ReadModelEvent& ev) {
    if (const auto* base = std::get_if<ReadModelBase>(&ev)) {
      initial_base = *base;
      replayed = *base;
      return;
    }
    const auto& patch = std::get<ReadModelPatch>(ev);
    patches.push_back(patch);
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
  });

  REQUIRE(SubmitPromptAndWait(loop, coordinator,
                              SubmitPrompt{.prompt = "run live progress"})
              .has_value());
  sub.Reset();

  REQUIRE(initial_base.has_value());
  CHECK_FALSE(ever_saw_nested_active_tool);
  CHECK(started_tool_names == std::vector<std::string>{"codemode"});
  REQUIRE(progress_patches.size() >= 2U);
  CHECK(saw_active_progress_in_projection);

  // Every progress patch must deserialize into body-free CodemodeProgressWire.
  for (const ToolProgressUpdated& tp : progress_patches) {
    CHECK(tp.tool_call_id == "cm_live_1");
    CHECK(tp.progress_json.find("SECRET_FILE_BODY_FROM_DISK") ==
          std::string::npos);
    CHECK(tp.progress_json.find("SCRIPT_OUTPUT_MARKER") == std::string::npos);
    CodemodeProgressWire parsed{};
    REQUIRE(!glz::read_json(parsed, tp.progress_json));
    CHECK(parsed.nested_calls_total >= 1U);
  }
  if (!progress_patches.empty()) {
    CodemodeProgressWire last{};
    REQUIRE(!glz::read_json(last, progress_patches.back().progress_json));
    CHECK(last.nested_calls_total == 3U);
    CHECK(last.nested_calls_running == 0U);
    CHECK(last.nested_calls_ok == 3U);
    REQUIRE(last.calls.size() == 3U);
    CHECK(last.calls[0].name == "read");
    CHECK(last.calls[1].name == "bash");
    CHECK(last.calls[2].name == "write");
  }

  // Strict ADR-0002 equivalence: Apply(Base, Patches...) == Snapshot().
  const auto applied = ApplyReadModelPatches(*initial_base, patches);
  REQUIRE(applied.has_value());
  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(*applied == snapshot);
  CHECK(snapshot.active_tools.empty());

  // Terminal ToolExecutionRecord carries body-free CodemodeDetailsWire.
  const ToolExecutionRecord* cm_rec = nullptr;
  for (const auto& entry : snapshot.records) {
    if (const auto* tr = std::get_if<ToolExecutionRecord>(&entry.record)) {
      if (tr->tool_call_id == "cm_live_1") {
        cm_rec = tr;
      }
    }
  }
  REQUIRE(cm_rec != nullptr);
  if (cm_rec != nullptr) {
    CHECK(cm_rec->details_json.find("SECRET_FILE_BODY_FROM_DISK") ==
          std::string::npos);
    CHECK(cm_rec->details_json.find("SCRIPT_OUTPUT_MARKER") ==
          std::string::npos);
    CodemodeDetailsWire details{};
    REQUIRE(!glz::read_json(details, cm_rec->details_json));
    CHECK(details.script_stop == "completed");
    CHECK(details.nested_calls_total == 3U);
    CHECK(details.nested_calls_ok == 3U);
    REQUIRE(details.calls.size() == 3U);
    CHECK(details.calls[0].name == "read");
    CHECK(details.calls[1].name == "bash");
    CHECK(details.calls[2].name == "write");
  }
}
