#pragma once

#include "CodemodeProtocol.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <functional>

namespace pike::tools::codemode {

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
                                          CompletionCallback on_complete);

  [[nodiscard]] pike::ProcDriver& Procs() noexcept { return procs_; }

 private:
  pike::ProcDriver& procs_;
  // Declared last so reverse member destruction invalidates weak handles first.
  pike::LifetimeOwner<CodemodeExecutor> lifetime_{this};
};

}  // namespace pike::tools::codemode
