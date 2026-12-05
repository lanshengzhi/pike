#include "TestDsl.hpp"

#include <array>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using TEP = ToolErrorPresentation;

struct BgHarness {
  std::vector<BackgroundJobSnapshot> started{};
  std::vector<BackgroundJobCompleted> completed{};
  ToolHarness h;

  explicit BgHarness(ToolPipeline::Config cfg = {})
      : h(Prep(std::move(cfg), started, completed), true) {}

  static ToolPipeline::Config Prep(ToolPipeline::Config c,
                                   std::vector<BackgroundJobSnapshot>& s,
                                   std::vector<BackgroundJobCompleted>& d) {
    if (!c.background_job_started_observer)
      c.background_job_started_observer = [&](const auto& x) {
        s.push_back(x);
      };
    if (!c.background_job_completed_observer)
      c.background_job_completed_observer = [&](const auto& x) {
        d.push_back(x);
      };
    return c;
  }
  ToolOutcome Bash(std::string a, std::string id = "b1") {
    return h.Bash(std::move(a), std::move(id));
  }
  ToolOutcome Stop(std::string_view jid, std::string id = "st") {
    return h.Call("bash_stop",
                  std::string{R"({"id":")"} + std::string{jid} + "\"}",
                  std::move(id));
  }
};

void CheckDetached(const ToolOutcome& o, std::string_view jid) {
  REQUIRE(o.success);
  const auto d = ParseBashDetails(o);
  CHECK(d.execution_stop == "detached");
  CHECK(d.job_id == std::optional<std::string>{jid});
}
void CheckDoneExit(const BackgroundJobCompleted& c, std::string_view jid,
                   int code, std::string_view stop = "exited") {
  CHECK(c.summary.job_id == jid);
  CHECK(c.summary.execution_stop == stop);
  REQUIRE(c.summary.exit_code.has_value());
  CHECK(*c.summary.exit_code == code);
}
void CheckStopRes(const ToolOutcome& o, std::string_view jid,
                  std::string_view stop,
                  std::initializer_list<std::string_view> has) {
  REQUIRE(o.success);
  CheckContainsAll(o.content, has);
  const auto d = ParseBashDetails(o);
  CHECK(d.job_id == std::optional<std::string>{jid});
  CHECK(d.execution_stop == stop);
}

}  // namespace

