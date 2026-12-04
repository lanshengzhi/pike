#include "pike/ai/ModelRuntime.hpp"

#include "CatalogEngine.hpp"
#include "CatalogParser.hpp"
#include "InternalProviderAdapter.hpp"
#include "ModelRuntimeDisk.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::ai {

CatalogSubscription::~CatalogSubscription() { Reset(); }

CatalogSubscription::CatalogSubscription(CatalogSubscription&& other) noexcept
    : unsubscribe_(std::move(other.unsubscribe_)),
      id_(std::exchange(other.id_, 0)) {}

CatalogSubscription& CatalogSubscription::operator=(
    CatalogSubscription&& other) noexcept {
  if (this != &other) {
    Reset();
    unsubscribe_ = std::move(other.unsubscribe_);
    id_ = std::exchange(other.id_, 0);
  }
  return *this;
}

void CatalogSubscription::Reset() noexcept {
  const std::uint64_t id = std::exchange(id_, 0);
  auto fn = std::move(unsubscribe_);
  unsubscribe_ = {};
  if (fn && id != 0) {
    fn(id);
  }
}

struct ModelRuntime::Impl {
  struct ResolvedRoute {
    std::string provider{};
    std::string bare_model{};
    std::optional<ModelInfo> model_info{};
  };

  struct ActiveStreamRecord {
    std::shared_ptr<detail::InternalProviderAdapter> adapter{};
    pike::OpId op{0};
    pike::OpId timer_id{0};
  };

  // Live mode constructor (`FromConfig`).
  Impl(pike::HttpClient& http_ref, RuntimeConfig cfg)
      : http(&http_ref),
        config(std::move(cfg)),
        catalog(std::in_place, http_ref, BuildCatalogConfig(config)) {
    InitializeLive(/*load_cache=*/true);
  }

  // Disk-backed live mode constructor (`Open`).
  Impl(pike::HttpClient& http_ref, detail::ResolvedDiskDirs dirs,
       OpenOptions open_opts, detail::LoadedDiskState loaded)
      : http(&http_ref),
        disk_backed(true),
        disk_dirs(std::move(dirs)),
        open_options(std::move(open_opts)),
        api_key_override_target(std::move(loaded.api_key_override_target)),
        settings_diagnostics(std::move(loaded.settings_diagnostics)),
        config(std::move(loaded.runtime_config)),
        catalog(std::in_place, http_ref, BuildCatalogConfig(config)) {
    InitializeLive(/*load_cache=*/true);
  }

  // Mock mode constructor (`CreateMock`).
  explicit Impl(MockScript script)
      : is_mock(true),
        mock_adapter(detail::CreateInternalMockAdapter(std::move(script))) {
    if (!mock_adapter->Models().empty()) {
      active_provider = mock_adapter->Models().front().provider;
      active_model = mock_adapter->Models().front().id;
    } else {
      active_provider = "mock";
    }
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    lifetime.Invalidate();
    subscribers.clear();

    auto streams_copy = std::move(in_flight_streams);
    in_flight_streams.clear();
    for (auto& [_, rec] : streams_copy) {
      if (rec.timer_id != 0 && http != nullptr) {
        (void)http->Loop().CancelTimer(rec.timer_id);
      }
      if (rec.adapter != nullptr && rec.op != 0) {
        (void)rec.adapter->Cancel(rec.op);
      }
    }

    auto refreshes_copy = std::move(in_flight_refreshes);
    in_flight_refreshes.clear();
    for (auto& [_, op] : refreshes_copy) {
      op.Cancel();
    }
  }

  static detail::CatalogEngine::Config BuildCatalogConfig(
      const RuntimeConfig& cfg) {
    return detail::CatalogEngine::Config{
        .providers = cfg.providers,
        .stored_api_keys = cfg.stored_api_keys,
        .declared_models = cfg.declared_models,
        .cache_path = cfg.cache_path,
        .cache_ttl = cfg.cache_ttl,
        .clock = cfg.clock,
    };
  }

  void InitializeLive(bool load_cache) {
    if (!catalog.has_value()) {
      return;
    }
    detail::CatalogEngine& cat = *catalog;
    diagnostics = settings_diagnostics;
    for (const auto& [name, route] : config.providers) {
      if (!route.protocol.has_value()) {
        diagnostics.push_back(
            "Invalid protocol '" + route.protocol_name + "' for provider '" +
            name +
            "': expected anthropic_messages, openai_responses, "
            "gemini_generate_content, or openai_chat_completions");
      }
    }

    if (load_cache && !config.cache_path.empty()) {
      last_cache_report = cat.LoadCache();
      if (last_cache_report.corrupted && !last_cache_report.warning.empty()) {
        diagnostics.push_back(last_cache_report.warning);
      }
    }

    default_provider = config.default_provider;
    active_provider.clear();
    active_model.clear();

    if (!config.default_model.empty()) {
      if (const auto r =
              ResolveRouteExplicit(config.default_model, default_provider);
          r.has_value() && (config.default_provider.empty() ||
                            r->provider == config.default_provider)) {
        if (config.default_provider.empty()) {
          default_provider = r->provider;
        }
        active_provider = r->provider;
        active_model = r->bare_model;
      }
    }

    RefreshActiveModelIfEmpty();
    SyncScopedModelsFromCatalog();
  }

  void RefreshActiveModelIfEmpty() {
    if (!active_model.empty() || !catalog.has_value()) {
      return;
    }
    const std::vector<ModelInfo> ready_models = catalog->ReadyModels();
    if (!default_provider.empty()) {
      active_provider = default_provider;
      for (const ModelInfo& m : ready_models) {
        if (m.kind == ModelKind::kChat && m.provider == default_provider) {
          active_model = m.id;
          return;
        }
      }
      return;
    }
    for (const ModelInfo& m : ready_models) {
      if (m.kind == ModelKind::kChat) {
        active_provider = m.provider;
        active_model = m.id;
        return;
      }
    }
    if (!ready_models.empty()) {
      active_provider = ready_models.front().provider;
      active_model = ready_models.front().id;
    }
  }

