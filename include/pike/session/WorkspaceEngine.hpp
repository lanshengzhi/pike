#pragma once

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LinuxSandbox.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike {

class HttpClient;

}  // namespace pike

namespace pike::session {

struct ActiveSessionInfo {
  std::string session_id{};
  std::string parent_session_id{};
  std::string agent_role{"root"};
  std::string workspace_root{};
  std::string worktree_path{};
  SessionStatus status{SessionStatus::kIdle};
  std::size_t subagent_depth{0};
  bool operator==(const ActiveSessionInfo&) const = default;
};

enum class WorkspaceMcpMode : std::uint8_t {
  // Engine does not attach MCP hosts to opened sessions unless explicitly
  // requested per session (default for bare unit-test engines).
  kDisabled = 0,
  // Discover and load user/project `mcp.json` plus any explicit servers.
  kDiscoverConfig,
  // Suppress implicit `mcp.json` discovery while still hosting explicit
  // per-session servers (e.g. ACP `session/new` `mcpServers`).
  kExplicitOnly,
};

// Engine-wide MCP hosting configuration applied to root sessions opened on
// `WorkspaceEngine`. Per-session `McpHost` and `McpRuntimePort` instances are
// owned inside each `ManagedSession` with RAII teardown (`coordinator -> mcp
// -> pipeline`).
struct WorkspaceMcpOptions {
  WorkspaceMcpMode mode{WorkspaceMcpMode::kDisabled};
  pike::HttpClient* shared_http{nullptr};
  pike::tools::McpOAuthPromptCallback on_oauth{};
  std::string default_config_dir{};
  std::function<void(std::string)> on_diagnostic{};
};

struct WorkspaceMcpOpenOptions {
  // When `WorkspaceEngine::Config::mcp.mode == kDisabled`, promote this root
  // session to `kDiscoverConfig` (used by standalone `AcpServer` /
  // `DaemonServer` over a bare engine; does not override `kExplicitOnly`).
  bool discover_if_unconfigured{false};
  // Explicit MCP servers merged on top of discovered config (e.g. ACP
  // `session/new` `mcpServers`).
  std::vector<pike::tools::McpServerDefinition> explicit_servers{};
  // When true, startup fails fast on any server error without emitting
  // non-fatal diagnostics/status patches (for callers that wait for startup
  // readiness via `WatchSessionMcpStartup`).
  bool fail_fast{false};
};

// Multi-session runtime owner on the single-threaded EventLoop managing
// concurrent root and hierarchical subagent (`explore`, `worker`, `reviewer`)
// `SessionCoordinator` instances sharing `ProviderAdapter`, `OffloadPool`, and
// `SqliteSessionStore`, with per-session `ToolPipeline`, `McpHost`, and
// `LinuxSandboxSpec` isolation (ADR-0001).
class WorkspaceEngine {
 public:
  using McpMode = WorkspaceMcpMode;
  using McpOptions = WorkspaceMcpOptions;
  using McpOpenOptions = WorkspaceMcpOpenOptions;

  struct Config {
    std::string default_workspace_root{};
    std::string session_dir{};
    bool in_memory_store{false};
    std::string state_dir{};
    SessionCoordinator::Config base_session_config{};
    pike::tools::ToolPipeline::Config base_tool_config{};
    McpOptions mcp{};
    std::size_t max_subagent_depth{2};
  };

  ~WorkspaceEngine();
  WorkspaceEngine(const WorkspaceEngine&) = delete;
  WorkspaceEngine& operator=(const WorkspaceEngine&) = delete;
  WorkspaceEngine(WorkspaceEngine&&) = delete;
  WorkspaceEngine& operator=(WorkspaceEngine&&) = delete;

  [[nodiscard]] static Result<std::unique_ptr<WorkspaceEngine>> Create(
      pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
      pike::OffloadPool& offload_pool, Config config);

  [[nodiscard]] Result<SessionCoordinator*> OpenSession(
      SessionOpenSpec spec,
      std::optional<SessionCoordinator::Config> session_config_override =
          std::nullopt,
      std::optional<pike::tools::ToolPipeline::Config> tool_config_override =
          std::nullopt,
      McpOpenOptions mcp_options = {});

  // Updates base model/provider inherited by subsequently opened sessions.
  void UpdateBaseModel(std::string model, std::string provider);

  // Propagates refreshed adapter model metadata (e.g. updated context_window
  // and proactive-compaction diagnostics) to every open session.
  void RefreshSessionModelMetadata();

  // Clears stale active model/provider state on the base config and every idle
  // open session (e.g. when the last ready provider is removed).
  void ClearActiveModels();

  // Watches an in-flight initial MCP startup for `session` without blocking
  // the reactor. Invokes `on_complete(Ok())` synchronously and returns an empty
  // `AsyncOp` when no startup is pending.
  [[nodiscard]] pike::AsyncOp WatchSessionMcpStartup(
      const SessionCoordinator* session,
      std::move_only_function<void(Status)> on_complete);

  [[nodiscard]] std::size_t McpToolCount() const noexcept;
  [[nodiscard]] bool McpStartupPending() const noexcept;

  // Looks up an open session by its live session ID or `<db>#<id>` locator.
  [[nodiscard]] SessionCoordinator* GetSession(
      std::string_view session_id) noexcept;
  [[nodiscard]] const SessionCoordinator* GetSession(
      std::string_view session_id) const noexcept;
  // Per-session ToolPipeline owned alongside `session`; nullptr when `session`
  // is not open on this engine. Keyed by coordinator identity because several
  // ManagedSessions may transiently share one session ID (co-attached forks).
  [[nodiscard]] pike::tools::ToolPipeline* GetSessionPipeline(
      const SessionCoordinator* session) noexcept;
  // Base SessionCoordinator configuration applied to sessions opened without
  // an explicit override.
  [[nodiscard]] const SessionCoordinator::Config& BaseSessionConfig()
      const noexcept;

  // Interrupts, closes, and destroys exactly the ManagedSession owning
  // `session`.
  [[nodiscard]] Status CloseSession(SessionCoordinator* session);
  [[nodiscard]] std::vector<ActiveSessionInfo> ListActiveSessions() const;
  [[nodiscard]] bool HasActiveRuns() const noexcept;

  // Asynchronously removes an isolated worker git worktree via ProcDriver.
  [[nodiscard]] pike::Task<Status> CleanupWorktree(
      std::string worktree_path, pike::CancelToken token = {});

  // Asynchronously removes all worker worktrees created by this engine that
  // have no uncommitted modifications or extra commits relative to their base.
  [[nodiscard]] pike::Task<Status> CleanupCleanWorktrees(
      pike::CancelToken token = {});

  [[nodiscard]] pike::EventLoop& Loop() noexcept;
  [[nodiscard]] pike::ai::ProviderAdapter& Adapter() noexcept;
  [[nodiscard]] pike::OffloadPool& OffloadPool() noexcept;

 private:
  struct Impl;
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  WorkspaceEngine(PassKey, std::unique_ptr<Impl> impl);

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session
