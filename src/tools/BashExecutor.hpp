#pragma once

#include "BashSpill.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace pike::tools::detail {

// Session-scoped executor for stateless Command Execution lifecycles on
// Pike's single-threaded EventLoop.
class BashExecutor {
 public:
  using ToolCallback = std::move_only_function<void(ToolOutcome)>;
  using RawBashCallback =
      std::move_only_function<void(pike::Result<bash_kernel::BashOutcome>)>;

  BashExecutor(pike::EventLoop& loop, BashConfig config,
               std::string workspace_root, std::string artifacts_dir,
               ToolPipeline::OutputObserver on_output = {});
  ~BashExecutor();

  BashExecutor(const BashExecutor&) = delete;
  BashExecutor& operator=(const BashExecutor&) = delete;
  BashExecutor(BashExecutor&&) = delete;
  BashExecutor& operator=(BashExecutor&&) = delete;

  void UpdateWorkspaceRoot(std::string workspace_root);
  void SetOutputObserver(ToolPipeline::OutputObserver observer);

  [[nodiscard]] pike::AsyncOp StartBash(const ToolCallRequest& request,
                                        const BashArgs& args,
                                        const BashSessionEnv& bash_env,
                                        ToolCallback on_complete,
                                        bool include_read_hint = true);
  [[nodiscard]] pike::AsyncOp StartBashForScript(const ToolCallRequest& request,
                                                 const BashArgs& args,
                                                 const BashSessionEnv& bash_env,
                                                 bash_kernel::BashBudget budget,
                                                 RawBashCallback on_complete);

 private:
  struct Execution;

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
  static void DeliverOutcome(const std::shared_ptr<Execution>& exec,
                             bash_kernel::BashOutcome bash_outcome);
  static void Complete(BashExecutor* cur,
                       const std::shared_ptr<Execution>& exec,
                       bash_kernel::ExecutionStop stop);
  [[nodiscard]] pike::AsyncOp StartBashInternal(
      const ToolCallRequest& request, const BashArgs& args,
      const BashSessionEnv& bash_env, bool emit_output_observer,
      bash_kernel::BashBudget budget, ToolCallback on_complete,
      RawBashCallback on_raw_complete);

  pike::EventLoop& loop_;
  BashConfig config_{};
  std::string workspace_root_{};
  std::string artifacts_dir_{};
  std::string fallback_spill_dir_{};
  ToolPipeline::OutputObserver output_observer_{};
  std::unordered_map<pike::OpId, std::shared_ptr<Execution>> executions_{};
  pike::ProcDriver procs_;
  // Declared last so LifetimeOwner invalidates before procs_/timers tear down.
  pike::LifetimeOwner<BashExecutor> lifetime_{this};
};

}  // namespace pike::tools::detail
