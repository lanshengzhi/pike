#include "TestDsl.hpp"

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

ToolPipeline::Config BgPipeCfg(const std::string& ws = {},
                               const std::string& art = {}) {
  return {.workspace_root = ws,
          .bash = {.background_tasks_enabled = true,
                   .default_timeout = 150ms,
                   .termination_grace = 150ms,
                   .interrupt_settle_wait = 100ms,
                   .background_launch_window = 60ms},
          .artifacts_dir = art};
}

void CheckQuiescence(const SessionCoordinator& c, bool settled, bool bg,
                     bool q) {
  CHECK(c.turn_settled() == settled);
  CHECK(c.has_active_background_jobs() == bg);
  CHECK(c.quiescent() == q);
  CHECK(c.Snapshot().turn_settled() == settled);
  CHECK(c.Snapshot().has_active_background_jobs() == bg);
  CHECK(c.Snapshot().quiescent() == q);
}

ModelRuntime MakeDelayedCompactRuntime(EventLoop& loop, MockScript script) {
  script.hook = [&loop](const InferenceRequest&,
                        MockStreamControl ctrl) -> MockCancelCallback {
    if (ctrl.turn_index == 2U) {
      const OpId tid = loop.ScheduleTimerAfter(450ms, [ctrl]() {
        ctrl.emit(TextDelta{"Summary of earlier turns."});
        ctrl.emit(StreamFinished{FinishReason::kStop});
        ctrl.finish(Ok());
      });
      return [&loop, tid]() { (void)loop.CancelTimer(tid); };
    }
    ctrl.replay_scripted();
    return {};
  };
  return ModelRuntime::CreateMock(std::move(script));
}

std::string SeedDurable(const std::string& ws, const std::string& art,
                        const std::string& sdir, std::string name, int turns,
                        std::string_view pp, std::string_view rp,
                        std::size_t pad = 0) {
  EventLoop loop;
  MockScript sc;
  for (int i = 0; i < turns; ++i)
    sc.turns.push_back(TextTurn(std::string{rp} +
                                (turns > 1 ? std::to_string(i) : "") +
                                (pad ? " " + std::string(pad, 'b') : "")));
  auto rt = ModelRuntime::CreateMock(std::move(sc));
  ToolPipeline pipe{loop, BgPipeCfg(ws, art)};
  auto c = OpenDurableSession(loop, rt, pipe,
                              SessionOpenSpec::New(std::move(name), sdir),
                              {.model = "mock-model"});
  for (int i = 0; i < turns; ++i)
    REQUIRE(PromptSync(loop, *c,
                       std::string{pp} + (turns > 1 ? std::to_string(i) : "") +
                           (pad ? " " + std::string(pad, 'a') : ""))
                .has_value());
  return c->Snapshot().session_locator;
}

bool HasCleanupNote(const std::string& jsonl, const std::string& cwd,
                    std::string_view jid) {
  EventLoop loop;
  auto rt = ModelRuntime::CreateMock({});
  ToolPipeline pipe{loop, {.workspace_root = cwd}};
  auto r = SessionCoordinator::Open(loop, rt, pipe, {.model = "mock-model"},
                                    SessionOpenSpec::Open(jsonl));
  return r.has_value() && FindRecord<RuntimeContextDeltaRecord>(
                              (*r)->Snapshot(), [&](const auto& d) {
                                return d.kind == "background_job_cleanup" &&
                                       d.content.find(jid) != std::string::npos;
                              }) != nullptr;
}

}  // namespace

TEST_CASE("SessionCoordinator: split quiescence and active_background_jobs") {
  SessionHarness h{
      {.turns = {ToolTurn({BgBashCall("tc_bg_1",
                                      "echo started; sleep 1.5; echo done")}),
                 TextTurn("Started background build.")}},
      "sess-bg-quiescence",
      {.model = "mock-model"},
      BgPipeCfg()};
  auto& c = h.coordinator;
  CheckQuiescence(c, true, false, true);
  StreamRecorder rec{c};
  REQUIRE(h.Prompt("start background task").has_value());
  CHECK(h.Snapshot().status == SessionStatus::kIdle);
  CHECK_FALSE(c.HasActiveWork());
  CheckQuiescence(c, true, true, false);
  REQUIRE(h.Snapshot().active_background_jobs.size() == 1U);
  const auto& j = h.Snapshot().active_background_jobs[0];
  CHECK(j.job_id == "bg_1");
  CHECK(j.running);
  CHECK(j.started_ms > 0U);
  CHECK(j.display_command.find("sleep 1.5") != std::string::npos);
  REQUIRE(j.spill_path.has_value());
  CHECK_FALSE(j.spill_path->empty());

  CHECK(h.Submit(SetSessionName{"responsive-while-bg"}).has_value());
  CHECK(h.Snapshot().session_name == "responsive-while-bg");

  bool saw = false;
  for (const auto& p : VerifyPatchesMatchSnapshot(rec, h.Snapshot())) {
    if (const auto* st = std::get_if<BackgroundJobStarted>(&p.payload)) {
      saw = true;
      CHECK(st->job.job_id == "bg_1");
      CHECK(st->job.running);
    }
  }
  CHECK(saw);
  (void)h.pipeline.TerminateAllBackgroundJobsForTeardown();
  rec.Reset();
}