  pike::Status RequireDiskBacked(std::string_view op_name) const {
    if (disk_backed) {
      return pike::Ok();
    }
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "ModelRuntime::Providers()." + std::string{op_name} +
                          " requires a disk-backed instance created via "
                          "ModelRuntime::Open()");
  }

  pike::Status ReloadFromDisk(bool reload_cache) {
    PIKE_TRY(RequireDiskBacked("Reload"));
    if (!catalog.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "ModelRuntime catalog unavailable");
    }
    CancelBackgroundRefresh();
    PIKE_ASSIGN_OR_RETURN(
        detail::LoadedDiskState loaded,
        detail::LoadDiskRuntimeState(disk_dirs, open_options,
                                     api_key_override_target));
    api_key_override_target = std::move(loaded.api_key_override_target);
    settings_diagnostics = std::move(loaded.settings_diagnostics);
    config = std::move(loaded.runtime_config);
    if (catalog.has_value()) {
      catalog->UpdateConfig(BuildCatalogConfig(config));
    }
    InitializeLive(/*load_cache=*/reload_cache);
    return pike::Ok();
  }

  void CancelInFlightRefresh(std::uint64_t& refresh_key) {
    if (refresh_key == 0) {
      return;
    }
    const std::uint64_t key = std::exchange(refresh_key, 0);
    if (const auto it = in_flight_refreshes.find(key);
        it != in_flight_refreshes.end()) {
      pike::AsyncOp op = std::move(it->second);
      in_flight_refreshes.erase(it);
      op.Cancel();
    }
  }

  bool ApplyRefreshReport(const CatalogRefreshReport& report) {
    bool changed = false;
    for (const ProviderRefreshResult& pr : report.providers) {
      if (pr.outcome == ProviderRefreshOutcome::kUpdated ||
          pr.outcome == ProviderRefreshOutcome::kNotModified) {
        changed = true;
        break;
      }
    }
    if (changed) {
      RefreshActiveModelIfEmpty();
      SyncScopedModelsFromCatalog();
    }
    return changed;
  }

  void CancelBackgroundRefresh() {
    CancelInFlightRefresh(background_refresh_key);
  }

  void StartBackgroundRefresh(std::string_view provider_name) {
    if (!catalog.has_value() || is_mock || config.offline) {
      return;
    }
    CancelBackgroundRefresh();
    if (!catalog.has_value()) {
      return;
    }
    struct BgRefreshState {
      bool completed{false};
      std::uint64_t key{0};
    };
    auto bg_state = std::make_shared<BgRefreshState>();
    const auto weak = lifetime.Weak();
    pike::AsyncOp op = catalog->StartRefreshProvider(
        provider_name,
        [weak, bg_state](pike::Result<CatalogRefreshReport> report) {
          if (bg_state->completed) {
            return;
          }
          bg_state->completed = true;
          auto* owner = weak.Get();
          if (owner == nullptr) {
            return;
          }
          if (bg_state->key != 0) {
            owner->in_flight_refreshes.erase(bg_state->key);
            if (owner->background_refresh_key == bg_state->key) {
              owner->background_refresh_key = 0;
            }
          }
          if (!report.has_value()) {
            return;
          }
          if (owner->ApplyRefreshReport(*report)) {
            owner->BroadcastCatalogUpdated();
          }
        },
        CatalogRefreshOptions{
            .provider = std::string{provider_name},
            .force_refresh = false,
            .save_cache = true,
        });
    if (!bg_state->completed) {
      bg_state->key = next_refresh_key++;
      background_refresh_key = bg_state->key;
      in_flight_refreshes.emplace(bg_state->key, std::move(op));
    }
  }

  [[nodiscard]] std::string ResolveExecProvider(
      const ExecCatalogOptions& options) const {
    if (!catalog.has_value()) {
      return {};
    }
    if (!options.provider.empty() && options.provider != "mock") {
      return options.provider;
    }
    if (!options.model_pattern.empty()) {
      if (std::string from_pattern =
              ExtractProviderPrefix(options.model_pattern);
          !from_pattern.empty()) {
        return from_pattern;
      }
    }
    if (!open_options.model_pattern.empty()) {
      if (std::string from_open =
              ExtractProviderPrefix(open_options.model_pattern);
          !from_open.empty()) {
        return from_open;
      }
    }
    if (!config.default_provider.empty()) {
      return config.default_provider;
    }
    if (!config.default_model.empty()) {
      if (std::string from_default =
              ExtractProviderPrefix(config.default_model);
          !from_default.empty()) {
        return from_default;
      }
    }
    std::string sole_uncached;
    std::size_t uncached_count = 0;
    const std::vector<ProviderStatus> statuses = ProviderStatuses();
    for (const ProviderStatus& st : statuses) {
      if (st.ready && !catalog->HasProviderCache(st.name)) {
        sole_uncached = st.name;
        ++uncached_count;
      }
    }
    if (uncached_count == 1) {
      return sole_uncached;
    }
    if (!active_provider.empty()) {
      return active_provider;
    }
    for (const ProviderStatus& st : statuses) {
      if (st.ready) {
        return st.name;
      }
    }
    return {};
  }

  void SyncScopedModelsFromCatalog() {
    const std::vector<ModelInfo> avail = AvailableModels();
    if (!user_overrode_scoped_models) {
      if (!config.enabled_models.empty() && !avail.empty()) {
        scoped_models =
            ResolveModelScope(config.enabled_models, avail).scoped_models;
      } else if (config.enabled_models.empty()) {
        scoped_models.clear();
      }
      return;
    }
    if (avail.empty()) {
      return;
    }
    for (ScopedModel& sm : scoped_models) {
      for (const ModelInfo& m : avail) {
        if (MatchesModelInfo(m, sm.model)) {
          sm.model = m;
          break;
        }
      }
    }
  }

  void BroadcastCatalogUpdated() {
    if (subscribers.empty()) {
      return;
    }
    std::vector<std::pair<std::uint64_t, std::function<void()>>> snapshot;
    snapshot.reserve(subscribers.size());
    for (const auto& [id, cb] : subscribers) {
      snapshot.emplace_back(id, cb);
    }
    const auto weak = lifetime.Weak();
    for (auto& [id, cb] : snapshot) {
      auto* self = weak.Get();
      if (self == nullptr) {
        return;
      }
      if (!self->subscribers.contains(id)) {
        continue;
      }
      if (cb) {
        cb();
      }
    }
  }

  [[nodiscard]] static bool MatchesModelInfo(const ModelInfo& candidate,
                                             const ModelInfo& target) noexcept {
    return candidate.id == target.id &&
           (target.provider.empty() || candidate.provider.empty() ||
            candidate.provider == target.provider);
  }

  [[nodiscard]] static bool MatchesModelKey(const ModelInfo& model,
                                            std::string_view key) {
    return model.id == key || (!model.provider.empty() &&
                               (model.provider + "/" + model.id) == key);
  }

  [[nodiscard]] std::string FormatModelKey(const ModelInfo& model) const {
    if (is_mock || model.provider.empty()) {
      return model.id;
    }
    return model.provider + "/" + model.id;
  }

  [[nodiscard]] std::vector<ModelInfo> AvailableModels() const {
    if (is_mock) {
      return mock_adapter != nullptr ? mock_adapter->Models()
                                     : std::vector<ModelInfo>{};
    }
    return catalog.has_value() ? catalog->ReadyModels()
                               : std::vector<ModelInfo>{};
  }

  [[nodiscard]] std::vector<ProviderStatus> ProviderStatuses() const {
    if (is_mock) {
      return {};
    }
    return catalog.has_value() ? catalog->ProviderStatuses()
                               : std::vector<ProviderStatus>{};
  }

  [[nodiscard]] std::optional<ProviderStatus> FindProvider(
      std::string_view name) const {
    if (is_mock || !catalog.has_value()) {
      return std::nullopt;
    }
    return catalog->FindProviderStatus(name);
  }

  [[nodiscard]] bool HasKnownProvider(std::string_view provider_name) const {
    return catalog.has_value() &&
           catalog->EffectiveRoute(provider_name).has_value();
  }

  [[nodiscard]] bool IsProviderReadyOrConfigured(
      std::string_view provider_name) const {
    if (config.providers.contains(std::string{provider_name})) {
      return true;
    }
    if (const auto st = FindProvider(provider_name); st.has_value()) {
      return st->ready;
    }
    return false;
  }

  [[nodiscard]] std::vector<std::string> KnownProviderNames() const {
    std::vector<std::string> names;
    for (const ProviderPreset& preset : ProviderPresets()) {
      names.emplace_back(preset.name);
    }
    for (const auto& [name, _] : config.providers) {
      if (FindProviderPreset(name) == nullptr) {
        names.push_back(name);
      }
    }
    return names;
  }

  [[nodiscard]] pike::Result<ResolvedRoute> ResolveRoute(
      std::string_view spec) const {
    if (spec.empty()) {
      if (!active_provider.empty() && !active_model.empty()) {
        const std::string fallback = active_provider + "/" + active_model;
        return ResolveRouteExplicit(fallback, active_provider);
      }
      if (!active_model.empty()) {
        return ResolveRouteExplicit(active_model, active_provider);
      }
      if (!active_provider.empty() && catalog.has_value()) {
        if (const auto route = catalog->EffectiveRoute(active_provider);
            route.has_value()) {
          if (!route->protocol.has_value()) {
            const ProviderAuthResolution auth =
                ResolveProviderAuth(active_provider, *route);
            return pike::Fail(pike::ErrorCode::kInvalidArgument,
                              auth.missing_hint);
          }
          const ProviderAuthResolution auth =
              ResolveProviderAuth(active_provider, *route);
          if (!auth.IsReady()) {
            return pike::Fail(pike::ErrorCode::kAuthError, auth.missing_hint);
          }
        }
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "No active model selected for provider '" +
                              active_provider + "': pass --model " +
                              active_provider +
                              "/<model> or declare models in config.json");
      }
      return pike::Fail(
          pike::ErrorCode::kAuthError,
          "No configured LLM providers are ready. Run 'pike provider add' or "
          "'pike provider login <provider>' to configure a provider.");
    }
    return ResolveRouteExplicit(spec, default_provider);
  }

  [[nodiscard]] pike::Result<ResolvedRoute> ResolveRouteExplicit(
      std::string_view effective, std::string_view preferred_provider) const {
    if (!catalog.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "ModelRuntime catalog unavailable");
    }
    const detail::CatalogEngine& cat = *catalog;
    if (effective.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "ModelRuntime requires a non-empty model id");
    }

    // 1. Explicit `<provider>/<model>` prefix (longest provider name wins).
    const std::string lower_spec = pike::ToLowerAscii(effective);
    std::string matched_provider;
    std::string remainder;
    for (const std::string& prov_name : KnownProviderNames()) {
      const std::string prefix = pike::ToLowerAscii(prov_name) + "/";
      if (lower_spec.starts_with(prefix) &&
          prov_name.size() >= matched_provider.size()) {
        const std::string_view rest = effective.substr(prefix.size());
        if (!rest.empty()) {
          matched_provider = prov_name;
          remainder = std::string{rest};
        }
      }
    }

    if (!matched_provider.empty()) {
      if (const auto route = cat.EffectiveRoute(matched_provider);
          route.has_value() && !route->protocol.has_value()) {
        const ProviderAuthResolution auth =
            ResolveProviderAuth(matched_provider, *route);
        return pike::Fail(pike::ErrorCode::kInvalidArgument, auth.missing_hint);
      }
      return ResolvedRoute{
          .provider = matched_provider,
          .bare_model = remainder,
          .model_info =
              cat.ResolveModelWithHeuristics(matched_provider, remainder),
      };
    }

    // 2. Match bare model id against ready catalog entries (preferring
    // preferred_provider when multiple providers expose the same bare id).
    const std::vector<ModelInfo> ready_models = cat.ReadyModels();
    const ModelInfo* first_match = nullptr;
    for (const ModelInfo& m : ready_models) {
      if (pike::ToLowerAscii(m.id) == lower_spec) {
        if (pike::ToLowerAscii(m.provider) ==
            pike::ToLowerAscii(preferred_provider)) {
          return ResolvedRoute{
              .provider = m.provider,
              .bare_model = m.id,
              .model_info = m,
          };
        }
        if (first_match == nullptr) {
          first_match = &m;
        }
      }
    }
    if (first_match != nullptr && HasKnownProvider(first_match->provider)) {
      return ResolvedRoute{
          .provider = first_match->provider,
          .bare_model = first_match->id,
          .model_info = *first_match,
      };
    }

    // 3. Infer provider from well-known model family prefixes when that preset
    // is configured, ready, or explicitly selected as preferred_provider.
    if (const std::string_view inferred =
            InferProviderPresetFromModelId(effective);
        !inferred.empty()) {
      if (preferred_provider == inferred ||
          IsProviderReadyOrConfigured(inferred)) {
        if (const auto route = cat.EffectiveRoute(inferred);
            route.has_value() && !route->protocol.has_value()) {
          const ProviderAuthResolution auth =
              ResolveProviderAuth(inferred, *route);
          return pike::Fail(pike::ErrorCode::kInvalidArgument,
                            auth.missing_hint);
        }
        return ResolvedRoute{
            .provider = std::string{inferred},
            .bare_model = std::string{effective},
            .model_info = cat.ResolveModelWithHeuristics(inferred, effective),
        };
      }
    }

    // 4. Unknown `<provider>/<model>` slash handling.
    if (effective.find('/') != std::string_view::npos) {
      if (preferred_provider == "openrouter" &&
          HasKnownProvider("openrouter")) {
        return ResolvedRoute{
            .provider = "openrouter",
            .bare_model = std::string{effective},
            .model_info =
                cat.ResolveModelWithHeuristics("openrouter", effective),
        };
      }
      const std::string_view unknown_prov =
          effective.substr(0, effective.find('/'));
      return pike::Fail(pike::ErrorCode::kNotFound,
                        "Unknown provider '" + std::string{unknown_prov} +
                            "' in model '" + std::string{effective} +
                            "': configure providers." +
                            std::string{unknown_prov} + " in config.json");
    }

    if (!preferred_provider.empty() && HasKnownProvider(preferred_provider)) {
      if (const auto route = cat.EffectiveRoute(preferred_provider);
          route.has_value() && !route->protocol.has_value()) {
        const ProviderAuthResolution auth =
            ResolveProviderAuth(preferred_provider, *route);
        return pike::Fail(pike::ErrorCode::kInvalidArgument, auth.missing_hint);
      }
      return ResolvedRoute{
          .provider = std::string{preferred_provider},
          .bare_model = std::string{effective},
          .model_info =
              cat.ResolveModelWithHeuristics(preferred_provider, effective),
      };
    }

    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Cannot route model '" + std::string{effective} + "'");
  }

  [[nodiscard]] pike::Result<std::unique_ptr<detail::InternalProviderAdapter>>
  BuildProtocolAdapter(const ResolvedRoute& resolved) {
    if (http == nullptr || !catalog.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "ModelRuntime has no HTTP client");
    }
    const auto route_opt = catalog->EffectiveRoute(resolved.provider);
    if (!route_opt.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kNotFound,
          "Provider '" + resolved.provider + "' is not configured");
    }
    const ProviderRouteConfig& route = *route_opt;
    if (!route.protocol.has_value()) {
      const ProviderAuthResolution auth =
          ResolveProviderAuth(resolved.provider, route);
      return pike::Fail(pike::ErrorCode::kInvalidArgument, auth.missing_hint);
    }
    const ProviderAuthResolution auth =
        ResolveProviderAuth(resolved.provider, route);
    if (!auth.IsReady()) {
      return pike::Fail(pike::ErrorCode::kAuthError, auth.missing_hint);
    }

    const std::optional<ModelPricing> pricing =
        resolved.model_info.has_value() ? resolved.model_info->pricing
                                        : std::nullopt;
    const std::string effective_base_url =
        route.base_url.empty()
            ? std::string{DefaultBaseUrlForProtocol(*route.protocol)}
            : route.base_url;

    // When ModelRuntime enforces its own millisecond EventLoop idle timer,
    // disable libcurl's coarse 1-second LOW_SPEED idle timer so they do not
    // conflict; otherwise keep libcurl's 120s safety guard.
    const std::chrono::milliseconds transport_idle =
        config.idle_timeout.count() > 0 ? std::chrono::milliseconds{0}
                                        : std::chrono::milliseconds{120'000};

    detail::ProtocolAdapterConfig adapter_cfg{
        .provider_name = resolved.provider,
        .base_url = effective_base_url,
        .api_key = auth.api_key,
        .require_api_key = auth.required,
        .extra_headers = route.extra_headers,
        .pricing = pricing,
        .allow_prompt_cache_key =
            route.prompt_cache_scope != PromptCacheScope::kOff,
        .connect_timeout = config.connect_timeout,
        .total_timeout = config.total_timeout,
        .idle_timeout = transport_idle,
        .max_sse_buffer_bytes = config.max_sse_buffer_bytes,
    };

    switch (*route.protocol) {
      case ProviderProtocol::kAnthropicMessages:
        return detail::CreateAnthropicProtocolAdapter(*http,
                                                      std::move(adapter_cfg));
      case ProviderProtocol::kOpenAiResponses:
        return detail::CreateOpenAiResponsesProtocolAdapter(
            *http, std::move(adapter_cfg));
      case ProviderProtocol::kGeminiGenerateContent:
        return detail::CreateGeminiProtocolAdapter(*http,
                                                   std::move(adapter_cfg));
      case ProviderProtocol::kOpenAiChatCompletions:
        return detail::CreateOpenAiChatProtocolAdapter(*http,
                                                       std::move(adapter_cfg));
    }
    return pike::Fail(pike::ErrorCode::kInternal, "Unhandled ProviderProtocol");
  }

  [[nodiscard]] std::optional<ModelInfo> ResolveModelInfo(
      std::string_view spec) const {
    if (is_mock) {
      if (mock_adapter == nullptr || mock_adapter->Models().empty()) {
        return std::nullopt;
      }
      const auto& models = mock_adapter->Models();
      if (spec.empty()) {
        return models.front();
      }
      const std::string lower = pike::ToLowerAscii(spec);
      for (const ModelInfo& m : models) {
        if (pike::ToLowerAscii(m.id) == lower ||
            (!m.provider.empty() &&
             pike::ToLowerAscii(m.provider + "/" + m.id) == lower)) {
          return m;
        }
      }
      return std::nullopt;
    }
    const auto resolved = ResolveRoute(spec);
    if (!resolved.has_value()) {
      return std::nullopt;
    }
    return resolved->model_info;
  }

  [[nodiscard]] pike::Status ValidateModelSpec(std::string_view spec) const {
    if (is_mock) {
      if (mock_adapter == nullptr || mock_adapter->Models().empty() ||
          spec.empty()) {
        return pike::Ok();
      }
      if (ResolveModelInfo(spec).has_value()) {
        return pike::Ok();
      }
      return pike::Fail(pike::ErrorCode::kNotFound,
                        "mock model '" + std::string{spec} + "' not found");
    }
    PIKE_ASSIGN_OR_RETURN(const auto resolved, ResolveRoute(spec));
    (void)resolved;
    return pike::Ok();
  }

  [[nodiscard]] pike::Result<std::optional<ModelInfo>> SelectModelSpec(
      std::string_view spec) {
    if (is_mock) {
      PIKE_TRY(ValidateModelSpec(spec));
      auto info = ResolveModelInfo(spec);
      if (info.has_value()) {
        active_provider = info->provider;
        active_model = info->id;
      } else if (!spec.empty()) {
        active_model = std::string{spec};
      }
      return info;
    }
    PIKE_ASSIGN_OR_RETURN(const ResolvedRoute resolved, ResolveRoute(spec));
    active_provider = resolved.provider;
    active_model = resolved.bare_model;
    return resolved.model_info;
  }

  [[nodiscard]] ProviderWireInfo ResolveWireInfo(
      std::string_view provider) const {
    if (const auto st = FindProvider(provider); st.has_value()) {
      if (!st->protocol.has_value()) {
        return ProviderWireInfo{
            .api = {},
            .base_url = st->base_url,
        };
      }
      std::string url = st->base_url;
      if (url.empty()) {
        url = std::string{DefaultBaseUrlForProtocol(*st->protocol)};
      }
      return ProviderWireInfo{
          .api = std::string{ProtocolWireApiName(*st->protocol)},
          .base_url = std::move(url),
      };
    }
    if (const auto* preset = FindProviderPreset(provider); preset != nullptr) {
      return ProviderWireInfo{
          .api = std::string{ProtocolWireApiName(preset->protocol)},
          .base_url = std::string{preset->default_base_url},
      };
    }
    return ProviderWireInfo{
        .api = std::string{ProtocolWireApiName(
            ProviderProtocol::kOpenAiChatCompletions)},
        .base_url = {},
    };
  }

  [[nodiscard]] std::string ExtractProviderPrefix(std::string_view spec) const {
    if (spec.empty()) {
      return {};
    }
    std::string_view base = spec;
    if (const std::size_t colon = base.rfind(':');
        colon != std::string_view::npos &&
        ParseThinkingLevel(base.substr(colon + 1)).has_value()) {
      base = base.substr(0, colon);
    }
    const std::string lower_base = pike::ToLowerAscii(base);
    std::string matched;
    for (const ProviderStatus& st : ProviderStatuses()) {
      const std::string prefix = pike::ToLowerAscii(st.name) + "/";
      if (lower_base.starts_with(prefix) && st.name.size() >= matched.size() &&
          base.size() > prefix.size()) {
        matched = st.name;
      }
    }
    if (!matched.empty()) {
      return matched;
    }
    for (const ModelInfo& m : AvailableModels()) {
      if (pike::ToLowerAscii(m.id) == lower_base && !m.provider.empty()) {
        return m.provider;
      }
    }
    if (const std::string_view preset = InferProviderPresetFromModelId(base);
        !preset.empty()) {
      if (const auto st = FindProvider(preset); st.has_value() && st->ready) {
        return std::string{preset};
      }
    }
    return {};
  }

  [[nodiscard]] PromptCacheScope PromptCacheScopeFor(
      std::string_view spec, std::string_view provider_hint = {}) const {
    if (is_mock || !catalog.has_value()) {
      return PromptCacheScope::kPrefix;
    }
    std::string provider;
    const auto resolved =
        spec.empty() ? ResolveRoute(spec)
                     : ResolveRouteExplicit(
                           spec, provider_hint.empty()
                                     ? std::string_view{default_provider}
                                     : provider_hint);
    if (resolved.has_value() && !resolved->provider.empty()) {
      provider = resolved->provider;
    } else if (!provider_hint.empty()) {
      provider = std::string{provider_hint};
    } else {
      provider = ExtractProviderPrefix(spec);
    }
    if (provider.empty()) {
      return PromptCacheScope::kPrefix;
    }
    const auto route = catalog->EffectiveRoute(provider);
    return route.has_value() ? route->prompt_cache_scope
                             : PromptCacheScope::kPrefix;
  }

  [[nodiscard]] static std::optional<ThinkingLevel> ClampOptionalThinking(
      const std::optional<ModelInfo>& model,
      const std::optional<ThinkingLevel>& desired) noexcept {
    if (!desired.has_value()) {
      return std::nullopt;
    }
    return model.has_value()
               ? std::optional<ThinkingLevel>{model->ClampThinking(*desired)}
               : desired;
  }

  [[nodiscard]] pike::Result<ResolvedSelection> ResolveExplicitPatternSelection(
      const SelectionSpec& spec, std::span<const ModelInfo> chat_models,
      ResolvedSelection out) const {
    const CliModelResolution cli_res = ResolveCliModel(
        spec.model_pattern, chat_models, spec.explicit_thinking);
    if (cli_res.model.has_value()) {
      out.model = cli_res.model;
      out.provider = cli_res.model->provider;
      out.model_key = FormatModelKey(*cli_res.model);
      out.thinking_level = cli_res.thinking_level;
      if (!cli_res.warning.empty()) {
        out.warnings.push_back(cli_res.warning);
      }
      return out;
    }

    std::string_view bare_pattern = spec.model_pattern;
    std::optional<ThinkingLevel> parsed_thinking = spec.explicit_thinking;
    if (const std::size_t colon = bare_pattern.rfind(':');
        colon != std::string_view::npos) {
      if (const auto lvl = ParseThinkingLevel(bare_pattern.substr(colon + 1));
          lvl.has_value()) {
        bare_pattern = bare_pattern.substr(0, colon);
        if (!parsed_thinking.has_value()) {
          parsed_thinking = lvl;
        }
      }
    }
    if (!is_mock) {
      const std::string_view pref = spec.provider_hint.empty()
                                        ? std::string_view{default_provider}
                                        : std::string_view{spec.provider_hint};
      if (auto direct = ResolveRouteExplicit(bare_pattern, pref);
          direct.has_value()) {
        out.model = direct->model_info;
        out.provider = direct->provider;
        out.model_key = direct->provider + "/" + direct->bare_model;
        out.thinking_level = ClampOptionalThinking(out.model, parsed_thinking);
        return out;
      }
    } else if (chat_models.empty()) {
      out.provider = "mock";
      out.model_key = std::string{bare_pattern};
      out.thinking_level = parsed_thinking;
      return out;
    }
    return pike::Fail(pike::ErrorCode::kNotFound,
                      cli_res.error.empty()
                          ? ("Model '" + spec.model_pattern + "' not found")
                          : cli_res.error);
  }

  [[nodiscard]] ResolvedSelection ResolveDefaultSelection(
      const SelectionSpec& spec, std::span<const ModelInfo> chat_models,
      ResolvedSelection out) const {
    const std::string_view preferred_provider =
        !spec.provider_hint.empty() ? std::string_view{spec.provider_hint}
                                    : std::string_view{config.default_provider};
    if (!config.default_model.empty()) {
      const CliModelResolution def_res = ResolveCliModel(
          config.default_model, chat_models, spec.explicit_thinking);
      if (def_res.model.has_value() &&
          (preferred_provider.empty() ||
           def_res.model->provider == preferred_provider)) {
        out.model = def_res.model;
        out.provider = def_res.model->provider;
        out.model_key = FormatModelKey(*def_res.model);
        out.thinking_level = def_res.thinking_level;
        if (!def_res.warning.empty()) {
          out.warnings.push_back(def_res.warning);
        }
        return out;
      }
      if (!is_mock) {
        if (auto direct =
                ResolveRouteExplicit(config.default_model, default_provider);
            direct.has_value() && (preferred_provider.empty() ||
                                   direct->provider == preferred_provider)) {
          out.model = direct->model_info;
          out.provider = direct->provider;
          out.model_key = direct->provider + "/" + direct->bare_model;
          out.thinking_level =
              ClampOptionalThinking(out.model, spec.explicit_thinking);
          return out;
        }
      }
    }

    if (!out.scoped_models.empty()) {
      const ScopedModel* chosen_scoped = nullptr;
      if (!preferred_provider.empty()) {
        for (const ScopedModel& sm : out.scoped_models) {
          if (sm.model.provider == preferred_provider) {
            chosen_scoped = &sm;
            break;
          }
        }
      } else {
        chosen_scoped = &out.scoped_models.front();
      }
      if (chosen_scoped != nullptr) {
        out.model = chosen_scoped->model;
        out.provider = chosen_scoped->model.provider;
        out.model_key = FormatModelKey(chosen_scoped->model);
        const std::optional<ThinkingLevel> desired =
            spec.explicit_thinking.has_value() ? spec.explicit_thinking
                                               : chosen_scoped->thinking_level;
        out.thinking_level = ClampOptionalThinking(out.model, desired);
        return out;
      }
    }

    const ModelInfo* chosen = nullptr;
    if (!preferred_provider.empty()) {
      for (const ModelInfo& m : chat_models) {
        if (m.provider == preferred_provider) {
          chosen = &m;
          break;
        }
      }
    }
    if (chosen == nullptr && !out.scoped_models.empty()) {
      const ScopedModel& first = out.scoped_models.front();
      out.model = first.model;
      out.provider = first.model.provider;
      out.model_key = FormatModelKey(first.model);
      const std::optional<ThinkingLevel> desired =
          spec.explicit_thinking.has_value() ? spec.explicit_thinking
                                             : first.thinking_level;
      out.thinking_level = ClampOptionalThinking(out.model, desired);
      return out;
    }
    if (chosen == nullptr && !chat_models.empty()) {
      chosen = &chat_models.front();
    }
    if (chosen != nullptr) {
      out.model = *chosen;
      out.provider = chosen->provider;
      out.model_key = FormatModelKey(*chosen);
      out.thinking_level =
          ClampOptionalThinking(out.model, spec.explicit_thinking);
      return out;
    }

    if (is_mock) {
      out.provider = "mock";
      out.model_key = "mock";
      out.thinking_level = spec.explicit_thinking;
    }
    return out;
  }

  [[nodiscard]] pike::Result<ResolvedSelection> ResolveSelection(
      const SelectionSpec& spec) const {
    const std::vector<ModelInfo> all_avail = AvailableModels();
    std::vector<ModelInfo> chat_models;
    chat_models.reserve(all_avail.size());
    for (const ModelInfo& m : all_avail) {
      if (m.kind == ModelKind::kChat) {
        chat_models.push_back(m);
      }
    }

    ResolvedSelection out{};
    if (!spec.scope_patterns.empty() && !chat_models.empty()) {
      ModelScopeResolution scope_res =
          ResolveModelScope(spec.scope_patterns, chat_models);
      out.scoped_models = std::move(scope_res.scoped_models);
      out.warnings = std::move(scope_res.warnings);
    } else if (!scoped_models.empty()) {
      out.scoped_models = scoped_models;
    }

    if (!spec.model_pattern.empty()) {
      return ResolveExplicitPatternSelection(spec, chat_models, std::move(out));
    }
    return ResolveDefaultSelection(spec, chat_models, std::move(out));
  }

  [[nodiscard]] std::optional<ModelCyclePlan> PlanModelCycle(
      std::string_view active_model_spec, ThinkingLevel active_thinking,
      bool backward) const {
    const std::vector<ModelInfo> avail = AvailableModels();
    const bool is_scoped = !scoped_models.empty();
    struct Candidate {
      ModelInfo model{};
      std::optional<ThinkingLevel> thinking{};
      bool has_capabilities{true};
    };
    std::vector<Candidate> list;
    if (is_scoped) {
      for (const ScopedModel& sm : scoped_models) {
        bool present = avail.empty();
        if (!present) {
          for (const ModelInfo& m : avail) {
            if (MatchesModelInfo(m, sm.model)) {
              present = true;
              break;
            }
          }
        }
        if (present) {
          list.push_back(Candidate{
              .model = sm.model,
              .thinking = sm.thinking_level,
              .has_capabilities =
                  !avail.empty() || sm.model.SupportsReasoning(),
          });
        }
      }
    } else {
      for (const ModelInfo& m : avail) {
        if (m.kind == ModelKind::kChat) {
          list.push_back(Candidate{
              .model = m,
              .thinking = std::nullopt,
              .has_capabilities = true,
          });
        }
      }
    }

    if (list.empty()) {
      return std::nullopt;
    }

    std::string_view active_id = active_model_spec;
    if (active_id.empty() && avail.empty() && is_mock) {
      active_id = "mock";
    }
    int current_index = -1;
    for (std::size_t i = 0; i < list.size(); ++i) {
      if (MatchesModelKey(list[i].model, active_id)) {
        current_index = static_cast<int>(i);
        break;
      }
    }

    std::size_t next_index = 0;
    if (current_index == -1) {
      next_index = backward ? (list.size() - 1) : 0;
    } else if (list.size() == 1) {
      return std::nullopt;
    } else if (backward) {
      next_index = (static_cast<std::size_t>(current_index) + list.size() - 1) %
                   list.size();
    } else {
      next_index = (static_cast<std::size_t>(current_index) + 1) % list.size();
    }

    const Candidate& chosen = list[next_index];
    ModelCyclePlan plan{
        .model = chosen.model,
        .model_key = FormatModelKey(chosen.model),
        .effective_thinking = active_thinking,
        .is_scoped = is_scoped,
    };

    if (chosen.thinking.has_value()) {
      const ThinkingLevel target =
          chosen.has_capabilities ? chosen.model.ClampThinking(*chosen.thinking)
                                  : *chosen.thinking;
      plan.set_thinking = target;
      plan.effective_thinking = target;
    } else if (chosen.has_capabilities) {
      const ThinkingLevel clamped = chosen.model.ClampThinking(active_thinking);
      if (clamped != active_thinking) {
        plan.set_thinking = clamped;
      }
      plan.effective_thinking = clamped;
    }
    return plan;
  }

  [[nodiscard]] std::optional<ThinkingLevel> PlanThinkingCycle(
      std::string_view active_model_spec, ThinkingLevel active_thinking) const {
    const std::optional<ModelInfo> model_info =
        ResolveModelInfo(active_model_spec);
    if (model_info.has_value() && !model_info->SupportsReasoning()) {
      return std::nullopt;
    }
    const std::vector<ThinkingLevel> levels =
        pike::ai::AvailableThinkingLevels(model_info);
    if (levels.size() <= 1) {
      return std::nullopt;
    }
    std::size_t next_idx = 0;
    for (std::size_t i = 0; i < levels.size(); ++i) {
      if (levels[i] == active_thinking) {
        next_idx = (i + 1) % levels.size();
        break;
      }
    }
    return levels[next_idx];
  }

  pike::HttpClient* http{nullptr};
  bool is_mock{false};
  bool disk_backed{false};
  detail::ResolvedDiskDirs disk_dirs{};
  OpenOptions open_options{};
  std::string api_key_override_target{};
  std::vector<std::string> settings_diagnostics{};
  RuntimeConfig config{};
  std::optional<detail::CatalogEngine> catalog{};
  std::unique_ptr<detail::InternalMockAdapter> mock_adapter{};
  CacheLoadReport last_cache_report{};
  std::vector<std::string> diagnostics{};
  std::string default_provider{};
  std::string active_provider{};
  std::string active_model{};
  std::vector<ScopedModel> scoped_models{};
  bool user_overrode_scoped_models{false};
  std::uint64_t next_subscriber_id{1};
  std::map<std::uint64_t, std::function<void()>> subscribers{};
  std::uint64_t next_stream_key{1};
  std::unordered_map<std::uint64_t, ActiveStreamRecord> in_flight_streams{};
  std::uint64_t next_refresh_key{1};
  std::uint64_t background_refresh_key{0};
  std::unordered_map<std::uint64_t, pike::AsyncOp> in_flight_refreshes{};
  pike::LifetimeOwner<Impl> lifetime{this};
};

