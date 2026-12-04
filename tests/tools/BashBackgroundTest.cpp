#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::ErrorCode;
using pike::EventLoop;
using pike::test::CheckContainsAll;
using pike::test::ContainsName;
using pike::test::ParseBashDetails;
using pike::test::ParseBashDetailsJson;
using pike::test::ParseJson;
using pike::test::PumpLoopFor;
using pike::test::PumpUntil;
using pike::test::ReadPidFile;
using pike::test::RunTaskSync;
using pike::test::ToolHarness;
using pike::test::ToolParameters;
using pike::test::WaitForPidDead;
using pike::tools::BackgroundJobCompleted;
using pike::tools::BackgroundJobSnapshot;
using pike::tools::ToolCallRequest;
using pike::tools::ToolErrorPresentation;
using pike::tools::ToolPipeline;

struct BgHarness {
  std::vector<BackgroundJobSnapshot> started{};
  std::vector<BackgroundJobCompleted> completed{};
  ToolHarness h;

  explicit BgHarness(ToolPipeline::Config cfg = {})
      : h(Prepare(std::move(cfg), started, completed),
          /*with_artifacts=*/true) {}

  static ToolPipeline::Config Prepare(
      ToolPipeline::Config cfg, std::vector<BackgroundJobSnapshot>& started,
      std::vector<BackgroundJobCompleted>& completed) {
    if (!cfg.background_job_started_observer) {
      cfg.background_job_started_observer =
          [&started](const BackgroundJobSnapshot& s) { started.push_back(s); };
    }
    if (!cfg.background_job_completed_observer) {
      cfg.background_job_completed_observer =
          [&completed](const BackgroundJobCompleted& c) {
            completed.push_back(c);
          };
    }
    return cfg;
  }
};

}  // namespace

TEST_CASE("BashBackground: bash_stop tool exposure and schema gating") {
  SUBCASE("background_tasks_enabled=false hides bash_stop everywhere") {
    ToolHarness h;
    CHECK_FALSE(h.pipeline.HasTool("bash_stop"));
    CHECK_FALSE(ContainsName(h.pipeline.AllToolNames(), "bash_stop"));
    CHECK_FALSE(h.HasActive("bash_stop"));
    for (const auto& s : h.pipeline.ToolSchemas()) {
      CHECK(s.name != "bash_stop");
    }
    const auto rej = h.Call("bash_stop", R"({"id":"bg_1"})", "stop_off");
    CHECK_FALSE(rej.success);
    CHECK(rej.error.code == ErrorCode::kToolValidationFailed);
    CHECK(rej.error_presentation == ToolErrorPresentation::kFrameworkPrefix);
  }

  SUBCASE("background_tasks_enabled=true exposes bash_stop with valid schema") {
    ToolHarness h{{.bash = {.background_tasks_enabled = true}}};
    CHECK(h.pipeline.HasTool("bash_stop"));
    CHECK(ContainsName(h.pipeline.AllToolNames(), "bash_stop"));
    CHECK(h.HasActive("bash_stop"));
    const auto parsed = ToolParameters(h.pipeline, "bash_stop");
    REQUIRE(parsed.IsObject());
    const auto* props = parsed.Find("properties");
    REQUIRE(props != nullptr);
    CHECK(props->Contains("id"));
    CHECK(parsed.GetBool("additionalProperties") == false);

    const auto empty_id = h.Call("bash_stop", R"({"id":"   "})", "stop_empty");
    CHECK_FALSE(empty_id.success);
    CHECK(empty_id.error.code == ErrorCode::kToolValidationFailed);

    const auto unknown = h.Call("bash_stop", R"({"id":"bg_999"})", "stop_unk");
    CHECK_FALSE(unknown.success);
    CHECK(unknown.error.code == ErrorCode::kNotFound);
    CHECK(unknown.error_presentation ==
          ToolErrorPresentation::kFrameworkPrefix);
  }
}

