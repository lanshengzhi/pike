#include "pike/ai/ModelRouter.hpp"

#include "AdapterCommon.hpp"
#include "CatalogParser.hpp"
#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/GeminiAdapter.hpp"
#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
#include "pike/ai/OpenAiResponsesAdapter.hpp"

#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::ai {
namespace {

using detail::ToLowerAscii;
using detail::TrimAscii;

bool IsAllAsciiDigits(std::string_view s) noexcept {
  if (s.empty()) {
    return false;
  }
  for (const char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  return true;
}

std::string ReadEnvNonEmpty(const char* name) {
  if (name == nullptr || *name == '\0') {
    return {};
  }
  const char* val = std::getenv(name);
  return (val != nullptr && *val != '\0') ? std::string{val} : std::string{};
}

ModelCatalog::Config ToCatalogConfig(const ModelRouter::Config& cfg) {
  return ModelCatalog::Config{
      .providers = cfg.providers,
      .stored_api_keys = cfg.stored_api_keys,
      .declared_models = cfg.declared_models,
      .cache_path = cfg.cache_path,
      .cache_ttl = cfg.cache_ttl,
      .clock = cfg.clock,
  };
}

}  // namespace

std::string_view ProviderProtocolName(ProviderProtocol protocol) noexcept {
  switch (protocol) {
    case ProviderProtocol::kAnthropicMessages:
      return "anthropic_messages";
    case ProviderProtocol::kOpenAiResponses:
      return "openai_responses";
    case ProviderProtocol::kGeminiGenerateContent:
      return "gemini_generate_content";
    case ProviderProtocol::kOpenAiChatCompletions:
      return "openai_chat_completions";
  }
  return "anthropic_messages";
}

std::optional<ProviderProtocol> ParseProviderProtocol(
    std::string_view value) noexcept {
  if (value == "anthropic_messages") {
    return ProviderProtocol::kAnthropicMessages;
  }
  if (value == "openai_responses") {
    return ProviderProtocol::kOpenAiResponses;
  }
  if (value == "gemini_generate_content") {
    return ProviderProtocol::kGeminiGenerateContent;
  }
  if (value == "openai_chat_completions") {
    return ProviderProtocol::kOpenAiChatCompletions;
  }
  return std::nullopt;
}

bool IsBuiltinProvider(std::string_view name) noexcept {
  return FindProviderPreset(name) != nullptr;
}

std::string_view ProviderAuthSourceName(ProviderAuthSource source) noexcept {
  switch (source) {
    case ProviderAuthSource::kMissing:
      return "missing";
    case ProviderAuthSource::kDirect:
      return "direct";
    case ProviderAuthSource::kEnv:
      return "env";
    case ProviderAuthSource::kStored:
      return "stored";
    case ProviderAuthSource::kHeader:
      return "header";
    case ProviderAuthSource::kLoopback:
      return "loopback";
  }
  return "missing";
}

bool IsLoopbackUrl(std::string_view url) noexcept {
  const std::string_view trimmed = TrimAscii(url);
  std::string_view rest;
  if (trimmed.size() >= 7 &&
      ai_detail::EqualsIgnoreCase(trimmed.substr(0, 7), "http://")) {
    rest = trimmed.substr(7);
  } else if (trimmed.size() >= 8 &&
             ai_detail::EqualsIgnoreCase(trimmed.substr(0, 8), "https://")) {
    rest = trimmed.substr(8);
  } else {
    return false;
  }

  const std::size_t auth_end = rest.find_first_of("/?#");
  std::string_view authority =
      auth_end == std::string_view::npos ? rest : rest.substr(0, auth_end);
  if (const std::size_t at_pos = authority.rfind('@');
      at_pos != std::string_view::npos) {
    authority = authority.substr(at_pos + 1);
  }
  if (authority.empty()) {
    return false;
  }

  if (authority.front() == '[') {
    const std::size_t close_bracket = authority.find(']');
    if (close_bracket == std::string_view::npos) {
      return false;
    }
    const std::string_view ipv6_host = authority.substr(1, close_bracket - 1);
    const std::string_view after_bracket = authority.substr(close_bracket + 1);
    if (!after_bracket.empty() &&
        (after_bracket.front() != ':' ||
         !IsAllAsciiDigits(after_bracket.substr(1)))) {
      return false;
    }
    return ipv6_host == "::1";
  }

  std::string_view host = authority;
  if (const std::size_t colon = authority.find(':');
      colon != std::string_view::npos) {
    host = authority.substr(0, colon);
    if (!IsAllAsciiDigits(authority.substr(colon + 1))) {
      return false;
    }
  }
  return ai_detail::EqualsIgnoreCase(host, "localhost") || host == "127.0.0.1";
}

bool HasExplicitAuthHeader(
    const std::map<std::string, std::string>& extra_headers) noexcept {
  for (const auto& [name, value] : extra_headers) {
    if (TrimAscii(value).empty()) {
      continue;
    }
    if (ai_detail::EqualsIgnoreCase(name, "authorization") ||
        ai_detail::EqualsIgnoreCase(name, "x-api-key") ||
        ai_detail::EqualsIgnoreCase(name, "x-goog-api-key") ||
        ai_detail::EqualsIgnoreCase(name, "api-key")) {
      return true;
    }
  }
  return false;
}

ProviderAuthResolution ResolveProviderAuth(std::string_view provider_name,
                                           const ProviderRouteConfig& route) {
  if (!route.api_key.empty()) {
    return ProviderAuthResolution{
        .api_key = route.api_key,
        .required = true,
        .source = ProviderAuthSource::kDirect,
    };
  }

  const ProviderPreset* preset = FindProviderPreset(provider_name);
  const std::string primary_env =
      !route.api_key_env.empty() ? route.api_key_env
      : (preset != nullptr && !preset->primary_api_key_env.empty())
          ? std::string{preset->primary_api_key_env}
          : std::string{};
  const bool has_fallback_env = preset != nullptr &&
                                !preset->fallback_api_key_env.empty() &&
                                primary_env == preset->primary_api_key_env;

  if (!primary_env.empty()) {
    const std::string from_primary = ReadEnvNonEmpty(primary_env.c_str());
    if (!from_primary.empty()) {
      return ProviderAuthResolution{
          .api_key = from_primary,
          .required = true,
          .source = ProviderAuthSource::kEnv,
      };
    }
    if (has_fallback_env) {
      const std::string fallback_name{preset->fallback_api_key_env};
      const std::string fallback = ReadEnvNonEmpty(fallback_name.c_str());
      if (!fallback.empty()) {
        return ProviderAuthResolution{
            .api_key = fallback,
            .required = true,
            .source = ProviderAuthSource::kEnv,
        };
      }
    }
  }

  if (!route.stored_api_key.empty()) {
    return ProviderAuthResolution{
        .api_key = route.stored_api_key,
        .required = true,
        .source = ProviderAuthSource::kStored,
    };
  }

  if (HasExplicitAuthHeader(route.extra_headers)) {
    return ProviderAuthResolution{
        .api_key = {},
        .required = false,
        .source = ProviderAuthSource::kHeader,
    };
  }

  const std::string_view effective_base =
      route.base_url.empty() ? DefaultBaseUrlForProtocol(route.protocol)
                             : std::string_view{route.base_url};
  if (route.api_key_env.empty() && IsLoopbackUrl(effective_base)) {
    return ProviderAuthResolution{
        .api_key = {},
        .required = false,
        .source = ProviderAuthSource::kLoopback,
    };
  }

  std::string hint;
  if (!primary_env.empty()) {
    hint = "Missing API key for provider '" + std::string{provider_name} +
           "': set " + primary_env;
    if (has_fallback_env) {
      hint += " or ";
      hint += preset->fallback_api_key_env;
    }
    hint +=
        " in the environment or store a credential with 'pike provider "
        "login " +
        std::string{provider_name} + "'";
  } else {
    hint = "Missing API key for provider '" + std::string{provider_name} +
           "': configure providers." + std::string{provider_name} +
           ".api_key_env in config.json or store a credential with 'pike "
           "provider login " +
           std::string{provider_name} + "'";
  }
  return ProviderAuthResolution{
      .api_key = {},
      .required = true,
      .source = ProviderAuthSource::kMissing,
      .missing_hint = std::move(hint),
  };
}

struct ModelRouter::Impl {
  struct ResolvedRoute {
    std::string provider{};
    std::string bare_model{};
    std::optional<ModelInfo> model_info{};
  };

