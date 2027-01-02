#include "pike/ai/ModelRuntime.hpp"

#include "AiInternal.hpp"
#include "pike/ai/OAuthLogin.hpp"
#include "pike/ai/internal/ModelRuntimeTimerHooks.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/OAuthUtils.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::ai {
namespace runtime_detail {

struct ResolvedDiskDirs {
  std::string cwd{}, config_dir{}, data_dir{}, state_dir{};
};

struct LoadedDiskState {
  RuntimeConfig runtime_config{};
  std::vector<std::string> settings_diagnostics{};
  std::string api_key_override_target{};
};

OAuthCredentialData ToOAuthCredentialData(
    const pike::config::ProviderCredential& cred) {
  return OAuthCredentialData{
      .access_token = cred.access_token,
      .refresh_token = cred.refresh_token,
      .expires_at_unix_sec = cred.expires_at_unix_sec,
      .token_endpoint = cred.token_endpoint,
      .client_id = cred.client_id,
      .scope = cred.scope,
      .account_id = cred.account_id,
      .is_subscription = cred.is_subscription,
  };
}

pike::config::ProviderCredential FromOAuthCredentialData(
    const OAuthCredentialData& oauth) {
  return pike::config::ProviderCredential{
      .auth_type = "oauth",
      .access_token = oauth.access_token,
      .refresh_token = oauth.refresh_token,
      .expires_at_unix_sec = oauth.expires_at_unix_sec,
      .token_endpoint = oauth.token_endpoint,
      .client_id = oauth.client_id,
      .scope = oauth.scope,
      .account_id = oauth.account_id,
      .is_subscription = oauth.is_subscription,
  };
}

pike::HttpRequest BuildOAuthRefreshHttpRequest(
    std::string_view provider_name, const OAuthCredentialData& oauth) {
  const std::string lower_ep = pike::ToLowerAscii(oauth.token_endpoint);
  const bool use_json = provider_name == "anthropic" ||
                        lower_ep.find("claude.com") != std::string::npos ||
                        lower_ep.find("anthropic.com") != std::string::npos;
  pike::HttpRequest req;
  req.method = "POST";
  req.url = oauth.token_endpoint;
  req.connect_timeout = std::chrono::seconds{10};
  req.total_timeout = std::chrono::seconds{30};
  req.record_trace = false;
  req.headers.push_back({"accept", "application/json"});
  if (use_json) {
    req.headers.push_back({"content-type", "application/json"});
    pike::json::Writer w;
    w.BeginObject();
    w.Field("grant_type", "refresh_token");
    w.Field("refresh_token", oauth.refresh_token);
    if (!oauth.client_id.empty()) w.Field("client_id", oauth.client_id);
    w.EndObject();
    req.body = w.Finish();
  } else {
    req.headers.push_back(
        {"content-type", "application/x-www-form-urlencoded"});
    std::string form = "grant_type=refresh_token&refresh_token=" +
                       pike::UrlEncode(oauth.refresh_token);
    if (!oauth.client_id.empty()) {
      form += "&client_id=" + pike::UrlEncode(oauth.client_id);
    }
    req.body = std::move(form);
  }
  return req;
}

pike::Result<OAuthCredentialData> ParseOAuthRefreshResponse(
    std::string_view provider_name, const OAuthCredentialData& prev,
    const pike::HttpResponse& resp, std::int64_t now_unix_sec) {
  if (resp.http_status < 200 || resp.http_status >= 300) {
    const std::string_view excerpt = pike::TrimAscii(resp.body).substr(0, 256);
    std::string message =
        "OAuth token refresh failed for provider '" +
        std::string{provider_name} + "' (HTTP " +
        std::to_string(resp.http_status) + ")" +
        (excerpt.empty() ? std::string{} : (": " + std::string{excerpt}));
    if (resp.http_status == 400 || resp.http_status == 401 ||
        resp.http_status == 403) {
      message = pike::StrCat({message, ". Sign in again with 'pike provider ",
                              "login ", provider_name, "', or remove the ",
                              "login with 'pike provider logout ",
                              provider_name, "' to use another key"});
    }
    return pike::Fail(pike::ErrorCode::kAuthError, std::move(message))
        .WithSysOrHttpCode(resp.http_status);
  }
  const auto doc = pike::json::ParseDoc(resp.body);
  if (!doc || !doc->Root().IsObject()) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      "OAuth token refresh for provider '" +
                          std::string{provider_name} +
                          "' returned invalid JSON");
  }
  const auto root = doc->Root();
  const auto access = root.GetString("access_token");
  if (!access || access->empty()) {
    return pike::Fail(pike::ErrorCode::kAuthError,
                      "OAuth token refresh response for provider '" +
                          std::string{provider_name} +
                          "' is missing access_token");
  }
  OAuthCredentialData next = prev;
  next.access_token = std::string{*access};
  if (const auto rt = root.GetString("refresh_token"); rt && !rt->empty()) {
    next.refresh_token = std::string{*rt};
  }
  if (const auto exp_in = root.GetInt64("expires_in"); exp_in && *exp_in > 0) {
    next.expires_at_unix_sec = now_unix_sec + *exp_in;
  } else if (const auto exp_at = root.GetInt64("expires_at");
             exp_at && *exp_at > 0) {
    next.expires_at_unix_sec = *exp_at;
  }
  if (const auto sc = root.GetString("scope"); sc && !sc->empty()) {
    next.scope = std::string{*sc};
  }
  return next;
}

bool IsOfflineEnv() noexcept {
  const char* raw = std::getenv("PIKE_OFFLINE");
  if (!raw || *raw == '\0') return false;
  const std::string l = pike::ToLowerAscii(pike::TrimAscii(raw));
  return l == "1" || l == "true" || l == "yes" || l == "on";
}

std::optional<ToolUpdateMode> ParseToolUpdateMode(std::string_view mode) {
  if (mode.empty()) return std::nullopt;
  if (mode == "changes") return ToolUpdateMode::kChanges;
  if (mode == "additions") return ToolUpdateMode::kAdditions;
  return ToolUpdateMode::kSnapshot;
}

ProviderCompat ConvertProviderCompat(
    const pike::config::ProviderCompatConfig& src) {
  return ProviderCompat{
      .max_tokens_field = src.max_tokens_field,
      .thinking_format = src.thinking_format,
      .supports_developer_role = src.supports_developer_role,
      .supports_store = src.supports_store,
      .supports_usage_in_streaming = src.supports_usage_in_streaming,
      .cache_control_format = src.cache_control_format,
      .force_adaptive_thinking = src.force_adaptive_thinking,
      .tool_updates = ParseToolUpdateMode(src.tool_updates),
  };
}

ThinkingBudgets ConvertThinkingBudgets(
    const pike::config::ThinkingBudgetsConfig& src) {
  return ThinkingBudgets{
      .minimal = src.minimal,
      .low = src.low,
      .medium = src.medium,
      .high = src.high,
  };
}

DeclaredModelEntry ConvertDeclaredModel(
    const pike::config::DeclaredModelConfig& src) {
  DeclaredModelEntry out{.id = src.id,
                         .name = src.name,
                         .context_window = src.context_window,
                         .max_output_tokens = src.max_output_tokens};
  for (const auto& s : src.input_modalities) {
    detail::PushUniqueModality(out.input_modalities, s);
  }
  if (src.reasoning_levels) {
    std::vector<ThinkingLevel> lvls;
    for (const auto& s : *src.reasoning_levels) {
      detail::PushUniqueReasoning(lvls, s);
    }
    detail::SortReasoningLevels(lvls);
    out.reasoning_levels = std::move(lvls);
  }
  if (src.pricing) {
    out.pricing = ModelPricing{
        .input_per_million = src.pricing->input_per_million,
        .output_per_million = src.pricing->output_per_million,
        .cache_read_per_million = src.pricing->cache_read_per_million,
        .cache_write_per_million = src.pricing->cache_write_per_million,
        .cache_write_1h_per_million = src.pricing->cache_write_1h_per_million};
  }
  if (src.prompt_cache && (src.prompt_cache->short_ttl_seconds.has_value() ||
                           src.prompt_cache->long_ttl_seconds.has_value())) {
    out.prompt_cache = PromptCacheMetadata{
        .short_ttl_seconds = src.prompt_cache->short_ttl_seconds,
        .long_ttl_seconds = src.prompt_cache->long_ttl_seconds,
    };
  }
  if (src.compat) {
    out.compat = ConvertProviderCompat(*src.compat);
  }
  return out;
}

std::optional<PromptCacheScope> GlobalPromptCacheScope(
    const pike::config::Settings& settings) {
  return settings.prompt_cache_scope
             ? ParsePromptCacheScope(*settings.prompt_cache_scope)
             : std::nullopt;
}

}  // namespace runtime_detail

RuntimeConfig RuntimeConfigFromSettings(
    const pike::config::Settings& settings,
    const std::map<std::string, pike::config::ProviderCredential>&
        credentials) {
  using namespace runtime_detail;
  RuntimeConfig cfg{};
  for (const auto& [name, cred] : credentials) {
    if (cred.IsOAuth() && !cred.access_token.empty()) {
      cfg.stored_oauth_credentials.emplace(name, ToOAuthCredentialData(cred));
      cfg.stored_api_keys.emplace(name, cred.access_token);
    } else if (!cred.api_key.empty()) {
      cfg.stored_api_keys.emplace(name, cred.api_key);
    }
  }
  const auto global_cache_scope = GlobalPromptCacheScope(settings);
  auto default_scope_for = [&](std::optional<ProviderProtocol> proto) {
    return global_cache_scope.value_or(DefaultPromptCacheScope(proto));
  };
  for (const auto& [name, ep] : settings.providers) {
    const auto proto = ParseProviderProtocol(ep.protocol);
    const PromptCacheScope proto_default = default_scope_for(proto);
    const auto scope = ep.prompt_cache_scope
                           ? ParsePromptCacheScope(*ep.prompt_cache_scope)
                                 .value_or(proto_default)
                           : proto_default;
    ProviderRouteConfig route{
        .protocol = proto,
        .protocol_name =
            proto ? std::string{ProviderProtocolName(*proto)} : ep.protocol,
        .base_url = ep.base_url,
        .api_key_env = ep.api_key_env,
        .extra_headers = ep.extra_headers,
        .prompt_cache_scope = scope,
        .prompt_cache_scope_configured =
            ep.prompt_cache_scope || global_cache_scope,
        .compat =
            ep.compat ? ConvertProviderCompat(*ep.compat) : ProviderCompat{}};
    if (const auto oit = cfg.stored_oauth_credentials.find(name);
        oit != cfg.stored_oauth_credentials.end()) {
      route.stored_oauth = oit->second;
    }
    cfg.providers.emplace(name, std::move(route));
    std::vector<DeclaredModelEntry> decls;
    for (const auto& dm : ep.models) {
      if (!dm.id.empty()) decls.push_back(ConvertDeclaredModel(dm));
    }
    if (!decls.empty()) cfg.declared_models.emplace(name, std::move(decls));
  }
  if (const auto gh = cfg.stored_oauth_credentials.find("github-copilot");
      gh != cfg.stored_oauth_credentials.end() &&
      !cfg.providers.contains("github-copilot")) {
    cfg.providers.emplace(
        "github-copilot",
        ProviderRouteConfig{
            .protocol = ProviderProtocol::kOpenAiChatCompletions,
            .protocol_name = std::string{ProviderProtocolName(
                ProviderProtocol::kOpenAiChatCompletions)},
            .base_url = "https://api.individual.githubcopilot.com",
            .prompt_cache_scope =
                default_scope_for(ProviderProtocol::kOpenAiChatCompletions),
            .prompt_cache_scope_configured = global_cache_scope.has_value(),
            .stored_oauth = gh->second,
        });
  }

  if (settings.gateway.idle_timeout_ms) {
    cfg.idle_timeout = std::chrono::milliseconds{
        static_cast<std::int64_t>(*settings.gateway.idle_timeout_ms)};
  }
  if (settings.gateway.request_timeout_ms) {
    cfg.total_timeout = std::chrono::milliseconds{
        static_cast<std::int64_t>(*settings.gateway.request_timeout_ms)};
  }
  if (settings.default_model && !settings.default_model->empty()) {
    cfg.default_model = *settings.default_model;
  }
  if (settings.thinking_budgets) {
    cfg.thinking_budgets = ConvertThinkingBudgets(*settings.thinking_budgets);
  }
  cfg.enabled_models = settings.enabled_models;
  return cfg;
}