TEST_CASE("BashBackground: bash_stop gating, auto-detach, cancel isolation") {
  SUBCASE("bash_stop schema gating and validation") {
    ToolHarness h;
    CHECK_FALSE(h.pipeline.HasTool("bash_stop"));
    CHECK_FALSE(ContainsName(h.pipeline.AllToolNames(), "bash_stop"));
    CHECK_FALSE(h.HasActive("bash_stop"));
    for (const auto& s : h.pipeline.ToolSchemas()) CHECK(s.name != "bash_stop");
    const auto rej = h.Call("bash_stop", R"({"id":"bg_1"})", "stop_off");
    CHECK_FALSE(rej.success);
    CHECK(rej.error.code == ErrorCode::kToolValidationFailed);
    CHECK(rej.error_presentation == TEP::kFrameworkPrefix);

    ToolHarness on{{.bash = {.background_tasks_enabled = true}}};
    CHECK(on.pipeline.HasTool("bash_stop"));
    CHECK(ContainsName(on.pipeline.AllToolNames(), "bash_stop"));
    CHECK(on.HasActive("bash_stop"));
    const auto p = ToolParameters(on.pipeline, "bash_stop");
    REQUIRE(p.IsObject());
    CHECK(RequireField(p, "properties").Contains("id"));
    CHECK(p.GetBool("additionalProperties") == false);

    const auto empty = on.Call("bash_stop", R"({"id":"   "})", "stop_empty");
    CHECK_FALSE(empty.success);
    CHECK(empty.error.code == ErrorCode::kToolValidationFailed);
    const auto unk = on.Call("bash_stop", R"({"id":"bg_999"})", "stop_unk");
    CHECK_FALSE(unk.success);
    CHECK(unk.error.code == ErrorCode::kNotFound);
    CHECK(unk.error_presentation == TEP::kFrameworkPrefix);
  }

  SUBCASE("auto-detach spills live output and reports natural completion") {
    BgHarness bg{
        {.bash = {.background_tasks_enabled = true, .default_timeout = 120ms}}};
    const auto out = bg.Bash(
        R"({"command":"echo before-detach; sleep 0.35; echo after-detach"})",
        "call_auto_1");
    CheckDetached(out, "bg_1");
    CheckContainsAll(out.content, {"before-detach", "bg_1"});
    REQUIRE(out.spilled_output_path.has_value());
    CheckHas(out.content, *out.spilled_output_path);
    const auto live = bg.h.ReadSpill(*out.spilled_output_path);
    REQUIRE(live.success);
    CheckHas(live.content, "before-detach");
    CHECK(ParseBashDetails(out).spill_path == out.spilled_output_path);

    REQUIRE(bg.h.pipeline.HasActiveBackgroundJobs());
    const auto act = bg.h.pipeline.ActiveBackgroundJobs();
    REQUIRE(act.size() == 1U);
    CHECK(act[0].job_id == "bg_1");
    CHECK(act[0].tool_call_id == "call_auto_1");
    CHECK(act[0].running);
    CHECK(act[0].auto_backgrounded);
    CHECK(act[0].spill_path == out.spilled_output_path);
    REQUIRE(bg.started.size() == 1U);
    CHECK(bg.started[0].job_id == "bg_1");

    REQUIRE(PumpUntil(bg.h.loop, [&] { return !bg.completed.empty(); }));
    CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
    CHECK(bg.h.pipeline.ActiveBackgroundJobs().empty());
    REQUIRE(bg.completed.size() == 1U);
    const auto& done = bg.completed[0];
    CheckDoneExit(done, "bg_1", 0);
    CHECK(done.summary.tool_call_id == "call_auto_1");
    CHECK(done.summary.success);
    CHECK_FALSE(done.summary.stopped_by_request);
    CheckContainsAll(done.rendered_output, {"before-detach", "after-detach"});
    REQUIRE(done.summary.spill_path.has_value());
    const auto fin = bg.h.ReadSpill(*done.summary.spill_path);
    REQUIRE(fin.success);
    CheckContainsAll(fin.content, {"before-detach\n", "after-detach\n"});
    REQUIRE(!done.summary.details_json.empty());
    const auto dd = ParseBashDetailsJson(done.summary.details_json);
    CHECK(dd.execution_stop == "exited");
    CHECK(dd.job_id == std::optional<std::string>{"bg_1"});
    CHECK(dd.exit_code == std::optional<int>{0});
  }

  SUBCASE("detached jobs survive foreground cancellation") {
    BgHarness bg{{.bash = {.background_tasks_enabled = true,
                           .default_timeout = 100ms,
                           .termination_grace = 150ms,
                           .interrupt_settle_wait = 100ms}}};
    REQUIRE(bg.Bash(R"({"command":"echo bg1-start; sleep 0.5; echo bg1-done"})",
                    "bg1")
                .success);
    REQUIRE(bg.h.pipeline.HasActiveBackgroundJobs());

    std::optional<std::vector<ToolOutcome>> fg;
    (void)bg.h.pipeline.StartBatch(
        std::vector<ToolCallRequest>{
            {.id = "fg",
             .name = "bash",
             .arguments =
                 R"({"command":"echo fg-start; sleep 10","timeout":30})"}},
        [&](auto o) { fg = std::move(o); });
    const auto cop = bg.h.loop.CreateOp();
    (void)bg.h.loop.ScheduleTimerAfter(80ms, [&] {
      CHECK(bg.h.pipeline.CancelActive() >= 1U);
      bg.h.loop.Complete(cop);
    });
    (void)bg.h.loop.RunUntil(cop, EventLoop::Now() + 2s);
    REQUIRE(PumpUntil(bg.h.loop, [&] { return fg.has_value(); }));
    REQUIRE(fg->size() == 1U);
    CHECK_FALSE((*fg)[0].success);
    CHECK((*fg)[0].error.code == ErrorCode::kCancelled);
    REQUIRE(PumpUntil(bg.h.loop, [&] { return !bg.completed.empty(); }));
    REQUIRE(bg.completed.size() == 1U);
    CheckDoneExit(bg.completed[0], "bg_1", 0);
    CheckHas(bg.completed[0].rendered_output, "bg1-done");
  }
}