TEST_CASE("SessionCoordinator: bg wakeup skips templates and persists clean") {
  TempDir ws;
  const std::string art = ws.Path() + "/artifacts",
                    sdir = ws.Path() + "/sessions";
  CreateDirectories(art);
  CreateDirectories(sdir);
  EventLoop loop;
  auto rt = ModelRuntime::CreateMock(
      {.turns = {ToolTurn({BgBashCall(
                     "tc_bg_wake",
                     "sleep 0.15; printf '/expandme hello-bg-output\\n'")}),
                 TextTurn("Waiting for background job."),
                 TextTurn("Observed bg_1 completion.")}});
  ToolPipeline pipe{loop, BgPipeCfg(ws.Path(), art)};
  config::ResourceSnapshot res{};
  res.prompt_templates.push_back({.name = "expandme",
                                  .description = "no-expand",
                                  .content = "SHOULD_NOT_EXPAND",
                                  .file_path = ws.Path() + "/expandme.md"});
  auto c = OpenDurableSession(
      loop, rt, pipe, SessionOpenSpec::New("bg-wakeup", sdir),
      {.model = "mock-model", .initial_resources = res});
  std::vector<BackgroundJobFinished> fin;
  bool synth = false;
  std::string user_turn_id;
  std::string synth_turn_id;
  int runs = 0;
  auto s1 = OnPatch<BackgroundJobFinished>(
      *c, [&](const auto& f) { fin.push_back(f); });
  auto s2 = OnPatch<PromptAdmitted>(*c, [&](const auto& a) {
    if (a.synthetic) {
      synth = true;
      synth_turn_id = a.turn_id;
    } else {
      user_turn_id = a.turn_id;
    }
  });
  auto s3 = OnPatch<RunFinished>(*c, [&](const auto&) { ++runs; });

  REQUIRE(PromptSync(loop, *c, "run async job").has_value());
  CHECK(runs == 1);
  CheckQuiescence(*c, true, true, false);
  REQUIRE(PumpUntil(loop, [&] { return runs >= 2 && c->quiescent(); }, 5s));
  CHECK(synth);
  CHECK_FALSE(user_turn_id.empty());
  CHECK_FALSE(synth_turn_id.empty());
  CHECK(synth_turn_id != user_turn_id);
  CHECK(c->Snapshot().last_turn_id == synth_turn_id);
  const auto* wake_delta = FindRecord<RuntimeContextDeltaRecord>(
      c->Snapshot(),
      [](const auto& d) { return d.kind == "background_job_completed"; });
  REQUIRE(wake_delta != nullptr);
  CHECK(wake_delta->turn_id == std::optional<std::string>{synth_turn_id});
  CheckQuiescence(*c, true, false, true);
  REQUIRE(fin.size() == 1U);
  CHECK(fin[0].job.job_id == "bg_1");
  CHECK(fin[0].job.execution_stop == "exited");
  REQUIRE(fin[0].job.exit_code.has_value());
  CHECK(*fin[0].job.exit_code == 0);
  CHECK(fin[0].job.success);

  SUBCASE("wakeup delivers output and leaves prompt templates unexpanded") {
    REQUIRE(rt.Inference().RecordedRequests().size() == 3U);
    const auto& msgs = rt.Inference().RecordedRequests()[2].messages;
    REQUIRE_FALSE(msgs.empty());
    CheckContainsAll(msgs.back().content,
                     {"bg_1", "hello-bg-output", "/expandme"});
    CHECK(msgs.back().content.find("SHOULD_NOT_EXPAND") == std::string::npos);
    REQUIRE(fin[0].job.spill_path.has_value());
    CHECK(msgs.back().content.find(*fin[0].job.spill_path) !=
          std::string::npos);
  }

  SUBCASE("excluded from forkable prompts and persists body-free details") {
    const auto fk = ListForkableUserMessages(c->Snapshot());
    REQUIRE(fk.size() == 1U);
    CHECK(fk[0].text == "run async job");
    auto check_delta = [](const ReadModelBase& snap) {
      const auto* e = FindRecord<RuntimeContextDeltaRecord>(
          snap,
          [](const auto& d) { return d.kind == "background_job_completed"; });
      REQUIRE(e != nullptr);
      const auto& dj =
          std::get<RuntimeContextDeltaRecord>(*e->record).details_json;
      CHECK_FALSE(dj.empty());
      const auto doc = ParseJson(dj);
      REQUIRE(doc.IsObject());
      CHECK(doc.Contains("execution_stop"));
      CHECK(doc.Contains("job_id"));
      CHECK_FALSE(doc.Contains("output"));
    };
    check_delta(c->Snapshot());
    const std::string loc = c->Snapshot().session_locator;
    REQUIRE_FALSE(loc.empty());
    c.reset();
    auto rrt = ModelRuntime::CreateMock({});
    ToolPipeline rpipe{loop, BgPipeCfg(ws.Path(), art)};
    check_delta(OpenDurableSession(loop, rrt, rpipe,
                                   SessionOpenSpec::Open(loc, sdir),
                                   {.model = "mock-model"})
                    ->Snapshot());
  }
}