namespace runtime_detail {

pike::config::LoadedSettings LoadEffectiveSettings(
    const ResolvedDiskDirs& dirs, std::optional<bool> project_trusted,
    std::vector<std::string>* diags = nullptr) {
  if (project_trusted) {
    return pike::config::LoadSettings(dirs.cwd, dirs.config_dir,
                                      *project_trusted);
  }
  const auto user_only =
      pike::config::LoadSettings(dirs.cwd, dirs.config_dir, false);
  const auto trust = pike::config::ResolveProjectTrust(
      {.cwd = dirs.cwd,
       .config_dir = dirs.config_dir,
       .default_project_trust = user_only.user.default_project_trust,
       .has_ui = false});
  if (diags) {
    for (const auto& d : trust.diagnostics) {
      if (!d.message.empty()) diags->push_back(d.message);
    }
  }
  return trust.trusted
             ? pike::config::LoadSettings(dirs.cwd, dirs.config_dir, true)
             : user_only;
}

std::string ExtractKnownPrefix(const RuntimeConfig& cfg,
                               std::string_view pattern) {
  const auto t = pike::TrimAscii(pattern);
  if (const auto slash = t.find('/');
      slash != std::string_view::npos && slash > 0) {
    const std::string cand{t.substr(0, slash)};
    if (FindProviderPreset(cand) || cfg.providers.contains(cand)) return cand;
  }
  return {};
}

pike::Result<ResolvedDiskDirs> ResolveDiskDirs(const OpenOptions& options) {
  ResolvedDiskDirs out{.cwd = options.cwd};
  if (out.cwd.empty()) {
    std::error_code ec;
    const auto p = std::filesystem::current_path(ec);
    out.cwd = (!ec && !p.empty()) ? p.string() : std::string{"."};
  }
  PIKE_ASSIGN_OR_RETURN(out.config_dir,
                        pike::config::ResolveConfigDir(options.config_dir));
  PIKE_ASSIGN_OR_RETURN(out.data_dir,
                        pike::config::ResolveDataDir(options.data_dir));
  if (!options.state_dir.empty()) {
    out.state_dir = pike::config::ResolvePath(options.state_dir);
  } else if (auto st = pike::config::ResolveStateDir()) {
    out.state_dir = std::move(*st);
  }
  return out;
}

std::string InferApiKeyOverrideTarget(const RuntimeConfig& cfg,
                                      const OpenOptions& options,
                                      std::string_view eff_prov,
                                      std::string_view sticky_key_target) {
  if (!sticky_key_target.empty()) return std::string{sticky_key_target};
  if (!eff_prov.empty()) return std::string{eff_prov};
  if (auto m = ExtractKnownPrefix(cfg, options.model_pattern); !m.empty()) {
    return m;
  }
  for (const auto& raw : options.model_scope_patterns) {
    for (std::size_t s = 0; s <= raw.size();) {
      const auto c = raw.find(',', s);
      const auto item = c == std::string::npos
                            ? std::string_view{raw}.substr(s)
                            : std::string_view{raw}.substr(s, c - s);
      if (auto t = ExtractKnownPrefix(cfg, item); !t.empty()) return t;
      if (c == std::string::npos) break;
      s = c + 1;
    }
  }
  if (!cfg.default_provider.empty()) return cfg.default_provider;
  if (cfg.providers.size() == 1) return cfg.providers.begin()->first;
  return {};
}

pike::Result<LoadedDiskState> LoadDiskRuntimeState(
    const ResolvedDiskDirs& dirs, const OpenOptions& options,
    std::string_view sticky_key_target = {}) {
  LoadedDiskState out{};
  std::string eff_prov;
  std::string_view prov_src = "--provider";
  if (!options.provider_override.empty()) {
    eff_prov = options.provider_override;
  } else if (const char* pe = std::getenv("PIKE_PROVIDER");
             pe && *pe != '\0' && std::string_view{pe} != "mock") {
    eff_prov = pe;
    prov_src = "PIKE_PROVIDER";
  }

  const auto loaded = LoadEffectiveSettings(dirs, options.project_trusted,
                                            &out.settings_diagnostics);
  for (const auto& d : loaded.diagnostics) {
    if (!d.message.empty()) out.settings_diagnostics.push_back(d.message);
  }

  std::map<std::string, pike::config::ProviderCredential> credentials;
  if (!dirs.data_dir.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        credentials,
        pike::config::ProviderCredentialStore{dirs.data_dir}.LoadAll());
  }
  RuntimeConfig& cfg = out.runtime_config;
  cfg = RuntimeConfigFromSettings(loaded.merged, credentials);
  cfg.credentials_data_dir = dirs.data_dir;
  cfg.cache_path = dirs.state_dir.empty()
                       ? std::string{}
                       : pike::config::ModelCatalogCachePath(dirs.state_dir);
  cfg.cache_ttl = options.cache_ttl;
  cfg.offline = options.offline || IsOfflineEnv();
  if (!options.model_scope_patterns.empty()) {
    cfg.enabled_models = options.model_scope_patterns;
  }

  if (!eff_prov.empty()) {
    if (!FindProviderPreset(eff_prov) && !cfg.providers.contains(eff_prov)) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Unknown " + std::string{prov_src} + " '" + eff_prov +
              "': expected mock, anthropic, openai, gemini, openrouter, or a "
              "provider configured in config.json");
    }
    cfg.default_provider = eff_prov;
    if (!cfg.default_model.empty()) {
      const auto p = ExtractKnownPrefix(cfg, cfg.default_model);
      if (!p.empty() && p != eff_prov) cfg.default_model.clear();
    }
  }

  if (!options.api_key_override.empty()) {
    const std::string target =
        InferApiKeyOverrideTarget(cfg, options, eff_prov, sticky_key_target);
    if (target.empty()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "--api-key could not determine target provider; specify --provider "
          "<name> or qualify --model/--models as <provider>/<model>");
    }
    out.api_key_override_target = target;
    const auto global_cache_scope = GlobalPromptCacheScope(loaded.merged);
    if (auto it = cfg.providers.find(target); it != cfg.providers.end()) {
      it->second.api_key = options.api_key_override;
    } else if (const auto* preset = FindProviderPreset(target)) {
      cfg.providers.emplace(
          target,
          ProviderRouteConfig{
              .protocol = preset->protocol,
              .protocol_name =
                  std::string{ProviderProtocolName(preset->protocol)},
              .base_url = std::string{preset->default_base_url},
              .api_key = options.api_key_override,
              .prompt_cache_scope = global_cache_scope.value_or(
                  DefaultPromptCacheScope(preset->protocol)),
              .prompt_cache_scope_configured = global_cache_scope.has_value()});
    }
  }
  return out;
}

pike::Result<AddProviderResult> PersistAddProvider(
    const ResolvedDiskDirs& dirs, const AddProviderRequest& req) {
  PIKE_TRY(ValidateProviderName(req.name));
  const ProviderPreset* preset = FindProviderPreset(req.name);
  std::string raw_url = req.base_url;
  if (raw_url.empty()) {
    if (preset && !preset->default_base_url.empty()) {
      raw_url = std::string{preset->default_base_url};
    } else {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Provider URL is required for custom provider '" + req.name + "'");
    }
  }
  PIKE_ASSIGN_OR_RETURN(
      const auto url_check,
      ValidateAndNormalizeUrl(raw_url, req.allow_insecure_http));
  const ProviderProtocol proto = req.protocol.value_or(
      InferDefaultProtocol(req.name, url_check.normalized_url));
  if (HasExplicitAuthHeader(req.extra_headers)) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Authentication headers (such as Authorization or x-api-key) must not "
        "be stored in config.json extra_headers; use stored key "
        "(--api-key-stdin) or env var (--api-key-env) authentication instead.");
  }

  std::string trimmed_key, trimmed_env;
  if (req.auth_mode == ProviderAuthMode::kStoredKey) {
    trimmed_key = std::string{pike::TrimAscii(req.api_key)};
    if (trimmed_key.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "API key must not be empty when using stored key "
                        "authentication");
    }
  } else if (req.auth_mode == ProviderAuthMode::kEnvVar) {
    trimmed_env = std::string{pike::TrimAscii(req.api_key_env)};
    PIKE_TRY(ValidateEnvVarName(trimmed_env));
  } else if (!url_check.is_loopback) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Unauthenticated access (--no-auth) is only supported for loopback "
        "endpoints (localhost, 127.0.0.1, [::1]); use --api-key-stdin or "
        "--api-key-env <VAR> for remote endpoints.");
  }

  const auto existing =
      pike::config::LoadSettings(dirs.cwd, dirs.config_dir, false);
  pike::config::ProviderEndpointConfig ep{};
  if (const auto it = existing.user.providers.find(req.name);
      it != existing.user.providers.end()) {
    ep = it->second;
    std::erase_if(ep.extra_headers, [](const auto& kv) {
      return HasExplicitAuthHeader({{kv.first, "x"}});
    });
  }
  ep.protocol = std::string{ProviderProtocolName(proto)};
  ep.base_url = url_check.normalized_url;
  ep.api_key_env =
      req.auth_mode == ProviderAuthMode::kEnvVar ? trimmed_env : std::string{};
  if (!req.extra_headers.empty()) ep.extra_headers = req.extra_headers;

  const pike::config::ProviderCredentialStore cred_store{dirs.data_dir};
  PIKE_ASSIGN_OR_RETURN(const auto prev_cred, cred_store.Get(req.name));
  const bool had_prev_cred = prev_cred.has_value() && prev_cred->HasToken();
  bool cred_saved = false;
  if (req.auth_mode == ProviderAuthMode::kStoredKey) {
    PIKE_TRY(cred_store.Set(req.name, trimmed_key));
    cred_saved = true;
  } else if (had_prev_cred) {
    PIKE_TRY(cred_store.Remove(req.name));
  }

  pike::config::UserSettingsPatch patch{};
  patch.providers.emplace(req.name, std::move(ep));
  std::optional<std::string> default_model;
  if (req.default_model) {
    if (const auto dm = pike::TrimAscii(*req.default_model); !dm.empty()) {
      default_model = dm.find('/') != std::string_view::npos
                          ? std::string{dm}
                          : (req.name + "/" + std::string{dm});
      patch.default_model = *default_model;
    }
  }

  if (const auto cfg_st =
          pike::config::UpdateUserSettings(dirs.config_dir, patch);
      !cfg_st) {
    pike::Error err = cfg_st.error();
    std::string rb_err;
    if (had_prev_cred) {
      const pike::Status rb =
          prev_cred->IsOAuth() ? cred_store.SetOAuth(req.name, *prev_cred)
                               : cred_store.Set(req.name, prev_cred->api_key);
      if (!rb) rb_err = rb.error().message;
    } else if (cred_saved) {
      if (const auto rb = cred_store.Remove(req.name); !rb) {
        rb_err = rb.error().message;
      }
    }
    if (!rb_err.empty()) {
      err.message +=
          "; additionally failed to roll back credentials store: " + rb_err;
    }
    return std::unexpected(std::move(err));
  }
  return AddProviderResult{
      .name = req.name,
      .protocol = proto,
      .base_url = url_check.normalized_url,
      .config_path = pike::config::ResolvePath("config.json", dirs.config_dir),
      .credentials_path = cred_store.path(),
      .credential_saved = cred_saved,
      .default_model = std::move(default_model)};
}

pike::Result<std::string> PersistLoginProvider(
    const ResolvedDiskDirs& dirs, std::optional<bool> project_trusted,
    std::string_view name, std::string_view api_key) {
  PIKE_TRY(ValidateProviderName(name));
  const auto key = pike::TrimAscii(api_key);
  if (key.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "API key must not be empty");
  }
  const auto loaded = LoadEffectiveSettings(dirs, project_trusted);
  const std::string name_s{name};
  if (!FindProviderPreset(name) && !loaded.merged.providers.contains(name_s)) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Unknown provider '" + name_s +
                          "'. Run 'pike provider add " + name_s +
                          " --url <url>' first.");
  }
  const pike::config::ProviderCredentialStore store{dirs.data_dir};
  PIKE_TRY(store.Set(name, key));
  return store.path();
}

pike::Result<std::string> PersistLoginOAuthProvider(
    const ResolvedDiskDirs& dirs, std::optional<bool> project_trusted,
    std::string_view name, const OAuthCredentialData& credential) {
  PIKE_TRY(ValidateProviderName(name));
  if (pike::TrimAscii(credential.access_token).empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "OAuth access_token must not be empty");
  }
  const auto loaded = LoadEffectiveSettings(dirs, project_trusted);
  const std::string name_s{name};
  if (!FindProviderPreset(name) && !SupportsBuiltinOAuth(name) &&
      !loaded.merged.providers.contains(name_s)) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Unknown provider '" + name_s +
                          "'. Run 'pike provider add " + name_s +
                          " --url <url>' first.");
  }
  const pike::config::ProviderCredentialStore store{dirs.data_dir};
  PIKE_TRY(store.SetOAuth(name, FromOAuthCredentialData(credential)));
  return store.path();
}

pike::Result<RemoveProviderResult> PersistRemoveProvider(
    const ResolvedDiskDirs& dirs, std::string_view name) {
  PIKE_TRY(ValidateProviderName(name));
  const auto loaded =
      pike::config::LoadSettings(dirs.cwd, dirs.config_dir, false);
  for (const auto& d : loaded.diagnostics) {
    if (d.severity == pike::config::DiagnosticSeverity::kError) {
      return pike::Fail(pike::ErrorCode::kParseError, d.message);
    }
  }
  const std::string name_s{name};
  const bool in_cfg = loaded.user.providers.contains(name_s);
  const bool clear_dm = loaded.user.default_model &&
                        loaded.user.default_model->starts_with(name_s + "/");

  const pike::config::ProviderCredentialStore store{dirs.data_dir};
  PIKE_ASSIGN_OR_RETURN(const auto prev_cred, store.Get(name));
  PIKE_ASSIGN_OR_RETURN(const bool removed_cred, store.Remove(name));
  if (in_cfg || clear_dm) {
    pike::config::UserSettingsPatch patch{};
    if (in_cfg) patch.providers.emplace(name_s, std::nullopt);
    patch.clear_default_model = clear_dm;
    if (const auto cfg_st =
            pike::config::UpdateUserSettings(dirs.config_dir, patch);
        !cfg_st) {
      pike::Error err = cfg_st.error();
      if (removed_cred && prev_cred && prev_cred->HasToken()) {
        const pike::Status rb = prev_cred->IsOAuth()
                                    ? store.SetOAuth(name, *prev_cred)
                                    : store.Set(name, prev_cred->api_key);
        if (!rb) {
          err.message +=
              "; additionally failed to roll back credentials store: " +
              rb.error().message;
        }
      }
      return std::unexpected(std::move(err));
    }
  }
  return RemoveProviderResult{.removed_config = in_cfg,
                              .removed_credential = removed_cred,
                              .is_preset = FindProviderPreset(name) != nullptr};
}

}  // namespace runtime_detail

