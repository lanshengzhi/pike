#pragma once

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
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

// In-process client channel between interactive/headless frontends
// (`pike_tui`, `-p`, `--mode json`, `--mode rpc`) and `FrontendRuntime`
// (ADR-0001, ADR-0002). Owns ReadModel caching, subscriber fan-out, and
// model/thinking cycling.
class SessionChannel {
 public:
  struct ProviderReloadResult {
    std::vector<pike::ai::ModelInfo> available_models{};
    std::vector<pike::ai::ProviderStatus> provider_statuses{};
  };

  using EventCallback =
      std::function<void(const pike::session::ReadModelEvent&)>;
  using CatalogUpdatedCallback = std::function<void()>;
  using ModelCycleResult = FrontendRuntime::ModelCycleResult;
  using ModelRefreshCallback = FrontendRuntime::ModelRefreshCallback;
  using ProviderReloadCallback =
      std::move_only_function<void(pike::Result<ProviderReloadResult>)>;

  // Creates an in-process `SessionChannel` backed by `FrontendRuntime`.
  [[nodiscard]] static std::unique_ptr<SessionChannel> CreateInProcess(
      FrontendRuntime& runtime);

  ~SessionChannel();

  SessionChannel(const SessionChannel&) = delete;
  SessionChannel& operator=(const SessionChannel&) = delete;
  SessionChannel(SessionChannel&&) = delete;
  SessionChannel& operator=(SessionChannel&&) = delete;

  [[nodiscard]] pike::EventLoop& Loop() noexcept;

  [[nodiscard]] const pike::session::ReadModelBase& Snapshot() const;
  [[nodiscard]] std::optional<pike::Error> LastRunError() const;
  [[nodiscard]] pike::Result<void> Submit(
      const pike::session::SessionCommand& command);
  [[nodiscard]] ChannelSubscription Subscribe(EventCallback callback);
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
  // Hot-reloads provider configuration, credentials, and catalog without
  // restarting the session.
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
