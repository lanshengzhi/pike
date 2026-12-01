#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "SessionTestFixture.hpp"
#include <pike/ai/MockAdapter.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/UniqueFd.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ToolCall;
using pike::session::ActiveBackgroundJob;
using pike::session::BackgroundJobFinished;
using pike::session::BackgroundJobStarted;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RunFinished;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;

class TempWorkspace {
 public:
  TempWorkspace() {
    std::error_code ec;
    const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
    const std::string suffix =
        std::to_string(::getpid()) + "-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count());
    path_ = (base / ("pike-bg-session-test-" + suffix)).string();
    std::filesystem::create_directories(path_, ec);
  }

  ~TempWorkspace() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }

  TempWorkspace(const TempWorkspace&) = delete;
  TempWorkspace& operator=(const TempWorkspace&) = delete;

  [[nodiscard]] const std::string& Path() const noexcept { return path_; }

 private:
  std::string path_{};
};

ToolCall MakeToolCall(std::string id, std::string name, std::string args) {
  return ToolCall{
      .index = 0,
      .id = std::move(id),
      .name = std::move(name),
      .arguments = std::move(args),
  };
}

pike::tools::ToolPipeline::Config MakeBgPipelineConfig(
    const std::string& workspace_root, const std::string& artifacts_dir) {
  pike::tools::ToolPipeline::Config cfg{};
  cfg.workspace_root = workspace_root;
  cfg.artifacts_dir = artifacts_dir;
  cfg.bash.background_tasks_enabled = true;
  cfg.bash.default_timeout = std::chrono::milliseconds{150};
  cfg.bash.background_launch_window = std::chrono::milliseconds{60};
  cfg.bash.termination_grace = std::chrono::milliseconds{150};
  cfg.bash.interrupt_settle_wait = std::chrono::milliseconds{100};
  return cfg;
}

template <typename Pred>
bool PumpUntil(pike::EventLoop& loop, Pred pred,
               std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  const auto deadline = pike::EventLoop::Now() + timeout;
  while (!pred() && pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{15},
                                  [&loop, tick]() { loop.Complete(tick); });
    (void)loop.RunUntil(tick, deadline);
  }
  return pred();
}

}  // namespace

TEST_CASE(
    "SessionCoordinator: split quiescence and ReadModel active_background_jobs "
    "projection") {
  TempWorkspace ws;
  const std::string artifacts = ws.Path() + "/artifacts";
  std::error_code ec;
  std::filesystem::create_directories(artifacts, ec);

  pike::EventLoop loop;
  MockAdapter adapter(MockScript{
      .turns =
          {
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_bg_1", "bash",
                              R"({"command":"echo started; sleep 1.5; echo done","background":true})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Started background build."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
          },
  });

  pike::tools::ToolPipeline pipeline(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));
  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  auto owned_coord = pike::test::OpenInMemorySession(loop, adapter, pipeline,
                                                     "sess-bg-quiescence", cfg);
  auto& coordinator = *owned_coord;

  CHECK(coordinator.turn_settled());
  CHECK_FALSE(coordinator.has_active_background_jobs());
  CHECK(coordinator.quiescent());
  CHECK(coordinator.Snapshot().turn_settled());
  CHECK_FALSE(coordinator.Snapshot().has_active_background_jobs());
  CHECK(coordinator.Snapshot().quiescent());

  std::vector<ReadModelPatch> patches;
  ReadModelBase initial = coordinator.Snapshot();
  auto sub = coordinator.Subscribe([&patches](const ReadModelEvent& ev) {
    if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
      patches.push_back(*p);
    }
  });

  auto run_res = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{.prompt = "start background task"});
  REQUIRE(run_res.has_value());

  // Turn has settled, but the detached background job is still running.
  CHECK(coordinator.Snapshot().status == SessionStatus::kIdle);
  CHECK(coordinator.turn_settled());
  CHECK(coordinator.has_active_background_jobs());
  CHECK_FALSE(coordinator.quiescent());
  CHECK_FALSE(coordinator.HasActiveWork());

  CHECK(coordinator.Snapshot().turn_settled());
  CHECK(coordinator.Snapshot().has_active_background_jobs());
  CHECK_FALSE(coordinator.Snapshot().quiescent());
  REQUIRE(coordinator.Snapshot().active_background_jobs.size() == 1U);
  const ActiveBackgroundJob& active =
      coordinator.Snapshot().active_background_jobs.front();
  CHECK(active.job_id == "bg_1");
  CHECK(active.running);
  CHECK(active.started_ms > 0U);
  CHECK(active.display_command.find("sleep 1.5") != std::string::npos);
  REQUIRE(active.spill_path.has_value());
  CHECK(!active.spill_path->empty());

  // Idle-only commands (such as SetSessionName / SwitchModel) are still
  // admitted because background jobs do NOT lock interactive session work.
  auto named = coordinator.Submit(SessionCommand{
      pike::session::SetSessionName{.name = "responsive-while-bg"}});
  CHECK(named.has_value());
  CHECK(coordinator.Snapshot().session_name == "responsive-while-bg");

  // Patch replay matches live snapshot exactly.
  auto replayed = pike::session::ApplyReadModelPatches(initial, patches);
  REQUIRE(replayed.has_value());
  CHECK(*replayed == coordinator.Snapshot());

  // Verify a BackgroundJobStarted patch was emitted.
  bool saw_started = false;
  for (const ReadModelPatch& p : patches) {
    if (const auto* st = std::get_if<BackgroundJobStarted>(&p.payload)) {
      saw_started = true;
      CHECK(st->job.job_id == "bg_1");
      CHECK(st->job.running);
    }
  }
  CHECK(saw_started);

  // Stop the job cleanly so the test finishes quickly without waiting 1.5s.
  (void)pipeline.TerminateAllBackgroundJobsForTeardown();
  sub.Reset();
}

