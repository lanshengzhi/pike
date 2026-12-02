#include "BashExecutor.hpp"

#include "BashKernelTypes.hpp"
#include "BashPrepare.hpp"
#include "BashRender.hpp"

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::tools::detail {

namespace {

std::uint64_t CurrentEpochMs() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now);
  return ms.count() > 0 ? static_cast<std::uint64_t>(ms.count()) : 0U;
}

std::uint64_t ElapsedWallMs(pike::EventLoop::Deadline started_at) noexcept {
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      pike::EventLoop::Now() - started_at);
  return elapsed.count() > 0 ? static_cast<std::uint64_t>(elapsed.count()) : 0U;
}

pike::Error MakeMaxBackgroundJobsError(std::size_t max_jobs) {
  return pike::MakeError(
      pike::ErrorCode::kToolExecutionFailed,
      "too many running background jobs (max " + std::to_string(max_jobs) +
          "): stop one with bash_stop or wait for completion");
}

// Single-shot coroutine awaiter for `BashExecutor::StartStopJob`.
class StopJobAwaiter {
 public:
  StopJobAwaiter(pike::WeakHandle<BashExecutor> owner, std::string job_id)
      : owner_(std::move(owner)), job_id_(std::move(job_id)) {}

  StopJobAwaiter(const StopJobAwaiter&) = delete;
  StopJobAwaiter& operator=(const StopJobAwaiter&) = delete;
  StopJobAwaiter(StopJobAwaiter&&) = delete;
  StopJobAwaiter& operator=(StopJobAwaiter&&) = delete;

  ~StopJobAwaiter() {
    if (state_ != nullptr) {
      state_->detached = true;
      state_->awaiting = {};
      if (!state_->done) {
        state_->done = true;
        pike::AsyncOp inner = std::move(state_->op);
        state_->op = {};
        inner.Cancel();
      }
    }
  }

  [[nodiscard]] bool await_ready() noexcept { return false; }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    BashExecutor* exec = owner_.Get();
    if (exec == nullptr) {
      immediate_ =
          pike::Fail(pike::ErrorCode::kCancelled, "bash executor destroyed");
      return false;
    }
    auto state = std::make_shared<SharedState>();
    state->awaiting = awaiting;
    state->suspending = true;
    state_ = state;

    pike::AsyncOp op = exec->StartStopJob(
        job_id_, [state](pike::Result<BashExecutor::StopResult> res) {
          if (state->done) {
            return;
          }
          state->done = true;
          state->op = {};
          if (res.has_value()) {
            state->result.emplace(std::move(res->completed));
          } else {
            state->result.emplace(std::unexpected(std::move(res.error())));
          }
          if (!state->suspending && !state->detached && state->awaiting) {
            const auto handle = std::exchange(state->awaiting, {});
            handle.resume();
          }
        });

    if (state->done) {
      state->suspending = false;
      return false;
    }
    state->op = std::move(op);
    state->suspending = false;
    return !state->done;
  }

  [[nodiscard]] pike::Result<BackgroundJobCompleted> await_resume() {
    if (state_ != nullptr && state_->result.has_value()) {
      return std::move(*state_->result);
    }
    if (immediate_.has_value()) {
      return std::move(*immediate_);
    }
    return pike::Fail(pike::ErrorCode::kCancelled, "stop cancelled");
  }

 private:
  struct SharedState {
    std::coroutine_handle<> awaiting{};
    pike::AsyncOp op{};
    std::optional<pike::Result<BackgroundJobCompleted>> result{};
    bool suspending{false};
    bool done{false};
    bool detached{false};
  };

  pike::WeakHandle<BashExecutor> owner_{};
  std::string job_id_{};
  std::shared_ptr<SharedState> state_{};
  std::optional<pike::Result<BackgroundJobCompleted>> immediate_{};
};

}  // namespace

struct BashExecutor::Execution {
  enum class Phase : std::uint8_t { kForeground = 0, kDetached, kFinished };

  Execution(pike::EventLoop& loop_ref, pike::EventLoop::Deadline start_time,
            std::uint64_t start_epoch_ms, std::string display_cmd,
            bash_kernel::BashBudget budget,
            bash_kernel::RollingSpillConfig spill_cfg, ToolCallRequest req,
            ToolCallback cb, RawBashCallback raw_cb, bool emit_output,
            bool bg_requested, std::optional<std::uint64_t> fg_timeout_ms,
            std::optional<std::uint64_t> req_timeout_ms,
            std::optional<std::uint64_t> bg_hard_timeout_ms, bool clamped)
      : loop(loop_ref),
        started_at(start_time),
        started_ms(start_epoch_ms),
        display_command(std::move(display_cmd)),
        shaper(budget, std::move(spill_cfg)),
        request(std::move(req)),
        on_complete(std::move(cb)),
        on_raw_complete(std::move(raw_cb)),
        emit_output_observer(emit_output),
        background_requested(bg_requested),
        foreground_timeout_ms(fg_timeout_ms),
        requested_timeout_ms(req_timeout_ms),
        background_hard_timeout_ms(bg_hard_timeout_ms),
        timeout_clamped(clamped) {}

