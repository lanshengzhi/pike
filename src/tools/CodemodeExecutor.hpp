#pragma once

#include "CodemodeProtocol.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tools::codemode {

// Programmatic result returned from the host Tool Pipeline back to the JS
// sandbox for a single nested tool invocation.
struct NestedCallResult {
  bool ok{false};
  bool is_json{false};
  std::string value{};
};

// Host-side read-only discovery query issued by sandbox discovery globals
// (`searchTools`, `describeTool`, `describeNamespace`).
struct DiscoverRequest {
  std::string action{};
  std::string query{};
  std::optional<std::uint64_t> limit{};
  std::optional<std::string> namespace_filter{};
  std::string name{};
};

struct DiscoverResult {
  bool ok{false};
  bool is_json{false};
  std::string value{};
};

// Host-side dispatch contract injected by `ToolPipeline::Impl` per script run.
// Isolates `CodemodeExecutor` from `ToolPipeline` internals and keeps IPC
// dispatch cleanly extensible for #68-#70.
struct NestedCallHost {
  using NestedCompletionCallback =
      std::move_only_function<void(NestedCallResult)>;

  std::vector<CallableToolEntryWire> callable_tools{};
  std::size_t max_concurrent_nested_calls{kDefaultMaxConcurrentNestedCalls};
  std::size_t max_tool_calls{kDefaultMaxToolCalls};
  std::function<bool(std::string_view tool_name)> is_read_only{};
  std::function<pike::AsyncOp(
      std::uint64_t call_id, std::string tool_name, std::string arguments_json,
      pike::CancelToken cancel_token, NestedCompletionCallback on_complete)>
      start_call{};
  std::function<DiscoverResult(const DiscoverRequest&)> handle_discover{};
};

// Host-side process-isolated QuickJS-ng Script Execution driver running on the
// single-threaded EventLoop over ProcDriver bidirectional non-blocking pipes.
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

 private:
  struct RunSession;

  [[nodiscard]] std::string ResolveNormalizedArtifactsDir() const;
  [[nodiscard]] std::string ResolveSpillDir(std::string_view session_id);

  pike::EventLoop& loop_;
  pike::ProcDriver& procs_;
  CodemodeConfig config_{};
  std::string workspace_root_{};
  std::string artifacts_dir_{};
  ToolPipeline::ProgressObserver progress_observer_{};
  std::string fallback_spill_dir_{};
  std::vector<std::weak_ptr<RunSession>> active_sessions_{};
  // Declared last so reverse member destruction invalidates weak handles first.
  pike::LifetimeOwner<CodemodeExecutor> lifetime_{this};
};

}  // namespace pike::tools::codemode