TEST_CASE(
    "SessionCoordinator: synthetic BackgroundJobCompleted wakes turn_settled "
    "session without ExpandUserPrompt and persists body-free details") {
  TempWorkspace ws;
  const std::string artifacts = ws.Path() + "/artifacts";
  const std::string session_dir = ws.Path() + "/sessions";
  std::error_code ec;
  std::filesystem::create_directories(artifacts, ec);
  std::filesystem::create_directories(session_dir, ec);

  pike::EventLoop loop;
  MockAdapter adapter(MockScript{
      .turns =
          {
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_bg_wake", "bash",
                              R"({"command":"sleep 0.15; printf '/expandme hello-bg-output\\n'","background":true})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Waiting for background job."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
              // Turn 3: triggered automatically by synthetic wakeup!
              MockTurn{
                  .events =
                      {
                          TextDelta{"Observed bg_1 completion."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
          },
  });

  pike::tools::ToolPipeline pipeline(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));

  // Register a prompt template `/expandme` so any accidental ExpandUserPrompt
  // call would rewrite `/expandme` into `SHOULD_NOT_EXPAND`.
  pike::config::ResourceSnapshot resources{};
  resources.prompt_templates.push_back(pike::config::PromptTemplate{
      .name = "expandme",
      .description = "template that must never expand synthetic wakeups",
      .content = "SHOULD_NOT_EXPAND",
      .file_path = ws.Path() + "/expandme.md",
  });

  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  cfg.initial_resources = resources;

  auto opened = SessionCoordinator::Open(
      loop, adapter, pipeline, std::move(cfg),
      pike::session::SessionOpenSpec::New("bg-wakeup", session_dir));
  REQUIRE(opened.has_value());
  SessionCoordinator& coordinator = **opened;

  std::vector<BackgroundJobFinished> finished_patches;
  bool saw_synthetic_admitted = false;
  int run_finished_count = 0;
  auto sub = coordinator.Subscribe([&](const ReadModelEvent& ev) {
    const auto* p = std::get_if<ReadModelPatch>(&ev);
    if (p == nullptr) {
      return;
    }
    if (const auto* fin = std::get_if<BackgroundJobFinished>(&p->payload)) {
      finished_patches.push_back(*fin);
    } else if (const auto* adm =
                   std::get_if<pike::session::PromptAdmitted>(&p->payload)) {
      if (adm->synthetic) {
        saw_synthetic_admitted = true;
      }
    } else if (std::holds_alternative<RunFinished>(p->payload)) {
      ++run_finished_count;
    }
  });

  auto run1 = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{.prompt = "run async job"});
  REQUIRE(run1.has_value());
  CHECK(run_finished_count == 1);
  CHECK(coordinator.turn_settled());
  CHECK(coordinator.has_active_background_jobs());
  CHECK_FALSE(coordinator.quiescent());

  // Pump reactor until the background job finishes and the wakeup Prompt Run
  // settles.
  REQUIRE(PumpUntil(
      loop,
      [&]() { return run_finished_count >= 2 && coordinator.quiescent(); },
      std::chrono::seconds{5}));

  CHECK(saw_synthetic_admitted);
  CHECK(coordinator.turn_settled());
  CHECK_FALSE(coordinator.has_active_background_jobs());
  CHECK(coordinator.quiescent());
  REQUIRE(finished_patches.size() == 1U);
  CHECK(finished_patches[0].job.job_id == "bg_1");
  CHECK(finished_patches[0].job.execution_stop == "exited");
  REQUIRE(finished_patches[0].job.exit_code.has_value());
  CHECK(*finished_patches[0].job.exit_code == 0);
  CHECK(finished_patches[0].job.success);

  // Verify the wakeup turn reached the model with summary, output preview,
  // spill_path, and NO template expansion.
  REQUIRE(adapter.Requests().size() == 3U);
  const auto& wakeup_msgs = adapter.Requests()[2].messages;
  REQUIRE(!wakeup_msgs.empty());
  const std::string& last_user_text = wakeup_msgs.back().content;
  CHECK(last_user_text.find("bg_1") != std::string::npos);
  CHECK(last_user_text.find("hello-bg-output") != std::string::npos);
  CHECK(last_user_text.find("/expandme") != std::string::npos);
  CHECK(last_user_text.find("SHOULD_NOT_EXPAND") == std::string::npos);
  REQUIRE(finished_patches[0].job.spill_path.has_value());
  CHECK(last_user_text.find(*finished_patches[0].job.spill_path) !=
        std::string::npos);

  // Synthetic completion must be a RuntimeContextDeltaRecord, NOT a
  // UserPromptRecord, and must stay excluded from /fork user messages.
  const auto forkable =
      pike::session::ListForkableUserMessages(coordinator.Snapshot());
  REQUIRE(forkable.size() == 1U);
  CHECK(forkable[0].text == "run async job");

  const pike::session::RuntimeContextDeltaRecord* completion_delta = nullptr;
  for (const pike::session::ReadRecord& rec : coordinator.Snapshot().records) {
    if (const auto* d =
            std::get_if<pike::session::RuntimeContextDeltaRecord>(&rec.record);
        d != nullptr && d->kind == "background_job_completed") {
      completion_delta = d;
    }
  }
  REQUIRE(completion_delta != nullptr);
  CHECK(!completion_delta->details_json.empty());

  // Verify details_json is strictly body-free and round-trips through JSONL.
  glz::generic details_doc{};
  REQUIRE(!glz::read_json(details_doc, completion_delta->details_json));
  REQUIRE(details_doc.is_object());
  CHECK(details_doc.get_object().contains("execution_stop"));
  CHECK(details_doc.get_object().contains("job_id"));
  CHECK_FALSE(details_doc.get_object().contains("output"));

  const std::string locator = coordinator.Snapshot().session_locator;
  REQUIRE(!locator.empty());
  auto jsonl_text = pike::ReadFileToString(locator);
  REQUIRE(jsonl_text.has_value());
  CHECK(jsonl_text->find("background_job_completed") != std::string::npos);

  // Reopen persisted JSONL via SessionCoordinator::Open and verify
  // RuntimeContextDeltaRecord::details_json round-trips intact and body-free.
  MockAdapter reload_adapter{MockScript{}};
  pike::tools::ToolPipeline reload_pipeline(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));
  auto reopened = pike::test::OpenDurableSession(
      loop, reload_adapter, reload_pipeline,
      SessionOpenSpec::Open(locator, session_dir), {.model = "mock-model"});
  bool found_reloaded_delta = false;
  for (const auto& stored : reopened->Snapshot().records) {
    if (const auto* d = std::get_if<pike::session::RuntimeContextDeltaRecord>(
            &stored.record);
        d != nullptr && d->kind == "background_job_completed") {
      found_reloaded_delta = true;
      glz::generic reloaded_details{};
      REQUIRE(!glz::read_json(reloaded_details, d->details_json));
      REQUIRE(reloaded_details.is_object());
      CHECK(reloaded_details.get_object().contains("job_id"));
      CHECK_FALSE(reloaded_details.get_object().contains("output"));
    }
  }
  CHECK(found_reloaded_delta);
  sub.Reset();
}

