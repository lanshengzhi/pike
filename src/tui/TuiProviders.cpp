#include "TuiController.hpp"

#include "pike/support/Task.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {
namespace {

std::string FormatProbeSummary(const pike::ai::ProviderProbeResult& r) {
  std::string out = "HTTP " + std::to_string(r.http_status) + " · " +
                    std::to_string(r.model_count) +
                    (r.model_count == 1 ? " model" : " models") + " (" +
                    std::to_string(r.latency_ms) + "ms)";
  return out;
}

std::string ExtractProbeFailure(
    const pike::Result<pike::ai::ProviderProbeResult>& res) {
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

void TuiController::CancelPendingProviderOps() noexcept {
  active_provider_op_.Cancel();
}

std::vector<ProviderOverlayEntry> TuiController::BuildProviderOverlayEntries()
    const {
  std::vector<pike::ai::ProviderStatus> statuses =
      channel_.Models().Catalog().ProviderStatuses();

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

void TuiController::OpenProviderOverlay(std::string initial_login_provider) {
  overlays_.OpenProviderOverlay(BuildProviderOverlayEntries(),
                                /*status_banner=*/{},
                                /*status_is_error=*/false,
                                /*status_is_success=*/false,
                                std::move(initial_login_provider));
  Render();
}

void TuiController::FinishProviderOverlayUpdate(std::string status_banner,
                                                bool is_error, bool is_success,
                                                bool return_to_list) {
  if (is_error) {
    SetPersistentStatus(status_banner);
  } else {
    SetTransientStatus(status_banner);
  }
  RefreshStartupHeader();
  if (overlays_.Kind() == OverlayKind::kProvider) {
    overlays_.RefreshProviderOverlay(BuildProviderOverlayEntries(),
                                     std::move(status_banner), is_error,
                                     is_success, return_to_list);
  }
  Render();
}

void TuiController::OnCatalogUpdated() {
  if (!lifetime_.Alive() || exit_requested_) {
    return;
  }
  RefreshStartupHeader();
  if (!HasZeroReadyProviders()) {
    ClearStatusIf(StatusKind::kNoReadyProviders);
  }
  if (overlays_.Kind() == OverlayKind::kModel) {
    std::vector<pike::ai::ModelInfo> scoped;
    for (const auto& sm : channel_.Models().Catalog().ScopedModels()) {
      scoped.push_back(sm.model);
    }
    overlays_.RefreshModelOverlay(BuildAvailableModelsList(), std::move(scoped),
                                  "", true, "");
  } else if (overlays_.Kind() == OverlayKind::kScopedModels) {
    overlays_.RefreshScopedModelsOverlay(BuildAvailableModelsList(), "", true,
                                         false);
  } else if (overlays_.Kind() == OverlayKind::kProvider &&
             overlays_.ProviderMode() == ProviderOverlayMode::kList) {
    overlays_.RefreshProviderOverlay(BuildProviderOverlayEntries(),
                                     /*status_banner=*/{},
                                     /*status_is_error=*/false,
                                     /*status_is_success=*/false,
                                     /*return_to_list=*/false);
  }
  Render();
}

void TuiController::OnProviderLogin(const std::string& name,
                                    const std::string& api_key) {
  const auto weak = lifetime_.Weak();
  const auto saved = channel_.Models().Providers().Login(name, api_key);
  if (!weak.Alive()) {
    return;
  }
  if (!saved.has_value()) {
    SetPersistentStatus(ResultMessage(saved.error()));
    overlays_.SetProviderError(saved.error().message,
                               ProviderOverlayMode::kActions);
    Render();
    return;
  }

  const std::uint64_t gen = active_provider_op_.Begin();
  overlays_.SetProviderProbing("Saved key for " + name +
                               "; probing /models...");
  Render();

  auto task = channel_.Models().Providers().Probe(
      pike::ai::SavedProviderTarget{.name = name},
      pike::ai::ProbeOptions{.save_cache = true},
      active_provider_op_.cancel.Token());
  active_provider_op_.AttachOp(
      gen,
      pike::StartTask(
          channel_.Loop(), std::move(task),
          [weak, gen, name](pike::Result<pike::ai::ProviderProbeResult> res) {
            TuiController* self = weak.Get();
            if (self == nullptr || !self->active_provider_op_.IsCurrent(gen)) {
              return;
            }
            self->active_provider_op_.Clear(gen);
            if (res.has_value() && res->ok) {
              self->provider_unreachable_reasons_.erase(name);
              self->provider_probe_notes_[name] = FormatProbeSummary(*res);
              self->FinishProviderOverlayUpdate(
                  "Saved key for " + name + " · " + FormatProbeSummary(*res),
                  /*is_error=*/false, /*is_success=*/true);
            } else {
              const std::string err = ExtractProbeFailure(res);
              self->provider_unreachable_reasons_[name] = err;
              self->FinishProviderOverlayUpdate(
                  "Saved key for " + name +
                      ", but /models probe failed: " + err,
                  /*is_error=*/true, /*is_success=*/false);
            }
          }));
}

void TuiController::OnProviderLogout(const std::string& name) {
  const auto weak = lifetime_.Weak();
  const auto removed = channel_.Models().Providers().Logout(name);
  if (!weak.Alive()) {
    return;
  }
  if (!removed.has_value()) {
    SetPersistentStatus(ResultMessage(removed.error()));
    overlays_.SetProviderError(removed.error().message,
                               ProviderOverlayMode::kActions);
    Render();
    return;
  }
  provider_unreachable_reasons_.erase(name);
  provider_probe_notes_.erase(name);
  const std::string msg = *removed ? ("Removed stored API key for " + name)
                                   : ("No stored API key found for " + name);
  FinishProviderOverlayUpdate(msg, /*is_error=*/false, /*is_success=*/true);
}

void TuiController::OnProviderRemove(const std::string& name) {
  const auto weak = lifetime_.Weak();
  const auto removed = channel_.Models().Providers().Remove(name);
  if (!weak.Alive()) {
    return;
  }
  if (!removed.has_value()) {
    SetPersistentStatus(ResultMessage(removed.error()));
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
  FinishProviderOverlayUpdate(msg, /*is_error=*/false, /*is_success=*/true);
}

void TuiController::OnProviderTest(const std::string& name) {
  const std::uint64_t gen = active_provider_op_.Begin();
  overlays_.SetProviderProbing("Testing " + name + " /models...");
  Render();

  const auto weak = lifetime_.Weak();
  auto task = channel_.Models().Providers().Probe(
      pike::ai::SavedProviderTarget{.name = name},
      pike::ai::ProbeOptions{.save_cache = true},
      active_provider_op_.cancel.Token());
  active_provider_op_.AttachOp(
      gen,
      pike::StartTask(
          channel_.Loop(), std::move(task),
          [weak, gen, name](pike::Result<pike::ai::ProviderProbeResult> res) {
            TuiController* self = weak.Get();
            if (self == nullptr || !self->active_provider_op_.IsCurrent(gen)) {
              return;
            }
            self->active_provider_op_.Clear(gen);
            if (res.has_value() && res->ok) {
              self->provider_unreachable_reasons_.erase(name);
              self->provider_probe_notes_[name] = FormatProbeSummary(*res);
              self->FinishProviderOverlayUpdate(
                  "Tested " + name + " · " + FormatProbeSummary(*res),
                  /*is_error=*/false, /*is_success=*/true);
            } else {
              const std::string err = ExtractProbeFailure(res);
              self->provider_unreachable_reasons_[name] = err;
              self->FinishProviderOverlayUpdate(name + " unreachable: " + err,
                                                /*is_error=*/true,
                                                /*is_success=*/false);
            }
          }));
}

void TuiController::OnProviderAdd(const ProviderAddDraft& draft) {
  const std::uint64_t gen = active_provider_op_.Begin();

  if (draft.auth_mode == pike::ai::ProviderAuthMode::kEnvVar) {
    const char* env_val = !draft.api_key_env.empty()
                              ? std::getenv(draft.api_key_env.c_str())
                              : nullptr;
    if (env_val == nullptr || env_val[0] == '\0') {
      const pike::ai::AddProviderRequest add_req{
          .name = draft.name,
          .base_url = draft.base_url,
          .protocol = draft.protocol,
          .auth_mode = draft.auth_mode,
          .api_key = draft.api_key,
          .api_key_env = draft.api_key_env,
          .allow_insecure_http = draft.allow_insecure_http,
      };
      const auto weak = lifetime_.Weak();
      const auto saved = channel_.Models().Providers().Add(add_req);
      if (!weak.Alive()) {
        return;
      }
      active_provider_op_.Clear(gen);
      if (!saved.has_value()) {
        SetPersistentStatus(ResultMessage(saved.error()));
        overlays_.SetProviderError(saved.error().message,
                                   ProviderOverlayMode::kList);
        Render();
        return;
      }
      provider_unreachable_reasons_.erase(draft.name);
      provider_probe_notes_.erase(draft.name);
      FinishProviderOverlayUpdate("Saved '" + draft.name + "'; export " +
                                      draft.api_key_env + " to activate",
                                  /*is_error=*/false, /*is_success=*/true);
      return;
    }
  }

  overlays_.SetProviderProbing("Probing " + draft.name + " /models...");
  Render();

  pike::ai::CandidateProviderTarget target{
      .name = draft.name,
      .protocol = draft.protocol,
      .base_url = draft.base_url,
      .api_key_env = draft.auth_mode == pike::ai::ProviderAuthMode::kEnvVar
                         ? draft.api_key_env
                         : std::string{},
      .api_key = draft.auth_mode == pike::ai::ProviderAuthMode::kStoredKey
                     ? draft.api_key
                     : std::string{},
      .allow_insecure_http = draft.allow_insecure_http,
  };

  const auto weak = lifetime_.Weak();
  auto task = channel_.Models().Providers().Probe(
      std::move(target), pike::ai::ProbeOptions{.save_cache = true},
      active_provider_op_.cancel.Token());
  active_provider_op_.AttachOp(
      gen,
      pike::StartTask(
          channel_.Loop(), std::move(task),
          [weak, gen, draft](pike::Result<pike::ai::ProviderProbeResult> res) {
            TuiController* self = weak.Get();
            if (self == nullptr || !self->active_provider_op_.IsCurrent(gen)) {
              return;
            }
            self->active_provider_op_.Clear(gen);
            if (!res.has_value() || !res->ok) {
              const std::string err = ExtractProbeFailure(res);
              self->SetPersistentStatus("Probe failed for " + draft.name +
                                        ": " + err);
              self->overlays_.SetProviderError("Probe failed: " + err,
                                               ProviderOverlayMode::kAddUrl);
              self->Render();
              return;
            }

            const pike::ai::AddProviderRequest add_req{
                .name = draft.name,
                .base_url = draft.base_url,
                .protocol = draft.protocol,
                .auth_mode = draft.auth_mode,
                .api_key = draft.api_key,
                .api_key_env = draft.api_key_env,
                .allow_insecure_http = draft.allow_insecure_http,
            };
            const auto saved = self->channel_.Models().Providers().Add(add_req);
            self = weak.Get();
            if (self == nullptr) {
              return;
            }
            if (!saved.has_value()) {
              self->SetPersistentStatus(ResultMessage(saved.error()));
              self->overlays_.SetProviderError(saved.error().message,
                                               ProviderOverlayMode::kList);
              self->Render();
              return;
            }
            self->provider_unreachable_reasons_.erase(draft.name);
            self->provider_probe_notes_[draft.name] = FormatProbeSummary(*res);
            self->FinishProviderOverlayUpdate(
                "Added " + draft.name + " · " + FormatProbeSummary(*res),
                /*is_error=*/false, /*is_success=*/true);
          }));
}

void TuiController::OnProviderReload() {
  if (channel_.Models().Inference().IsMock()) {
    FinishProviderOverlayUpdate("Reloaded providers and catalog",
                                /*is_error=*/false, /*is_success=*/true);
    return;
  }
  const std::uint64_t gen = active_provider_op_.Begin();
  overlays_.SetProviderProbing("Reloading providers and catalog...");
  Render();

  const auto weak = lifetime_.Weak();
  auto task = channel_.Models().Providers().Reload(
      pike::ai::ReloadOptions{.refresh_catalog = true, .force_refresh = true},
      active_provider_op_.cancel.Token());
  active_provider_op_.AttachOp(
      gen,
      pike::StartTask(
          channel_.Loop(), std::move(task),
          [weak, gen](pike::Result<pike::ai::ReloadReport> res) {
            TuiController* self = weak.Get();
            if (self == nullptr || !self->active_provider_op_.IsCurrent(gen)) {
              return;
            }
            self->active_provider_op_.Clear(gen);
            if (!res.has_value()) {
              self->FinishProviderOverlayUpdate(
                  "Reload failed: " + res.error().message,
                  /*is_error=*/true, /*is_success=*/false);
              return;
            }
            self->FinishProviderOverlayUpdate("Reloaded providers and catalog",
                                              /*is_error=*/false,
                                              /*is_success=*/true);
          }));
}

}  // namespace pike::tui::detail