  void CancelDetachTimer() noexcept {
    if (detach_timer_op != 0) {
      (void)loop.CancelTimer(detach_timer_op);
      detach_timer_op = 0;
    }
  }

  void CancelSettleTimer() noexcept {
    if (settle_timer_op != 0) {
      (void)loop.CancelTimer(settle_timer_op);
      settle_timer_op = 0;
    }
  }

  void CancelHardTimeoutTimer() noexcept {
    if (hard_timeout_timer_op != 0) {
      (void)loop.CancelTimer(hard_timeout_timer_op);
      hard_timeout_timer_op = 0;
    }
  }

  void CancelAllTimers() noexcept {
    CancelDetachTimer();
    CancelSettleTimer();
    CancelHardTimeoutTimer();
  }

  pike::EventLoop& loop;
  Phase phase{Phase::kForeground};
  pike::OpId proc_op{0};
  pike::EventLoop::Deadline started_at;
  std::uint64_t started_ms{0};
  std::string display_command{};
  bash_kernel::OutputShaper shaper;
  ToolCallRequest request;
  ToolCallback on_complete;
  RawBashCallback on_raw_complete;
  bool emit_output_observer{true};
  bool background_requested{false};
  std::optional<std::uint64_t> foreground_timeout_ms{};
  std::optional<std::uint64_t> requested_timeout_ms{};
  std::optional<std::uint64_t> background_hard_timeout_ms{};
  bool timeout_clamped{false};
  pike::OpId detach_timer_op{0};
  pike::OpId settle_timer_op{0};
  pike::OpId hard_timeout_timer_op{0};
  bool interrupt_requested{false};
  bool cap_overflow_timeout{false};
  std::size_t cap_overflow_max_jobs{0};
  bool hard_timed_out{false};
  bool stop_requested{false};
  // Populated in-place upon transition to `Phase::kDetached`.
  std::string job_id{};
  std::uint64_t seq{0};
  bool auto_backgrounded{false};
  std::vector<StopWaiter> stop_waiters{};
};

BashExecutor::BashExecutor(
    pike::EventLoop& loop, BashConfig config, std::string workspace_root,
    std::string artifacts_dir, ToolPipeline::OutputObserver on_output,
    ToolPipeline::BackgroundJobStartedObserver on_started,
    ToolPipeline::BackgroundJobCompletedObserver on_completed)
    : loop_(loop),
      config_(std::move(config)),
      max_jobs_(config_.max_background_jobs > 0U
                    ? config_.max_background_jobs
                    : bash_kernel::kDefaultMaxBackgroundJobs),
      workspace_root_(std::move(workspace_root)),
      artifacts_dir_(std::move(artifacts_dir)),
      output_observer_(std::move(on_output)),
      on_started_(std::move(on_started)),
      on_completed_(std::move(on_completed)),
      procs_(loop) {}

BashExecutor::~BashExecutor() {
  lifetime_.Invalidate();

  auto foreground = std::move(foreground_executions_);
  foreground_executions_.clear();
  for (auto& [op, exec] : foreground) {
    (void)procs_.Cancel(op);
    CompleteForeground(/*cur=*/nullptr, exec,
                       bash_kernel::Aborted{.still_stopping = true});
  }
  foreground.clear();

  (void)TerminateAllForTeardown(/*reset_ids=*/true);

  if (!fallback_spill_dir_.empty()) {
    std::error_code ec;
    (void)std::filesystem::remove_all(fallback_spill_dir_, ec);
    fallback_spill_dir_.clear();
  }
}

void BashExecutor::UpdateWorkspaceRoot(std::string workspace_root) {
  workspace_root_ = std::move(workspace_root);
}

void BashExecutor::SetOutputObserver(ToolPipeline::OutputObserver observer) {
  output_observer_ = std::move(observer);
}

void BashExecutor::SetStartedObserver(
    ToolPipeline::BackgroundJobStartedObserver observer) {
  on_started_ = std::move(observer);
}