TEST_CASE(
    "SessionCoordinator: BackgroundJobCompleted queues as Follow-Up during "
    "active PromptRun without interrupting tool batches") {
  TempWorkspace ws;
  const std::string artifacts = ws.Path() + "/artifacts";
  std::error_code ec;
  std::filesystem::create_directories(artifacts, ec);

  pike::EventLoop loop;
  MockAdapter adapter(MockScript{
      .turns =
          {
              // Run 1: launch bg_1 that finishes in ~180ms.
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_bg_start", "bash",
                              R"({"command":"sleep 0.18; echo bg-finished-mid-run","background":true})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Background job started."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
              // Run 2: foreground bash runs for 350ms so bg_1 finishes
              // mid-batch!
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_fg_slow", "bash",
                              R"({"command":"sleep 0.35; echo fg-completed-intact","timeout":5})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              // Assistant responds to foreground tool result; Run 2 then drains
              // queued Follow-Up from bg_1 before settling.
              MockTurn{
                  .events =
                      {
                          TextDelta{"Foreground tool finished cleanly."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
              // Follow-Up turn inside Run 2 receiving bg_1 completion.
              MockTurn{
                  .events =
                      {
                          TextDelta{"Acknowledged queued bg_1 follow-up."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
          },
  });

  pike::tools::ToolPipeline pipeline(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));
  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  auto owned_coord = pike::test::OpenInMemorySession(loop, adapter, pipeline,
                                                     "sess-bg-followup", cfg);
  auto& coordinator = *owned_coord;

  auto run1 = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{.prompt = "start bg_1"});
  REQUIRE(run1.has_value());
  REQUIRE(coordinator.has_active_background_jobs());

  bool saw_synthetic_follow_up_queued = false;
  auto sub = coordinator.Subscribe([&](const ReadModelEvent& ev) {
    const auto* p = std::get_if<ReadModelPatch>(&ev);
    if (p == nullptr) {
      return;
    }
    if (const auto* q =
            std::get_if<pike::session::QueuedPromptsChanged>(&p->payload)) {
      for (const pike::session::QueuedPrompt& item : q->prompts) {
        if (item.synthetic &&
            item.delivery == pike::session::PromptDelivery::kFollowUp) {
          saw_synthetic_follow_up_queued = true;
        }
      }
    }
  });

  auto run2 = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{.prompt = "run foreground work"});
  REQUIRE(run2.has_value());

  CHECK(saw_synthetic_follow_up_queued);
  CHECK(coordinator.quiescent());
  // Foreground tool batch was NOT interrupted: its result contains
  // "fg-completed-intact".
  bool fg_tool_intact = false;
  for (const pike::session::ReadRecord& rec : coordinator.Snapshot().records) {
    if (const auto* tool =
            std::get_if<pike::session::ToolExecutionRecord>(&rec.record);
        tool != nullptr && tool->tool_call_id == "tc_fg_slow") {
      CHECK(tool->success);
      fg_tool_intact =
          tool->content.find("fg-completed-intact") != std::string::npos;
    }
  }
  CHECK(fg_tool_intact);

  // All 5 turns ran in order (2 runs total: run 2 handled the follow-up before
  // settling).
  REQUIRE(adapter.Requests().size() == 5U);
  CHECK(coordinator.Snapshot().prompt_runs == 2U);
  const auto& followup_msgs = adapter.Requests()[4].messages;
  REQUIRE(!followup_msgs.empty());
  CHECK(followup_msgs.back().content.find("bg-finished-mid-run") !=
        std::string::npos);

  // Still only 2 user-authored forkable prompts.
  const auto forkable =
      pike::session::ListForkableUserMessages(coordinator.Snapshot());
  CHECK(forkable.size() == 2U);
  sub.Reset();
}

TEST_CASE(
    "SessionCoordinator: bash_stop updates ReadModel without duplicate "
    "synthetic wakeup") {
  TempWorkspace ws;
  const std::string artifacts = ws.Path() + "/artifacts";
  std::error_code ec;
  std::filesystem::create_directories(artifacts, ec);

  pike::EventLoop loop;
  MockAdapter adapter(MockScript{
      .turns =
          {
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_bg_1", "bash",
                              R"({"command":"sleep 5","background":true})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Started bg_1."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
              MockTurn{
                  .events =
                      {
                          MakeToolCall("tc_stop_1", "bash_stop",
                                       R"({"id":"bg_1"})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Stopped bg_1."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
          },
  });

  pike::tools::ToolPipeline pipeline(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));
  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  auto owned_coord = pike::test::OpenInMemorySession(loop, adapter, pipeline,
                                                     "sess-bg-bash-stop", cfg);
  auto& coordinator = *owned_coord;

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{.prompt = "start bg_1"})
              .has_value());
  REQUIRE(coordinator.has_active_background_jobs());

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{.prompt = "stop bg_1"})
              .has_value());
  CHECK(coordinator.quiescent());
  CHECK_FALSE(coordinator.has_active_background_jobs());
  // Only 4 turns total — no redundant synthetic follow-up turn.
  CHECK(adapter.Requests().size() == 4U);
  CHECK(coordinator.Snapshot().prompt_runs == 2U);
}

namespace {

std::optional<pid_t> ReadPidFromFile(const std::string& path) {
  auto content = pike::ReadFileToString(path);
  if (!content.has_value()) {
    return std::nullopt;
  }
  std::string_view sv{*content};
  while (!sv.empty() &&
         (sv.back() == '\n' || sv.back() == '\r' || sv.back() == ' ')) {
    sv.remove_suffix(1);
  }
  if (sv.empty()) {
    return std::nullopt;
  }
  pid_t pid = 0;
  const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), pid);
  if (ec != std::errc{} || ptr != sv.data() + sv.size() || pid <= 1) {
    return std::nullopt;
  }
  return pid;
}

bool IsProcessAlive(pid_t pid) noexcept {
  if (pid <= 1) {
    return false;
  }
  return ::kill(pid, 0) == 0 || errno == EPERM;
}

bool WaitForPidDead(pike::EventLoop& loop, pid_t pid,
                    std::chrono::milliseconds timeout = std::chrono::seconds{
                        4}) {
  return PumpUntil(loop, [pid]() { return !IsProcessAlive(pid); }, timeout);
}

bool HasPersistedCleanupNote(const std::string& jsonl_path,
                             const std::string& cwd,
                             std::string_view expected_job_id) {
  pike::EventLoop loop;
  MockAdapter adapter{MockScript{}};
  pike::tools::ToolPipeline pipeline(loop, {.workspace_root = cwd});
  auto reopened =
      SessionCoordinator::Open(loop, adapter, pipeline, {.model = "mock-model"},
                               SessionOpenSpec::Open(jsonl_path));
  if (!reopened.has_value()) {
    return false;
  }
  for (const auto& stored : (*reopened)->Snapshot().records) {
    if (const auto* d = std::get_if<pike::session::RuntimeContextDeltaRecord>(
            &stored.record);
        d != nullptr && d->kind == "background_job_cleanup") {
      if (d->content.find(expected_job_id) != std::string::npos) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace

TEST_CASE(
    "SessionCoordinator: InterruptRun aborts foreground bash while sparing "
    "detached Background Jobs, and StopBackgroundJob stops targeted or all "
    "jobs") {
  TempWorkspace ws;
  const std::string artifacts = ws.Path() + "/artifacts";
  std::error_code ec;
  std::filesystem::create_directories(artifacts, ec);
  const std::string bg1_pid_file = ws.Path() + "/bg1.pid";
  const std::string bg2_pid_file = ws.Path() + "/bg2.pid";
  const std::string fg_pid_file = ws.Path() + "/fg.pid";

  pike::EventLoop loop;
  MockAdapter adapter(MockScript{
      .turns =
          {
              // Run 1: launch bg_1 and bg_2.
              MockTurn{
                  .events =
                      {
                          MakeToolCall("tc_bg_1", "bash",
                                       R"({"command":"echo $$ > )" +
                                           bg1_pid_file +
                                           R"(; sleep 10","background":true})"),
                          MakeToolCall("tc_bg_2", "bash",
                                       R"({"command":"echo $$ > )" +
                                           bg2_pid_file +
                                           R"(; sleep 10","background":true})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Two background jobs running."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
              // Run 2: long foreground bash to be interrupted by Ctrl-C.
              MockTurn{
                  .events =
                      {
                          MakeToolCall("tc_fg_1", "bash",
                                       R"({"command":"echo $$ > )" +
                                           fg_pid_file +
                                           R"(; sleep 10","timeout":30})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
          },
  });

  pike::tools::ToolPipeline pipeline(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));
  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  auto owned_coord = pike::test::OpenInMemorySession(
      loop, adapter, pipeline, "sess-bg-operator-control", cfg);
  auto& coordinator = *owned_coord;

  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, coordinator, SubmitPrompt{.prompt = "start two bg jobs"})
              .has_value());
  REQUIRE(coordinator.Snapshot().active_background_jobs.size() == 2U);

  std::optional<pid_t> bg1_pid;
  std::optional<pid_t> bg2_pid;
  REQUIRE(PumpUntil(loop, [&]() {
    bg1_pid = ReadPidFromFile(bg1_pid_file);
    bg2_pid = ReadPidFromFile(bg2_pid_file);
    return bg1_pid.has_value() && bg2_pid.has_value();
  }));
  CHECK(IsProcessAlive(*bg1_pid));
  CHECK(IsProcessAlive(*bg2_pid));

  // Start Run 2 (foreground bash) and wait until its PID file appears.
  std::optional<RunFinished> run2_finished;
  auto sub = coordinator.Subscribe([&](const ReadModelEvent& ev) {
    if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
      if (const auto* rf = std::get_if<RunFinished>(&p->payload)) {
        run2_finished = *rf;
      }
    }
  });
  REQUIRE(
      coordinator.Submit(SessionCommand{SubmitPrompt{.prompt = "run slow fg"}})
          .has_value());

  std::optional<pid_t> fg_pid;
  REQUIRE(PumpUntil(loop, [&]() {
    fg_pid = ReadPidFromFile(fg_pid_file);
    return fg_pid.has_value();
  }));
  CHECK(IsProcessAlive(*fg_pid));

  // InterruptRun (Ctrl-C) aborts foreground bash and active run, but spares
  // detached bg_1 and bg_2.
  REQUIRE(coordinator.Submit(SessionCommand{pike::session::InterruptRun{}})
              .has_value());
  REQUIRE(PumpUntil(loop, [&]() { return run2_finished.has_value(); }));
  CHECK(run2_finished->outcome == pike::session::RunOutcome::kAborted);
  CHECK(WaitForPidDead(loop, *fg_pid));
  CHECK(IsProcessAlive(*bg1_pid));
  CHECK(IsProcessAlive(*bg2_pid));
  CHECK(coordinator.has_active_background_jobs());
  CHECK(coordinator.Snapshot().active_background_jobs.size() == 2U);

  // StopBackgroundJob rejects unknown job_id with kNotFound.
  auto missing = coordinator.Submit(
      SessionCommand{pike::session::StopBackgroundJob{.job_id = "bg_999"}});
  REQUIRE_FALSE(missing.has_value());
  CHECK(missing.error().code == pike::ErrorCode::kNotFound);

  // Targeted StopBackgroundJob stops only bg_1, leaving bg_2 alive.
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::StopBackgroundJob{.job_id = "bg_1"}})
              .has_value());
  REQUIRE(PumpUntil(loop, [&]() {
    return coordinator.Snapshot().active_background_jobs.size() == 1U;
  }));
  CHECK(WaitForPidDead(loop, *bg1_pid));
  CHECK(IsProcessAlive(*bg2_pid));
  CHECK(coordinator.Snapshot().active_background_jobs[0].job_id == "bg_2");

  // Empty job_id stops all remaining active background jobs.
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::StopBackgroundJob{.job_id = ""}})
              .has_value());
  REQUIRE(PumpUntil(loop, [&]() { return coordinator.quiescent(); }));
  CHECK(WaitForPidDead(loop, *bg2_pid));
  CHECK_FALSE(coordinator.has_active_background_jobs());
  sub.Reset();
}