// ---- CatalogSubscription ----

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
  if (fn && id != 0) fn(id);
}

// ---- ModelRuntime::Impl ----

struct ModelRuntime::Impl {
  struct ResolvedRoute {
    std::string provider{}, bare_model{};
    std::optional<ModelInfo> model_info{};
  };

  Impl(pike::HttpClient& http_ref, RuntimeConfig cfg)
      : http(&http_ref),
        config(std::move(cfg)),
        catalog(std::in_place, http_ref, BuildCatalogConfig(config)) {
    InitializeLive(true);
  }
  Impl(pike::HttpClient& http_ref, runtime_detail::ResolvedDiskDirs dirs,
       OpenOptions open_opts, runtime_detail::LoadedDiskState loaded)
      : http(&http_ref),
        disk_backed(true),
        disk_dirs(std::move(dirs)),
        open_options(std::move(open_opts)),
        api_key_override_target(std::move(loaded.api_key_override_target)),
        settings_diagnostics(std::move(loaded.settings_diagnostics)),
        config(std::move(loaded.runtime_config)),
        catalog(std::in_place, http_ref, BuildCatalogConfig(config)) {
    InitializeLive(true);
  }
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
    auto ops = std::move(in_flight_ops);
    in_flight_ops.clear();
    for (auto& [_, op] : ops) op.Cancel();
  }

  static detail::CatalogEngine::Config BuildCatalogConfig(
      const RuntimeConfig& cfg) {
    auto providers = cfg.providers;
    auto stored_keys = cfg.stored_api_keys;
    for (const auto& [name, oauth] : cfg.stored_oauth_credentials) {
      if (!oauth.access_token.empty()) {
        stored_keys[name] = oauth.access_token;
      }
      if (const auto pit = providers.find(name); pit != providers.end()) {
        if (!pit->second.stored_oauth.has_value()) {
          pit->second.stored_oauth = oauth;
        }
      }
    }
    return {.providers = std::move(providers),
            .stored_api_keys = std::move(stored_keys),
            .stored_oauth_credentials = cfg.stored_oauth_credentials,
            .declared_models = cfg.declared_models,
            .cache_path = cfg.cache_path,
            .cache_ttl = cfg.cache_ttl,
            .clock = cfg.clock};
  }

  std::int64_t NowUnixSec() const {
    if (config.clock) return config.clock();
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
  }

  std::string CredentialsDataDir() const {
    if (!config.credentials_data_dir.empty()) {
      return config.credentials_data_dir;
    }
    return disk_backed ? disk_dirs.data_dir : std::string{};
  }

  std::optional<OAuthCredentialData> FindOAuthCredential(
      std::string_view provider_name) const {
    const std::string key{provider_name};
    if (const auto pit = config.providers.find(key);
        pit != config.providers.end() && pit->second.stored_oauth.has_value() &&
        !pit->second.stored_oauth->access_token.empty()) {
      return pit->second.stored_oauth;
    }
    if (const auto oit = config.stored_oauth_credentials.find(key);
        oit != config.stored_oauth_credentials.end() &&
        !oit->second.access_token.empty()) {
      return oit->second;
    }
    return std::nullopt;
  }

  void ApplyRefreshedOAuth(std::string_view provider_name,
                           const OAuthCredentialData& fresh) {
    const std::string key{provider_name};
    config.stored_oauth_credentials[key] = fresh;
    config.stored_api_keys[key] = fresh.access_token;
    if (const auto pit = config.providers.find(key);
        pit != config.providers.end()) {
      pit->second.stored_oauth = fresh;
      if (!pit->second.stored_api_key.empty()) {
        pit->second.stored_api_key = fresh.access_token;
      }
    }
    if (catalog.has_value()) {
      catalog->UpdateConfig(BuildCatalogConfig(config));
    }
  }

  std::uint64_t TrackInFlightOp(pike::AsyncOp op) {
    const std::uint64_t key = next_op_key++;
    in_flight_ops.emplace(key, std::move(op));
    return key;
  }

  void CancelInFlightOp(std::uint64_t& op_key) {
    if (const std::uint64_t key = std::exchange(op_key, 0); key != 0) {
      if (const auto it = in_flight_ops.find(key); it != in_flight_ops.end()) {
        auto op = std::move(it->second);
        in_flight_ops.erase(it);
        op.Cancel();
      }
    }
  }

  void InitializeLive(bool load_cache) {
    if (!catalog) return;
    diagnostics = settings_diagnostics;
    for (const auto& [name, route] : config.providers) {
      if (!route.protocol) {
        diagnostics.push_back(
            "Invalid protocol '" + route.protocol_name + "' for provider '" +
            name +
            "': expected anthropic_messages, openai_responses, "
            "gemini_generate_content, or openai_chat_completions");
      }
    }
    if (load_cache && !config.cache_path.empty()) {
      last_cache_report = catalog->LoadCache();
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
          r && (config.default_provider.empty() ||
                r->provider == config.default_provider)) {
        if (config.default_provider.empty()) default_provider = r->provider;
        active_provider = r->provider;
        active_model = r->bare_model;
      }
    }
    RefreshActiveModelIfEmpty();
    SyncScopedModelsFromCatalog();
  }

  void RefreshActiveModelIfEmpty() {
    if (!active_model.empty() || !catalog) return;
    const auto ready = catalog->ReadyModels();
    if (!default_provider.empty()) {
      active_provider = default_provider;
      for (const auto& m : ready) {
        if (m.kind == ModelKind::kChat && m.provider == default_provider) {
          active_model = m.id;
          return;
        }
      }
      return;
    }
    for (const auto& m : ready) {
      if (m.kind == ModelKind::kChat) {
        active_provider = m.provider;
        active_model = m.id;
        return;
      }
    }
    if (!ready.empty()) {
      active_provider = ready.front().provider;
      active_model = ready.front().id;
    }
  }

  pike::Status RequireDiskBacked(std::string_view op) const {
    return disk_backed
               ? pike::Ok()
               : pike::Fail(pike::ErrorCode::kInvalidArgument,
                            "ModelRuntime::Providers()." + std::string{op} +
                                " requires a disk-backed instance created via "
                                "ModelRuntime::Open()");
  }

  pike::Status ReloadFromDisk(bool reload_cache) {
    PIKE_TRY(RequireDiskBacked("Reload"));
    if (!catalog.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "ModelRuntime catalog unavailable");
    }
    pike::config::ClearConfigValueCache();
    CancelInFlightOp(background_refresh_key);
    PIKE_ASSIGN_OR_RETURN(
        auto loaded, runtime_detail::LoadDiskRuntimeState(
                         disk_dirs, open_options, api_key_override_target));
    api_key_override_target = std::move(loaded.api_key_override_target);
    settings_diagnostics = std::move(loaded.settings_diagnostics);
    config = std::move(loaded.runtime_config);
    if (catalog.has_value()) {
      catalog->UpdateConfig(BuildCatalogConfig(config));
    }
    InitializeLive(reload_cache);
    return pike::Ok();
  }

  bool ApplyRefreshReport(const CatalogRefreshReport& report) {
    const bool changed =
        std::ranges::any_of(report.providers, [](const auto& p) {
          return p.outcome == ProviderRefreshOutcome::kUpdated ||
                 p.outcome == ProviderRefreshOutcome::kNotModified;
        });
    if (changed) {
      RefreshActiveModelIfEmpty();
      SyncScopedModelsFromCatalog();
    }
    return changed;
  }

  void StartBackgroundRefresh(std::string_view prov) {
    if (!catalog.has_value() || is_mock || config.offline) return;
    CancelInFlightOp(background_refresh_key);
    if (!catalog.has_value()) return;
    struct BgState {
      bool completed{false};
      std::uint64_t key{0};
    };
    auto bg = std::make_shared<BgState>();
    const auto weak = lifetime.Weak();
    auto op = catalog->StartRefreshProvider(
        prov,
        [weak, bg](pike::Result<CatalogRefreshReport> report) {
          if (bg->completed) return;
          bg->completed = true;
          auto* owner = weak.Get();
          if (!owner) return;
          if (bg->key != 0) {
            owner->in_flight_ops.erase(bg->key);
            if (owner->background_refresh_key == bg->key) {
              owner->background_refresh_key = 0;
            }
          }
          if (report && owner->ApplyRefreshReport(*report)) {
            owner->BroadcastCatalogUpdated();
          }
        },
        {.provider = std::string{prov},
         .force_refresh = false,
         .save_cache = true});
    if (!bg->completed) {
      bg->key = TrackInFlightOp(std::move(op));
      background_refresh_key = bg->key;
    }
  }

  void SyncScopedModelsFromCatalog() {
    const auto avail = AvailableModels();
    if (!user_overrode_scoped_models) {
      if (!config.enabled_models.empty() && !avail.empty()) {
        scoped_models =
            ResolveModelScope(config.enabled_models, avail).scoped_models;
      } else if (config.enabled_models.empty()) {
        scoped_models.clear();
      }
      return;
    }
    if (avail.empty()) return;
    for (auto& sm : scoped_models) {
      for (const auto& m : avail) {
        if (MatchesModelInfo(m, sm.model)) {
          sm.model = m;
          break;
        }
      }
    }
  }

  void BroadcastCatalogUpdated() {
    if (subscribers.empty()) return;
    std::vector<std::pair<std::uint64_t, std::function<void()>>> snap(
        subscribers.begin(), subscribers.end());
    const auto weak = lifetime.Weak();
    for (auto& [id, cb] : snap) {
      auto* self = weak.Get();
      if (!self) return;
      if (self->subscribers.contains(id) && cb) cb();
    }
  }

  static bool MatchesModelInfo(const ModelInfo& c,
                               const ModelInfo& t) noexcept {
    return c.id == t.id && (t.provider.empty() || c.provider.empty() ||
                            c.provider == t.provider);
  }
  static bool MatchesModelKey(const ModelInfo& m, std::string_view k) {
    return m.id == k || (!m.provider.empty() && (m.provider + "/" + m.id) == k);
  }
  std::string FormatModelKey(const ModelInfo& m) const {
    return (is_mock || m.provider.empty()) ? m.id : (m.provider + "/" + m.id);
  }
  std::vector<ModelInfo> AvailableModels() const {
    if (is_mock)
      return mock_adapter ? mock_adapter->Models() : std::vector<ModelInfo>{};
    return catalog ? catalog->ReadyModels() : std::vector<ModelInfo>{};
  }
  std::vector<ProviderStatus> ProviderStatuses() const {
    return (!is_mock && catalog) ? catalog->ProviderStatuses()
                                 : std::vector<ProviderStatus>{};
  }
  std::optional<ProviderStatus> FindProvider(std::string_view name) const {
    return (!is_mock && catalog) ? catalog->FindProviderStatus(name)
                                 : std::nullopt;
  }
  bool HasKnownProvider(std::string_view name) const {
    return catalog && catalog->EffectiveRoute(name).has_value();
  }
  std::vector<std::string> KnownProviderNames() const {
    std::vector<std::string> names;
    for (const auto& p : ProviderPresets()) names.emplace_back(p.name);
    for (const auto& [name, _] : config.providers) {
      if (!FindProviderPreset(name)) names.push_back(name);
    }
    return names;
  }

  pike::Result<ResolvedRoute> MakeCheckedRoute(
      std::string_view prov, std::string_view bare_model) const {
    if (!catalog.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "ModelRuntime catalog unavailable");
    }
    if (const auto r = catalog->EffectiveRoute(prov); r && !r->protocol) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        ResolveProviderAuth(prov, *r).missing_hint);
    }
    return ResolvedRoute{
        .provider = std::string{prov},
        .bare_model = std::string{bare_model},
        .model_info = catalog->ResolveModelWithHeuristics(prov, bare_model)};
  }

  pike::Result<ResolvedRoute> ResolveRoute(std::string_view spec) const {
    if (!spec.empty()) return ResolveRouteExplicit(spec, default_provider);
    if (!active_provider.empty() && !active_model.empty()) {
      return ResolveRouteExplicit(active_provider + "/" + active_model,
                                  active_provider);
    }
    if (!active_model.empty()) {
      return ResolveRouteExplicit(active_model, active_provider);
    }
    if (!active_provider.empty() && catalog) {
      if (const auto route = catalog->EffectiveRoute(active_provider)) {
        const auto auth = ResolveProviderAuth(active_provider, *route);
        if (!route->protocol) {
          return pike::Fail(pike::ErrorCode::kInvalidArgument,
                            auth.missing_hint);
        }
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

  pike::Result<ResolvedRoute> ResolveRouteExplicit(
      std::string_view effective, std::string_view preferred) const {
    if (!catalog) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "ModelRuntime catalog unavailable");
    }
    if (effective.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "ModelRuntime requires a non-empty model id");
    }
    const std::string lower = pike::ToLowerAscii(effective);
    std::string matched_prov, rem;
    for (const auto& name : KnownProviderNames()) {
      const std::string prefix = pike::ToLowerAscii(name) + "/";
      if (lower.starts_with(prefix) && name.size() >= matched_prov.size() &&
          effective.size() > prefix.size()) {
        matched_prov = name;
        rem = std::string{effective.substr(prefix.size())};
      }
    }
    if (!matched_prov.empty()) return MakeCheckedRoute(matched_prov, rem);

    const auto ready = catalog->ReadyModels();
    const ModelInfo* first = nullptr;
    const std::string lpref = pike::ToLowerAscii(preferred);
    for (const auto& m : ready) {
      if (pike::ToLowerAscii(m.id) != lower) continue;
      if (pike::ToLowerAscii(m.provider) == lpref) {
        return ResolvedRoute{m.provider, m.id, m};
      }
      if (!first) first = &m;
    }
    if (first && HasKnownProvider(first->provider)) {
      return ResolvedRoute{first->provider, first->id, *first};
    }
    if (const auto inf = InferProviderPresetFromModelId(effective);
        !inf.empty()) {
      const auto st = FindProvider(inf);
      if (preferred == inf || config.providers.contains(std::string{inf}) ||
          (st && st->ready)) {
        return MakeCheckedRoute(inf, effective);
      }
    }
    if (const auto slash = effective.find('/');
        slash != std::string_view::npos) {
      if (preferred == "openrouter" && HasKnownProvider("openrouter")) {
        return ResolvedRoute{
            "openrouter", std::string{effective},
            catalog->ResolveModelWithHeuristics("openrouter", effective)};
      }
      const auto unk = effective.substr(0, slash);
      return pike::Fail(pike::ErrorCode::kNotFound,
                        "Unknown provider '" + std::string{unk} +
                            "' in model '" + std::string{effective} +
                            "': configure providers." + std::string{unk} +
                            " in config.json");
    }
    if (!preferred.empty() && HasKnownProvider(preferred)) {
      return MakeCheckedRoute(preferred, effective);
    }
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Cannot route model '" + std::string{effective} + "'");
  }

  ProviderCompat ResolveCompatFor(std::string_view provider,
                                  std::string_view bare_model,
                                  const ProviderCompat& req_compat) const {
    ProviderCompat out{};
    if (catalog) {
      if (const auto route = catalog->EffectiveRoute(provider)) {
        out = route->compat;
      }
    }
    if (const auto dit = config.declared_models.find(std::string{provider});
        dit != config.declared_models.end()) {
      const std::string target = pike::ToLowerAscii(bare_model);
      for (const auto& decl : dit->second) {
        if (decl.compat && pike::ToLowerAscii(decl.id) == target) {
          out = MergeProviderCompat(out, *decl.compat);
          break;
        }
      }
    }
    return MergeProviderCompat(out, req_compat);
  }

  pike::Result<std::unique_ptr<detail::InternalProviderAdapter>>
  BuildProtocolAdapter(
      const ResolvedRoute& resolved,
      std::optional<PromptCacheScope> scope_override = std::nullopt) {
    if (!http || !catalog) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "ModelRuntime has no HTTP client");
    }
    auto route = catalog->EffectiveRoute(resolved.provider);
    if (!route) {
      return pike::Fail(
          pike::ErrorCode::kNotFound,
          "Provider '" + resolved.provider + "' is not configured");
    }
    const auto auth = ResolveProviderAuth(resolved.provider, *route);
    if (!route->protocol) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument, auth.missing_hint);
    }
    if (!auth.IsReady()) {
      return pike::Fail(pike::ErrorCode::kAuthError, auth.missing_hint);
    }
    const PromptCacheScope effective_scope =
        scope_override.value_or(route->prompt_cache_scope);
    detail::ProtocolAdapterConfig cfg{
        .provider_name = resolved.provider,
        .base_url = route->stored_oauth.has_value() &&
                            IsOpenAiCodexOAuthCredential(*route->stored_oauth)
                        ? "https://chatgpt.com/backend-api/codex"
                        : (route->base_url.empty()
                               ? std::string{DefaultBaseUrlForProtocol(
                                     *route->protocol)}
                               : route->base_url),
        .api_key = auth.api_key,
        .require_api_key = auth.required,
        .auth_mode = auth.auth_mode,
        .is_subscription = auth.is_subscription,
        .openai_codex = route->stored_oauth.has_value() &&
                        IsOpenAiCodexOAuthCredential(*route->stored_oauth),
        .oauth_account_id = route->stored_oauth.has_value()
                                ? route->stored_oauth->account_id
                                : std::string{},
        .extra_headers =
            pike::config::ResolveConfigHeaders(route->extra_headers),
        .pricing =
            resolved.model_info ? resolved.model_info->pricing : std::nullopt,
        .allow_prompt_cache_key = effective_scope != PromptCacheScope::kOff,
        .connect_timeout = config.connect_timeout,
        .total_timeout = config.total_timeout.count() > 0
                             ? config.total_timeout
                             : std::chrono::milliseconds{300'000},
        .idle_timeout = config.idle_timeout,
        .timer_hooks = timer_hooks,
        .max_sse_buffer_bytes = config.max_sse_buffer_bytes,
    };
    return detail::CreateProtocolAdapter(*route->protocol, *http,
                                         std::move(cfg));
  }

  std::optional<ModelInfo> ResolveModelInfo(std::string_view spec) const {
    if (is_mock) {
      if (!mock_adapter || mock_adapter->Models().empty()) return std::nullopt;
      const auto& models = mock_adapter->Models();
      if (spec.empty()) return models.front();
      const std::string lower = pike::ToLowerAscii(spec);
      for (const auto& m : models) {
        if (pike::ToLowerAscii(m.id) == lower ||
            (!m.provider.empty() &&
             pike::ToLowerAscii(m.provider + "/" + m.id) == lower)) {
          return m;
        }
      }
      return std::nullopt;
    }
    const auto r = ResolveRoute(spec);
    return r ? r->model_info : std::nullopt;
  }

  std::string ExtractProviderPrefix(std::string_view spec) const {
    if (spec.empty()) return {};
    std::string_view base = spec;
    if (const auto colon = base.rfind(':');
        colon != std::string_view::npos &&
        ParseThinkingLevel(base.substr(colon + 1))) {
      base = base.substr(0, colon);
    }
    const std::string lb = pike::ToLowerAscii(base);
    std::string matched;
    for (const auto& st : ProviderStatuses()) {
      const std::string p = pike::ToLowerAscii(st.name) + "/";
      if (lb.starts_with(p) && st.name.size() >= matched.size() &&
          base.size() > p.size()) {
        matched = st.name;
      }
    }
    if (!matched.empty()) return matched;
    for (const auto& m : AvailableModels()) {
      if (pike::ToLowerAscii(m.id) == lb && !m.provider.empty()) {
        return m.provider;
      }
    }
    if (const auto preset = InferProviderPresetFromModelId(base);
        !preset.empty()) {
      if (const auto st = FindProvider(preset); st && st->ready) {
        return std::string{preset};
      }
    }
    return {};
  }

  std::string ResolveExecProvider(const ExecCatalogOptions& opts) const {
    if (!catalog) return {};
    if (!opts.provider.empty() && opts.provider != "mock") return opts.provider;
    for (std::string_view s : {std::string_view{opts.model_pattern},
                               std::string_view{open_options.model_pattern}}) {
      if (auto p = ExtractProviderPrefix(s); !p.empty()) return p;
    }
    if (!config.default_provider.empty()) return config.default_provider;
    if (auto p = ExtractProviderPrefix(config.default_model); !p.empty()) {
      return p;
    }
    std::string sole_uncached;
    std::size_t uncached = 0;
    const auto statuses = ProviderStatuses();
    for (const auto& st : statuses) {
      if (st.ready && !catalog->HasProviderCache(st.name)) {
        sole_uncached = st.name;
        ++uncached;
      }
    }
    if (uncached == 1) return sole_uncached;
    if (!active_provider.empty()) return active_provider;
    for (const auto& st : statuses) {
      if (st.ready) return st.name;
    }
    return {};
  }

  static std::optional<ThinkingLevel> ClampOpt(
      const std::optional<ModelInfo>& m,
      const std::optional<ThinkingLevel>& d) noexcept {
    return (!d || !m) ? d : std::optional<ThinkingLevel>{m->ClampThinking(*d)};
  }

  pike::Result<ResolvedSelection> ResolveExplicitPatternSelection(
      const SelectionSpec& spec, const std::vector<ModelInfo>& chat,
      ResolvedSelection out) const {
    const auto cli =
        ResolveCliModel(spec.model_pattern, chat, spec.explicit_thinking);
    if (cli.model) {
      if (!cli.warning.empty()) out.warnings.push_back(cli.warning);
      out.model = *cli.model;
      out.provider = cli.model->provider;
      out.model_key = FormatModelKey(*cli.model);
      out.thinking_level = cli.thinking_level;
      return out;
    }
    std::string_view bare = spec.model_pattern;
    auto th = spec.explicit_thinking;
    if (const auto c = bare.rfind(':'); c != std::string_view::npos) {
      if (const auto lvl = ParseThinkingLevel(bare.substr(c + 1))) {
        bare = bare.substr(0, c);
        if (!th) th = lvl;
      }
    }
    if (!is_mock) {
      const std::string_view pref = spec.provider_hint.empty()
                                        ? std::string_view{default_provider}
                                        : std::string_view{spec.provider_hint};
      if (auto direct = ResolveRouteExplicit(bare, pref)) {
        out.model = direct->model_info;
        out.provider = direct->provider;
        out.model_key = direct->provider + "/" + direct->bare_model;
        out.thinking_level = ClampOpt(out.model, th);
        return out;
      }
    } else if (chat.empty()) {
      out.provider = "mock";
      out.model_key = std::string{bare};
      out.thinking_level = th;
      return out;
    }
    return pike::Fail(pike::ErrorCode::kNotFound,
                      cli.error.empty()
                          ? ("Model '" + spec.model_pattern + "' not found")
                          : cli.error);
  }

  pike::Result<ResolvedSelection> ResolveSelection(
      const SelectionSpec& spec) const {
    std::vector<ModelInfo> chat;
    for (const auto& m : AvailableModels()) {
      if (m.kind == ModelKind::kChat) chat.push_back(m);
    }
    ResolvedSelection out{};
    if (!spec.scope_patterns.empty() && !chat.empty()) {
      auto sr = ResolveModelScope(spec.scope_patterns, chat);
      out.scoped_models = std::move(sr.scoped_models);
      out.warnings = std::move(sr.warnings);
    } else if (!scoped_models.empty()) {
      out.scoped_models = scoped_models;
    }

    auto fill = [&](const ModelInfo& m, std::optional<ThinkingLevel> th,
                    bool clamp = true) {
      out.model = m;
      out.provider = m.provider;
      out.model_key = FormatModelKey(m);
      out.thinking_level = clamp ? ClampOpt(out.model, th) : th;
      return out;
    };

    if (!spec.model_pattern.empty()) {
      return ResolveExplicitPatternSelection(spec, chat, std::move(out));
    }

    const std::string_view pref =
        !spec.provider_hint.empty() ? std::string_view{spec.provider_hint}
                                    : std::string_view{config.default_provider};
    if (!config.default_model.empty()) {
      const auto def =
          ResolveCliModel(config.default_model, chat, spec.explicit_thinking);
      if (def.model && (pref.empty() || def.model->provider == pref)) {
        if (!def.warning.empty()) out.warnings.push_back(def.warning);
        return fill(*def.model, def.thinking_level, false);
      }
      if (!is_mock) {
        if (auto direct =
                ResolveRouteExplicit(config.default_model, default_provider);
            direct && (pref.empty() || direct->provider == pref)) {
          out.model = direct->model_info;
          out.provider = direct->provider;
          out.model_key = direct->provider + "/" + direct->bare_model;
          out.thinking_level = ClampOpt(out.model, spec.explicit_thinking);
          return out;
        }
      }
    }
    if (!out.scoped_models.empty()) {
      const ScopedModel* chosen = nullptr;
      if (!pref.empty()) {
        for (const auto& sm : out.scoped_models) {
          if (sm.model.provider == pref) {
            chosen = &sm;
            break;
          }
        }
      } else {
        chosen = &out.scoped_models.front();
      }
      if (chosen) {
        return fill(chosen->model, spec.explicit_thinking
                                       ? spec.explicit_thinking
                                       : chosen->thinking_level);
      }
    }
    if (!pref.empty()) {
      for (const auto& m : chat) {
        if (m.provider == pref) return fill(m, spec.explicit_thinking);
      }
    }
    if (!out.scoped_models.empty()) {
      const auto& f = out.scoped_models.front();
      return fill(f.model, spec.explicit_thinking ? spec.explicit_thinking
                                                  : f.thinking_level);
    }
    if (!chat.empty()) return fill(chat.front(), spec.explicit_thinking);
    if (is_mock) {
      out.provider = "mock";
      out.model_key = "mock";
      out.thinking_level = spec.explicit_thinking;
    }
    return out;
  }

  std::optional<ModelCyclePlan> PlanModelCycle(std::string_view active_spec,
                                               bool backward) const {
    const auto avail = AvailableModels();
    const bool is_scoped = !scoped_models.empty();
    struct Cand {
      ModelInfo model{};
      std::optional<ThinkingLevel> thinking{};
    };
    std::vector<Cand> list;
    if (is_scoped) {
      for (const auto& sm : scoped_models) {
        if (avail.empty() || std::ranges::any_of(avail, [&](const auto& m) {
              return MatchesModelInfo(m, sm.model);
            })) {
          list.push_back({sm.model, sm.thinking_level});
        }
      }
    } else {
      for (const auto& m : avail) {
        if (m.kind == ModelKind::kChat) list.push_back({m, std::nullopt});
      }
    }
    if (list.empty()) return std::nullopt;
    std::string_view aid = (active_spec.empty() && avail.empty() && is_mock)
                               ? "mock"
                               : active_spec;
    int cur = -1;
    for (std::size_t i = 0; i < list.size(); ++i) {
      if (MatchesModelKey(list[i].model, aid)) {
        cur = static_cast<int>(i);
        break;
      }
    }
    if (cur != -1 && list.size() == 1) return std::nullopt;
    const std::size_t next = cur == -1 ? (backward ? list.size() - 1 : 0)
                                       : (static_cast<std::size_t>(cur) +
                                          (backward ? list.size() - 1 : 1)) %
                                             list.size();
    const auto& ch = list[next];
    return ModelCyclePlan{.model = ch.model,
                          .model_key = FormatModelKey(ch.model),
                          .scoped_thinking = ch.thinking,
                          .is_scoped = is_scoped};
  }

  pike::HttpClient* http{nullptr};
  bool is_mock{false}, disk_backed{false}, user_overrode_scoped_models{false};
  runtime_detail::ResolvedDiskDirs disk_dirs{};
  OpenOptions open_options{};
  std::string api_key_override_target{}, default_provider{}, active_provider{},
      active_model{};
  std::vector<std::string> settings_diagnostics{}, diagnostics{};
  RuntimeConfig config{};
  pike::TimerHooks timer_hooks{};
  std::optional<detail::CatalogEngine> catalog{};
  std::unique_ptr<detail::InternalMockAdapter> mock_adapter{};
  CacheLoadReport last_cache_report{};
  std::vector<ScopedModel> scoped_models{};
  std::uint64_t next_subscriber_id{1}, next_op_key{1},
      background_refresh_key{0};
  std::map<std::uint64_t, std::function<void()>> subscribers{};
  std::unordered_map<std::uint64_t, pike::AsyncOp> in_flight_ops{};
  pike::LifetimeOwner<Impl> lifetime{this};
};

