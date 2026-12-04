#include "ModelRuntimeDisk.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits.h>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::ai::detail {
namespace {

using pike::TrimAscii;

DeclaredModelEntry ConvertDeclaredModel(
    const pike::config::DeclaredModelConfig& src) {
  DeclaredModelEntry out{};
  out.id = src.id;
  out.name = src.name;
  out.context_window = src.context_window;
  out.max_output_tokens = src.max_output_tokens;
  for (const std::string& raw_mod : src.input_modalities) {
    if (const auto parsed = ParseInputModality(raw_mod);
        parsed.has_value() &&
        std::find(out.input_modalities.begin(), out.input_modalities.end(),
                  *parsed) == out.input_modalities.end()) {
      out.input_modalities.push_back(*parsed);
    }
  }
  if (src.reasoning_levels.has_value()) {
    std::vector<ThinkingLevel> parsed_levels;
    for (const std::string& raw_lvl : *src.reasoning_levels) {
      if (const auto parsed = ParseThinkingLevel(raw_lvl);
          parsed.has_value() && *parsed != ThinkingLevel::kOff &&
          std::find(parsed_levels.begin(), parsed_levels.end(), *parsed) ==
              parsed_levels.end()) {
        parsed_levels.push_back(*parsed);
      }
    }
    std::sort(parsed_levels.begin(), parsed_levels.end(),
              [](ThinkingLevel a, ThinkingLevel b) {
                return static_cast<std::uint8_t>(a) <
                       static_cast<std::uint8_t>(b);
              });
    out.reasoning_levels = std::move(parsed_levels);
  }
  if (src.pricing.has_value()) {
    out.pricing = ModelPricing{
        .input_per_million = src.pricing->input_per_million,
        .output_per_million = src.pricing->output_per_million,
        .cache_read_per_million = src.pricing->cache_read_per_million,
        .cache_write_per_million = src.pricing->cache_write_per_million,
        .cache_write_1h_per_million = src.pricing->cache_write_1h_per_million,
    };
  }
  return out;
}

pike::Result<std::map<std::string, std::string>> LoadStoredApiKeys(
    std::string_view data_dir) {
  std::map<std::string, std::string> out;
  if (data_dir.empty()) {
    return out;
  }
  const pike::config::ProviderCredentialStore store{data_dir};
  PIKE_ASSIGN_OR_RETURN(const auto creds, store.LoadAll());
  for (const auto& [name, cred] : creds) {
    if (!cred.api_key.empty()) {
      out.emplace(name, cred.api_key);
    }
  }
  return out;
}

pike::config::LoadedSettings LoadEffectiveSettings(
    const ResolvedDiskDirs& dirs, std::optional<bool> project_trusted,
    std::vector<std::string>* diagnostics = nullptr) {
  if (project_trusted.has_value()) {
    return pike::config::LoadSettings(dirs.cwd, dirs.config_dir,
                                      *project_trusted);
  }
  const pike::config::LoadedSettings user_only =
      pike::config::LoadSettings(dirs.cwd, dirs.config_dir,
                                 /*project_trusted=*/false);
  const pike::config::ResolvedProjectTrust trust =
      pike::config::ResolveProjectTrust(
          pike::config::ResolveProjectTrustOptions{
              .cwd = dirs.cwd,
              .config_dir = dirs.config_dir,
              .trust_override = std::nullopt,
              .default_project_trust = user_only.user.default_project_trust,
              .has_ui = false,
          });
  if (diagnostics != nullptr) {
    for (const auto& diag : trust.diagnostics) {
      if (!diag.message.empty()) {
        diagnostics->push_back(diag.message);
      }
    }
  }
  if (!trust.trusted) {
    return user_only;
  }
  return pike::config::LoadSettings(dirs.cwd, dirs.config_dir,
                                    /*project_trusted=*/true);
}

std::string ExtractKnownProviderPrefixFromConfig(const RuntimeConfig& cfg,
                                                 std::string_view pattern) {
  const std::string_view trimmed = TrimAscii(pattern);
  if (const std::size_t slash = trimmed.find('/');
      slash != std::string_view::npos && slash > 0) {
    const std::string candidate{trimmed.substr(0, slash)};
    if (FindProviderPreset(candidate) != nullptr ||
        cfg.providers.contains(candidate)) {
      return candidate;
    }
  }
  return {};
}

pike::Result<std::string> ResolveApiKeyOverrideTarget(
    const RuntimeConfig& cfg, std::string_view effective_provider,
    std::string_view model_pattern,
    const std::vector<std::string>& model_scope_patterns) {
  if (!effective_provider.empty()) {
    return std::string{effective_provider};
  }
  if (std::string from_model =
          ExtractKnownProviderPrefixFromConfig(cfg, model_pattern);
      !from_model.empty()) {
    return from_model;
  }
  for (const std::string& raw : model_scope_patterns) {
    std::size_t start = 0;
    while (start <= raw.size()) {
      const std::size_t comma = raw.find(',', start);
      const std::string_view item =
          comma == std::string::npos
              ? std::string_view{raw}.substr(start)
              : std::string_view{raw}.substr(start, comma - start);
      if (std::string from_scope =
              ExtractKnownProviderPrefixFromConfig(cfg, item);
          !from_scope.empty()) {
        return from_scope;
      }
      if (comma == std::string::npos) {
        break;
      }
      start = comma + 1;
    }
  }
  if (!cfg.default_provider.empty()) {
    return cfg.default_provider;
  }
  if (cfg.providers.size() == 1) {
    return cfg.providers.begin()->first;
  }
  return pike::Fail(
      pike::ErrorCode::kInvalidArgument,
      "--api-key could not determine target provider; specify --provider "
      "<name> or qualify --model/--models as <provider>/<model>");
}

void ApplyApiKeyToRuntimeConfig(RuntimeConfig& cfg, const std::string& target,
                                std::string_view api_key) {
  if (target.empty() || api_key.empty()) {
    return;
  }
  auto it = cfg.providers.find(target);
  if (it == cfg.providers.end()) {
    if (const auto* preset = FindProviderPreset(target); preset != nullptr) {
      ProviderRouteConfig route{};
      route.protocol = preset->protocol;
      route.protocol_name = std::string{ProviderProtocolName(preset->protocol)};
      route.base_url = std::string{preset->default_base_url};
      route.api_key = std::string{api_key};
      cfg.providers.emplace(target, std::move(route));
    }
    return;
  }
  it->second.api_key = std::string{api_key};
}

bool DefaultModelBelongsToProvider(std::string_view default_model,
                                   std::string_view provider_name) noexcept {
  const std::size_t slash = default_model.find('/');
  if (slash == std::string_view::npos || slash == 0) {
    return false;
  }
  return default_model.substr(0, slash) == provider_name;
}

void StripAuthHeaders(std::map<std::string, std::string>& headers) {
  std::erase_if(headers, [](const auto& kv) {
    return HasExplicitAuthHeader({{kv.first, "x"}});
  });
}

}  // namespace