TEST_CASE(
    "BashBackground detaches foreground work and reports natural completion") {
  BgHarness bg{
      {.bash = {.background_tasks_enabled = true, .default_timeout = 120ms}}};
  const auto detached = bg.h.Bash(
      R"({"command":"echo before-detach; sleep 0.35; echo after-detach"})",
      "call_auto_1");
  REQUIRE(detached.success);
  CheckContainsAll(detached.content, {"before-detach", "bg_1"});
  REQUIRE(detached.spilled_output_path.has_value());
  CHECK(detached.content.find(*detached.spilled_output_path) !=
        std::string::npos);

  const auto live_spill = bg.h.ReadSpill(*detached.spilled_output_path);
  REQUIRE(live_spill.success);
  CHECK(live_spill.content.find("before-detach") != std::string::npos);

  const auto det = ParseBashDetails(detached);
  CHECK(det.execution_stop == "detached");
  CHECK(det.job_id == std::optional<std::string>{"bg_1"});
  CHECK(det.spill_path == detached.spilled_output_path);

  REQUIRE(bg.h.pipeline.HasActiveBackgroundJobs());
  const auto active = bg.h.pipeline.ActiveBackgroundJobs();
  REQUIRE(active.size() == 1U);
  CHECK(active[0].job_id == "bg_1");
  CHECK(active[0].tool_call_id == "call_auto_1");
  CHECK(active[0].running);
  CHECK(active[0].auto_backgrounded);
  CHECK(active[0].spill_path == detached.spilled_output_path);
  REQUIRE(bg.started.size() == 1U);
  CHECK(bg.started[0].job_id == "bg_1");

  REQUIRE(PumpUntil(bg.h.loop, [&] { return !bg.completed.empty(); }));
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
  CHECK(bg.h.pipeline.ActiveBackgroundJobs().empty());

  REQUIRE(bg.completed.size() == 1U);
  const auto& done = bg.completed[0];
  CHECK(done.summary.job_id == "bg_1");
  CHECK(done.summary.tool_call_id == "call_auto_1");
  CHECK(done.summary.execution_stop == "exited");
  REQUIRE(done.summary.exit_code.has_value());
  CHECK(*done.summary.exit_code == 0);
  CHECK(done.summary.success);
  CHECK_FALSE(done.summary.stopped_by_request);
  CheckContainsAll(done.rendered_output, {"before-detach", "after-detach"});
  REQUIRE(done.summary.spill_path.has_value());
  const auto final_spill = bg.h.ReadSpill(*done.summary.spill_path);
  REQUIRE(final_spill.success);
  CheckContainsAll(final_spill.content, {"before-detach\n", "after-detach\n"});

  REQUIRE(!done.summary.details_json.empty());
  const auto done_det = ParseBashDetailsJson(done.summary.details_json);
  CHECK(done_det.execution_stop == "exited");
  CHECK(done_det.job_id == std::optional<std::string>{"bg_1"});
  CHECK(done_det.exit_code == std::optional<int>{0});
}

