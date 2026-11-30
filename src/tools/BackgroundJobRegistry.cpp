#include "BackgroundJobRegistry.hpp"

#include "BashKernelTypes.hpp"
#include "BashRender.hpp"

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools::detail {

namespace {

bash_kernel::ExecutionStop MapBackgroundExitToStop(
    const pike::ProcDriver::Outcome& outcome, bool hard_timed_out,
    bool stop_requested, std::optional<std::uint64_t> hard_timeout_ms) {
  if (hard_timed_out ||
      outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
    return bash_kernel::TimedOut{.timeout_ms = hard_timeout_ms.value_or(0U)};
  }
  if (stop_requested ||
      outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
    return bash_kernel::Aborted{.still_stopping = false};
  }
  switch (outcome.reason) {
    case pike::ProcDriver::ExitReason::kExited:
      if (outcome.orphaned_pipe) {
        return bash_kernel::OrphanedPipe{.shell_exit_code = outcome.exit_code};
      }
      return bash_kernel::Exited{.exit_code = outcome.exit_code};
    case pike::ProcDriver::ExitReason::kSignaled:
      return bash_kernel::Signaled{
          .signal = outcome.term_signal,
          .signal_name = bash_kernel::SignalName(outcome.term_signal),
      };
    case pike::ProcDriver::ExitReason::kSpawnFailed: {
      const pike::Error err =
          outcome.SpawnError("bash: failed to exec subprocess");
      return bash_kernel::SpawnFailed{
          .err_no = static_cast<int>(err.sys_or_http_code),
          .detail = err.message,
      };
    }
    case pike::ProcDriver::ExitReason::kTimeout:
    case pike::ProcDriver::ExitReason::kCancelled:
      break;
  }
  return bash_kernel::SpawnFailed{.detail = "bash: unreachable exit reason"};
}

// Single-shot coroutine awaiter for `BackgroundJobRegistry::StartStopJob`.
class StopJobAwaiter {
 public:
  StopJobAwaiter(pike::WeakHandle<BackgroundJobRegistry> owner,
                 std::string job_id)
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
    BackgroundJobRegistry* reg = owner_.Get();
    if (reg == nullptr) {
      immediate_ = pike::Fail(pike::ErrorCode::kCancelled,
                              "background job registry destroyed");
      return false;
    }
    auto state = std::make_shared<SharedState>();
    state->awaiting = awaiting;
    state->suspending = true;
    state_ = state;

    pike::AsyncOp op = reg->StartStopJob(
        job_id_, [state](pike::Result<BackgroundJobRegistry::StopResult> res) {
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

  pike::WeakHandle<BackgroundJobRegistry> owner_{};
  std::string job_id_{};
  std::shared_ptr<SharedState> state_{};
  std::optional<pike::Result<BackgroundJobCompleted>> immediate_{};
};

}  // namespace

BackgroundJobRegistry::BackgroundJobRegistry(
    pike::EventLoop& loop, std::size_t max_jobs,
    ToolPipeline::BackgroundJobStartedObserver on_started,
    ToolPipeline::BackgroundJobCompletedObserver on_completed)
    : loop_(loop),
      procs_(loop),
      max_jobs_(max_jobs > 0U ? max_jobs
                              : bash_kernel::kDefaultMaxBackgroundJobs),
      on_started_(std::move(on_started)),
      on_completed_(std::move(on_completed)) {}

BackgroundJobRegistry::~BackgroundJobRegistry() {
  lifetime_.Invalidate();
  (void)TerminateAllForTeardown(/*reset_ids=*/true);
}

void BackgroundJobRegistry::SetStartedObserver(
    ToolPipeline::BackgroundJobStartedObserver observer) {
  on_started_ = std::move(observer);
}

void BackgroundJobRegistry::SetCompletedObserver(
    ToolPipeline::BackgroundJobCompletedObserver observer) {
  on_completed_ = std::move(observer);
}

BackgroundJobSnapshot BackgroundJobRegistry::MakeSnapshot(
    const RunningJob& job) {
  return BackgroundJobSnapshot{
      .job_id = job.job_id,
      .tool_call_id = job.tool_call_id,
      .display_command = job.display_command,
      .started_ms = job.started_ms,
      .spill_path =
          job.shaper != nullptr ? job.shaper->CurrentSpillPath() : std::nullopt,
      .running = true,
      .auto_backgrounded = job.auto_backgrounded,
  };
}

std::vector<BackgroundJobSnapshot> BackgroundJobRegistry::ActiveSnapshots()
    const {
  std::vector<const RunningJob*> ordered;
  ordered.reserve(running_jobs_.size());
  for (const auto& [id, job] : running_jobs_) {
    (void)id;
    ordered.push_back(job.get());
  }
  std::sort(
      ordered.begin(), ordered.end(),
      [](const RunningJob* a, const RunningJob* b) { return a->seq < b->seq; });
  std::vector<BackgroundJobSnapshot> snapshots;
  snapshots.reserve(ordered.size());
  for (const RunningJob* job : ordered) {
    snapshots.push_back(MakeSnapshot(*job));
  }
  return snapshots;
}

pike::Result<std::string> BackgroundJobRegistry::Adopt(
    AdoptSpec spec, bool arm_hard_timeout_timer) {
  if (!CanAdopt()) {
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      "too many running background jobs (max " +
                          std::to_string(max_jobs_) +
                          "): stop one with bash_stop or wait for completion");
  }
  const std::uint64_t seq = next_job_seq_++;
  std::string job_id = "bg_" + std::to_string(seq);

  auto job = std::make_unique<RunningJob>();
  job->job_id = job_id;
  job->seq = seq;
  job->tool_call_id = std::move(spec.tool_call_id);
  job->display_command = std::move(spec.display_command);
  job->proc_op = spec.proc_op;
  job->started_at = spec.started_at;
  job->started_ms = spec.started_ms;
  job->auto_backgrounded = spec.auto_backgrounded;
  job->foreground_timeout_ms = spec.foreground_timeout_ms;
  job->requested_timeout_ms = spec.requested_timeout_ms;
  job->background_hard_timeout_ms = spec.background_hard_timeout_ms;
  job->timeout_clamped = spec.timeout_clamped;
  job->shaper = std::move(spec.shaper);

  if (arm_hard_timeout_timer && job->background_hard_timeout_ms.has_value() &&
      *job->background_hard_timeout_ms > 0U) {
    const auto weak = lifetime_.Weak();
    const pike::EventLoop::Milliseconds delay{
        static_cast<std::int64_t>(*job->background_hard_timeout_ms)};
    job->hard_timeout_timer_op =
        loop_.ScheduleTimerAfter(delay, [weak, job_id]() {
          if (BackgroundJobRegistry* cur = weak.Get()) {
            cur->OnHardTimeoutExpired(job_id);
          }
        });
  }

  const BackgroundJobSnapshot snapshot = MakeSnapshot(*job);
  running_jobs_.emplace(job_id, std::move(job));
  if (on_started_) {
    on_started_(snapshot);
  }
  return job_id;
}

void BackgroundJobRegistry::HandleOutput(std::string_view job_id,
                                         std::string_view raw_chunk) {
  const auto it = running_jobs_.find(std::string{job_id});
  if (it == running_jobs_.end() || it->second->shaper == nullptr) {
    return;
  }
  (void)it->second->shaper->FeedRaw(raw_chunk);
}

void BackgroundJobRegistry::HandleExit(
    std::string_view job_id, const pike::ProcDriver::Outcome& outcome) {
  const auto it = running_jobs_.find(std::string{job_id});
  if (it == running_jobs_.end()) {
    return;
  }
  std::unique_ptr<RunningJob> job = std::move(it->second);
  running_jobs_.erase(it);
  CancelJobTimer(*job);

  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      pike::EventLoop::Now() - job->started_at);
  const std::uint64_t wall_ms =
      elapsed.count() > 0 ? static_cast<std::uint64_t>(elapsed.count()) : 0U;

  bash_kernel::BashOutputSummary summary{};
  if (job->shaper != nullptr) {
    (void)job->shaper->FlushLive();
    summary = job->shaper->Finish();
  }

  const bash_kernel::ExecutionStop stop =
      MapBackgroundExitToStop(outcome, job->hard_timed_out, job->stop_requested,
                              job->background_hard_timeout_ms);
  const bash_kernel::BashOutcome bash_outcome{
      .stop = stop,
      .job_id = job->job_id,
      .wall_time_ms = wall_ms,
      .foreground_timeout_ms = job->foreground_timeout_ms,
      .requested_timeout_ms = job->requested_timeout_ms,
      .background_hard_timeout_ms = job->background_hard_timeout_ms,
      .timeout_clamped = job->timeout_clamped,
      .output = std::move(summary),
  };

  const ToolCallRequest synth_req{
      .id = job->tool_call_id,
      .name = "bash",
  };
  const ToolOutcome rendered =
      bash_kernel::RenderBashToolOutcome(synth_req, bash_outcome);
  const bash_kernel::BashDetailsWire details =
      bash_kernel::BuildDetailsWire(bash_outcome);

  BackgroundJobCompleted completed{
      .job_id = job->job_id,
      .tool_call_id = job->tool_call_id,
      .display_command = job->display_command,
      .execution_stop = details.execution_stop,
      .exit_code = details.exit_code,
      .signal = details.signal,
      .signal_name = details.signal_name,
      .wall_time_ms = wall_ms,
      .success = rendered.success,
      .truncated = details.truncated,
      .binary = details.binary,
      .orphaned_processes_killed = details.orphaned_processes_killed,
      .stopped_by_request = job->stop_requested,
      .rendered_output = rendered.content,
      .spill_path = details.spill_path,
      .details_json = rendered.structured_json,
  };

  finished_jobs_.insert_or_assign(job->job_id, completed);

  const auto weak = lifetime_.Weak();
  auto waiters = std::move(job->stop_waiters);
  for (StopWaiter& waiter : waiters) {
    if (waiter.callback) {
      waiter.callback(StopResult{
          .already_finished = false,
          .completed = completed,
      });
    }
  }
  if (BackgroundJobRegistry* cur = weak.Get();
      cur != nullptr && cur->on_completed_) {
    cur->on_completed_(completed);
  }
}

void BackgroundJobRegistry::OnHardTimeoutExpired(const std::string& job_id) {
  const auto it = running_jobs_.find(job_id);
  if (it == running_jobs_.end()) {
    return;
  }
  RunningJob& job = *it->second;
  job.hard_timeout_timer_op = 0;
  if (job.stop_requested || job.hard_timed_out) {
    return;
  }
  job.hard_timed_out = true;
  (void)procs_.Cancel(job.proc_op);
}

void BackgroundJobRegistry::CancelJobTimer(RunningJob& job) noexcept {
  if (job.hard_timeout_timer_op != 0) {
    (void)loop_.CancelTimer(job.hard_timeout_timer_op);
    job.hard_timeout_timer_op = 0;
  }
}

void BackgroundJobRegistry::RemoveStopWaiter(std::string_view job_id,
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

pike::AsyncOp BackgroundJobRegistry::StartStopJob(std::string_view job_id,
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

  RunningJob& job = *it->second;
  const std::uint64_t waiter_id = next_waiter_id_++;
  job.stop_waiters.push_back(StopWaiter{
      .id = waiter_id,
      .callback = std::move(cb),
  });

  if (!job.stop_requested && !job.hard_timed_out) {
    job.stop_requested = true;
    CancelJobTimer(job);
    (void)procs_.Cancel(job.proc_op);
  }

  const auto weak = lifetime_.Weak();
  return pike::AsyncOp{
      .op = job.proc_op,
      .cancel =
          [weak, key, waiter_id]() {
            if (BackgroundJobRegistry* cur = weak.Get()) {
              cur->RemoveStopWaiter(key, waiter_id);
            }
          },
  };
}

pike::Task<pike::Result<BackgroundJobCompleted>>
BackgroundJobRegistry::StopJobCoroutine(
    pike::WeakHandle<BackgroundJobRegistry> owner, std::string job_id) {
  co_return co_await StopJobAwaiter{std::move(owner), std::move(job_id)};
}

pike::Task<pike::Result<BackgroundJobCompleted>> BackgroundJobRegistry::StopJob(
    std::string job_id) {
  return StopJobCoroutine(lifetime_.Weak(), std::move(job_id));
}

pike::Task<std::vector<BackgroundJobCompleted>>
BackgroundJobRegistry::StopAllJobsCoroutine(
    pike::WeakHandle<BackgroundJobRegistry> owner) {
  BackgroundJobRegistry* reg = owner.Get();
  if (reg == nullptr) {
    co_return std::vector<BackgroundJobCompleted>{};
  }
  const std::vector<BackgroundJobSnapshot> snapshots = reg->ActiveSnapshots();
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

pike::Task<std::vector<BackgroundJobCompleted>>
BackgroundJobRegistry::StopAllJobs() {
  return StopAllJobsCoroutine(lifetime_.Weak());
}

std::vector<BackgroundJobSnapshot>
BackgroundJobRegistry::TerminateAllForTeardown(bool reset_ids) {
  std::vector<BackgroundJobSnapshot> terminated = ActiveSnapshots();
  auto jobs = std::move(running_jobs_);
  running_jobs_.clear();
  finished_jobs_.clear();
  if (reset_ids) {
    next_job_seq_ = 1U;
  }

  for (auto& [id, job] : jobs) {
    (void)id;
    CancelJobTimer(*job);
    (void)procs_.Cancel(job->proc_op);
    if (job->shaper != nullptr) {
      (void)job->shaper->FlushLive();
      (void)job->shaper->Finish();
    }
    for (StopWaiter& waiter : job->stop_waiters) {
      if (waiter.callback) {
        waiter.callback(
            pike::Fail(pike::ErrorCode::kCancelled,
                       "background job terminated during teardown"));
      }
    }
  }
  return terminated;
}

}  // namespace pike::tools::detail
