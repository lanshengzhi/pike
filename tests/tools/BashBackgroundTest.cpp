#include "ToolsTestHelpers.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pike::test::ExecuteBatchSync;
using pike::tools::BackgroundJobCompleted;
using pike::tools::BackgroundJobSnapshot;
using pike::tools::ToolCallRequest;
using pike::tools::ToolErrorPresentation;
using pike::tools::ToolOutcome;
using pike::tools::ToolPipeline;

class TempDir {
 public:
  TempDir() {
    std::string tmpl = "/tmp/pike-bash-bg-XXXXXX";
    char* created = ::mkdtemp(tmpl.data());
    REQUIRE(created != nullptr);
    path_ = created;
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_{};
};

ToolOutcome RunTool(pike::EventLoop& loop, ToolPipeline& pipeline,
                    std::string id, std::string name, std::string args_json) {
  const std::vector<ToolCallRequest> calls{
      ToolCallRequest{.id = std::move(id),
                      .name = std::move(name),
                      .arguments = std::move(args_json)}};
  const std::vector<ToolOutcome> outcomes =
      ExecuteBatchSync(loop, pipeline, calls);
  REQUIRE(outcomes.size() == 1U);
  return outcomes[0];
}

glz::generic_u64 ParseJson(std::string_view text) {
  glz::generic_u64 doc{};
  REQUIRE(!glz::read_json(doc, text));
  REQUIRE(doc.is_object());
  return doc;
}

bool ContainsName(const std::vector<std::string>& names,
                  std::string_view target) {
  return std::find(names.begin(), names.end(), target) != names.end();
}

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  REQUIRE(in.good());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void PumpFor(pike::EventLoop& loop, pike::EventLoop::Milliseconds duration) {
  const pike::OpId op = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(duration, [&loop, op] { loop.Complete(op); });
  (void)loop.RunUntil(
      op, pike::EventLoop::Now() + duration + std::chrono::seconds{2});
}

bool PumpUntil(pike::EventLoop& loop, const std::function<bool()>& pred,
               std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const auto deadline = pike::EventLoop::Now() + timeout;
  while (!pred()) {
    const auto now = pike::EventLoop::Now();
    if (now >= deadline) {
      return false;
    }
    const auto remaining =
        std::chrono::duration_cast<pike::EventLoop::Milliseconds>(deadline -
                                                                  now);
    const auto step = std::min(remaining, pike::EventLoop::Milliseconds{10});
    const pike::OpId op = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(step, [&loop, op] { loop.Complete(op); });
    (void)loop.RunUntil(op, deadline);
  }
  return true;
}

}  // namespace

TEST_CASE("BashBackground: bash_stop tool exposure and schema gating") {
  pike::EventLoop loop;
  TempDir workspace;

  SUBCASE("background_tasks_enabled=false hides bash_stop everywhere") {
    ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
    CHECK_FALSE(pipeline.HasTool("bash_stop"));
    CHECK_FALSE(ContainsName(pipeline.AllToolNames(), "bash_stop"));
    CHECK_FALSE(ContainsName(pipeline.ActiveToolNames(), "bash_stop"));
    for (const auto& schema : pipeline.ToolSchemas()) {
      CHECK(schema.name != "bash_stop");
    }

    const ToolOutcome rejected =
        RunTool(loop, pipeline, "stop_off", "bash_stop", R"({"id":"bg_1"})");
    CHECK(rejected.success == false);
    CHECK(rejected.error.code == pike::ErrorCode::kToolValidationFailed);
    CHECK(rejected.error_presentation ==
          ToolErrorPresentation::kFrameworkPrefix);
  }

  SUBCASE("background_tasks_enabled=true exposes bash_stop with valid schema") {
    ToolPipeline pipeline{loop,
                          {.workspace_root = workspace.Path(),
                           .bash = {.background_tasks_enabled = true}}};
    CHECK(pipeline.HasTool("bash_stop"));
    CHECK(ContainsName(pipeline.AllToolNames(), "bash_stop"));
    CHECK(ContainsName(pipeline.ActiveToolNames(), "bash_stop"));

    std::string stop_schema;
    for (const auto& schema : pipeline.ToolSchemas()) {
      if (schema.name == "bash_stop") {
        stop_schema = schema.parameters_json;
      }
    }
    REQUIRE(!stop_schema.empty());
    const auto parsed = ParseJson(stop_schema);
    REQUIRE(parsed.contains("properties"));
    const auto& props = parsed["properties"];
    CHECK(props.contains("id"));
    CHECK(parsed["additionalProperties"].get_boolean() == false);

    const ToolOutcome empty_id =
        RunTool(loop, pipeline, "stop_empty", "bash_stop", R"({"id":"   "})");
    CHECK(empty_id.success == false);
    CHECK(empty_id.error.code == pike::ErrorCode::kToolValidationFailed);

    const ToolOutcome unknown = RunTool(loop, pipeline, "stop_unknown",
                                        "bash_stop", R"({"id":"bg_999"})");
    CHECK(unknown.success == false);
    CHECK(unknown.error.code == pike::ErrorCode::kNotFound);
    CHECK(unknown.error_presentation ==
          ToolErrorPresentation::kFrameworkPrefix);
  }
}

