#include "TestDsl.hpp"

#include "pike/tools/CodemodeDetailsWire.hpp"

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

}  // namespace

TEST_CASE("SessionCoordinator: Interrupt during Script Execution aborts") {
  SessionHarness h{
      {},
      "s-cm-abort",
      {.model = "mock-model"},
      {.bash = {.termination_grace = 150ms, .interrupt_settle_wait = 300ms}}};
  const std::string pf = h.workspace.Path() + "/session_abort_nested.pid";
  const std::string code =
      "await "
      "tools.write({path:'written_before_abort.txt',content:'side-effect-kept'}"
      ");"
      "text('partial-session-output');console.log('partial-session-log');"
      "await tools.bash({command:\"echo $$ > '" +
      pf + "'; exec sleep 30\"});";
  auto rt = ModelRuntime::CreateMock(
      {.turns = {ToolTurn({CodemodeCall("cm_abort_1", code)})}});
  auto owned = OpenInMemorySession(h.loop, rt, h.pipeline, "s-cm-abort2",
                                   {.model = "mock-model"});
  auto& c = *owned;
  const OpId done = h.loop.CreateOp();
  std::optional<RunFinished> fin;
  StreamRecorder rec{
      c, [&](const ReadModelEvent& ev) {
        if (const auto* p = std::get_if<ReadModelPatch>(&ev))
          if (const auto* rf = std::get_if<RunFinished>(&p->payload)) {
            fin = *rf;
            h.loop.Complete(done);
          }
      }};
  REQUIRE(c.Submit(SubmitPrompt{"run codemode"}).has_value());
  pid_t npid = 0;
  const auto dl = EventLoop::Now() + 5s;
  std::function<void()> poll;
  poll = [&] {
    if (fin) return;
    npid = ReadPidFile(pf).value_or(0);
    if (npid > 0 || EventLoop::Now() >= dl) {
      CHECK(c.Submit(InterruptRun{}).has_value());
      return;
    }
    (void)h.loop.ScheduleTimerAfter(10ms, poll);
  };
  (void)h.loop.ScheduleTimerAfter(10ms, poll);
  REQUIRE(h.loop.RunUntil(done, EventLoop::Now() + 10s).has_value());
  rec.Reset();

  REQUIRE(fin.has_value());
  CHECK(fin->outcome == RunOutcome::kAborted);
  CHECK(c.Snapshot().last_outcome == RunOutcome::kAborted);
  CHECK(c.Snapshot().active_tools.empty());
  CHECK(CountPatches<ToolProgressUpdated>(rec.Captured().patches) >= 1U);
  REQUIRE(rec.Captured().saw_base);
  VerifyPatchesMatchSnapshot(rec, c.Snapshot());
  REQUIRE(npid > 0);
  CHECK_FALSE(IsPidAlive(npid));
  CHECK(ReadFile(h.workspace.Path() + "/written_before_abort.txt") ==
        "side-effect-kept");
  const auto* cm = FindToolRecord(c.Snapshot(), "cm_abort_1");
  REQUIRE(cm != nullptr);
  CAPTURE(cm->content);
  CHECK_FALSE(cm->success);
  CHECK(cm->error_code == "Cancelled");
  CHECK(cm->content.find("Error[") == std::string::npos);
  CheckContainsAll(
      cm->content,
      {"[codemode aborted", "partial-session-output", "partial-session-log",
       "side effects are not undone", "write", "bash"});
  CHECK(cm->details_json.find("partial-session-output") == std::string::npos);
  const auto det = ParseJson(cm->details_json);
  CHECK(det.GetString("script_stop") == "aborted");
  CHECK(det.GetUint64("nested_calls_total") == 2U);
  CHECK(det.GetUint64("nested_calls_ok") == 1U);
  CHECK(det.GetUint64("nested_calls_cancelled") == 1U);
  CHECK(FindRecord<AssistantTurnRecord>(
            c.Snapshot(), [](const auto&) { return true; }) != nullptr);
}

