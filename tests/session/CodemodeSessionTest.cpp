#include "TempSessionDir.hpp"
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
  // L6 Q82 / L5 Q253: Pike generates spill identity, never the call ID.
  CheckContainsAll(big->spilled_output_path, {"s-cm-spill-session", ".log"});
  CHECK(big->spilled_output_path.find("cm_big.log") == std::string::npos);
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

TEST_CASE(
    "SessionCoordinator: Script Store cross-turn, discard, and "
    "non-visibility") {
  SessionHarness h{
      {.turns =
           {
               // Turn 1: two sequential codemode calls in one batch.
               ToolTurn({
                   CodemodeCall("cm_s1",
                                "store('cursor', {page: 1, tag: 'v1'});"
                                "store('temp', 'drop-me');"
                                "store('empty_null', null);"
                                "return 'stored-1';"),
                   CodemodeCall(
                       "cm_s2",
                       "const c = load('cursor');"
                       "store('cursor', {page: c.page + 1, tag: 'v2'});"
                       "return {seenPage: c.page, hasTemp: load('temp')};"),
               }),
               TextTurn("turn1-done"),
               // Turn 2: failed script and timed-out script must discard
               // writes.
               ToolTurn({
                   CodemodeCall("cm_err",
                                "store('cursor', {page: 999});"
                                "store('poison', 'bad');"
                                "throw new Error('fail-after-store');"),
                   CodemodeCall("cm_to",
                                "store('poison_to', 'bad'); while (true) {}",
                                /*timeout_ms=*/120U),
               }),
               TextTurn("turn2-done"),
               // Turn 3: verify prior writes intact, poison absent, and delete
               // temp via store(key, undefined).
               ToolTurn({CodemodeCall(
                   "cm_s3",
                   "const before = {"
                   "  cursor: load('cursor'),"
                   "  temp: load('temp'),"
                   "  emptyNull: load('empty_null'),"
                   "  poison: load('poison') === undefined,"
                   "  poisonTo: load('poison_to') === undefined"
                   "};"
                   "store('temp', undefined);"
                   "return {before, tempAfter: load('temp') === undefined};")}),
               TextTurn("turn3-done"),
               // Turn 4: verify deletion persisted across turns.
               ToolTurn({CodemodeCall(
                   "cm_s4",
                   "return {"
                   "  cursor: load('cursor'),"
                   "  tempGone: load('temp') === undefined,"
                   "  emptyNullIsNull: load('empty_null') === null"
                   "};")}),
               TextTurn("turn4-done"),
           }},
      "s-cm-store-turns",
      {.model = "mock-model"},
      {.selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};

  REQUIRE(h.Prompt("turn 1").has_value());
  REQUIRE(h.Prompt("turn 2").has_value());
  REQUIRE(h.Prompt("turn 3").has_value());
  REQUIRE(h.Prompt("turn 4").has_value());

  const auto* cm2 = h.FindTool("cm_s2");
  REQUIRE(cm2 != nullptr);
  REQUIRE(cm2->success);
  const auto v2 = ParseJson(StripCodemodeHeader(cm2->content));
  CHECK(v2.GetInt64("seenPage") == 1);
  CHECK(v2.GetString("hasTemp") == "drop-me");

  const auto* cm_err = h.FindTool("cm_err");
  const auto* cm_to = h.FindTool("cm_to");
  REQUIRE(cm_err != nullptr);
  REQUIRE(cm_to != nullptr);
  CHECK_FALSE(cm_err->success);
  CHECK_FALSE(cm_to->success);

  const auto* cm3 = h.FindTool("cm_s3");
  REQUIRE(cm3 != nullptr);
  REQUIRE(cm3->success);
  const auto v3 = ParseJson(StripCodemodeHeader(cm3->content));
  const auto& before = RequireField(v3, "before");
  CHECK(RequireField(before, "cursor").GetInt64("page") == 2);
  CHECK(RequireField(before, "cursor").GetString("tag") == "v2");
  CHECK(before.GetString("temp") == "drop-me");
  CHECK(RequireField(before, "emptyNull").IsNull());
  CHECK(before.GetBool("poison") == true);
  CHECK(before.GetBool("poisonTo") == true);
  CHECK(v3.GetBool("tempAfter") == true);

  const auto* cm4 = h.FindTool("cm_s4");
  REQUIRE(cm4 != nullptr);
  REQUIRE(cm4->success);
  const auto v4 = ParseJson(StripCodemodeHeader(cm4->content));
  CHECK(RequireField(v4, "cursor").GetInt64("page") == 2);
  CHECK(v4.GetBool("tempGone") == true);
  CHECK(v4.GetBool("emptyNullIsNull") == true);

  // Only completed dirty scripts emit CodemodeStoreRecord (cm_s1, cm_s2, cm_s3;
  // NOT cm_err, NOT cm_to, NOT read-only cm_s4).
  std::size_t store_record_count = 0U;
  for (const auto& r : h.Snapshot().records) {
    if (r.record && std::holds_alternative<CodemodeStoreRecord>(*r.record)) {
      ++store_record_count;
    }
  }
  CHECK(store_record_count == 3U);

  // CodemodeStoreRecord must never appear in InferenceRequest::messages and
  // must keep system/tools prefix identical across all turns.
  const auto reqs = h.RecordedRequests();
  REQUIRE(reqs.size() == 8U);
  for (const auto& req : reqs) {
    CHECK(req.system == reqs[0].system);
    CHECK(req.tools == reqs[0].tools);
    for (const auto& msg : req.messages) {
      CHECK(msg.content.find("codemode_store") == std::string::npos);
    }
  }

  // Aborted Script Execution also discards store writes.
  {
    SessionHarness ha{
        {},
        "s-cm-store-abort",
        {.model = "mock-model"},
        {.bash = {.termination_grace = 150ms, .interrupt_settle_wait = 300ms},
         .selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};
    const std::string pf = ha.workspace.Path() + "/store_abort.pid";
    const std::string code =
        "store('aborted_key', 'must-not-persist');"
        "await tools.bash({command:\"echo $$ > '" +
        pf + "'; exec sleep 30\"});";
    auto rt = ModelRuntime::CreateMock(
        {.turns = {ToolTurn({CodemodeCall("cm_ab", code)})}});
    auto owned = OpenInMemorySession(ha.loop, rt, ha.pipeline, "s-cm-store-ab2",
                                     {.model = "mock-model"});
    const OpId done = ha.loop.CreateOp();
    bool fin = false;
    StreamRecorder rec{
        *owned, [&](const ReadModelEvent& ev) {
          if (const auto* p = std::get_if<ReadModelPatch>(&ev))
            if (std::holds_alternative<RunFinished>(p->payload)) {
              fin = true;
              ha.loop.Complete(done);
            }
        }};
    REQUIRE(owned->Submit(SubmitPrompt{"abort store"}).has_value());
    const auto dl = EventLoop::Now() + 5s;
    std::function<void()> poll;
    poll = [&] {
      if (fin) return;
      if (ReadPidFile(pf).value_or(0) > 0 || EventLoop::Now() >= dl) {
        CHECK(owned->Submit(InterruptRun{}).has_value());
        return;
      }
      (void)ha.loop.ScheduleTimerAfter(10ms, poll);
    };
    (void)ha.loop.ScheduleTimerAfter(10ms, poll);
    REQUIRE(ha.loop.RunUntil(done, EventLoop::Now() + 10s).has_value());
    rec.Reset();
    for (const auto& r : owned->Snapshot().records) {
      CHECK_FALSE(
          (r.record && std::holds_alternative<CodemodeStoreRecord>(*r.record)));
    }
  }
}

TEST_CASE(
    "SessionCoordinator: Script Store resume, branch/fork isolation, "
    "and compaction-safe replay") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  ToolPipeline pipe(
      loop,
      {.workspace_root = ws.Path(),
       .artifacts_dir = ws.Path() + "/artifacts",
       .selection = {.cli_tools = std::vector<std::string>{"+codemode"}}});

  // 1. Persist state, branch, verify isolation, and fork.
  std::string locator;
  std::string base_leaf_id;
  {
    auto rt = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({CodemodeCall(
                 "cm_root",
                 "store('shared', 'from-root'); store('over', 'root'); "
                 "return 'ok';")}),
             TextTurn("root-done"),
             ToolTurn({CodemodeCall(
                 "cm_a",
                 "store('branch_a', 'only-a'); store('over', 'branch-a'); "
                 "store('shared', undefined); return 'ok-a';")}),
             TextTurn("branch-a-done"),
             ToolTurn({CodemodeCall("cm_b",
                                    "const seen = {"
                                    "  shared: load('shared'),"
                                    "  over: load('over'),"
                                    "  branchA: load('branch_a') === undefined"
                                    "};"
                                    "store('branch_b', 'only-b');"
                                    "return seen;")}),
             TextTurn("branch-b-done"),
         }});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::New(sdir.path(), ws.Path()),
                                {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *c, "root turn").has_value());
    locator = c->Snapshot().session_locator;
    base_leaf_id = c->Snapshot().active_cursor;

    // Branch A writes branch_a, overrides over, deletes shared.
    REQUIRE(PromptSync(loop, *c, "branch a turn").has_value());

    // Switch back to base_leaf_id and create Branch B: must NOT see Branch A!
    REQUIRE(c->Submit(SwitchBranch{.record_id = base_leaf_id}).has_value());
    REQUIRE(PromptSync(loop, *c, "branch b turn").has_value());

    const auto* cmb = FindToolRecord(c->Snapshot(), "cm_b");
    REQUIRE(cmb != nullptr);
    REQUIRE(cmb->success);
    const auto vb = ParseJson(StripCodemodeHeader(cmb->content));
    CHECK(vb.GetString("shared") == "from-root");
    CHECK(vb.GetString("over") == "root");
    CHECK(vb.GetBool("branchA") == true);
  }

  // 2. Resume persisted session -> active leaf is Branch B; verify exact state,
  //    then ForkSession at base_leaf_id -> forked session sees root only!
  {
    auto rt = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({CodemodeCall("cm_resume",
                                    "return {"
                                    "  shared: load('shared'),"
                                    "  over: load('over'),"
                                    "  branchB: load('branch_b'),"
                                    "  branchA: load('branch_a') === undefined"
                                    "};")}),
             TextTurn("resumed-ok"),
             ToolTurn({CodemodeCall("cm_forked",
                                    "return {"
                                    "  shared: load('shared'),"
                                    "  over: load('over'),"
                                    "  branchB: load('branch_b') === undefined,"
                                    "  branchA: load('branch_a') === undefined"
                                    "};")}),
             TextTurn("forked-ok"),
         }});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::Open(locator, sdir.path()),
                                {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *c, "after resume").has_value());
    const auto* cmr = FindToolRecord(c->Snapshot(), "cm_resume");
    REQUIRE(cmr != nullptr);
    REQUIRE(cmr->success);
    const auto vr = ParseJson(StripCodemodeHeader(cmr->content));
    CHECK(vr.GetString("shared") == "from-root");
    CHECK(vr.GetString("over") == "root");
    CHECK(vr.GetString("branchB") == "only-b");
    CHECK(vr.GetBool("branchA") == true);

    // Fork at base_leaf_id (before branch_a and branch_b).
    REQUIRE(c->Submit(ForkSession{.entry_id = base_leaf_id, .at_entry = true})
                .has_value());
    REQUIRE(PromptSync(loop, *c, "on fork").has_value());
    const auto* cmf = FindToolRecord(c->Snapshot(), "cm_forked");
    REQUIRE(cmf != nullptr);
    REQUIRE(cmf->success);
    const auto vf = ParseJson(StripCodemodeHeader(cmf->content));
    CHECK(vf.GetString("shared") == "from-root");
    CHECK(vf.GetString("over") == "root");
    CHECK(vf.GetBool("branchB") == true);
    CHECK(vf.GetBool("branchA") == true);
  }

  // 3. Context Compaction must NOT erase keys stored before CompactionBoundary.
  {
    auto rt = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({CodemodeCall(
                 "cm_pre_cmp",
                 "store('pre_cmp_key', {keep: true, n: 7}); "
                 "store('del_before_cmp', 'gone'); return 'stored';")}),
             TextTurn("turn-1-text " + std::string(400, 'a')),
             ToolTurn({CodemodeCall("cm_pre_del",
                                    "store('del_before_cmp', undefined); "
                                    "return 'deleted';")}),
             TextTurn("turn-2-text " + std::string(400, 'b')),
             // Summary responses for CompactSession (split turn: history +
             // turn prefix).
             TextTurn("compacted summary text"),
             TextTurn("split turn prefix summary"),
             // Post-compaction turn reads pre-compaction store.
             ToolTurn({CodemodeCall(
                 "cm_post_cmp",
                 "return {"
                 "  kept: load('pre_cmp_key'),"
                 "  deletedGone: load('del_before_cmp') === undefined"
                 "};")}),
             TextTurn("post-compaction-ok"),
         }});
    SessionCoordinator::Config cfg{.model = "mock-model"};
    cfg.compaction.keep_recent_tokens = 20;
    auto c = OpenDurableSession(
        loop, rt, pipe, SessionOpenSpec::New(sdir.path(), ws.Path()), cfg);
    REQUIRE(PromptSync(loop, *c, "first prompt").has_value());
    REQUIRE(PromptSync(loop, *c, "second prompt").has_value());

    REQUIRE(SubmitAndWaitPatch<CompactionFinished>(
                loop, *c, SessionCommand{CompactSession{}})
                .has_value());
    REQUIRE(FindRecord<CompactionBoundaryRecord>(
                c->Snapshot(), [](const auto&) { return true; }) != nullptr);

    REQUIRE(PromptSync(loop, *c, "post compaction").has_value());
    const auto* cmp = FindToolRecord(c->Snapshot(), "cm_post_cmp");
    REQUIRE(cmp != nullptr);
    REQUIRE(cmp->success);
    const auto vp = ParseJson(StripCodemodeHeader(cmp->content));
    CHECK(RequireField(vp, "kept").GetBool("keep") == true);
    CHECK(RequireField(vp, "kept").GetInt64("n") == 7);
    CHECK(vp.GetBool("deletedGone") == true);
  }

  // 4. >= 1 MiB compacted session resumed via lazy pre-compaction still feeds
  //    pre-compaction CodemodeStoreRecords into live codemode load().
  {
    const std::string lazy_file = sdir.path() + "/codemode-lazy-store.jsonl";
    std::string body =
        EncodeSessionHeaderJson("sess-cm-lazy", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
        "\n";
    std::string prev;
    auto push = [&](const std::string& id, const ConversationRecord& rec) {
      body += EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec);
      body.push_back('\n');
      prev = id;
    };
    push("g0", SessionGenesisRecord{
                   .content = "sys",
                   .frozen_tools = pipe.ToolSchemas(),
                   .timestamp_ms = 1700000000001,
               });
    push("cs_pre",
         CodemodeStoreRecord{.writes = {{"lazy_key", R"({"ok":99})"}}});
    const std::string pad(16384U, 'z');
    std::string first_kept_id;
    for (int i = 0; i < 72; ++i) {
      const std::string uid = "u" + std::to_string(i);
      const std::string aid = "a" + std::to_string(i);
      const std::string tid = "t" + std::to_string(i);
      if (i == 70) first_kept_id = uid;
      push(uid, UserPromptRecord{.text = "p" + std::to_string(i),
                                 .timestamp_ms = 1700000001000 + i * 10});
      push(aid, AssistantTurnRecord{
                    .text = "r" + std::to_string(i),
                    .tool_calls = {{"c" + std::to_string(i), "read",
                                    R"({"path":"a.txt"})"}},
                    .stop_reason = "tool_calls",
                    .timestamp_ms = 1700000001001 + i * 10,
                });
      push(tid, ToolExecutionRecord{.tool_call_id = "c" + std::to_string(i),
                                    .tool_name = "read",
                                    .arguments_json = R"({"path":"a.txt"})",
                                    .content = pad,
                                    .timestamp_ms = 1700000001002 + i * 10});
    }
    push("cmp1", CompactionBoundaryRecord{
                     .summary = "lazy summary",
                     .compacted_record_count = 210,
                     .first_kept_record_id = first_kept_id,
                     .tokens_before = 80000,
                 });
    WriteFileWithParents(lazy_file, body);

    auto rt = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn(
                 {CodemodeCall("cm_lazy_load", "return load('lazy_key');")}),
             TextTurn("lazy-loaded-ok"),
         }});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::Open(lazy_file, sdir.path()),
                                {.model = "mock-model"});
    REQUIRE(c->Snapshot().has_deferred_prefix);
    REQUIRE(PromptSync(loop, *c, "read lazy store").has_value());
    CHECK(c->Snapshot().has_deferred_prefix);
    const auto* cml = FindToolRecord(c->Snapshot(), "cm_lazy_load");
    REQUIRE(cml != nullptr);
    REQUIRE(cml->success);
    CHECK(ParseJson(StripCodemodeHeader(cml->content)).GetInt64("ok") == 99);
  }
}

