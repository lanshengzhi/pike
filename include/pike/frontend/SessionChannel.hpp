#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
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

// Transport-agnostic protocol seam between interactive/headless clients
// (`pike_tui`, `pike exec --connect`) and `WorkspaceEngine` (ADR-0001,
// ADR-0002).
class SessionChannel {
 public:
  using EventCallback =
      std::function<void(const pike::session::ReadModelEvent&)>;
  using ErrorCallback =
      std::function<void(const pike::Error& error, bool disconnected)>;
  using ModelCycleResult = FrontendRuntime::ModelCycleResult;
  using ModelRefreshCallback = FrontendRuntime::ModelRefreshCallback;

  virtual ~SessionChannel() = default;

  [[nodiscard]] virtual pike::EventLoop& Loop() noexcept = 0;
  [[nodiscard]] virtual bool IsRemote() const noexcept = 0;
  [[nodiscard]] virtual bool IsConnected() const noexcept = 0;

  [[nodiscard]] virtual const pike::session::ReadModelBase& Snapshot()
      const = 0;
  [[nodiscard]] virtual pike::Result<void> Submit(
      const pike::session::SessionCommand& command) = 0;
  [[nodiscard]] virtual ChannelSubscription Subscribe(
      EventCallback callback) = 0;
  [[nodiscard]] virtual ChannelSubscription SubscribeErrors(
      ErrorCallback callback) {
    (void)callback;
    return {};
  }

  [[nodiscard]] virtual const std::vector<pike::ai::ModelInfo>&
  AvailableModels() const noexcept = 0;
  [[nodiscard]] virtual const std::vector<std::string>& ModelIds()
      const noexcept = 0;
  [[nodiscard]] virtual const std::vector<pike::ai::ScopedModel>& ScopedModels()
      const noexcept = 0;
  virtual void SetScopedModels(std::vector<pike::ai::ScopedModel> scoped) = 0;

  [[nodiscard]] virtual std::optional<pike::ai::ModelInfo> CurrentModelInfo()
      const = 0;
  [[nodiscard]] virtual std::vector<pike::ai::ThinkingLevel>
  AvailableThinkingLevels() const = 0;

  [[nodiscard]] virtual pike::Result<void> SwitchModel(
      std::string_view model) = 0;
  [[nodiscard]] virtual pike::Result<std::optional<ModelCycleResult>>
  CycleModel(bool backward = false) = 0;
  [[nodiscard]] virtual pike::Result<std::optional<pike::ai::ThinkingLevel>>
  CycleThinkingLevel() = 0;
  [[nodiscard]] virtual pike::AsyncOp RefreshModels(
      ModelRefreshCallback on_complete = {}) = 0;

  [[nodiscard]] virtual std::string_view ActiveModel() const noexcept = 0;
  [[nodiscard]] virtual std::string_view ProviderName() const noexcept = 0;
  [[nodiscard]] virtual std::string_view WorkspaceRoot() const noexcept = 0;
  [[nodiscard]] virtual std::string_view SessionDir() const noexcept = 0;
  [[nodiscard]] virtual std::vector<std::string> ActiveToolNames() const = 0;
  [[nodiscard]] virtual const std::vector<std::string>& StartupDiagnostics()
      const noexcept = 0;
  [[nodiscard]] virtual bool McpStartupPending() const noexcept = 0;

  // Detaches the client channel without terminating remote daemon sessions.
  virtual void Disconnect() = 0;
};

// Direct in-process SessionChannel backed by FrontendRuntime / WorkspaceEngine.
class InProcessSessionChannel final : public SessionChannel {
 public:
  explicit InProcessSessionChannel(FrontendRuntime& runtime) noexcept;
  ~InProcessSessionChannel() override;

  InProcessSessionChannel(const InProcessSessionChannel&) = delete;
  InProcessSessionChannel& operator=(const InProcessSessionChannel&) = delete;
  InProcessSessionChannel(InProcessSessionChannel&&) = delete;
  InProcessSessionChannel& operator=(InProcessSessionChannel&&) = delete;

  pike::EventLoop& Loop() noexcept override;
  bool IsRemote() const noexcept override;
  bool IsConnected() const noexcept override;

  const pike::session::ReadModelBase& Snapshot() const override;
  pike::Result<void> Submit(
      const pike::session::SessionCommand& command) override;
  ChannelSubscription Subscribe(EventCallback callback) override;
  ChannelSubscription SubscribeErrors(ErrorCallback callback) override;