void BashExecutor::SetCompletedObserver(
    ToolPipeline::BackgroundJobCompletedObserver observer) {
  on_completed_ = std::move(observer);
}

std::string BashExecutor::ResolveNormalizedArtifactsDir() const {
  namespace fs = std::filesystem;
  if (artifacts_dir_.empty()) {
    return {};
  }
  fs::path base{artifacts_dir_};
  if (base.is_relative()) {
    if (!workspace_root_.empty()) {
      base = fs::path{workspace_root_} / base;
    } else {
      std::error_code ec;
      const fs::path abs = fs::absolute(base, ec);
      if (!ec && !abs.empty()) {
        base = abs;
      }
    }
  }
  base = base.lexically_normal();
  if (base.is_relative()) {
    std::error_code ec;
    const fs::path abs = fs::absolute(base, ec);
    if (!ec && !abs.empty()) {
      base = abs.lexically_normal();
    }
  }
  return base.generic_string();
}

std::string BashExecutor::ResolveSpillDir(std::string_view session_id) {
  namespace fs = std::filesystem;
  const std::string artifacts_root = ResolveNormalizedArtifactsDir();
  if (!artifacts_root.empty()) {
    const fs::path session_dir =
        fs::path{artifacts_root} /
        bash_kernel::SanitizeSpillSegment(session_id, "default");
    return session_dir.generic_string();
  }
  if (!fallback_spill_dir_.empty()) {
    return fallback_spill_dir_;
  }
  std::error_code ec;
  fs::path tmp_base = fs::temp_directory_path(ec);
  if (ec || tmp_base.empty()) {
    tmp_base = "/tmp";
  }
  std::string tmpl = (tmp_base / "pike-bash-spill-XXXXXX").generic_string();
  if (char* made = ::mkdtemp(tmpl.data()); made != nullptr) {
    fallback_spill_dir_ = made;
    return fallback_spill_dir_;
  }
  return {};
}

BackgroundJobSnapshot BashExecutor::MakeSnapshot(const Execution& exec) {
  return BackgroundJobSnapshot{
      .job_id = exec.job_id,
      .tool_call_id = exec.request.id,
      .display_command = exec.display_command,
      .started_ms = exec.started_ms,
      .spill_path = exec.shaper.CurrentSpillPath(),
      .running = true,
      .auto_backgrounded = exec.auto_backgrounded,
  };
}

std::vector<BackgroundJobSnapshot> BashExecutor::ActiveSnapshots() const {
  std::vector<const Execution*> ordered;
  ordered.reserve(running_jobs_.size());
  for (const auto& [id, exec] : running_jobs_) {
    (void)id;
    ordered.push_back(exec.get());
  }
  std::sort(
      ordered.begin(), ordered.end(),
      [](const Execution* a, const Execution* b) { return a->seq < b->seq; });
  std::vector<BackgroundJobSnapshot> snapshots;
  snapshots.reserve(ordered.size());
  for (const Execution* exec : ordered) {
    snapshots.push_back(MakeSnapshot(*exec));
  }
  return snapshots;
}

void BashExecutor::ScheduleHardTimeout(const std::shared_ptr<Execution>& exec,
                                       std::uint64_t timeout_ms) {
  exec->CancelHardTimeoutTimer();
  const auto weak = lifetime_.Weak();
  const pike::EventLoop::Milliseconds delay{
      static_cast<std::int64_t>(timeout_ms)};
  exec->hard_timeout_timer_op = loop_.ScheduleTimerAfter(
      delay, [weak, exec]() { HandleHardTimeoutExpired(weak, exec); });
}

void BashExecutor::HandleOutput(const pike::WeakHandle<BashExecutor>& owner,
                                const std::shared_ptr<Execution>& exec,
                                pike::ProcDriver::Stream stream,
                                std::string_view data) {
  BashExecutor* cur = owner.Get();
  if (cur == nullptr || exec->phase == Execution::Phase::kFinished) {
    return;
  }
  if (exec->phase == Execution::Phase::kDetached) {
    (void)exec->shaper.FeedRaw(data);
    return;
  }
  const std::string sanitized = exec->shaper.FeedRaw(data);
  if (exec->emit_output_observer && !sanitized.empty() &&
      !exec->shaper.IsBinary()) {
    if (auto on_output = cur->output_observer_) {
      on_output(ToolOutputChunk{
          .tool_call_id = exec->request.id,
          .tool_name = exec->request.name,
          .stream = stream == pike::ProcDriver::Stream::kStdout
                        ? ToolOutputStream::kStdout
                        : ToolOutputStream::kStderr,
          .text = sanitized,
      });
    }
  }
}