TEST_CASE("BashBackground: explicit background, deadlines, stop, orphans") {
  SUBCASE("fast finish before launch window never creates background job") {
    BgHarness bg{{.bash = {.background_tasks_enabled = true,
                           .background_launch_window = 300ms}}};
    const auto ok =
        bg.Bash(R"({"command":"echo quick-ok","background":true})", "fast_ok");
    REQUIRE(ok.success);
    CHECK(ok.content == "quick-ok\n");
    CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
    CHECK(bg.started.empty());
    CHECK(bg.completed.empty());

    for (const auto& [id, args, needle] : std::array{
             std::array{
                 "fast_fail",
                 R"({"command":"echo bad-cmd; exit 3","background":true})",
                 "bad-cmd\nCommand exited with code 3"},
             std::array{
                 "fast_sig",
                 R"({"command":"echo dying; kill -9 $$","background":true})",
                 "Command terminated by signal SIGKILL (137)"}}) {
      CAPTURE(id);
      const auto out = bg.Bash(args, id);
      CHECK_FALSE(out.success);
      CHECK(out.error.code == ErrorCode::kSubprocessFailed);
      CHECK(out.error_presentation == TEP::kToolRenderedBody);
      CheckHas(out.content, needle);
      CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
      CHECK(bg.started.empty());
      CHECK(bg.completed.empty());
    }
  }

  SUBCASE("detaches running & silent commands and enforces deadlines") {
    BgHarness bg{{.bash = {.background_tasks_enabled = true,
                           .background_launch_window = 120ms}}};
    const auto b1 = bg.Bash(
        R"({"command":"echo started-bg1; sleep 0.35; echo finished-bg1","background":true})",
        "b1");
    CheckDetached(b1, "bg_1");
    CheckContainsAll(b1.content, {"started-bg1", "bg_1"});
    const auto b2 = bg.Bash(
        R"({"command":"exec >/dev/null 2>&1; sleep 0.4","background":true})",
        "b2");
    CheckDetached(b2, "bg_2");
    CheckHas(b2.content, "bg_2");

    const auto act = bg.h.pipeline.ActiveBackgroundJobs();
    REQUIRE(act.size() == 2U);
    CHECK(act[0].job_id == "bg_1");
    CHECK_FALSE(act[0].auto_backgrounded);
    CHECK(act[1].job_id == "bg_2");
    CHECK_FALSE(act[1].auto_backgrounded);
    REQUIRE(PumpUntil(bg.h.loop, [&] { return bg.completed.size() == 2U; }));
    CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
    for (const auto& c : bg.completed) {
      CAPTURE(c.summary.job_id);
      CheckDoneExit(c, c.summary.job_id, 0);
      CHECK(c.summary.success);
    }

    BgHarness dl{{.bash = {.background_tasks_enabled = true,
                           .termination_grace = 100ms,
                           .background_launch_window = 80ms}}};
    CheckDetached(
        dl.Bash(
            R"({"command":"echo running; sleep 30","background":true,"timeout":0.25})",
            "h"),
        "bg_1");
    REQUIRE(PumpUntil(dl.h.loop, [&] { return !dl.completed.empty(); }));
    REQUIRE(dl.completed.size() == 1U);
    const auto& d = dl.completed[0];
    CHECK(d.summary.job_id == "bg_1");
    CHECK(d.summary.execution_stop == "timed_out");
    CHECK_FALSE(d.summary.success);
    CHECK_FALSE(d.summary.stopped_by_request);
    CheckHas(d.rendered_output, "Command timed out after 0.25s");
    REQUIRE(!d.summary.details_json.empty());
    const auto dj = ParseBashDetailsJson(d.summary.details_json);
    CHECK(dj.execution_stop == "timed_out");
    CHECK(dj.job_id == std::optional<std::string>{"bg_1"});

    const auto fto = dl.Bash(
        R"({"command":"sleep 30","background":true,"timeout":0.03})", "f");
    CHECK_FALSE(fto.success);
    CHECK(fto.error.code == ErrorCode::kTimeout);
    CheckHas(fto.content, "Command timed out after 0.03s");
    CHECK_FALSE(dl.h.pipeline.HasActiveBackgroundJobs());
    CHECK(dl.completed.size() == 1U);
  }

  SUBCASE("cooperative stop, stubborn stop, finished stop, and orphaned pipe") {
    BgHarness bg{{.bash = {.background_tasks_enabled = true,
                           .termination_grace = 200ms,
                           .background_launch_window = 100ms}}};
    REQUIRE(
        bg.Bash(
              R"({"command":"trap 'echo caught-term; exit 0' TERM; echo ready-1; while true; do sleep 0.05; done","background":true})",
              "g")
            .success);
    REQUIRE(bg.h.pipeline.HasActiveBackgroundJobs());
    CheckStopRes(bg.Stop("bg_1", "s1"), "bg_1", "aborted",
                 {"ready-1", "caught-term", "bg_1"});
    CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
    REQUIRE(bg.completed.size() == 1U);
    CHECK(bg.completed[0].summary.stopped_by_request);

    REQUIRE(
        bg.Bash(
              R"({"command":"trap '' TERM; echo stubborn-ready; sleep 30","background":true})",
              "st")
            .success);
    const auto t0 = EventLoop::Now();
    CheckStopRes(bg.Stop("bg_2", "s2"), "bg_2", "aborted",
                 {"stubborn-ready", "bg_2"});
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        EventLoop::Now() - t0)
                        .count();
    CHECK(ms >= 150);
    CHECK(ms < 3000);
    CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());

    REQUIRE(
        bg.Bash(
              R"({"command":"sleep 0.2; echo finished-ok","background":true})",
              "dn")
            .success);
    REQUIRE(PumpUntil(bg.h.loop, [&] { return bg.completed.size() == 3U; }));
    const auto sd = bg.Stop("bg_3", "s3");
    CheckStopRes(sd, "bg_3", "exited", {"bg_3"});
    CHECK(ParseBashDetails(sd).exit_code == std::optional<int>{0});

    BgHarness orph{{.bash = {.background_tasks_enabled = true,
                             .orphan_pipe_drain = 150ms,
                             .background_launch_window = 80ms}}};
    struct OCase {
      const char *id, *args, *jid;
      int code;
      bool ok;
      const char* needle;
    };
    const std::array<OCase, 2> oc{{
        {"ok",
         R"({"command":"sleep 0.18; echo bg-orphan-ok; sleep 60 &","background":true})",
         "bg_1", 0, true, "bg-orphan-ok"},
        {"fail",
         R"({"command":"sleep 0.18; echo bg-orphan-fail; sleep 60 & exit 2","background":true})",
         "bg_2", 2, false, ""},
    }};
    for (std::size_t i = 0; i < oc.size(); ++i) {
      const auto& tc = oc[i];
      CAPTURE(tc.id);
      const auto st = EventLoop::Now();
      REQUIRE(orph.Bash(tc.args, tc.id).success);
      REQUIRE(PumpUntil(
          orph.h.loop, [&] { return orph.completed.size() == i + 1U; }, 3s));
      CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
                EventLoop::Now() - st)
                .count() < 2500);
      const auto& done = orph.completed[i];
      CheckDoneExit(done, tc.jid, tc.code, "orphaned_pipe");
      CHECK(done.summary.orphaned_processes_killed);
      CHECK(done.summary.success == tc.ok);
      if (tc.needle[0]) {
        CheckHas(done.rendered_output, tc.needle);
        REQUIRE(!done.summary.details_json.empty());
        const auto dj = ParseJson(done.summary.details_json);
        CHECK(dj.GetString("execution_stop") == "orphaned_pipe");
        CHECK(dj.GetBool("orphaned_processes_killed") == true);
      }
    }
  }
}

