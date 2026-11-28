#pragma once

#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pike {

class HttpClient;

}  // namespace pike

namespace pike::session {

enum class SessionMcpMode : std::uint8_t {
  // Do not attach MCP hosts unless explicit servers are supplied.
  kDisabled = 0,
  // Discover and load user/project `mcp.json` plus any explicit servers.
  kDiscoverConfig,
  // Suppress implicit `mcp.json` discovery while still hosting explicit
  // servers.
  kExplicitOnly,
};

struct SessionMcpOptions {
  SessionMcpMode mode{SessionMcpMode::kDisabled};
  pike::HttpClient* shared_http{nullptr};
  pike::tools::McpOAuthPromptCallback on_oauth{};
  std::string default_config_dir{};
  std::function<void(std::string)> on_diagnostic{};
};

// Session-scoped MCP host and `McpRuntimePort` attachment owned by
// `FrontendRuntime` alongside `ToolPipeline` and `SessionCoordinator`.
//
// Member order (`pipeline`, `mcp`, `coordinator`) guarantees RAII destruction
// in exact reverse order:
//   1. `SessionCoordinator` destroys first while `McpRuntimePort` and
//      `ToolPipeline` are still alive.
//   2. `SessionMcpAttachment` stops `McpHost` and unregisters MCP tools while
//      `ToolPipeline` is still alive.
//   3. `ToolPipeline` destroys last.
class SessionMcpAttachment {
 public:
  SessionMcpAttachment(
      pike::EventLoop& loop, SessionMcpOptions options,
      std::vector<pike::tools::McpServerDefinition> explicit_servers = {});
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

}  // namespace pike::session
