#include "TuiController.hpp"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {
namespace {

std::string FormatProbeSummary(const pike::frontend::ProviderProbeResult& r) {
  std::string out = "HTTP " + std::to_string(r.http_status) + " · " +
                    std::to_string(r.model_count) +
                    (r.model_count == 1 ? " model" : " models") + " (" +
                    std::to_string(r.latency_ms) + "ms)";
  return out;
}

std::string ExtractProbeFailure(
    const pike::Result<pike::frontend::ProviderProbeResult>& res) {
  if (!res.has_value()) {
    return res.error().message.empty()
               ? std::string{pike::ErrorCodeName(res.error().code)}
               : res.error().message;
  }
  if (!res->error_message.empty()) {
    return res->error_message;
  }
  if (res->http_status > 0) {
    return "HTTP " + std::to_string(res->http_status);
  }
  return "unreachable";
}

}  // namespace

pike::frontend::ProviderManagerPaths
TuiController::ProviderManagerPathsForSession() const {
  return pike::frontend::ProviderManagerPaths{
      .cwd = !base_.cwd.empty() ? base_.cwd
                                : std::string{channel_.WorkspaceRoot()},
      .config_dir = base_.resources.config_dir,
  };
}

pike::HttpClient& TuiController::EnsureProviderHttp() {
  if (!provider_http_.has_value()) {
    provider_http_.emplace(pike::HttpClient::CreateUntraced(channel_.Loop()));
  }
  return *provider_http_;
}

void TuiController::CancelPendingProviderOps() noexcept {
  ++provider_op_generation_;
  active_provider_probe_op_.Cancel();
  active_provider_probe_op_ = {};
  active_provider_reload_op_.Cancel();
  active_provider_reload_op_ = {};
}

std::vector<ProviderOverlayEntry> TuiController::BuildProviderOverlayEntries(
    std::string* warning_out) const {
  const pike::frontend::ProviderManager mgr{ProviderManagerPathsForSession()};
  std::vector<pike::ai::ProviderStatus> statuses = channel_.ProviderStatuses();
  if (statuses.empty()) {
    if (auto report = mgr.ListProviders(); report.has_value()) {
      statuses = std::move(report->providers);
      if (warning_out != nullptr && !report->warnings.empty()) {
        *warning_out = report->warnings.front();
      }
    } else if (warning_out != nullptr) {
      *warning_out = report.error().message;
    }
  }

  std::vector<ProviderOverlayEntry> ready_entries;
  std::vector<ProviderOverlayEntry> inactive_entries;
  for (pike::ai::ProviderStatus& st : statuses) {
    ProviderOverlayEntry entry{};
    entry.has_stored_key = st.has_stored_key;
    if (const auto err_it = provider_unreachable_reasons_.find(st.name);
        err_it != provider_unreachable_reasons_.end()) {
      entry.unreachable = true;
      entry.probe_note = err_it->second;
    } else if (const auto note_it = provider_probe_notes_.find(st.name);
               note_it != provider_probe_notes_.end()) {
      entry.probe_note = note_it->second;
    }
    entry.status = std::move(st);
    if (entry.status.ready) {
      ready_entries.push_back(std::move(entry));
    } else {
      inactive_entries.push_back(std::move(entry));
    }
  }

  auto by_name = [](const ProviderOverlayEntry& a,
                    const ProviderOverlayEntry& b) {
    return a.status.name < b.status.name;
  };
  std::sort(ready_entries.begin(), ready_entries.end(), by_name);
  std::sort(inactive_entries.begin(), inactive_entries.end(), by_name);

  std::vector<ProviderOverlayEntry> out;
  out.reserve(ready_entries.size() + inactive_entries.size() + 1);
  for (ProviderOverlayEntry& e : ready_entries) {
    out.push_back(std::move(e));
  }
  for (ProviderOverlayEntry& e : inactive_entries) {
    out.push_back(std::move(e));
  }
  out.push_back(ProviderOverlayEntry{.is_add_custom = true});
  return out;
}

void TuiController::OpenProviderOverlay() {
  std::string warning;
  std::vector<ProviderOverlayEntry> entries =
      BuildProviderOverlayEntries(&warning);
  const bool has_warning = !warning.empty();
  overlays_.OpenProviderOverlay(std::move(entries), std::move(warning),
                                /*status_is_error=*/has_warning,
                                /*status_is_success=*/false);
  Render();
}