namespace {

template <typename State>
void ResumeIfAwaiting(const std::shared_ptr<State>& state) {
  if (!state->suspending && !state->detached && state->awaiting) {
    const auto handle = std::exchange(state->awaiting, {});
    handle.resume();
  }
}

template <typename State>
void CancelTrackedRefresh(const std::shared_ptr<State>& state) {
  if (auto* live = state->weak_impl.Get(); live != nullptr) {
    live->CancelInFlightRefresh(state->refresh_key);
  } else {
    state->refresh_key = 0;
  }
}

template <typename T>
pike::Task<T> MakeNullRuntimeTask() {
  co_return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
}

class RuntimeStreamAwaiter {
 public:
  RuntimeStreamAwaiter(pike::WeakHandle<ModelRuntime::Impl> weak_impl,
                       InferenceRequest request,
                       ModelRuntime::EventCallback on_event,
                       pike::CancelToken token)
      : weak_impl_(std::move(weak_impl)),
        request_(std::move(request)),
        on_event_(std::move(on_event)),
        token_(std::move(token)) {}

  RuntimeStreamAwaiter(const RuntimeStreamAwaiter&) = delete;
  RuntimeStreamAwaiter& operator=(const RuntimeStreamAwaiter&) = delete;
  RuntimeStreamAwaiter(RuntimeStreamAwaiter&&) = delete;
  RuntimeStreamAwaiter& operator=(RuntimeStreamAwaiter&&) = delete;