TEST_CASE(
    "SessionCoordinator: teardown across all 7 session lifecycle paths kills "
    "background jobs and persists cleanup note") {
  auto launch_session_with_bg =
      [](pike::EventLoop& loop, MockAdapter& adapter,
         pike::tools::ToolPipeline& pipeline, const std::string& session_dir,
         const std::string& pid_file,
         std::string name) -> std::unique_ptr<SessionCoordinator> {
    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    auto opened = SessionCoordinator::Open(
        loop, adapter, pipeline, std::move(cfg),
        pike::session::SessionOpenSpec::New(std::move(name), session_dir));
    REQUIRE(opened.has_value());
    auto run_res = pike::test::SubmitPromptAndWait(
        loop, **opened, SubmitPrompt{.prompt = "launch daemon"});
    REQUIRE(run_res.has_value());
    REQUIRE((*opened)->has_active_background_jobs());
    std::optional<pid_t> pid;
    REQUIRE(PumpUntil(loop, [&]() {
      pid = ReadPidFromFile(pid_file);
      return pid.has_value();
    }));
    REQUIRE(IsProcessAlive(*pid));
    return std::move(*opened);
  };

  auto make_launch_script = [](const std::string& pid_file) {
    return MockScript{
        .turns =
            {
                MockTurn{
                    .events =
                        {
                            MakeToolCall(
                                "tc_bg_teardown", "bash",
                                R"({"command":"echo $$ > )" + pid_file +
                                    R"(; sleep 15","background":true})"),
                            StreamFinished{FinishReason::kToolCalls},
                        },
                },
                MockTurn{
                    .events =
                        {
                            TextDelta{"Launched."},
                            StreamFinished{FinishReason::kStop},
                        },
                },
            },
    };
  };

  SUBCASE("NewSession") {
    TempWorkspace ws;
    const std::string artifacts = ws.Path() + "/artifacts";
    const std::string session_dir = ws.Path() + "/sessions";
    const std::string pid_file = ws.Path() + "/new.pid";
    std::error_code ec;
    std::filesystem::create_directories(artifacts, ec);
    std::filesystem::create_directories(session_dir, ec);

    pike::EventLoop loop;
    MockAdapter adapter(make_launch_script(pid_file));
    pike::tools::ToolPipeline pipeline(
        loop, MakeBgPipelineConfig(ws.Path(), artifacts));
    auto coord = launch_session_with_bg(loop, adapter, pipeline, session_dir,
                                        pid_file, "outgoing-new");
    const std::string old_locator = coord->Snapshot().session_locator;
    const pid_t pid = *ReadPidFromFile(pid_file);

    REQUIRE(
        coord->Submit(SessionCommand{pike::session::NewSession{}}).has_value());
    CHECK(WaitForPidDead(loop, pid));
    CHECK(coord->quiescent());
    CHECK_FALSE(coord->has_active_background_jobs());
    CHECK(HasPersistedCleanupNote(old_locator, ws.Path(), "bg_1"));
  }

  SUBCASE("ResumeSession") {
    TempWorkspace ws;
    const std::string artifacts = ws.Path() + "/artifacts";
    const std::string session_dir = ws.Path() + "/sessions";
    const std::string pid_file = ws.Path() + "/resume.pid";
    std::error_code ec;
    std::filesystem::create_directories(artifacts, ec);
    std::filesystem::create_directories(session_dir, ec);

    // Create a target session B on disk first via public
    // SessionCoordinator::Open.
    std::string target_locator;
    {
      pike::EventLoop seed_loop;
      MockAdapter seed_adapter(MockScript{
          .turns = {pike::test::TextTurn("seed reply")},
      });
      pike::tools::ToolPipeline seed_pipe(
          seed_loop, MakeBgPipelineConfig(ws.Path(), artifacts));
      auto target_coord = pike::test::OpenDurableSession(
          seed_loop, seed_adapter, seed_pipe,
          SessionOpenSpec::New("target-b", session_dir),
          {.model = "mock-model"});
      REQUIRE(pike::test::SubmitPromptAndWait(seed_loop, *target_coord,
                                              SubmitPrompt{"existing b"})
                  .has_value());
      target_locator = target_coord->Snapshot().session_locator;
    }

    pike::EventLoop loop;
    MockAdapter adapter(make_launch_script(pid_file));
    pike::tools::ToolPipeline pipeline(
        loop, MakeBgPipelineConfig(ws.Path(), artifacts));
    auto coord = launch_session_with_bg(loop, adapter, pipeline, session_dir,
                                        pid_file, "outgoing-resume");
    const std::string old_locator = coord->Snapshot().session_locator;
    const pid_t pid = *ReadPidFromFile(pid_file);

    REQUIRE(coord
                ->Submit(SessionCommand{pike::session::ResumeSession{
                    .session_path_or_id = target_locator}})
                .has_value());
    CHECK(WaitForPidDead(loop, pid));
    CHECK(coord->quiescent());
    CHECK(HasPersistedCleanupNote(old_locator, ws.Path(), "bg_1"));
  }

  SUBCASE("ForkSession") {
    TempWorkspace ws;
    const std::string artifacts = ws.Path() + "/artifacts";
    const std::string session_dir = ws.Path() + "/sessions";
    const std::string pid_file = ws.Path() + "/fork.pid";
    std::error_code ec;
    std::filesystem::create_directories(artifacts, ec);
    std::filesystem::create_directories(session_dir, ec);

    pike::EventLoop loop;
    MockAdapter adapter(make_launch_script(pid_file));
    pike::tools::ToolPipeline pipeline(
        loop, MakeBgPipelineConfig(ws.Path(), artifacts));
    auto coord = launch_session_with_bg(loop, adapter, pipeline, session_dir,
                                        pid_file, "outgoing-fork");
    const std::string old_locator = coord->Snapshot().session_locator;
    const pid_t pid = *ReadPidFromFile(pid_file);

    REQUIRE(coord->Submit(SessionCommand{pike::session::ForkSession{}})
                .has_value());
    CHECK(WaitForPidDead(loop, pid));
    CHECK(coord->quiescent());
    CHECK(HasPersistedCleanupNote(old_locator, ws.Path(), "bg_1"));
    CHECK(HasPersistedCleanupNote(coord->Snapshot().session_locator, ws.Path(),
                                  "bg_1"));
  }

  SUBCASE("CloneSession") {
    TempWorkspace ws;
    const std::string artifacts = ws.Path() + "/artifacts";
    const std::string session_dir = ws.Path() + "/sessions";
    const std::string pid_file = ws.Path() + "/clone.pid";
    std::error_code ec;
    std::filesystem::create_directories(artifacts, ec);
    std::filesystem::create_directories(session_dir, ec);

    pike::EventLoop loop;
    MockAdapter adapter(make_launch_script(pid_file));
    pike::tools::ToolPipeline pipeline(
        loop, MakeBgPipelineConfig(ws.Path(), artifacts));
    auto coord = launch_session_with_bg(loop, adapter, pipeline, session_dir,
                                        pid_file, "outgoing-clone");
    const std::string old_locator = coord->Snapshot().session_locator;
    const pid_t pid = *ReadPidFromFile(pid_file);

    REQUIRE(coord->Submit(SessionCommand{pike::session::CloneSession{}})
                .has_value());
    CHECK(WaitForPidDead(loop, pid));
    CHECK(coord->quiescent());
    CHECK(HasPersistedCleanupNote(old_locator, ws.Path(), "bg_1"));
    CHECK(HasPersistedCleanupNote(coord->Snapshot().session_locator, ws.Path(),
                                  "bg_1"));
  }

  SUBCASE("ImportSession") {
    TempWorkspace ws;
    const std::string artifacts = ws.Path() + "/artifacts";
    const std::string session_dir = ws.Path() + "/sessions";
    const std::string import_dir = ws.Path() + "/import-src";
    const std::string pid_file = ws.Path() + "/import.pid";
    std::error_code ec;
    std::filesystem::create_directories(artifacts, ec);
    std::filesystem::create_directories(session_dir, ec);
    std::filesystem::create_directories(import_dir, ec);

    std::string import_path;
    {
      pike::EventLoop seed_loop;
      MockAdapter seed_adapter(MockScript{
          .turns = {pike::test::TextTurn("imported reply")},
      });
      pike::tools::ToolPipeline seed_pipe(
          seed_loop, MakeBgPipelineConfig(ws.Path(), artifacts));
      auto ext_coord = pike::test::OpenDurableSession(
          seed_loop, seed_adapter, seed_pipe,
          SessionOpenSpec::New("imported", import_dir),
          {.model = "mock-model"});
      REQUIRE(pike::test::SubmitPromptAndWait(seed_loop, *ext_coord,
                                              SubmitPrompt{"from import"})
                  .has_value());
      import_path = ext_coord->Snapshot().session_locator;
    }

    pike::EventLoop loop;
    MockAdapter adapter(make_launch_script(pid_file));
    pike::tools::ToolPipeline pipeline(
        loop, MakeBgPipelineConfig(ws.Path(), artifacts));
    auto coord = launch_session_with_bg(loop, adapter, pipeline, session_dir,
                                        pid_file, "outgoing-import");
    const std::string old_locator = coord->Snapshot().session_locator;
    const pid_t pid = *ReadPidFromFile(pid_file);

    REQUIRE(coord
                ->Submit(SessionCommand{
                    pike::session::ImportSession{.input_path = import_path}})
                .has_value());
    CHECK(WaitForPidDead(loop, pid));
    CHECK(coord->quiescent());
    CHECK(HasPersistedCleanupNote(old_locator, ws.Path(), "bg_1"));
  }

  SUBCASE("CloseSession") {
    TempWorkspace ws;
    const std::string artifacts = ws.Path() + "/artifacts";
    const std::string session_dir = ws.Path() + "/sessions";
    const std::string pid_file = ws.Path() + "/close.pid";
    std::error_code ec;
    std::filesystem::create_directories(artifacts, ec);
    std::filesystem::create_directories(session_dir, ec);

    pike::EventLoop loop;
    MockAdapter adapter(make_launch_script(pid_file));
    pike::tools::ToolPipeline pipeline(
        loop, MakeBgPipelineConfig(ws.Path(), artifacts));
    auto coord = launch_session_with_bg(loop, adapter, pipeline, session_dir,
                                        pid_file, "outgoing-close");
    const std::string old_locator = coord->Snapshot().session_locator;
    const pid_t pid = *ReadPidFromFile(pid_file);

    REQUIRE(coord->Submit(SessionCommand{pike::session::CloseSession{}})
                .has_value());
    CHECK(WaitForPidDead(loop, pid));
    CHECK_FALSE(coord->has_active_background_jobs());
    CHECK(HasPersistedCleanupNote(old_locator, ws.Path(), "bg_1"));
  }

  SUBCASE("Destructor (~SessionCoordinator)") {
    TempWorkspace ws;
    const std::string artifacts = ws.Path() + "/artifacts";
    const std::string session_dir = ws.Path() + "/sessions";
    const std::string pid_file = ws.Path() + "/dtor.pid";
    std::error_code ec;
    std::filesystem::create_directories(artifacts, ec);
    std::filesystem::create_directories(session_dir, ec);

    pike::EventLoop loop;
    MockAdapter adapter(make_launch_script(pid_file));
    pike::tools::ToolPipeline pipeline(
        loop, MakeBgPipelineConfig(ws.Path(), artifacts));
    std::string old_locator;
    pid_t pid = 0;
    {
      auto coord = launch_session_with_bg(loop, adapter, pipeline, session_dir,
                                          pid_file, "outgoing-dtor");
      old_locator = coord->Snapshot().session_locator;
      pid = *ReadPidFromFile(pid_file);
    }
    CHECK(WaitForPidDead(loop, pid));
    CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
    CHECK(HasPersistedCleanupNote(old_locator, ws.Path(), "bg_1"));
  }
}