bool IsOfflineEnv() noexcept {
  const char* raw = std::getenv("PIKE_OFFLINE");
  if (raw == nullptr || *raw == '\0') {
    return false;
  }
  const std::string lower = pike::ToLowerAscii(pike::TrimAscii(raw));
  return lower == "1" || lower == "true" || lower == "yes" || lower == "on";
}

pike::Result<ResolvedDiskDirs> ResolveDiskDirs(const OpenOptions& options) {
  ResolvedDiskDirs out{};
  out.cwd = options.cwd;
  if (out.cwd.empty()) {
    std::array<char, PATH_MAX> buf{};
    if (::getcwd(buf.data(), buf.size()) != nullptr) {
      out.cwd = buf.data();
    } else {
      out.cwd = ".";
    }
  }
  PIKE_ASSIGN_OR_RETURN(out.config_dir,
                        pike::config::ResolveConfigDir(options.config_dir));
  PIKE_ASSIGN_OR_RETURN(out.data_dir,
                        pike::config::ResolveDataDir(options.data_dir));
  if (!options.state_dir.empty()) {
    out.state_dir = pike::config::ResolvePath(options.state_dir);
  } else if (auto st_dir = pike::config::ResolveStateDir();
             st_dir.has_value()) {
    out.state_dir = std::move(*st_dir);
  }
  return out;
}

