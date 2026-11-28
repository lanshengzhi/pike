#pragma once

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/WorkspaceEngine.hpp"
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
#include <vector>

namespace pike::frontend {

// Compiled RAII composition root shared by the CLI frontends (print mode and
// the interactive TUI).
//
// Owns the single-threaded EventLoop, shared HttpClient, ProviderAdapter,
// OffloadPool, and WorkspaceEngine in one Pimpl with a fixed, acyclic
// destruction order:
//   engine (destroys each session in order: coordinator -> mcp -> pipeline)
//   -> offload_pool -> adapter -> http_client -> loop.
//
// Frontends include only this header plus the sanctioned pike_session protocol
// surface (SessionCommand, ReadModel, SessionDirectory, etc.) and never need
// to wire pike_ai or pike_tools directly (ADR-0002).
class FrontendRuntime {
 public:
  using OAuthPromptCallback =
      std::function<void(std::string_view server_name, std::string_view url)>;
  using ModelRefreshCallback =
      std::move_only_function<void(pike::Result<std::size_t>)>;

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
    // `--model <pattern>[:<thinking>]`.
    std::string model_pattern{};
    // `--models <patterns>` (comma-separated patterns, repeatable).
    std::vector<std::string> model_scope_patterns{};
    // Explicit `--thinking <level>` override (takes precedence over
    // `:<thinking>` suffixes on `--model` or `--models`).
    std::optional<pike::ai::ThinkingLevel> thinking_level{};
    // When true (interactive TUI, `pike acp`, and `pike daemon`), Open()
    // returns immediately without blocking on MCP server initialization and
    // projects MCP readiness/diagnostics into the active session ReadModel once
    // complete.
    bool async_mcp_startup{false};
    // Offline mode (`--offline` / `PIKE_OFFLINE=1`): disables network catalog
    // refresh operations and keeps startup/refresh deterministic.
    bool offline{false};
    // PolicyGate mode (`kFailClosedDeny` in `pike exec` unless `--approve` is
    // passed; `kInteractiveAsk` in TUI/ACP/daemon unless `--approve` is
    // passed).
    pike::session::ApprovalPolicyMode approval_mode{
        pike::session::ApprovalPolicyMode::kInteractiveAsk};
    // When false (used by `pike acp` and `pike daemon`), initializes
    // WorkspaceEngine without opening an initial root session upfront.
    bool open_initial_session{true};
    // When true (`pike exec`), runs catalog readiness before opening the
    // session: 0ms warm cache (with async background ETag refresh if stale),
    // bounded cold `/models` probe when uncached and online, zero network I/O
    // under `--offline`, and clean error when zero providers are ready.
    bool prepare_exec_catalog{false};
    // Timeout for a cold `/models` probe in `pike exec`.
    std::chrono::milliseconds exec_cold_probe_timeout{
        std::chrono::milliseconds{1500}};
    // TTL for the on-disk Model Catalog cache (`model-catalog-cache.json`).
    std::chrono::seconds catalog_cache_ttl{
        pike::ai::ModelCatalog::kDefaultCacheTtl};
  };

  struct ModelDiscoveryOptions {
    bool offline{false};
    bool force_refresh{false};
    std::string cwd{};
    std::string config_dir{};
    std::string data_dir{};
    std::string state_dir{};
  };

  struct ModelDiscoveryReport {
    std::vector<pike::ai::ModelInfo> models{};
    std::vector<pike::ai::ProviderStatus> provider_statuses{};
    std::vector<std::string> warnings{};
    bool using_mock_adapter{false};
  };

  ~FrontendRuntime();
  FrontendRuntime(FrontendRuntime&&) noexcept;
  FrontendRuntime& operator=(FrontendRuntime&&) noexcept;
  FrontendRuntime(const FrontendRuntime&) = delete;
  FrontendRuntime& operator=(const FrontendRuntime&) = delete;

  // Resolves provider, workspace, PIKE_RECOVERY_MAX_RETRIES, and MCP
  // configuration from the environment, starts MCP servers and registers
  // their tools on the ToolPipeline, and opens the initial session.
  [[nodiscard]] static pike::Result<std::unique_ptr<FrontendRuntime>> Open(
      Options options, OAuthPromptCallback on_oauth = {});

  // Discovers available chat models and authoritative provider readiness
  // statuses through `ModelCatalog` (or `MockAdapter` when
  // `PIKE_PROVIDER=mock`). When `external_loop` is provided, runs HTTP
  // transfers on that EventLoop instead of creating a local one.
  [[nodiscard]] static pike::Result<ModelDiscoveryReport> DiscoverCatalog(
      ModelDiscoveryOptions options, pike::EventLoop* external_loop = nullptr);
  [[nodiscard]] static pike::Result<ModelDiscoveryReport> DiscoverCatalog() {
    return DiscoverCatalog(ModelDiscoveryOptions{}, nullptr);
  }