void TuiController::SwitchRemoteToFirstAvailableModelIfIdle() {
  if (!channel_.IsRemote() || !base_.model.empty() ||
      channel_.AvailableModels().empty() ||
      base_.status != pike::session::SessionStatus::kIdle) {
    return;
  }
  const auto& scoped = channel_.ScopedModels();
  const pike::ai::ModelInfo& first = !scoped.empty()
                                         ? scoped.front().model
                                         : channel_.AvailableModels().front();
  const std::string key =
      first.provider.empty() ? first.id : (first.provider + "/" + first.id);
  (void)channel_.SwitchModel(key);
}

void TuiController::ReloadProvidersAsync(bool refresh_catalog,
                                         std::string status_banner,
                                         bool is_error, bool is_success) {
  active_provider_reload_op_.Cancel();
  active_provider_reload_op_ = {};
  const std::uint64_t gen = ++provider_op_generation_;
  auto in_sync = std::make_shared<bool>(true);
  const auto weak = lifetime_.Weak();

  active_provider_reload_op_ = channel_.ReloadProviders(
      [weak, gen, in_sync, banner = std::move(status_banner), is_error,
       is_success](
          pike::Result<pike::frontend::SessionChannel::ProviderReloadResult>
              res) mutable {
        TuiController* self = weak.Get();
        if (self == nullptr || gen != self->provider_op_generation_) {
          return;
        }
        if (!*in_sync) {
          self->active_provider_reload_op_ = {};
        }
        std::string final_banner = std::move(banner);
        bool final_error = is_error;
        bool final_success = is_success;
        if (!res.has_value()) {
          final_banner = "Reload failed: " + res.error().message;
          final_error = true;
          final_success = false;
        }
        self->status_message_ = final_banner;
        self->RefreshStartupHeader();
        self->SwitchRemoteToFirstAvailableModelIfIdle();
        if (self->overlays_.Kind() == OverlayKind::kProvider) {
          self->overlays_.RefreshProviderOverlay(
              self->BuildProviderOverlayEntries(), std::move(final_banner),
              final_error, final_success,
              /*return_to_list=*/true);
        }
        self->Render();
      },
      refresh_catalog);
  *in_sync = false;
}

void TuiController::OnCatalogUpdated() {
  if (!lifetime_.Alive() || exit_requested_) {
    return;
  }
  RefreshStartupHeader();
  if (!HasZeroReadyProviders() &&
      status_message_.starts_with("No providers configured")) {
    status_message_.clear();
  }
  SwitchRemoteToFirstAvailableModelIfIdle();
  if (overlays_.Kind() == OverlayKind::kModel) {
    std::vector<pike::ai::ModelInfo> scoped;
    for (const auto& sm : channel_.ScopedModels()) {
      scoped.push_back(sm.model);
    }
    overlays_.RefreshModelOverlay(BuildAvailableModelsList(), std::move(scoped),
                                  "", true, "");
  } else if (overlays_.Kind() == OverlayKind::kScopedModels) {
    overlays_.RefreshScopedModelsOverlay(BuildAvailableModelsList(), "", true,
                                         false);
  } else if (overlays_.Kind() == OverlayKind::kProvider &&
             overlays_.ProviderMode() == ProviderOverlayMode::kList) {
    std::string warning;
    overlays_.RefreshProviderOverlay(BuildProviderOverlayEntries(&warning),
                                     std::move(warning),
                                     /*status_is_error=*/false,
                                     /*status_is_success=*/false,
                                     /*return_to_list=*/false);
  }
  Render();
}

void TuiController::OnProviderLogin(const std::string& name,
                                    const std::string& api_key) {
  const pike::frontend::ProviderManager mgr{ProviderManagerPathsForSession()};
  const pike::Status saved = mgr.LoginProvider(name, api_key);
  if (!saved.has_value()) {
    status_message_ = ResultMessage(saved.error());
    overlays_.SetProviderError(saved.error().message,
                               ProviderOverlayMode::kActions);
    Render();
    return;
  }

  active_provider_probe_op_.Cancel();
  active_provider_probe_op_ = {};
  const std::uint64_t gen = ++provider_op_generation_;
  overlays_.SetProviderProbing("Saved key for " + name +
                               "; probing /models...");
  Render();

  auto in_sync = std::make_shared<bool>(true);
  const auto weak = lifetime_.Weak();
  active_provider_probe_op_ = mgr.StartTestProvider(
      EnsureProviderHttp(), name,
      [weak, gen, in_sync,
       name](pike::Result<pike::frontend::ProviderProbeResult> res) {
        TuiController* self = weak.Get();
        if (self == nullptr || gen != self->provider_op_generation_) {
          return;
        }
        if (!*in_sync) {
          self->active_provider_probe_op_ = {};
        }
        if (res.has_value() && res->ok) {
          self->provider_unreachable_reasons_.erase(name);
          self->provider_probe_notes_[name] = FormatProbeSummary(*res);
          self->ReloadProvidersAsync(
              /*refresh_catalog=*/true,
              "Saved key for " + name + " · " + FormatProbeSummary(*res),
              /*is_error=*/false, /*is_success=*/true);
        } else {
          const std::string err = ExtractProbeFailure(res);
          self->provider_unreachable_reasons_[name] = err;
          self->ReloadProvidersAsync(
              /*refresh_catalog=*/false,
              "Saved key for " + name + ", but /models probe failed: " + err,
              /*is_error=*/true, /*is_success=*/false);
        }
      });
  *in_sync = false;
}