void BashExecutor::HandleExit(const pike::WeakHandle<BashExecutor>& owner,
                              const std::shared_ptr<Execution>& exec,
                              const pike::ProcDriver::Outcome& outcome) {
  BashExecutor* cur = owner.Get();
  if (cur == nullptr || exec->phase == Execution::Phase::kFinished) {
    return;
  }
  if (exec->phase == Execution::Phase::kDetached) {
    cur->CompleteDetached(exec, outcome);
    return;
  }
  if (exec->cap_overflow_timeout) {
    std::string notice =
        "[Note: could not auto-background because the maximum of " +
        std::to_string(exec->cap_overflow_max_jobs) +
        " running background jobs is already reached; terminated "
        "synchronously instead]";
    CompleteForeground(
        cur, exec,
        bash_kernel::TimedOut{
            .timeout_ms = exec->foreground_timeout_ms.value_or(0U),
        },
        std::move(notice));
    return;
  }
  const std::optional<std::uint64_t> effective_timeout_ms =
      exec->background_requested ? exec->background_hard_timeout_ms
                                 : exec->foreground_timeout_ms;
  bash_kernel::ExecutionStop stop = bash_kernel::MapProcOutcomeToExecutionStop(
      outcome, effective_timeout_ms,
      /*force_timed_out=*/exec->hard_timed_out,
      /*force_aborted=*/exec->interrupt_requested);
  CompleteForeground(cur, exec, std::move(stop));
}

void BashExecutor::RequestInterrupt(const pike::WeakHandle<BashExecutor>& owner,
                                    const std::shared_ptr<Execution>& exec) {
  if (exec->phase != Execution::Phase::kForeground ||
      exec->interrupt_requested) {
    return;
  }
  exec->interrupt_requested = true;
  exec->CancelAllTimers();
  BashExecutor* cur = owner.Get();
  if (cur == nullptr) {
    CompleteForeground(nullptr, exec,
                       bash_kernel::Aborted{.still_stopping = false});
    return;
  }
  (void)cur->procs_.Cancel(exec->proc_op);
  const pike::EventLoop::Milliseconds settle_wait = std::max(
      pike::EventLoop::Milliseconds{0}, cur->config_.interrupt_settle_wait);
  exec->settle_timer_op =
      cur->loop_.ScheduleTimerAfter(settle_wait, [owner, exec]() {
        exec->settle_timer_op = 0;
        CompleteForeground(owner.Get(), exec,
                           bash_kernel::Aborted{.still_stopping = true});
      });
}

void BashExecutor::HandleHardTimeoutExpired(
    const pike::WeakHandle<BashExecutor>& owner,
    const std::shared_ptr<Execution>& exec) {
  exec->hard_timeout_timer_op = 0;
  if (exec->phase == Execution::Phase::kFinished || exec->stop_requested ||
      exec->hard_timed_out || exec->interrupt_requested) {
    return;
  }
  BashExecutor* cur = owner.Get();
  if (cur == nullptr) {
    return;
  }
  exec->hard_timed_out = true;
  exec->CancelDetachTimer();
  (void)cur->procs_.Cancel(exec->proc_op);
}