TEST_CASE(
    "SessionCoordinator: codemode Freeform grammar persists across JSONL "
    "resume and hashes into prefix routing key") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  TempDir ws;
  TempSessionDir sess_dir;
  std::vector<std::string> recorded_bodies;
  std::size_t turn_idx = 0U;

  testing::LoopbackHttpServer srv(
      loop, [&](std::string_view raw) -> testing::HttpResponseScript {
        auto p = testing::ParseRecordedRequest(raw);
        recorded_bodies.push_back(p.body);
        const std::size_t idx = turn_idx++;
        if (idx == 0U) {
          return sse::StreamBuilder{}
              .Data(
                  R"({"type":"response.output_item.added","output_index":0,"item":{"type":"custom_tool_call","id":"ctc_e2e","call_id":"call_e2e_1","name":"codemode","input":""}})")
              .Data(
                  R"({"type":"response.custom_tool_call_input.delta","output_index":0,"item_id":"ctc_e2e","delta":"// @options: {\"timeout_ms\": 5000}\nreturn 21 * 2;"})")
              .Data(
                  R"({"type":"response.output_item.done","output_index":0,"item":{"type":"custom_tool_call","id":"ctc_e2e","call_id":"call_e2e_1","name":"codemode","input":"// @options: {\"timeout_ms\": 5000}\nreturn 21 * 2;"}})")
              .ResponsesCompleted()
              .Response();
        }
        return sse::StreamBuilder{}
            .ResponsesTextDelta(idx == 1U ? "done-turn-1" : "done-turn-2")
            .ResponsesCompleted()
            .Response();
      });
  REQUIRE(srv.ok());

  RuntimeConfig rt_cfg;
  rt_cfg.providers["oai"] = {
      .protocol = ProviderProtocol::kOpenAiResponses,
      .base_url = srv.BaseUrl(),
      .api_key = "sk-oai",
  };
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(rt_cfg));

  ToolPipeline pipeline{
      loop,
      {.workspace_root = ws.Path(),
       .selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};
  const auto cm_schema = FindToolSchema(pipeline, "codemode");
  REQUIRE(cm_schema.has_value());
  REQUIRE(cm_schema->openai_lark_grammar.has_value());

  // Turn 1 in a durable JSONL session.
  std::string turn1_cache_key;
  {
    auto coord =
        OpenDurableSession(loop, rt, pipeline,
                           SessionOpenSpec::New("cm-freeform", sess_dir.path()),
                           {.model = "oai/gpt-5.2-codex", .provider = "oai"});
    REQUIRE(PromptSync(loop, *coord, "compute 21*2").has_value());
    CHECK(LastAssistantText(coord->Snapshot()) == "done-turn-1");
    const auto* tr = FindToolRecord(coord->Snapshot(), "call_e2e_1");
    REQUIRE(tr != nullptr);
    CHECK(tr->success);
    CheckHas(tr->content, "42");
  }
  REQUIRE(recorded_bodies.size() == 2U);
  const auto req0 = ParseJson(recorded_bodies[0]);
  const auto req1 = ParseJson(recorded_bodies[1]);
  turn1_cache_key =
      std::string{req0.GetString("prompt_cache_key").value_or("")};
  CHECK_FALSE(turn1_cache_key.empty());
  CHECK(req1.GetString("prompt_cache_key") == turn1_cache_key);

  // Resume session from JSONL and verify frozen ToolSchema grammar survives
  // reload and turn 2 still serializes codemode as custom tool + replays
  // custom_tool_call(_output).
  {
    auto resumed = OpenDurableSession(
        loop, rt, pipeline, SessionOpenSpec::Continue(sess_dir.path()),
        {.model = "oai/gpt-5.2-codex", .provider = "oai"});
    const auto* gen_entry = FindRecord<SessionGenesisRecord>(
        resumed->Snapshot(), [](const auto&) { return true; });
    REQUIRE(gen_entry != nullptr);
    REQUIRE(gen_entry->record != nullptr);
    const auto& gen = std::get<SessionGenesisRecord>(*gen_entry->record);
    const auto it =
        std::ranges::find(gen.frozen_tools, "codemode", &ToolSchema::name);
    REQUIRE(it != gen.frozen_tools.end());
    REQUIRE(it->openai_lark_grammar.has_value());
    CHECK(*it->openai_lark_grammar == *cm_schema->openai_lark_grammar);

    REQUIRE(PromptSync(loop, *resumed, "follow up").has_value());
    CHECK(LastAssistantText(resumed->Snapshot()) == "done-turn-2");
  }
  REQUIRE(recorded_bodies.size() == 3U);
  const auto req2 = ParseJson(recorded_bodies[2]);
  CHECK(req2.GetString("prompt_cache_key") == turn1_cache_key);
  const auto* tools_arr = req2.GetArray("tools");
  REQUIRE(tools_arr != nullptr);
  bool found_custom_codemode = false;
  for (const auto& t : *tools_arr) {
    if (t.GetString("name") == "codemode") {
      found_custom_codemode = true;
      CHECK(t.GetString("type") == "custom");
      CHECK(JsonPath(t, "format").GetString("syntax") == "lark");
    }
  }
  CHECK(found_custom_codemode);
  const auto* in_arr = req2.GetArray("input");
  REQUIRE(in_arr != nullptr);
  bool saw_custom_call = false;
  bool saw_custom_out = false;
  for (const auto& item : *in_arr) {
    if (item.GetString("type") == "custom_tool_call" &&
        item.GetString("call_id") == "call_e2e_1") {
      saw_custom_call = true;
      CHECK(item.GetString("input") ==
            "// @options: {\"timeout_ms\": 5000}\nreturn 21 * 2;");
    }
    if (item.GetString("type") == "custom_tool_call_output" &&
        item.GetString("call_id") == "call_e2e_1") {
      saw_custom_out = true;
      CheckHas(item.GetString("output").value_or(""), "42");
    }
  }
  CHECK(saw_custom_call);
  CHECK(saw_custom_out);

  // Prefix routing key changes when a ToolSchema carries openai_lark_grammar
  // vs omitting it.
  ToolPipeline pipe_no_gram{loop, {.workspace_root = ws.Path()}};
  ToolPipeline pipe_with_gram{loop, {.workspace_root = ws.Path()}};
  DynamicTool base_tool = MakeStaticDynamicTool("custom_dsl", "ok");
  DynamicTool gram_tool = base_tool;
  gram_tool.schema.openai_lark_grammar = "start: /[a-z]+/\n";
  REQUIRE(pipe_no_gram.RegisterTool(base_tool).has_value());
  REQUIRE(pipe_with_gram.RegisterTool(gram_tool).has_value());

  auto mock =
      ModelRuntime::CreateMock({.turns = {TextTurn("ok-a"), TextTurn("ok-b")}});
  auto sa = OpenInMemorySession(loop, mock, pipe_no_gram, "rk-no-gram",
                                {.model = "mock-model"});
  auto sb = OpenInMemorySession(loop, mock, pipe_with_gram, "rk-with-gram",
                                {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *sa, "hi").has_value());
  REQUIRE(PromptSync(loop, *sb, "hi").has_value());
  const auto mreqs = mock.Inference().RecordedRequests();
  REQUIRE(mreqs.size() == 2U);
  CHECK_FALSE(mreqs[0].cache.routing_key.empty());
  CHECK_FALSE(mreqs[1].cache.routing_key.empty());
  CHECK(mreqs[0].cache.routing_key != mreqs[1].cache.routing_key);
}

TEST_CASE(
    "SessionCoordinator: codemode only mode hides direct tools from system "
    "prompt while preserving indirect skills") {
  EventLoop loop;
  TempDir root;
  const std::string ws = root.Path() + "/ws";
  const std::string config_dir = root.Path() + "/config";
  CreateDirectories(ws);
  WriteFileWithParents(ws + "/.pike/skills/check-skill/SKILL.md",
                       "---\nname: check-skill\ndescription: Verify indirect "
                       "skill\n---\nBODY\n");

  ToolPipeline pipe{
      loop,
      {.workspace_root = ws,
       .codemode = {.mode = CodemodeMode::kOnly},
       .selection = {.implicit_activate_codemode = true}},
  };
  auto models = ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
  auto session =
      OpenInMemorySession(loop, models, pipe, "cm-only-sysprompt",
                          {.model = "mock-model",
                           .resources = config::ResourceLoaderOptions{
                               .cwd = ws,
                               .config_dir = config_dir,
                               .project_trust_override = true,
                               .no_prompt_templates = true,
                               .no_themes = true}});
  REQUIRE(PromptSync(loop, *session, "hello").has_value());

  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 1U);
  CheckContainsAll(
      reqs[0].system,
      {"- codemode:",
       "Prefer codemode to batch-read or filter 4+ files in one shot",
       "Load a skill's file when the task matches its description.",
       "check-skill", "<codemode>", "cat or sed", "PIKE_*"});
  const std::size_t cm_pos = reqs[0].system.find("<codemode>");
  REQUIRE(cm_pos != std::string::npos);
  const std::string_view before_codemode =
      std::string_view{reqs[0].system}.substr(0U, cm_pos);
  CheckContainsNone(
      before_codemode,
      {"- read:", "- bash:", "- edit:", "- write:", "cat or sed", "PIKE_*",
       "Use the read tool to load", "Use bash to load", "single bash call"});
}