TEST_CASE(
    "BashBackground keeps detached jobs running when foreground work is "
    "cancelled") {
  BgHarness bg{{.bash = {.background_tasks_enabled = true,
                         .default_timeout = 100ms,
                         .termination_grace = 150ms,
                         .interrupt_settle_wait = 100ms}}};

  REQUIRE(bg.h.Bash(R"({"command":"echo bg1-start; sleep 0.5; echo bg1-done"})",
                    "bg_1_call")
              .success);
  REQUIRE(bg.h.pipeline.HasActiveBackgroundJobs());

  std::optional<std::vector<pike::tools::ToolOutcome>> fg_out;
  const std::vector<ToolCallRequest> fg_calls{
      {.id = "fg_cancel_call",
       .name = "bash",
       .arguments = R"({"command":"echo fg-start; sleep 10","timeout":30})"}};
  (void)bg.h.pipeline.StartBatch(fg_calls,
                                 [&](auto out) { fg_out = std::move(out); });
  const auto cancel_op = bg.h.loop.CreateOp();
  (void)bg.h.loop.ScheduleTimerAfter(80ms, [&] {
    CHECK(bg.h.pipeline.CancelActive() >= 1U);
    bg.h.loop.Complete(cancel_op);
  });
  (void)bg.h.loop.RunUntil(cancel_op, EventLoop::Now() + 2s);
  REQUIRE(PumpUntil(bg.h.loop, [&] { return fg_out.has_value(); }));
  REQUIRE(fg_out->size() == 1U);
  CHECK_FALSE((*fg_out)[0].success);
  CHECK((*fg_out)[0].error.code == ErrorCode::kCancelled);

  REQUIRE(PumpUntil(bg.h.loop, [&] { return !bg.completed.empty(); }));
  REQUIRE(bg.completed.size() == 1U);
  CHECK(bg.completed[0].summary.job_id == "bg_1");
  CHECK(bg.completed[0].summary.execution_stop == "exited");
  REQUIRE(bg.completed[0].summary.exit_code.has_value());
  CHECK(*bg.completed[0].summary.exit_code == 0);
  CHECK(bg.completed[0].rendered_output.find("bg1-done") != std::string::npos);
}

TEST_CASE(
    "BashBackground reports commands that finish before detaching without "
    "creating jobs") {
  BgHarness bg{{.bash = {.background_tasks_enabled = true,
                         .background_launch_window = 300ms}}};

  const auto fast_ok = bg.h.Bash(
      R"({"command":"echo quick-ok","background":true})", "bg_fast_ok");
  REQUIRE(fast_ok.success);
  CHECK(fast_ok.content == "quick-ok\n");
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
  CHECK(bg.started.empty());
  CHECK(bg.completed.empty());

  for (const auto& [id, args, needle] : std::array{
           std::array{"bg_fast_fail",
                      R"({"command":"echo bad-cmd; exit 3","background":true})",
                      "bad-cmd\nCommand exited with code 3"},
           std::array{
               "bg_fast_sig",
               R"({"command":"echo dying; kill -9 $$","background":true})",
               "Command terminated by signal SIGKILL (137)"},
       }) {
    CAPTURE(id);
    const auto out = bg.h.Bash(args, id);
    CHECK_FALSE(out.success);
    CHECK(out.error.code == ErrorCode::kSubprocessFailed);
    CHECK(out.error_presentation == ToolErrorPresentation::kToolRenderedBody);
    CHECK(out.content.find(needle) != std::string::npos);
    CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
    CHECK(bg.started.empty());
    CHECK(bg.completed.empty());
  }
}

TEST_CASE(
    "BashBackground detaches running commands even after they close their "
    "output") {
  BgHarness bg{{.bash = {.background_tasks_enabled = true,
                         .background_launch_window = 120ms}}};

  const auto bg1 = bg.h.Bash(
      R"({"command":"echo started-bg1; sleep 0.35; echo finished-bg1","background":true})",
      "bg_live_1");
  REQUIRE(bg1.success);
  CheckContainsAll(bg1.content, {"started-bg1", "bg_1"});
  CHECK(ParseBashDetails(bg1).execution_stop == "detached");
  CHECK(ParseBashDetails(bg1).job_id == std::optional<std::string>{"bg_1"});

  const auto bg2 = bg.h.Bash(
      R"({"command":"exec >/dev/null 2>&1; sleep 0.4","background":true})",
      "bg_quiet_2");
  REQUIRE(bg2.success);
  CHECK(bg2.content.find("bg_2") != std::string::npos);
  CHECK(ParseBashDetails(bg2).execution_stop == "detached");
  CHECK(ParseBashDetails(bg2).job_id == std::optional<std::string>{"bg_2"});

  const auto active = bg.h.pipeline.ActiveBackgroundJobs();
  REQUIRE(active.size() == 2U);
  CHECK(active[0].job_id == "bg_1");
  CHECK_FALSE(active[0].auto_backgrounded);
  CHECK(active[1].job_id == "bg_2");
  CHECK_FALSE(active[1].auto_backgrounded);

  REQUIRE(PumpUntil(bg.h.loop, [&] { return bg.completed.size() == 2U; }));
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
  for (const auto& c : bg.completed) {
    CAPTURE(c.summary.job_id);
    CHECK(c.summary.execution_stop == "exited");
    REQUIRE(c.summary.exit_code.has_value());
    CHECK(*c.summary.exit_code == 0);
    CHECK(c.summary.success);
  }
}