pike::Result<LoadedDiskState> LoadDiskRuntimeState(
    const ResolvedDiskDirs& dirs, const OpenOptions& options,
    std::string_view sticky_api_key_target) {
  LoadedDiskState out{};

  std::string effective_provider;
  std::string_view provider_source = "--provider";
  if (!options.provider_override.empty()) {
    effective_provider = options.provider_override;
  } else if (const char* penv = std::getenv("PIKE_PROVIDER");
             penv != nullptr && *penv != '\0') {
    const std::string_view env_view{penv};
    if (env_view != "mock") {
      effective_provider = std::string{env_view};
      provider_source = "PIKE_PROVIDER";
    }
  }

  const pike::config::LoadedSettings loaded = LoadEffectiveSettings(
      dirs, options.project_trusted, &out.settings_diagnostics);
  for (const auto& diag : loaded.diagnostics) {
    if (!diag.message.empty()) {
      out.settings_diagnostics.push_back(diag.message);
    }
  }

  PIKE_ASSIGN_OR_RETURN(auto stored_keys, LoadStoredApiKeys(dirs.data_dir));

  RuntimeConfig& cfg = out.runtime_config;
  for (const auto& [name, ep] : loaded.merged.providers) {
    const auto parsed = ParseProviderProtocol(ep.protocol);
    PromptCacheScope cache_scope = PromptCacheScope::kPrefix;
    if (ep.prompt_cache_scope.has_value()) {
      if (const auto parsed_scope =
              ParsePromptCacheScope(*ep.prompt_cache_scope);
          parsed_scope.has_value()) {
        cache_scope = *parsed_scope;
      }
    }
    ProviderRouteConfig route{
        .protocol = parsed,
        .protocol_name = parsed.has_value()
                             ? std::string{ProviderProtocolName(*parsed)}
                             : ep.protocol,
        .base_url = ep.base_url,
        .api_key_env = ep.api_key_env,
        .extra_headers = ep.extra_headers,
        .prompt_cache_scope = cache_scope,
    };
    cfg.providers.emplace(name, std::move(route));

    if (!ep.models.empty()) {
      std::vector<DeclaredModelEntry> declared;
      declared.reserve(ep.models.size());
      for (const pike::config::DeclaredModelConfig& dm : ep.models) {
        if (!dm.id.empty()) {
          declared.push_back(ConvertDeclaredModel(dm));
        }
      }
      if (!declared.empty()) {
        cfg.declared_models.emplace(name, std::move(declared));
      }
    }
  }

  cfg.stored_api_keys = std::move(stored_keys);
  cfg.cache_path = dirs.state_dir.empty()
                       ? std::string{}
                       : pike::config::ModelCatalogCachePath(dirs.state_dir);
  cfg.cache_ttl = options.cache_ttl;
  cfg.offline = options.offline || IsOfflineEnv();
  if (loaded.merged.http_idle_timeout_ms.has_value()) {
    cfg.idle_timeout = std::chrono::milliseconds{
        static_cast<std::int64_t>(*loaded.merged.http_idle_timeout_ms)};
  }

  if (loaded.merged.default_model.has_value() &&
      !loaded.merged.default_model->empty()) {
    cfg.default_model = *loaded.merged.default_model;
  }
  cfg.enabled_models = !options.model_scope_patterns.empty()
                           ? options.model_scope_patterns
                           : loaded.merged.enabled_models;

  if (!effective_provider.empty()) {
    if (FindProviderPreset(effective_provider) == nullptr &&
        !cfg.providers.contains(effective_provider)) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Unknown " + std::string{provider_source} + " '" +
              effective_provider +
              "': expected mock, anthropic, openai, gemini, openrouter, or "
              "a provider configured in config.json");
    }
    cfg.default_provider = effective_provider;
    if (!cfg.default_model.empty()) {
      const std::string default_prefix =
          ExtractKnownProviderPrefixFromConfig(cfg, cfg.default_model);
      if (!default_prefix.empty() && default_prefix != effective_provider) {
        cfg.default_model.clear();
      }
    }
  }

  if (!options.api_key_override.empty()) {
    std::string target;
    if (!sticky_api_key_target.empty()) {
      target = std::string{sticky_api_key_target};
    } else {
      PIKE_ASSIGN_OR_RETURN(
          target, ResolveApiKeyOverrideTarget(cfg, effective_provider,
                                              options.model_pattern,
                                              options.model_scope_patterns));
    }
    out.api_key_override_target = target;
    ApplyApiKeyToRuntimeConfig(cfg, target, options.api_key_override);
  }

  return out;
}

