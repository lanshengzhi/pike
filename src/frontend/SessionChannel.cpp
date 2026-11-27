#include "pike/frontend/SessionChannel.hpp"

#include "ModelControls.hpp"
#include "pike/session/ConversationRecord.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::frontend {
namespace {

enum class OptimisticField : std::uint8_t {
  kModel = 0,
  kThinking,
};

struct PendingOptimistic {
  std::uint64_t req_id{0};
  OptimisticField field{OptimisticField::kModel};
  std::string value{};
  bool patch_applied{false};
};

bool PatchUpdatesModel(const pike::session::ReadModelPatch& patch) noexcept {
  if (const auto* settings =
          std::get_if<pike::session::SessionSettingsChanged>(&patch.payload)) {
    return settings->model.has_value();
  }
  if (const auto* appended =
          std::get_if<pike::session::RecordAppended>(&patch.payload)) {
    if (const auto* mc =
            std::get_if<pike::session::ModelChangeRecord>(&appended->record)) {
      return !mc->model_id.empty();
    }
  }
  return false;
}

bool PatchUpdatesThinking(const pike::session::ReadModelPatch& patch) noexcept {
  if (const auto* settings =
          std::get_if<pike::session::SessionSettingsChanged>(&patch.payload)) {
    return settings->thinking_level.has_value();
  }
  if (const auto* reloaded =
          std::get_if<pike::session::ResourcesReloaded>(&patch.payload)) {
    return reloaded->thinking_level.has_value();
  }
  if (const auto* appended =
          std::get_if<pike::session::RecordAppended>(&patch.payload)) {
    if (const auto* tc = std::get_if<pike::session::ThinkingLevelChangeRecord>(
            &appended->record)) {
      return !tc->thinking_level.empty();
    }
  }
  return false;
}

}  // namespace

struct SessionChannel::Impl {
  struct Subscriber {
    std::uint64_t id{0};
    EventCallback cb{};
  };

  struct ErrorSubscriber {
    std::uint64_t id{0};
    ErrorCallback cb{};
  };

  struct CatalogSubscriber {
    std::uint64_t id{0};
    CatalogUpdatedCallback cb{};
  };

  std::unique_ptr<SessionTransport> transport{};
  pike::session::ReadModelBase base{};
  detail::ModelControls models{};
  std::vector<pike::ai::ProviderStatus> provider_statuses{};
  std::string active_model_fallback{};
  std::string provider_fallback{};
  std::string workspace_root_fallback{};
  std::string session_dir_fallback{};

  std::string authoritative_model{};
  std::string authoritative_thinking{};
  std::size_t unpatched_model_acks{0};
  std::size_t unpatched_thinking_acks{0};
  std::vector<PendingOptimistic> pending_optimistic{};

  std::uint64_t next_sub_id{1};
  std::vector<Subscriber> subscribers{};
  std::vector<ErrorSubscriber> error_subscribers{};
  std::vector<CatalogSubscriber> catalog_subscribers{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};

  explicit Impl(std::unique_ptr<SessionTransport> t)
      : transport(std::move(t)) {}