TEST_CASE(
    "BashBackground applies explicit deadlines before and after detachment") {
  BgHarness bg{{.bash = {.background_tasks_enabled = true,
                         .termination_grace = 100ms,
                         .background_launch_window = 80ms}}};

  const auto detached = bg.h.Bash(
      R"({"command":"echo running; sleep 30","background":true,"timeout":0.25})",
      "bg_hard_to");
  REQUIRE(detached.success);
  const auto det0 = ParseBashDetails(detached);
  CHECK(det0.execution_stop == "detached");
  CHECK(det0.job_id == std::optional<std::string>{"bg_1"});

  REQUIRE(PumpUntil(bg.h.loop, [&] { return !bg.completed.empty(); }));
  REQUIRE(bg.completed.size() == 1U);
  const auto& done = bg.completed[0];
  CHECK(done.summary.job_id == "bg_1");
  CHECK(done.summary.execution_stop == "timed_out");
  CHECK_FALSE(done.summary.success);
  CHECK_FALSE(done.summary.stopped_by_request);
  CHECK(done.rendered_output.find("Command timed out after 0.25s") !=
        std::string::npos);
  REQUIRE(!done.summary.details_json.empty());
  const auto det = ParseBashDetailsJson(done.summary.details_json);
  CHECK(det.execution_stop == "timed_out");
  CHECK(det.job_id == std::optional<std::string>{"bg_1"});

  const auto fast_to =
      bg.h.Bash(R"({"command":"sleep 30","background":true,"timeout":0.03})",
                "bg_fast_to");
  CHECK_FALSE(fast_to.success);
  CHECK(fast_to.error.code == ErrorCode::kTimeout);
  CHECK(fast_to.content.find("Command timed out after 0.03s") !=
        std::string::npos);
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
  CHECK(bg.completed.size() == 1U);
}

TEST_CASE(
    "BashBackground allows cooperative shutdown and stops jobs that ignore "
    "termination") {
  BgHarness bg{{.bash = {.background_tasks_enabled = true,
                         .termination_grace = 200ms,
                         .background_launch_window = 100ms}}};

  REQUIRE(
      bg.h.Bash(
              R"({"command":"trap 'echo caught-term; exit 0' TERM; echo ready-1; while true; do sleep 0.05; done","background":true})",
              "bg_graceful")
          .success);
  REQUIRE(bg.h.pipeline.HasActiveBackgroundJobs());

  const auto stop1 = bg.h.Call("bash_stop", R"({"id":"bg_1"})", "stop_1");
  REQUIRE(stop1.success);
  CheckContainsAll(stop1.content, {"ready-1", "caught-term", "bg_1"});
  const auto det1 = ParseBashDetails(stop1);
  CHECK(det1.job_id == std::optional<std::string>{"bg_1"});
  CHECK(det1.execution_stop == "aborted");
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
  REQUIRE(bg.completed.size() == 1U);
  CHECK(bg.completed[0].summary.stopped_by_request);

  REQUIRE(
      bg.h.Bash(
              R"({"command":"trap '' TERM; echo stubborn-ready; sleep 30","background":true})",
              "bg_stubborn")
          .success);
  const auto t0 = EventLoop::Now();
  const auto stop2 = bg.h.Call("bash_stop", R"({"id":"bg_2"})", "stop_2");
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      EventLoop::Now() - t0);
  REQUIRE(stop2.success);
  CheckContainsAll(stop2.content, {"stubborn-ready", "bg_2"});
  const auto det2 = ParseBashDetails(stop2);
  CHECK(det2.job_id == std::optional<std::string>{"bg_2"});
  CHECK(det2.execution_stop == "aborted");
  CHECK(elapsed.count() >= 150);
  CHECK(elapsed.count() < 3000);
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
}

