#pragma once

#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionMcpAttachment.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike {
class HttpClient;
}

namespace pike::frontend {

// Single in-process frontend seam and RAII composition root shared by all
// interactive and headless frontends (`pike_tui`, `-p`, `--mode json`,
// `--mode host`).
//
// Owns (or shares via OpenOnLoop) the single-threaded EventLoop, plus the
// HttpClient, ModelRuntime, OffloadPool, ToolPipeline, SessionMcpAttachment,
// and SessionCoordinator in
// one Pimpl with a fixed, acyclic destruction order:
//   coordinator -> mcp -> pipeline -> offload_pool -> model_runtime ->
//   http_client -> loop.
//
// Frontends observe the live zero-copy ReadModel (`Snapshot()` /
// `Subscribe()`), submit SessionCommands (`Submit()`), and manage
// models/providers directly through `Models()` without duplicated catalog or
// provider forwarders.
class SessionChannel {
 public:
  using OAuthPromptCallback =
      std::function<void(std::string_view server_name, std::string_view url)>;
  using EventCallback =
      std::function<void(const pike::session::ReadModelEvent&)>;

  struct ToolFlags {
    // `--tools` / `-t` values (comma-separated allowlist or `+name`/`-name`).
    std::vector<std::string> tools{};
    // `--exclude-tools` / `-xt` values (comma-separated exclusions).
    std::vector<std::string> exclude_tools{};
    // `--codemode-mode <on|only>` explicit CLI override.
    std::optional<pike::tools::CodemodeMode> codemode_mode{};
    // `--no-builtin-tools` / `-nbt`.
    bool no_builtin_tools{false};
    // `--no-tools` / `-nt`.
    bool no_tools{false};
    // `--no-mcp`.
    bool no_mcp{false};
  };

  struct Options {
    pike::session::SessionOpenSpec session{};
    pike::config::ResourceLoaderOptions resources{};
    ToolFlags tools{};
    // `--provider <name>` explicit provider override (and model search scope).
    std::string provider_override{};
    // `--api-key <key>` in-memory runtime API key override (never persisted).
    std::string api_key_override{};
    // `--model <pattern>[:<thinking>]`.
    std::string model_pattern{};
    // `--models <patterns>` (comma-separated patterns, repeatable).
    std::vector<std::string> model_scope_patterns{};
    // Explicit `--thinking <level>` override (takes precedence over
    // `:<thinking>` suffixes on `--model` or `--models`).
    std::optional<pike::ai::ThinkingLevel> thinking_level{};
    // Optional session-level prompt-cache retention (`short` | `long` |
    // `none`). When nullopt, inherits `config.json` or defaults to `short`.
    std::optional<pike::ai::CacheRetention> cache_retention{};
    // Optional session-level prompt-cache routing scope (`prefix` | `session`
    // | `off`). When nullopt, inherits the active provider route / config.json.
    std::optional<pike::ai::PromptCacheScope> prompt_cache_scope{};
    // Optional tri-state session codemode selector (`off` | `on` | `only`).
    // Takes precedence over `tools.codemode_mode` and config.json codemode
    // settings.
    std::optional<pike::tools::CodemodePolicy> codemode{};
    // When true (interactive TUI / External Host attach), Open() returns
    // immediately without blocking on MCP server initialization and projects
    // live per-server MCP status (`connecting` | `ready` | `auth_required` |
    // `error`) into the active session ReadModel; turn 1 awaits MCP readiness
    // inside a bounded cancellable pre-genesis barrier before freezing Session
    // Genesis.
    bool async_mcp_startup{false};
    // Optional explicit MCP mode (`kDiscoverConfig` | `kExplicitOnly` |
    // `kDisabled`). When nullopt, defaults to `kDiscoverConfig` (or
    // `kDisabled` / `kExplicitOnly` when `tools.no_mcp` is true).
    std::optional<pike::session::SessionMcpMode> mcp_mode{};
    // Strictly memory-only host-injected MCP servers (HTTP with custom headers
    // and/or stdio with env, exposure, tool_exposure, description). Never
    // persisted to mcp.json, JSONL v4 Session Store, ReadModel snapshots, or
    // `<mcp_servers>` prompt summaries.
    std::vector<pike::tools::McpServerDefinition> explicit_mcp_servers{};
    // Optional cancellable host-request hook invoked when a non-OAuth
    // host-injected HTTP MCP server returns HTTP 401 or 403.
    pike::tools::McpAuthRefreshCallback on_mcp_auth_refresh{};
    // Session-scoped shell environment overlay (`env_overrides` +
    // `path_prepend`) applied strictly in memory to this session's Command
    // Execution (`bash`) child processes.
    pike::tools::ShellEnv shell_env{};
    // Gates `bash` auto-backgrounding, explicit `background: true`, and
    // `bash_stop` tool exposure. Defaults to false (one-shot `--mode print` /
    // `--mode json`); interactive TUI and `--mode host` enable it.
    bool background_tasks_enabled{false};
    // Offline mode (`--offline` / `PIKE_OFFLINE=1`): disables network catalog
    // refresh operations and keeps startup/refresh deterministic.
    bool offline{false};
    // When true (headless print/RPC mode), runs catalog readiness before
    // opening the session: 0ms warm cache (with async background ETag refresh
    // if stale), bounded cold `/models` probe when uncached and online, zero
    // network I/O under `--offline`, and clean error when zero providers are
    // ready.
    bool prepare_exec_catalog{false};
    // Timeout for a cold `/models` probe in headless print/RPC mode.
    std::chrono::milliseconds exec_cold_probe_timeout{
        std::chrono::milliseconds{1500}};
    // TTL for the on-disk Model Catalog cache (`model-catalog-cache.json`).
    std::chrono::seconds catalog_cache_ttl{
        pike::ai::ModelRuntime::kDefaultCacheTtl};
    // Layer 1 static host instructions frozen into Session Genesis under
    // `<host_instructions>`.
    std::string host_instructions{};
    // Layer 2 session-static uncached suffix appended after `<cwd>` in
    // `InferenceRequest::system_suffix` (excluded from Cache Routing Key).
    std::string host_system_suffix{};
    // Initial declarative Execution Policy governing Tool Pipeline calls.
    // Defaults to FullAccess; hot-switchable via Submit(SetExecutionPolicy{}).
    // Strictly orthogonal to Project Trust
    // (`resources.project_trust_override`).
    pike::tools::ExecutionPolicy execution_policy{
        pike::tools::ExecutionPolicy::FullAccess()};
    // When true, SessionCoordinator opens pending_interactions for `ask` rules;
    // when false (non-interactive batch CLI `-p`, `--mode json`), `ask` fails
    // closed immediately rather than hanging without an operator handler.
    bool allow_interactions{true};
    // Initial session-scoped Plan Mode state (ADR-0006). Orthogonal to
    // Execution Policy; toggled live via Submit(SetPlanMode{}) or `/plan`.
    bool plan_mode{false};
    // Optional non-owning HttpClient on the same EventLoop (only valid with
    // OpenOnLoop). When provided, reuses its HTTP/2 + TLS connection pool
    // instead of creating a per-session HttpClient. Caller must keep it alive
    // until the SessionChannel is destroyed.
    pike::HttpClient* shared_http_client{nullptr};
  };