namespace runtime_tasks {

template <typename T>
pike::Task<T> NullRuntimeTask() {
  co_return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
}

struct TrackedOp {
  std::uint64_t op_key{0};
  bool completed{false}, cancelled{false};
  pike::AsyncOp inner{};
};

template <typename OnComplete>
pike::AsyncOp AttachTrackedOp(const pike::WeakHandle<ModelRuntime::Impl>& weak,
                              const std::shared_ptr<TrackedOp>& st,
                              pike::AsyncOp op, OnComplete on_complete,
                              const char* destroyed_msg) {
  if (st->completed) return {};
  auto* owner = weak.Get();
  if (!owner) {
    op.Cancel();
    if (!st->completed) {
      st->completed = true;
      on_complete(pike::Fail(pike::ErrorCode::kCancelled, destroyed_msg));
    }
    return {};
  }
  st->inner = std::move(op);
  auto cancel_fn = [weak, st]() {
    st->cancelled = true;
    if (auto* live = weak.Get(); live && st->op_key != 0) {
      live->in_flight_ops.erase(std::exchange(st->op_key, 0));
    } else {
      st->op_key = 0;
    }
    std::exchange(st->inner, {}).Cancel();
  };
  st->op_key = owner->TrackInFlightOp(
      {.cancel = [st, cancel_fn, on_complete, destroyed_msg]() mutable {
        cancel_fn();
        if (!st->completed) {
          st->completed = true;
          on_complete(pike::Fail(pike::ErrorCode::kCancelled, destroyed_msg));
        }
      }});
  return {.cancel = cancel_fn};
}

pike::Status PrepareStreamAdapter(
    ModelRuntime::Impl& impl, InferenceRequest& req,
    std::shared_ptr<detail::InternalProviderAdapter>& owned,
    detail::InternalProviderAdapter*& adapter) {
  if (impl.is_mock) {
    if (!impl.mock_adapter) {
      return pike::Fail(pike::ErrorCode::kInternal, "mock adapter missing");
    }
    adapter = impl.mock_adapter.get();
    return pike::Ok();
  }
  PIKE_ASSIGN_OR_RETURN(auto resolved, impl.ResolveRoute(req.model));
  PIKE_ASSIGN_OR_RETURN(auto built, impl.BuildProtocolAdapter(
                                        resolved, req.cache.scope_override));
  owned = std::move(built);
  req.model = resolved.bare_model;
  req.compat =
      impl.ResolveCompatFor(resolved.provider, resolved.bare_model, req.compat);
  req.thinking_budgets =
      MergeThinkingBudgets(impl.config.thinking_budgets, req.thinking_budgets);
  if (resolved.model_info) {
    req.thinking =
        ClampThinkingLevel(req.thinking, resolved.model_info->reasoning_levels);
    req.context_window = resolved.model_info->context_window;
    req.max_output_tokens = resolved.model_info->max_output_tokens;
  }
  adapter = owned.get();
  return pike::Ok();
}

pike::Task<pike::Status> SleepOnLoopTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl,
    std::chrono::milliseconds delay, pike::CancelToken token) {
  co_return co_await pike::AwaitAsyncOp<pike::Status>(
      weak_impl,
      [delay](ModelRuntime::Impl& live,
              auto on_complete) mutable -> pike::AsyncOp {
        if (!live.http) {
          on_complete(pike::Fail(pike::ErrorCode::kInternal,
                                 "ModelRuntime has no HTTP client"));
          return {};
        }
        auto timer = std::make_shared<pike::ScopedLoopTimer>();
        auto settled = std::make_shared<bool>(false);
        timer->ScheduleAfter(live.http->Loop(), delay,
                             [timer, settled, on_complete]() mutable {
                               if (*settled) return;
                               *settled = true;
                               on_complete(pike::Ok());
                             });
        return {.cancel = [timer, settled, on_complete]() mutable {
          if (*settled) return;
          *settled = true;
          timer->Cancel();
          on_complete(
              pike::Fail(pike::ErrorCode::kCancelled, "oauth wait cancelled"));
        }};
      },
      [](pike::AsyncAbortReason) -> pike::Status {
        return pike::Fail(pike::ErrorCode::kCancelled, "oauth wait cancelled");
      },
      std::move(token));
}