TEST_CASE(
    "SessionCoordinator: foreground auto-detach wakes turn_settled session "
    "with synthetic completion notification") {
  TempWorkspace ws;
  const std::string artifacts = ws.Path() + "/artifacts";
  std::error_code ec;
  std::filesystem::create_directories(artifacts, ec);

  pike::EventLoop loop;
  MockAdapter adapter(MockScript{
      .turns =
          {
              MockTurn{
                  .events =
                      {
                          // Foreground bash (no background:true) exceeding
                          // scaled 100ms foreground yield threshold.
                          MakeToolCall(
                              "tc_fg_auto", "bash",
                              R"({"command":"echo auto-started; sleep 0.3; echo auto-finished"})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Foreground command auto-detached."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Observed auto-detached completion."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
          },
  });

  auto pipe_cfg = MakeBgPipelineConfig(ws.Path(), artifacts);
  pipe_cfg.bash.default_timeout = std::chrono::milliseconds{100};
  pike::tools::ToolPipeline pipeline(loop, std::move(pipe_cfg));
  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  auto owned_coord = pike::test::OpenInMemorySession(
      loop, adapter, pipeline, "sess-auto-detach-wakeup", cfg);
  auto& coordinator = *owned_coord;

  int run_finished_count = 0;
  auto sub = coordinator.Subscribe([&](const ReadModelEvent& ev) {
    if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
      if (std::holds_alternative<RunFinished>(p->payload)) {
        ++run_finished_count;
      }
    }
  });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{.prompt = "run build"})
              .has_value());
  CHECK(run_finished_count == 1);
  CHECK(coordinator.turn_settled());
  CHECK(coordinator.has_active_background_jobs());
  CHECK_FALSE(coordinator.quiescent());

  REQUIRE(PumpUntil(
      loop,
      [&]() { return run_finished_count >= 2 && coordinator.quiescent(); },
      std::chrono::seconds{5}));
  CHECK(coordinator.turn_settled());
  CHECK_FALSE(coordinator.has_active_background_jobs());
  REQUIRE(adapter.Requests().size() == 3U);
  const std::string& wakeup_msg = adapter.Requests()[2].messages.back().content;
  CHECK(wakeup_msg.find("bg_1") != std::string::npos);
  CHECK(wakeup_msg.find("auto-finished") != std::string::npos);
  sub.Reset();
}