void BashExecutor::HandleDetachWindowExpired(
    const pike::WeakHandle<BashExecutor>& owner,
    const std::shared_ptr<Execution>& exec) {
  exec->detach_timer_op = 0;
  if (exec->phase != Execution::Phase::kForeground ||
      exec->interrupt_requested || exec->hard_timed_out) {
    return;
  }
  BashExecutor* cur = owner.Get();
  if (cur == nullptr) {
    return;
  }
  if (!cur->CanAdopt()) {
    exec->cap_overflow_max_jobs = cur->max_jobs_;
    if (!exec->background_requested) {
      exec->cap_overflow_timeout = true;
      (void)cur->procs_.Cancel(exec->proc_op);
      return;
    }
    exec->phase = Execution::Phase::kFinished;
    exec->CancelAllTimers();
    if (exec->proc_op != 0) {
      cur->foreground_executions_.erase(exec->proc_op);
      (void)cur->procs_.Cancel(exec->proc_op);
    }
    (void)exec->shaper.FlushLive();
    (void)exec->shaper.Finish();
    if (auto cb = std::move(exec->on_complete)) {
      cb(FailOutcome(exec->request,
                     MakeMaxBackgroundJobsError(cur->max_jobs_)));
    }
    return;
  }

  exec->shaper.MaterializeSpill();
  bash_kernel::BashOutputSummary preview = exec->shaper.Snapshot();
  const bool auto_bg = !exec->background_requested;
  const std::uint64_t seq = cur->next_job_seq_++;
  std::string job_id = "bg_" + std::to_string(seq);

  // Transition in-place to detached Background Job BEFORE invoking
  // `on_started_` so re-entrant `CancelActive()` spares the detached job and
  // re-entrant destruction tears it down cleanly.
  if (exec->proc_op != 0) {
    cur->foreground_executions_.erase(exec->proc_op);
  }
  exec->CancelSettleTimer();
  exec->phase = Execution::Phase::kDetached;
  exec->seq = seq;
  exec->job_id = job_id;
  exec->auto_backgrounded = auto_bg;

  const BackgroundJobSnapshot snapshot = MakeSnapshot(*exec);
  cur->running_jobs_.emplace(job_id, exec);
  if (auto on_started = cur->on_started_) {
    on_started(snapshot);
  }
  if (!owner.Alive()) {
    if (auto cb = std::move(exec->on_complete)) {
      cb(FailOutcome(exec->request, pike::MakeError(pike::ErrorCode::kCancelled,
                                                    "Operation aborted")));
    }
    return;
  }

  const bash_kernel::BashOutcome detach_outcome{
      .stop =
          bash_kernel::Detached{
              .job_id = job_id,
              .auto_backgrounded = auto_bg,
          },
      .job_id = job_id,
      .wall_time_ms = ElapsedWallMs(exec->started_at),
      .foreground_timeout_ms = exec->foreground_timeout_ms,
      .requested_timeout_ms = exec->requested_timeout_ms,
      .timeout_clamped = exec->timeout_clamped,
      .output = std::move(preview),
  };
  ToolOutcome tool =
      bash_kernel::RenderBashToolOutcome(exec->request, detach_outcome);
  if (auto cb = std::move(exec->on_complete)) {
    cb(std::move(tool));
  }
}

void BashExecutor::CompleteForeground(BashExecutor* cur,
                                      const std::shared_ptr<Execution>& exec,
                                      bash_kernel::ExecutionStop stop,
                                      std::string extra_note) {
  if (exec->phase != Execution::Phase::kForeground) {
    return;
  }
  exec->phase = Execution::Phase::kFinished;
  exec->CancelAllTimers();
  if (cur != nullptr && exec->proc_op != 0) {
    cur->foreground_executions_.erase(exec->proc_op);
  }
  const std::uint64_t wall_ms = ElapsedWallMs(exec->started_at);
  const std::string trailing = exec->shaper.FlushLive();
  if (cur != nullptr && exec->emit_output_observer && !trailing.empty() &&
      !exec->shaper.IsBinary()) {
    if (auto on_output = cur->output_observer_) {
      on_output(ToolOutputChunk{
          .tool_call_id = exec->request.id,
          .tool_name = exec->request.name,
          .stream = ToolOutputStream::kStdout,
          .text = trailing,
      });
    }
  }
  bash_kernel::BashOutputSummary summary = exec->shaper.Finish();
  bash_kernel::BashOutcome bash_outcome{
      .stop = std::move(stop),
      .wall_time_ms = wall_ms,
      .foreground_timeout_ms = exec->foreground_timeout_ms,
      .requested_timeout_ms = exec->requested_timeout_ms,
      .timeout_clamped = exec->timeout_clamped,
      .extra_note = std::move(extra_note),
      .output = std::move(summary),
  };
  if (auto raw_cb = std::move(exec->on_raw_complete)) {
    raw_cb(std::move(bash_outcome));
    return;
  }
  ToolOutcome tool =
      bash_kernel::RenderBashToolOutcome(exec->request, bash_outcome);
  if (auto cb = std::move(exec->on_complete)) {
    cb(std::move(tool));
  }
}