  using ModelCycleResult = pike::session::SessionCoordinator::ModelCycleResult;
  using InjectHistoryResult =
      pike::session::SessionCoordinator::InjectHistoryResult;

  // Resolves provider, workspace, PIKE_RECOVERY_MAX_RETRIES, and MCP
  // configuration from the environment, starts MCP servers and registers
  // their tools on the ToolPipeline, and opens the initial session.
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionChannel>> Open(
      Options options, OAuthPromptCallback on_oauth = {});
  // Shares a caller-owned reactor with other channels and executes offload
  // work inline so the caller's reactor remains the only execution thread.
  // The caller must keep `loop` alive until every attached channel is
  // destroyed.
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionChannel>> OpenOnLoop(
      pike::EventLoop& loop, Options options,
      OAuthPromptCallback on_oauth = {});

  ~SessionChannel();
  SessionChannel(SessionChannel&&) noexcept;
  SessionChannel& operator=(SessionChannel&&) noexcept;
  SessionChannel(const SessionChannel&) = delete;
  SessionChannel& operator=(const SessionChannel&) = delete;

  [[nodiscard]] pike::EventLoop& Loop() noexcept;

  // Authoritative in-process Model Runtime owned by this channel.
  [[nodiscard]] pike::ai::ModelRuntime& Models() noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] const pike::ai::ModelRuntime& Models() const noexcept
      PIKE_LIFETIMEBOUND;

  // Live zero-copy ReadModel snapshot from the underlying ReadModelBroker.
  [[nodiscard]] const pike::session::ReadModelBase& Snapshot() const noexcept;
  [[nodiscard]] pike::Result<void> EnsureFullHistoryLoaded();
  [[nodiscard]] pike::Result<bool> HasTurnOnActiveBranch(
      std::string_view turn_id);
  [[nodiscard]] pike::Result<InjectHistoryResult> InjectHistory(
      const pike::session::InjectHistory& command);
  [[nodiscard]] pike::Result<pike::session::ForkSnapshotResult> ForkSnapshot(
      const pike::session::ForkSnapshotRequest& request = {}) const;
  [[nodiscard]] std::optional<pike::Error> LastRunError() const;
  [[nodiscard]] pike::Result<void> Submit(
      const pike::session::SessionCommand& command);

  // Subscribes directly to the live ReadModel stream: synchronously emits the
  // initial ReadModelBase snapshot followed by every ordered ReadModelPatch.
  [[nodiscard]] pike::session::ReadModelSubscription Subscribe(
      EventCallback callback);

  [[nodiscard]] pike::Result<void> SwitchModel(std::string_view model);
  [[nodiscard]] pike::Result<std::optional<ModelCycleResult>> CycleModel(
      bool backward = false);
  [[nodiscard]] pike::Result<std::optional<pike::ai::ThinkingLevel>>
  CycleThinkingLevel();

  [[nodiscard]] std::string_view WorkspaceRoot() const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::string_view SessionDir() const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::vector<std::string> ActiveToolNames() const;
  [[nodiscard]] const std::vector<std::string>& StartupDiagnostics()
      const noexcept;

 private:
  struct Impl;
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionChannel>>
  OpenInternal(std::unique_ptr<pike::EventLoop> owned_loop,
               pike::EventLoop* external_loop, Options options,
               OAuthPromptCallback on_oauth);

  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  SessionChannel(PassKey, std::unique_ptr<Impl> impl) noexcept;

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::frontend