// Spends the refresh token and stores its successor. The provider may drop the
// old token as soon as the request arrives, so only the request's own timeout
// ends this early; `locked` keeps other processes from spending it twice.
pike::Task<pike::Result<std::string>> RotateOAuthTokenTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, std::string provider_name,
    OAuthCredentialData current,
    std::optional<pike::config::LockedCredentialStore> locked) {
  auto resp = co_await pike::AwaitAsyncOp<pike::Result<pike::HttpResponse>>(
      weak_impl,
      [weak_impl, req = runtime_detail::BuildOAuthRefreshHttpRequest(
                      provider_name, current)](
          ModelRuntime::Impl& live, auto on_complete) mutable -> pike::AsyncOp {
        constexpr std::size_t kMaxOAuthRespBytes = std::size_t{1} << 20;
        auto started = live.http->StartBuffered(
            std::move(req), kMaxOAuthRespBytes, on_complete);
        if (!started) {
          on_complete(std::unexpected(std::move(started.error())));
          return {};
        }
        return {.op = *started, .cancel = [weak_impl, op = *started]() {
                  if (auto* owner = weak_impl.Get(); owner && owner->http) {
                    (void)owner->http->Cancel(op);
                  }
                }};
      },
      [](pike::AsyncAbortReason) -> pike::Result<pike::HttpResponse> {
        return pike::Fail(pike::ErrorCode::kCancelled,
                          "model runtime destroyed before OAuth refresh");
      });
  if (!resp.has_value()) {
    co_return std::unexpected(std::move(resp.error()));
  }
  auto* live = weak_impl.Get();
  if (!live) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed during OAuth refresh");
  }
  const std::int64_t now = live->NowUnixSec();
  auto parsed = runtime_detail::ParseOAuthRefreshResponse(provider_name,
                                                          current, *resp, now);
  if (!parsed.has_value()) {
    co_return std::unexpected(std::move(parsed.error()));
  }
  if (locked.has_value()) {
    auto cred = runtime_detail::FromOAuthCredentialData(*parsed);
    cred.updated_at_unix_sec = now;
    if (auto saved = locked->SetCredential(provider_name, std::move(cred));
        !saved.has_value()) {
      co_return std::unexpected(std::move(saved.error()));
    }
    locked->Release();
  }
  live->ApplyRefreshedOAuth(provider_name, *parsed);
  co_return parsed->access_token;
}

pike::Task<pike::Result<std::string>> EnsureFreshOAuthTokenTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, std::string provider_name,
    std::int64_t min_expiry_sec, pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "OAuth token refresh cancelled");
  }
  auto* live = weak_impl.Get();
  if (!live) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed before OAuth refresh");
  }
  auto oauth_opt = live->FindOAuthCredential(provider_name);
  if (!oauth_opt.has_value()) {
    co_return pike::Fail(pike::ErrorCode::kNotFound,
                         "Provider '" + provider_name +
                             "' is not configured with an OAuth bearer token");
  }
  std::int64_t now = live->NowUnixSec();
  if (!oauth_opt->NeedsRefresh(now, min_expiry_sec)) {
    co_return oauth_opt->access_token;
  }
  if (!live->http) {
    co_return pike::Fail(pike::ErrorCode::kInternal,
                         "ModelRuntime has no HTTP client for OAuth refresh");
  }

  OAuthCredentialData current = *oauth_opt;
  const std::string data_dir = live->CredentialsDataDir();
  std::optional<pike::config::LockedCredentialStore> locked;
  if (!data_dir.empty()) {
    const pike::config::ProviderCredentialStore store{data_dir};
    constexpr int kMaxLockRetries = 200;
    for (int attempt = 0; attempt < kMaxLockRetries; ++attempt) {
      auto acq = store.AcquireExclusiveLock();
      if (acq.has_value()) {
        locked.emplace(std::move(*acq));
        break;
      }
      if (acq.error().code != pike::ErrorCode::kBusy ||
          attempt + 1 >= kMaxLockRetries) {
        co_return std::unexpected(std::move(acq.error()));
      }
      if (auto slept = co_await SleepOnLoopTask(
              weak_impl, std::chrono::milliseconds{25}, token);
          !slept) {
        co_return std::unexpected(std::move(slept.error()));
      }
      live = weak_impl.Get();
      if (!live) {
        co_return pike::Fail(pike::ErrorCode::kCancelled,
                             "model runtime destroyed while waiting for "
                             "credential lock");
      }
    }
    if (locked.has_value()) {
      auto disk_res = locked->Get(provider_name);
      if (!disk_res.has_value()) {
        co_return std::unexpected(std::move(disk_res.error()));
      }
      const auto& disk_opt = *disk_res;
      if (disk_opt.has_value() && disk_opt->IsOAuth() &&
          !disk_opt->access_token.empty()) {
        OAuthCredentialData disk_oauth =
            runtime_detail::ToOAuthCredentialData(*disk_opt);
        now = live->NowUnixSec();
        if (!disk_oauth.NeedsRefresh(now, min_expiry_sec)) {
          live->ApplyRefreshedOAuth(provider_name, disk_oauth);
          co_return disk_oauth.access_token;
        }
        current = std::move(disk_oauth);
      }
    }
  }

  // `token` ends the wait here, not the refresh.
  co_return co_await pike::AwaitAsyncOp<pike::Result<std::string>>(
      weak_impl,
      [weak_impl, provider_name = std::move(provider_name),
       current = std::move(current),
       locked = std::move(locked)](ModelRuntime::Impl& owner,
                                   auto on_complete) mutable -> pike::AsyncOp {
        auto st = std::make_shared<TrackedOp>();
        auto op = pike::StartTask(
            owner.http->Loop(),
            RotateOAuthTokenTask(weak_impl, std::move(provider_name),
                                 std::move(current), std::move(locked)),
            [weak_impl, st,
             on_complete](pike::Result<std::string> result) mutable {
              st->completed = true;
              if (auto* alive = weak_impl.Get(); alive && st->op_key != 0) {
                alive->in_flight_ops.erase(std::exchange(st->op_key, 0));
              }
              on_complete(std::move(result));
            });
        (void)AttachTrackedOp(weak_impl, st, std::move(op), on_complete,
                              "model runtime destroyed during OAuth refresh");
        return {};
      },
      [](pike::AsyncAbortReason r) -> pike::Result<std::string> {
        return pike::Fail(pike::ErrorCode::kCancelled,
                          r == pike::AsyncAbortReason::kOwnerDestroyed
                              ? "model runtime destroyed before OAuth refresh"
                              : "OAuth token refresh cancelled");
      },
      std::move(token));
}

pike::Task<pike::Status> WarmRouteConfigCommandsTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, std::string provider_name,
    pike::CancelToken token) {
  auto* live = weak_impl.Get();
  if (!live || live->is_mock || !live->catalog || !live->http) {
    co_return pike::Ok();
  }
  const auto route = live->catalog->EffectiveRoute(provider_name);
  if (!route.has_value()) co_return pike::Ok();

  std::vector<std::string> cmds;
  auto maybe_add = [&](const std::string& val) {
    if (!val.empty() && val.front() == '!') cmds.push_back(val);
  };
  maybe_add(route->api_key);
  maybe_add(route->stored_api_key);
  for (const auto& [k, v] : route->extra_headers) {
    (void)k;
    maybe_add(v);
  }
  for (const std::string& cmd : cmds) {
    if (token.IsCancelled()) {
      co_return pike::Fail(pike::ErrorCode::kCancelled,
                           "config value command cancelled");
    }
    live = weak_impl.Get();
    if (!live || !live->http) {
      co_return pike::Fail(pike::ErrorCode::kCancelled,
                           "model runtime destroyed during secret resolution");
    }
    (void)co_await pike::config::ResolveConfigValueAsync(live->http->Loop(),
                                                         cmd, token);
  }
  co_return pike::Ok();
}

