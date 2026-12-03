#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::frontend {

class ChannelSubscription {
 public:
  ChannelSubscription() = default;
  explicit ChannelSubscription(std::move_only_function<void()> unsubscribe)
      : unsubscribe_(std::move(unsubscribe)) {}

  ~ChannelSubscription() { Reset(); }

  ChannelSubscription(const ChannelSubscription&) = delete;
  ChannelSubscription& operator=(const ChannelSubscription&) = delete;

  ChannelSubscription(ChannelSubscription&& other) noexcept
      : unsubscribe_(std::move(other.unsubscribe_)) {}

  ChannelSubscription& operator=(ChannelSubscription&& other) noexcept {
    if (this != &other) {
      Reset();
      unsubscribe_ = std::move(other.unsubscribe_);
    }
    return *this;
  }

  void Reset() noexcept {
    if (unsubscribe_) {
      auto fn = std::move(unsubscribe_);
      unsubscribe_ = {};
      fn();
    }
  }

 private:
  std::move_only_function<void()> unsubscribe_{};
};

// Single in-process frontend seam and RAII composition root shared by all
// interactive and headless frontends (`pike_tui`, `-p`, `--mode json`,
// `--mode rpc`) (GLOSSARY.md "Session Channel", ADR-0002, ADR-0007).
//
// Owns the single-threaded EventLoop, shared HttpClient, ModelRuntime,
// OffloadPool, ToolPipeline, SessionMcpAttachment, and SessionCoordinator in
// one Pimpl with a fixed, acyclic destruction order:
//   coordinator -> mcp -> pipeline -> offload_pool -> model_runtime ->
//   http_client -> loop.
//
// Frontends observe the live zero-copy ReadModel and submit SessionCommands
// exclusively through this seam without direct SessionCoordinator, pike_ai, or
// pike_tools wiring.
class SessionChannel {
 public:
  using OAuthPromptCallback =
      std::function<void(std::string_view server_name, std::string_view url)>;
  using EventCallback =
      std::function<void(const pike::session::ReadModelEvent&)>;
  using CatalogUpdatedCallback = std::function<void()>;
  using ModelRefreshCallback =
      std::move_only_function<void(pike::Result<std::size_t>)>;

  struct ProviderReloadResult {
    std::vector<pike::ai::ModelInfo> available_models{};
    std::vector<pike::ai::ProviderStatus> provider_statuses{};
  };

  using ProviderReloadCallback =
      std::move_only_function<void(pike::Result<ProviderReloadResult>)>;

  struct ToolFlags {
    // `--tools` / `-t` values (comma-separated allowlist or `+name`/`-name`).
    std::vector<std::string> tools{};
    // `--exclude-tools` / `-xt` values (comma-separated exclusions).
    std::vector<std::string> exclude_tools{};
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
    // When true (interactive TUI), Open() returns immediately without blocking
    // on MCP server initialization and projects MCP readiness/diagnostics into
    // the active session ReadModel once complete.
    bool async_mcp_startup{false};
    // Gates `bash` auto-backgrounding, explicit `background: true`, and
    // `bash_stop` tool exposure. Defaults to false (one-shot `--mode print` /
    // `--mode json`); interactive TUI and `--mode rpc` enable it.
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
  };

  using ModelCycleResult = pike::session::SessionCoordinator::ModelCycleResult;

  // Resolves provider, workspace, PIKE_RECOVERY_MAX_RETRIES, and MCP
  // configuration from the environment, starts MCP servers and registers
  // their tools on the ToolPipeline, and opens the initial session.
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionChannel>> Open(
      Options options, OAuthPromptCallback on_oauth = {});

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
  [[nodiscard]] std::optional<pike::Error> LastRunError() const;
  [[nodiscard]] pike::Result<void> Submit(
      const pike::session::SessionCommand& command);

  // Subscribes directly to the live ReadModel stream: synchronously emits the
  // initial ReadModelBase snapshot followed by every ordered ReadModelPatch.
  [[nodiscard]] pike::session::ReadModelSubscription Subscribe(
      EventCallback callback);
  [[nodiscard]] ChannelSubscription SubscribeCatalogUpdated(
      CatalogUpdatedCallback callback);

  [[nodiscard]] const std::vector<pike::ai::ModelInfo>& AvailableModels()
      const noexcept;
  [[nodiscard]] const std::vector<std::string>& ModelIds() const noexcept;
  [[nodiscard]] const std::vector<pike::ai::ScopedModel>& ScopedModels()
      const noexcept;
  [[nodiscard]] const std::vector<pike::ai::ProviderStatus>& ProviderStatuses()
      const noexcept;
  void SetScopedModels(std::vector<pike::ai::ScopedModel> scoped);

  [[nodiscard]] std::optional<pike::ai::ModelInfo> CurrentModelInfo() const;
  [[nodiscard]] std::vector<pike::ai::ThinkingLevel> AvailableThinkingLevels()
      const;

  [[nodiscard]] pike::Result<void> SwitchModel(std::string_view model);
  [[nodiscard]] pike::Result<std::optional<ModelCycleResult>> CycleModel(
      bool backward = false);
  [[nodiscard]] pike::Result<std::optional<pike::ai::ThinkingLevel>>
  CycleThinkingLevel();

  // Re-fetches the model catalog asynchronously on the EventLoop without
  // blocking, updating AvailableModels(), ModelIds(), ScopedModels(),
  // ProviderStatuses(), and notifying CatalogUpdated subscribers.
  [[nodiscard]] pike::AsyncOp RefreshModels(
      ModelRefreshCallback on_complete = {});

  // Hot-reloads provider configuration, credentials, and catalog without
  // restarting the session. When `refresh_catalog` is false, completes
  // synchronously after reloading config/credentials/cache and notifies
  // CatalogUpdated subscribers.
  [[nodiscard]] pike::AsyncOp ReloadProviders(
      ProviderReloadCallback on_complete = {}, bool refresh_catalog = false);

  [[nodiscard]] std::string_view ActiveModel() const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::string_view ProviderName() const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::string_view WorkspaceRoot() const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::string_view SessionDir() const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::vector<std::string> ActiveToolNames() const;
  [[nodiscard]] const std::vector<std::string>& StartupDiagnostics()
      const noexcept;

 private:
  struct Impl;
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  SessionChannel(PassKey, std::unique_ptr<Impl> impl) noexcept;

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::frontend