TEST_CASE(
    "BashBackground: foreground auto-detach, completion observer, and "
    "CancelActive isolation") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir artifacts;

  SUBCASE(
      "auto-detaches without killing, streams to spill, and notifies on "
      "completion") {
    std::vector<BackgroundJobSnapshot> started;
    std::vector<BackgroundJobCompleted> completed;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .default_timeout = std::chrono::milliseconds{120},
                },
            .artifacts_dir = artifacts.Path(),
            .background_job_started_observer =
                [&started](const BackgroundJobSnapshot& snap) {
                  started.push_back(snap);
                },
            .background_job_completed_observer =
                [&completed](const BackgroundJobCompleted& done) {
                  completed.push_back(done);
                },
        }};

    const ToolOutcome detached = RunTool(
        loop, pipeline, "call_auto_1", "bash",
        R"({"command":"echo before-detach; sleep 0.35; echo after-detach"})");
    REQUIRE(detached.success == true);
    CHECK(detached.content.find("before-detach") != std::string::npos);
    CHECK(detached.content.find("[Detached as background job bg_1 after ") !=
          std::string::npos);
    CHECK(detached.content.find("do not poll.") != std::string::npos);
    REQUIRE(detached.spilled_output_path.has_value());
    CHECK(std::filesystem::exists(*detached.spilled_output_path));
    CHECK(detached.content.find(*detached.spilled_output_path) !=
          std::string::npos);

    REQUIRE(detached.structured_json.has_value());
    const auto det = ParseJson(*detached.structured_json);
    CHECK_FALSE(det.contains("output"));
    CHECK(det["execution_stop"].get_string() == "detached");
    CHECK(det["job_id"].get_string() == "bg_1");
    CHECK(det["spill_path"].get_string() == *detached.spilled_output_path);

    REQUIRE(pipeline.HasActiveBackgroundJobs());
    const auto active = pipeline.ActiveBackgroundJobs();
    REQUIRE(active.size() == 1U);
    CHECK(active[0].job_id == "bg_1");
    CHECK(active[0].tool_call_id == "call_auto_1");
    CHECK(active[0].running == true);
    CHECK(active[0].auto_backgrounded == true);
    CHECK(active[0].spill_path == detached.spilled_output_path);
    REQUIRE(started.size() == 1U);
    CHECK(started[0].job_id == "bg_1");

    // Wait for natural completion on EventLoop.
    REQUIRE(PumpUntil(loop, [&] { return !completed.empty(); }));
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
    CHECK(pipeline.ActiveBackgroundJobs().empty());

    REQUIRE(completed.size() == 1U);
    CHECK(completed[0].summary.job_id == "bg_1");
    CHECK(completed[0].summary.tool_call_id == "call_auto_1");
    CHECK(completed[0].summary.execution_stop == "exited");
    REQUIRE(completed[0].summary.exit_code.has_value());
    CHECK(*completed[0].summary.exit_code == 0);
    CHECK(completed[0].summary.success == true);
    CHECK(completed[0].summary.stopped_by_request == false);
    CHECK(completed[0].rendered_output.find("before-detach") !=
          std::string::npos);
    CHECK(completed[0].rendered_output.find("after-detach") !=
          std::string::npos);
    REQUIRE(completed[0].summary.spill_path.has_value());
    const std::string spill_text = ReadFile(*completed[0].summary.spill_path);
    CHECK(spill_text.find("before-detach\n") != std::string::npos);
    CHECK(spill_text.find("after-detach\n") != std::string::npos);

    REQUIRE(!completed[0].summary.details_json.empty());
    const auto done_det = ParseJson(completed[0].summary.details_json);
    CHECK_FALSE(done_det.contains("output"));
    CHECK(done_det["execution_stop"].get_string() == "exited");
    CHECK(done_det["job_id"].get_string() == "bg_1");
    CHECK(done_det["exit_code"].as<std::int64_t>() == 0);
  }

  SUBCASE(
      "CancelActive cancels foreground bash ONLY and spares detached bg "
      "jobs") {
    std::vector<BackgroundJobCompleted> completed;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .default_timeout = std::chrono::milliseconds{100},
                    .termination_grace = std::chrono::milliseconds{150},
                    .interrupt_settle_wait = std::chrono::milliseconds{100},
                },
            .artifacts_dir = artifacts.Path(),
            .background_job_completed_observer =
                [&completed](const BackgroundJobCompleted& done) {
                  completed.push_back(done);
                },
        }};

    // 1. Detach bg_1 via auto-backgrounding.
    const ToolOutcome bg1 =
        RunTool(loop, pipeline, "bg_1_call", "bash",
                R"({"command":"echo bg1-start; sleep 0.5; echo bg1-done"})");
    REQUIRE(bg1.success == true);
    REQUIRE(pipeline.HasActiveBackgroundJobs());

    // 2. Start a second foreground bash call with a longer yield threshold,
    //    then call CancelActive() mid-flight.
    std::optional<std::vector<ToolOutcome>> fg_outcomes;
    const std::vector<ToolCallRequest> fg_calls{ToolCallRequest{
        .id = "fg_cancel_call",
        .name = "bash",
        .arguments = R"({"command":"echo fg-start; sleep 10","timeout":30})"}};
    (void)pipeline.StartBatch(fg_calls,
                              [&fg_outcomes](std::vector<ToolOutcome> out) {
                                fg_outcomes = std::move(out);
                              });
    const pike::OpId cancel_op = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{80}, [&loop, &pipeline, cancel_op] {
          const std::size_t cancelled = pipeline.CancelActive();
          CHECK(cancelled >= 1U);
          loop.Complete(cancel_op);
        });
    (void)loop.RunUntil(cancel_op,
                        pike::EventLoop::Now() + std::chrono::seconds{2});
    REQUIRE(PumpUntil(loop, [&] { return fg_outcomes.has_value(); }));
    REQUIRE(fg_outcomes->size() == 1U);
    CHECK((*fg_outcomes)[0].success == false);
    CHECK((*fg_outcomes)[0].error.code == pike::ErrorCode::kCancelled);

    // bg_1 MUST STILL be running and finish naturally with exit_code 0!
    REQUIRE(PumpUntil(loop, [&] { return !completed.empty(); }));
    REQUIRE(completed.size() == 1U);
    CHECK(completed[0].summary.job_id == "bg_1");
    CHECK(completed[0].summary.execution_stop == "exited");
    REQUIRE(completed[0].summary.exit_code.has_value());
    CHECK(*completed[0].summary.exit_code == 0);
    CHECK(completed[0].rendered_output.find("bg1-done") != std::string::npos);
  }
}