pike::Task<pike::Result<std::string>> RunResolveApiKeyTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, std::string name,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "API key resolution cancelled");
  }
  auto* live = weak_impl.Get();
  if (!live) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed before API key resolution");
  }
  if (live->is_mock || !live->catalog) {
    co_return pike::Fail(pike::ErrorCode::kInvalidArgument,
                         "API key resolution requires a non-mock ModelRuntime");
  }
  if (auto st = ValidateProviderName(name); !st) {
    co_return std::unexpected(std::move(st.error()));
  }
  if (auto warmed =
          co_await WarmRouteConfigCommandsTask(weak_impl, name, token);
      !warmed) {
    co_return std::unexpected(std::move(warmed.error()));
  }
  live = weak_impl.Get();
  if (!live || !live->catalog) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed during API key resolution");
  }
  auto route = live->catalog->EffectiveRoute(name);
  if (!route) {
    co_return pike::Fail(pike::ErrorCode::kNotFound,
                         "Unknown provider '" + name + "'");
  }
  const auto auth = ResolveProviderAuth(name, *route);
  if (!auth.IsReady() || auth.api_key.empty()) {
    co_return pike::Fail(
        pike::ErrorCode::kAuthError,
        !auth.missing_hint.empty()
            ? auth.missing_hint
            : ("No API key configured for provider '" + name + "'"));
  }
  if (auth.auth_mode == RouteAuthMode::kOAuthBearer &&
      auth.source == ProviderAuthSource::kStored) {
    co_return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Provider '" + name + "' is configured with OAuth, not an API key");
  }
  co_return auth.api_key;
}

pike::Task<pike::Status> PrepareStreamAuthTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, std::string model_id,
    pike::CancelToken token) {
  if (token.IsCancelled()) co_return pike::Ok();
  auto* live = weak_impl.Get();
  if (!live || live->is_mock || !live->catalog) co_return pike::Ok();
  const auto resolved = live->ResolveRoute(model_id);
  if (!resolved.has_value()) co_return pike::Ok();
  const std::string provider = resolved->provider;
  if (auto warmed =
          co_await WarmRouteConfigCommandsTask(weak_impl, provider, token);
      !warmed) {
    co_return std::unexpected(std::move(warmed.error()));
  }
  live = weak_impl.Get();
  if (!live || !live->catalog) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed before stream");
  }
  // The route has no login when `--api-key` replaces it.
  const auto route = live->catalog->EffectiveRoute(provider);
  if (route.has_value() && route->stored_oauth.has_value() &&
      route->stored_oauth->NeedsRefresh(live->NowUnixSec(), 300)) {
    auto refreshed =
        co_await EnsureFreshOAuthTokenTask(weak_impl, provider, 300, token);
    if (!refreshed.has_value()) {
      co_return std::unexpected(std::move(refreshed.error()));
    }
  }
  co_return pike::Ok();
}

pike::Task<pike::Status> RunStreamTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, InferenceRequest request,
    ModelRuntime::EventCallback on_event, pike::CancelToken token) {
  if (auto prepared =
          co_await PrepareStreamAuthTask(weak_impl, request.model, token);
      !prepared.has_value()) {
    co_return std::unexpected(std::move(prepared.error()));
  }
  struct StreamState {
    pike::WeakHandle<ModelRuntime::Impl> weak{};
    std::shared_ptr<detail::InternalProviderAdapter> owned{};
    detail::InternalProviderAdapter* adapter{nullptr};
    pike::OpId op{0};
    std::uint64_t op_key{0};
    bool emitted_any{false}, aborted{false}, completed{false};

    void ClearTracking() {
      if (auto* live = weak.Get(); live && op_key != 0) {
        live->in_flight_ops.erase(std::exchange(op_key, 0));
      } else {
        op_key = 0;
      }
    }
    void CancelUnderlying() {
      aborted = true;
      ClearTracking();
      const auto active = std::exchange(op, 0);
      if (active == 0) return;
      if (owned)
        (void)owned->Cancel(active);
      else if (weak.Alive() && adapter)
        (void)adapter->Cancel(active);
    }
  };
  auto st = std::make_shared<StreamState>(StreamState{.weak = weak_impl});
  co_return co_await pike::AwaitAsyncOp<pike::Status>(
      weak_impl,
      [st, req = std::move(request), ev_cb = std::move(on_event)](
          ModelRuntime::Impl& impl, auto on_complete) mutable -> pike::AsyncOp {
        if (auto prep = PrepareStreamAdapter(impl, req, st->owned, st->adapter);
            !prep) {
          st->completed = true;
          on_complete(std::unexpected(std::move(prep.error())));
          return {};
        }

        auto finish_once = [st, on_complete](pike::Status status) mutable {
          if (st->completed) return;
          st->completed = true;
          st->ClearTracking();
          if (!status && st->emitted_any) {
            status.error().partial_output_emitted = true;
          }
          on_complete(std::move(status));
        };

        auto started = st->adapter->StartStream(
            req,
            [st, ev_cb = std::move(ev_cb)](const StreamEvent& ev) mutable {
              if (st->completed || st->aborted) return;
              st->emitted_any = true;
              if (ev_cb) ev_cb(ev);
            },
            finish_once);
        if (!started) {
          finish_once(std::unexpected(std::move(started.error())));
          return {};
        }
        st->op = *started;
        if (st->completed) return {};
        if (auto* live = st->weak.Get()) {
          st->op_key =
              live->TrackInFlightOp({.cancel = [st, finish_once]() mutable {
                st->CancelUnderlying();
                finish_once(pike::Fail(pike::ErrorCode::kCancelled,
                                       "model runtime destroyed during stream")
                                .WithPartialOutputEmitted(st->emitted_any));
              }});
        }
        return {.cancel = [st, finish_once]() mutable {
          st->CancelUnderlying();
          finish_once(
              pike::Fail(pike::ErrorCode::kCancelled, "stream cancelled")
                  .WithPartialOutputEmitted(st->emitted_any));
        }};
      },
      [st](pike::AsyncAbortReason reason) -> pike::Status {
        return reason == pike::AsyncAbortReason::kOwnerDestroyed
                   ? pike::Fail(pike::ErrorCode::kCancelled,
                                "model runtime destroyed before stream")
                   : pike::Fail(pike::ErrorCode::kCancelled, "stream cancelled")
                         .WithPartialOutputEmitted(st->emitted_any);
      },
      std::move(token), pike::AsyncCancelMode::kGracefulSettle);
}

pike::Task<pike::Result<CatalogRefreshReport>> RunRefreshTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, CatalogRefreshOptions opts,
    pike::CancelToken token, bool broadcast = true) {
  if (!token.IsCancelled()) {
    if (auto* live = weak_impl.Get();
        live && (live->is_mock || live->config.offline || !live->catalog)) {
      co_return CatalogRefreshReport{.models = live->AvailableModels()};
    }
  }
  co_return co_await pike::AwaitAsyncOp<pike::Result<CatalogRefreshReport>>(
      weak_impl,
      [weak_impl, opts = std::move(opts), broadcast](
          ModelRuntime::Impl& live, auto on_complete) mutable -> pike::AsyncOp {
        if (!live.catalog) {
          on_complete(pike::Fail(pike::ErrorCode::kCancelled,
                                 "model runtime destroyed before refresh"));
          return {};
        }
        auto st = std::make_shared<TrackedOp>();
        auto cb = [weak_impl, st, broadcast, on_complete](
                      pike::Result<CatalogRefreshReport> report) mutable {
          if (st->completed) return;
          st->completed = true;
          bool changed = false;
          if (auto* owner = weak_impl.Get()) {
            if (st->op_key != 0) {
              owner->in_flight_ops.erase(std::exchange(st->op_key, 0));
            }
            if (report) changed = owner->ApplyRefreshReport(*report);
          }
          if (changed && broadcast && !st->cancelled) {
            if (auto* owner = weak_impl.Get()) owner->BroadcastCatalogUpdated();
          }
          on_complete(std::move(report));
        };
        auto op = opts.provider.empty()
                      ? live.catalog->StartRefreshAll(std::move(cb), opts)
                      : live.catalog->StartRefreshProvider(opts.provider,
                                                           std::move(cb), opts);
        return AttachTrackedOp(weak_impl, st, std::move(op), on_complete,
                               "model runtime destroyed during refresh");
      },
      [](pike::AsyncAbortReason r) -> pike::Result<CatalogRefreshReport> {
        return pike::Fail(pike::ErrorCode::kCancelled,
                          r == pike::AsyncAbortReason::kOwnerDestroyed
                              ? "model runtime destroyed before refresh"
                              : "model catalog refresh cancelled");
      },
      std::move(token));
}

struct ProbeCtx {
  std::string prov{}, ep{};
  bool is_saved{false}, save_cache{true};
  std::shared_ptr<detail::CatalogEngine> owned{};
  detail::CatalogEngine* cat{nullptr};
  std::chrono::steady_clock::time_point started{};
};

pike::Result<ProbeCtx> PrepareProbeContext(ModelRuntime::Impl& live,
                                           const ProbeTarget& target,
                                           const ProbeOptions& opts) {
  if (!live.catalog.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider catalog is unavailable in mock runtime");
  }
  auto& catalog = *live.catalog;
  if (const auto* s = std::get_if<SavedProviderTarget>(&target)) {
    PIKE_TRY(ValidateProviderName(s->name));
    const auto r = catalog.EffectiveRoute(s->name);
    if (!r) {
      return pike::Fail(pike::ErrorCode::kNotFound,
                        "Unknown provider '" + s->name +
                            "'. Run 'pike provider list' to inspect "
                            "configured providers and presets.");
    }
    if (!r->protocol) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Invalid protocol '" + r->protocol_name +
                            "' configured for provider '" + s->name + "'");
    }
    const std::string url =
        r->base_url.empty()
            ? std::string{DefaultBaseUrlForProtocol(*r->protocol)}
            : r->base_url;
    PIKE_TRY(ValidateAndNormalizeUrl(url, s->allow_insecure_http));
    return ProbeCtx{s->name,
                    catalog.EndpointUrlForProvider(s->name),
                    true,
                    opts.save_cache,
                    {},
                    &catalog,
                    pike::EventLoop::Now()};
  }
  const auto& c = std::get<CandidateProviderTarget>(target);
  PIKE_TRY(ValidateProviderName(c.name));
  std::string raw = c.base_url;
  if (raw.empty()) {
    if (const auto* p = FindProviderPreset(c.name);
        p && !p->default_base_url.empty()) {
      raw = std::string{p->default_base_url};
    } else {
      raw = std::string{DefaultBaseUrlForProtocol(
          c.protocol.value_or(InferDefaultProtocol(c.name, "")))};
    }
  }
  PIKE_ASSIGN_OR_RETURN(const auto uc,
                        ValidateAndNormalizeUrl(raw, c.allow_insecure_http));
  const auto proto =
      c.protocol.value_or(InferDefaultProtocol(c.name, uc.normalized_url));
  detail::CatalogEngine::Config cfg{.cache_ttl = live.config.cache_ttl,
                                    .clock = live.config.clock};
  cfg.providers.emplace(
      c.name, ProviderRouteConfig{
                  .protocol = proto,
                  .protocol_name = std::string{ProviderProtocolName(proto)},
                  .base_url = uc.normalized_url,
                  .api_key_env = c.api_key_env,
                  .api_key = c.api_key,
                  .stored_api_key = c.stored_api_key,
                  .extra_headers = c.extra_headers});
  auto tmp =
      std::make_shared<detail::CatalogEngine>(*live.http, std::move(cfg));
  (void)tmp->ImportProviderRemote(c.name, catalog);
  std::string ep = tmp->EndpointUrlForProvider(c.name);
  auto* ptr = tmp.get();
  return ProbeCtx{
      c.name, std::move(ep),         false, opts.save_cache, std::move(tmp),
      ptr,    pike::EventLoop::Now()};
}

ProviderProbeResult BuildProbeResult(const ProbeCtx& ctx,
                                     CatalogRefreshReport report,
                                     ModelRuntime::Impl* owner,
                                     bool& broadcast) {
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      pike::EventLoop::Now() - ctx.started)
                      .count();
  ProviderProbeResult out{.provider = ctx.prov,
                          .endpoint_url = ctx.ep,
                          .latency_ms = std::max<std::int64_t>(0, ms),
                          .cache_warning = std::move(report.cache_save_error)};
  for (const auto& pr : report.providers) {
    if (pr.provider == ctx.prov) {
      out.http_status = pr.http_status;
      out.error_message = pr.error_message;
      out.ok = pr.outcome == ProviderRefreshOutcome::kUpdated ||
               pr.outcome == ProviderRefreshOutcome::kNotModified ||
               pr.outcome == ProviderRefreshOutcome::kSkippedFresh;
      break;
    }
  }
  if (!out.ok) return out;
  auto* src = ctx.owned
                  ? ctx.owned.get()
                  : (owner && owner->catalog ? &(*owner->catalog) : nullptr);
  if (src) {
    out.models = src->ModelsForProvider(ctx.prov, true);
    out.model_count = out.models.size();
    for (const auto& m : out.models) {
      if (m.kind == ModelKind::kChat && out.sample_model_ids.size() < 5) {
        out.sample_model_ids.push_back(m.id);
      }
    }
    if (out.sample_model_ids.empty()) {
      for (const auto& m : out.models) {
        if (out.sample_model_ids.size() < 5) {
          out.sample_model_ids.push_back(m.id);
        }
      }
    }
  }
  if (owner && owner->catalog) {
    if (ctx.is_saved) {
      owner->RefreshActiveModelIfEmpty();
      owner->SyncScopedModelsFromCatalog();
      broadcast = true;
    } else if (ctx.save_cache && ctx.owned) {
      if (owner->catalog->ImportProviderRemote(ctx.prov, *ctx.owned) &&
          !owner->config.cache_path.empty()) {
        if (const auto s = owner->catalog->SaveCache(); !s) {
          out.cache_warning = s.error().message;
        }
      }
      if (const auto pst = owner->FindProvider(ctx.prov); pst && pst->ready) {
        owner->RefreshActiveModelIfEmpty();
        owner->SyncScopedModelsFromCatalog();
        broadcast = true;
      }
    }
  }
  return out;
}