  ~RuntimeStreamAwaiter() {
    cancel_reg_.Reset();
    if (state_ != nullptr && !state_->completed) {
      state_->detached = true;
      CancelUnderlying(state_);
    }
  }

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled()) {
      immediate_status_ =
          pike::Fail(pike::ErrorCode::kCancelled, "stream cancelled");
      return true;
    }
    if (!weak_impl_.Alive()) {
      immediate_status_ = pike::Fail(pike::ErrorCode::kCancelled,
                                     "model runtime destroyed before stream");
      return true;
    }
    return false;
  }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    auto* impl = weak_impl_.Get();
    if (impl == nullptr) {
      immediate_status_ = pike::Fail(pike::ErrorCode::kCancelled,
                                     "model runtime destroyed before stream");
      return false;
    }

    auto state = std::make_shared<StreamState>();
    state->weak_impl = weak_impl_;
    state->awaiting = awaiting;
    state->suspending = true;
    state->idle_timeout = impl->is_mock ? std::chrono::milliseconds{0}
                                        : impl->config.idle_timeout;
    state_ = state;

    detail::InternalProviderAdapter* raw_adapter = nullptr;
    InferenceRequest routed = std::move(request_);

    if (impl->is_mock) {
      raw_adapter = impl->mock_adapter.get();
      if (raw_adapter == nullptr) {
        state->completed = true;
        state->result =
            pike::Fail(pike::ErrorCode::kInternal, "mock adapter missing");
        state->awaiting = {};
        state->suspending = false;
        return false;
      }
    } else {
      auto resolved = impl->ResolveRoute(routed.model);
      if (!resolved.has_value()) {
        state->completed = true;
        state->result = std::unexpected(std::move(resolved.error()));
        state->awaiting = {};
        state->suspending = false;
        return false;
      }
      auto adapter_res = impl->BuildProtocolAdapter(*resolved);
      if (!adapter_res.has_value()) {
        state->completed = true;
        state->result = std::unexpected(std::move(adapter_res.error()));
        state->awaiting = {};
        state->suspending = false;
        return false;
      }
      state->owned_adapter = std::move(*adapter_res);
      raw_adapter = state->owned_adapter.get();
      routed.model = resolved->bare_model;
      if (resolved->model_info.has_value()) {
        routed.thinking = ClampThinkingLevel(
            routed.thinking, resolved->model_info->reasoning_levels);
      }
    }

    state->adapter = raw_adapter;
    auto ev_cb = std::move(on_event_);
    auto started = raw_adapter->StartStream(
        routed,
        [state, ev_cb = std::move(ev_cb)](const StreamEvent& ev) {
          if (state->completed || state->detached) {
            return;
          }
          state->emitted_any = true;
          RearmIdleTimer(state);
          if (ev_cb) {
            ev_cb(ev);
          }
        },
        [state](pike::Status st) {
          if (state->completed) {
            return;
          }
          state->completed = true;
          ClearTrackingAndTimer(state);
          if (state->timed_out) {
            state->result = std::unexpected(
                pike::MakeError(pike::ErrorCode::kTimeout,
                                "HTTP stream idle timeout exceeded")
                    .WithPartialOutputEmitted(state->emitted_any));
          } else {
            if (!st.has_value() && state->emitted_any &&
                !st.error().partial_output_emitted) {
              st.error().partial_output_emitted = true;
            }
            state->result = std::move(st);
          }
          ResumeIfAwaiting(state);
        });

    if (!started.has_value()) {
      state->completed = true;
      state->result = std::unexpected(std::move(started.error()));
      state->awaiting = {};
      state->suspending = false;
      return false;
    }
    state->op = *started;
    if (state->completed) {
      state->awaiting = {};
      state->suspending = false;
      return false;
    }

    if (auto* live = weak_impl_.Get()) {
      state->stream_key = live->next_stream_key++;
      live->in_flight_streams.emplace(state->stream_key,
                                      ModelRuntime::Impl::ActiveStreamRecord{
                                          .adapter = state->owned_adapter,
                                          .op = state->op,
                                          .timer_id = 0,
                                      });
      RearmIdleTimer(state);
    }

    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([state]() {
        if (state->completed || state->detached) {
          return;
        }
        CancelUnderlying(state);
        if (!state->completed) {
          state->completed = true;
          state->result =
              pike::Fail(pike::ErrorCode::kCancelled, "stream cancelled")
                  .WithPartialOutputEmitted(state->emitted_any);
          ResumeIfAwaiting(state);
        }
      });
    }

    if (state->completed) {
      cancel_reg_.Reset();
      state->awaiting = {};
      state->suspending = false;
      return false;
    }
    state->suspending = false;
    return true;
  }

  [[nodiscard]] pike::Status await_resume() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      return std::move(state_->result);
    }
    return std::move(immediate_status_);
  }

 private:
  struct StreamState {
    pike::WeakHandle<ModelRuntime::Impl> weak_impl{};
    std::shared_ptr<detail::InternalProviderAdapter> owned_adapter{};
    detail::InternalProviderAdapter* adapter{nullptr};
    std::coroutine_handle<> awaiting{};
    pike::Status result{pike::Ok()};
    pike::OpId op{0};
    pike::OpId timer_id{0};
    std::uint64_t stream_key{0};
    std::chrono::milliseconds idle_timeout{0};
    bool emitted_any{false};
    bool timed_out{false};
    bool suspending{false};
    bool completed{false};
    bool detached{false};
  };

  static void ClearTrackingAndTimer(const std::shared_ptr<StreamState>& state) {
    auto* live = state->weak_impl.Get();
    if (state->timer_id != 0 && live != nullptr && live->http != nullptr) {
      (void)live->http->Loop().CancelTimer(state->timer_id);
      state->timer_id = 0;
    }
    if (state->stream_key != 0 && live != nullptr) {
      live->in_flight_streams.erase(state->stream_key);
      state->stream_key = 0;
    }
  }

  static void RearmIdleTimer(const std::shared_ptr<StreamState>& state) {
    if (state->idle_timeout.count() <= 0 || state->completed ||
        state->detached) {
      return;
    }
    auto* live = state->weak_impl.Get();
    if (live == nullptr || live->http == nullptr) {
      return;
    }
    pike::EventLoop& loop = live->http->Loop();
    if (state->timer_id != 0) {
      (void)loop.CancelTimer(state->timer_id);
      state->timer_id = 0;
    }
    state->timer_id = loop.ScheduleTimerAfter(state->idle_timeout, [state]() {
      if (state->completed || state->detached) {
        return;
      }
      state->timer_id = 0;
      if (auto* owner = state->weak_impl.Get();
          owner != nullptr && state->stream_key != 0) {
        if (const auto it = owner->in_flight_streams.find(state->stream_key);
            it != owner->in_flight_streams.end()) {
          it->second.timer_id = 0;
        }
      }
      state->timed_out = true;
      CancelUnderlying(state);
      if (!state->completed) {
        state->completed = true;
        state->result =
            std::unexpected(pike::MakeError(pike::ErrorCode::kTimeout,
                                            "HTTP stream idle timeout exceeded")
                                .WithPartialOutputEmitted(state->emitted_any));
        ResumeIfAwaiting(state);
      }
    });
    if (state->stream_key != 0) {
      if (const auto it = live->in_flight_streams.find(state->stream_key);
          it != live->in_flight_streams.end()) {
        it->second.timer_id = state->timer_id;
      }
    }
  }

  static void CancelUnderlying(const std::shared_ptr<StreamState>& state) {
    ClearTrackingAndTimer(state);
    if (state->op == 0) {
      return;
    }
    if (state->owned_adapter != nullptr) {
      (void)state->owned_adapter->Cancel(state->op);
    } else if (state->weak_impl.Alive() && state->adapter != nullptr) {
      (void)state->adapter->Cancel(state->op);
    }
  }

  pike::WeakHandle<ModelRuntime::Impl> weak_impl_{};
  InferenceRequest request_{};
  ModelRuntime::EventCallback on_event_{};
  pike::CancelToken token_{};
  pike::CancelToken::Registration cancel_reg_{};
  std::shared_ptr<StreamState> state_{};
  pike::Status immediate_status_{pike::Ok()};
};

