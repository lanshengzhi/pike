#pragma once

#include "BashSpill.hpp"
#include "ToolWireSchemas.hpp"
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
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::tools::bash_kernel {

[[nodiscard]] ToolOutcome RenderBashStopToolOutcome(
    const ToolCallRequest& request, const BackgroundJobCompleted& completed,
    bool already_finished);

}  // namespace pike::tools::bash_kernel

namespace pike::tools::detail {

// Session-scoped executor uniting foreground Command Execution and detached
// Background Job lifecycles on Pike's single-threaded EventLoop with an
// isolated ProcDriver so foreground CancelActive() spares detached jobs.
class BashExecutor {
 public:
  struct StopResult {
    bool already_finished{false};
    BackgroundJobCompleted completed{};
  };

  using ToolCallback = std::move_only_function<void(ToolOutcome)>;
  using RawBashCallback =
      std::move_only_function<void(pike::Result<bash_kernel::BashOutcome>)>;
  using StopCallback = std::move_only_function<void(pike::Result<StopResult>)>;

  BashExecutor(pike::EventLoop& loop, BashConfig config,
               std::string workspace_root, std::string artifacts_dir,
               ToolPipeline::OutputObserver on_output = {},
               ToolPipeline::BackgroundJobStartedObserver on_started = {},
               ToolPipeline::BackgroundJobCompletedObserver on_completed = {});
  ~BashExecutor();

  BashExecutor(const BashExecutor&) = delete;
  BashExecutor& operator=(const BashExecutor&) = delete;
  BashExecutor(BashExecutor&&) = delete;
  BashExecutor& operator=(BashExecutor&&) = delete;

  void UpdateWorkspaceRoot(std::string workspace_root);
  void SetOutputObserver(ToolPipeline::OutputObserver observer);
  void SetStartedObserver(ToolPipeline::BackgroundJobStartedObserver observer);
  void SetCompletedObserver(
      ToolPipeline::BackgroundJobCompletedObserver observer);

  [[nodiscard]] bool HasActiveJobs() const noexcept;
  [[nodiscard]] std::vector<BackgroundJobSnapshot> ActiveSnapshots() const;

  [[nodiscard]] pike::AsyncOp StartBash(const ToolCallRequest& request,
                                        const BashArgs& args,
                                        const BashSessionEnv& bash_env,
                                        ToolCallback on_complete);
  [[nodiscard]] pike::AsyncOp StartBashForScript(const ToolCallRequest& request,
                                                 const BashArgs& args,
                                                 const BashSessionEnv& bash_env,
                                                 bash_kernel::BashBudget budget,
                                                 RawBashCallback on_complete);

  [[nodiscard]] pike::AsyncOp StartStopJob(std::string_view job_id,
                                           StopCallback cb);
  [[nodiscard]] pike::Task<pike::Result<BackgroundJobCompleted>> StopJob(
      std::string job_id);
  [[nodiscard]] pike::Task<std::vector<BackgroundJobCompleted>> StopAllJobs();
  [[nodiscard]] std::vector<BackgroundJobSnapshot> TerminateAllForTeardown(
      bool reset_ids = true);

 private:
  struct StopWaiter;
  struct Execution;

  [[nodiscard]] bool CanAdopt() const noexcept;
  [[nodiscard]] static BackgroundJobSnapshot MakeSnapshot(
      const Execution& exec);
  void EmitLiveChunk(const Execution& exec, ToolOutputStream stream,
                     const std::string& text);
  void ScheduleHardTimeout(const std::shared_ptr<Execution>& exec,
                           std::uint64_t timeout_ms);
  static void HandleOutput(const pike::WeakHandle<BashExecutor>& owner,
                           const std::shared_ptr<Execution>& exec,
                           pike::ProcDriver::Stream stream,
                           std::string_view data);
  static void HandleExit(const pike::WeakHandle<BashExecutor>& owner,
                         const std::shared_ptr<Execution>& exec,
                         const pike::ProcDriver::Outcome& outcome);
  static void RequestInterrupt(const pike::WeakHandle<BashExecutor>& owner,
                               const std::shared_ptr<Execution>& exec);
  static void HandleDetachWindowExpired(
      const pike::WeakHandle<BashExecutor>& owner,
      const std::shared_ptr<Execution>& exec);
  static void DeliverForegroundOutcome(const std::shared_ptr<Execution>& exec,
                                       bash_kernel::BashOutcome bash_outcome);
  static void CompleteForeground(BashExecutor* cur,
                                 const std::shared_ptr<Execution>& exec,
                                 bash_kernel::ExecutionStop stop,
                                 std::string extra_note = {});
  void CompleteDetached(const std::shared_ptr<Execution>& exec,
                        const pike::ProcDriver::Outcome& outcome);
  [[nodiscard]] pike::AsyncOp StartBashInternal(
      const ToolCallRequest& request, const BashArgs& args,
      const BashSessionEnv& bash_env, bool allow_background,
      bool emit_output_observer, bash_kernel::BashBudget budget,
      ToolCallback on_complete, RawBashCallback on_raw_complete);
  [[nodiscard]] static pike::Task<pike::Result<BackgroundJobCompleted>>
  StopJobCoroutine(pike::WeakHandle<BashExecutor> owner, std::string job_id);
  [[nodiscard]] static pike::Task<std::vector<BackgroundJobCompleted>>
  StopAllJobsCoroutine(pike::WeakHandle<BashExecutor> owner);

  pike::EventLoop& loop_;
  BashConfig config_{};
  std::size_t max_jobs_{bash_kernel::kDefaultMaxBackgroundJobs};
  std::string workspace_root_{};
  std::string artifacts_dir_{};
  std::string fallback_spill_dir_{};
  std::uint64_t next_job_seq_{1U};
  std::uint64_t next_waiter_id_{1U};
  ToolPipeline::OutputObserver output_observer_{};
  ToolPipeline::BackgroundJobStartedObserver on_started_{};
  ToolPipeline::BackgroundJobCompletedObserver on_completed_{};
  std::unordered_map<pike::OpId, std::shared_ptr<Execution>>
      foreground_executions_{};
  std::unordered_map<std::string, std::shared_ptr<Execution>> running_jobs_{};
  std::unordered_map<std::string, BackgroundJobCompleted> finished_jobs_{};
  pike::ProcDriver procs_;
  // Declared last so LifetimeOwner invalidates before procs_/timers tear down.
  pike::LifetimeOwner<BashExecutor> lifetime_{this};
};

}  // namespace pike::tools::detail