pike::Task<pike::Result<ProviderProbeResult>> RunProbeTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, ProbeTarget target,
    ProbeOptions opts, pike::CancelToken token) {
  if (!token.IsCancelled()) {
    if (auto* live = weak_impl.Get();
        live && (live->is_mock || !live->http || !live->catalog)) {
      co_return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "ModelRuntime::Providers().Probe requires an HTTP-backed runtime");
    }
  }
  co_return co_await pike::AwaitAsyncOp<pike::Result<ProviderProbeResult>>(
      weak_impl,
      [weak_impl, target = std::move(target), opts](
          ModelRuntime::Impl& live, auto on_complete) mutable -> pike::AsyncOp {
        if (!live.http || !live.catalog) {
          on_complete(pike::Fail(pike::ErrorCode::kCancelled,
                                 "model runtime destroyed before probe"));
          return {};
        }
        auto prepared = PrepareProbeContext(live, target, opts);
        if (!prepared) {
          on_complete(std::unexpected(std::move(prepared.error())));
          return {};
        }
        auto st = std::make_shared<TrackedOp>();
        auto ctx = std::make_shared<ProbeCtx>(std::move(*prepared));
        auto cb = [weak_impl, st, ctx, on_complete](
                      pike::Result<CatalogRefreshReport> report) mutable {
          if (st->completed) return;
          st->completed = true;
          auto* owner = weak_impl.Get();
          if (owner && st->op_key != 0) {
            owner->in_flight_ops.erase(std::exchange(st->op_key, 0));
          }
          if (!report)
            return on_complete(std::unexpected(std::move(report.error())));
          bool broadcast = false;
          ProviderProbeResult out =
              BuildProbeResult(*ctx, std::move(*report), owner, broadcast);
          if (broadcast && !st->cancelled) {
            if (auto* lo = weak_impl.Get()) lo->BroadcastCatalogUpdated();
          }
          on_complete(std::move(out));
        };
        auto op = ctx->cat->StartRefreshProvider(
            ctx->prov, std::move(cb),
            {.provider = ctx->prov,
             .force_refresh = true,
             .connect_timeout = opts.connect_timeout,
             .total_timeout = opts.total_timeout,
             .save_cache = ctx->is_saved && opts.save_cache});
        return AttachTrackedOp(weak_impl, st, std::move(op), on_complete,
                               "model runtime destroyed during probe");
      },
      [](pike::AsyncAbortReason r) -> pike::Result<ProviderProbeResult> {
        return pike::Fail(pike::ErrorCode::kCancelled,
                          r == pike::AsyncAbortReason::kOwnerDestroyed
                              ? "model runtime destroyed before probe"
                              : "provider probe cancelled");
      },
      std::move(token));
}

pike::Task<pike::Status> RunPrepareForExecutionTask(
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, ExecCatalogOptions opts,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "exec catalog preparation cancelled");
  }
  auto* live = weak_impl.Get();
  if (!live) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed before exec preparation");
  }
  if (live->is_mock) co_return pike::Ok();
  if (!live->catalog) {
    co_return pike::Fail(pike::ErrorCode::kInternal,
                         "ModelRuntime catalog unavailable");
  }
  const std::string prov = live->ResolveExecProvider(opts);
  if (prov.empty()) {
    co_return pike::Fail(
        pike::ErrorCode::kAuthError,
        "No configured LLM providers are ready. Run 'pike provider add' or "
        "'pike provider login <provider>' to configure a provider.");
  }
  const auto st = live->FindProvider(prov);
  if (!st) {
    co_return pike::Fail(pike::ErrorCode::kNotFound,
                         "Unknown provider '" + prov + "'.");
  }
  if (!st->ready) {
    co_return pike::Fail(st->protocol ? pike::ErrorCode::kAuthError
                                      : pike::ErrorCode::kInvalidArgument,
                         st->missing_reason);
  }
  if (live->config.offline) co_return pike::Ok();
  if (live->catalog->HasProviderCache(prov)) {
    if (live->catalog->IsProviderCacheStale(prov)) {
      live->StartBackgroundRefresh(prov);
    }
    co_return pike::Ok();
  }

  const auto bounded = opts.cold_probe_timeout.count() > 0
                           ? opts.cold_probe_timeout
                           : std::chrono::milliseconds{1500};
  struct Control {
    pike::CancelSource cancel{};
    bool caller_cancelled{false}, timed_out{false};
  };
  auto ctl = std::make_shared<Control>();
  pike::CancelToken::Registration cancel_reg;
  if (token.CanBeCancelled()) {
    cancel_reg = token.OnCancel([ctl]() {
      ctl->caller_cancelled = true;
      ctl->cancel.Cancel();
    });
  }
  pike::ScopedLoopTimer timer;
  if (live->http) {
    timer.ScheduleAfter(live->http->Loop(), bounded, [ctl]() {
      ctl->timed_out = true;
      ctl->cancel.Cancel();
    });
  }
  auto res = co_await RunRefreshTask(weak_impl,
                                     {.provider = prov,
                                      .force_refresh = true,
                                      .connect_timeout = bounded,
                                      .total_timeout = bounded,
                                      .save_cache = true},
                                     ctl->cancel.Token());
  timer.Cancel();
  cancel_reg.Reset();

  live = weak_impl.Get();
  if (!live) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed during exec preparation");
  }
  if (ctl->caller_cancelled) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "exec catalog preparation cancelled");
  }
  if (ctl->timed_out) {
    live->diagnostics.push_back(
        "Timed out probing /models for provider '" + prov + "' (" +
        std::to_string(bounded.count()) +
        "ms); continuing with declared/heuristic metadata");
    co_return pike::Ok();
  }
  if (!res) {
    live->diagnostics.push_back(
        "Failed probing /models for provider '" + prov + "': " +
        res.error().message + "; continuing with declared/heuristic metadata");
    co_return pike::Ok();
  }
  for (const auto& pr : res->providers) {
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
    pike::WeakHandle<ModelRuntime::Impl> weak_impl, ReloadOptions opts,
    pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "provider reload cancelled");
  }
  auto* live = weak_impl.Get();
  if (!live) {
    co_return pike::Fail(pike::ErrorCode::kCancelled,
                         "model runtime destroyed before reload");
  }
  if (auto st = live->ReloadFromDisk(true); !st) {
    co_return std::unexpected(std::move(st.error()));
  }
  std::optional<CatalogRefreshReport> refresh_report;
  if (opts.refresh_catalog && !live->config.offline) {
    auto r = co_await RunRefreshTask(weak_impl,
                                     {.force_refresh = opts.force_refresh,
                                      .connect_timeout = opts.connect_timeout,
                                      .total_timeout = opts.total_timeout,
                                      .save_cache = true},
                                     std::move(token), false);
    live = weak_impl.Get();
    if (!live) {
      co_return pike::Fail(pike::ErrorCode::kCancelled,
                           "model runtime destroyed during reload");
    }
    if (!r) {
      live->BroadcastCatalogUpdated();
      co_return std::unexpected(std::move(r.error()));
    }
    refresh_report = std::move(*r);
    live->RefreshActiveModelIfEmpty();
  }
  ReloadReport report{.models = live->AvailableModels(),
                      .provider_statuses = live->ProviderStatuses(),
                      .diagnostics = live->diagnostics,
                      .refresh = std::move(refresh_report)};
  live->BroadcastCatalogUpdated();
  co_return report;
}

}  // namespace runtime_tasks

// ---- Public ModelRuntime Factories & Facet Views ----

ModelRuntime::ModelRuntime(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}

pike::Result<ModelRuntime> ModelRuntime::Open(pike::HttpClient& http,
                                              OpenOptions options) {
  bool use_mock = false;
  if (options.provider_override == "mock") {
    if (!options.allow_env_mock) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Mock provider is disabled for this operation");
    }
    use_mock = true;
  } else if (options.provider_override.empty() && options.allow_env_mock) {
    if (const char* pe = std::getenv("PIKE_PROVIDER");
        pe && std::string_view{pe} == "mock") {
      use_mock = true;
    }
  }
  if (use_mock) {
    PIKE_ASSIGN_OR_RETURN(auto script, MockScriptFromEnv());
    auto rt = ModelRuntime::CreateMock(std::move(script));
    if (!options.model_scope_patterns.empty()) {
      rt.impl_->config.enabled_models = options.model_scope_patterns;
      rt.impl_->SyncScopedModelsFromCatalog();
    }
    return rt;
  }
  PIKE_ASSIGN_OR_RETURN(auto dirs, runtime_detail::ResolveDiskDirs(options));
  PIKE_ASSIGN_OR_RETURN(auto loaded,
                        runtime_detail::LoadDiskRuntimeState(dirs, options));
  return ModelRuntime{std::make_unique<Impl>(
      http, std::move(dirs), std::move(options), std::move(loaded))};
}