class CatalogRefreshAwaiter {
 public:
  CatalogRefreshAwaiter(pike::WeakHandle<ModelRuntime::Impl> weak_impl,
                        CatalogRefreshOptions options, pike::CancelToken token,
                        bool broadcast = true)
      : weak_impl_(std::move(weak_impl)),
        options_(std::move(options)),
        token_(std::move(token)),
        broadcast_(broadcast) {}

  CatalogRefreshAwaiter(const CatalogRefreshAwaiter&) = delete;
  CatalogRefreshAwaiter& operator=(const CatalogRefreshAwaiter&) = delete;
  CatalogRefreshAwaiter(CatalogRefreshAwaiter&&) = delete;
  CatalogRefreshAwaiter& operator=(CatalogRefreshAwaiter&&) = delete;

  ~CatalogRefreshAwaiter() {
    cancel_reg_.Reset();
    if (state_ != nullptr && !state_->completed) {
      state_->detached = true;
      CancelTrackedRefresh(state_);
    }
  }

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled()) {
      immediate_result_ = pike::Fail(pike::ErrorCode::kCancelled,
                                     "model catalog refresh cancelled");
      return true;
    }
    auto* live = weak_impl_.Get();
    if (live == nullptr) {
      immediate_result_ = pike::Fail(pike::ErrorCode::kCancelled,
                                     "model runtime destroyed before refresh");
      return true;
    }
    if (live->is_mock || live->config.offline || !live->catalog.has_value()) {
      immediate_result_ = CatalogRefreshReport{
          .models = live->AvailableModels(),
      };
      return true;
    }
    return false;
  }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    auto* live = weak_impl_.Get();
    if (live == nullptr || !live->catalog.has_value()) {
      immediate_result_ = pike::Fail(pike::ErrorCode::kCancelled,
                                     "model runtime destroyed before refresh");
      return false;
    }

    auto state = std::make_shared<RefreshState>();
    state->weak_impl = weak_impl_;
    state->awaiting = awaiting;
    state->suspending = true;
    state->broadcast = broadcast_;
    state_ = state;

    auto on_complete = [state](pike::Result<CatalogRefreshReport> report) {
      if (state->completed) {
        return;
      }
      state->completed = true;
      bool should_broadcast = false;
      if (auto* owner = state->weak_impl.Get(); owner != nullptr) {
        if (state->refresh_key != 0) {
          owner->in_flight_refreshes.erase(state->refresh_key);
          state->refresh_key = 0;
        }
        if (report.has_value()) {
          should_broadcast = owner->ApplyRefreshReport(*report);
        }
      }
      state->result = std::move(report);
      if (should_broadcast && state->broadcast && !state->detached) {
        if (auto* owner = state->weak_impl.Get(); owner != nullptr) {
          owner->BroadcastCatalogUpdated();
        }
      }
      ResumeIfAwaiting(state);
    };

    pike::AsyncOp op =
        options_.provider.empty()
            ? live->catalog->StartRefreshAll(std::move(on_complete), options_)
            : live->catalog->StartRefreshProvider(
                  options_.provider, std::move(on_complete), options_);

    if (state->completed) {
      state->awaiting = {};
      state->suspending = false;
      return false;
    }

    auto* owner = weak_impl_.Get();
    if (owner == nullptr) {
      op.Cancel();
      if (!state->completed) {
        state->completed = true;
        state->result = pike::Fail(pike::ErrorCode::kCancelled,
                                   "model runtime destroyed during refresh");
      }
      state->awaiting = {};
      state->suspending = false;
      return false;
    }

    state->refresh_key = owner->next_refresh_key++;
    owner->in_flight_refreshes.emplace(state->refresh_key, std::move(op));

    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([state]() {
        if (state->completed || state->detached) {
          return;
        }
        CancelTrackedRefresh(state);
        if (!state->completed) {
          state->completed = true;
          state->result = pike::Fail(pike::ErrorCode::kCancelled,
                                     "model catalog refresh cancelled");
          ResumeIfAwaiting(state);
        }
      });
    }

    if (state->completed) {
      cancel_reg_.Reset();
      state->awaiting = {};
      state->suspending = false;
      return false;
    }
    state->suspending = false;
    return true;
  }

  [[nodiscard]] pike::Result<CatalogRefreshReport> await_resume() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      return std::move(state_->result);
    }
    return std::move(immediate_result_);
  }

 private:
  struct RefreshState {
    pike::WeakHandle<ModelRuntime::Impl> weak_impl{};
    std::coroutine_handle<> awaiting{};
    pike::Result<CatalogRefreshReport> result{CatalogRefreshReport{}};
    std::uint64_t refresh_key{0};
    bool suspending{false};
    bool completed{false};
    bool detached{false};
    bool broadcast{true};
  };

  pike::WeakHandle<ModelRuntime::Impl> weak_impl_{};
  CatalogRefreshOptions options_{};
  pike::CancelToken token_{};
  bool broadcast_{true};
  pike::CancelToken::Registration cancel_reg_{};
  std::shared_ptr<RefreshState> state_{};
  pike::Result<CatalogRefreshReport> immediate_result_{CatalogRefreshReport{}};
};

pike::Task<pike::Status> RunStreamTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, InferenceRequest request,
    ModelRuntime::EventCallback on_event, pike::CancelToken token) {
  co_return co_await RuntimeStreamAwaiter{
      std::move(weak_impl), std::move(request), std::move(on_event),
      std::move(token)};
}

pike::Task<pike::Result<CatalogRefreshReport>> RunRefreshTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl,
    CatalogRefreshOptions options, pike::CancelToken token,
    bool broadcast = true) {
  co_return co_await CatalogRefreshAwaiter{
      std::move(weak_impl), std::move(options), std::move(token), broadcast};
}

class ProviderProbeAwaiter {
 public:
  ProviderProbeAwaiter(pike::WeakHandle<ModelRuntime::Impl> weak_impl,
                       ProbeTarget target, ProbeOptions options,
                       pike::CancelToken token)
      : weak_impl_(std::move(weak_impl)),
        target_(std::move(target)),
        options_(std::move(options)),
        token_(std::move(token)) {}

  ProviderProbeAwaiter(const ProviderProbeAwaiter&) = delete;
  ProviderProbeAwaiter& operator=(const ProviderProbeAwaiter&) = delete;
  ProviderProbeAwaiter(ProviderProbeAwaiter&&) = delete;
  ProviderProbeAwaiter& operator=(ProviderProbeAwaiter&&) = delete;