void TuiController::OnProviderLogout(const std::string& name) {
  const pike::frontend::ProviderManager mgr{ProviderManagerPathsForSession()};
  const auto removed = mgr.LogoutProvider(name);
  if (!removed.has_value()) {
    status_message_ = ResultMessage(removed.error());
    overlays_.SetProviderError(removed.error().message,
                               ProviderOverlayMode::kActions);
    Render();
    return;
  }
  provider_unreachable_reasons_.erase(name);
  provider_probe_notes_.erase(name);
  const std::string msg = *removed ? ("Removed stored API key for " + name)
                                   : ("No stored API key found for " + name);
  ReloadProvidersAsync(/*refresh_catalog=*/false, msg, /*is_error=*/false,
                       /*is_success=*/true);
}

void TuiController::OnProviderRemove(const std::string& name) {
  const pike::frontend::ProviderManager mgr{ProviderManagerPathsForSession()};
  const auto removed = mgr.RemoveProvider(name);
  if (!removed.has_value()) {
    status_message_ = ResultMessage(removed.error());
    overlays_.SetProviderError(removed.error().message,
                               ProviderOverlayMode::kActions);
    Render();
    return;
  }
  provider_unreachable_reasons_.erase(name);
  provider_probe_notes_.erase(name);
  const std::string msg = removed->is_preset
                              ? ("Reset custom override for preset " + name)
                              : ("Removed provider " + name);
  ReloadProvidersAsync(/*refresh_catalog=*/false, msg, /*is_error=*/false,
                       /*is_success=*/true);
}

void TuiController::OnProviderTest(const std::string& name) {
  const pike::frontend::ProviderManager mgr{ProviderManagerPathsForSession()};
  active_provider_probe_op_.Cancel();
  active_provider_probe_op_ = {};
  const std::uint64_t gen = ++provider_op_generation_;
  overlays_.SetProviderProbing("Testing " + name + " /models...");
  Render();

  auto in_sync = std::make_shared<bool>(true);
  const auto weak = lifetime_.Weak();
  active_provider_probe_op_ = mgr.StartTestProvider(
      EnsureProviderHttp(), name,
      [weak, gen, in_sync,
       name](pike::Result<pike::frontend::ProviderProbeResult> res) {
        TuiController* self = weak.Get();
        if (self == nullptr || gen != self->provider_op_generation_) {
          return;
        }
        if (!*in_sync) {
          self->active_provider_probe_op_ = {};
        }
        if (res.has_value() && res->ok) {
          self->provider_unreachable_reasons_.erase(name);
          self->provider_probe_notes_[name] = FormatProbeSummary(*res);
          self->ReloadProvidersAsync(
              /*refresh_catalog=*/true,
              "Tested " + name + " · " + FormatProbeSummary(*res),
              /*is_error=*/false, /*is_success=*/true);
        } else {
          const std::string err = ExtractProbeFailure(res);
          self->provider_unreachable_reasons_[name] = err;
          self->status_message_ = name + " unreachable: " + err;
          if (self->overlays_.Kind() == OverlayKind::kProvider) {
            self->overlays_.RefreshProviderOverlay(
                self->BuildProviderOverlayEntries(),
                name + " unreachable: " + err,
                /*status_is_error=*/true,
                /*status_is_success=*/false,
                /*return_to_list=*/true);
          }
          self->Render();
        }
      });
  *in_sync = false;
}

