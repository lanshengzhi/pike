#include "pike/frontend/SessionChannel.hpp"

#include <memory>
#include <utility>

namespace pike::frontend {

InProcessSessionChannel::InProcessSessionChannel(
    FrontendRuntime& runtime) noexcept
    : runtime_(runtime) {}

InProcessSessionChannel::~InProcessSessionChannel() = default;

pike::EventLoop& InProcessSessionChannel::Loop() noexcept {
  return runtime_.Loop();
}

bool InProcessSessionChannel::IsRemote() const noexcept { return false; }

bool InProcessSessionChannel::IsConnected() const noexcept {
  return connected_;
}

pike::session::ReadModelBase InProcessSessionChannel::Snapshot() const {
  const auto& snap = runtime_.Session().Snapshot();
  return snap;
}

pike::Result<void> InProcessSessionChannel::Submit(
    const pike::session::SessionCommand& command) {
  if (!connected_) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "session channel is disconnected");
  }
  return runtime_.Session().Submit(command);
}

ChannelSubscription InProcessSessionChannel::Subscribe(EventCallback callback) {
  auto sub = std::make_shared<pike::session::ReadModelSubscription>(
      runtime_.Session().Subscribe(0, std::move(callback)));
  return ChannelSubscription{[sub]() { sub->Reset(); }};
}

ChannelSubscription InProcessSessionChannel::SubscribeErrors(
    ErrorCallback /*callback*/) {
  return {};
}

const std::vector<pike::ai::ModelInfo>&
InProcessSessionChannel::AvailableModels() const noexcept {
  return runtime_.AvailableModels();
}

const std::vector<std::string>& InProcessSessionChannel::ModelIds()
    const noexcept {
  return runtime_.ModelIds();
}

const std::vector<pike::ai::ScopedModel>&
InProcessSessionChannel::ScopedModels() const noexcept {
  return runtime_.ScopedModels();
}

void InProcessSessionChannel::SetScopedModels(
    std::vector<pike::ai::ScopedModel> scoped) {
  runtime_.SetScopedModels(std::move(scoped));
}

std::optional<pike::ai::ModelInfo> InProcessSessionChannel::CurrentModelInfo()
    const {
  return runtime_.CurrentModelInfo();
}

std::vector<pike::ai::ThinkingLevel>
InProcessSessionChannel::AvailableThinkingLevels() const {
  return runtime_.AvailableThinkingLevels();
}

pike::Result<void> InProcessSessionChannel::SwitchModel(
    std::string_view model) {
  return runtime_.SwitchModel(model);
}

pike::Result<std::optional<SessionChannel::ModelCycleResult>>
InProcessSessionChannel::CycleModel(bool backward) {
  return runtime_.CycleModel(backward);
}

pike::Result<std::optional<pike::ai::ThinkingLevel>>
InProcessSessionChannel::CycleThinkingLevel() {
  return runtime_.CycleThinkingLevel();
}

pike::AsyncOp InProcessSessionChannel::RefreshModels(
    ModelRefreshCallback on_complete) {
  return runtime_.RefreshModels(std::move(on_complete));
}

std::string_view InProcessSessionChannel::ActiveModel() const noexcept {
  return runtime_.ActiveModel();
}

std::string_view InProcessSessionChannel::ProviderName() const noexcept {
  return runtime_.ProviderName();
}

std::string_view InProcessSessionChannel::WorkspaceRoot() const noexcept {
  return runtime_.WorkspaceRoot();
}

std::string_view InProcessSessionChannel::SessionDir() const noexcept {
  return runtime_.SessionDir();
}

std::vector<std::string> InProcessSessionChannel::ActiveToolNames() const {
  return runtime_.ActiveToolNames();
}

const std::vector<std::string>& InProcessSessionChannel::StartupDiagnostics()
    const noexcept {
  return runtime_.StartupDiagnostics();
}

bool InProcessSessionChannel::McpStartupPending() const noexcept {
  return runtime_.McpStartupPending();
}

void InProcessSessionChannel::Disconnect() { connected_ = false; }

}  // namespace pike::frontend