TEST_CASE(
    "SessionCoordinator: multi-session background jobs and spill roots stay "
    "strictly isolated on shared EventLoop") {
  TempWorkspace ws;
  TempWorkspace artifacts_ws;
  const std::string artifacts = artifacts_ws.Path();
  const std::string session_dir = ws.Path() + "/sessions";
  std::error_code ec;
  std::filesystem::create_directories(session_dir, ec);

  const std::string pid_a_file = ws.Path() + "/sess_a.pid";
  const std::string pid_b_file = ws.Path() + "/sess_b.pid";

  pike::EventLoop loop;
  MockAdapter adapter_a(MockScript{
      .turns =
          {
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_a_bg", "bash",
                              R"({"command":"echo $$ > )" + pid_a_file +
                                  R"(; echo sess-a-secret; sleep 10","background":true})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Session A started bg_1."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
          },
  });
  MockAdapter adapter_b(MockScript{
      .turns =
          {
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_b_bg", "bash",
                              R"({"command":"echo $$ > )" + pid_b_file +
                                  R"(; echo sess-b-secret; sleep 0.45; echo sess-b-done","background":true})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Session B started bg_1."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
              // Turn 3 on Session B: triggered ONLY on Session B when its bg_1
              // finishes naturally.
              MockTurn{
                  .events =
                      {
                          TextDelta{"Session B observed bg_1 completion."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
          },
  });

  pike::tools::ToolPipeline pipeline_a(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));
  pike::tools::ToolPipeline pipeline_b(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));

  auto opened_a = SessionCoordinator::Open(
      loop, adapter_a, pipeline_a,
      SessionCoordinator::Config{.model = "mock-a"},
      pike::session::SessionOpenSpec::New("iso-a", session_dir));
  auto opened_b = SessionCoordinator::Open(
      loop, adapter_b, pipeline_b,
      SessionCoordinator::Config{.model = "mock-b"},
      pike::session::SessionOpenSpec::New("iso-b", session_dir));
  REQUIRE(opened_a.has_value());
  REQUIRE(opened_b.has_value());
  SessionCoordinator& coord_a = **opened_a;
  SessionCoordinator& coord_b = **opened_b;

  int b_runs = 0;
  auto sub_b = coord_b.Subscribe([&](const ReadModelEvent& ev) {
    if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
      if (std::holds_alternative<RunFinished>(p->payload)) {
        ++b_runs;
      }
    }
  });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord_a,
                                          SubmitPrompt{.prompt = "start A"})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord_b,
                                          SubmitPrompt{.prompt = "start B"})
              .has_value());

  // Both sessions independently allocate session-scoped `bg_1` with distinct
  // spill paths.
  REQUIRE(coord_a.Snapshot().active_background_jobs.size() == 1U);
  REQUIRE(coord_b.Snapshot().active_background_jobs.size() == 1U);
  const auto& job_a = coord_a.Snapshot().active_background_jobs.front();
  const auto& job_b = coord_b.Snapshot().active_background_jobs.front();
  CHECK(job_a.job_id == "bg_1");
  CHECK(job_b.job_id == "bg_1");
  REQUIRE(job_a.spill_path.has_value());
  REQUIRE(job_b.spill_path.has_value());
  CHECK(*job_a.spill_path != *job_b.spill_path);

  std::optional<pid_t> pid_a;
  std::optional<pid_t> pid_b;
  REQUIRE(PumpUntil(loop, [&]() {
    pid_a = ReadPidFromFile(pid_a_file);
    pid_b = ReadPidFromFile(pid_b_file);
    return pid_a.has_value() && pid_b.has_value();
  }));
  CHECK(IsProcessAlive(*pid_a));
  CHECK(IsProcessAlive(*pid_b));

  // `read` on each session's pipeline can read its own spill file.
  auto run_read = [&](pike::tools::ToolPipeline& pipe,
                      const std::string& session_id, const std::string& path) {
    std::optional<std::vector<pike::tools::ToolOutcome>> outcomes;
    const pike::tools::ToolBatchContext ctx{
        .bash_session_env =
            pike::tools::BashSessionEnv{.session_id = session_id},
    };
    const std::vector<pike::tools::ToolCallRequest> calls{
        pike::tools::ToolCallRequest{
            .id = "rd_iso",
            .name = "read",
            .arguments = "{\"path\":\"" + path + "\"}"}};
    const pike::OpId op = pipe.StartBatch(
        calls, ctx, [&outcomes](std::vector<pike::tools::ToolOutcome> res) {
          outcomes = std::move(res);
        });
    (void)loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{3});
    REQUIRE(outcomes.has_value());
    REQUIRE(outcomes->size() == 1U);
    return (*outcomes)[0];
  };
  const std::string sess_a_id = coord_a.Snapshot().session_id;
  const std::string sess_b_id = coord_b.Snapshot().session_id;
  CHECK(run_read(pipeline_a, sess_a_id, *job_a.spill_path).success);
  CHECK(run_read(pipeline_b, sess_b_id, *job_b.spill_path).success);

  // Tearing down Session A via NewSession kills ONLY Session A's bg_1 and
  // leaves Session B's bg_1 running undisturbed!
  REQUIRE(
      coord_a.Submit(SessionCommand{pike::session::NewSession{}}).has_value());
  CHECK(WaitForPidDead(loop, *pid_a));
  CHECK(coord_a.quiescent());
  CHECK(coord_b.has_active_background_jobs());
  CHECK(IsProcessAlive(*pid_b));

  // Session B's bg_1 completes naturally and wakes ONLY Session B.
  REQUIRE(PumpUntil(
      loop, [&]() { return b_runs >= 2 && coord_b.quiescent(); },
      std::chrono::seconds{5}));
  CHECK(adapter_a.Requests().size() == 2U);
  REQUIRE(adapter_b.Requests().size() == 3U);
  CHECK(adapter_b.Requests()[2].messages.back().content.find("sess-b-done") !=
        std::string::npos);
  sub_b.Reset();
}

