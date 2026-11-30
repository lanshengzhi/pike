#include "pike/frontend/SessionChannel.hpp"

#include "ModelControls.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::frontend {

struct SessionChannel::Impl {
  struct Subscriber {
    std::uint64_t id{0};
    EventCallback cb{};
  };

  struct CatalogSubscriber {
    std::uint64_t id{0};
    CatalogUpdatedCallback cb{};
  };

  FrontendRuntime& runtime;
  pike::session::ReadModelBase base{};
  detail::ModelControls models{};
  std::vector<pike::ai::ProviderStatus> provider_statuses{};
  std::string active_model_fallback{};
  std::string provider_fallback{};
  std::string workspace_root_fallback{};
  std::string session_dir_fallback{};

  pike::session::ReadModelSubscription subscription{};
  std::shared_ptr<pike::AsyncOp> active_refresh{};
  std::uint64_t next_sub_id{1};
  std::vector<Subscriber> subscribers{};
  std::vector<CatalogSubscriber> catalog_subscribers{};
  pike::LifetimeOwner<Impl> lifetime{this};

  explicit Impl(FrontendRuntime& rt) noexcept : runtime(rt) {}

  ~Impl() {
    lifetime.Invalidate();
    CancelActiveRefresh();
    subscription.Reset();
    subscribers.clear();
    catalog_subscribers.clear();
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void CancelActiveRefresh() {
    if (active_refresh != nullptr) {
      auto pending = std::move(active_refresh);
      pending->Cancel();
    }
  }

  void BroadcastEvent(const pike::session::ReadModelEvent& ev) {
    const std::vector<Subscriber> copy = subscribers;
    for (const Subscriber& sub : copy) {
      if (sub.cb) {
        sub.cb(ev);
      }
    }
  }

  void OnEvent(const pike::session::ReadModelEvent& ev) {
    if (!lifetime.Alive()) {
      return;
    }
    std::visit(
        [this](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::session::ReadModelBase>) {
            base = item;
          } else if constexpr (std::is_same_v<T,
                                              pike::session::ReadModelPatch>) {
            pike::session::ApplyReadModelPatchInPlace(base, item);
          } else {
            static_assert(false, "unhandled ReadModelEvent alternative");
          }
        },
        ev);
    BroadcastEvent(ev);
  }

  void BroadcastCatalogUpdated() {
    const std::vector<CatalogSubscriber> copy = catalog_subscribers;
    for (const CatalogSubscriber& sub : copy) {
      if (sub.cb) {
        sub.cb();
      }
    }
  }

  std::size_t SyncCatalogFromRuntime(bool include_provider_statuses) {
    if (!lifetime.Alive()) {
      return 0;
    }
    if (include_provider_statuses) {
      provider_statuses = runtime.ProviderStatuses();
    }
    models.ApplyCatalog(runtime.AvailableModels(),
                        std::span<const std::string>{},
                        /*filter_chat_only=*/false);
    models.ReplaceScopedModels(runtime.ScopedModels());
    const std::size_t count = models.AvailableModels().size();
    BroadcastCatalogUpdated();
    return count;
  }

  pike::Status SubmitCommand(const pike::session::SessionCommand& command) {
    if (const auto* sw = std::get_if<pike::session::SwitchModel>(&command)) {
      return runtime.SwitchModel(sw->model);
    }
    return runtime.Session().Submit(command);
  }

  template <typename OnDone>
  pike::AsyncOp StartModelRefresh(bool include_provider_statuses,
                                  OnDone&& on_done) {
    CancelActiveRefresh();
    auto shared_op = std::make_shared<pike::AsyncOp>();
    auto completed = std::make_shared<bool>(false);
    const auto weak = lifetime.Weak();
    *shared_op = runtime.RefreshModels(
        [weak, shared_op, completed, include_provider_statuses,
         done = std::forward<OnDone>(on_done)](
            pike::Result<std::size_t> res) mutable {
          *completed = true;
          if (!res.has_value()) {
            if (Impl* self = weak.Get();
                self != nullptr && self->active_refresh == shared_op) {
              self->active_refresh.reset();
            }
            done(std::unexpected(std::move(res.error())));
            return;
          }
          std::vector<pike::ai::ModelInfo> refreshed_models{};
          std::vector<pike::ai::ProviderStatus> refreshed_statuses{};
          std::size_t count = *res;
          if (Impl* self = weak.Get()) {
            if (self->active_refresh == shared_op) {
              self->active_refresh.reset();
            }
            refreshed_models = self->runtime.AvailableModels();
            if (include_provider_statuses) {
              refreshed_statuses = self->runtime.ProviderStatuses();
            }
            count = self->SyncCatalogFromRuntime(include_provider_statuses);
          }
          done(std::tuple{count, std::move(refreshed_models),
                          std::move(refreshed_statuses)});
        });
    if (weak.Alive() && !*completed) {
      active_refresh = shared_op;
    }
    return pike::AsyncOp{
        .op = shared_op->op,
        .cancel =
            [weak, shared_op]() {
              if (Impl* self = weak.Get();
                  self != nullptr && self->active_refresh == shared_op) {
                self->active_refresh.reset();
              }
              shared_op->Cancel();
            },
    };
  }
};

