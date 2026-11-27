#pragma once

#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pike::session::detail {

// Engine-owned per-session MCP host and `McpRuntimePort` attachment hosted
// inside `WorkspaceEngine::Impl::ManagedSession`.
//
// Member order inside `ManagedSession` (`pipeline`, `mcp`, `coordinator`)
// guarantees RAII destruction in exact reverse order:
//   1. `SessionCoordinator` destroys first while `McpRuntimePort` and
//      `ToolPipeline` are still alive.
//   2. `SessionMcpAttachment` stops `McpHost` and unregisters MCP tools while
//      `ToolPipeline` is still alive.
//   3. `ToolPipeline` destroys last.
class SessionMcpAttachment {
 public:
  SessionMcpAttachment(
      pike::EventLoop& loop, const WorkspaceEngine::McpOptions& options,
      WorkspaceMcpMode effective_mode,
      std::vector<pike::tools::McpServerDefinition> explicit_servers);
  ~SessionMcpAttachment();

  SessionMcpAttachment(const SessionMcpAttachment&) = delete;
  SessionMcpAttachment& operator=(const SessionMcpAttachment&) = delete;
  SessionMcpAttachment(SessionMcpAttachment&&) = delete;
  SessionMcpAttachment& operator=(SessionMcpAttachment&&) = delete;

  [[nodiscard]] McpRuntimePort& Port() noexcept;

  // Binds the opened session coordinator and pipeline, and subscribes to
  // `SessionClosed` / `SessionReplaced` patches.
  void BindSession(SessionCoordinator& coordinator,
                   pike::tools::ToolPipeline& pipeline,
                   std::string default_workspace_root);

  // Starts MCP server discovery/connection asynchronously on `EventLoop` (never
  // calls `EventLoop::RunUntil`, ADR-0001). When `fail_fast` is true and
  // startup fails synchronously (e.g. invalid `mcp.json` or immediate spawn
  // error), returns the error immediately.
  [[nodiscard]] Status Start(bool project_trusted, bool fail_fast);

  // Registers a one-shot waiter for an in-flight initial MCP startup. When
  // startup has already settled, invokes `on_complete` synchronously with the
  // recorded terminal status (preserving any `fail_fast` failure) and returns
  // an empty `AsyncOp`.
  [[nodiscard]] pike::AsyncOp WatchStartup(
      std::move_only_function<void(Status)> on_complete);

  [[nodiscard]] std::size_t ToolCount() const noexcept;
  [[nodiscard]] bool IsStartupPending() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session::detail