TEST_CASE("SessionCoordinator: bg follow-up, bash_stop, auto-detach, clear") {
  SUBCASE("queues as Follow-Up during active PromptRun without interrupting") {
    SessionHarness h{
        {.turns =
             {ToolTurn({BgBashCall("tc_bg_start",
                                   "sleep 0.18; echo bg-finished-mid-run")}),
              TextTurn("Background job started."),
              ToolTurn({MakeToolCall(
                  "tc_fg_slow", "bash",
                  R"({"command":"sleep 0.35; echo fg-completed-intact","timeout":5})")}),
              TextTurn("Foreground tool finished cleanly."),
              TextTurn("Acknowledged queued bg_1 follow-up.")}},
        "sess-bg-followup",
        {.model = "mock-model"},
        BgPipeCfg()};
    REQUIRE(h.Prompt("start bg_1").has_value());
    REQUIRE(h.coordinator.has_active_background_jobs());
    bool saw = false;
    auto sub = OnPatch<QueuedPromptsChanged>(h.coordinator, [&](const auto& q) {
      for (const auto& it : q.prompts)
        if (it.synthetic && it.delivery == PromptDelivery::kFollowUp)
          saw = true;
    });
    REQUIRE(h.Prompt("run foreground work").has_value());
    CHECK(saw);
    CHECK(h.coordinator.quiescent());
    const auto* fg = h.FindTool("tc_fg_slow");
    REQUIRE(fg != nullptr);
    CHECK(fg->success);
    CHECK(fg->content.find("fg-completed-intact") != std::string::npos);
    REQUIRE(h.RecordedRequests().size() == 5U);
    CHECK(h.Snapshot().prompt_runs == 2U);
    CHECK(h.RecordedRequests()[4].messages.back().content.find(
              "bg-finished-mid-run") != std::string::npos);
    CHECK(LastAssistantText(h.Snapshot()) ==
          "Acknowledged queued bg_1 follow-up.");
    CHECK(ListForkableUserMessages(h.Snapshot()).size() == 2U);
  }

  SUBCASE("bash_stop updates ReadModel without duplicate synthetic wakeup") {
    SessionHarness h{{.turns = {ToolTurn({BgBashCall("tc_bg_1", "sleep 5")}),
                                TextTurn("Started bg_1."),
                                ToolTurn({MakeToolCall("tc_stop_1", "bash_stop",
                                                       R"({"id":"bg_1"})")}),
                                TextTurn("Stopped bg_1.")}},
                     "sess-bg-bash-stop",
                     {.model = "mock-model"},
                     BgPipeCfg()};
    REQUIRE(h.Prompt("start bg_1").has_value());
    REQUIRE(h.coordinator.has_active_background_jobs());
    REQUIRE(h.Prompt("stop bg_1").has_value());
    CHECK(h.coordinator.quiescent());
    CHECK_FALSE(h.coordinator.has_active_background_jobs());
    CHECK(h.RecordedRequests().size() == 4U);
    CHECK(h.Snapshot().prompt_runs == 2U);
    CHECK(LastAssistantText(h.Snapshot()) == "Stopped bg_1.");
  }

  SUBCASE("foreground auto-detach wakes turn_settled session") {
    auto pcfg = BgPipeCfg();
    pcfg.bash.default_timeout = 100ms;
    SessionHarness h{
        {.turns = {ToolTurn({BashCall(
                       "tc_fg_auto",
                       "echo auto-started; sleep 0.3; echo auto-finished")}),
                   TextTurn("Foreground command auto-detached."),
                   TextTurn("Observed auto-detached completion.")}},
        "sess-auto-detach-wakeup",
        {.model = "mock-model"},
        std::move(pcfg)};
    int runs = 0;
    auto sub =
        OnPatch<RunFinished>(h.coordinator, [&](const auto&) { ++runs; });
    REQUIRE(h.Prompt("run build").has_value());
    CHECK(runs == 1);
    CheckQuiescence(h.coordinator, true, true, false);
    REQUIRE(PumpUntil(
        h.loop, [&] { return runs >= 2 && h.coordinator.quiescent(); }, 5s));
    CheckQuiescence(h.coordinator, true, false, true);
    REQUIRE(h.RecordedRequests().size() == 3U);
    CheckContainsAll(h.RecordedRequests()[2].messages.back().content,
                     {"bg_1", "auto-finished"});
    CHECK(LastAssistantText(h.Snapshot()) ==
          "Observed auto-detached completion.");
  }

  SUBCASE("ClearQueuedPrompts drops user prompts while preserving synthetic") {
    SessionHarness h{
        {.turns = {ToolTurn({BgBashCall(
                       "tc_bg_clear",
                       "sleep 0.2; echo bg-preserved-across-clear")}),
                   TextTurn("Started bg_1."),
                   ToolTurn({MakeToolCall(
                       "tc_fg_hold", "bash",
                       R"({"command":"sleep 0.6; echo fg-ok","timeout":2})")}),
                   TextTurn("Foreground done."),
                   TextTurn("Acknowledged preserved synthetic completion.")}},
        "sess-bg-clear-preserves-synth",
        {.model = "mock-model"},
        BgPipeCfg()};
    REQUIRE(h.Prompt("launch bg").has_value());
    REQUIRE(h.coordinator.has_active_background_jobs());
    REQUIRE(h.Submit(SubmitPrompt{"hold busy"}).has_value());
    REQUIRE(h.Submit(SubmitPrompt{.prompt = "user queued note",
                                  .delivery = PromptDelivery::kFollowUp})
                .has_value());
    REQUIRE(PumpUntil(
        h.loop,
        [&] {
          bool u = false, s = false;
          for (const auto& qp : h.Snapshot().queued_prompts)
            (qp.synthetic ? s : u) = true;
          return u && s;
        },
        3s));
    REQUIRE(h.Submit(ClearQueuedPrompts{}).has_value());
    REQUIRE(h.Snapshot().queued_prompts.size() == 1U);
    CHECK(h.Snapshot().queued_prompts[0].synthetic);
    REQUIRE(PumpUntil(h.loop, [&] { return h.coordinator.quiescent(); }, 5s));
    REQUIRE(h.RecordedRequests().size() == 5U);
    const auto& msgs = h.RecordedRequests()[4].messages;
    REQUIRE_FALSE(msgs.empty());
    CHECK(msgs.back().content.find("bg-preserved-across-clear") !=
          std::string::npos);
    CHECK(LastAssistantText(h.Snapshot()) ==
          "Acknowledged preserved synthetic completion.");
    for (const auto& m : msgs) {
      CAPTURE(m.content);
      CHECK(m.content.find("user queued note") == std::string::npos);
    }
  }
}

