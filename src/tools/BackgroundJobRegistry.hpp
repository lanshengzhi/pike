#pragma once

#include "BashSpill.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::tools::detail {

// Session-scoped registry for detached `bash` Background Jobs running purely
// on Pike's single-threaded `EventLoop` + a dedicated `ProcDriver` (zero
// threads, zero mutexes). Isolating its `ProcDriver` ensures foreground
// `ToolPipeline::CancelActive()` never terminates already-detached jobs.
class BackgroundJobRegistry {
 public:
  struct AdoptSpec {
    std::string tool_call_id{};
    std::string display_command{};
    pike::OpId proc_op{0};
    pike::EventLoop::Deadline started_at{};
    std::uint64_t started_ms{0};
    bool auto_backgrounded{false};
    std::optional<std::uint64_t> foreground_timeout_ms{};
    std::optional<std::uint64_t> requested_timeout_ms{};
    std::optional<std::uint64_t> background_hard_timeout_ms{};
    bool timeout_clamped{false};
    std::shared_ptr<bash_kernel::OutputShaper> shaper{};
  };

  struct StopResult {
    bool already_finished{false};
    BackgroundJobCompleted completed{};
  };

  using StopCallback = std::move_only_function<void(pike::Result<StopResult>)>;

  BackgroundJobRegistry(
      pike::EventLoop& loop, std::size_t max_jobs,
      ToolPipeline::BackgroundJobStartedObserver on_started = {},
      ToolPipeline::BackgroundJobCompletedObserver on_completed = {});
  ~BackgroundJobRegistry();

  BackgroundJobRegistry(const BackgroundJobRegistry&) = delete;
  BackgroundJobRegistry& operator=(const BackgroundJobRegistry&) = delete;
  BackgroundJobRegistry(BackgroundJobRegistry&&) = delete;
  BackgroundJobRegistry& operator=(BackgroundJobRegistry&&) = delete;

  [[nodiscard]] pike::ProcDriver& ProcDriver() noexcept { return procs_; }

  [[nodiscard]] std::size_t MaxJobs() const noexcept { return max_jobs_; }
  [[nodiscard]] std::size_t RunningCount() const noexcept {
    return running_jobs_.size();
  }
  [[nodiscard]] bool HasActiveJobs() const noexcept {
    return !running_jobs_.empty();
  }
  [[nodiscard]] bool CanAdopt() const noexcept {
    return running_jobs_.size() < max_jobs_;
  }
  [[nodiscard]] std::vector<BackgroundJobSnapshot> ActiveSnapshots() const;

  void SetStartedObserver(ToolPipeline::BackgroundJobStartedObserver observer);
  void SetCompletedObserver(
      ToolPipeline::BackgroundJobCompletedObserver observer);

  // Adopts a live `bash` process already running on `procs_` into a tracked
  // Background Job (`bg_1`, `bg_2`, ...). When `arm_hard_timeout_timer` is
  // true and `spec.background_hard_timeout_ms` > 0, schedules a hard-kill
  // deadline timer on `EventLoop`.
  [[nodiscard]] pike::Result<std::string> Adopt(AdoptSpec spec,
                                                bool arm_hard_timeout_timer);

  void HandleOutput(std::string_view job_id, std::string_view raw_chunk);
  void HandleExit(std::string_view job_id,
                  const pike::ProcDriver::Outcome& outcome);

  [[nodiscard]] pike::AsyncOp StartStopJob(std::string_view job_id,
                                           StopCallback cb);
  [[nodiscard]] pike::Task<pike::Result<BackgroundJobCompleted>> StopJob(
      std::string job_id);
  [[nodiscard]] pike::Task<std::vector<BackgroundJobCompleted>> StopAllJobs();

  // Immediately cancels all running background jobs, suppresses late
  // completion observers, clears finished records, optionally resets monotonic
  // IDs back to `bg_1`, and returns snapshots of jobs that were running.
  [[nodiscard]] std::vector<BackgroundJobSnapshot> TerminateAllForTeardown(
      bool reset_ids = true);

  [[nodiscard]] pike::WeakHandle<BackgroundJobRegistry> Weak() const noexcept {
    return lifetime_.Weak();
  }

 private:
  struct StopWaiter {
    std::uint64_t id{0};
    StopCallback callback{};
  };

  struct RunningJob {
    std::string job_id{};
    std::uint64_t seq{0};
    std::string tool_call_id{};
    std::string display_command{};
    pike::OpId proc_op{0};
    pike::EventLoop::Deadline started_at{};
    std::uint64_t started_ms{0};
    bool auto_backgrounded{false};
    std::optional<std::uint64_t> foreground_timeout_ms{};
    std::optional<std::uint64_t> requested_timeout_ms{};
    std::optional<std::uint64_t> background_hard_timeout_ms{};
    bool timeout_clamped{false};
    std::shared_ptr<bash_kernel::OutputShaper> shaper{};
    pike::OpId hard_timeout_timer_op{0};
    bool hard_timed_out{false};
    bool stop_requested{false};
    std::vector<StopWaiter> stop_waiters{};
  };

  [[nodiscard]] static pike::Task<pike::Result<BackgroundJobCompleted>>
  StopJobCoroutine(pike::WeakHandle<BackgroundJobRegistry> owner,
                   std::string job_id);
  [[nodiscard]] static pike::Task<std::vector<BackgroundJobCompleted>>
  StopAllJobsCoroutine(pike::WeakHandle<BackgroundJobRegistry> owner);

  void OnHardTimeoutExpired(const std::string& job_id);
  void CancelJobTimer(RunningJob& job) noexcept;
  void RemoveStopWaiter(std::string_view job_id, std::uint64_t waiter_id);
  [[nodiscard]] static BackgroundJobSnapshot MakeSnapshot(
      const RunningJob& job);

  pike::EventLoop& loop_;
  pike::ProcDriver procs_;
  std::size_t max_jobs_{32U};
  std::uint64_t next_job_seq_{1U};
  std::uint64_t next_waiter_id_{1U};
  ToolPipeline::BackgroundJobStartedObserver on_started_{};
  ToolPipeline::BackgroundJobCompletedObserver on_completed_{};
  std::unordered_map<std::string, std::unique_ptr<RunningJob>> running_jobs_{};
  std::unordered_map<std::string, BackgroundJobCompleted> finished_jobs_{};
  pike::LifetimeOwner<BackgroundJobRegistry> lifetime_{this};
};

}  // namespace pike::tools::detail