TEST_CASE(
    "BashBackground: explicit background launch window, quiet daemons, and "
    "hard deadlines") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir artifacts;

  SUBCASE(
      "fast exit and fast failure within launch window return "
      "synchronously with no job") {
    std::vector<BackgroundJobSnapshot> started;
    std::vector<BackgroundJobCompleted> completed;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .background_launch_window = std::chrono::milliseconds{300},
                },
            .artifacts_dir = artifacts.Path(),
            .background_job_started_observer =
                [&started](const BackgroundJobSnapshot& s) {
                  started.push_back(s);
                },
            .background_job_completed_observer =
                [&completed](const BackgroundJobCompleted& c) {
                  completed.push_back(c);
                },
        }};

    const ToolOutcome fast_ok =
        RunTool(loop, pipeline, "bg_fast_ok", "bash",
                R"({"command":"echo quick-ok","background":true})");
    REQUIRE(fast_ok.success == true);
    CHECK(fast_ok.content == "quick-ok\n");
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
    CHECK(started.empty());
    CHECK(completed.empty());

    const ToolOutcome fast_fail =
        RunTool(loop, pipeline, "bg_fast_fail", "bash",
                R"({"command":"echo bad-cmd; exit 3","background":true})");
    CHECK(fast_fail.success == false);
    CHECK(fast_fail.error_presentation ==
          ToolErrorPresentation::kToolRenderedBody);
    CHECK(fast_fail.content == "bad-cmd\nCommand exited with code 3");
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
    CHECK(started.empty());
    CHECK(completed.empty());

    const ToolOutcome fast_sig =
        RunTool(loop, pipeline, "bg_fast_sig", "bash",
                R"({"command":"echo dying; kill -9 $$","background":true})");
    CHECK(fast_sig.success == false);
    CHECK(fast_sig.error_presentation ==
          ToolErrorPresentation::kToolRenderedBody);
    CHECK(fast_sig.content.find("Command terminated by signal SIGKILL (137)") !=
          std::string::npos);
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
    CHECK(started.empty());
    CHECK(completed.empty());
  }

  SUBCASE(
      "surviving background command and quiet daemon detach cleanly as "
      "bg_1 and bg_2") {
    std::vector<BackgroundJobCompleted> completed;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .background_launch_window = std::chrono::milliseconds{120},
                },
            .artifacts_dir = artifacts.Path(),
            .background_job_completed_observer =
                [&completed](const BackgroundJobCompleted& c) {
                  completed.push_back(c);
                },
        }};

    const ToolOutcome bg1 = RunTool(
        loop, pipeline, "bg_live_1", "bash",
        R"({"command":"echo started-bg1; sleep 0.35; echo finished-bg1","background":true})");
    REQUIRE(bg1.success == true);
    CHECK(bg1.content.find("started-bg1") != std::string::npos);
    CHECK(bg1.content.find("[Detached as background job bg_1;") !=
          std::string::npos);
    CHECK(bg1.content.find("after ") == std::string::npos);
    REQUIRE(bg1.structured_json.has_value());
    const auto det1 = ParseJson(*bg1.structured_json);
    CHECK(det1["execution_stop"].get_string() == "detached");
    CHECK(det1["job_id"].get_string() == "bg_1");

    // Quiet daemon closes stdout/stderr immediately while shell stays alive.
    const ToolOutcome bg2 = RunTool(
        loop, pipeline, "bg_quiet_2", "bash",
        R"({"command":"exec >/dev/null 2>&1; sleep 0.4","background":true})");
    REQUIRE(bg2.success == true);
    CHECK(bg2.content.find("[Detached as background job bg_2;") !=
          std::string::npos);
    REQUIRE(bg2.structured_json.has_value());
    const auto det2 = ParseJson(*bg2.structured_json);
    CHECK(det2["execution_stop"].get_string() == "detached");
    CHECK(det2["job_id"].get_string() == "bg_2");

    const auto active = pipeline.ActiveBackgroundJobs();
    REQUIRE(active.size() == 2U);
    CHECK(active[0].job_id == "bg_1");
    CHECK(active[0].auto_backgrounded == false);
    CHECK(active[1].job_id == "bg_2");
    CHECK(active[1].auto_backgrounded == false);

    REQUIRE(PumpUntil(loop, [&] { return completed.size() == 2U; }));
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
    for (const auto& c : completed) {
      CHECK(c.summary.execution_stop == "exited");
      REQUIRE(c.summary.exit_code.has_value());
      CHECK(*c.summary.exit_code == 0);
      CHECK(c.summary.success == true);
    }
  }

  SUBCASE("explicit timeout with background=true enforces hard deadline") {
    std::vector<BackgroundJobCompleted> completed;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .termination_grace = std::chrono::milliseconds{100},
                    .background_launch_window = std::chrono::milliseconds{80},
                },
            .artifacts_dir = artifacts.Path(),
            .background_job_completed_observer =
                [&completed](const BackgroundJobCompleted& c) {
                  completed.push_back(c);
                },
        }};

    const ToolOutcome detached = RunTool(
        loop, pipeline, "bg_hard_to", "bash",
        R"({"command":"echo running; sleep 30","background":true,"timeout":0.25})");
    REQUIRE(detached.success == true);
    CHECK(detached.content.find("[Detached as background job bg_1;") !=
          std::string::npos);

    REQUIRE(PumpUntil(loop, [&] { return !completed.empty(); }));
    REQUIRE(completed.size() == 1U);
    CHECK(completed[0].summary.job_id == "bg_1");
    CHECK(completed[0].summary.execution_stop == "timed_out");
    CHECK(completed[0].summary.success == false);
    CHECK(completed[0].summary.stopped_by_request == false);
    CHECK(completed[0].rendered_output.find("Command timed out after 0.25s") !=
          std::string::npos);
    REQUIRE(!completed[0].summary.details_json.empty());
    const auto det = ParseJson(completed[0].summary.details_json);
    CHECK_FALSE(det.contains("output"));
    CHECK(det["execution_stop"].get_string() == "timed_out");
    CHECK(det["job_id"].get_string() == "bg_1");

    // Explicit timeout shorter than launch window times out synchronously
    // without creating a detached background job.
    const ToolOutcome fast_to =
        RunTool(loop, pipeline, "bg_fast_to", "bash",
                R"({"command":"sleep 30","background":true,"timeout":0.03})");
    CHECK_FALSE(fast_to.success);
    CHECK(fast_to.error.code == pike::ErrorCode::kTimeout);
    CHECK(fast_to.content.find("Command timed out after 0.03s") !=
          std::string::npos);
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
    CHECK(completed.size() == 1U);
  }
}