  const std::vector<pike::ai::ModelInfo>& AvailableModels()
      const noexcept override;
  const std::vector<std::string>& ModelIds() const noexcept override;
  const std::vector<pike::ai::ScopedModel>& ScopedModels()
      const noexcept override;
  void SetScopedModels(std::vector<pike::ai::ScopedModel> scoped) override;

  std::optional<pike::ai::ModelInfo> CurrentModelInfo() const override;
  std::vector<pike::ai::ThinkingLevel> AvailableThinkingLevels() const override;

  pike::Result<void> SwitchModel(std::string_view model) override;
  pike::Result<std::optional<ModelCycleResult>> CycleModel(
      bool backward = false) override;
  pike::Result<std::optional<pike::ai::ThinkingLevel>> CycleThinkingLevel()
      override;
  pike::AsyncOp RefreshModels(ModelRefreshCallback on_complete = {}) override;

  std::string_view ActiveModel() const noexcept override;
  std::string_view ProviderName() const noexcept override;
  std::string_view WorkspaceRoot() const noexcept override;
  std::string_view SessionDir() const noexcept override;
  std::vector<std::string> ActiveToolNames() const override;
  const std::vector<std::string>& StartupDiagnostics() const noexcept override;
  bool McpStartupPending() const noexcept override;

  void Disconnect() override;

 private:
  FrontendRuntime& runtime_;
  bool connected_{true};
};

// Remote AF_UNIX stream client attached to a running `pike daemon` instance.
class UnixSocketSessionChannel final : public SessionChannel {
 public:
  ~UnixSocketSessionChannel() override;

  UnixSocketSessionChannel(const UnixSocketSessionChannel&) = delete;
  UnixSocketSessionChannel& operator=(const UnixSocketSessionChannel&) = delete;
  UnixSocketSessionChannel(UnixSocketSessionChannel&&) = delete;
  UnixSocketSessionChannel& operator=(UnixSocketSessionChannel&&) = delete;

  // Connects to `socket_path` (or default XDG runtime daemon.sock when empty),
  // attaches/opens `spec` in the daemon's WorkspaceEngine, and synchronizes the
  // initial ReadModelBase snapshot.
  [[nodiscard]] static pike::Result<std::unique_ptr<UnixSocketSessionChannel>>
  Connect(pike::EventLoop& loop, std::string_view socket_path,
          pike::session::SessionOpenSpec spec);

  pike::EventLoop& Loop() noexcept override;
  bool IsRemote() const noexcept override;
  bool IsConnected() const noexcept override;

  const pike::session::ReadModelBase& Snapshot() const override;
  pike::Result<void> Submit(
      const pike::session::SessionCommand& command) override;
  ChannelSubscription Subscribe(EventCallback callback) override;
  ChannelSubscription SubscribeErrors(ErrorCallback callback) override;

  const std::vector<pike::ai::ModelInfo>& AvailableModels()
      const noexcept override;
  const std::vector<std::string>& ModelIds() const noexcept override;
  const std::vector<pike::ai::ScopedModel>& ScopedModels()
      const noexcept override;
  void SetScopedModels(std::vector<pike::ai::ScopedModel> scoped) override;

  std::optional<pike::ai::ModelInfo> CurrentModelInfo() const override;
  std::vector<pike::ai::ThinkingLevel> AvailableThinkingLevels() const override;

  pike::Result<void> SwitchModel(std::string_view model) override;
  pike::Result<std::optional<ModelCycleResult>> CycleModel(
      bool backward = false) override;
  pike::Result<std::optional<pike::ai::ThinkingLevel>> CycleThinkingLevel()
      override;
  pike::AsyncOp RefreshModels(ModelRefreshCallback on_complete = {}) override;

  std::string_view ActiveModel() const noexcept override;
  std::string_view ProviderName() const noexcept override;
  std::string_view WorkspaceRoot() const noexcept override;
  std::string_view SessionDir() const noexcept override;
  std::vector<std::string> ActiveToolNames() const override;
  const std::vector<std::string>& StartupDiagnostics() const noexcept override;
  bool McpStartupPending() const noexcept override;

  void Disconnect() override;

 private:
  struct Impl;
  explicit UnixSocketSessionChannel(std::unique_ptr<Impl> impl) noexcept;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::frontend