SessionChannel::SessionChannel(PassKey, std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

SessionChannel::~SessionChannel() = default;

std::unique_ptr<SessionChannel> SessionChannel::CreateInProcess(
    FrontendRuntime& runtime) {
  auto impl = std::make_unique<Impl>(runtime);
  impl->active_model_fallback = std::string{runtime.ActiveModel()};
  impl->provider_fallback = std::string{runtime.ProviderName()};
  impl->workspace_root_fallback = std::string{runtime.WorkspaceRoot()};
  impl->session_dir_fallback = std::string{runtime.SessionDir()};
  impl->provider_statuses = runtime.ProviderStatuses();
  impl->models.SetInitialState(
      runtime.AvailableModels(), runtime.ModelIds(), runtime.ScopedModels(),
      /*user_overrode=*/false, runtime.UsingMockAdapter());

  const auto weak = impl->lifetime.Weak();
  impl->subscription = runtime.Session().Subscribe(
      [weak](const pike::session::ReadModelEvent& ev) {
        if (Impl* self = weak.Get()) {
          self->OnEvent(ev);
        }
      });

  return std::make_unique<SessionChannel>(PassKey{}, std::move(impl));
}

pike::EventLoop& SessionChannel::Loop() noexcept {
  return impl_->runtime.Loop();
}

const pike::session::ReadModelBase& SessionChannel::Snapshot() const {
  return impl_->base;
}

std::optional<pike::Error> SessionChannel::LastRunError() const {
  return impl_->runtime.Session().LastRunError();
}

pike::Result<void> SessionChannel::Submit(
    const pike::session::SessionCommand& command) {
  return impl_->SubmitCommand(command);
}

ChannelSubscription SessionChannel::Subscribe(EventCallback callback) {
  const std::uint64_t id = impl_->next_sub_id++;
  impl_->subscribers.push_back(
      Impl::Subscriber{.id = id, .cb = std::move(callback)});
  const auto weak = impl_->lifetime.Weak();
  return ChannelSubscription{[weak, id]() {
    if (Impl* self = weak.Get()) {
      std::erase_if(self->subscribers,
                    [id](const Impl::Subscriber& s) { return s.id == id; });
    }
  }};
}

ChannelSubscription SessionChannel::SubscribeCatalogUpdated(
    CatalogUpdatedCallback callback) {
  const std::uint64_t id = impl_->next_sub_id++;
  impl_->catalog_subscribers.push_back(
      Impl::CatalogSubscriber{.id = id, .cb = std::move(callback)});
  const auto weak = impl_->lifetime.Weak();
  return ChannelSubscription{[weak, id]() {
    if (Impl* self = weak.Get()) {
      std::erase_if(
          self->catalog_subscribers,
          [id](const Impl::CatalogSubscriber& s) { return s.id == id; });
    }
  }};
}

const std::vector<pike::ai::ModelInfo>& SessionChannel::AvailableModels()
    const noexcept {
  return impl_->models.AvailableModels();
}

const std::vector<std::string>& SessionChannel::ModelIds() const noexcept {
  return impl_->models.ModelIds();
}

const std::vector<pike::ai::ScopedModel>& SessionChannel::ScopedModels()
    const noexcept {
  return impl_->models.ScopedModels();
}

const std::vector<pike::ai::ProviderStatus>& SessionChannel::ProviderStatuses()
    const noexcept {
  return impl_->provider_statuses;
}

void SessionChannel::SetScopedModels(
    std::vector<pike::ai::ScopedModel> scoped) {
  impl_->models.SetScopedModels(std::move(scoped));
  impl_->runtime.SetScopedModels(impl_->models.ScopedModels());
}

std::optional<pike::ai::ModelInfo> SessionChannel::CurrentModelInfo() const {
  if (auto info = impl_->runtime.CurrentModelInfo(); info.has_value()) {
    return info;
  }
  return impl_->models.FindModelInfo(ActiveModel());
}

std::vector<pike::ai::ThinkingLevel> SessionChannel::AvailableThinkingLevels()
    const {
  return impl_->models.AvailableThinkingLevels(
      ActiveModel(), impl_->runtime.CurrentModelInfo());
}

pike::Result<void> SessionChannel::SwitchModel(std::string_view model) {
  return impl_->SubmitCommand(pike::session::SessionCommand{
      pike::session::SwitchModel{.model = std::string{model}}});
}

pike::Result<std::optional<SessionChannel::ModelCycleResult>>
SessionChannel::CycleModel(bool backward) {
  const std::string_view active_id = !impl_->base.model.empty()
                                         ? std::string_view{impl_->base.model}
                                         : ActiveModel();
  const auto plan = impl_->models.PlanModelCycle(
      active_id, impl_->base.thinking_level, ProviderName(), backward);
  if (!plan.has_value()) {
    return std::optional<ModelCycleResult>{std::nullopt};
  }
  PIKE_TRY(SwitchModel(plan->model_key));
  if (plan->set_thinking.has_value()) {
    PIKE_TRY(impl_->SubmitCommand(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = *plan->set_thinking}}));
  }
  return std::optional<ModelCycleResult>{ModelCycleResult{
      .model = plan->model,
      .thinking_level = plan->effective_thinking,
      .is_scoped = plan->is_scoped,
  }};
}