pike::Result<AddProviderResult> PersistAddProvider(
    const ResolvedDiskDirs& dirs, const AddProviderRequest& request) {
  PIKE_TRY(ValidateProviderName(request.name));
  const ProviderPreset* preset = FindProviderPreset(request.name);

  std::string raw_url = request.base_url;
  if (raw_url.empty()) {
    if (preset != nullptr && !preset->default_base_url.empty()) {
      raw_url = std::string{preset->default_base_url};
    } else {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Provider URL is required for custom provider '" +
                            request.name + "'");
    }
  }

  PIKE_ASSIGN_OR_RETURN(
      const ProviderUrlCheck url_check,
      ValidateAndNormalizeUrl(raw_url, request.allow_insecure_http));

  const ProviderProtocol protocol = request.protocol.value_or(
      InferDefaultProtocol(request.name, url_check.normalized_url));

  if (HasExplicitAuthHeader(request.extra_headers)) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Authentication headers (such as Authorization or x-api-key) must not "
        "be stored in config.json extra_headers; use stored key "
        "(--api-key-stdin) or env var (--api-key-env) authentication instead.");
  }

  std::string trimmed_key{};
  std::string trimmed_env{};
  switch (request.auth_mode) {
    case ProviderAuthMode::kStoredKey: {
      trimmed_key = std::string{pike::TrimAscii(request.api_key)};
      if (trimmed_key.empty()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "API key must not be empty when using stored key "
                          "authentication");
      }
      break;
    }
    case ProviderAuthMode::kEnvVar: {
      trimmed_env = std::string{pike::TrimAscii(request.api_key_env)};
      PIKE_TRY(ValidateEnvVarName(trimmed_env));
      break;
    }
    case ProviderAuthMode::kNoAuth: {
      if (!url_check.is_loopback) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "Unauthenticated access (--no-auth) is only supported for "
            "loopback endpoints (localhost, 127.0.0.1, [::1]); use "
            "--api-key-stdin or --api-key-env <VAR> for remote endpoints.");
      }
      break;
    }
  }

  // Preserve any existing declared models / non-secret headers when updating an
  // existing provider entry in user config.json, scrubbing any legacy auth
  // headers so config.json stays strictly secret-free.
  const pike::config::LoadedSettings existing = pike::config::LoadSettings(
      dirs.cwd, dirs.config_dir, /*project_trusted=*/false);
  pike::config::ProviderEndpointConfig ep{};
  if (const auto it = existing.user.providers.find(request.name);
      it != existing.user.providers.end()) {
    ep = it->second;
    StripAuthHeaders(ep.extra_headers);
  }
  ep.protocol = std::string{ProviderProtocolName(protocol)};
  ep.base_url = url_check.normalized_url;
  if (request.auth_mode == ProviderAuthMode::kEnvVar) {
    ep.api_key_env = trimmed_env;
  } else {
    ep.api_key_env.clear();
  }
  if (!request.extra_headers.empty()) {
    ep.extra_headers = request.extra_headers;
  }

  const pike::config::ProviderCredentialStore cred_store{dirs.data_dir};
  bool credential_saved = false;
  std::optional<std::string> previous_key{};
  {
    PIKE_ASSIGN_OR_RETURN(const auto prev_cred, cred_store.Get(request.name));
    if (prev_cred.has_value() && !prev_cred->api_key.empty()) {
      previous_key = prev_cred->api_key;
    }
  }
  if (request.auth_mode == ProviderAuthMode::kStoredKey) {
    PIKE_TRY(cred_store.Set(request.name, trimmed_key));
    credential_saved = true;
  } else if (previous_key.has_value()) {
    PIKE_TRY(cred_store.Remove(request.name));
  }

  pike::config::UserSettingsPatch patch{};
  patch.providers.emplace(request.name, std::move(ep));

  std::optional<std::string> resolved_default_model{};
  if (request.default_model.has_value()) {
    const std::string_view dm = pike::TrimAscii(*request.default_model);
    if (!dm.empty()) {
      if (dm.find('/') != std::string_view::npos) {
        resolved_default_model = std::string{dm};
      } else {
        resolved_default_model = request.name + "/" + std::string{dm};
      }
      patch.default_model = *resolved_default_model;
    }
  }

  const pike::Status cfg_st =
      pike::config::UpdateUserSettings(dirs.config_dir, patch);
  if (!cfg_st.has_value()) {
    pike::Error err = cfg_st.error();
    std::string rollback_err;
    if (previous_key.has_value()) {
      if (const pike::Status rb = cred_store.Set(request.name, *previous_key);
          !rb.has_value()) {
        rollback_err = rb.error().message;
      }
    } else if (credential_saved) {
      if (const auto rb = cred_store.Remove(request.name); !rb.has_value()) {
        rollback_err = rb.error().message;
      }
    }
    if (!rollback_err.empty()) {
      err.message += "; additionally failed to roll back credentials store: " +
                     rollback_err;
    }
    return std::unexpected(std::move(err));
  }

  return AddProviderResult{
      .name = request.name,
      .protocol = protocol,
      .base_url = url_check.normalized_url,
      .config_path = pike::config::ResolvePath("config.json", dirs.config_dir),
      .credentials_path = cred_store.path(),
      .credential_saved = credential_saved,
      .default_model = std::move(resolved_default_model),
  };
}

