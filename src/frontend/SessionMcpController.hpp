#pragma once

#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::frontend {

// Parses ACP `session/new` `mcpServers` JSON payload (supporting both standard
// ACP array format and `mcp.json`-style map format) into explicit MCP server
// definitions. Empty/null JSON returns an empty vector.
[[nodiscard]] pike::Result<std::vector<pike::tools::McpServerDefinition>>
ParseAcpMcpServers(std::string_view raw_json);

// Per-session MCP lifecycle controller shared by `FrontendRuntime`,
// `DaemonServer`, and `AcpServer`. Owns one `McpHost` + `McpRuntimePort`
// attachment per root session opened on `WorkspaceEngine`, guaranteeing safe
// teardown order (`McpHost::Stop()` before `ToolPipeline` destruction, and
// `McpRuntimePort` outliving `SessionCoordinator`).
class SessionMcpController {
 public:
  struct Options {
    pike::HttpClient* shared_http{nullptr};
    pike::tools::McpOAuthPromptCallback on_oauth{};
    std::string default_config_dir{};
    std::string default_workspace_root{};
    std::optional<pike::session::SessionCoordinator::Config>
        base_session_config{};
    bool no_mcp{false};
    bool async_startup{true};
    std::function<void(std::string)> on_diagnostic{};
  };

  explicit SessionMcpController(pike::session::WorkspaceEngine& engine);
  SessionMcpController(pike::session::WorkspaceEngine& engine, Options options);
  ~SessionMcpController();

  SessionMcpController(const SessionMcpController&) = delete;
  SessionMcpController& operator=(const SessionMcpController&) = delete;
  SessionMcpController(SessionMcpController&&) = delete;
  SessionMcpController& operator=(SessionMcpController&&) = delete;

  // Opens or attaches `spec` on the underlying `WorkspaceEngine`, wiring a
  // session-scoped `McpRuntimePort` and starting `McpHost` against the
  // session's `ToolPipeline` (synchronously or asynchronously).
  [[nodiscard]] pike::Result<pike::session::SessionCoordinator*> OpenSession(
      pike::session::SessionOpenSpec spec,
      std::vector<pike::tools::McpServerDefinition> explicit_servers = {},
      std::optional<bool> async_startup_override = std::nullopt,
      std::optional<pike::config::ResourceSnapshot> initial_resources =
          std::nullopt);

  // Updates base model/provider inherited by subsequently opened sessions.
  void UpdateBaseModel(std::string model, std::string provider);

  // Stops all running `McpHost` instances while keeping `McpRuntimePort`
  // objects alive until `Clear()` or destruction (call before
  // `engine.reset()`).
  void ShutdownAll() noexcept;

  // Destroys all session attachments (call only after `WorkspaceEngine` has
  // closed/destroyed its `SessionCoordinator` instances).
  void Clear() noexcept;

  [[nodiscard]] std::size_t TotalToolCount() const noexcept;
  [[nodiscard]] bool AnyStartupPending() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::frontend