void BashExecutor::CompleteDetached(const std::shared_ptr<Execution>& exec,
                                    const pike::ProcDriver::Outcome& outcome) {
  if (exec->phase != Execution::Phase::kDetached) {
    return;
  }
  exec->phase = Execution::Phase::kFinished;
  exec->CancelAllTimers();
  running_jobs_.erase(exec->job_id);

  const std::uint64_t wall_ms = ElapsedWallMs(exec->started_at);
  (void)exec->shaper.FlushLive();
  bash_kernel::BashOutputSummary summary = exec->shaper.Finish();

  const bash_kernel::ExecutionStop stop =
      bash_kernel::MapProcOutcomeToExecutionStop(
          outcome, exec->background_hard_timeout_ms, exec->hard_timed_out,
          exec->stop_requested);
  const bash_kernel::BashOutcome bash_outcome{
      .stop = stop,
      .job_id = exec->job_id,
      .wall_time_ms = wall_ms,
      .foreground_timeout_ms = exec->foreground_timeout_ms,
      .requested_timeout_ms = exec->requested_timeout_ms,
      .timeout_clamped = exec->timeout_clamped,
      .output = std::move(summary),
  };

  const ToolCallRequest synth_req{
      .id = exec->request.id,
      .name = "bash",
  };
  const bash_kernel::RenderedBashOutcome rendered =
      bash_kernel::RenderBashOutcomeWithDetails(synth_req, bash_outcome);

  BackgroundJobCompleted completed{
      .summary =
          BackgroundJobSummary{
              .job_id = exec->job_id,
              .tool_call_id = exec->request.id,
              .display_command = exec->display_command,
              .execution_stop = rendered.details.execution_stop,
              .exit_code = rendered.details.exit_code,
              .signal = rendered.details.signal,
              .signal_name = rendered.details.signal_name,
              .wall_time_ms = wall_ms,
              .success = rendered.tool.success,
              .truncated = rendered.details.truncated,
              .binary = rendered.details.binary,
              .orphaned_processes_killed =
                  rendered.details.orphaned_processes_killed,
              .stopped_by_request = exec->stop_requested,
              .spill_path = rendered.details.spill_path,
              .details_json =
                  rendered.tool.structured_json.value_or(std::string{}),
          },
      .rendered_output = rendered.tool.content,
  };

  finished_jobs_.insert_or_assign(exec->job_id, completed);

  const auto weak = lifetime_.Weak();
  auto waiters = std::move(exec->stop_waiters);
  for (StopWaiter& waiter : waiters) {
    if (waiter.callback) {
      waiter.callback(StopResult{
          .already_finished = false,
          .completed = completed,
      });
    }
  }
  if (BashExecutor* cur = weak.Get()) {
    if (auto on_completed = cur->on_completed_) {
      on_completed(completed);
    }
  }
}

pike::AsyncOp BashExecutor::StartBash(const ToolCallRequest& request,
                                      const BashArgs& args,
                                      const BashSessionEnv& bash_env,
                                      ToolCallback on_complete) {
  const bash_kernel::BashBudget budget{
      .max_lines = config_.max_output_lines,
      .max_chars = config_.max_output_chars,
      .max_est_tokens = config_.max_output_est_tokens,
      .per_line_cap = bash_kernel::kDefaultPerLineCap,
  };
  return StartBashInternal(
      request, args, bash_env, config_.background_tasks_enabled,
      /*emit_output_observer=*/true, budget, std::move(on_complete), {});
}

pike::AsyncOp BashExecutor::StartBashForScript(const ToolCallRequest& request,
                                               const BashArgs& args,
                                               const BashSessionEnv& bash_env,
                                               bash_kernel::BashBudget budget,
                                               RawBashCallback on_complete) {
  return StartBashInternal(request, args, bash_env,
                           /*allow_background=*/false,
                           /*emit_output_observer=*/false, budget, {},
                           std::move(on_complete));
}