TEST_CASE(
    "SessionCoordinator: InterruptRun spares bg jobs, StopBackgroundJob") {
  TempDir ws;
  const std::string art = ws.Path() + "/artifacts", p1 = ws.Path() + "/bg1.pid",
                    p2 = ws.Path() + "/bg2.pid", pfg = ws.Path() + "/fg.pid";
  CreateDirectories(art);
  EventLoop loop;
  auto rt = ModelRuntime::CreateMock(
      {.turns = {
           ToolTurn({BgBashCall("tc_bg_1", "echo $$ > " + p1 + "; sleep 10"),
                     BgBashCall("tc_bg_2", "echo $$ > " + p2 + "; sleep 10")}),
           TextTurn("Two background jobs running."),
           ToolTurn({MakeToolCall("tc_fg_1", "bash",
                                  R"({"command":"echo $$ > )" + pfg +
                                      R"(; sleep 10","timeout":30})")})}});
  ToolPipeline pipe{loop, BgPipeCfg(ws.Path(), art)};
  auto c = OpenInMemorySession(loop, rt, pipe, "sess-bg-op",
                               {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *c, "start two").has_value());
  REQUIRE(c->Snapshot().active_background_jobs.size() == 2U);
  const pid_t bg1 = WaitPid(loop, p1), bg2 = WaitPid(loop, p2);
  CHECK(IsPidAlive(bg1));
  CHECK(IsPidAlive(bg2));

  SUBCASE("Interrupt aborts foreground and spares detached jobs") {
    std::optional<RunFinished> rf;
    auto sub = OnPatch<RunFinished>(*c, [&](const auto& f) { rf = f; });
    REQUIRE(c->Submit(SubmitPrompt{"run slow fg"}).has_value());
    const pid_t fg = WaitPid(loop, pfg);
    CHECK(IsPidAlive(fg));
    REQUIRE(c->Submit(InterruptRun{}).has_value());
    REQUIRE(PumpUntil(loop, [&] { return rf.has_value(); }));
    CHECK(rf->outcome == RunOutcome::kAborted);
    CHECK(WaitForPidDead(loop, fg));
    CHECK(IsPidAlive(bg1));
    CHECK(IsPidAlive(bg2));
    CHECK(c->has_active_background_jobs());
    CHECK(c->Snapshot().active_background_jobs.size() == 2U);
  }

  SUBCASE("jobs can be stopped individually or together") {
    CheckErr(c->Submit(StopBackgroundJob{"bg_999"}), ErrorCode::kNotFound);
    REQUIRE(c->Submit(StopBackgroundJob{"bg_1"}).has_value());
    REQUIRE(PumpUntil(loop, [&] {
      return c->Snapshot().active_background_jobs.size() == 1U;
    }));
    CHECK(WaitForPidDead(loop, bg1));
    CHECK(IsPidAlive(bg2));
    CHECK(c->Snapshot().active_background_jobs[0].job_id == "bg_2");
    REQUIRE(c->Submit(StopBackgroundJob{""}).has_value());
    REQUIRE(PumpUntil(loop, [&] { return c->quiescent(); }));
    CHECK(WaitForPidDead(loop, bg2));
    CHECK_FALSE(c->has_active_background_jobs());
  }
}

TEST_CASE(
    "SessionCoordinator: leaving a session stops bg jobs + cleanup note") {
  TempDir ws;
  const std::string art = ws.Path() + "/artifacts",
                    sdir = ws.Path() + "/sessions",
                    pf = ws.Path() + "/background.pid";
  EventLoop loop;
  auto rt = ModelRuntime::CreateMock(
      {.turns = {
           ToolTurn({BgBashCall("tc_bg_td", "echo $$ > " + pf + "; sleep 15")}),
           TextTurn("Launched.")}});
  ToolPipeline pipe{loop, BgPipeCfg(ws.Path(), art)};
  auto c =
      OpenDurableSession(loop, rt, pipe, SessionOpenSpec::New("outgoing", sdir),
                         {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *c, "launch").has_value());
  REQUIRE(c->has_active_background_jobs());
  const pid_t pid = WaitPid(loop, pf);
  REQUIRE(IsPidAlive(pid));
  const std::string old_loc = c->Snapshot().session_locator;

  SUBCASE("NewSession") {
    REQUIRE(c->Submit(NewSession{}).has_value());
    CHECK(c->quiescent());
    CHECK_FALSE(c->has_active_background_jobs());
  }
  SUBCASE("ResumeSession") {
    REQUIRE(
        c->Submit(ResumeSession{SeedDurable(ws.Path(), art, sdir, "target-b", 1,
                                            "existing b", "seed reply")})
            .has_value());
    CHECK(c->quiescent());
  }
  SUBCASE("ForkSession") {
    REQUIRE(c->Submit(ForkSession{}).has_value());
    CHECK(c->quiescent());
    const std::string forked_loc = c->Snapshot().session_locator;
    c.reset();
    CHECK(HasCleanupNote(forked_loc, ws.Path(), "bg_1"));
  }
  SUBCASE("CloneSession") {
    REQUIRE(c->Submit(CloneSession{}).has_value());
    CHECK(c->quiescent());
    const std::string cloned_loc = c->Snapshot().session_locator;
    c.reset();
    CHECK(HasCleanupNote(cloned_loc, ws.Path(), "bg_1"));
  }
  SUBCASE("ImportSession") {
    REQUIRE(c->Submit(
                 ImportSession{SeedDurable(ws.Path(), art, ws.Path() + "/imp",
                                           "imported", 1, "from import", "ok")})
                .has_value());
    CHECK(c->quiescent());
  }
  SUBCASE("CloseSession") {
    REQUIRE(c->Submit(CloseSession{}).has_value());
    CHECK_FALSE(c->has_active_background_jobs());
  }
  SUBCASE("destroying owner") {
    c.reset();
    CHECK_FALSE(pipe.HasActiveBackgroundJobs());
  }
  CHECK(WaitForPidDead(loop, pid));
  CHECK(HasCleanupNote(old_loc, ws.Path(), "bg_1"));
}

TEST_CASE(
    "SessionCoordinator: bg isolation, re-entrant close, non-run wakeup") {
  SUBCASE("multi-session background jobs and spill roots stay isolated") {
    TempDir ws, aw;
    const std::string sdir = ws.Path() + "/sessions", pa = ws.Path() + "/a.pid",
                      pb = ws.Path() + "/b.pid";
    CreateDirectories(sdir);
    EventLoop loop;
    auto rta = ModelRuntime::CreateMock(
        {.turns = {ToolTurn({BgBashCall(
                       "tc_a", "echo $$ > " + pa + "; echo a-sec; sleep 10")}),
                   TextTurn("A started")}});
    auto rtb = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({BgBashCall(
                 "tc_b", "echo $$ > " + pb + "; sleep 0.4; echo sess-b-done")}),
             TextTurn("B started"), TextTurn("B observed")}});
    ToolPipeline pipe_a{loop, BgPipeCfg(ws.Path(), aw.Path())},
        pipe_b{loop, BgPipeCfg(ws.Path(), aw.Path())};
    auto ca = OpenDurableSession(loop, rta, pipe_a,
                                 SessionOpenSpec::New("iso-a", sdir),
                                 {.model = "mock-a"});
    auto cb = OpenDurableSession(loop, rtb, pipe_b,
                                 SessionOpenSpec::New("iso-b", sdir),
                                 {.model = "mock-b"});
    int br = 0;
    auto sb = OnPatch<RunFinished>(*cb, [&](const auto&) { ++br; });
    REQUIRE(PromptSync(loop, *ca, "start A").has_value());
    REQUIRE(PromptSync(loop, *cb, "start B").has_value());
    REQUIRE(ca->Snapshot().active_background_jobs.size() == 1U);
    REQUIRE(cb->Snapshot().active_background_jobs.size() == 1U);
    const auto& ja = ca->Snapshot().active_background_jobs[0];
    const auto& jb = cb->Snapshot().active_background_jobs[0];
    CHECK(ja.job_id == "bg_1");
    CHECK(jb.job_id == "bg_1");
    REQUIRE(ja.spill_path.has_value());
    REQUIRE(jb.spill_path.has_value());
    CHECK(*ja.spill_path != *jb.spill_path);
    const pid_t pid_a = WaitPid(loop, pa), pid_b = WaitPid(loop, pb);
    CHECK(IsPidAlive(pid_a));
    CHECK(IsPidAlive(pid_b));
    auto chk_rd = [&](ToolPipeline& p, const std::string& sid,
                      const std::string& path) {
      const auto out = ExecuteBatchSync(
          loop, p,
          std::vector<ToolCallRequest>{
              {.id = "rd", .name = "read", .arguments = MakeReadArgs(path)}},
          {.bash_session_env = BashSessionEnv{.session_id = sid}}, 3s);
      REQUIRE(out.size() == 1U);
      CHECK(out[0].success);
    };
    chk_rd(pipe_a, ca->Snapshot().session_id, *ja.spill_path);
    chk_rd(pipe_b, cb->Snapshot().session_id, *jb.spill_path);

    REQUIRE(ca->Submit(NewSession{}).has_value());
    CHECK(WaitForPidDead(loop, pid_a));
    CHECK(ca->quiescent());
    CHECK(cb->has_active_background_jobs());
    CHECK(IsPidAlive(pid_b));
    REQUIRE(PumpUntil(loop, [&] { return br >= 2 && cb->quiescent(); }, 5s));
    CHECK(rta.Inference().RecordedRequests().size() == 2U);
    REQUIRE(rtb.Inference().RecordedRequests().size() == 3U);
    CHECK(rtb.Inference().RecordedRequests()[2].messages.back().content.find(
              "sess-b-done") != std::string::npos);
  }

  SUBCASE("destroying coordinator inside BackgroundJobFinished is safe") {
    SessionHarness h{{.turns = {ToolTurn({BgBashCall("tc_r1", "sleep 30"),
                                          BgBashCall("tc_r2", "sleep 30")}),
                                TextTurn("Started both.")}},
                     "sess-bg-close-reent",
                     {.model = "mock-model"},
                     BgPipeCfg()};
    REQUIRE(h.Prompt("start two").has_value());
    REQUIRE(h.Snapshot().active_background_jobs.size() == 2U);
    int fin = 0;
    auto sub = OnPatch<BackgroundJobFinished>(h.coordinator, [&](const auto&) {
      ++fin;
      h.owned_coordinator.reset();
    });
    CHECK(h.owned_coordinator->Submit(CloseSession{}).has_value());
    CHECK(fin == 1);
    CHECK(h.owned_coordinator == nullptr);
    CHECK_FALSE(h.pipeline.HasActiveBackgroundJobs());
  }

  SUBCASE("synthetic completion during RunUserBash or async CompactSession") {
    TempDir ws;
    const std::string art = ws.Path() + "/artifacts";
    CreateDirectories(art);
    {
      SessionHarness h{
          {.turns = {ToolTurn({BgBashCall(
                         "tc_bg_ub", "sleep 0.25; echo bg-during-user-bash")}),
                     TextTurn("Launched."), TextTurn("Handled.")}},
          "sess-bg-ub",
          {.model = "mock-model", .user_bash_working_directory = ws.Path()},
          BgPipeCfg()};
      REQUIRE(h.Prompt("start").has_value());
      bool ub = false, sq = false;
      auto s1 = OnPatch<UserBashFinished>(h.coordinator,
                                          [&](const auto&) { ub = true; });
      auto s2 =
          OnPatch<QueuedPromptsChanged>(h.coordinator, [&](const auto& q) {
            if (!ub)
              for (const auto& it : q.prompts)
                if (it.synthetic) sq = true;
          });
      REQUIRE(h.Submit(RunUserBash{.command = "sleep 0.5; echo ub-done"})
                  .has_value());
      REQUIRE(PumpUntil(
          h.loop,
          [&] {
            return ub && h.Snapshot().prompt_runs >= 2U &&
                   h.coordinator.quiescent();
          },
          5s));
      CHECK(sq);
      CHECK(h.coordinator.turn_settled());
      REQUIRE(h.RecordedRequests().size() == 3U);
      CHECK(h.RecordedRequests()[2].messages.back().content.find(
                "bg-during-user-bash") != std::string::npos);
    }
    {
      EventLoop loop;
      const std::string sdir = ws.Path() + "/compact-sessions",
                        loc = SeedDurable(ws.Path(), art, sdir, "bg-cmp", 6,
                                          "prior user ", "prior reply ", 200);
      auto rt = MakeDelayedCompactRuntime(
          loop,
          {.turns = {ToolTurn({BgBashCall(
                         "tc_bg_cmp", "sleep 0.2; echo bg-during-compact")}),
                     TextTurn("Launched."), TextTurn("Handled.")}});
      ToolPipeline pipe{loop, BgPipeCfg(ws.Path(), art)};
      SessionCoordinator::Config cfg{.model = "mock-model"};
      cfg.compaction.keep_recent_tokens = 20;
      auto c = OpenDurableSession(loop, rt, pipe,
                                  SessionOpenSpec::Open(loc, sdir), cfg);
      REQUIRE(PromptSync(loop, *c, "start").has_value());
      bool done = false;
      auto sub =
          OnPatch<CompactionFinished>(*c, [&](const auto&) { done = true; });
      REQUIRE(c->Submit(CompactSession{}).has_value());
      REQUIRE(PumpUntil(
          loop,
          [&] {
            return done && c->Snapshot().prompt_runs >= 2U && c->quiescent();
          },
          5s));
      CHECK(c->turn_settled());
      CHECK(c->quiescent());
      REQUIRE(rt.Inference().RecordedRequests().size() == 4U);
      CHECK(rt.Inference().RecordedRequests()[3].messages.back().content.find(
                "bg-during-compact") != std::string::npos);
    }
  }
}