  // Convenience wrapper returning discovered chat models only.
  [[nodiscard]] static pike::Result<std::vector<pike::ai::ModelInfo>>
  DiscoverModels(bool offline = false);

  struct ModelCycleResult {
    pike::ai::ModelInfo model{};
    pike::ai::ThinkingLevel thinking_level{pike::ai::ThinkingLevel::kOff};
    bool is_scoped{false};
  };

  [[nodiscard]] pike::EventLoop& Loop() noexcept;
  [[nodiscard]] pike::session::WorkspaceEngine& Engine() noexcept;
  [[nodiscard]] pike::session::SessionCoordinator& Session() noexcept;

  // Opens or attaches a root session on Engine() with per-session MCP hosting.
  [[nodiscard]] pike::Result<pike::session::SessionCoordinator*> OpenSession(
      pike::session::SessionOpenSpec spec,
      std::optional<bool> async_mcp_startup = std::nullopt);

  // Submits SwitchModel to the active session and records the active model.
  [[nodiscard]] pike::Result<void> SwitchModel(std::string_view model);

  // Cycles to the next (or previous when `backward == true`) model in the
  // active scope (ScopedModels if non-empty, otherwise AvailableModels /
  // ModelIds), applying any scoped thinking level or clamping the current
  // thinking level to the chosen model's capabilities. Returns nullopt when
  // cycling is a no-op.
  [[nodiscard]] pike::Result<std::optional<ModelCycleResult>> CycleModel(
      bool backward = false);

  // Resolves catalog metadata for the active session model (falling back from
  // Session().CurrentModelInfo() to AvailableModels()).
  [[nodiscard]] std::optional<pike::ai::ModelInfo> CurrentModelInfo() const;

  // Returns the thinking levels supported by the active model.
  [[nodiscard]] std::vector<pike::ai::ThinkingLevel> AvailableThinkingLevels()
      const;

  // Cycles to the next supported thinking level for the active model. Returns
  // nullopt when the active model does not support reasoning or exposes at most
  // one level.
  [[nodiscard]] pike::Result<std::optional<pike::ai::ThinkingLevel>>
  CycleThinkingLevel();

  // Re-fetches the model catalog asynchronously on the EventLoop without
  // blocking, updating AvailableModels(), ModelIds(), ScopedModels(), and
  // adapter routing metadata. In offline mode or with MockAdapter, completes
  // synchronously as a no-op without performing network I/O.
  [[nodiscard]] pike::AsyncOp RefreshModels(
      ModelRefreshCallback on_complete = {});

  // Returns authoritative readiness status for every configured provider and
  // built-in Provider Preset (empty when using MockAdapter).
  [[nodiscard]] std::vector<pike::ai::ProviderStatus> ProviderStatuses() const;

  // Re-reads `config.json`, `ProviderCredentialStore`, and the Model Catalog
  // disk cache, updating `ModelRouter` in place without invalidating live
  // `ProviderAdapter&` references held by `WorkspaceEngine` or sessions.
  [[nodiscard]] pike::Status ReloadProviders();

  // Executes headless `pike exec` catalog readiness for the active provider:
  // warm cache starts in 0ms (launching non-blocking ETag refresh if stale and
  // online), uncached online provider runs one bounded cold `/models` probe,
  // offline mode performs zero network I/O, and zero ready providers returns
  // an actionable `pike provider add` error.
  [[nodiscard]] pike::Status EnsureExecCatalogReady(
      std::chrono::milliseconds cold_probe_timeout = std::chrono::milliseconds{
          1500});

  [[nodiscard]] std::string_view ActiveModel() const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::string_view ProviderName() const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] const std::vector<std::string>& ModelIds() const noexcept;
  [[nodiscard]] const std::vector<pike::ai::ModelInfo>& AvailableModels()
      const noexcept;
  [[nodiscard]] const std::vector<pike::ai::ScopedModel>& ScopedModels()
      const noexcept;
  void SetScopedModels(std::vector<pike::ai::ScopedModel> scoped);
  [[nodiscard]] const std::vector<std::string>& StartupDiagnostics()
      const noexcept;
  [[nodiscard]] std::string_view WorkspaceRoot() const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::string_view SessionDir() const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::size_t McpToolCount() const noexcept;
  [[nodiscard]] bool McpStartupPending() const noexcept;
  [[nodiscard]] std::uint32_t RecoveryMaxRetries() const noexcept;
  [[nodiscard]] std::vector<std::string> ActiveToolNames() const;
  [[nodiscard]] bool UsingMockAdapter() const noexcept;

 private:
  struct Impl;
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  FrontendRuntime(PassKey, std::unique_ptr<Impl> impl) noexcept;

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::frontend