pike::AsyncOp BashExecutor::StartBashInternal(
    const ToolCallRequest& request, const BashArgs& args,
    const BashSessionEnv& bash_env, bool allow_background,
    bool emit_output_observer, bash_kernel::BashBudget budget,
    ToolCallback on_complete, RawBashCallback on_raw_complete) {
  const tool_wire::BashWire wire{
      .command = args.command,
      .timeout = args.timeout_seconds,
      .background = args.background,
  };
  const bash_kernel::BashPrepareConfig prepare_cfg{
      .workspace_root = workspace_root_,
      .background_tasks_enabled = allow_background,
      .default_foreground_timeout_ms =
          config_.default_timeout.count() > 0
              ? static_cast<std::uint64_t>(config_.default_timeout.count())
              : 0U,
  };
  pike::Result<bash_kernel::BashRequest> prepared =
      bash_kernel::PrepareBashRequest(wire, prepare_cfg, bash_env);
  if (!prepared.has_value()) {
    if (on_raw_complete) {
      on_raw_complete(std::unexpected(std::move(prepared.error())));
    } else if (on_complete) {
      on_complete(FailOutcome(request, std::move(prepared.error())));
    }
    return {};
  }

  if (prepared->background_requested && !CanAdopt()) {
    if (on_raw_complete) {
      on_raw_complete(std::unexpected(MakeMaxBackgroundJobsError(max_jobs_)));
    } else if (on_complete) {
      on_complete(FailOutcome(request, MakeMaxBackgroundJobsError(max_jobs_)));
    }
    return {};
  }

  const auto started_at = pike::EventLoop::Now();
  const std::uint64_t started_ms = CurrentEpochMs();

  pike::ProcDriver::SpawnConfig spawn_cfg{
      .retain_output = false,
      .merge_stderr = true,
      .termination_grace =
          std::max(pike::EventLoop::Milliseconds{0}, config_.termination_grace),
      .orphan_pipe_drain_window =
          std::max(pike::EventLoop::Milliseconds{0}, config_.orphan_pipe_drain),
      .working_directory = prepared->workspace_root,
      .env_set = prepared->child_env.env_set,
      .env_unset = prepared->child_env.env_unset,
  };

  const bash_kernel::RollingSpillConfig spill_cfg{
      .spill_dir = ResolveSpillDir(bash_env.session_id),
      .file_stem = request.id,
      .compact_watermark_bytes = config_.spill_compact_watermark_bytes,
      .head_bytes = config_.spill_head_bytes,
      .tail_bytes = config_.spill_tail_bytes,
  };

  auto exec = std::make_shared<Execution>(
      loop_, started_at, started_ms, prepared->display_command, budget,
      spill_cfg, request, std::move(on_complete), std::move(on_raw_complete),
      emit_output_observer, prepared->background_requested,
      prepared->foreground_timeout_ms, prepared->requested_timeout_ms,
      prepared->background_hard_timeout_ms, prepared->timeout_clamped);
  const auto owner = lifetime_.Weak();
  auto spawned = procs_.Spawn(
      {prepared->shell.executable, "-c", prepared->raw_command},
      std::move(spawn_cfg),
      [owner, exec](pike::ProcDriver::Stream stream, std::string_view data) {
        HandleOutput(owner, exec, stream, data);
      },
      [owner, exec](pike::OpId, const pike::ProcDriver::Outcome& outcome) {
        HandleExit(owner, exec, outcome);
      });
  if (!spawned.has_value()) {
    exec->phase = Execution::Phase::kFinished;
    bash_kernel::BashOutcome failed_outcome{
        .stop =
            bash_kernel::SpawnFailed{
                .err_no = static_cast<int>(spawned.error().sys_or_http_code),
                .detail = spawned.error().message,
            },
        .foreground_timeout_ms = exec->foreground_timeout_ms,
        .requested_timeout_ms = exec->requested_timeout_ms,
        .timeout_clamped = exec->timeout_clamped,
    };
    if (auto raw_cb = std::move(exec->on_raw_complete)) {
      raw_cb(std::move(failed_outcome));
    } else if (auto cb = std::move(exec->on_complete)) {
      cb(bash_kernel::RenderBashToolOutcome(exec->request, failed_outcome));
    }
    return {};
  }

  const pike::OpId proc_op = *spawned;
  exec->proc_op = proc_op;
  foreground_executions_.emplace(proc_op, exec);

  // Single hard-timeout timer mechanism for synchronous kill-on-timeout
  // (`!allow_background`) and explicit `background: true` + `timeout`.
  if (!allow_background) {
    if (prepared->foreground_timeout_ms.has_value() &&
        *prepared->foreground_timeout_ms > 0U) {
      ScheduleHardTimeout(exec, *prepared->foreground_timeout_ms);
    }
  } else {
    if (prepared->background_requested &&
        prepared->background_hard_timeout_ms.has_value() &&
        *prepared->background_hard_timeout_ms > 0U) {
      ScheduleHardTimeout(exec, *prepared->background_hard_timeout_ms);
    }
    std::optional<pike::EventLoop::Milliseconds> detach_delay{};
    if (prepared->background_requested) {
      detach_delay = std::max(pike::EventLoop::Milliseconds{0},
                              config_.background_launch_window);
    } else if (prepared->foreground_timeout_ms.has_value()) {
      detach_delay = pike::EventLoop::Milliseconds{
          static_cast<std::int64_t>(*prepared->foreground_timeout_ms)};
    }
    if (detach_delay.has_value()) {
      exec->detach_timer_op = loop_.ScheduleTimerAfter(
          *detach_delay,
          [owner, exec]() { HandleDetachWindowExpired(owner, exec); });
    }
  }

  return pike::AsyncOp{
      .op = proc_op,
      .cancel = [owner, exec]() { RequestInterrupt(owner, exec); },
  };
}

void BashExecutor::RemoveStopWaiter(std::string_view job_id,
                                    std::uint64_t waiter_id) {
  const auto it = running_jobs_.find(std::string{job_id});
  if (it == running_jobs_.end()) {
    return;
  }
  auto& waiters = it->second->stop_waiters;
  waiters.erase(std::remove_if(waiters.begin(), waiters.end(),
                               [waiter_id](const StopWaiter& w) {
                                 return w.id == waiter_id;
                               }),
                waiters.end());
}

