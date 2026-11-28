#include "pike/frontend/SessionChannel.hpp"

#include "pike/support/LifetimeGuard.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace pike::frontend {
namespace {

class InProcessSessionTransport final : public SessionTransport {
 public:
  explicit InProcessSessionTransport(FrontendRuntime& runtime) noexcept
      : runtime_(runtime) {}

  ~InProcessSessionTransport() override {
    lifetime_.Invalidate();
    CancelActiveRefresh();
    subscription_.Reset();
  }

  InProcessSessionTransport(const InProcessSessionTransport&) = delete;
  InProcessSessionTransport& operator=(const InProcessSessionTransport&) =
      delete;
  InProcessSessionTransport(InProcessSessionTransport&&) = delete;
  InProcessSessionTransport& operator=(InProcessSessionTransport&&) = delete;

  pike::EventLoop& Loop() noexcept override { return runtime_.Loop(); }
  bool IsRemote() const noexcept override { return false; }
  bool IsConnected() const noexcept override { return connected_; }

  InitialState LoadInitialState() const override {
    InitialState init{};
    init.snapshot = runtime_.Session().Snapshot();
    init.available_models = runtime_.AvailableModels();
    init.model_ids = runtime_.ModelIds();
    init.scoped_models = runtime_.ScopedModels();
    init.provider_statuses = runtime_.ProviderStatuses();
    init.active_model_fallback = std::string{runtime_.ActiveModel()};
    init.provider_fallback = std::string{runtime_.ProviderName()};
    init.workspace_root_fallback = std::string{runtime_.WorkspaceRoot()};
    init.session_dir_fallback = std::string{runtime_.SessionDir()};
    init.prefer_unqualified_model_id = runtime_.UsingMockAdapter();
    return init;
  }

  void Start(EventSink sink) override {
    sink_ = std::move(sink);
    const auto self = lifetime_.Weak();
    subscription_ = runtime_.Session().Subscribe(
        0, [self](const pike::session::ReadModelEvent& ev) {
          if (auto* transport = self.Get();
              transport != nullptr && transport->sink_.on_event) {
            transport->sink_.on_event(ev);
          }
        });
  }

  pike::Result<std::uint64_t> Submit(
      const pike::session::SessionCommand& command) override {
    if (!connected_) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "session channel is disconnected");
    }
    if (const auto* sw = std::get_if<pike::session::SwitchModel>(&command)) {
      PIKE_TRY(runtime_.SwitchModel(sw->model));
      return std::uint64_t{0};
    }
    PIKE_TRY(runtime_.Session().Submit(command));
    return std::uint64_t{0};
  }

  pike::AsyncOp RefreshModels(ModelRefreshCallback on_complete) override {
    CancelActiveRefresh();
    auto shared_op = std::make_shared<pike::AsyncOp>();
    auto completed = std::make_shared<bool>(false);
    const auto self = lifetime_.Weak();
    *shared_op = runtime_.RefreshModels(
        [self, shared_op, completed,
         cb = std::move(on_complete)](pike::Result<std::size_t> res) mutable {
          *completed = true;
          auto* transport = self.Get();
          if (transport == nullptr) {
            return;
          }
          if (transport->active_refresh_ == shared_op) {
            transport->active_refresh_.reset();
          }
          if (!cb) {
            return;
          }
          if (!res.has_value()) {
            cb(std::unexpected(std::move(res.error())));
            return;
          }
          cb(transport->runtime_.AvailableModels());
        });
    if (self.Alive() && !*completed) {
      active_refresh_ = shared_op;
    }
    return pike::AsyncOp{
        .op = shared_op->op,
        .cancel =
            [self, shared_op]() {
              if (auto* transport = self.Get();
                  transport != nullptr &&
                  transport->active_refresh_ == shared_op) {
                transport->active_refresh_.reset();
              }
              shared_op->Cancel();
            },
    };
  }

  pike::AsyncOp ReloadProviders(bool refresh_catalog,
                                ProviderReloadCallback on_complete) override {
    const pike::Status st = runtime_.ReloadProviders();
    if (!st.has_value()) {
      const pike::OpId op = runtime_.Loop().CreateOp();
      if (on_complete) {
        on_complete(std::unexpected(st.error()));
      }
      runtime_.Loop().Complete(op);
      return pike::AsyncOp{.op = op};
    }
    if (!refresh_catalog) {
      const pike::OpId op = runtime_.Loop().CreateOp();
      if (on_complete) {
        on_complete(ProviderReloadResult{
            .available_models = runtime_.AvailableModels(),
            .provider_statuses = runtime_.ProviderStatuses(),
        });
      }
      runtime_.Loop().Complete(op);
      return pike::AsyncOp{.op = op};
    }
    const auto self = lifetime_.Weak();
    return RefreshModels(
        [self, cb = std::move(on_complete)](
            pike::Result<std::vector<pike::ai::ModelInfo>> res) mutable {
          if (!cb) {
            return;
          }
          if (!res.has_value()) {
            cb(std::unexpected(std::move(res.error())));
            return;
          }
          auto* transport = self.Get();
          cb(ProviderReloadResult{
              .available_models = std::move(*res),
              .provider_statuses =
                  transport != nullptr
                      ? transport->runtime_.ProviderStatuses()
                      : std::vector<pike::ai::ProviderStatus>{},
          });
        });
  }

  void Disconnect() override {
    connected_ = false;
    CancelActiveRefresh();
    subscription_.Reset();
  }

  std::optional<pike::ai::ModelInfo> ResolveCurrentModelInfo() const override {
    return runtime_.CurrentModelInfo();
  }

  std::vector<std::string> ActiveToolNames() const override {
    return runtime_.ActiveToolNames();
  }

  const std::vector<std::string>& StartupDiagnostics() const noexcept override {
    return runtime_.StartupDiagnostics();
  }

  bool McpStartupPending() const noexcept override {
    return runtime_.McpStartupPending();
  }

  void OnScopedModelsChanged(
      const std::vector<pike::ai::ScopedModel>& scoped) override {
    runtime_.SetScopedModels(scoped);
  }

  std::optional<std::vector<pike::ai::ScopedModel>> SyncedScopedModels()
      const override {
    return runtime_.ScopedModels();
  }

 private:
  void CancelActiveRefresh() {
    if (active_refresh_ != nullptr) {
      auto pending = std::move(active_refresh_);
      pending->Cancel();
    }
  }

  FrontendRuntime& runtime_;
  bool connected_{true};
  EventSink sink_{};
  pike::session::ReadModelSubscription subscription_{};
  std::shared_ptr<pike::AsyncOp> active_refresh_{};
  pike::LifetimeOwner<InProcessSessionTransport> lifetime_{this};
};

}  // namespace

std::unique_ptr<SessionChannel> SessionChannel::CreateInProcess(
    FrontendRuntime& runtime) {
  return SessionChannel::Create(
      std::make_unique<InProcessSessionTransport>(runtime));
}

}  // namespace pike::frontend