pike::Result<std::string> PersistLoginProvider(
    const ResolvedDiskDirs& dirs, std::optional<bool> project_trusted,
    std::string_view name, std::string_view api_key) {
  PIKE_TRY(ValidateProviderName(name));
  const std::string_view trimmed_key = pike::TrimAscii(api_key);
  if (trimmed_key.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "API key must not be empty");
  }

  const pike::config::LoadedSettings loaded =
      LoadEffectiveSettings(dirs, project_trusted);
  const std::string name_str{name};
  const bool known = FindProviderPreset(name) != nullptr ||
                     loaded.merged.providers.contains(name_str);
  if (!known) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Unknown provider '" + name_str +
                          "'. Run 'pike provider add " + name_str +
                          " --url <url>' first.");
  }

  const pike::config::ProviderCredentialStore cred_store{dirs.data_dir};
  PIKE_TRY(cred_store.Set(name, trimmed_key));
  return cred_store.path();
}

pike::Result<bool> PersistLogoutProvider(const ResolvedDiskDirs& dirs,
                                         std::string_view name) {
  PIKE_TRY(ValidateProviderName(name));
  const pike::config::ProviderCredentialStore cred_store{dirs.data_dir};
  return cred_store.Remove(name);
}

pike::Result<RemoveProviderResult> PersistRemoveProvider(
    const ResolvedDiskDirs& dirs, std::string_view name) {
  PIKE_TRY(ValidateProviderName(name));
  const pike::config::LoadedSettings loaded = pike::config::LoadSettings(
      dirs.cwd, dirs.config_dir, /*project_trusted=*/false);
  for (const pike::config::ResourceDiagnostic& diag : loaded.diagnostics) {
    if (diag.severity == pike::config::DiagnosticSeverity::kError) {
      return pike::Fail(pike::ErrorCode::kParseError, diag.message);
    }
  }
  const std::string name_str{name};
  const bool is_preset = FindProviderPreset(name) != nullptr;
  const bool in_user_config = loaded.user.providers.contains(name_str);
  const bool clear_default =
      loaded.user.default_model.has_value() &&
      DefaultModelBelongsToProvider(*loaded.user.default_model, name);

  const pike::config::ProviderCredentialStore cred_store{dirs.data_dir};
  std::optional<std::string> previous_key{};
  {
    PIKE_ASSIGN_OR_RETURN(const auto prev_cred, cred_store.Get(name));
    if (prev_cred.has_value() && !prev_cred->api_key.empty()) {
      previous_key = prev_cred->api_key;
    }
  }
  PIKE_ASSIGN_OR_RETURN(const bool removed_cred, cred_store.Remove(name));

  if (in_user_config || clear_default) {
    pike::config::UserSettingsPatch patch{};
    if (in_user_config) {
      patch.providers.emplace(name_str, std::nullopt);
    }
    if (clear_default) {
      patch.clear_default_model = true;
    }
    const pike::Status cfg_st =
        pike::config::UpdateUserSettings(dirs.config_dir, patch);
    if (!cfg_st.has_value()) {
      pike::Error err = cfg_st.error();
      if (removed_cred && previous_key.has_value()) {
        if (const pike::Status rb = cred_store.Set(name, *previous_key);
            !rb.has_value()) {
          err.message +=
              "; additionally failed to roll back credentials store: " +
              rb.error().message;
        }
      }
      return std::unexpected(std::move(err));
    }
  }

  return RemoveProviderResult{
      .removed_config = in_user_config,
      .removed_credential = removed_cred,
      .is_preset = is_preset,
  };
}

}  // namespace pike::ai::detail