TEST_CASE(
    "BashBackground: bash_stop graceful escalation, already-finished, "
    "OrphanedPipe, and session teardown seams") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir artifacts;

  SUBCASE(
      "bash_stop gracefully stops SIGTERM-handling job and escalates "
      "SIGTERM-ignoring job to SIGKILL") {
    std::vector<BackgroundJobCompleted> completed;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .termination_grace = std::chrono::milliseconds{200},
                    .background_launch_window = std::chrono::milliseconds{100},
                },
            .artifacts_dir = artifacts.Path(),
            .background_job_completed_observer =
                [&completed](const BackgroundJobCompleted& c) {
                  completed.push_back(c);
                },
        }};

    // Job 1 traps SIGTERM, prints a graceful shutdown line, and exits.
    const ToolOutcome bg1 = RunTool(
        loop, pipeline, "bg_graceful", "bash",
        R"({"command":"trap 'echo caught-term; exit 0' TERM; echo ready-1; while true; do sleep 0.05; done","background":true})");
    REQUIRE(bg1.success == true);
    REQUIRE(pipeline.HasActiveBackgroundJobs());

    const ToolOutcome stop1 =
        RunTool(loop, pipeline, "stop_1", "bash_stop", R"({"id":"bg_1"})");
    REQUIRE(stop1.success == true);
    CHECK(stop1.content.find("ready-1") != std::string::npos);
    CHECK(stop1.content.find("caught-term") != std::string::npos);
    CHECK(stop1.content.find("Background job bg_1 stopped") !=
          std::string::npos);
    REQUIRE(stop1.structured_json.has_value());
    const auto det1 = ParseJson(*stop1.structured_json);
    CHECK_FALSE(det1.contains("output"));
    CHECK(det1["job_id"].get_string() == "bg_1");
    CHECK(det1["execution_stop"].get_string() == "aborted");
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
    REQUIRE(completed.size() == 1U);
    CHECK(completed[0].summary.stopped_by_request == true);

    // Job 2 ignores SIGTERM; must escalate to SIGKILL after grace window.
    const ToolOutcome bg2 = RunTool(
        loop, pipeline, "bg_stubborn", "bash",
        R"({"command":"trap '' TERM; echo stubborn-ready; sleep 30","background":true})");
    REQUIRE(bg2.success == true);
    const auto stop_start = pike::EventLoop::Now();
    const ToolOutcome stop2 =
        RunTool(loop, pipeline, "stop_2", "bash_stop", R"({"id":"bg_2"})");
    const auto stop_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            pike::EventLoop::Now() - stop_start);
    REQUIRE(stop2.success == true);
    CHECK(stop2.content.find("stubborn-ready") != std::string::npos);
    CHECK(stop2.content.find("Background job bg_2 stopped") !=
          std::string::npos);
    CHECK(stop_elapsed.count() >= 150);
    CHECK(stop_elapsed.count() < 3000);
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
  }

  SUBCASE(
      "bash_stop on already-finished job returns concise summary and "
      "details") {
    std::vector<BackgroundJobCompleted> completed;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .background_launch_window = std::chrono::milliseconds{80},
                },
            .artifacts_dir = artifacts.Path(),
            .background_job_completed_observer =
                [&completed](const BackgroundJobCompleted& c) {
                  completed.push_back(c);
                },
        }};

    const ToolOutcome bg1 = RunTool(
        loop, pipeline, "bg_done_soon", "bash",
        R"({"command":"sleep 0.2; echo finished-ok","background":true})");
    REQUIRE(bg1.success == true);
    REQUIRE(PumpUntil(loop, [&] { return !completed.empty(); }));
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());

    const ToolOutcome stop_done = RunTool(loop, pipeline, "stop_already_done",
                                          "bash_stop", R"({"id":"bg_1"})");
    REQUIRE(stop_done.success == true);
    CHECK(stop_done.content.find("Background job bg_1 already finished") !=
          std::string::npos);
    CHECK(stop_done.content.find("exited with code 0") != std::string::npos);
    REQUIRE(stop_done.structured_json.has_value());
    const auto det = ParseJson(*stop_done.structured_json);
    CHECK_FALSE(det.contains("output"));
    CHECK(det["job_id"].get_string() == "bg_1");
    CHECK(det["execution_stop"].get_string() == "exited");
    CHECK(det["exit_code"].as<std::int64_t>() == 0);
  }

  SUBCASE(
      "OrphanedPipe inside detached background job completes within drain "
      "window and notifies observer") {
    std::vector<BackgroundJobCompleted> completed;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .orphan_pipe_drain = std::chrono::milliseconds{150},
                    .background_launch_window = std::chrono::milliseconds{80},
                },
            .artifacts_dir = artifacts.Path(),
            .background_job_completed_observer =
                [&completed](const BackgroundJobCompleted& c) {
                  completed.push_back(c);
                },
        }};

    const auto start = pike::EventLoop::Now();
    const ToolOutcome bg1 = RunTool(
        loop, pipeline, "bg_orphan_ok", "bash",
        R"({"command":"sleep 0.18; echo bg-orphan-ok; sleep 60 &","background":true})");
    REQUIRE(bg1.success == true);
    REQUIRE(PumpUntil(
        loop, [&] { return completed.size() == 1U; }, std::chrono::seconds{3}));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        pike::EventLoop::Now() - start);
    CHECK(elapsed.count() < 2500);
    CHECK(completed[0].summary.job_id == "bg_1");
    CHECK(completed[0].summary.execution_stop == "orphaned_pipe");
    REQUIRE(completed[0].summary.exit_code.has_value());
    CHECK(*completed[0].summary.exit_code == 0);
    CHECK(completed[0].summary.orphaned_processes_killed == true);
    CHECK(completed[0].summary.success == true);
    CHECK(completed[0].rendered_output.find("bg-orphan-ok") !=
          std::string::npos);
    REQUIRE(!completed[0].summary.details_json.empty());
    const auto det1 = ParseJson(completed[0].summary.details_json);
    CHECK(det1["execution_stop"].get_string() == "orphaned_pipe");
    CHECK(det1["orphaned_processes_killed"].get_boolean() == true);

    // Non-zero exit with orphaned pipe descendant.
    const ToolOutcome bg2 = RunTool(
        loop, pipeline, "bg_orphan_fail", "bash",
        R"({"command":"sleep 0.18; echo bg-orphan-fail; sleep 60 & exit 2","background":true})");
    REQUIRE(bg2.success == true);
    REQUIRE(PumpUntil(
        loop, [&] { return completed.size() == 2U; }, std::chrono::seconds{3}));
    CHECK(completed[1].summary.job_id == "bg_2");
    CHECK(completed[1].summary.execution_stop == "orphaned_pipe");
    REQUIRE(completed[1].summary.exit_code.has_value());
    CHECK(*completed[1].summary.exit_code == 2);
    CHECK(completed[1].summary.orphaned_processes_killed == true);
    CHECK(completed[1].summary.success == false);
  }

  SUBCASE(
      "StopBackgroundJob, StopAllBackgroundJobs, and "
      "TerminateAllBackgroundJobsForTeardown seams") {
    std::vector<BackgroundJobCompleted> completed;
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .termination_grace = std::chrono::milliseconds{100},
                    .background_launch_window = std::chrono::milliseconds{60},
                },
            .artifacts_dir = artifacts.Path(),
            .background_job_completed_observer =
                [&completed](const BackgroundJobCompleted& c) {
                  completed.push_back(c);
                },
        }};

    REQUIRE(RunTool(loop, pipeline, "s1", "bash",
                    R"({"command":"sleep 30","background":true})")
                .success);
    REQUIRE(RunTool(loop, pipeline, "s2", "bash",
                    R"({"command":"sleep 30","background":true})")
                .success);
    REQUIRE(pipeline.ActiveBackgroundJobs().size() == 2U);

    // StopAllBackgroundJobs gracefully stops both and returns completions.
    std::optional<std::vector<BackgroundJobCompleted>> stopped_all;
    const pike::AsyncOp stop_all_op = pike::StartTask(
        loop, pipeline.StopAllBackgroundJobs(),
        [&stopped_all](std::vector<BackgroundJobCompleted> res) {
          stopped_all = std::move(res);
        });
    if (!stopped_all.has_value()) {
      (void)loop.RunUntil(stop_all_op.op,
                          pike::EventLoop::Now() + std::chrono::seconds{3});
    }
    REQUIRE(stopped_all.has_value());
    CHECK(stopped_all->size() == 2U);
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());

    // Start one more job, then run TerminateAllBackgroundJobsForTeardown(true).
    const std::size_t completed_before_teardown = completed.size();
    REQUIRE(RunTool(loop, pipeline, "s3", "bash",
                    R"({"command":"sleep 30","background":true})")
                .success);
    REQUIRE(pipeline.ActiveBackgroundJobs().size() == 1U);
    CHECK(pipeline.ActiveBackgroundJobs()[0].job_id == "bg_3");

    const auto terminated =
        pipeline.TerminateAllBackgroundJobsForTeardown(/*reset_ids=*/true);
    REQUIRE(terminated.size() == 1U);
    CHECK(terminated[0].job_id == "bg_3");
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());

    // Pump briefly to ensure torn-down job does NOT fire stale observer.
    PumpFor(loop, pike::EventLoop::Milliseconds{150});
    CHECK(completed.size() == completed_before_teardown);

    // Monotonic IDs reset back to bg_1 after teardown reset.
    const ToolOutcome fresh =
        RunTool(loop, pipeline, "s4", "bash",
                R"({"command":"sleep 30","background":true})");
    REQUIRE(fresh.success == true);
    CHECK(fresh.content.find("bg_1") != std::string::npos);

    // Single StopBackgroundJob seam.
    std::optional<pike::Result<BackgroundJobCompleted>> single_stop;
    const pike::AsyncOp stop_one_op = pike::StartTask(
        loop, pipeline.StopBackgroundJob("bg_1"),
        [&single_stop](pike::Result<BackgroundJobCompleted> res) {
          single_stop = std::move(res);
        });
    if (!single_stop.has_value()) {
      (void)loop.RunUntil(stop_one_op.op,
                          pike::EventLoop::Now() + std::chrono::seconds{3});
    }
    REQUIRE(single_stop.has_value());
    REQUIRE(single_stop->has_value());
    CHECK((*single_stop)->summary.job_id == "bg_1");
    CHECK((*single_stop)->summary.stopped_by_request == true);
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
  }
}