TEST_CASE("SessionCoordinator: InterruptRun clear_user_queue semantics") {
  SUBCASE("clears uninjected user steering and returns cleanly to Quiescent") {
    EventLoop loop;
    TempDir ws;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    ManualStreamRuntime manual{77};
    auto c = OpenInMemorySession(loop, manual.Runtime(), pipe, "s-int-clear-q",
                                 {.model = "mock-model"});
    StreamRecorder rec{*c};
    std::optional<RunFinished> rf;
    auto sub = OnPatch<RunFinished>(*c, [&](const auto& f) { rf = f; });

    REQUIRE(c->Submit(SubmitPrompt{"in flight"}).has_value());
    REQUIRE(manual.Streams().size() == 1U);
    manual.EmitEvent(manual.Streams()[0].op, TextDelta{"partial"});
    REQUIRE(c->Submit(SubmitPrompt{.prompt = "queued steer",
                                   .delivery = PromptDelivery::kSteer})
                .has_value());
    REQUIRE(c->Submit(SubmitPrompt{.prompt = "queued followup",
                                   .delivery = PromptDelivery::kFollowUp})
                .has_value());
    REQUIRE(c->Snapshot().queued_prompts.size() == 2U);

    REQUIRE(c->Submit(InterruptRun{.clear_user_queue = true}).has_value());
    REQUIRE(rf.has_value());
    CHECK(rf->outcome == RunOutcome::kAborted);
    CHECK(c->Snapshot().last_outcome == RunOutcome::kAborted);
    CHECK(c->Snapshot().queued_prompts.empty());
    CheckQuiescence(*c, true, false, true);
    sub.Reset();
    VerifyPatchesMatchSnapshot(rec, c->Snapshot());
  }

  SUBCASE("discards user steering while preserving synthetic bg wakeups") {
    SessionHarness h{
        {.turns = {ToolTurn(
                       {BgBashCall("tc_bg_keep",
                                   "sleep 0.15; echo bg-wakeup-must-survive")}),
                   TextTurn("Started bg_1."),
                   ToolTurn({MakeToolCall(
                       "tc_fg_hold", "bash",
                       R"({"command":"sleep 5; echo never","timeout":10})")})}},
        "s-int-preserve-synth",
        {.model = "mock-model"},
        BgPipeCfg()};
    REQUIRE(h.Prompt("launch bg").has_value());
    REQUIRE(h.coordinator.has_active_background_jobs());

    std::optional<RunFinished> rf;
    auto sub =
        OnPatch<RunFinished>(h.coordinator, [&](const auto& f) { rf = f; });
    REQUIRE(h.Submit(SubmitPrompt{"hold active"}).has_value());
    REQUIRE(h.Submit(SubmitPrompt{.prompt = "user steer to drop",
                                  .delivery = PromptDelivery::kSteer})
                .has_value());

    REQUIRE(PumpUntil(
        h.loop,
        [&] {
          bool saw_user = false, saw_synth = false;
          for (const auto& qp : h.Snapshot().queued_prompts) {
            (qp.synthetic ? saw_synth : saw_user) = true;
          }
          return saw_user && saw_synth;
        },
        3s));

    REQUIRE(h.Submit(InterruptRun{.clear_user_queue = true}).has_value());
    REQUIRE(PumpUntil(h.loop, [&] { return rf.has_value(); }, 3s));
    sub.Reset();
    CHECK(rf->outcome == RunOutcome::kAborted);
    CHECK(h.Snapshot().last_outcome == RunOutcome::kAborted);
    REQUIRE(h.Snapshot().queued_prompts.size() == 1U);
    CHECK(h.Snapshot().queued_prompts[0].synthetic);
    CHECK(h.Snapshot().queued_prompts[0].text.find("bg-wakeup-must-survive") !=
          std::string::npos);
    CHECK_FALSE(h.coordinator.has_active_background_jobs());
  }
}

