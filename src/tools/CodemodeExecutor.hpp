#pragma once

#include "CodemodeProtocol.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace pike::tools::codemode {

// Programmatic response returned from host Tool Pipeline to the JS sandbox for
// nested tool calls and discovery queries.
struct HostReply {
  bool ok{false};
  bool is_json{false};
  std::string value{};
  // When true, an operator declined a nested tool call with non-empty
  // feedback, requiring the parent codemode script to terminate immediately
  // with kPermissionDenied without aborting the Prompt Run.
  bool terminate_script_declined{false};
};

struct NestedCallHost {
  using NestedCompletionCallback = std::move_only_function<void(HostReply)>;
  using ApprovalWaitObserver = std::function<void(bool waiting)>;

  std::vector<CallableToolEntryWire> callable_tools{};
  std::map<std::string, std::string> initial_store{};
  std::optional<WorkspaceEnvWire> workspace_env{};
  std::vector<std::string> pending_namespaces{};
  std::size_t max_concurrent_nested_calls{kDefaultMaxConcurrentNestedCalls};
  std::size_t max_tool_calls{kDefaultMaxToolCalls};
  std::function<bool(std::string_view tool_name)> is_read_only{};
  // Optional fine-grained lock key for file-scoped mutations (e.g. `edit`,
  // `write`). When non-empty, concurrent mutations with distinct lock keys
  // may run in parallel while mutations sharing a key serialize strictly.
  // Returning nullopt treats the mutating call as a global barrier.
  std::function<std::optional<std::string>(std::string_view tool_name,
                                           std::string_view arguments_json)>
      mutation_lock_key{};
  std::function<pike::AsyncOp(
      std::uint64_t call_id, std::string tool_name, std::string arguments_json,
      pike::CancelToken cancel_token, ApprovalWaitObserver on_approval_wait,
      NestedCompletionCallback on_complete)>
      start_call{};
  std::function<HostReply(const WorkerDiscoverWire&)> handle_discover{};
  std::function<pike::AsyncOp(
      std::string_view ns, std::move_only_function<void(bool ready)> on_done)>
      wait_pending_namespace{};
};

class CodemodeExecutor {
 public:
  using CompletionCallback = std::move_only_function<void(ToolOutcome)>;

  CodemodeExecutor(pike::EventLoop& loop, pike::ProcDriver& procs,
                   CodemodeConfig config, std::string workspace_root,
                   std::string artifacts_dir,
                   ToolPipeline::ProgressObserver progress_observer = {});
  ~CodemodeExecutor();

  CodemodeExecutor(const CodemodeExecutor&) = delete;
  CodemodeExecutor& operator=(const CodemodeExecutor&) = delete;
  CodemodeExecutor(CodemodeExecutor&&) = delete;
  CodemodeExecutor& operator=(CodemodeExecutor&&) = delete;

  void UpdateWorkspaceRoot(std::string workspace_root);
  void SetProgressObserver(ToolPipeline::ProgressObserver observer);
  [[nodiscard]] bool HasProgressObserver() const noexcept {
    return static_cast<bool>(progress_observer_);
  }
  void EmitProgress(std::string tool_call_id, std::string tool_name,
                    std::string progress_json);

  [[nodiscard]] pike::AsyncOp StartScript(const ToolCallRequest& request,
                                          const detail::CodemodeArgs& args,
                                          std::string session_id,
                                          NestedCallHost host,
                                          CompletionCallback on_complete);

  [[nodiscard]] pike::EventLoop& Loop() noexcept { return loop_; }
  [[nodiscard]] pike::ProcDriver& Procs() noexcept { return procs_; }
  [[nodiscard]] std::uint64_t WarmWorkerReuses() const noexcept {
    return warm_worker_reuses_;
  }

 private:
  struct RunSession;
  struct WorkerPipe;

  void ReturnWarmWorker(std::shared_ptr<WorkerPipe> pipe);
  void ReapIdleWorkers();
  void ReleaseSession(const std::shared_ptr<RunSession>& session);

  static constexpr std::size_t kMaxWarmWorkers = 4U;

  pike::EventLoop& loop_;
  pike::ProcDriver& procs_;
  CodemodeConfig config_{};
  std::string workspace_root_{};
  std::string artifacts_dir_{};
  ToolPipeline::ProgressObserver progress_observer_{};
  std::string fallback_spill_dir_{};
  std::deque<std::shared_ptr<WorkerPipe>> idle_workers_{};
  pike::ScopedLoopTimer idle_worker_timer_{};
  std::uint64_t warm_worker_reuses_{0};
  std::unordered_set<std::shared_ptr<RunSession>> active_sessions_{};
  pike::LifetimeOwner<CodemodeExecutor> lifetime_{this};
};

}  // namespace pike::tools::codemode