  ~Impl() {
    *alive = false;
    subscribers.clear();
    error_subscribers.clear();
    catalog_subscribers.clear();
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  std::optional<std::string_view> LatestPending(
      OptimisticField field) const noexcept {
    for (auto it = pending_optimistic.rbegin(); it != pending_optimistic.rend();
         ++it) {
      if (it->field == field) {
        return std::string_view{it->value};
      }
    }
    return std::nullopt;
  }

  void MarkOldestPendingPatchApplied(OptimisticField field) noexcept {
    for (PendingOptimistic& entry : pending_optimistic) {
      if (entry.field == field && !entry.patch_applied) {
        entry.patch_applied = true;
        return;
      }
    }
  }

  void ResetOptimisticState() noexcept {
    pending_optimistic.clear();
    unpatched_model_acks = 0;
    unpatched_thinking_acks = 0;
  }

  void ReconcileOptimisticFields() {
    if (const auto pending_model = LatestPending(OptimisticField::kModel);
        pending_model.has_value()) {
      base.model = std::string{*pending_model};
    } else {
      base.model = authoritative_model;
    }
    if (const auto pending_thinking = LatestPending(OptimisticField::kThinking);
        pending_thinking.has_value()) {
      base.thinking_level = std::string{*pending_thinking};
    } else {
      base.thinking_level = authoritative_thinking;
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

  void BroadcastError(const pike::Error& err, bool disconnected) {
    const std::vector<ErrorSubscriber> copy = error_subscribers;
    for (const ErrorSubscriber& sub : copy) {
      if (sub.cb) {
        sub.cb(err, disconnected);
      }
    }
  }

  void OnEvent(const pike::session::ReadModelEvent& ev) {
    if (!*alive) {
      return;
    }
    std::visit(
        [this](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::session::ReadModelBase>) {
            base = item;
            authoritative_model = base.model;
            authoritative_thinking = base.thinking_level;
            ResetOptimisticState();
          } else if constexpr (std::is_same_v<T,
                                              pike::session::ReadModelPatch>) {
            pike::session::ApplyReadModelPatchInPlace(base, item);
            if (std::holds_alternative<pike::session::SessionReplaced>(
                    item.payload)) {
              authoritative_model = base.model;
              authoritative_thinking = base.thinking_level;
              ResetOptimisticState();
              return;
            }
            if (PatchUpdatesModel(item)) {
              authoritative_model = base.model;
              if (unpatched_model_acks > 0) {
                --unpatched_model_acks;
              } else {
                MarkOldestPendingPatchApplied(OptimisticField::kModel);
              }
              if (const auto pending = LatestPending(OptimisticField::kModel);
                  pending.has_value()) {
                base.model = std::string{*pending};
              }
            }
            if (PatchUpdatesThinking(item)) {
              authoritative_thinking = base.thinking_level;
              if (unpatched_thinking_acks > 0) {
                --unpatched_thinking_acks;
              } else {
                MarkOldestPendingPatchApplied(OptimisticField::kThinking);
              }
              if (const auto pending =
                      LatestPending(OptimisticField::kThinking);
                  pending.has_value()) {
                base.thinking_level = std::string{*pending};
              }
            }
          } else {
            static_assert(false, "unhandled ReadModelEvent alternative");
          }
        },
        ev);
    BroadcastEvent(ev);
  }

  void OnCommandAck(std::uint64_t req_id, bool ok,
                    const std::optional<pike::Error>& error) {
    if (!*alive) {
      return;
    }
    bool had_optimistic = false;
    for (auto it = pending_optimistic.begin();
         it != pending_optimistic.end();) {
      if (it->req_id != req_id) {
        ++it;
        continue;
      }
      had_optimistic = true;
      if (ok && !it->patch_applied) {
        // Server acknowledged before its ReadModelPatch drained (e.g.
        // DaemonServer's 0ms pump). Advance the authoritative baseline now and
        // track that one delayed patch is still expected for this Ack.
        if (it->field == OptimisticField::kModel) {
          authoritative_model = it->value;
          ++unpatched_model_acks;
        } else if (it->field == OptimisticField::kThinking) {
          authoritative_thinking = it->value;
          ++unpatched_thinking_acks;
        }
      }
      it = pending_optimistic.erase(it);
    }
    if (had_optimistic) {
      ReconcileOptimisticFields();
    }
    if (!ok) {
      const pike::Error err = error.value_or(pike::MakeError(
          pike::ErrorCode::kInvalidArgument, "remote command failed"));
      base.last_error_code = std::string{pike::ErrorCodeName(err.code)};
      base.last_error_message = err.message;
      BroadcastError(err, /*disconnected=*/false);
    }
  }

  void OnTransportError(const pike::Error& err, bool disconnected) {
    if (!*alive) {
      return;
    }
    if (disconnected) {
      const bool had_pending = !pending_optimistic.empty();
      ResetOptimisticState();
      if (had_pending) {
        ReconcileOptimisticFields();
      }
    }
    base.last_error_code = std::string{pike::ErrorCodeName(err.code)};
    base.last_error_message = err.message;
    BroadcastError(err, disconnected);
  }

  void BroadcastCatalogUpdated() {
    const std::vector<CatalogSubscriber> copy = catalog_subscribers;
    for (const CatalogSubscriber& sub : copy) {
      if (sub.cb) {
        sub.cb();
      }
    }
  }

  void OnModelsUpdated(std::vector<pike::ai::ModelInfo> updated) {
    if (!*alive) {
      return;
    }
    if (auto synced = transport->SyncedScopedModels(); synced.has_value()) {
      models.ApplyCatalog(std::move(updated), std::span<const std::string>{},
                          /*filter_chat_only=*/false);
      models.ReplaceScopedModels(std::move(*synced));
    } else {
      models.ApplyCatalog(std::move(updated),
                          base.resources.settings.enabled_models,
                          /*filter_chat_only=*/false);
    }
    BroadcastCatalogUpdated();
  }

  void OnProvidersReloaded(
      std::vector<pike::ai::ModelInfo> updated_models,
      std::vector<pike::ai::ProviderStatus> updated_statuses) {
    if (!*alive) {
      return;
    }
    provider_statuses = std::move(updated_statuses);
    OnModelsUpdated(std::move(updated_models));
  }

  pike::Result<void> SubmitCommand(
      const pike::session::SessionCommand& command) {
    PIKE_ASSIGN_OR_RETURN(const std::uint64_t req_id,
                          transport->Submit(command));
    if (transport->IsRemote() && req_id != 0) {
      if (const auto* sw = std::get_if<pike::session::SwitchModel>(&command)) {
        pending_optimistic.push_back(PendingOptimistic{
            .req_id = req_id,
            .field = OptimisticField::kModel,
            .value = sw->model,
        });
        base.model = sw->model;
      } else if (const auto* th =
                     std::get_if<pike::session::SetThinkingLevel>(&command)) {
        std::string level_name{pike::ai::ThinkingLevelName(th->level)};
        pending_optimistic.push_back(PendingOptimistic{
            .req_id = req_id,
            .field = OptimisticField::kThinking,
            .value = level_name,
        });
        base.thinking_level = std::move(level_name);
      }
    }
    return pike::Ok();
  }
};

SessionChannel::SessionChannel(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

SessionChannel::~SessionChannel() = default;

std::unique_ptr<SessionChannel> SessionChannel::Create(
    std::unique_ptr<SessionTransport> transport) {
  auto impl = std::make_unique<Impl>(std::move(transport));
  SessionTransport::InitialState init = impl->transport->LoadInitialState();
  impl->base = std::move(init.snapshot);
  impl->authoritative_model = impl->base.model;
  impl->authoritative_thinking = impl->base.thinking_level;
  impl->active_model_fallback = std::move(init.active_model_fallback);
  impl->provider_fallback = std::move(init.provider_fallback);
  impl->workspace_root_fallback = std::move(init.workspace_root_fallback);
  impl->session_dir_fallback = std::move(init.session_dir_fallback);
  impl->provider_statuses = std::move(init.provider_statuses);
  impl->models.SetInitialState(
      std::move(init.available_models), std::move(init.model_ids),
      std::move(init.scoped_models), /*user_overrode=*/false,
      init.prefer_unqualified_model_id);
  if (impl->transport->IsRemote() && impl->models.ScopedModels().empty() &&
      !impl->base.resources.settings.enabled_models.empty() &&
      !impl->models.AvailableModels().empty()) {
    auto copy = impl->models.AvailableModels();
    impl->models.ApplyCatalog(std::move(copy),
                              impl->base.resources.settings.enabled_models,
                              /*filter_chat_only=*/false);
  }

  Impl* raw = impl.get();
  const std::shared_ptr<bool> alive_ref = impl->alive;
  impl->transport->Start(SessionTransport::EventSink{
      .on_event =
          [raw, alive_ref](const pike::session::ReadModelEvent& ev) {
            if (*alive_ref) {
              raw->OnEvent(ev);
            }
          },
      .on_command_ack =
          [raw, alive_ref](std::uint64_t req_id, bool ok,
                           const std::optional<pike::Error>& error) {
            if (*alive_ref) {
              raw->OnCommandAck(req_id, ok, error);
            }
          },
      .on_error =
          [raw, alive_ref](const pike::Error& err, bool disconnected) {
            if (*alive_ref) {
              raw->OnTransportError(err, disconnected);
            }
          },
      .on_models_updated =
          [raw, alive_ref](std::vector<pike::ai::ModelInfo> models) {
            if (*alive_ref) {
              raw->OnModelsUpdated(std::move(models));
            }
          },
      .on_providers_reloaded =
          [raw, alive_ref](std::vector<pike::ai::ModelInfo> models,
                           std::vector<pike::ai::ProviderStatus> statuses) {
            if (*alive_ref) {
              raw->OnProvidersReloaded(std::move(models), std::move(statuses));
            }
          },
  });

  return std::unique_ptr<SessionChannel>{new SessionChannel(std::move(impl))};
}

pike::EventLoop& SessionChannel::Loop() noexcept {
  return impl_->transport->Loop();
}

bool SessionChannel::IsRemote() const noexcept {
  return impl_->transport->IsRemote();
}

bool SessionChannel::IsConnected() const noexcept {
  return impl_->transport->IsConnected();
}

const pike::session::ReadModelBase& SessionChannel::Snapshot() const {
  return impl_->base;
}

pike::Result<void> SessionChannel::Submit(
    const pike::session::SessionCommand& command) {
  return impl_->SubmitCommand(command);
}

ChannelSubscription SessionChannel::Subscribe(EventCallback callback) {
  const std::uint64_t id = impl_->next_sub_id++;
  impl_->subscribers.push_back(
      Impl::Subscriber{.id = id, .cb = std::move(callback)});
  Impl* raw = impl_.get();
  const std::shared_ptr<bool> alive_ref = impl_->alive;
  return ChannelSubscription{[raw, alive_ref, id]() {
    if (!*alive_ref) {
      return;
    }
    raw->subscribers.erase(
        std::remove_if(raw->subscribers.begin(), raw->subscribers.end(),
                       [id](const Impl::Subscriber& s) { return s.id == id; }),
        raw->subscribers.end());
  }};
}

ChannelSubscription SessionChannel::SubscribeErrors(ErrorCallback callback) {
  const std::uint64_t id = impl_->next_sub_id++;
  impl_->error_subscribers.push_back(
      Impl::ErrorSubscriber{.id = id, .cb = std::move(callback)});
  Impl* raw = impl_.get();
  const std::shared_ptr<bool> alive_ref = impl_->alive;
  return ChannelSubscription{[raw, alive_ref, id]() {
    if (!*alive_ref) {
      return;
    }
    raw->error_subscribers.erase(
        std::remove_if(
            raw->error_subscribers.begin(), raw->error_subscribers.end(),
            [id](const Impl::ErrorSubscriber& s) { return s.id == id; }),
        raw->error_subscribers.end());
  }};
}

ChannelSubscription SessionChannel::SubscribeCatalogUpdated(
    CatalogUpdatedCallback callback) {
  const std::uint64_t id = impl_->next_sub_id++;
  impl_->catalog_subscribers.push_back(
      Impl::CatalogSubscriber{.id = id, .cb = std::move(callback)});
  Impl* raw = impl_.get();
  const std::shared_ptr<bool> alive_ref = impl_->alive;
  return ChannelSubscription{[raw, alive_ref, id]() {
    if (!*alive_ref) {
      return;
    }
    raw->catalog_subscribers.erase(
        std::remove_if(
            raw->catalog_subscribers.begin(), raw->catalog_subscribers.end(),
            [id](const Impl::CatalogSubscriber& s) { return s.id == id; }),
        raw->catalog_subscribers.end());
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
  impl_->transport->OnScopedModelsChanged(impl_->models.ScopedModels());
}

std::optional<pike::ai::ModelInfo> SessionChannel::CurrentModelInfo() const {
  if (auto info = impl_->transport->ResolveCurrentModelInfo();
      info.has_value()) {
    return info;
  }
  return impl_->models.FindModelInfo(ActiveModel());
}

std::vector<pike::ai::ThinkingLevel> SessionChannel::AvailableThinkingLevels()
    const {
  return impl_->models.AvailableThinkingLevels(
      ActiveModel(), impl_->transport->ResolveCurrentModelInfo());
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
  const auto next = impl_->models.PlanThinkingCycle(
      ActiveModel(), impl_->base.thinking_level,
      impl_->transport->ResolveCurrentModelInfo());
  if (!next.has_value()) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  PIKE_TRY(impl_->SubmitCommand(pike::session::SessionCommand{
      pike::session::SetThinkingLevel{.level = *next}}));
  return next;
}

pike::AsyncOp SessionChannel::RefreshModels(ModelRefreshCallback on_complete) {
  Impl* raw = impl_.get();
  const std::shared_ptr<bool> alive_ref = impl_->alive;
  return impl_->transport->RefreshModels(
      [raw, alive_ref, cb = std::move(on_complete)](
          pike::Result<std::vector<pike::ai::ModelInfo>> res) mutable {
        if (!res.has_value()) {
          if (cb) {
            cb(std::unexpected(std::move(res.error())));
          }
          return;
        }
        std::size_t count = res->size();
        if (*alive_ref) {
          raw->OnModelsUpdated(std::move(*res));
          count = raw->models.AvailableModels().size();
        }
        if (cb) {
          cb(count);
        }
      });
}

pike::AsyncOp SessionChannel::ReloadProviders(
    ProviderReloadCallback on_complete, bool refresh_catalog) {
  Impl* raw = impl_.get();
  const std::shared_ptr<bool> alive_ref = impl_->alive;
  return impl_->transport->ReloadProviders(
      refresh_catalog, [raw, alive_ref, cb = std::move(on_complete)](
                           pike::Result<ProviderReloadResult> res) mutable {
        if (!res.has_value()) {
          if (cb) {
            cb(std::unexpected(std::move(res.error())));
          }
          return;
        }
        if (*alive_ref) {
          raw->OnProvidersReloaded(res->available_models,
                                   res->provider_statuses);
        }
        if (cb) {
          cb(std::move(*res));
        }
      });
}

std::string_view SessionChannel::ActiveModel() const noexcept {
  if (!impl_->transport->IsRemote() && impl_->base.model == "mock" &&
      impl_->models.AvailableModels().empty()) {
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
  return impl_->transport->ActiveToolNames();
}

const std::vector<std::string>& SessionChannel::StartupDiagnostics()
    const noexcept {
  return impl_->transport->StartupDiagnostics();
}

bool SessionChannel::McpStartupPending() const noexcept {
  return impl_->transport->McpStartupPending();
}

void SessionChannel::Disconnect() {
  const bool had_pending = !impl_->pending_optimistic.empty();
  impl_->ResetOptimisticState();
  if (had_pending) {
    impl_->ReconcileOptimisticFields();
  }
  impl_->transport->Disconnect();
}

}  // namespace pike::frontend