TEST_CASE(
    "SessionCoordinator: destroying coordinator synchronously inside "
    "BackgroundJobFinished during CloseSession is re-entrancy safe") {
  TempWorkspace ws;
  const std::string artifacts = ws.Path() + "/artifacts";
  std::error_code ec;
  std::filesystem::create_directories(artifacts, ec);

  pike::EventLoop loop;
  MockAdapter adapter(MockScript{
      .turns =
          {
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_reent_1", "bash",
                              R"({"command":"sleep 30","background":true})"),
                          MakeToolCall(
                              "tc_reent_2", "bash",
                              R"({"command":"sleep 30","background":true})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Started both."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
          },
  });

  pike::tools::ToolPipeline pipeline(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));
  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  auto coordinator = pike::test::OpenInMemorySession(
      loop, adapter, pipeline, "sess-bg-close-reent", cfg);

  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, *coordinator, SubmitPrompt{.prompt = "start two bg jobs"})
              .has_value());
  REQUIRE(coordinator->Snapshot().active_background_jobs.size() == 2U);

  int finished_events = 0;
  auto sub = coordinator->Subscribe([&](const ReadModelEvent& ev) {
    const auto* patch = std::get_if<ReadModelPatch>(&ev);
    if (patch == nullptr) {
      return;
    }
    if (std::holds_alternative<pike::session::BackgroundJobFinished>(
            patch->payload)) {
      ++finished_events;
      coordinator.reset();
    }
  });

  const auto res =
      coordinator->Submit(SessionCommand{pike::session::CloseSession{}});
  CHECK(res.has_value());
  CHECK(finished_events == 1);
  CHECK(coordinator == nullptr);
  CHECK_FALSE(pipeline.HasActiveBackgroundJobs());
  sub.Reset();
}

TEST_CASE(
    "SessionCoordinator: synthetic background completion during non-PromptRun "
    "work wakes PromptRun immediately after that work finishes") {
  TempWorkspace ws;
  const std::string artifacts = ws.Path() + "/artifacts";
  std::error_code ec;
  std::filesystem::create_directories(artifacts, ec);

  SUBCASE("completes during RunUserBash") {
    pike::EventLoop loop;
    MockAdapter adapter(MockScript{
        .turns =
            {
                MockTurn{
                    .events =
                        {
                            MakeToolCall(
                                "tc_bg_ub", "bash",
                                R"({"command":"sleep 0.25; echo bg-during-user-bash","background":true})"),
                            StreamFinished{FinishReason::kToolCalls},
                        },
                },
                MockTurn{
                    .events =
                        {
                            TextDelta{"Launched bg_1."},
                            StreamFinished{FinishReason::kStop},
                        },
                },
                MockTurn{
                    .events =
                        {
                            TextDelta{"Handled bg completion after user bash."},
                            StreamFinished{FinishReason::kStop},
                        },
                },
            },
    });

    pike::tools::ToolPipeline pipeline(
        loop, MakeBgPipelineConfig(ws.Path(), artifacts));
    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.user_bash_working_directory = ws.Path();
    auto owned_coord = pike::test::OpenInMemorySession(
        loop, adapter, pipeline, "sess-bg-during-user-bash", cfg);
    auto& coordinator = *owned_coord;

    REQUIRE(pike::test::SubmitPromptAndWait(
                loop, coordinator, SubmitPrompt{.prompt = "start bg job"})
                .has_value());
    REQUIRE(coordinator.turn_settled());
    REQUIRE(coordinator.has_active_background_jobs());

    bool user_bash_finished = false;
    bool saw_synthetic_queued_during_user_bash = false;
    auto sub = coordinator.Subscribe([&](const ReadModelEvent& ev) {
      const auto* patch = std::get_if<ReadModelPatch>(&ev);
      if (patch == nullptr) {
        return;
      }
      if (std::holds_alternative<pike::session::UserBashFinished>(
              patch->payload)) {
        user_bash_finished = true;
      }
      if (!user_bash_finished) {
        if (const auto* q = std::get_if<pike::session::QueuedPromptsChanged>(
                &patch->payload)) {
          for (const auto& item : q->prompts) {
            if (item.synthetic) {
              saw_synthetic_queued_during_user_bash = true;
            }
          }
        }
      }
    });

    // Run a user bash command that outlives the background job so bg_1
    // finishes while RunUserBash is active (`HasActiveWork() == true`).
    REQUIRE(coordinator
                .Submit(SessionCommand{pike::session::RunUserBash{
                    .command = "sleep 0.5; echo user-bash-done",
                }})
                .has_value());

    REQUIRE(PumpUntil(
        loop,
        [&]() {
          return user_bash_finished &&
                 coordinator.Snapshot().prompt_runs >= 2U &&
                 coordinator.quiescent();
        },
        std::chrono::seconds{5}));

    CHECK(saw_synthetic_queued_during_user_bash);
    CHECK(coordinator.turn_settled());
    CHECK(coordinator.quiescent());
    REQUIRE(adapter.Requests().size() == 3U);
    CHECK(adapter.Requests()[2].messages.back().content.find(
              "bg-during-user-bash") != std::string::npos);
    sub.Reset();
  }

  SUBCASE("completes during async CompactSession") {
    pike::EventLoop loop;
    // Wraps MockAdapter so the compaction summary Stream (turn index 2)
    // completes asynchronously after bg_1 finishes while CompactSession is
    // still in flight (`active_compact.active == true`).
    class DelayedCompactAdapter final : public pike::ai::ProviderAdapter {
     public:
      DelayedCompactAdapter(pike::EventLoop& loop_ref, MockScript script)
          : loop_(loop_ref), inner_(std::move(script)) {}

      pike::Result<pike::OpId> StartStream(
          const pike::ai::InferenceRequest& request, EventCallback on_event,
          CompletionCallback on_complete) override {
        const std::size_t idx = call_index_++;
        if (idx == 2U) {
          requests_.push_back(request);
          const pike::OpId op = loop_.CreateOp();
          (void)loop_.ScheduleTimerAfter(
              std::chrono::milliseconds{450},
              [this, op, ev = std::move(on_event),
               done = std::move(on_complete)]() mutable {
                if (ev) {
                  ev(TextDelta{"Summary of earlier turns."});
                  ev(StreamFinished{FinishReason::kStop});
                }
                loop_.Complete(op);
                if (done) {
                  done(pike::Ok());
                }
              });
          return op;
        }
        requests_.push_back(request);
        return inner_.StartStream(request, std::move(on_event),
                                  std::move(on_complete));
      }

      bool Cancel(pike::OpId op) override { return inner_.Cancel(op); }
      pike::Result<void> ValidateModel(std::string_view m) const override {
        return inner_.ValidateModel(m);
      }
      pike::Result<void> SelectModel(std::string_view m) override {
        return inner_.SelectModel(m);
      }
      std::optional<pike::ai::ModelInfo> ResolveModel(
          std::string_view m) const override {
        return inner_.ResolveModel(m);
      }
      std::vector<pike::ai::ModelInfo> CatalogModels() const override {
        return inner_.CatalogModels();
      }
      const std::vector<pike::ai::InferenceRequest>& Requests() const noexcept {
        return requests_;
      }

     private:
      pike::EventLoop& loop_;
      MockAdapter inner_;
      std::size_t call_index_{0};
      std::vector<pike::ai::InferenceRequest> requests_{};
    };

    DelayedCompactAdapter adapter(
        loop,
        MockScript{
            .turns =
                {
                    MockTurn{
                        .events =
                            {
                                MakeToolCall(
                                    "tc_bg_cmp", "bash",
                                    R"({"command":"sleep 0.2; echo bg-during-compact","background":true})"),
                                StreamFinished{FinishReason::kToolCalls},
                            },
                    },
                    MockTurn{
                        .events =
                            {
                                TextDelta{"Launched bg_1 before compact."},
                                StreamFinished{FinishReason::kStop},
                            },
                    },
                    // Turn 4 (inner index 2): synthetic wakeup PromptRun after
                    // compaction finishes.
                    MockTurn{
                        .events =
                            {
                                TextDelta{
                                    "Handled bg completion after compact."},
                                StreamFinished{FinishReason::kStop},
                            },
                    },
                },
        });

    const std::string session_dir = ws.Path() + "/compact-sessions";
    std::filesystem::create_directories(session_dir, ec);
    std::string seeded_locator;
    {
      pike::EventLoop seed_loop;
      MockScript seed_script;
      for (int i = 0; i < 6; ++i) {
        seed_script.turns.push_back(
            pike::test::TextTurn("prior assistant reply " + std::to_string(i) +
                                 " " + std::string(200, 'b')));
      }
      MockAdapter seed_adapter(std::move(seed_script));
      pike::tools::ToolPipeline seed_pipe(
          seed_loop, MakeBgPipelineConfig(ws.Path(), artifacts));
      auto seed_coord = pike::test::OpenDurableSession(
          seed_loop, seed_adapter, seed_pipe,
          SessionOpenSpec::New("sess-bg-during-compact", session_dir),
          {.model = "mock-model"});
      for (int i = 0; i < 6; ++i) {
        REQUIRE(pike::test::SubmitPromptAndWait(
                    seed_loop, *seed_coord,
                    SubmitPrompt{"prior user message " + std::to_string(i) +
                                 " " + std::string(200, 'a')})
                    .has_value());
      }
      seeded_locator = seed_coord->Snapshot().session_locator;
    }

    pike::tools::ToolPipeline pipeline(
        loop, MakeBgPipelineConfig(ws.Path(), artifacts));
    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.compaction.keep_recent_tokens = 20;
    auto owned_coord = pike::test::OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::Open(seeded_locator, session_dir), cfg);
    auto& coordinator = *owned_coord;

    REQUIRE(pike::test::SubmitPromptAndWait(
                loop, coordinator, SubmitPrompt{.prompt = "start bg job"})
                .has_value());
    REQUIRE(coordinator.turn_settled());
    REQUIRE(coordinator.has_active_background_jobs());

    bool compaction_finished = false;
    auto sub = coordinator.Subscribe([&](const ReadModelEvent& ev) {
      const auto* patch = std::get_if<ReadModelPatch>(&ev);
      if (patch != nullptr &&
          std::holds_alternative<pike::session::CompactionFinished>(
              patch->payload)) {
        compaction_finished = true;
      }
    });

    REQUIRE(coordinator.Submit(SessionCommand{pike::session::CompactSession{}})
                .has_value());

    REQUIRE(PumpUntil(
        loop,
        [&]() {
          return compaction_finished &&
                 coordinator.Snapshot().prompt_runs >= 2U &&
                 coordinator.quiescent();
        },
        std::chrono::seconds{5}));

    CHECK(coordinator.turn_settled());
    CHECK(coordinator.quiescent());
    REQUIRE(adapter.Requests().size() == 4U);
    CHECK(adapter.Requests()[3].messages.back().content.find(
              "bg-during-compact") != std::string::npos);
    sub.Reset();
  }
}