TEST_CASE(
    "BashBackground reports the completed outcome when asked to stop a "
    "finished job") {
  BgHarness bg{{.bash = {.background_tasks_enabled = true,
                         .background_launch_window = 80ms}}};
  REQUIRE(
      bg.h.Bash(
              R"({"command":"sleep 0.2; echo finished-ok","background":true})",
              "bg_done_soon")
          .success);
  REQUIRE(PumpUntil(bg.h.loop, [&] { return !bg.completed.empty(); }));
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());

  const auto stop_done =
      bg.h.Call("bash_stop", R"({"id":"bg_1"})", "stop_done");
  REQUIRE(stop_done.success);
  CHECK(stop_done.content.find("bg_1") != std::string::npos);
  const auto det = ParseBashDetails(stop_done);
  CHECK(det.job_id == std::optional<std::string>{"bg_1"});
  CHECK(det.execution_stop == "exited");
  CHECK(det.exit_code == std::optional<int>{0});
}

TEST_CASE(
    "BashBackground reports exit status when background descendants hold "
    "output open") {
  BgHarness bg{{.bash = {.background_tasks_enabled = true,
                         .orphan_pipe_drain = 150ms,
                         .background_launch_window = 80ms}}};

  struct OrphanCase {
    const char* id;
    const char* args;
    const char* job_id;
    int exit_code;
    bool ok;
    const char* needle;
  };
  const std::array<OrphanCase, 2> cases{{
      {"bg_orphan_ok",
       R"({"command":"sleep 0.18; echo bg-orphan-ok; sleep 60 &","background":true})",
       "bg_1", 0, true, "bg-orphan-ok"},
      {"bg_orphan_fail",
       R"({"command":"sleep 0.18; echo bg-orphan-fail; sleep 60 & exit 2","background":true})",
       "bg_2", 2, false, ""},
  }};
  for (std::size_t i = 0; i < cases.size(); ++i) {
    const auto& tc = cases[i];
    CAPTURE(tc.id);
    const auto start = EventLoop::Now();
    REQUIRE(bg.h.Bash(tc.args, tc.id).success);
    REQUIRE(PumpUntil(
        bg.h.loop, [&] { return bg.completed.size() == i + 1U; }, 3s));
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
              EventLoop::Now() - start)
              .count() < 2500);
    const auto& done = bg.completed[i];
    CHECK(done.summary.job_id == tc.job_id);
    CHECK(done.summary.execution_stop == "orphaned_pipe");
    REQUIRE(done.summary.exit_code.has_value());
    CHECK(*done.summary.exit_code == tc.exit_code);
    CHECK(done.summary.orphaned_processes_killed);
    CHECK(done.summary.success == tc.ok);
    if (tc.needle[0] != '\0') {
      CHECK(done.rendered_output.find(tc.needle) != std::string::npos);
      REQUIRE(!done.summary.details_json.empty());
      const auto det = ParseJson(done.summary.details_json);
      CHECK(det.GetString("execution_stop") == "orphaned_pipe");
      CHECK(det.GetBool("orphaned_processes_killed") == true);
    }
  }
}