  Impl(pike::HttpClient& http_ref, Config cfg)
      : http(http_ref), catalog(http_ref, ToCatalogConfig(cfg)) {
    ApplyConfig(std::move(cfg), /*is_initial=*/true);
  }

  void ApplyConfig(Config cfg, bool is_initial) {
    config = std::move(cfg);
    if (!is_initial) {
      catalog.UpdateConfig(ToCatalogConfig(config));
    }
    if (config.auto_load_cache && !config.cache_path.empty()) {
      last_cache_report = catalog.LoadCache();
    }

    default_provider = config.default_provider;
    active_provider.clear();
    active_model.clear();

    if (!config.default_model.empty()) {
      if (const auto r =
              ResolveRouteExplicit(config.default_model, default_provider);
          r.has_value()) {
        if (config.default_provider.empty()) {
          default_provider = r->provider;
        }
        active_provider = r->provider;
        active_model = r->bare_model;
        return;
      }
    }

    const std::vector<ModelInfo> ready_models = catalog.ReadyModels();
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

  [[nodiscard]] bool HasKnownProvider(std::string_view provider_name) const {
    return catalog.EffectiveRoute(provider_name).has_value();
  }

  [[nodiscard]] bool IsProviderReadyOrConfigured(
      std::string_view provider_name) const {
    if (config.providers.contains(std::string{provider_name})) {
      return true;
    }
    if (const auto st = catalog.FindProviderStatus(provider_name);
        st.has_value()) {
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

  pike::Result<ResolvedRoute> ResolveRoute(std::string_view spec) const {
    if (spec.empty()) {
      if (!active_provider.empty() && !active_model.empty()) {
        const std::string fallback = active_provider + "/" + active_model;
        return ResolveRouteExplicit(fallback, active_provider);
      }
      if (!active_model.empty()) {
        return ResolveRouteExplicit(active_model, active_provider);
      }
      if (!active_provider.empty()) {
        if (const auto route = catalog.EffectiveRoute(active_provider);
            route.has_value()) {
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

  pike::Result<ResolvedRoute> ResolveRouteExplicit(
      std::string_view effective, std::string_view preferred_provider) const {
    if (effective.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "ModelRouter requires a non-empty model id");
    }

    // 1. Check explicit `<provider>/<model>` prefix against all configured
    // providers and built-in Provider Presets (longest provider name wins).
    const std::string lower_spec = ToLowerAscii(effective);
    std::string matched_provider;
    std::string remainder;
    for (const std::string& prov_name : KnownProviderNames()) {
      const std::string prefix = ToLowerAscii(prov_name) + "/";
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
      return ResolvedRoute{
          .provider = matched_provider,
          .bare_model = remainder,
          .model_info =
              catalog.ResolveModelWithHeuristics(matched_provider, remainder),
      };
    }

    // 2. Match bare model id against ready catalog entries (preferring
    // preferred_provider when multiple providers expose the same bare id).
    const std::vector<ModelInfo> ready_models = catalog.ReadyModels();
    const ModelInfo* first_match = nullptr;
    for (const ModelInfo& m : ready_models) {
      if (ToLowerAscii(m.id) == lower_spec) {
        if (ToLowerAscii(m.provider) == ToLowerAscii(preferred_provider)) {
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
    auto try_infer =
        [&](std::string_view prov) -> std::optional<ResolvedRoute> {
      if (preferred_provider == prov || IsProviderReadyOrConfigured(prov)) {
        return ResolvedRoute{
            .provider = std::string{prov},
            .bare_model = std::string{effective},
            .model_info = catalog.ResolveModelWithHeuristics(prov, effective),
        };
      }
      return std::nullopt;
    };
    if (lower_spec.starts_with("claude-")) {
      if (auto r = try_infer("anthropic"); r.has_value()) {
        return *r;
      }
    }
    if (lower_spec.starts_with("gpt-") || lower_spec.starts_with("o1") ||
        lower_spec.starts_with("o3") || lower_spec.starts_with("o4") ||
        lower_spec.starts_with("codex-")) {
      if (auto r = try_infer("openai"); r.has_value()) {
        return *r;
      }
    }
    if (lower_spec.starts_with("gemini-")) {
      if (auto r = try_infer("gemini"); r.has_value()) {
        return *r;
      }
    }

    // 4. If `effective` has a `<unknown_provider>/<model>` slash and doesn't
    // match any configured provider or preset, fail with actionable error
    // unless preferred_provider is an aggregator like `openrouter`.
    if (effective.find('/') != std::string_view::npos) {
      if (preferred_provider == "openrouter" &&
          HasKnownProvider("openrouter")) {
        return ResolvedRoute{
            .provider = "openrouter",
            .bare_model = std::string{effective},
            .model_info =
                catalog.ResolveModelWithHeuristics("openrouter", effective),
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
      return ResolvedRoute{
          .provider = std::string{preferred_provider},
          .bare_model = std::string{effective},
          .model_info =
              catalog.ResolveModelWithHeuristics(preferred_provider, effective),
      };
    }

    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Cannot route model '" + std::string{effective} + "'");
  }

  pike::Result<std::unique_ptr<ProviderAdapter>> BuildAdapter(
      const ResolvedRoute& resolved) {
    const auto route_opt = catalog.EffectiveRoute(resolved.provider);
    if (!route_opt.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kNotFound,
          "Provider '" + resolved.provider + "' is not configured");
    }
    const ProviderRouteConfig& route = *route_opt;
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
            ? std::string{DefaultBaseUrlForProtocol(route.protocol)}
            : route.base_url;

    switch (route.protocol) {
      case ProviderProtocol::kAnthropicMessages:
        return std::make_unique<AnthropicAdapter>(
            http, AnthropicAdapter::Config{
                      .base_url = effective_base_url,
                      .api_key = auth.api_key,
                      .require_api_key = auth.required,
                      .extra_headers = route.extra_headers,
                      .pricing = pricing,
                  });
      case ProviderProtocol::kOpenAiResponses:
        return std::make_unique<OpenAiResponsesAdapter>(
            http, OpenAiResponsesAdapter::Config{
                      .base_url = effective_base_url,
                      .api_key = auth.api_key,
                      .require_api_key = auth.required,
                      .extra_headers = route.extra_headers,
                      .pricing = pricing,
                  });
      case ProviderProtocol::kGeminiGenerateContent:
        return std::make_unique<GeminiAdapter>(
            http, GeminiAdapter::Config{
                      .base_url = effective_base_url,
                      .api_key = auth.api_key,
                      .require_api_key = auth.required,
                      .extra_headers = route.extra_headers,
                      .pricing = pricing,
                  });
      case ProviderProtocol::kOpenAiChatCompletions:
        return std::make_unique<OpenAiCompatAdapter>(
            http, OpenAiCompatAdapter::Config{
                      .provider_name = resolved.provider,
                      .base_url = effective_base_url,
                      .api_key = auth.api_key,
                      .require_api_key = auth.required,
                      .extra_headers = route.extra_headers,
                      .pricing = pricing,
                  });
    }
    return pike::Fail(pike::ErrorCode::kInternal, "Unhandled ProviderProtocol");
  }

  pike::HttpClient& http;
  Config config{};
  ModelCatalog catalog;
  CacheLoadReport last_cache_report{};
  std::string default_provider{};
  std::string active_provider{};
  std::string active_model{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
  std::unordered_map<pike::OpId, std::shared_ptr<ProviderAdapter>> in_flight{};

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    *alive = false;
    auto copy = std::move(in_flight);
    in_flight.clear();
    for (auto& [op, adapter] : copy) {
      if (adapter != nullptr) {
        (void)adapter->Cancel(op);
      }
    }
  }
};

ModelRouter::ModelRouter(pike::HttpClient& http, Config config)
    : impl_(std::make_unique<Impl>(http, std::move(config))) {}

ModelRouter::ModelRouter(pike::HttpClient& http)
    : ModelRouter(http, Config{}) {}

ModelRouter::~ModelRouter() = default;
ModelRouter::ModelRouter(ModelRouter&&) noexcept = default;
ModelRouter& ModelRouter::operator=(ModelRouter&&) noexcept = default;

void ModelRouter::ReloadConfig(Config config) {
  impl_->ApplyConfig(std::move(config), /*is_initial=*/false);
}

const ModelCatalog& ModelRouter::Catalog() const noexcept {
  return impl_->catalog;
}

ModelCatalog& ModelRouter::Catalog() noexcept { return impl_->catalog; }

std::vector<ProviderStatus> ModelRouter::ProviderStatuses() const {
  return impl_->catalog.ProviderStatuses();
}

bool ModelRouter::HasProviderCache(std::string_view provider_name) const {
  return impl_->catalog.HasProviderCache(provider_name);
}

bool ModelRouter::IsProviderCacheStale(std::string_view provider_name) const {
  return impl_->catalog.IsProviderCacheStale(provider_name);
}

CacheLoadReport ModelRouter::LoadCatalogCache() {
  impl_->last_cache_report = impl_->catalog.LoadCache();
  return impl_->last_cache_report;
}

const CacheLoadReport& ModelRouter::LastCacheLoadReport() const noexcept {
  return impl_->last_cache_report;
}

std::vector<ModelInfo> ModelRouter::AvailableModels() const {
  return impl_->catalog.ReadyModels();
}

std::string_view ModelRouter::ActiveProvider() const noexcept {
  return impl_->active_provider;
}

std::string_view ModelRouter::ActiveModel() const noexcept {
  return impl_->active_model;
}

pike::Result<pike::OpId> ModelRouter::StartStream(
    const InferenceRequest& request, EventCallback on_event,
    CompletionCallback on_complete) {
  PIKE_ASSIGN_OR_RETURN(const Impl::ResolvedRoute resolved,
                        impl_->ResolveRoute(request.model));
  PIKE_ASSIGN_OR_RETURN(std::unique_ptr<ProviderAdapter> sub_unique,
                        impl_->BuildAdapter(resolved));
  std::shared_ptr<ProviderAdapter> sub = std::move(sub_unique);

  InferenceRequest routed = request;
  routed.model = resolved.bare_model;
  if (resolved.model_info.has_value()) {
    routed.thinking = ClampThinkingLevel(routed.thinking,
                                         resolved.model_info->reasoning_levels);
  }

  const std::shared_ptr<bool> is_alive = impl_->alive;
  Impl* raw_impl = impl_.get();
  auto done_flag = std::make_shared<bool>(false);
  auto op_holder = std::make_shared<pike::OpId>(0);

  auto started =
      sub->StartStream(routed, std::move(on_event),
                       [raw_impl, is_alive, sub, done_flag, op_holder,
                        cb = std::move(on_complete)](pike::Status st) mutable {
                         *done_flag = true;
                         if (*is_alive && *op_holder != 0) {
                           raw_impl->in_flight.erase(*op_holder);
                         }
                         if (cb) {
                           cb(std::move(st));
                         }
                       });

  if (!started.has_value()) {
    return std::unexpected(std::move(started.error()));
  }
  *op_holder = *started;
  if (!*done_flag) {
    impl_->in_flight.emplace(*started, std::move(sub));
  }
  return *started;
}

bool ModelRouter::Cancel(pike::OpId op) {
  const auto it = impl_->in_flight.find(op);
  if (it == impl_->in_flight.end()) {
    return false;
  }
  std::shared_ptr<ProviderAdapter> sub = it->second;
  impl_->in_flight.erase(it);
  return sub != nullptr && sub->Cancel(op);
}

pike::Result<void> ModelRouter::ValidateModel(std::string_view model) const {
  PIKE_ASSIGN_OR_RETURN(const auto resolved, impl_->ResolveRoute(model));
  (void)resolved;
  return pike::Ok();
}

pike::Result<void> ModelRouter::SelectModel(std::string_view model) {
  PIKE_ASSIGN_OR_RETURN(const Impl::ResolvedRoute resolved,
                        impl_->ResolveRoute(model));
  impl_->active_provider = resolved.provider;
  impl_->active_model = resolved.bare_model;
  return pike::Ok();
}

std::optional<ModelInfo> ModelRouter::ResolveModel(
    std::string_view model) const {
  const auto resolved = impl_->ResolveRoute(model);
  if (!resolved.has_value()) {
    return std::nullopt;
  }
  return resolved->model_info;
}

std::vector<ModelInfo> ModelRouter::CatalogModels() const {
  return impl_->catalog.ReadyModels();
}

pike::AsyncOp ModelRouter::StartRefreshCatalog(
    CatalogRefreshCallback on_complete) {
  return impl_->catalog.StartRefreshAll(
      [cb = std::move(on_complete)](
          pike::Result<CatalogRefreshReport> report) mutable {
        if (!cb) {
          return;
        }
        if (!report.has_value()) {
          cb(std::unexpected(std::move(report.error())));
          return;
        }
        cb(std::move(report->models));
      },
      CatalogRefreshOptions{.force_refresh = true, .save_cache = true});
}

pike::AsyncOp ModelRouter::StartRefreshCatalog(
    ModelCatalog::RefreshCallback on_complete, CatalogRefreshOptions options) {
  return impl_->catalog.StartRefreshAll(std::move(on_complete), options);
}

pike::AsyncOp ModelRouter::StartRefreshProvider(
    std::string_view provider_name, ModelCatalog::RefreshCallback on_complete,
    CatalogRefreshOptions options) {
  return impl_->catalog.StartRefreshProvider(provider_name,
                                             std::move(on_complete), options);
}

}  // namespace pike::ai