pike::AsyncOp BashExecutor::StartStopJob(std::string_view job_id,
                                         StopCallback cb) {
  const std::string key{job_id};
  if (const auto fin = finished_jobs_.find(key); fin != finished_jobs_.end()) {
    if (cb) {
      cb(StopResult{
          .already_finished = true,
          .completed = fin->second,
      });
    }
    return {};
  }

  const auto it = running_jobs_.find(key);
  if (it == running_jobs_.end()) {
    if (cb) {
      cb(pike::Fail(pike::ErrorCode::kNotFound,
                    "bash_stop: unknown background job '" + key + "'"));
    }
    return {};
  }

  Execution& job = *it->second;
  const std::uint64_t waiter_id = next_waiter_id_++;
  job.stop_waiters.push_back(StopWaiter{
      .id = waiter_id,
      .callback = std::move(cb),
  });

  if (!job.stop_requested && !job.hard_timed_out) {
    job.stop_requested = true;
    job.CancelHardTimeoutTimer();
    (void)procs_.Cancel(job.proc_op);
  }

  const auto weak = lifetime_.Weak();
  return pike::AsyncOp{
      .op = job.proc_op,
      .cancel =
          [weak, key, waiter_id]() {
            if (BashExecutor* cur = weak.Get()) {
              cur->RemoveStopWaiter(key, waiter_id);
            }
          },
  };
}

pike::Task<pike::Result<BackgroundJobCompleted>> BashExecutor::StopJobCoroutine(
    pike::WeakHandle<BashExecutor> owner, std::string job_id) {
  co_return co_await StopJobAwaiter{std::move(owner), std::move(job_id)};
}

pike::Task<pike::Result<BackgroundJobCompleted>> BashExecutor::StopJob(
    std::string job_id) {
  return StopJobCoroutine(lifetime_.Weak(), std::move(job_id));
}

pike::Task<std::vector<BackgroundJobCompleted>>
BashExecutor::StopAllJobsCoroutine(pike::WeakHandle<BashExecutor> owner) {
  BashExecutor* exec = owner.Get();
  if (exec == nullptr) {
    co_return std::vector<BackgroundJobCompleted>{};
  }
  const std::vector<BackgroundJobSnapshot> snapshots = exec->ActiveSnapshots();
  if (snapshots.empty()) {
    co_return std::vector<BackgroundJobCompleted>{};
  }
  std::vector<pike::Task<pike::Result<BackgroundJobCompleted>>> tasks;
  tasks.reserve(snapshots.size());
  for (const BackgroundJobSnapshot& snap : snapshots) {
    tasks.push_back(StopJobCoroutine(owner, snap.job_id));
  }
  std::vector<pike::Result<BackgroundJobCompleted>> results =
      co_await pike::WhenAll(std::move(tasks));
  std::vector<BackgroundJobCompleted> completed;
  completed.reserve(results.size());
  for (auto& res : results) {
    if (res.has_value()) {
      completed.push_back(std::move(*res));
    }
  }
  co_return completed;
}

pike::Task<std::vector<BackgroundJobCompleted>> BashExecutor::StopAllJobs() {
  return StopAllJobsCoroutine(lifetime_.Weak());
}

std::vector<BackgroundJobSnapshot> BashExecutor::TerminateAllForTeardown(
    bool reset_ids) {
  std::vector<BackgroundJobSnapshot> terminated = ActiveSnapshots();
  auto jobs = std::move(running_jobs_);
  running_jobs_.clear();
  finished_jobs_.clear();
  if (reset_ids) {
    next_job_seq_ = 1U;
  }

  std::vector<StopWaiter> waiters;
  for (auto& [id, job] : jobs) {
    (void)id;
    job->phase = Execution::Phase::kFinished;
    job->CancelAllTimers();
    (void)procs_.Cancel(job->proc_op);
    (void)job->shaper.FlushLive();
    (void)job->shaper.Finish();
    for (StopWaiter& waiter : job->stop_waiters) {
      waiters.push_back(std::move(waiter));
    }
    job->stop_waiters.clear();
  }
  jobs.clear();

  for (StopWaiter& waiter : waiters) {
    if (waiter.callback) {
      waiter.callback(pike::Fail(pike::ErrorCode::kCancelled,
                                 "background job terminated during teardown"));
    }
  }
  return terminated;
}

}  // namespace pike::tools::detail