TEST_CASE("SessionCoordinator: Script Execution OOM framing and spill") {
  SessionHarness h{
      {.turns = {ToolTurn({CodemodeCall("cm_oom",
                                        "text('before-session-oom');const "
                                        "b=new Uint8Array(16*1024*1024);")}),
                 ToolTurn({CodemodeCall(
                     "cm_big",
                     "const o=[];for(let "
                     "i=1;i<=2500;++i)o.push('SESS-LINE-'+String(i).padStart(4,"
                     "'0'));return o.join('\\n');")}),
                 TextTurn("recovered-and-spilled")}},
      "s-cm-spill-session",
      {.model = "mock-model"},
      {.codemode = {.memory_limit_bytes = std::uint64_t{4} * 1024U * 1024U}}};
  REQUIRE(h.Prompt("test codemode").has_value());
  CHECK(LastAssistantText(h.Snapshot()) == "recovered-and-spilled");
  const auto *oom = h.FindTool("cm_oom"), *big = h.FindTool("cm_big");
  REQUIRE(oom != nullptr);
  REQUIRE(big != nullptr);
  CHECK_FALSE(oom->success);
  CHECK(oom->content.find("Error[") == std::string::npos);
  CheckContainsAll(oom->content,
                   {"[codemode memory_limit", "before-session-oom"});
  CHECK(ParseJson(oom->details_json).GetString("script_stop") ==
        "memory_limit");

  CHECK(big->success);
  CheckContainsAll(big->spilled_output_path,
                   {"s-cm-spill-session", "cm_big.log"});
  CheckContainsAll(big->content, {"SESS-LINE-0001", "SESS-LINE-2500"});
  CHECK(big->content.find("SESS-LINE-0500") == std::string::npos);
  CHECK(big->details_json.find("SESS-LINE-0001") == std::string::npos);
  const auto bd = ParseJson(big->details_json);
  CHECK(bd.GetString("script_stop") == "completed");
  CHECK(bd.GetBool("truncated") == true);
  CHECK(bd.GetString("spill_path") == big->spilled_output_path);
  CHECK(bd.GetUint64("total_lines") == 2500U);

  const auto rd = ExecuteBatchSync(
      h.loop, h.pipeline,
      std::vector<ToolCallRequest>{
          {.id = "rd_sess_spill",
           .name = "read",
           .arguments = MakeReadArgs(big->spilled_output_path, 500, 3)}},
      5s);
  REQUIRE(rd.size() == 1U);
  CHECK(rd[0].success);
  CheckContainsAll(rd[0].content, {"SESS-LINE-0500", "SESS-LINE-0502"});
}

TEST_CASE("SessionCoordinator: live Script Execution progress, zero orphans") {
  const std::string code =
      "const b=await tools.read({path:'secret_input.txt'});"
      "const s=await tools.bash({command:'cat secret_input.txt'});"
      "await tools.write({path:'out_flag.txt',content:'ok'});"
      "return 'SCRIPT_OUTPUT_MARKER|'+b.trim()+'|'+s.output.trim();";
  SessionHarness h{{.turns = {ToolTurn({CodemodeCall("cm_live_1", code)}),
                              TextTurn("done-live-progress")}},
                   "s-cm-live"};
  WriteFile(h.workspace.Path() + "/secret_input.txt",
            "SECRET_FILE_BODY_FROM_DISK");
  std::vector<std::string> started;
  std::vector<ToolProgressUpdated> upd;
  ReadModelBase rep{};
  bool saw_proj = false, saw_nested = false;
  StreamRecorder rec{
      h.coordinator, [&](const ReadModelEvent& ev) {
        if (const auto* b = std::get_if<ReadModelBase>(&ev)) {
          rep = *b;
          return;
        }
        const auto& p = std::get<ReadModelPatch>(ev);
        rep = ApplyReadModelPatch(rep, p);
        for (const auto& a : rep.active_tools)
          if (a.tool_name != "codemode") saw_nested = true;
        if (const auto* ts = std::get_if<ToolStarted>(&p.payload))
          started.push_back(ts->tool.tool_name);
        else if (const auto* tp =
                     std::get_if<ToolProgressUpdated>(&p.payload)) {
          upd.push_back(*tp);
          if (rep.active_tools.size() == 1U &&
              rep.active_tools[0].tool_call_id == "cm_live_1" &&
              rep.active_tools[0].progress_json == tp->progress_json)
            saw_proj = true;
        }
      }};
  REQUIRE(h.Prompt("run live progress").has_value());
  rec.Reset();
  REQUIRE(rec.Captured().saw_base);
  CHECK_FALSE(saw_nested);
  CHECK(started == std::vector<std::string>{"codemode"});
  REQUIRE(upd.size() >= 2U);
  CHECK(saw_proj);
  for (const auto& tp : upd) {
    CAPTURE(tp.progress_json);
    CHECK(tp.tool_call_id == "cm_live_1");
    CheckContainsNone(tp.progress_json,
                      {"SECRET_FILE_BODY_FROM_DISK", "SCRIPT_OUTPUT_MARKER"});
    CHECK(ParseCodemodeProgressJson(tp.progress_json).nested_calls_total >= 1U);
  }
  const auto last = ParseCodemodeProgressJson(upd.back().progress_json);
  CHECK(last.nested_calls_total == 3U);
  CHECK(last.nested_calls_running == 0U);
  CHECK(last.nested_calls_ok == 3U);
  REQUIRE(last.calls.size() == 3U);
  CHECK(last.calls[0].name == "read");
  CHECK(last.calls[1].name == "bash");
  CHECK(last.calls[2].name == "write");
  VerifyPatchesMatchSnapshot(rec, h.Snapshot());
  CHECK(h.Snapshot().active_tools.empty());
  CHECK(LastAssistantText(h.Snapshot()) == "done-live-progress");

  const auto* cm = h.FindTool("cm_live_1");
  REQUIRE(cm != nullptr);
  CheckContainsNone(cm->details_json,
                    {"SECRET_FILE_BODY_FROM_DISK", "SCRIPT_OUTPUT_MARKER"});
  const auto det = ParseCodemodeDetailsJson(cm->details_json);
  CHECK(det.script_stop == "completed");
  CHECK(det.nested_calls_total == 3U);
  CHECK(det.nested_calls_ok == 3U);
  REQUIRE(det.calls.size() == 3U);
  CHECK(det.calls[0].name == "read");
  CHECK(det.calls[1].name == "bash");
  CHECK(det.calls[2].name == "write");
}