void SetModelRuntimeTimerHooksForTests(ModelRuntime& runtime,
                                       pike::TimerHooks hooks) {
  if (runtime.impl_) {
    runtime.impl_->timer_hooks = std::move(hooks);
  }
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

std::span<const InferenceRequest>
ModelRuntime::ConstInferenceView::RecordedRequests() const noexcept {
  return (impl_ && impl_->is_mock && impl_->mock_adapter)
             ? impl_->mock_adapter->RecordedRequests()
             : std::span<const InferenceRequest>{};
}
bool ModelRuntime::ConstInferenceView::IsMock() const noexcept {
  return impl_ && impl_->is_mock;
}
pike::Task<pike::Status> ModelRuntime::InferenceView::Stream(
    InferenceRequest req, EventCallback cb, pike::CancelToken tok) const {
  return impl_ ? runtime_tasks::RunStreamTask(impl_->lifetime.Weak(),
                                              std::move(req), std::move(cb),
                                              std::move(tok))
               : runtime_tasks::NullRuntimeTask<pike::Status>();
}
std::span<const InferenceRequest>
ModelRuntime::InferenceView::RecordedRequests() const noexcept {
  return ConstInferenceView{*this}.RecordedRequests();
}
bool ModelRuntime::InferenceView::IsMock() const noexcept {
  return ConstInferenceView{*this}.IsMock();
}

std::vector<ModelInfo> ModelRuntime::ConstCatalogView::AvailableModels() const {
  return ConstImpl() ? ConstImpl()->AvailableModels()
                     : std::vector<ModelInfo>{};
}
std::vector<ProviderStatus> ModelRuntime::ConstCatalogView::ProviderStatuses()
    const {
  return ConstImpl() ? ConstImpl()->ProviderStatuses()
                     : std::vector<ProviderStatus>{};
}
std::optional<ProviderStatus> ModelRuntime::ConstCatalogView::FindProvider(
    std::string_view name) const {
  return ConstImpl() ? ConstImpl()->FindProvider(name) : std::nullopt;
}
std::vector<std::string> ModelRuntime::ConstCatalogView::Diagnostics() const {
  return ConstImpl() ? ConstImpl()->diagnostics : std::vector<std::string>{};
}
std::string ModelRuntime::ConstCatalogView::DefaultModel() const {
  const auto* i = ConstImpl();
  if (!i) return {};
  if (!i->config.default_model.empty()) return i->config.default_model;
  if (i->active_model.empty()) return {};
  return (i->is_mock || i->active_provider.empty())
             ? i->active_model
             : (i->active_provider + "/" + i->active_model);
}
std::optional<ModelInfo> ModelRuntime::ConstCatalogView::ResolveModel(
    std::string_view spec) const {
  return ConstImpl() ? ConstImpl()->ResolveModelInfo(spec) : std::nullopt;
}
pike::Status ModelRuntime::ConstCatalogView::ValidateModel(
    std::string_view spec) const {
  const auto* i = ConstImpl();
  if (!i) return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  if (i->is_mock) {
    if (!i->mock_adapter || i->mock_adapter->Models().empty() || spec.empty() ||
        i->ResolveModelInfo(spec)) {
      return pike::Ok();
    }
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "mock model '" + std::string{spec} + "' not found");
  }
  PIKE_ASSIGN_OR_RETURN(const auto r, i->ResolveRoute(spec));
  (void)r;
  return pike::Ok();
}
ProviderWireInfo ModelRuntime::ConstCatalogView::ResolveWireInfo(
    std::string_view provider) const {
  const auto* i = ConstImpl();
  if (!i) return {};
  if (const auto st = i->FindProvider(provider)) {
    if (!st->protocol) return {.api = {}, .base_url = st->base_url};
    return {
        .api = std::string{ProtocolWireApiName(*st->protocol)},
        .base_url = st->base_url.empty()
                        ? std::string{DefaultBaseUrlForProtocol(*st->protocol)}
                        : st->base_url};
  }
  if (const auto* p = FindProviderPreset(provider)) {
    return {.api = std::string{ProtocolWireApiName(p->protocol)},
            .base_url = std::string{p->default_base_url}};
  }
  return {.api = std::string{
              ProtocolWireApiName(ProviderProtocol::kOpenAiChatCompletions)}};
}
std::string ModelRuntime::ConstCatalogView::ExtractProviderPrefix(
    std::string_view spec) const {
  return ConstImpl() ? ConstImpl()->ExtractProviderPrefix(spec) : std::string{};
}
std::optional<ProviderRouteConfig>
ModelRuntime::ConstCatalogView::EffectiveRouteFor(
    std::string_view spec, std::string_view provider_hint) const {
  const auto* i = ConstImpl();
  if (!i || i->is_mock || !i->catalog) return std::nullopt;
  const auto res = spec.empty()
                       ? i->ResolveRoute(spec)
                       : i->ResolveRouteExplicit(
                             spec, provider_hint.empty()
                                       ? std::string_view{i->default_provider}
                                       : provider_hint);
  const std::string prov =
      (res && !res->provider.empty())
          ? res->provider
          : (!provider_hint.empty() ? std::string{provider_hint}
                                    : i->ExtractProviderPrefix(spec));
  return prov.empty() ? std::nullopt : i->catalog->EffectiveRoute(prov);
}
PromptCacheScope ModelRuntime::ConstCatalogView::PromptCacheScopeFor(
    std::string_view spec, std::string_view provider_hint) const {
  const auto route = EffectiveRouteFor(spec, provider_hint);
  return route ? route->prompt_cache_scope : PromptCacheScope::kPrefix;
}
PromptCacheScope ModelRuntime::ConstCatalogView::DefaultPromptCacheScopeFor(
    std::string_view spec, std::string_view provider_hint) const {
  const auto route = EffectiveRouteFor(spec, provider_hint);
  if (!route) return PromptCacheScope::kPrefix;
  return route->prompt_cache_scope_configured
             ? DefaultPromptCacheScope(route->protocol)
             : route->prompt_cache_scope;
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
  const auto* i = ConstImpl();
  if (!i) return false;
  if (i->is_mock) return true;
  return std::ranges::any_of(i->ProviderStatuses(), &ProviderStatus::ready);
}
bool ModelRuntime::ConstCatalogView::IsOffline() const noexcept {
  const auto* i = ConstImpl();
  return i && (i->is_mock || i->config.offline);
}
bool ModelRuntime::ConstCatalogView::HasProviderCache(
    std::string_view prov) const {
  const auto* i = ConstImpl();
  return i && i->catalog && i->catalog->HasProviderCache(prov);
}
bool ModelRuntime::ConstCatalogView::IsProviderCacheStale(
    std::string_view prov) const {
  const auto* i = ConstImpl();
  return !i || !i->catalog || i->catalog->IsProviderCacheStale(prov);
}
CacheLoadReport ModelRuntime::ConstCatalogView::LastCacheLoadReport() const {
  return ConstImpl() ? ConstImpl()->last_cache_report : CacheLoadReport{};
}
pike::Result<ResolvedSelection>
ModelRuntime::ConstCatalogView::ResolveSelection(
    const SelectionSpec& spec) const {
  return ConstImpl()
             ? ConstImpl()->ResolveSelection(spec)
             : pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
}
std::vector<ScopedModel> ModelRuntime::ConstCatalogView::ScopedModels() const {
  return ConstImpl() ? ConstImpl()->scoped_models : std::vector<ScopedModel>{};
}
std::optional<ModelCyclePlan> ModelRuntime::ConstCatalogView::PlanModelCycle(
    std::string_view active_model, bool backward) const {
  return ConstImpl() ? ConstImpl()->PlanModelCycle(active_model, backward)
                     : std::nullopt;
}
std::optional<ThinkingLevel> ModelRuntime::ConstCatalogView::PlanThinkingCycle(
    std::string_view active_model, ThinkingLevel active_thinking) const {
  const auto* i = ConstImpl();
  if (!i) return std::nullopt;
  const auto info = i->ResolveModelInfo(active_model);
  if (info && !info->SupportsReasoning()) return std::nullopt;
  const auto lvls = pike::ai::AvailableThinkingLevels(info);
  if (lvls.size() <= 1) return std::nullopt;
  for (std::size_t idx = 0; idx < lvls.size(); ++idx) {
    if (lvls[idx] == active_thinking) return lvls[(idx + 1) % lvls.size()];
  }
  return lvls.front();
}

pike::Result<ModelRuntime::CatalogView::PreparedModel>
ModelRuntime::CatalogView::PrepareModel(std::string_view spec) const {
  const auto* i = ConstImpl();
  if (!i) return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  PreparedModel choice{i};
  if (i->is_mock) {
    PIKE_TRY(ValidateModel(spec));
    choice.info_ = i->ResolveModelInfo(spec);
    if (choice.info_) {
      choice.provider_ = choice.info_->provider;
      choice.model_ = choice.info_->id;
    } else {
      choice.provider_ = i->active_provider;
      choice.model_ = spec.empty() ? i->active_model : std::string{spec};
    }
  } else {
    PIKE_ASSIGN_OR_RETURN(auto route, i->ResolveRoute(spec));
    choice.provider_ = std::move(route.provider);
    choice.model_ = std::move(route.bare_model);
    choice.info_ = std::move(route.model_info);
  }
  return choice;
}

void ModelRuntime::CatalogView::ActivateModel(PreparedModel choice) const {
  auto* i = MutableImpl();
  if (!i || i != choice.owner_) return;
  i->active_provider = std::move(choice.provider_);
  i->active_model = std::move(choice.model_);
}

pike::Result<std::optional<ModelInfo>> ModelRuntime::CatalogView::SelectModel(
    std::string_view spec) const {
  PIKE_ASSIGN_OR_RETURN(auto choice, PrepareModel(spec));
  auto info = std::move(choice.info_);
  ActivateModel(std::move(choice));
  return info;
}
void ModelRuntime::CatalogView::SetScopedModels(
    std::vector<ScopedModel> scoped) const {
  if (auto* i = MutableImpl()) {
    i->scoped_models = std::move(scoped);
    i->user_overrode_scoped_models = true;
  }
}
pike::Task<pike::Result<CatalogRefreshReport>>
ModelRuntime::CatalogView::Refresh(CatalogRefreshOptions opts,
                                   pike::CancelToken tok) const {
  auto* i = MutableImpl();
  return i ? runtime_tasks::RunRefreshTask(i->lifetime.Weak(), std::move(opts),
                                           std::move(tok))
           : runtime_tasks::NullRuntimeTask<
                 pike::Result<CatalogRefreshReport>>();
}
pike::Task<pike::Status> ModelRuntime::CatalogView::PrepareForExecution(
    ExecCatalogOptions opts, pike::CancelToken tok) const {
  auto* i = MutableImpl();
  return i ? runtime_tasks::RunPrepareForExecutionTask(
                 i->lifetime.Weak(), std::move(opts), std::move(tok))
           : runtime_tasks::NullRuntimeTask<pike::Status>();
}
CatalogSubscription ModelRuntime::CatalogView::SubscribeUpdated(
    std::function<void()> cb) const {
  auto* i = MutableImpl();
  if (!i || !cb) return {};
  const std::uint64_t id = i->next_subscriber_id++;
  i->subscribers.emplace(id, std::move(cb));
  const auto weak = i->lifetime.Weak();
  return CatalogSubscription(
      [weak](std::uint64_t sub_id) {
        if (auto* o = weak.Get()) o->subscribers.erase(sub_id);
      },
      id);
}

pike::Task<pike::Result<ProviderProbeResult>>
ModelRuntime::ProviderAdminView::Probe(ProbeTarget target, ProbeOptions opts,
                                       pike::CancelToken tok) const {
  return impl_ ? runtime_tasks::RunProbeTask(impl_->lifetime.Weak(),
                                             std::move(target), std::move(opts),
                                             std::move(tok))
               : runtime_tasks::NullRuntimeTask<
                     pike::Result<ProviderProbeResult>>();
}
pike::Result<AddProviderResult> ModelRuntime::ProviderAdminView::Add(
    const AddProviderRequest& req) const {
  if (!impl_)
    return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  PIKE_TRY(impl_->RequireDiskBacked("Add"));
  PIKE_ASSIGN_OR_RETURN(
      auto res, runtime_detail::PersistAddProvider(impl_->disk_dirs, req));
  PIKE_TRY(impl_->ReloadFromDisk(false));
  impl_->BroadcastCatalogUpdated();
  return res;
}
pike::Result<LoginProviderResult> ModelRuntime::ProviderAdminView::Login(
    std::string_view name, std::string_view api_key) const {
  if (!impl_)
    return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  PIKE_TRY(impl_->RequireDiskBacked("Login"));
  PIKE_ASSIGN_OR_RETURN(
      auto creds_path, runtime_detail::PersistLoginProvider(
                           impl_->disk_dirs,
                           impl_->open_options.project_trusted, name, api_key));
  PIKE_TRY(impl_->ReloadFromDisk(false));
  const auto st = impl_->FindProvider(name);
  LoginProviderResult res{.name = std::string{name},
                          .credentials_path = std::move(creds_path),
                          .ready = st && st->ready};
  impl_->BroadcastCatalogUpdated();
  return res;
}
pike::Result<LoginProviderResult> ModelRuntime::ProviderAdminView::LoginOAuth(
    std::string_view name, const OAuthCredentialData& credential) const {
  if (!impl_)
    return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  PIKE_TRY(impl_->RequireDiskBacked("LoginOAuth"));
  PIKE_ASSIGN_OR_RETURN(
      auto creds_path,
      runtime_detail::PersistLoginOAuthProvider(
          impl_->disk_dirs, impl_->open_options.project_trusted, name,
          credential));
  PIKE_TRY(impl_->ReloadFromDisk(false));
  const auto st = impl_->FindProvider(name);
  LoginProviderResult res{.name = std::string{name},
                          .credentials_path = std::move(creds_path),
                          .ready = st && st->ready};
  impl_->BroadcastCatalogUpdated();
  return res;
}
bool ModelRuntime::ProviderAdminView::UsesCredentialEnvironment(
    std::string_view name) const {
  if (!impl_) return false;
  const auto references = [name](std::string_view value) {
    return pike::config::ConfigValueReferencesEnv(value, name);
  };
  for (const auto& [provider, route] : impl_->config.providers) {
    (void)provider;
    if (route.api_key_env == name || references(route.api_key) ||
        references(route.stored_api_key) ||
        std::ranges::any_of(route.extra_headers, [&](const auto& entry) {
          return references(entry.second);
        })) {
      return true;
    }
  }
  return std::ranges::any_of(
      impl_->config.stored_api_keys,
      [&](const auto& entry) { return references(entry.second); });
}

pike::Task<pike::Result<std::string>>
ModelRuntime::ProviderAdminView::ResolveApiKey(std::string_view name,
                                               pike::CancelToken tok) const {
  return impl_ ? runtime_tasks::RunResolveApiKeyTask(
                     impl_->lifetime.Weak(), std::string{name}, std::move(tok))
               : runtime_tasks::NullRuntimeTask<pike::Result<std::string>>();
}
pike::Status ModelRuntime::ProviderAdminView::SetProject(
    std::string cwd, bool project_trusted) const {
  if (!impl_ || !impl_->disk_backed) return pike::Ok();
  impl_->disk_dirs.cwd = std::move(cwd);
  impl_->open_options.project_trusted = project_trusted;
  PIKE_TRY(impl_->ReloadFromDisk(false));
  impl_->BroadcastCatalogUpdated();
  return pike::Ok();
}
pike::Result<bool> ModelRuntime::ProviderAdminView::Logout(
    std::string_view name) const {
  if (!impl_)
    return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  PIKE_TRY(impl_->RequireDiskBacked("Logout"));
  PIKE_TRY(ValidateProviderName(name));
  PIKE_ASSIGN_OR_RETURN(
      const bool removed,
      pike::config::ProviderCredentialStore{impl_->disk_dirs.data_dir}.Remove(
          name));
  if (removed) {
    PIKE_TRY(impl_->ReloadFromDisk(false));
    impl_->BroadcastCatalogUpdated();
  }
  return removed;
}
pike::Result<RemoveProviderResult> ModelRuntime::ProviderAdminView::Remove(
    std::string_view name) const {
  if (!impl_)
    return pike::Fail(pike::ErrorCode::kInternal, "null ModelRuntime");
  PIKE_TRY(impl_->RequireDiskBacked("Remove"));
  PIKE_ASSIGN_OR_RETURN(
      auto res, runtime_detail::PersistRemoveProvider(impl_->disk_dirs, name));
  if (res.removed_config || res.removed_credential) {
    PIKE_TRY(impl_->ReloadFromDisk(false));
    impl_->BroadcastCatalogUpdated();
  }
  return res;
}
pike::Task<pike::Result<ReloadReport>> ModelRuntime::ProviderAdminView::Reload(
    ReloadOptions opts, pike::CancelToken tok) const {
  return impl_ ? runtime_tasks::RunReloadTask(impl_->lifetime.Weak(),
                                              std::move(opts), std::move(tok))
               : runtime_tasks::NullRuntimeTask<pike::Result<ReloadReport>>();
}

}  // namespace pike::ai