TEST_CASE("BashBackground stops active jobs and resets IDs on teardown") {
  BgHarness bg{{.bash = {.background_tasks_enabled = true,
                         .termination_grace = 100ms,
                         .background_launch_window = 60ms}}};

  REQUIRE(
      bg.h.Bash(R"({"command":"sleep 30","background":true})", "s1").success);
  REQUIRE(
      bg.h.Bash(R"({"command":"sleep 30","background":true})", "s2").success);
  REQUIRE(bg.h.pipeline.ActiveBackgroundJobs().size() == 2U);

  const auto stopped_all =
      RunTaskSync(bg.h.loop, bg.h.pipeline.StopAllBackgroundJobs(), 3s);
  CHECK(stopped_all.size() == 2U);
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());

  const std::size_t before = bg.completed.size();
  REQUIRE(
      bg.h.Bash(R"({"command":"sleep 30","background":true})", "s3").success);
  REQUIRE(bg.h.pipeline.ActiveBackgroundJobs().size() == 1U);
  CHECK(bg.h.pipeline.ActiveBackgroundJobs()[0].job_id == "bg_3");

  const auto terminated =
      bg.h.pipeline.TerminateAllBackgroundJobsForTeardown(/*reset_ids=*/true);
  REQUIRE(terminated.size() == 1U);
  CHECK(terminated[0].job_id == "bg_3");
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());

  REQUIRE(PumpLoopFor(bg.h.loop, 150ms).has_value());
  CHECK(bg.completed.size() == before);

  const auto fresh =
      bg.h.Bash(R"({"command":"sleep 30","background":true})", "s4");
  REQUIRE(fresh.success);
  CHECK(fresh.content.find("bg_1") != std::string::npos);

  const auto single =
      RunTaskSync(bg.h.loop, bg.h.pipeline.StopBackgroundJob("bg_1"), 3s);
  REQUIRE(single.has_value());
  CHECK(single->summary.job_id == "bg_1");
  CHECK(single->summary.stopped_by_request);
  CHECK_FALSE(bg.h.pipeline.HasActiveBackgroundJobs());
}

TEST_CASE(
    "BashBackground enforces the job cap and admits new work when a slot "
    "opens") {
  ToolHarness h{{.bash = {.background_tasks_enabled = true,
                          .default_timeout = 100ms,
                          .termination_grace = 100ms,
                          .background_launch_window = 60ms,
                          .max_background_jobs = 2U}},
                /*with_artifacts=*/true};

  REQUIRE(
      h.Bash(R"({"command":"sleep 30","background":true})", "cap_1").success);
  REQUIRE(
      h.Bash(R"({"command":"sleep 30","background":true})", "cap_2").success);
  REQUIRE(h.pipeline.ActiveBackgroundJobs().size() == 2U);

  const std::string marker = h.Path("should-not-exist");
  const auto rejected = h.Bash(
      "{\"command\":\"touch '" + marker + "'; sleep 30\",\"background\":true}",
      "cap_3_reject");
  CHECK_FALSE(rejected.success);
  CHECK(rejected.error_presentation == ToolErrorPresentation::kFrameworkPrefix);
  CHECK(rejected.error.code == ErrorCode::kToolExecutionFailed);
  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(marker, ec));
  CHECK_FALSE(ec);
  CHECK(h.pipeline.ActiveBackgroundJobs().size() == 2U);

  const auto overflow =
      h.Bash(R"({"command":"echo cap-partial; sleep 30"})", "cap_fg_fallback");
  CHECK_FALSE(overflow.success);
  CHECK(overflow.error.code == ErrorCode::kTimeout);
  CHECK(overflow.error_presentation ==
        ToolErrorPresentation::kToolRenderedBody);
  CheckContainsAll(overflow.content,
                   {"cap-partial", "Command timed out after 0.1s"});
  const auto det = pike::test::ToolDetails(overflow);
  CHECK_FALSE(det.Contains("output"));
  CHECK(det.GetString("execution_stop") == "timed_out");
  CHECK(h.pipeline.ActiveBackgroundJobs().size() == 2U);

  REQUIRE(h.Call("bash_stop", R"({"id":"bg_1"})", "cap_stop_1").success);
  CHECK(h.pipeline.ActiveBackgroundJobs().size() == 1U);

  const auto bg3 =
      h.Bash(R"({"command":"sleep 30","background":true})", "cap_3_ok");
  REQUIRE(bg3.success);
  CHECK(bg3.content.find("bg_3") != std::string::npos);
  CHECK(h.pipeline.ActiveBackgroundJobs().size() == 2U);

  CHECK(h.pipeline.TerminateAllBackgroundJobsForTeardown(/*reset_ids=*/true)
            .size() == 2U);
  CHECK_FALSE(h.pipeline.HasActiveBackgroundJobs());
}