  ~ProviderProbeAwaiter() {
    cancel_reg_.Reset();
    if (state_ != nullptr && !state_->completed) {
      state_->detached = true;
      CancelTrackedRefresh(state_);
    }
  }

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled()) {
      immediate_result_ =
          pike::Fail(pike::ErrorCode::kCancelled, "provider probe cancelled");
      return true;
    }
    auto* live = weak_impl_.Get();
    if (live == nullptr) {
      immediate_result_ = pike::Fail(pike::ErrorCode::kCancelled,
                                     "model runtime destroyed before probe");
      return true;
    }
    if (live->is_mock || live->http == nullptr || !live->catalog.has_value()) {
      immediate_result_ = pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "ModelRuntime::Providers().Probe requires an HTTP-backed runtime");
      return true;
    }
    return false;
  }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    auto* live = weak_impl_.Get();
    if (live == nullptr || live->http == nullptr ||
        !live->catalog.has_value()) {
      immediate_result_ = pike::Fail(pike::ErrorCode::kCancelled,
                                     "model runtime destroyed before probe");
      return false;
    }

    auto prepared_res = PrepareProbeTarget(*live, target_);
    if (!prepared_res.has_value()) {
      immediate_result_ = std::unexpected(std::move(prepared_res.error()));
      return false;
    }

    auto state = std::make_shared<ProbeState>();
    state->weak_impl = weak_impl_;
    state->awaiting = awaiting;
    state->provider_name = std::move(prepared_res->provider_name);
    state->endpoint_url = std::move(prepared_res->endpoint_url);
    state->is_saved_target = prepared_res->is_saved_target;
    state->save_cache = options_.save_cache;
    state->owned_catalog = std::move(prepared_res->owned_catalog);
    state->catalog_ptr = prepared_res->catalog_ptr;
    state->started_at = pike::EventLoop::Now();
    state->suspending = true;
    state_ = state;

    const CatalogRefreshOptions refresh_opts{
        .provider = state->provider_name,
        .force_refresh = true,
        .connect_timeout = options_.connect_timeout,
        .total_timeout = options_.total_timeout,
        .save_cache = state->is_saved_target && options_.save_cache,
    };

    pike::AsyncOp op = state->catalog_ptr->StartRefreshProvider(
        state->provider_name,
        [state](pike::Result<CatalogRefreshReport> report) {
          CompleteProbe(state, std::move(report));
        },
        refresh_opts);

    if (state->completed) {
      state->awaiting = {};
      state->suspending = false;
      return false;
    }

    auto* owner = weak_impl_.Get();
    if (owner == nullptr) {
      op.Cancel();
      if (!state->completed) {
        state->completed = true;
        state->result = pike::Fail(pike::ErrorCode::kCancelled,
                                   "model runtime destroyed during probe");
      }
      state->awaiting = {};
      state->suspending = false;
      return false;
    }

    state->refresh_key = owner->next_refresh_key++;
    owner->in_flight_refreshes.emplace(state->refresh_key, std::move(op));

    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([state]() {
        if (state->completed || state->detached) {
          return;
        }
        CancelTrackedRefresh(state);
        if (!state->completed) {
          state->completed = true;
          state->result = pike::Fail(pike::ErrorCode::kCancelled,
                                     "provider probe cancelled");
          ResumeIfAwaiting(state);
        }
      });
    }

    if (state->completed) {
      cancel_reg_.Reset();
      state->awaiting = {};
      state->suspending = false;
      return false;
    }
    state->suspending = false;
    return true;
  }

  [[nodiscard]] pike::Result<ProviderProbeResult> await_resume() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      return std::move(state_->result);
    }
    return std::move(immediate_result_);
  }

 private:
  struct PreparedProbe {
    std::string provider_name{};
    std::string endpoint_url{};
    bool is_saved_target{false};
    std::shared_ptr<detail::CatalogEngine> owned_catalog{};
    detail::CatalogEngine* catalog_ptr{nullptr};
  };

  struct ProbeState {
    pike::WeakHandle<ModelRuntime::Impl> weak_impl{};
    std::coroutine_handle<> awaiting{};
    std::string provider_name{};
    std::string endpoint_url{};
    bool is_saved_target{false};
    bool save_cache{true};
    std::shared_ptr<detail::CatalogEngine> owned_catalog{};
    detail::CatalogEngine* catalog_ptr{nullptr};
    std::chrono::steady_clock::time_point started_at{};
    pike::Result<ProviderProbeResult> result{ProviderProbeResult{}};
    std::uint64_t refresh_key{0};
    bool suspending{false};
    bool completed{false};
    bool detached{false};
  };

  static pike::Result<PreparedProbe> PrepareSavedProbe(
      ModelRuntime::Impl& live, const SavedProviderTarget& saved) {
    PIKE_TRY(ValidateProviderName(saved.name));
    if (!live.catalog.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "ModelRuntime catalog unavailable");
    }
    const auto route = live.catalog->EffectiveRoute(saved.name);
    if (!route.has_value()) {
      return pike::Fail(pike::ErrorCode::kNotFound,
                        "Unknown provider '" + saved.name +
                            "'. Run 'pike provider list' to inspect configured "
                            "providers and presets.");
    }
    if (!route->protocol.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Invalid protocol '" + route->protocol_name +
                            "' configured for provider '" + saved.name + "'");
    }
    std::string effective_url = route->base_url;
    if (effective_url.empty()) {
      effective_url = std::string{DefaultBaseUrlForProtocol(*route->protocol)};
    }
    PIKE_TRY(ValidateAndNormalizeUrl(effective_url, saved.allow_insecure_http));
    return PreparedProbe{
        .provider_name = saved.name,
        .endpoint_url = live.catalog->EndpointUrlForProvider(saved.name),
        .is_saved_target = true,
        .owned_catalog = {},
        .catalog_ptr = &(*live.catalog),
    };
  }

  static pike::Result<PreparedProbe> PrepareCandidateProbe(
      ModelRuntime::Impl& live, const CandidateProviderTarget& cand) {
    PIKE_TRY(ValidateProviderName(cand.name));
    std::string raw_url = cand.base_url;
    if (raw_url.empty()) {
      if (const auto* preset = FindProviderPreset(cand.name);
          preset != nullptr && !preset->default_base_url.empty()) {
        raw_url = std::string{preset->default_base_url};
      } else if (cand.protocol.has_value()) {
        raw_url = std::string{DefaultBaseUrlForProtocol(*cand.protocol)};
      } else {
        raw_url = std::string{
            DefaultBaseUrlForProtocol(InferDefaultProtocol(cand.name, ""))};
      }
    }
    PIKE_ASSIGN_OR_RETURN(
        const ProviderUrlCheck url_check,
        ValidateAndNormalizeUrl(raw_url, cand.allow_insecure_http));
    const ProviderProtocol protocol = cand.protocol.value_or(
        InferDefaultProtocol(cand.name, url_check.normalized_url));

    ProviderRouteConfig route{
        .protocol = protocol,
        .protocol_name = std::string{ProviderProtocolName(protocol)},
        .base_url = url_check.normalized_url,
        .api_key_env = cand.api_key_env,
        .api_key = cand.api_key,
        .stored_api_key = cand.stored_api_key,
        .extra_headers = cand.extra_headers,
    };
    detail::CatalogEngine::Config cat_cfg{};
    cat_cfg.providers.emplace(cand.name, std::move(route));
    cat_cfg.cache_ttl = live.config.cache_ttl;
    cat_cfg.clock = live.config.clock;

    auto temp_catalog =
        std::make_shared<detail::CatalogEngine>(*live.http, std::move(cat_cfg));
    if (live.catalog.has_value()) {
      (void)temp_catalog->ImportProviderRemote(cand.name, *live.catalog);
    }
    std::string endpoint = temp_catalog->EndpointUrlForProvider(cand.name);
    detail::CatalogEngine* raw_ptr = temp_catalog.get();
    return PreparedProbe{
        .provider_name = cand.name,
        .endpoint_url = std::move(endpoint),
        .is_saved_target = false,
        .owned_catalog = std::move(temp_catalog),
        .catalog_ptr = raw_ptr,
    };
  }

  static pike::Result<PreparedProbe> PrepareProbeTarget(
      ModelRuntime::Impl& live, const ProbeTarget& target) {
    return std::visit(pike::Overloaded{
                          [&](const SavedProviderTarget& saved) {
                            return PrepareSavedProbe(live, saved);
                          },
                          [&](const CandidateProviderTarget& cand) {
                            return PrepareCandidateProbe(live, cand);
                          },
                      },
                      target);
  }

  static std::vector<std::string> CollectSampleModelIds(
      std::span<const ModelInfo> models) {
    constexpr std::size_t kMaxSamples = 5;
    std::vector<std::string> samples;
    for (const ModelInfo& m : models) {
      if (m.kind == ModelKind::kChat) {
        samples.push_back(m.id);
        if (samples.size() >= kMaxSamples) {
          return samples;
        }
      }
    }
    if (samples.empty()) {
      for (const ModelInfo& m : models) {
        samples.push_back(m.id);
        if (samples.size() >= kMaxSamples) {
          break;
        }
      }
    }
    return samples;
  }

  static void PopulateSuccessfulProbeModels(
      const std::shared_ptr<ProbeState>& state, ProviderProbeResult& out,
      bool& should_broadcast) {
    detail::CatalogEngine* source_cat =
        state->owned_catalog != nullptr ? state->owned_catalog.get() : nullptr;
    auto* owner = state->weak_impl.Get();
    if (source_cat == nullptr && owner != nullptr &&
        owner->catalog.has_value()) {
      source_cat = &(*owner->catalog);
    }
    if (source_cat != nullptr) {
      out.models = source_cat->ModelsForProvider(state->provider_name,
                                                 /*include_unready=*/true);
      out.model_count = out.models.size();
      out.sample_model_ids = CollectSampleModelIds(out.models);
    }
    if (owner == nullptr || !owner->catalog.has_value()) {
      return;
    }
    if (state->is_saved_target) {
      owner->RefreshActiveModelIfEmpty();
      owner->SyncScopedModelsFromCatalog();
      should_broadcast = true;
    } else if (state->save_cache && state->owned_catalog != nullptr) {
      const bool imported = owner->catalog->ImportProviderRemote(
          state->provider_name, *state->owned_catalog);
      if (imported && !owner->config.cache_path.empty()) {
        if (const pike::Status save_st = owner->catalog->SaveCache();
            !save_st.has_value()) {
          out.cache_warning = save_st.error().message;
        }
      }
      if (const auto st = owner->FindProvider(state->provider_name);
          st.has_value() && st->ready) {
        owner->RefreshActiveModelIfEmpty();
        owner->SyncScopedModelsFromCatalog();
        should_broadcast = true;
      }
    }
  }

  static void CompleteProbe(const std::shared_ptr<ProbeState>& state,
                            pike::Result<CatalogRefreshReport> report) {
    if (state->completed) {
      return;
    }
    state->completed = true;

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        pike::EventLoop::Now() - state->started_at);
    const std::int64_t latency_ms = elapsed.count() < 0 ? 0 : elapsed.count();

    if (auto* owner = state->weak_impl.Get();
        owner != nullptr && state->refresh_key != 0) {
      owner->in_flight_refreshes.erase(state->refresh_key);
      state->refresh_key = 0;
    }

    bool should_broadcast = false;
    if (!report.has_value()) {
      state->result = std::unexpected(std::move(report.error()));
    } else {
      ProviderProbeResult out{};
      out.provider = state->provider_name;
      out.endpoint_url = state->endpoint_url;
      out.latency_ms = latency_ms;
      out.cache_warning = std::move(report->cache_save_error);

      for (const ProviderRefreshResult& pr : report->providers) {
        if (pr.provider == state->provider_name) {
          out.http_status = pr.http_status;
          out.error_message = pr.error_message;
          out.ok = (pr.outcome == ProviderRefreshOutcome::kUpdated ||
                    pr.outcome == ProviderRefreshOutcome::kNotModified ||
                    pr.outcome == ProviderRefreshOutcome::kSkippedFresh);
          break;
        }
      }
      if (out.ok) {
        PopulateSuccessfulProbeModels(state, out, should_broadcast);
      }
      state->result = std::move(out);
    }

    if (should_broadcast && !state->detached) {
      if (auto* owner = state->weak_impl.Get(); owner != nullptr) {
        owner->BroadcastCatalogUpdated();
      }
    }
    ResumeIfAwaiting(state);
  }

  pike::WeakHandle<ModelRuntime::Impl> weak_impl_{};
  ProbeTarget target_{};
  ProbeOptions options_{};
  pike::CancelToken token_{};
  pike::CancelToken::Registration cancel_reg_{};
  std::shared_ptr<ProbeState> state_{};
  pike::Result<ProviderProbeResult> immediate_result_{ProviderProbeResult{}};
};

pike::Task<pike::Result<ProviderProbeResult>> RunProbeTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, ProbeTarget target,
    ProbeOptions options, pike::CancelToken token) {
  co_return co_await ProviderProbeAwaiter{std::move(weak_impl),
                                          std::move(target), std::move(options),
                                          std::move(token)};
}

