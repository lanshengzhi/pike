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

  explicit CodemodeExecutor(pike::ProcDriver& procs);
  ~CodemodeExecutor();

  CodemodeExecutor(const CodemodeExecutor&) = delete;
  CodemodeExecutor& operator=(const CodemodeExecutor&) = delete;
  CodemodeExecutor(CodemodeExecutor&&) = delete;
  CodemodeExecutor& operator=(CodemodeExecutor&&) = delete;

  [[nodiscard]] pike::AsyncOp StartScript(const ToolCallRequest& request,
                                          const detail::CodemodeArgs& args,
                                          NestedCallHost host,
                                          CompletionCallback on_complete);

  [[nodiscard]] pike::ProcDriver& Procs() noexcept { return procs_; }

 private:
  struct RunSession;

  pike::ProcDriver& procs_;
  std::vector<std::weak_ptr<RunSession>> active_sessions_{};
  // Declared last so reverse member destruction invalidates weak handles first.
  pike::LifetimeOwner<CodemodeExecutor> lifetime_{this};
};

}  // namespace pike::tools::codemode