TEST_CASE(
    "BashBackground times out synchronously and preserves spills when "
    "background work is disabled") {
  ToolHarness h{{.bash = {.background_tasks_enabled = false,
                          .default_timeout = 150ms,
                          .termination_grace = 100ms,
                          .max_output_lines = 4U},
                 .bash_session_env = {.session_id = "sess-sync-to"}},
                /*with_artifacts=*/true};

  const auto out = h.Bash(
      R"({"command":"i=1; while [ $i -le 20 ]; do echo \"before-kill-$i\"; i=$((i+1)); done; sleep 30"})",
      "sync_to");
  CHECK_FALSE(out.success);
  CHECK(out.error.code == ErrorCode::kTimeout);
  CHECK(out.error_presentation == ToolErrorPresentation::kToolRenderedBody);
  CheckContainsAll(out.content, {"before-kill-1\n", "before-kill-20\n",
                                 "Command timed out after 0.15s"});
  const auto det = ParseBashDetails(out);
  CHECK(det.execution_stop == "timed_out");
  CHECK(det.truncated);
  REQUIRE(out.spilled_output_path.has_value());
  CHECK(det.spill_path == out.spilled_output_path);
  const auto spill = h.ReadSpill(*out.spilled_output_path);
  REQUIRE(spill.success);
  CHECK(spill.content.find("before-kill-10\n") != std::string::npos);
  CHECK_FALSE(h.pipeline.HasActiveBackgroundJobs());
}

TEST_CASE(
    "BashBackground reaps the running shell when the pipeline is destroyed") {
  EventLoop loop;
  pike::test::TempDir workspace, artifacts;
  const std::string pid_file = workspace.Path() + "/bg.pid";
  {
    ToolPipeline pipeline{loop,
                          {.workspace_root = workspace.Path(),
                           .bash = {.background_tasks_enabled = true,
                                    .background_launch_window = 100ms},
                           .artifacts_dir = artifacts.Path()}};
    const std::vector<ToolCallRequest> calls{
        {.id = "dtor_bg",
         .name = "bash",
         .arguments = "{\"command\":\"echo $$ > '" + pid_file +
                      "'; sleep 30\",\"background\":true}"}};
    const auto out = pike::test::ExecuteBatchSync(loop, pipeline, calls);
    REQUIRE(out.size() == 1U);
    REQUIRE(out[0].success);
    REQUIRE(pipeline.HasActiveBackgroundJobs());
  }
  const auto pid = ReadPidFile(pid_file);
  REQUIRE(pid.has_value());
  CHECK(WaitForPidDead(loop, *pid));
}