pike::Task<pike::Status> RunPrepareForExecutionTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, ExecCatalogOptions options,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "exec catalog preparation cancelled");
  }
  auto* live = weak_impl.Get();
  if (live == nullptr) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed before exec preparation");
  }
  if (live->is_mock) {
    co_return pike::Ok();
  }
  if (!live->catalog.has_value()) {
    co_return pike::Fail(pike::ErrorCode::kInternal,
                         "ModelRuntime catalog unavailable");
  }

  const std::string active_prov = live->ResolveExecProvider(options);
  if (active_prov.empty()) {
    co_return pike::Fail(
        pike::ErrorCode::kAuthError,
        "No configured LLM providers are ready. Run 'pike provider add' or "
        "'pike provider login <provider>' to configure a provider.");
  }
  const auto st = live->FindProvider(active_prov);
  if (!st.has_value()) {
    co_return pike::Fail(pike::ErrorCode::kNotFound,
                         "Unknown provider '" + active_prov + "'.");
  }
  if (!st->ready) {
    co_return pike::Fail(st->protocol.has_value()
                             ? pike::ErrorCode::kAuthError
                             : pike::ErrorCode::kInvalidArgument,
                         st->missing_reason);
  }
  if (live->config.offline) {
    co_return pike::Ok();
  }

  // Warm disk cache: start immediately (0ms). If stale, kick off a non-blocking
  // background If-None-Match ETag 304 revalidation on the EventLoop.
  if (live->catalog->HasProviderCache(active_prov)) {
    if (live->catalog->IsProviderCacheStale(active_prov)) {
      live->StartBackgroundRefresh(active_prov);
    }
    co_return pike::Ok();
  }

  // Cold start (no cache yet for active provider): perform one bounded
  // short-timeout `/models` probe and degrade gracefully on timeout/failure.
  const std::chrono::milliseconds bounded =
      options.cold_probe_timeout.count() > 0 ? options.cold_probe_timeout
                                             : std::chrono::milliseconds{1500};

  struct ColdProbeControl {
    pike::CancelSource cancel{};
    bool caller_cancelled{false};
    bool timed_out{false};
    pike::OpId timer_id{0};
  };
  auto control = std::make_shared<ColdProbeControl>();

  pike::CancelToken::Registration cancel_reg;
  if (token.CanBeCancelled()) {
    cancel_reg = token.OnCancel([control]() {
      control->caller_cancelled = true;
      control->cancel.Cancel();
    });
  }

  struct ScopedProbeTimer {
    pike::WeakHandle<ModelRuntime::Impl> weak{};
    std::shared_ptr<ColdProbeControl> control{};

    ScopedProbeTimer(pike::WeakHandle<ModelRuntime::Impl> w,
                     std::shared_ptr<ColdProbeControl> c)
        : weak(std::move(w)), control(std::move(c)) {}
    ScopedProbeTimer(const ScopedProbeTimer&) = delete;
    ScopedProbeTimer& operator=(const ScopedProbeTimer&) = delete;
    ScopedProbeTimer(ScopedProbeTimer&&) = delete;
    ScopedProbeTimer& operator=(ScopedProbeTimer&&) = delete;

    void Disarm() noexcept {
      if (control != nullptr && control->timer_id != 0) {
        if (auto* owner = weak.Get();
            owner != nullptr && owner->http != nullptr) {
          (void)owner->http->Loop().CancelTimer(control->timer_id);
        }
        control->timer_id = 0;
      }
    }
    ~ScopedProbeTimer() { Disarm(); }
  };

  ScopedProbeTimer timer_guard{weak_impl, control};
  if (live->http != nullptr) {
    control->timer_id =
        live->http->Loop().ScheduleTimerAfter(bounded, [control]() {
          control->timer_id = 0;
          control->timed_out = true;
          control->cancel.Cancel();
        });
  }

  auto probe_res = co_await RunRefreshTask(weak_impl,
                                           CatalogRefreshOptions{
                                               .provider = active_prov,
                                               .force_refresh = true,
                                               .connect_timeout = bounded,
                                               .total_timeout = bounded,
                                               .save_cache = true,
                                           },
                                           control->cancel.Token());

  timer_guard.Disarm();
  cancel_reg.Reset();

  live = weak_impl.Get();
  if (live == nullptr) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed during exec preparation");
  }
  if (control->caller_cancelled) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "exec catalog preparation cancelled");
  }
  if (control->timed_out) {
    live->diagnostics.push_back(
        "Timed out probing /models for provider '" + active_prov + "' (" +
        std::to_string(bounded.count()) +
        "ms); continuing with declared/heuristic metadata");
    co_return pike::Ok();
  }
  if (!probe_res.has_value()) {
    live->diagnostics.push_back(
        "Failed probing /models for provider '" + active_prov +
        "': " + probe_res.error().message +
        "; continuing with declared/heuristic metadata");
    co_return pike::Ok();
  }
  for (const ProviderRefreshResult& pr : probe_res->providers) {
    if (pr.outcome == ProviderRefreshOutcome::kFailed &&
        !pr.error_message.empty()) {
      live->diagnostics.push_back(
          "Failed probing /models for provider '" + pr.provider + "': " +
          pr.error_message + "; continuing with declared/heuristic metadata");
    }
  }
  live->RefreshActiveModelIfEmpty();
  co_return pike::Ok();
}

pike::Task<pike::Result<ReloadReport>> RunReloadTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, ReloadOptions options,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "provider reload cancelled");
  }
  auto* live = weak_impl.Get();
  if (live == nullptr) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed before reload");
  }
  if (auto st = live->ReloadFromDisk(/*reload_cache=*/true); !st.has_value()) {
    co_return std::unexpected(std::move(st.error()));
  }

  std::optional<CatalogRefreshReport> refresh_report{};
  if (options.refresh_catalog && !live->config.offline) {
    auto refresh_res =
        co_await RunRefreshTask(weak_impl,
                                CatalogRefreshOptions{
                                    .force_refresh = options.force_refresh,
                                    .connect_timeout = options.connect_timeout,
                                    .total_timeout = options.total_timeout,
                                    .save_cache = true,
                                },
                                std::move(token), /*broadcast=*/false);
    live = weak_impl.Get();
    if (live == nullptr) {
      co_return pike::Fail(pike::ErrorCode::kCancelled,
                           "model runtime destroyed during reload");
    }
    if (!refresh_res.has_value()) {
      live->BroadcastCatalogUpdated();
      co_return std::unexpected(std::move(refresh_res.error()));
    }
    refresh_report = std::move(*refresh_res);
    live->RefreshActiveModelIfEmpty();
  }

  ReloadReport report{
      .models = live->AvailableModels(),
      .provider_statuses = live->ProviderStatuses(),
      .diagnostics = live->diagnostics,
      .refresh = std::move(refresh_report),
  };
  live->BroadcastCatalogUpdated();
  co_return report;
}

}  // namespace

// ---- Factories & Lifetime ----

ModelRuntime::ModelRuntime(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

pike::Result<ModelRuntime> ModelRuntime::Open(pike::HttpClient& http,
                                              OpenOptions options) {
  bool use_env_mock = false;
  if (options.provider_override == "mock") {
    if (!options.allow_env_mock) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Mock provider is disabled for this operation");
    }
    use_env_mock = true;
  } else if (options.provider_override.empty() && options.allow_env_mock) {
    if (const char* penv = std::getenv("PIKE_PROVIDER");
        penv != nullptr && std::string_view{penv} == "mock") {
      use_env_mock = true;
    }
  }
  if (use_env_mock) {
    PIKE_ASSIGN_OR_RETURN(MockScript script, MockScriptFromEnv());
    ModelRuntime rt = ModelRuntime::CreateMock(std::move(script));
    if (!options.model_scope_patterns.empty()) {
      rt.impl_->config.enabled_models = options.model_scope_patterns;
      rt.impl_->SyncScopedModelsFromCatalog();
    }
    return rt;
  }
  PIKE_ASSIGN_OR_RETURN(detail::ResolvedDiskDirs dirs,
                        detail::ResolveDiskDirs(options));
  PIKE_ASSIGN_OR_RETURN(detail::LoadedDiskState loaded,
                        detail::LoadDiskRuntimeState(dirs, options));
  return ModelRuntime{std::make_unique<Impl>(
      http, std::move(dirs), std::move(options), std::move(loaded))};
}

ModelRuntime ModelRuntime::FromConfig(pike::HttpClient& http,
                                      RuntimeConfig config) {
  return ModelRuntime{std::make_unique<Impl>(http, std::move(config))};
}

ModelRuntime ModelRuntime::CreateMock(MockScript script) {
  return ModelRuntime{std::make_unique<Impl>(std::move(script))};
}

ModelRuntime::~ModelRuntime() = default;
ModelRuntime::ModelRuntime(ModelRuntime&&) noexcept = default;
ModelRuntime& ModelRuntime::operator=(ModelRuntime&&) noexcept = default;

ModelRuntime::InferenceView ModelRuntime::Inference() noexcept {
  return InferenceView{impl_.get()};
}

ModelRuntime::ConstInferenceView ModelRuntime::Inference() const noexcept {
  return ConstInferenceView{impl_.get()};
}

ModelRuntime::CatalogView ModelRuntime::Catalog() noexcept {
  return CatalogView{impl_.get()};
}

ModelRuntime::ConstCatalogView ModelRuntime::Catalog() const noexcept {
  return ConstCatalogView{impl_.get()};
}

ModelRuntime::ProviderAdminView ModelRuntime::Providers() noexcept {
  return ProviderAdminView{impl_.get()};
}

// ---- InferenceView & ConstInferenceView ----

std::span<const InferenceRequest>
ModelRuntime::ConstInferenceView::RecordedRequests() const noexcept {
  if (impl_ == nullptr || !impl_->is_mock || impl_->mock_adapter == nullptr) {
    return {};
  }
  return impl_->mock_adapter->RecordedRequests();
}

bool ModelRuntime::ConstInferenceView::IsMock() const noexcept {
  return impl_ != nullptr && impl_->is_mock;
}

pike::Task<pike::Status> ModelRuntime::InferenceView::Stream(
    InferenceRequest request, EventCallback on_event,
    pike::CancelToken token) const {
  if (impl_ == nullptr) {
    return MakeNullRuntimeTask<pike::Status>();
  }
  return RunStreamTask(impl_->lifetime.Weak(), std::move(request),
                       std::move(on_event), std::move(token));
}

std::span<const InferenceRequest>
ModelRuntime::InferenceView::RecordedRequests() const noexcept {
  return ConstInferenceView{*this}.RecordedRequests();
}

bool ModelRuntime::InferenceView::IsMock() const noexcept {
  return ConstInferenceView{*this}.IsMock();
}

// ---- ConstCatalogView ----

std::vector<ModelInfo> ModelRuntime::ConstCatalogView::AvailableModels() const {
  return impl_ != nullptr ? impl_->AvailableModels() : std::vector<ModelInfo>{};
}

std::vector<ProviderStatus> ModelRuntime::ConstCatalogView::ProviderStatuses()
    const {
  return impl_ != nullptr ? impl_->ProviderStatuses()
                          : std::vector<ProviderStatus>{};
}

std::optional<ProviderStatus> ModelRuntime::ConstCatalogView::FindProvider(
    std::string_view name) const {
  return impl_ != nullptr ? impl_->FindProvider(name) : std::nullopt;
}

std::vector<std::string> ModelRuntime::ConstCatalogView::Diagnostics() const {
  return impl_ != nullptr ? impl_->diagnostics : std::vector<std::string>{};
}

std::string ModelRuntime::ConstCatalogView::DefaultModel() const {
  if (impl_ == nullptr) {
    return {};
  }
  if (!impl_->config.default_model.empty()) {
    return impl_->config.default_model;
  }
  if (!impl_->active_model.empty()) {
    if (impl_->is_mock || impl_->active_provider.empty()) {
      return impl_->active_model;
    }
    return impl_->active_provider + "/" + impl_->active_model;
  }
  return {};
}

std::optional<ModelInfo> ModelRuntime::ConstCatalogView::ResolveModel(
    std::string_view spec) const {
  return impl_ != nullptr ? impl_->ResolveModelInfo(spec) : std::nullopt;
}

pike::Status ModelRuntime::ConstCatalogView::ValidateModel(
    std::string_view spec) const {
  return impl_ != nullptr
             ? impl_->ValidateModelSpec(spec)
             : pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
}

ProviderWireInfo ModelRuntime::ConstCatalogView::ResolveWireInfo(
    std::string_view provider) const {
  return impl_ != nullptr ? impl_->ResolveWireInfo(provider)
                          : ProviderWireInfo{};
}

std::string ModelRuntime::ConstCatalogView::ExtractProviderPrefix(
    std::string_view spec) const {
  return impl_ != nullptr ? impl_->ExtractProviderPrefix(spec) : std::string{};
}

PromptCacheScope ModelRuntime::ConstCatalogView::PromptCacheScopeFor(
    std::string_view spec, std::string_view provider_hint) const {
  return impl_ != nullptr ? impl_->PromptCacheScopeFor(spec, provider_hint)
                          : PromptCacheScope::kPrefix;
}