void TuiController::OnProviderAdd(const ProviderAddDraft& draft) {
  const pike::frontend::ProviderManager mgr{ProviderManagerPathsForSession()};
  active_provider_probe_op_.Cancel();
  active_provider_probe_op_ = {};
  const std::uint64_t gen = ++provider_op_generation_;

  if (draft.auth_mode == pike::frontend::ProviderAuthMode::kEnvVar) {
    const char* env_val = !draft.api_key_env.empty()
                              ? std::getenv(draft.api_key_env.c_str())
                              : nullptr;
    if (env_val == nullptr || env_val[0] == '\0') {
      const pike::frontend::AddProviderRequest add_req{
          .name = draft.name,
          .base_url = draft.base_url,
          .protocol = draft.protocol,
          .auth_mode = draft.auth_mode,
          .api_key = draft.api_key,
          .api_key_env = draft.api_key_env,
          .allow_insecure_http = draft.allow_insecure_http,
      };
      const auto saved = mgr.AddProvider(add_req);
      if (!saved.has_value()) {
        status_message_ = ResultMessage(saved.error());
        overlays_.SetProviderError(saved.error().message,
                                   ProviderOverlayMode::kList);
        Render();
        return;
      }
      provider_unreachable_reasons_.erase(draft.name);
      provider_probe_notes_.erase(draft.name);
      ReloadProvidersAsync(
          /*refresh_catalog=*/false,
          "Saved '" + draft.name + "'; export " + draft.api_key_env +
              " to activate",
          /*is_error=*/false, /*is_success=*/true);
      return;
    }
  }

  overlays_.SetProviderProbing("Probing " + draft.name + " /models...");
  Render();

  pike::frontend::ProviderProbeRequest probe_req{
      .name = draft.name,
      .protocol = draft.protocol,
      .base_url = draft.base_url,
      .api_key_env =
          draft.auth_mode == pike::frontend::ProviderAuthMode::kEnvVar
              ? draft.api_key_env
              : std::string{},
      .api_key = draft.auth_mode == pike::frontend::ProviderAuthMode::kStoredKey
                     ? draft.api_key
                     : std::string{},
      .allow_insecure_http = draft.allow_insecure_http,
      .save_cache = true,
  };

  auto in_sync = std::make_shared<bool>(true);
  const auto weak = lifetime_.Weak();
  active_provider_probe_op_ = mgr.StartProbe(
      EnsureProviderHttp(), std::move(probe_req),
      [weak, gen, in_sync,
       draft](pike::Result<pike::frontend::ProviderProbeResult> res) {
        TuiController* self = weak.Get();
        if (self == nullptr || gen != self->provider_op_generation_) {
          return;
        }
        if (!*in_sync) {
          self->active_provider_probe_op_ = {};
        }
        if (!res.has_value() || !res->ok) {
          const std::string err = ExtractProbeFailure(res);
          self->status_message_ = "Probe failed for " + draft.name + ": " + err;
          self->overlays_.SetProviderError("Probe failed: " + err,
                                           ProviderOverlayMode::kAddUrl);
          self->Render();
          return;
        }

        const pike::frontend::ProviderManager save_mgr{
            self->ProviderManagerPathsForSession()};
        pike::frontend::AddProviderRequest add_req{
            .name = draft.name,
            .base_url = draft.base_url,
            .protocol = draft.protocol,
            .auth_mode = draft.auth_mode,
            .api_key = draft.api_key,
            .api_key_env = draft.api_key_env,
            .allow_insecure_http = draft.allow_insecure_http,
        };
        const auto saved = save_mgr.AddProvider(add_req);
        if (!saved.has_value()) {
          self->status_message_ = ResultMessage(saved.error());
          self->overlays_.SetProviderError(saved.error().message,
                                           ProviderOverlayMode::kList);
          self->Render();
          return;
        }
        self->provider_unreachable_reasons_.erase(draft.name);
        self->provider_probe_notes_[draft.name] = FormatProbeSummary(*res);
        self->ReloadProvidersAsync(
            /*refresh_catalog=*/true,
            "Added " + draft.name + " · " + FormatProbeSummary(*res),
            /*is_error=*/false, /*is_success=*/true);
      });
  *in_sync = false;
}

void TuiController::OnProviderReload() {
  overlays_.SetProviderProbing("Reloading providers and catalog...");
  Render();
  ReloadProvidersAsync(/*refresh_catalog=*/true,
                       "Reloaded providers and catalog", /*is_error=*/false,
                       /*is_success=*/true);
}

}  // namespace pike::tui::detail
