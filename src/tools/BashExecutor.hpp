#pragma once

#include "BashSpill.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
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
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools::detail