TEST_CASE(
    "BashBackground handles cancellation or destruction during the start "
    "notification") {
  EventLoop loop;
  pike::test::TempDir workspace, artifacts;
  const std::vector<ToolCallRequest> sleep_call{
      {.id = "reent_bg",
       .name = "bash",
       .arguments = R"({"command":"sleep 30","background":true})"}};

  SUBCASE("cancelling foreground calls leaves the new background job running") {
    std::unique_ptr<ToolPipeline> pipeline;
    pipeline = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{.workspace_root = workspace.Path(),
                                   .bash = {.background_tasks_enabled = true,
                                            .background_launch_window = 60ms},
                                   .artifacts_dir = artifacts.Path(),
                                   .background_job_started_observer =
                                       [&](const BackgroundJobSnapshot&) {
                                         (void)pipeline->CancelActive();
                                       }});
    const auto out = pike::test::ExecuteBatchSync(loop, *pipeline, sleep_call);
    REQUIRE(out.size() == 1U);
    REQUIRE(out[0].success);
    const auto det = ParseBashDetails(out[0]);
    CHECK(det.execution_stop == "detached");
    CHECK(det.job_id == std::optional<std::string>{"bg_1"});
    CHECK(pipeline->HasActiveBackgroundJobs());
    (void)pipeline->TerminateAllBackgroundJobsForTeardown(/*reset_ids=*/true);
  }

  for (const bool use_coro : {false, true}) {
    CAPTURE(use_coro);
    std::unique_ptr<ToolPipeline> pipeline;
    bool started_seen = false;
    std::optional<std::vector<pike::tools::ToolOutcome>> exec_out;
    pipeline = std::make_unique<ToolPipeline>(
        loop, ToolPipeline::Config{
                  .workspace_root = workspace.Path(),
                  .bash = {.background_tasks_enabled = true,
                           .background_launch_window = 60ms},
                  .artifacts_dir = artifacts.Path(),
                  .background_job_started_observer =
                      [&pipeline, &started_seen,
                       tag = std::string{"survives-reset-across-heap-capture"},
                       pad = std::array<std::uint64_t, 8>{}](
                          const BackgroundJobSnapshot&) {
                        (void)pad;
                        pipeline.reset();
                        started_seen = !tag.empty();
                      }});
    if (use_coro) {
      (void)pike::StartTask(loop, pipeline->ExecuteBatch(sleep_call),
                            [&](auto out) { exec_out = std::move(out); });
      REQUIRE(PumpUntil(
          loop,
          [&] { return started_seen && !pipeline && exec_out.has_value(); },
          3s));
      REQUIRE(exec_out->size() == 1U);
      CHECK_FALSE((*exec_out)[0].success);
      CHECK((*exec_out)[0].error.code == ErrorCode::kCancelled);
    } else {
      (void)pipeline->StartBatch(sleep_call, [](auto) {});
      REQUIRE(PumpUntil(loop, [&] { return started_seen && !pipeline; }, 3s));
    }
    REQUIRE(PumpLoopFor(loop, 50ms).has_value());
  }
}

TEST_CASE(
    "BashBackground settles every stop waiter when one destroys the pipeline") {
  EventLoop loop;
  pike::test::TempDir workspace, artifacts;
  auto pipeline = std::make_unique<ToolPipeline>(
      loop, ToolPipeline::Config{.workspace_root = workspace.Path(),
                                 .bash = {.background_tasks_enabled = true,
                                          .termination_grace = 100ms,
                                          .background_launch_window = 60ms},
                                 .artifacts_dir = artifacts.Path()});
  for (const char* id : {"td_bg1", "td_bg2"}) {
    CAPTURE(id);
    const std::vector<ToolCallRequest> c{
        {.id = id,
         .name = "bash",
         .arguments = R"({"command":"sleep 30","background":true})"}};
    const auto out = pike::test::ExecuteBatchSync(loop, *pipeline, c);
    REQUIRE(out.size() == 1U);
    REQUIRE(out[0].success);
  }
  REQUIRE(pipeline->ActiveBackgroundJobs().size() == 2U);

  int cancelled_waiters = 0;
  for (const char* job : {"bg_1", "bg_2"}) {
    (void)pike::StartTask(loop, pipeline->StopBackgroundJob(job),
                          [&](pike::Result<BackgroundJobCompleted> res) {
                            if (!res.has_value()) ++cancelled_waiters;
                            pipeline.reset();
                          });
  }
  CHECK(pipeline->TerminateAllBackgroundJobsForTeardown(/*reset_ids=*/true)
            .size() == 2U);
  CHECK(cancelled_waiters == 2);
  CHECK(pipeline == nullptr);
  REQUIRE(PumpLoopFor(loop, 50ms).has_value());
}