TEST_CASE(
    "SessionCoordinator: switch_branch stop_background_jobs terminates stale "
    "jobs") {
  TempDir ws;
  const std::string sentinel = ws.Path() + "/mutated.txt";

  SUBCASE("default stop_background_jobs=false leaves active jobs running") {
    SessionHarness h{
        {.turns = {TextTurn("turn 1 ok"),
                   ToolTurn({BgBashCall("tc_bg_keep", "sleep 2; echo alive")}),
                   TextTurn("launched bg")}},
        "s-bg-rollback-keep",
        {.model = "mock-model"},
        BgPipeCfg(ws.Path())};
    REQUIRE(h.Prompt("turn 1").has_value());
    const std::string turn1 = h.Snapshot().last_turn_id;
    REQUIRE_FALSE(turn1.empty());
    REQUIRE(h.Prompt("turn 2").has_value());
    REQUIRE(h.coordinator.has_active_background_jobs());

    // Specifying both record_id and turn_id is rejected without side effects.
    const auto bad =
        h.Submit(SwitchBranch{.record_id = h.Snapshot().active_cursor,
                              .turn_id = turn1,
                              .stop_background_jobs = true});
    CHECK_FALSE(bad.has_value());
    CHECK(bad.error().code == ErrorCode::kInvalidArgument);
    CHECK(h.coordinator.has_active_background_jobs());

    // Default stop_background_jobs = false keeps the job running.
    REQUIRE(h.Submit(SwitchBranch{.turn_id = turn1}).has_value());
    CHECK(h.coordinator.has_active_background_jobs());
  }

  SUBCASE(
      "stop_background_jobs=true kills future-branch jobs before rollback "
      "settles and prevents file mutation or late wakeups") {
    SessionHarness h{{.turns = {TextTurn("turn 1 ok"),
                                ToolTurn({BgBashCall(
                                    "tc_bg_kill", "sleep 0.25; echo stale > '" +
                                                      sentinel + "'")}),
                                TextTurn("launched bg"),
                                TextTurn("OBSOLETE WAKEUP MUST NOT RUN")}},
                     "s-bg-rollback-stop",
                     {.model = "mock-model"},
                     BgPipeCfg(ws.Path())};
    REQUIRE(h.Prompt("turn 1").has_value());
    const std::string turn1 = h.Snapshot().last_turn_id;
    const std::string turn1_cursor = h.Snapshot().active_cursor;
    REQUIRE_FALSE(turn1.empty());
    REQUIRE(h.Prompt("turn 2").has_value());
    REQUIRE(h.coordinator.has_active_background_jobs());

    std::vector<BackgroundJobFinished> finished;
    bool saw_synth_wakeup = false;
    auto sub_fin = OnPatch<BackgroundJobFinished>(
        h.coordinator, [&](const auto& f) { finished.push_back(f); });
    auto sub_wake = OnPatch<PromptAdmitted>(h.coordinator, [&](const auto& p) {
      if (p.synthetic) saw_synth_wakeup = true;
    });

    REQUIRE(
        h.Submit(SwitchBranch{.turn_id = turn1, .stop_background_jobs = true})
            .has_value());
    CHECK(h.Snapshot().active_cursor == turn1_cursor);
    CHECK_FALSE(h.coordinator.has_active_background_jobs());
    CHECK(h.Snapshot().active_background_jobs.empty());
    REQUIRE(finished.size() == 1U);
    CHECK(finished[0].job.stopped_by_request);
    CHECK(finished[0].job.execution_stop == "aborted");

    // Pump past the killed job's sleep window: no file mutation, no wakeup.
    (void)PumpUntil(h.loop, [] { return false; }, 450ms);
    CHECK_FALSE(std::filesystem::exists(sentinel));
    CHECK_FALSE(saw_synth_wakeup);
    CHECK(h.coordinator.quiescent());
  }
}
