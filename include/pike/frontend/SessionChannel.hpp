#pragma once

#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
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
class OffloadPool;
}  // namespace pike

namespace pike::frontend {

// Single in-process frontend seam and RAII composition root shared by all
// interactive and headless frontends (`pike_tui`, `-p`, `--mode json`,
// `--mode host`).
//
// Owns (or shares via OpenOnLoop) the single-threaded EventLoop, plus the
// HttpClient, ModelRuntime, OffloadPool, ToolPipeline, and SessionCoordinator
// in one Pimpl with a fixed, acyclic destruction order:
//   coordinator -> pipeline -> offload_pool -> model_runtime -> http_client ->
//   loop.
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

  struct Options {
    // Pure-data session configuration & declarative Wire Struct shared across
    // in-process callers, CLI `--daemon`, `--mode host`, and Resident Daemon.
    SessionSpec spec{};
    // When true (interactive TUI / External Host attach), Open() returns
    // immediately without blocking on MCP server initialization and projects
    // live per-server MCP status (`connecting` | `ready` | `auth_required` |
    // `error`) into the active session ReadModel; turn 1 awaits MCP readiness
    // inside a bounded cancellable pre-genesis barrier before freezing Session
    // Genesis.
    bool async_mcp_startup{false};
    // Fail Open() on malformed or invalid `mcp.json` even when MCP startup is
    // asynchronous. Server connection failures still surface via diagnostics
    // and Read Model status rather than failing Open().
    bool strict_mcp_config{false};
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
    // Interactive UI flags / callbacks for startup Project Trust prompts.
    bool has_ui{false};
    std::function<std::optional<pike::config::ProjectTrustOption>(
        std::string_view cwd,
        const std::vector<pike::config::ProjectTrustOption>& options)>
        trust_prompt{};
    // Optional cancellable host-request hook invoked when a non-OAuth
    // host-injected HTTP MCP server returns HTTP 401 or 403.
    pike::tools::McpAuthRefreshCallback on_mcp_auth_refresh{};
    // Optional non-owning HttpClient on the same EventLoop (only valid with
    // OpenOnLoop). When provided, reuses its HTTP/2 + TLS connection pool
    // instead of creating a per-session HttpClient. Caller must keep it alive
    // until the SessionChannel is destroyed.
    pike::HttpClient* shared_http_client{nullptr};
    // Resident sessions share the daemon's worker budget, including work
    // still finishing after a session closes. The pool must outlive them.
    pike::OffloadPool* shared_offload_pool{nullptr};
  };

  using ModelCycleResult = pike::session::SessionCoordinator::ModelCycleResult;
  using InjectHistoryResult =
      pike::session::SessionCoordinator::InjectHistoryResult;

  // Resolves provider, workspace, PIKE_RECOVERY_MAX_RETRIES, and MCP
  // configuration from the environment, starts MCP servers and registers
  // their tools on the ToolPipeline, and opens the initial session.
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionChannel>> Open(
      Options options, OAuthPromptCallback on_oauth = {});
  // Shares a caller-owned reactor with other channels. The caller must keep
  // `loop` alive until every attached channel is destroyed.
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionChannel>> OpenOnLoop(
      pike::EventLoop& loop, Options options,
      OAuthPromptCallback on_oauth = {});

  ~SessionChannel();
  SessionChannel(SessionChannel&&) noexcept;
  SessionChannel& operator=(SessionChannel&&) noexcept;
  SessionChannel(const SessionChannel&) = delete;
  SessionChannel& operator=(const SessionChannel&) = delete;

  [[nodiscard]] pike::EventLoop& Loop() noexcept;
  [[nodiscard]] pike::HttpClient& Http() noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] pike::OffloadPool& Offload() noexcept PIKE_LIFETIMEBOUND;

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
  // Admission completes in submission order, possibly inline for text.
  // For deferred prompts, before_admission runs immediately before admission
  // so a client can defer synchronous patches until its reply is sent.
  void SubmitPromptAsync(
      pike::session::SubmitPrompt command,
      std::move_only_function<void(pike::Status)> on_complete,
      std::move_only_function<void()> before_admission = {});
  [[nodiscard]] bool HasPendingSubmission() const noexcept;

  // Subscribes directly to the live ReadModel stream: synchronously emits the
  // initial ReadModelBase snapshot followed by every ordered ReadModelPatch.
  [[nodiscard]] pike::session::ReadModelSubscription Subscribe(
      EventCallback callback);

  [[nodiscard]] pike::Result<void> SwitchModel(
      std::string_view model,
      std::optional<pike::ai::ThinkingLevel> thinking = std::nullopt);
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