TEST_CASE(
    "BashBackground: concurrency cap pre-spawn rejection, auto-detach "
    "fallback, and disabled mode") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir artifacts;

  SUBCASE(
      "enforces cap pre-spawn on background=true and falls back "
      "synchronously on auto-detach overflow") {
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .default_timeout = std::chrono::milliseconds{100},
                    .termination_grace = std::chrono::milliseconds{100},
                    .background_launch_window = std::chrono::milliseconds{60},
                    .max_background_jobs = 2U,
                },
            .artifacts_dir = artifacts.Path(),
        }};

    REQUIRE(RunTool(loop, pipeline, "cap_1", "bash",
                    R"({"command":"sleep 30","background":true})")
                .success);
    REQUIRE(RunTool(loop, pipeline, "cap_2", "bash",
                    R"({"command":"sleep 30","background":true})")
                .success);
    REQUIRE(pipeline.ActiveBackgroundJobs().size() == 2U);

    // 3rd explicit background: true must fail pre-spawn without executing.
    const std::string marker = workspace.Path() + "/should-not-exist";
    const ToolOutcome rejected =
        RunTool(loop, pipeline, "cap_3_reject", "bash",
                "{\"command\":\"touch '" + marker +
                    "'; sleep 30\",\"background\":true}");
    CHECK(rejected.success == false);
    CHECK(rejected.error_presentation ==
          ToolErrorPresentation::kFrameworkPrefix);
    CHECK(rejected.error.message.find(
              "too many running background jobs (max 2)") != std::string::npos);
    CHECK(rejected.error.message.find("bash_stop") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(marker));
    CHECK(pipeline.ActiveBackgroundJobs().size() == 2U);

    // Foreground bash hitting yield threshold at cap falls back cleanly to
    // synchronous TimedOut with explicit notice.
    const ToolOutcome overflow =
        RunTool(loop, pipeline, "cap_fg_fallback", "bash",
                R"({"command":"echo cap-partial; sleep 30"})");
    CHECK(overflow.success == false);
    CHECK(overflow.error.code == pike::ErrorCode::kTimeout);
    CHECK(overflow.error_presentation ==
          ToolErrorPresentation::kToolRenderedBody);
    CHECK(overflow.content.find("cap-partial") != std::string::npos);
    CHECK(overflow.content.find("maximum of 2 running background jobs") !=
          std::string::npos);
    CHECK(overflow.content.find("Command timed out after 0.1s") !=
          std::string::npos);
    REQUIRE(overflow.structured_json.has_value());
    const auto det = ParseJson(*overflow.structured_json);
    CHECK_FALSE(det.contains("output"));
    CHECK(det["execution_stop"].get_string() == "timed_out");
    CHECK(pipeline.ActiveBackgroundJobs().size() == 2U);

    // Stopping one job frees a slot so a new background job succeeds as bg_3.
    const ToolOutcome stopped =
        RunTool(loop, pipeline, "cap_stop_1", "bash_stop", R"({"id":"bg_1"})");
    REQUIRE(stopped.success == true);
    CHECK(pipeline.ActiveBackgroundJobs().size() == 1U);

    const ToolOutcome bg3 =
        RunTool(loop, pipeline, "cap_3_ok", "bash",
                R"({"command":"sleep 30","background":true})");
    REQUIRE(bg3.success == true);
    CHECK(bg3.content.find("bg_3") != std::string::npos);
    CHECK(pipeline.ActiveBackgroundJobs().size() == 2U);

    // Pipeline destructor cleans up remaining background jobs cleanly.
    const auto remaining =
        pipeline.TerminateAllBackgroundJobsForTeardown(/*reset_ids=*/true);
    CHECK(remaining.size() == 2U);
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
  }

  SUBCASE("background_tasks_enabled=false keeps synchronous kill-on-timeout") {
    ToolPipeline pipeline{
        loop,
        {
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = false,
                    .default_timeout = std::chrono::milliseconds{150},
                    .termination_grace = std::chrono::milliseconds{100},
                    .max_output_lines = 4U,
                },
            .artifacts_dir = artifacts.Path(),
            .bash_session_env = {.session_id = "sess-sync-to"},
        }};

    const ToolOutcome timed_out = RunTool(
        loop, pipeline, "sync_to", "bash",
        R"({"command":"i=1; while [ $i -le 20 ]; do echo \"before-kill-$i\"; i=$((i+1)); done; sleep 30"})");
    CHECK(timed_out.success == false);
    CHECK(timed_out.error.code == pike::ErrorCode::kTimeout);
    CHECK(timed_out.error_presentation ==
          ToolErrorPresentation::kToolRenderedBody);
    CHECK(timed_out.content.find("before-kill-1\n") != std::string::npos);
    CHECK(timed_out.content.find("before-kill-20\n") != std::string::npos);
    CHECK(timed_out.content.find("Command timed out after 0.15s") !=
          std::string::npos);
    REQUIRE(timed_out.spilled_output_path.has_value());
    std::error_code ec;
    CHECK(std::filesystem::exists(*timed_out.spilled_output_path, ec));
    CHECK(ReadFile(*timed_out.spilled_output_path).find("before-kill-10\n") !=
          std::string::npos);
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
  }

  SUBCASE(
      "ToolPipeline destructor immediately terminates running background "
      "jobs") {
    const std::string pid_file = workspace.Path() + "/bg.pid";
    {
      ToolPipeline pipeline{loop,
                            {
                                .workspace_root = workspace.Path(),
                                .bash =
                                    {
                                        .background_tasks_enabled = true,
                                        .background_launch_window =
                                            std::chrono::milliseconds{100},
                                    },
                                .artifacts_dir = artifacts.Path(),
                            }};
      const ToolOutcome bg = RunTool(loop, pipeline, "dtor_bg", "bash",
                                     "{\"command\":\"echo $$ > '" + pid_file +
                                         "'; sleep 30\",\"background\":true}");
      REQUIRE(bg.success == true);
      REQUIRE(pipeline.HasActiveBackgroundJobs());
    }
    // Pump briefly to let reactor reap the killed child.
    PumpFor(loop, pike::EventLoop::Milliseconds{100});
    REQUIRE(std::filesystem::exists(pid_file));
    const std::string pid_str = ReadFile(pid_file);
    int pid = 0;
    const auto [ptr, ec] =
        std::from_chars(pid_str.data(), pid_str.data() + pid_str.size(), pid);
    (void)ptr;
    REQUIRE(ec == std::errc{});
    REQUIRE(pid > 1);
    // Process must no longer exist (ESRCH).
    CHECK((::kill(pid, 0) != 0 && errno == ESRCH));
  }

  SUBCASE(
      "Re-entrancy: destroying or cancelling ToolPipeline inside "
      "background_job_started_observer during detach is safe") {
    // Case A: observer cancels active foreground ops synchronously when the
    // job detaches; the newly detached background job must stay alive.
    {
      std::unique_ptr<ToolPipeline> pipeline;
      pipeline = std::make_unique<ToolPipeline>(
          loop,
          ToolPipeline::Config{
              .workspace_root = workspace.Path(),
              .bash =
                  {
                      .background_tasks_enabled = true,
                      .background_launch_window = std::chrono::milliseconds{60},
                  },
              .artifacts_dir = artifacts.Path(),
              .background_job_started_observer =
                  [&](const BackgroundJobSnapshot&) {
                    (void)pipeline->CancelActive();
                  },
          });
      const ToolOutcome bg =
          RunTool(loop, *pipeline, "reent_cancel", "bash",
                  R"({"command":"sleep 30","background":true})");
      REQUIRE(bg.success == true);
      CHECK(bg.content.find("Detached as background job bg_1") !=
            std::string::npos);
      CHECK(pipeline->HasActiveBackgroundJobs());
      (void)pipeline->TerminateAllBackgroundJobsForTeardown(/*reset_ids=*/true);
    }

    // Case B: observer destroys ToolPipeline synchronously on detach (both
    // `StartBatch` and `ExecuteBatch`, touching non-SBO captured state after
    // `pipeline.reset()`).
    {
      std::unique_ptr<ToolPipeline> pipeline;
      bool started_seen = false;
      std::string post_reset_tag = "survives-reset-across-heap-capture";
      pipeline = std::make_unique<ToolPipeline>(
          loop,
          ToolPipeline::Config{
              .workspace_root = workspace.Path(),
              .bash =
                  {
                      .background_tasks_enabled = true,
                      .background_launch_window = std::chrono::milliseconds{60},
                  },
              .artifacts_dir = artifacts.Path(),
              .background_job_started_observer =
                  [&pipeline, &started_seen, tag = post_reset_tag,
                   pad = std::array<std::uint64_t, 8>{}](
                      const BackgroundJobSnapshot&) {
                    (void)pad;
                    pipeline.reset();
                    started_seen = !tag.empty();
                  },
          });
      const std::vector<ToolCallRequest> calls{
          ToolCallRequest{
              .id = "reent_dtor_start",
              .name = "bash",
              .arguments = R"({"command":"sleep 30","background":true})",
          },
      };
      (void)pipeline->StartBatch(calls, [](std::vector<ToolOutcome>) {});
      REQUIRE(PumpUntil(
          loop, [&] { return started_seen && pipeline == nullptr; },
          std::chrono::seconds{3}));
      PumpFor(loop, pike::EventLoop::Milliseconds{50});
    }

    {
      std::unique_ptr<ToolPipeline> pipeline;
      bool started_seen = false;
      std::optional<std::vector<ToolOutcome>> exec_outcomes;
      pipeline = std::make_unique<ToolPipeline>(
          loop,
          ToolPipeline::Config{
              .workspace_root = workspace.Path(),
              .bash =
                  {
                      .background_tasks_enabled = true,
                      .background_launch_window = std::chrono::milliseconds{60},
                  },
              .artifacts_dir = artifacts.Path(),
              .background_job_started_observer =
                  [&pipeline, &started_seen,
                   tag = std::string{"survives-execute-batch-reset"},
                   pad = std::array<std::uint64_t, 8>{}](
                      const BackgroundJobSnapshot&) {
                    (void)pad;
                    pipeline.reset();
                    started_seen = !tag.empty();
                  },
          });
      const std::vector<ToolCallRequest> calls{
          ToolCallRequest{
              .id = "reent_dtor_exec",
              .name = "bash",
              .arguments = R"({"command":"sleep 30","background":true})",
          },
      };
      const pike::AsyncOp op =
          pike::StartTask(loop, pipeline->ExecuteBatch(calls),
                          [&](std::vector<ToolOutcome> out) {
                            exec_outcomes = std::move(out);
                          });
      (void)op;
      REQUIRE(PumpUntil(
          loop,
          [&] {
            return started_seen && pipeline == nullptr &&
                   exec_outcomes.has_value();
          },
          std::chrono::seconds{3}));
      REQUIRE(exec_outcomes->size() == 1U);
      CHECK_FALSE((*exec_outcomes)[0].success);
      CHECK((*exec_outcomes)[0].error.code == pike::ErrorCode::kCancelled);
      PumpFor(loop, pike::EventLoop::Milliseconds{50});
    }
  }

  SUBCASE(
      "Re-entrancy: destroying ToolPipeline from a StopBackgroundJob waiter "
      "during TerminateAllBackgroundJobsForTeardown cancels all jobs safely") {
    std::unique_ptr<ToolPipeline> pipeline = std::make_unique<ToolPipeline>(
        loop,
        ToolPipeline::Config{
            .workspace_root = workspace.Path(),
            .bash =
                {
                    .background_tasks_enabled = true,
                    .termination_grace = std::chrono::milliseconds{100},
                    .background_launch_window = std::chrono::milliseconds{60},
                },
            .artifacts_dir = artifacts.Path(),
        });
    REQUIRE(RunTool(loop, *pipeline, "td_bg1", "bash",
                    R"({"command":"sleep 30","background":true})")
                .success);
    REQUIRE(RunTool(loop, *pipeline, "td_bg2", "bash",
                    R"({"command":"sleep 30","background":true})")
                .success);
    REQUIRE(pipeline->ActiveBackgroundJobs().size() == 2U);

    // Attach stop waiters to both jobs; first waiter callback destroys the
    // pipeline synchronously during teardown.
    int cancelled_waiters = 0;
    const pike::AsyncOp stop1 =
        pike::StartTask(loop, pipeline->StopBackgroundJob("bg_1"),
                        [&](pike::Result<BackgroundJobCompleted> res) {
                          if (!res.has_value()) {
                            ++cancelled_waiters;
                          }
                          pipeline.reset();
                        });
    const pike::AsyncOp stop2 =
        pike::StartTask(loop, pipeline->StopBackgroundJob("bg_2"),
                        [&](pike::Result<BackgroundJobCompleted> res) {
                          if (!res.has_value()) {
                            ++cancelled_waiters;
                          }
                          pipeline.reset();
                        });
    (void)stop1;
    (void)stop2;

    const auto terminated =
        pipeline->TerminateAllBackgroundJobsForTeardown(/*reset_ids=*/true);
    CHECK(terminated.size() == 2U);
    CHECK(cancelled_waiters == 2);
    CHECK(pipeline == nullptr);
    PumpFor(loop, pike::EventLoop::Milliseconds{50});
  }
}