pike::Result<std::optional<pike::ai::ThinkingLevel>>
SessionChannel::CycleThinkingLevel() {
  const auto next =
      impl_->models.PlanThinkingCycle(ActiveModel(), impl_->base.thinking_level,
                                      impl_->runtime.CurrentModelInfo());
  if (!next.has_value()) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  PIKE_TRY(impl_->SubmitCommand(pike::session::SessionCommand{
      pike::session::SetThinkingLevel{.level = *next}}));
  return next;
}

pike::AsyncOp SessionChannel::RefreshModels(ModelRefreshCallback on_complete) {
  using RefreshTuple = std::tuple<std::size_t, std::vector<pike::ai::ModelInfo>,
                                  std::vector<pike::ai::ProviderStatus>>;
  return impl_->StartModelRefresh(
      /*include_provider_statuses=*/false,
      [cb = std::move(on_complete)](pike::Result<RefreshTuple> res) mutable {
        if (!cb) {
          return;
        }
        if (!res.has_value()) {
          cb(std::unexpected(std::move(res.error())));
          return;
        }
        cb(std::get<0>(*res));
      });
}

pike::AsyncOp SessionChannel::ReloadProviders(
    ProviderReloadCallback on_complete, bool refresh_catalog) {
  pike::EventLoop& loop = impl_->runtime.Loop();
  const pike::Status st = impl_->runtime.ReloadProviders();
  if (!st.has_value()) {
    const pike::OpId op = loop.CreateOp();
    if (on_complete) {
      on_complete(std::unexpected(st.error()));
    }
    loop.Complete(op);
    return pike::AsyncOp{.op = op};
  }
  if (!refresh_catalog) {
    ProviderReloadResult result{
        .available_models = impl_->runtime.AvailableModels(),
        .provider_statuses = impl_->runtime.ProviderStatuses(),
    };
    (void)impl_->SyncCatalogFromRuntime(/*include_provider_statuses=*/true);
    const pike::OpId op = loop.CreateOp();
    if (on_complete) {
      on_complete(std::move(result));
    }
    loop.Complete(op);
    return pike::AsyncOp{.op = op};
  }
  using RefreshTuple = std::tuple<std::size_t, std::vector<pike::ai::ModelInfo>,
                                  std::vector<pike::ai::ProviderStatus>>;
  return impl_->StartModelRefresh(
      /*include_provider_statuses=*/true,
      [cb = std::move(on_complete)](pike::Result<RefreshTuple> res) mutable {
        if (!cb) {
          return;
        }
        if (!res.has_value()) {
          cb(std::unexpected(std::move(res.error())));
          return;
        }
        cb(ProviderReloadResult{
            .available_models = std::move(std::get<1>(*res)),
            .provider_statuses = std::move(std::get<2>(*res)),
        });
      });
}

std::string_view SessionChannel::ActiveModel() const noexcept {
  if (impl_->base.model == "mock" && impl_->models.AvailableModels().empty()) {
    return {};
  }
  if (!impl_->base.model.empty()) {
    return impl_->base.model;
  }
  return impl_->active_model_fallback;
}

std::string_view SessionChannel::ProviderName() const noexcept {
  if (!impl_->base.provider.empty()) {
    return impl_->base.provider;
  }
  return impl_->provider_fallback;
}

std::string_view SessionChannel::WorkspaceRoot() const noexcept {
  if (!impl_->base.cwd.empty()) {
    return impl_->base.cwd;
  }
  return impl_->workspace_root_fallback;
}

std::string_view SessionChannel::SessionDir() const noexcept {
  if (!impl_->base.session_dir.empty()) {
    return impl_->base.session_dir;
  }
  return impl_->session_dir_fallback;
}

std::vector<std::string> SessionChannel::ActiveToolNames() const {
  return impl_->runtime.ActiveToolNames();
}

const std::vector<std::string>& SessionChannel::StartupDiagnostics()
    const noexcept {
  return impl_->runtime.StartupDiagnostics();
}

bool SessionChannel::McpStartupPending() const noexcept {
  return impl_->runtime.McpStartupPending();
}

}  // namespace pike::frontend
