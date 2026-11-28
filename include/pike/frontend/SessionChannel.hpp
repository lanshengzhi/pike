#pragma once

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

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

// Narrow transport seam beneath `SessionChannel` (Ports & Adapters).
// Implementations handle only transport mechanics (in-process runtime bridge,
// AF_UNIX daemon socket, or test doubles); `SessionChannel` owns ReadModel
// caching, subscriber fan-out, model/thinking cycling, and optimistic rollback.
class SessionTransport {
 public:
  struct InitialState {
    pike::session::ReadModelBase snapshot{};
    std::vector<pike::ai::ModelInfo> available_models{};
    std::vector<std::string> model_ids{};
    std::vector<pike::ai::ScopedModel> scoped_models{};
    std::vector<pike::ai::ProviderStatus> provider_statuses{};
    bool prefer_unqualified_model_id{false};
    std::string active_model_fallback{};
    std::string provider_fallback{};
    std::string workspace_root_fallback{};
    std::string session_dir_fallback{};
  };

  struct ProviderReloadResult {
    std::vector<pike::ai::ModelInfo> available_models{};
    std::vector<pike::ai::ProviderStatus> provider_statuses{};
  };

  struct EventSink {
    std::function<void(const pike::session::ReadModelEvent&)> on_event{};
    std::function<void(std::uint64_t req_id, bool ok,
                       const std::optional<pike::Error>& error)>
        on_command_ack{};
    std::function<void(const pike::Error& error, bool disconnected)> on_error{};
    std::function<void(std::vector<pike::ai::ModelInfo>)> on_models_updated{};
    std::function<void(std::vector<pike::ai::ModelInfo>,
                       std::vector<pike::ai::ProviderStatus>)>
        on_providers_reloaded{};
  };

  using ModelRefreshCallback = std::move_only_function<void(
      pike::Result<std::vector<pike::ai::ModelInfo>>)>;
  using ProviderReloadCallback =
      std::move_only_function<void(pike::Result<ProviderReloadResult>)>;

  virtual ~SessionTransport() = default;

  [[nodiscard]] virtual pike::EventLoop& Loop() noexcept = 0;
  [[nodiscard]] virtual bool IsRemote() const noexcept = 0;
  [[nodiscard]] virtual bool IsConnected() const noexcept = 0;

  // Returns the initial snapshot and catalog metadata observed when the
  // transport opened/attached. Called once by `SessionChannel` before `Start`.
  [[nodiscard]] virtual InitialState LoadInitialState() const = 0;

  // Registers `SessionChannel`'s single push sink on the transport.
  virtual void Start(EventSink sink) = 0;

  // Submits `command` over the transport and returns its correlation `req_id`
  // (0 for synchronous local transports without async acks).
  [[nodiscard]] virtual pike::Result<std::uint64_t> Submit(
      const pike::session::SessionCommand& command) = 0;

  // Refreshes the model catalog asynchronously on `Loop()`.
  [[nodiscard]] virtual pike::AsyncOp RefreshModels(
      ModelRefreshCallback on_complete) = 0;

  // Hot-reloads provider configuration, stored credentials, and disk catalog
  // cache (and optionally refreshes remote `/models` when `refresh_catalog` is
  // true) asynchronously on `Loop()`.
  [[nodiscard]] virtual pike::AsyncOp ReloadProviders(
      bool refresh_catalog, ProviderReloadCallback on_complete) {
    (void)refresh_catalog;
    return RefreshModels(
        [cb = std::move(on_complete)](
            pike::Result<std::vector<pike::ai::ModelInfo>> res) mutable {
          if (!cb) {
            return;
          }
          if (!res.has_value()) {
            cb(std::unexpected(std::move(res.error())));
            return;
          }
          cb(ProviderReloadResult{
              .available_models = std::move(*res),
          });
        });
  }

  // Detaches the transport cleanly without terminating remote daemon sessions.
  virtual void Disconnect() = 0;

  // Optional transport-owned live metadata (default-implemented so minimal
  // transports and test doubles need not override them).
  [[nodiscard]] virtual std::optional<pike::ai::ModelInfo>
  ResolveCurrentModelInfo() const {
    return std::nullopt;
  }
  [[nodiscard]] virtual std::vector<std::string> ActiveToolNames() const {
    return {};
  }
  [[nodiscard]] virtual const std::vector<std::string>& StartupDiagnostics()
      const noexcept {
    static const std::vector<std::string> kEmpty{};
    return kEmpty;
  }
  [[nodiscard]] virtual bool McpStartupPending() const noexcept {
    return false;
  }
  virtual void OnScopedModelsChanged(
      const std::vector<pike::ai::ScopedModel>& /*scoped*/) {}
  [[nodiscard]] virtual std::optional<std::vector<pike::ai::ScopedModel>>
  SyncedScopedModels() const {
    return std::nullopt;
  }
};

// Concrete transport-agnostic client channel between interactive/headless
// frontends (`pike_tui`, `pike exec --connect`) and `WorkspaceEngine`
// (ADR-0001, ADR-0002, ADR-0007).
class SessionChannel {
 public:
  using EventCallback =
      std::function<void(const pike::session::ReadModelEvent&)>;
  using ErrorCallback =
      std::function<void(const pike::Error& error, bool disconnected)>;
  using CatalogUpdatedCallback = std::function<void()>;
  using ModelCycleResult = FrontendRuntime::ModelCycleResult;
  using ModelRefreshCallback = FrontendRuntime::ModelRefreshCallback;
  using ProviderReloadResult = SessionTransport::ProviderReloadResult;
  using ProviderReloadCallback = SessionTransport::ProviderReloadCallback;

  // Constructs a `SessionChannel` over any `SessionTransport` implementation.
  [[nodiscard]] static std::unique_ptr<SessionChannel> Create(
      std::unique_ptr<SessionTransport> transport);

  // Creates an in-process `SessionChannel` backed by `FrontendRuntime`.
  [[nodiscard]] static std::unique_ptr<SessionChannel> CreateInProcess(
      FrontendRuntime& runtime);

  // Connects to `socket_path` (or default XDG runtime daemon.sock when empty),
  // attaches/opens `spec` in the daemon's `WorkspaceEngine`, and returns a
  // synchronized remote `SessionChannel`.
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionChannel>>
  ConnectUnixSocket(pike::EventLoop& loop, std::string_view socket_path,
                    pike::session::SessionOpenSpec spec);

  ~SessionChannel();

  SessionChannel(const SessionChannel&) = delete;
  SessionChannel& operator=(const SessionChannel&) = delete;
  SessionChannel(SessionChannel&&) = delete;
  SessionChannel& operator=(SessionChannel&&) = delete;

  [[nodiscard]] pike::EventLoop& Loop() noexcept;
  [[nodiscard]] bool IsRemote() const noexcept;
  [[nodiscard]] bool IsConnected() const noexcept;

  [[nodiscard]] const pike::session::ReadModelBase& Snapshot() const;
  [[nodiscard]] pike::Result<void> Submit(
      const pike::session::SessionCommand& command);
  [[nodiscard]] ChannelSubscription Subscribe(EventCallback callback);
  [[nodiscard]] ChannelSubscription SubscribeErrors(ErrorCallback callback);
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
  [[nodiscard]] pike::AsyncOp RefreshModels(
      ModelRefreshCallback on_complete = {});
  // Hot-reloads provider configuration, credentials, and catalog across both
  // in-process and remote `Workspace Daemon` transports without restarting.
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
  [[nodiscard]] bool McpStartupPending() const noexcept;

  // Detaches the client channel without terminating remote daemon sessions.
  void Disconnect();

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