std::vector<ThinkingLevel>
ModelRuntime::ConstCatalogView::AvailableThinkingLevels(
    std::string_view model) const {
  return pike::ai::AvailableThinkingLevels(ResolveModel(model));
}

std::vector<ModelInfo> ModelRuntime::ConstCatalogView::FilterModels(
    std::string_view query) const {
  return FuzzyFilterModels(AvailableModels(), query);
}

bool ModelRuntime::ConstCatalogView::HasReadyProvider() const noexcept {
  if (impl_ == nullptr) {
    return false;
  }
  if (impl_->is_mock) {
    return true;
  }
  for (const ProviderStatus& st : impl_->ProviderStatuses()) {
    if (st.ready) {
      return true;
    }
  }
  return false;
}

bool ModelRuntime::ConstCatalogView::IsOffline() const noexcept {
  return impl_ != nullptr && (impl_->is_mock || impl_->config.offline);
}

bool ModelRuntime::ConstCatalogView::HasProviderCache(
    std::string_view provider) const {
  return impl_ != nullptr && impl_->catalog.has_value() &&
         impl_->catalog->HasProviderCache(provider);
}

bool ModelRuntime::ConstCatalogView::IsProviderCacheStale(
    std::string_view provider) const {
  return impl_ == nullptr || !impl_->catalog.has_value() ||
         impl_->catalog->IsProviderCacheStale(provider);
}

CacheLoadReport ModelRuntime::ConstCatalogView::LastCacheLoadReport() const {
  return impl_ != nullptr ? impl_->last_cache_report : CacheLoadReport{};
}

pike::Result<ResolvedSelection>
ModelRuntime::ConstCatalogView::ResolveSelection(
    const SelectionSpec& spec) const {
  return impl_ != nullptr
             ? impl_->ResolveSelection(spec)
             : pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
}

std::vector<ScopedModel> ModelRuntime::ConstCatalogView::ScopedModels() const {
  return impl_ != nullptr ? impl_->scoped_models : std::vector<ScopedModel>{};
}

std::optional<ModelCyclePlan> ModelRuntime::ConstCatalogView::PlanModelCycle(
    std::string_view active_model, ThinkingLevel active_thinking,
    bool backward) const {
  return impl_ != nullptr
             ? impl_->PlanModelCycle(active_model, active_thinking, backward)
             : std::nullopt;
}

std::optional<ThinkingLevel> ModelRuntime::ConstCatalogView::PlanThinkingCycle(
    std::string_view active_model, ThinkingLevel active_thinking) const {
  return impl_ != nullptr
             ? impl_->PlanThinkingCycle(active_model, active_thinking)
             : std::nullopt;
}

// ---- CatalogView ----

std::vector<ModelInfo> ModelRuntime::CatalogView::AvailableModels() const {
  return ConstCatalogView{*this}.AvailableModels();
}

std::vector<ProviderStatus> ModelRuntime::CatalogView::ProviderStatuses()
    const {
  return ConstCatalogView{*this}.ProviderStatuses();
}

std::optional<ProviderStatus> ModelRuntime::CatalogView::FindProvider(
    std::string_view name) const {
  return ConstCatalogView{*this}.FindProvider(name);
}

std::vector<std::string> ModelRuntime::CatalogView::Diagnostics() const {
  return ConstCatalogView{*this}.Diagnostics();
}

std::string ModelRuntime::CatalogView::DefaultModel() const {
  return ConstCatalogView{*this}.DefaultModel();
}

std::optional<ModelInfo> ModelRuntime::CatalogView::ResolveModel(
    std::string_view spec) const {
  return ConstCatalogView{*this}.ResolveModel(spec);
}

pike::Status ModelRuntime::CatalogView::ValidateModel(
    std::string_view spec) const {
  return ConstCatalogView{*this}.ValidateModel(spec);
}

ProviderWireInfo ModelRuntime::CatalogView::ResolveWireInfo(
    std::string_view provider) const {
  return ConstCatalogView{*this}.ResolveWireInfo(provider);
}

std::string ModelRuntime::CatalogView::ExtractProviderPrefix(
    std::string_view spec) const {
  return ConstCatalogView{*this}.ExtractProviderPrefix(spec);
}

PromptCacheScope ModelRuntime::CatalogView::PromptCacheScopeFor(
    std::string_view spec, std::string_view provider_hint) const {
  return ConstCatalogView{*this}.PromptCacheScopeFor(spec, provider_hint);
}

std::vector<ThinkingLevel> ModelRuntime::CatalogView::AvailableThinkingLevels(
    std::string_view model) const {
  return ConstCatalogView{*this}.AvailableThinkingLevels(model);
}

std::vector<ModelInfo> ModelRuntime::CatalogView::FilterModels(
    std::string_view query) const {
  return ConstCatalogView{*this}.FilterModels(query);
}

bool ModelRuntime::CatalogView::HasReadyProvider() const noexcept {
  return ConstCatalogView{*this}.HasReadyProvider();
}

bool ModelRuntime::CatalogView::IsOffline() const noexcept {
  return ConstCatalogView{*this}.IsOffline();
}

bool ModelRuntime::CatalogView::HasProviderCache(
    std::string_view provider) const {
  return ConstCatalogView{*this}.HasProviderCache(provider);
}

bool ModelRuntime::CatalogView::IsProviderCacheStale(
    std::string_view provider) const {
  return ConstCatalogView{*this}.IsProviderCacheStale(provider);
}

CacheLoadReport ModelRuntime::CatalogView::LastCacheLoadReport() const {
  return ConstCatalogView{*this}.LastCacheLoadReport();
}

pike::Result<std::optional<ModelInfo>> ModelRuntime::CatalogView::SelectModel(
    std::string_view spec) const {
  return impl_ != nullptr
             ? impl_->SelectModelSpec(spec)
             : pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
}

pike::Result<ResolvedSelection> ModelRuntime::CatalogView::ResolveSelection(
    const SelectionSpec& spec) const {
  return ConstCatalogView{*this}.ResolveSelection(spec);
}

std::vector<ScopedModel> ModelRuntime::CatalogView::ScopedModels() const {
  return ConstCatalogView{*this}.ScopedModels();
}

void ModelRuntime::CatalogView::SetScopedModels(
    std::vector<ScopedModel> scoped) const {
  if (impl_ == nullptr) {
    return;
  }
  impl_->scoped_models = std::move(scoped);
  impl_->user_overrode_scoped_models = true;
}

std::optional<ModelCyclePlan> ModelRuntime::CatalogView::PlanModelCycle(
    std::string_view active_model, ThinkingLevel active_thinking,
    bool backward) const {
  return ConstCatalogView{*this}.PlanModelCycle(active_model, active_thinking,
                                                backward);
}

std::optional<ThinkingLevel> ModelRuntime::CatalogView::PlanThinkingCycle(
    std::string_view active_model, ThinkingLevel active_thinking) const {
  return ConstCatalogView{*this}.PlanThinkingCycle(active_model,
                                                   active_thinking);
}

pike::Task<pike::Result<CatalogRefreshReport>>
ModelRuntime::CatalogView::Refresh(CatalogRefreshOptions options,
                                   pike::CancelToken token) const {
  if (impl_ == nullptr) {
    return MakeNullRuntimeTask<pike::Result<CatalogRefreshReport>>();
  }
  return RunRefreshTask(impl_->lifetime.Weak(), std::move(options),
                        std::move(token));
}

pike::Task<pike::Status> ModelRuntime::CatalogView::PrepareForExecution(
    ExecCatalogOptions options, pike::CancelToken token) const {
  if (impl_ == nullptr) {
    return MakeNullRuntimeTask<pike::Status>();
  }
  return RunPrepareForExecutionTask(impl_->lifetime.Weak(), std::move(options),
                                    std::move(token));
}

// ---- ProviderAdminView ----

pike::Task<pike::Result<ProviderProbeResult>>
ModelRuntime::ProviderAdminView::Probe(ProbeTarget target, ProbeOptions options,
                                       pike::CancelToken token) const {
  if (impl_ == nullptr) {
    return MakeNullRuntimeTask<pike::Result<ProviderProbeResult>>();
  }
  return RunProbeTask(impl_->lifetime.Weak(), std::move(target),
                      std::move(options), std::move(token));
}

pike::Result<AddProviderResult> ModelRuntime::ProviderAdminView::Add(
    const AddProviderRequest& request) const {
  if (impl_ == nullptr) {
    return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  }
  PIKE_TRY(impl_->RequireDiskBacked("Add"));
  PIKE_ASSIGN_OR_RETURN(AddProviderResult res,
                        detail::PersistAddProvider(impl_->disk_dirs, request));
  PIKE_TRY(impl_->ReloadFromDisk(/*reload_cache=*/false));
  impl_->BroadcastCatalogUpdated();
  return res;
}

pike::Result<LoginProviderResult> ModelRuntime::ProviderAdminView::Login(
    std::string_view name, std::string_view api_key) const {
  if (impl_ == nullptr) {
    return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  }
  PIKE_TRY(impl_->RequireDiskBacked("Login"));
  PIKE_ASSIGN_OR_RETURN(
      std::string creds_path,
      detail::PersistLoginProvider(impl_->disk_dirs,
                                   impl_->open_options.project_trusted, name,
                                   api_key));
  PIKE_TRY(impl_->ReloadFromDisk(/*reload_cache=*/false));
  const auto status = impl_->FindProvider(name);
  LoginProviderResult res{
      .name = std::string{name},
      .credentials_path = std::move(creds_path),
      .ready = status.has_value() && status->ready,
  };
  impl_->BroadcastCatalogUpdated();
  return res;
}

pike::Result<bool> ModelRuntime::ProviderAdminView::Logout(
    std::string_view name) const {
  if (impl_ == nullptr) {
    return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  }
  PIKE_TRY(impl_->RequireDiskBacked("Logout"));
  PIKE_ASSIGN_OR_RETURN(const bool removed,
                        detail::PersistLogoutProvider(impl_->disk_dirs, name));
  if (removed) {
    PIKE_TRY(impl_->ReloadFromDisk(/*reload_cache=*/false));
    impl_->BroadcastCatalogUpdated();
  }
  return removed;
}

pike::Result<RemoveProviderResult> ModelRuntime::ProviderAdminView::Remove(
    std::string_view name) const {
  if (impl_ == nullptr) {
    return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  }
  PIKE_TRY(impl_->RequireDiskBacked("Remove"));
  PIKE_ASSIGN_OR_RETURN(RemoveProviderResult res,
                        detail::PersistRemoveProvider(impl_->disk_dirs, name));
  if (res.removed_config || res.removed_credential) {
    PIKE_TRY(impl_->ReloadFromDisk(/*reload_cache=*/false));
    impl_->BroadcastCatalogUpdated();
  }
  return res;
}

pike::Task<pike::Result<ReloadReport>> ModelRuntime::ProviderAdminView::Reload(
    ReloadOptions options, pike::CancelToken token) const {
  if (impl_ == nullptr) {
    return MakeNullRuntimeTask<pike::Result<ReloadReport>>();
  }
  return RunReloadTask(impl_->lifetime.Weak(), std::move(options),
                       std::move(token));
}

CatalogSubscription ModelRuntime::CatalogView::SubscribeUpdated(
    std::function<void()> callback) const {
  if (impl_ == nullptr || !callback) {
    return {};
  }
  const std::uint64_t id = impl_->next_subscriber_id++;
  impl_->subscribers.emplace(id, std::move(callback));
  const auto weak = impl_->lifetime.Weak();
  return CatalogSubscription{
      [weak](std::uint64_t sub_id) {
        if (auto* owner = weak.Get()) {
          owner->subscribers.erase(sub_id);
        }
      },
      id,
  };
}

}  // namespace pike::ai
