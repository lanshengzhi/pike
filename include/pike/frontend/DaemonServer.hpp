#pragma once

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/WorkspaceEngine.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::frontend {

// Multi-session local AF_UNIX workspace daemon (`pike daemon`) multiplexing
// standard ACP JSON-RPC 2.0 clients and native Pike `SessionChannel` clients
// on the single-threaded `EventLoop` (ADR-0001).
class DaemonServer {
 public:
  using ModelRefreshHandler = std::function<pike::AsyncOp(
      std::move_only_function<void(
          pike::Result<std::vector<pike::ai::ModelInfo>>)>)>;

  struct ProviderReloadResult {
    std::vector<pike::ai::ModelInfo> available_models{};
    std::vector<pike::ai::ProviderStatus> provider_statuses{};
  };

  using ProviderReloadHandler = std::function<pike::AsyncOp(
      bool refresh_catalog,
      std::move_only_function<void(pike::Result<ProviderReloadResult>)>)>;

  struct Config {
    // Explicit socket path (`--socket`); empty resolves
    // `DaemonSocketPath(ResolveRuntimeDir())`.
    std::string socket_path{};
    // Optional auto-shutdown timeout when 0 clients are connected and 0
    // sessions have active work on `WorkspaceEngine`.
    std::optional<std::chrono::milliseconds> idle_timeout{};
    // Invoked when `idle_timeout` triggers auto-shutdown.
    std::function<void()> on_idle_shutdown{};
    // Optional async model-catalog refresh handler (wired automatically by
    // `Start(FrontendRuntime&, Config)` / `RunDaemonForeground`).
    ModelRefreshHandler refresh_models{};
    // Optional async provider hot-reload handler (wired automatically by
    // `Start(FrontendRuntime&, Config)` / `RunDaemonForeground`).
    ProviderReloadHandler reload_providers{};
    // Initial provider statuses announced to attaching native clients.
    std::vector<pike::ai::ProviderStatus> initial_provider_statuses{};
  };

  ~DaemonServer();
  DaemonServer(const DaemonServer&) = delete;
  DaemonServer& operator=(const DaemonServer&) = delete;
  DaemonServer(DaemonServer&&) = delete;
  DaemonServer& operator=(DaemonServer&&) = delete;

  [[nodiscard]] static pike::Result<std::unique_ptr<DaemonServer>> Start(
      pike::session::WorkspaceEngine& engine,
      std::vector<pike::ai::ModelInfo> available_models, Config config);

  [[nodiscard]] static pike::Result<std::unique_ptr<DaemonServer>> Start(
      FrontendRuntime& runtime, Config config);

  [[nodiscard]] std::string_view SocketPath() const noexcept PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::size_t ConnectedClientCount() const noexcept;
  void Stop();

 private:
  struct Impl;
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  DaemonServer(PassKey, std::unique_ptr<Impl> impl) noexcept;

 private:
  std::unique_ptr<Impl> impl_;
};

// Foreground `pike daemon` runner blocking on `runtime.Loop()` until SIGINT,
// SIGTERM, or `idle_timeout` fires.
int RunDaemonForeground(FrontendRuntime& runtime, DaemonServer::Config config);

}  // namespace pike::frontend