TEST_CASE(
    "SessionCoordinator: ClearQueuedPrompts clears user prompts while "
    "preserving queued synthetic background completions") {
  TempWorkspace ws;
  const std::string artifacts = ws.Path() + "/artifacts";
  std::error_code ec;
  std::filesystem::create_directories(artifacts, ec);

  pike::EventLoop loop;
  MockAdapter adapter(MockScript{
      .turns =
          {
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_bg_clear", "bash",
                              R"({"command":"sleep 0.2; echo bg-preserved-across-clear","background":true})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Started bg_1."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
              MockTurn{
                  .events =
                      {
                          MakeToolCall(
                              "tc_fg_hold", "bash",
                              R"({"command":"sleep 0.6; echo fg-ok","timeout":2})"),
                          StreamFinished{FinishReason::kToolCalls},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{"Foreground done."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
              MockTurn{
                  .events =
                      {
                          TextDelta{
                              "Acknowledged preserved synthetic completion."},
                          StreamFinished{FinishReason::kStop},
                      },
              },
          },
  });

  pike::tools::ToolPipeline pipeline(
      loop, MakeBgPipelineConfig(ws.Path(), artifacts));
  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  auto owned_coord = pike::test::OpenInMemorySession(
      loop, adapter, pipeline, "sess-bg-clear-preserves-synth", cfg);
  auto& coordinator = *owned_coord;

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{.prompt = "launch bg"})
              .has_value());
  REQUIRE(coordinator.has_active_background_jobs());

  // Start a foreground run that holds the session busy while bg_1 finishes.
  REQUIRE(
      coordinator.Submit(SessionCommand{SubmitPrompt{.prompt = "hold busy"}})
          .has_value());
  REQUIRE(coordinator
              .Submit(SessionCommand{SubmitPrompt{
                  .prompt = "user queued note",
                  .delivery = pike::session::PromptDelivery::kFollowUp,
              }})
              .has_value());

  // Wait until both the user prompt and the synthetic bg completion are queued.
  REQUIRE(PumpUntil(
      loop,
      [&]() {
        bool has_user = false;
        bool has_synth = false;
        for (const auto& qp : coordinator.Snapshot().queued_prompts) {
          if (qp.synthetic) {
            has_synth = true;
          } else {
            has_user = true;
          }
        }
        return has_user && has_synth;
      },
      std::chrono::seconds{3}));

  // ClearQueuedPrompts must drop ONLY the user prompt and keep the synthetic
  // background completion queued.
  REQUIRE(
      coordinator.Submit(SessionCommand{pike::session::ClearQueuedPrompts{}})
          .has_value());
  REQUIRE(coordinator.Snapshot().queued_prompts.size() == 1U);
  CHECK(coordinator.Snapshot().queued_prompts[0].synthetic == true);

  // Wait for the run to drain the preserved synthetic completion and settle.
  REQUIRE(PumpUntil(
      loop, [&]() { return coordinator.quiescent(); },
      std::chrono::seconds{5}));
  REQUIRE(adapter.Requests().size() == 5U);
  const auto& final_msgs = adapter.Requests()[4].messages;
  REQUIRE(!final_msgs.empty());
  CHECK(final_msgs.back().content.find("bg-preserved-across-clear") !=
        std::string::npos);
  for (const auto& msg : final_msgs) {
    CHECK(msg.content.find("user queued note") == std::string::npos);
  }
}