TEST_CASE("BashBackground: job cap, sync fallback, teardown, re-entrancy") {
  constexpr const char* kSleepBg =
      R"({"command":"sleep 30","background":true})";

  SUBCASE("StopAll, TerminateAll ID reset, job cap, and sync timeout spill") {
    BgHarness bg{{.bash = {.background_tasks_enabled = true,
                           .termination_grace = 100ms,
                           .background_launch_window = 60ms}}};
    REQUIRE(bg.Bash(kSleepBg, "s1").success);
    REQUIRE(bg.Bash(kSleepBg, "s2").success);
    REQUIRE(bg.h.pipeline.ActiveBackgroundJobs().size() == 2U);
    CHECK(RunTaskSync(bg.h.loop, bg.h.pipeline.StopAllBackgroundJobs(), 3s)
              .size() == 2U);
    CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());

    const std::size_t before = bg.completed.size();
    REQUIRE(bg.Bash(kSleepBg, "s3").success);
    REQUIRE(bg.h.pipeline.ActiveBackgroundJobs().size() == 1U);
    CHECK(bg.h.pipeline.ActiveBackgroundJobs()[0].job_id == "bg_3");
    const auto term = bg.h.pipeline.TerminateAllBackgroundJobsForTeardown(true);
    REQUIRE(term.size() == 1U);
    CHECK(term[0].job_id == "bg_3");
    CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
    REQUIRE(PumpLoopFor(bg.h.loop, 150ms).has_value());
    CHECK(bg.completed.size() == before);

    const auto fresh = bg.Bash(kSleepBg, "s4");
    REQUIRE(fresh.success);
    CheckHas(fresh.content, "bg_1");
    const auto single =
        RunTaskSync(bg.h.loop, bg.h.pipeline.StopBackgroundJob("bg_1"), 3s);
    REQUIRE(single.has_value());
    CHECK(single->summary.job_id == "bg_1");
    CHECK(single->summary.stopped_by_request);
    CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());

    ToolHarness cap{{.bash = {.background_tasks_enabled = true,
                              .default_timeout = 100ms,
                              .termination_grace = 100ms,
                              .background_launch_window = 60ms,
                              .max_background_jobs = 2U}},
                    true};
    REQUIRE(cap.Bash(kSleepBg, "c1").success);
    REQUIRE(cap.Bash(kSleepBg, "c2").success);
    const std::string mk = cap.Path("should-not-exist");
    const auto rej = cap.Bash(
        "{\"command\":\"touch '" + mk + "'; sleep 30\",\"background\":true}",
        "c3");
    CHECK_FALSE(rej.success);
    CHECK(rej.error_presentation == TEP::kFrameworkPrefix);
    CHECK(rej.error.code == ErrorCode::kToolExecutionFailed);
    std::error_code ec;
    CHECK_FALSE(std::filesystem::exists(mk, ec));
    CHECK_FALSE(ec);
    CHECK(cap.pipeline.ActiveBackgroundJobs().size() == 2U);

    const auto ov =
        cap.Bash(R"({"command":"echo cap-partial; sleep 30"})", "ov");
    CHECK_FALSE(ov.success);
    CHECK(ov.error.code == ErrorCode::kTimeout);
    CHECK(ov.error_presentation == TEP::kToolRenderedBody);
    CheckContainsAll(ov.content,
                     {"cap-partial", "Command timed out after 0.1s"});
    const auto ovd = ToolDetails(ov);
    CHECK_FALSE(ovd.Contains("output"));
    CHECK(ovd.GetString("execution_stop") == "timed_out");
    REQUIRE(cap.Call("bash_stop", R"({"id":"bg_1"})", "cs1").success);
    CHECK(cap.pipeline.ActiveBackgroundJobs().size() == 1U);
    const auto b3 = cap.Bash(kSleepBg, "c3");
    REQUIRE(b3.success);
    CheckHas(b3.content, "bg_3");
    CHECK(cap.pipeline.TerminateAllBackgroundJobsForTeardown(true).size() ==
          2U);
    CHECK_FALSE(cap.pipeline.HasActiveBackgroundJobs());

    ToolHarness syn{{.bash = {.background_tasks_enabled = false,
                              .default_timeout = 150ms,
                              .termination_grace = 100ms,
                              .max_output_lines = 4U},
                     .bash_session_env = {.session_id = "sess-sync-to"}},
                    true};
    const auto so = syn.Bash(
        R"({"command":"i=1; while [ $i -le 20 ]; do echo \"before-kill-$i\"; i=$((i+1)); done; sleep 30"})",
        "sync_to");
    CHECK_FALSE(so.success);
    CHECK(so.error.code == ErrorCode::kTimeout);
    CHECK(so.error_presentation == TEP::kToolRenderedBody);
    CheckContainsAll(so.content, {"before-kill-1\n", "before-kill-20\n",
                                  "Command timed out after 0.15s"});
    const auto sd = ParseBashDetails(so);
    CHECK(sd.execution_stop == "timed_out");
    CHECK(sd.truncated);
    REQUIRE(so.spilled_output_path.has_value());
    CHECK(sd.spill_path == so.spilled_output_path);
    const auto sp = syn.ReadSpill(*so.spilled_output_path);
    REQUIRE(sp.success);
    CheckHas(sp.content, "before-kill-10\n");
    CHECK_FALSE(syn.pipeline.HasActiveBackgroundJobs());
  }

  SUBCASE("dtor reaps child, start-observer cancel/destroy, stop waiters") {
    EventLoop loop;
    TempDir ws, art;
    auto mk_pipe =
        [&](std::function<void(const BackgroundJobSnapshot&)> on_start = {}) {
          return std::make_unique<ToolPipeline>(
              loop,
              ToolPipeline::Config{
                  .workspace_root = ws.Path(),
                  .bash = {.background_tasks_enabled = true,
                           .termination_grace = 100ms,
                           .background_launch_window = 60ms},
                  .artifacts_dir = art.Path(),
                  .background_job_started_observer = std::move(on_start)});
        };
    const std::string pf = ws.Path() + "/bg.pid";
    {
      auto p = mk_pipe();
      const auto out = ExecuteBatchSync(
          loop, *p,
          std::vector<ToolCallRequest>{
              {.id = "d",
               .name = "bash",
               .arguments = "{\"command\":\"echo $$ > '" + pf +
                            "'; sleep 30\",\"background\":true}"}});
      REQUIRE(out.size() == 1U);
      REQUIRE(out[0].success);
      REQUIRE(p->HasActiveBackgroundJobs());
    }
    const auto pid = ReadPidFile(pf);
    REQUIRE(pid.has_value());
    CHECK(WaitForPidDead(loop, *pid));

    const std::vector<ToolCallRequest> sc{
        {.id = "rb", .name = "bash", .arguments = kSleepBg}};
    std::unique_ptr<ToolPipeline> p1;
    p1 = mk_pipe([&](const auto&) { (void)p1->CancelActive(); });
    const auto r1 = ExecuteBatchSync(loop, *p1, sc);
    REQUIRE(r1.size() == 1U);
    CheckDetached(r1[0], "bg_1");
    CHECK(p1->HasActiveBackgroundJobs());
    (void)p1->TerminateAllBackgroundJobsForTeardown(true);

    for (const bool coro : {false, true}) {
      CAPTURE(coro);
      std::unique_ptr<ToolPipeline> p;
      bool seen = false;
      std::optional<std::vector<ToolOutcome>> eo;
      p = mk_pipe([&p, &seen, tag = std::string{"survives-reset-heap"},
                   pad = std::array<std::uint64_t, 8>{}](const auto&) {
        (void)pad;
        p.reset();
        seen = !tag.empty();
      });
      if (coro) {
        (void)StartTask(loop, p->ExecuteBatch(sc),
                        [&](auto o) { eo = std::move(o); });
        REQUIRE(
            PumpUntil(loop, [&] { return seen && !p && eo.has_value(); }, 3s));
        REQUIRE(eo->size() == 1U);
        CHECK_FALSE((*eo)[0].success);
        CHECK((*eo)[0].error.code == ErrorCode::kCancelled);
      } else {
        (void)p->StartBatch(sc, [](auto) {});
        REQUIRE(PumpUntil(loop, [&] { return seen && !p; }, 3s));
      }
      REQUIRE(PumpLoopFor(loop, 50ms).has_value());
    }

    auto p2 = mk_pipe();
    for (const char* id : {"td1", "td2"}) {
      CAPTURE(id);
      const auto o = ExecuteBatchSync(
          loop, *p2,
          std::vector<ToolCallRequest>{
              {.id = id, .name = "bash", .arguments = kSleepBg}});
      REQUIRE(o.size() == 1U);
      REQUIRE(o[0].success);
    }
    REQUIRE(p2->ActiveBackgroundJobs().size() == 2U);
    int cw = 0;
    for (const char* j : {"bg_1", "bg_2"})
      (void)StartTask(loop, p2->StopBackgroundJob(j), [&](auto res) {
        if (!res.has_value()) ++cw;
        p2.reset();
      });
    CHECK(p2->TerminateAllBackgroundJobsForTeardown(true).size() == 2U);
    CHECK(cw == 2);
    CHECK(p2 == nullptr);
    REQUIRE(PumpLoopFor(loop, 50ms).has_value());
  }
}
