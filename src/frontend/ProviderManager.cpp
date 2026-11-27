#include "pike/frontend/ProviderManager.hpp"

#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/config/Settings.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <limits.h>
#include <memory>
#include <unistd.h>
#include <utility>

namespace pike::frontend {
namespace {

std::string_view TrimAscii(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' ||
                        s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' ||
                        s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1);
  }
  return s;
}

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char ch : s) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

bool ContainsAsciiWhitespace(std::string_view s) noexcept {
  for (const char ch : s) {
    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      return true;
    }
  }
  return false;
}

struct ResolvedDirs {
  std::string cwd{};
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
};

pike::Result<ResolvedDirs> ResolveManagerDirs(
    const ProviderManagerPaths& paths) {
  ResolvedDirs out{};
  out.cwd = paths.cwd;
  if (out.cwd.empty()) {
    char buf[PATH_MAX];
    if (::getcwd(buf, sizeof(buf)) != nullptr) {
      out.cwd = buf;
    } else {
      out.cwd = ".";
    }
  }
  PIKE_ASSIGN_OR_RETURN(out.config_dir,
                        pike::config::ResolveConfigDir(paths.config_dir));
  PIKE_ASSIGN_OR_RETURN(out.data_dir,
                        pike::config::ResolveDataDir(paths.data_dir));
  if (!paths.state_dir.empty()) {
    out.state_dir = pike::config::ResolvePath(paths.state_dir);
  } else if (auto st_dir = pike::config::ResolveStateDir();
             st_dir.has_value()) {
    out.state_dir = std::move(*st_dir);
  }
  return out;
}

pike::ai::DeclaredModelEntry ConvertDeclaredModel(
    const pike::config::DeclaredModelConfig& src) {
  pike::ai::DeclaredModelEntry out{};
  out.id = src.id;
  out.name = src.name;
  out.context_window = src.context_window;
  out.max_output_tokens = src.max_output_tokens;
  for (const std::string& raw_mod : src.input_modalities) {
    if (const auto parsed = pike::ai::ParseInputModality(raw_mod);
        parsed.has_value() &&
        std::find(out.input_modalities.begin(), out.input_modalities.end(),
                  *parsed) == out.input_modalities.end()) {
      out.input_modalities.push_back(*parsed);
    }
  }
  if (!src.reasoning_levels.empty()) {
    std::vector<pike::ai::ThinkingLevel> parsed_levels;
    for (const std::string& raw_lvl : src.reasoning_levels) {
      if (const auto parsed = pike::ai::ParseThinkingLevel(raw_lvl);
          parsed.has_value() && *parsed != pike::ai::ThinkingLevel::kOff &&
          std::find(parsed_levels.begin(), parsed_levels.end(), *parsed) ==
              parsed_levels.end()) {
        parsed_levels.push_back(*parsed);
      }
    }
    std::sort(parsed_levels.begin(), parsed_levels.end(),
              [](pike::ai::ThinkingLevel a, pike::ai::ThinkingLevel b) {
                return static_cast<std::uint8_t>(a) <
                       static_cast<std::uint8_t>(b);
              });
    out.reasoning_levels = std::move(parsed_levels);
  }
  if (src.pricing.has_value()) {
    out.pricing = pike::ai::ModelPricing{
        .input_per_million = src.pricing->input_per_million,
        .output_per_million = src.pricing->output_per_million,
        .cache_read_per_million = src.pricing->cache_read_per_million,
        .cache_write_per_million = src.pricing->cache_write_per_million,
        .cache_write_1h_per_million = src.pricing->cache_write_1h_per_million,
    };
  }
  return out;
}

pike::Result<std::map<std::string, std::string>> LoadStoredKeysMap(
    std::string_view data_dir) {
  std::map<std::string, std::string> keys;
  if (data_dir.empty()) {
    return keys;
  }
  const pike::config::ProviderCredentialStore store{data_dir};
  PIKE_ASSIGN_OR_RETURN(const auto all, store.LoadAll());
  for (const auto& [name, cred] : all) {
    if (!cred.api_key.empty()) {
      keys.emplace(name, cred.api_key);
    }
  }
  return keys;
}

pike::ai::ModelCatalog::Config BuildCatalogConfig(
    const pike::config::Settings& settings,
    std::map<std::string, std::string> stored_keys, std::string cache_path,
    std::vector<std::string>& warnings) {
  pike::ai::ModelCatalog::Config cfg{};
  for (const auto& [name, ep] : settings.providers) {
    auto proto = pike::ai::ParseProviderProtocol(ep.protocol);
    if (!proto.has_value()) {
      warnings.push_back("invalid config.json provider protocol '" +
                         ep.protocol + "' for provider '" + name + "'");
      proto = pike::ai::ProviderProtocol::kOpenAiChatCompletions;
    }
    cfg.providers.emplace(name, pike::ai::ProviderRouteConfig{
                                    .protocol = *proto,
                                    .base_url = ep.base_url,
                                    .api_key_env = ep.api_key_env,
                                    .extra_headers = ep.extra_headers,
                                });
    if (!ep.models.empty()) {
      std::vector<pike::ai::DeclaredModelEntry> declared;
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
  cfg.cache_path = std::move(cache_path);
  return cfg;
}

bool DefaultModelBelongsToProvider(std::string_view default_model,
                                   std::string_view provider_name) noexcept {
  const std::size_t slash = default_model.find('/');
  if (slash == std::string_view::npos || slash == 0) {
    return false;
  }
  return default_model.substr(0, slash) == provider_name;
}

}  // namespace

ProviderManager::ProviderManager(ProviderManagerPaths paths)
    : paths_(std::move(paths)) {}

pike::Result<ProviderUrlCheck> ProviderManager::ValidateAndNormalizeUrl(
    std::string_view raw_url, bool allow_insecure_http) {
  const std::string_view trimmed = TrimAscii(raw_url);
  if (trimmed.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider URL must not be empty");
  }
  if (ContainsAsciiWhitespace(trimmed)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider URL must not contain whitespace: '" +
                          std::string{trimmed} + "'");
  }

  std::string scheme;
  std::string_view rest;
  if (trimmed.size() >= 7 && ToLowerAscii(trimmed.substr(0, 7)) == "http://") {
    scheme = "http://";
    rest = trimmed.substr(7);
  } else if (trimmed.size() >= 8 &&
             ToLowerAscii(trimmed.substr(0, 8)) == "https://") {
    scheme = "https://";
    rest = trimmed.substr(8);
  } else {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Provider URL must start with https:// or http:// (got '" +
            std::string{trimmed} + "')");
  }

  const std::size_t path_start = rest.find_first_of("/?#");
  const std::string_view authority =
      path_start == std::string_view::npos ? rest : rest.substr(0, path_start);
  if (authority.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Provider URL is missing a host: '" + std::string{trimmed} + "'");
  }

  std::string_view host_port = authority;
  if (const std::size_t at_pos = host_port.rfind('@');
      at_pos != std::string_view::npos) {
    host_port = host_port.substr(at_pos + 1);
  }
  if (host_port.empty()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Provider URL is missing a host: '" + std::string{trimmed} + "'");
  }
  if (host_port.front() == '[') {
    const std::size_t close_bracket = host_port.find(']');
    if (close_bracket == std::string_view::npos || close_bracket <= 1) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Provider URL has an invalid IPv6 host: '" +
                            std::string{trimmed} + "'");
    }
  } else if (host_port.front() == ':') {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider URL is missing a host before port: '" +
                          std::string{trimmed} + "'");
  }

  std::string normalized = scheme + std::string{rest};
  while (normalized.size() > scheme.size() + authority.size() &&
         normalized.back() == '/') {
    normalized.pop_back();
  }

  const bool is_loopback = pike::ai::IsLoopbackUrl(normalized);
  const bool is_insecure_http = (scheme == "http://" && !is_loopback);
  if (is_insecure_http && !allow_insecure_http) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Refusing plaintext http:// for non-loopback endpoint '" + normalized +
            "'. Use https:// or pass --allow-insecure-http to explicitly opt "
            "in.");
  }

  return ProviderUrlCheck{
      .normalized_url = std::move(normalized),
      .is_loopback = is_loopback,
      .is_insecure_http = is_insecure_http,
  };
}

pike::Status ProviderManager::ValidateProviderName(std::string_view name) {
  const std::string_view trimmed = TrimAscii(name);
  if (trimmed.empty() || trimmed.size() != name.size()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Provider name must be non-empty without leading or "
                      "trailing whitespace");
  }
  for (const char ch : trimmed) {
    const auto c = static_cast<unsigned char>(ch);
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || ch == '-' || ch == '_' ||
                    ch == '.';
    if (!ok) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Provider name '" + std::string{name} +
              "' may contain only letters, digits, '-', '_', and '.'");
    }
  }
  return pike::Ok();
}

pike::Status ProviderManager::ValidateEnvVarName(std::string_view name) {
  if (name.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Environment variable name must not be empty");
  }
  const auto is_alpha = [](char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
  };
  const auto is_alnum = [&](char ch) noexcept {
    return is_alpha(ch) || (ch >= '0' && ch <= '9');
  };
  if (!is_alpha(name.front())) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "Invalid environment variable name '" + std::string{name} + "'");
  }
  for (std::size_t i = 1; i < name.size(); ++i) {
    if (!is_alnum(name[i])) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "Invalid environment variable name '" + std::string{name} + "'");
    }
  }
  return pike::Ok();
}

pike::ai::ProviderProtocol ProviderManager::InferDefaultProtocol(
    std::string_view provider_name, std::string_view normalized_url) noexcept {
  if (const auto* preset = pike::ai::FindProviderPreset(provider_name);
      preset != nullptr) {
    return preset->protocol;
  }
  const std::string lower = ToLowerAscii(normalized_url);
  if (lower.find("api.anthropic.com") != std::string::npos) {
    return pike::ai::ProviderProtocol::kAnthropicMessages;
  }
  if (lower.find("generativelanguage.googleapis.com") != std::string::npos) {
    return pike::ai::ProviderProtocol::kGeminiGenerateContent;
  }
  if (lower.find("api.openai.com") != std::string::npos) {
    return pike::ai::ProviderProtocol::kOpenAiResponses;
  }
  return pike::ai::ProviderProtocol::kOpenAiChatCompletions;
}

pike::Result<ProviderListReport> ProviderManager::ListProviders() const {
  PIKE_ASSIGN_OR_RETURN(const ResolvedDirs dirs, ResolveManagerDirs(paths_));
  const pike::config::LoadedSettings loaded = pike::config::LoadSettings(
      dirs.cwd, dirs.config_dir, /*project_trusted=*/false);

  ProviderListReport report{};
  report.default_model = loaded.merged.default_model;
  for (const auto& diag : loaded.diagnostics) {
    if (!diag.message.empty()) {
      report.warnings.push_back(diag.message);
    }
  }

  PIKE_ASSIGN_OR_RETURN(auto stored_keys, LoadStoredKeysMap(dirs.data_dir));
  const std::string cache_path =
      dirs.state_dir.empty()
          ? std::string{}
          : pike::config::ModelCatalogCachePath(dirs.state_dir);

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
  pike::ai::ModelCatalog catalog{
      http, BuildCatalogConfig(loaded.merged, std::move(stored_keys),
                               cache_path, report.warnings)};
  if (const auto cache_rep = catalog.LoadCache();
      cache_rep.corrupted && !cache_rep.warning.empty()) {
    report.warnings.push_back(cache_rep.warning);
  }
  report.providers = catalog.ProviderStatuses();
  return report;
}

pike::Result<ProviderProbeRequest>
ProviderManager::BuildProbeRequestForProvider(std::string_view name,
                                              bool allow_insecure_http) const {
  PIKE_TRY(ValidateProviderName(name));
  PIKE_ASSIGN_OR_RETURN(const ResolvedDirs dirs, ResolveManagerDirs(paths_));
  const pike::config::LoadedSettings loaded = pike::config::LoadSettings(
      dirs.cwd, dirs.config_dir, /*project_trusted=*/false);
  PIKE_ASSIGN_OR_RETURN(auto stored_keys, LoadStoredKeysMap(dirs.data_dir));

  const std::string name_str{name};
  const pike::ai::ProviderPreset* preset = pike::ai::FindProviderPreset(name);
  const auto ep_it = loaded.merged.providers.find(name_str);
  if (ep_it == loaded.merged.providers.end() && preset == nullptr) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Unknown provider '" + name_str +
                          "'. Run 'pike provider list' to inspect configured "
                          "providers and presets.");
  }

  ProviderProbeRequest req{};
  req.name = name_str;
  req.allow_insecure_http = allow_insecure_http;
  req.save_cache = true;
  if (preset != nullptr) {
    req.protocol = preset->protocol;
    req.base_url = std::string{preset->default_base_url};
  }
  if (ep_it != loaded.merged.providers.end()) {
    const auto& ep = ep_it->second;
    if (const auto parsed = pike::ai::ParseProviderProtocol(ep.protocol);
        parsed.has_value()) {
      req.protocol = *parsed;
    } else {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Invalid protocol '" + ep.protocol +
                            "' configured for provider '" + name_str + "'");
    }
    if (!ep.base_url.empty()) {
      req.base_url = ep.base_url;
    }
    req.api_key_env = ep.api_key_env;
    req.extra_headers = ep.extra_headers;
  }
  if (const auto cred_it = stored_keys.find(name_str);
      cred_it != stored_keys.end()) {
    req.stored_api_key = cred_it->second;
  }
  return req;
}

pike::AsyncOp ProviderManager::StartProbe(pike::HttpClient& http,
                                          ProviderProbeRequest request,
                                          ProbeCallback on_complete) const {
  auto fail_sync = [&](pike::Error err) -> pike::AsyncOp {
    const pike::OpId op = http.Loop().CreateOp();
    if (on_complete) {
      on_complete(std::unexpected(std::move(err)));
    }
    http.Loop().Complete(op);
    return pike::AsyncOp{.op = op};
  };

  if (auto st = ValidateProviderName(request.name); !st.has_value()) {
    return fail_sync(std::move(st.error()));
  }

  std::string raw_url = request.base_url;
  if (raw_url.empty()) {
    if (const auto* preset = pike::ai::FindProviderPreset(request.name);
        preset != nullptr && !preset->default_base_url.empty()) {
      raw_url = std::string{preset->default_base_url};
    } else {
      raw_url =
          std::string{pike::ai::DefaultBaseUrlForProtocol(request.protocol)};
    }
  }
  auto url_check =
      ValidateAndNormalizeUrl(raw_url, request.allow_insecure_http);
  if (!url_check.has_value()) {
    return fail_sync(std::move(url_check.error()));
  }

  std::string cache_path;
  if (request.save_cache) {
    if (!paths_.state_dir.empty()) {
      cache_path = pike::config::ModelCatalogCachePath(
          pike::config::ResolvePath(paths_.state_dir));
    } else if (auto st_dir = pike::config::ResolveStateDir();
               st_dir.has_value()) {
      cache_path = pike::config::ModelCatalogCachePath(*st_dir);
    }
  }

  pike::ai::ProviderRouteConfig route{
      .protocol = request.protocol,
      .base_url = url_check->normalized_url,
      .api_key_env = request.api_key_env,
      .api_key = request.api_key,
      .stored_api_key = request.stored_api_key,
      .extra_headers = request.extra_headers,
  };

  pike::ai::ModelCatalog::Config cat_cfg{};
  cat_cfg.providers.emplace(request.name, std::move(route));
  cat_cfg.cache_path = std::move(cache_path);

  auto catalog =
      std::make_shared<pike::ai::ModelCatalog>(http, std::move(cat_cfg));
  if (request.save_cache) {
    (void)catalog->LoadCache();
  }

  const std::string provider_name = request.name;
  const std::string endpoint_url =
      catalog->EndpointUrlForProvider(provider_name);
  const auto started_at = pike::EventLoop::Now();
  const pike::ai::CatalogRefreshOptions refresh_opts{
      .force_refresh = true,
      .connect_timeout = request.connect_timeout,
      .total_timeout = request.total_timeout,
      .save_cache = request.save_cache,
  };

  return catalog->StartRefreshProvider(
      provider_name,
      [catalog, provider_name, endpoint_url, started_at,
       cb = std::move(on_complete)](
          pike::Result<pike::ai::CatalogRefreshReport> report) mutable {
        if (!cb) {
          return;
        }
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                pike::EventLoop::Now() - started_at);
        const std::int64_t latency_ms =
            elapsed.count() < 0 ? 0 : elapsed.count();

        if (!report.has_value()) {
          cb(std::unexpected(std::move(report.error())));
          return;
        }

        ProviderProbeResult out{};
        out.provider = provider_name;
        out.endpoint_url = endpoint_url;
        out.latency_ms = latency_ms;
        out.cache_warning = std::move(report->cache_save_error);

        const pike::ai::ProviderRefreshResult* matched = nullptr;
        for (const pike::ai::ProviderRefreshResult& pr : report->providers) {
          if (pr.provider == provider_name) {
            matched = &pr;
            break;
          }
        }

        if (matched != nullptr) {
          out.http_status = matched->http_status;
          out.error_message = matched->error_message;
          out.ok =
              (matched->outcome == pike::ai::ProviderRefreshOutcome::kUpdated ||
               matched->outcome ==
                   pike::ai::ProviderRefreshOutcome::kNotModified ||
               matched->outcome ==
                   pike::ai::ProviderRefreshOutcome::kSkippedFresh);
        }

        if (out.ok) {
          out.models = catalog->ModelsForProvider(provider_name,
                                                  /*include_unready=*/true);
          out.model_count = out.models.size();
          constexpr std::size_t kMaxSamples = 5;
          for (const pike::ai::ModelInfo& m : out.models) {
            if (m.kind == pike::ai::ModelKind::kChat) {
              out.sample_model_ids.push_back(m.id);
              if (out.sample_model_ids.size() >= kMaxSamples) {
                break;
              }
            }
          }
          if (out.sample_model_ids.empty()) {
            for (const pike::ai::ModelInfo& m : out.models) {
              out.sample_model_ids.push_back(m.id);
              if (out.sample_model_ids.size() >= kMaxSamples) {
                break;
              }
            }
          }
        }
        cb(std::move(out));
      },
      refresh_opts);
}

pike::Result<ProviderProbeResult> ProviderManager::ProbeProvider(
    ProviderProbeRequest request, pike::EventLoop* external_loop) const {
  std::unique_ptr<pike::EventLoop> owned_loop;
  pike::EventLoop* loop_ptr = external_loop;
  if (loop_ptr == nullptr) {
    owned_loop = std::make_unique<pike::EventLoop>();
    loop_ptr = owned_loop.get();
  }
  PIKE_ASSIGN_OR_RETURN(pike::HttpClient http,
                        pike::HttpClient::Create(*loop_ptr));

  const std::chrono::milliseconds wait_budget =
      request.total_timeout.count() > 0
          ? (request.total_timeout + std::chrono::seconds{2})
          : std::chrono::seconds{15};

  std::optional<pike::Result<ProviderProbeResult>> outcome;
  pike::AsyncOp op =
      StartProbe(http, std::move(request),
                 [&outcome](pike::Result<ProviderProbeResult> res) {
                   outcome = std::move(res);
                 });
  if (!outcome.has_value() && op.op != 0) {
    const pike::Status pumped =
        loop_ptr->RunUntil(op.op, pike::EventLoop::Now() + wait_budget);
    if (!pumped.has_value()) {
      op.Cancel();
      return std::unexpected(pumped.error());
    }
  }
  if (!outcome.has_value()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "provider probe finished without a result");
  }
  return std::move(*outcome);
}

pike::AsyncOp ProviderManager::StartTestProvider(
    pike::HttpClient& http, std::string_view name, ProbeCallback on_complete,
    bool allow_insecure_http) const {
  auto req = BuildProbeRequestForProvider(name, allow_insecure_http);
  if (!req.has_value()) {
    const pike::OpId op = http.Loop().CreateOp();
    if (on_complete) {
      on_complete(std::unexpected(std::move(req.error())));
    }
    http.Loop().Complete(op);
    return pike::AsyncOp{.op = op};
  }
  return StartProbe(http, std::move(*req), std::move(on_complete));
}

pike::Result<ProviderProbeResult> ProviderManager::TestProvider(
    std::string_view name, pike::EventLoop* external_loop,
    bool allow_insecure_http) const {
  PIKE_ASSIGN_OR_RETURN(
      ProviderProbeRequest req,
      BuildProbeRequestForProvider(name, allow_insecure_http));
  return ProbeProvider(std::move(req), external_loop);
}

pike::Result<AddProviderResult> ProviderManager::AddProvider(
    const AddProviderRequest& request) const {
  PIKE_TRY(ValidateProviderName(request.name));
  const pike::ai::ProviderPreset* preset =
      pike::ai::FindProviderPreset(request.name);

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

  const pike::ai::ProviderProtocol protocol = request.protocol.value_or(
      InferDefaultProtocol(request.name, url_check.normalized_url));

  std::string trimmed_key{};
  std::string trimmed_env{};
  switch (request.auth_mode) {
    case ProviderAuthMode::kStoredKey: {
      trimmed_key = std::string{TrimAscii(request.api_key)};
      if (trimmed_key.empty()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "API key must not be empty when using stored key "
                          "authentication");
      }
      break;
    }
    case ProviderAuthMode::kEnvVar: {
      trimmed_env = std::string{TrimAscii(request.api_key_env)};
      PIKE_TRY(ValidateEnvVarName(trimmed_env));
      break;
    }
    case ProviderAuthMode::kNoAuth: {
      if (!url_check.is_loopback &&
          !pike::ai::HasExplicitAuthHeader(request.extra_headers)) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "Unauthenticated access (--no-auth) is only supported for "
            "loopback endpoints (localhost, 127.0.0.1, [::1]); use "
            "--api-key-stdin or --api-key-env <VAR> for remote endpoints.");
      }
      break;
    }
  }

  PIKE_ASSIGN_OR_RETURN(const ResolvedDirs dirs, ResolveManagerDirs(paths_));

  // Preserve any existing declared models / headers when updating an existing
  // provider entry in user config.json.
  const pike::config::LoadedSettings existing = pike::config::LoadSettings(
      dirs.cwd, dirs.config_dir, /*project_trusted=*/false);
  pike::config::ProviderEndpointConfig ep{};
  if (const auto it = existing.user.providers.find(request.name);
      it != existing.user.providers.end()) {
    ep = it->second;
  }
  ep.protocol = std::string{pike::ai::ProviderProtocolName(protocol)};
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
  bool had_previous_cred = false;
  if (request.auth_mode == ProviderAuthMode::kStoredKey) {
    PIKE_ASSIGN_OR_RETURN(had_previous_cred, cred_store.Has(request.name));
    PIKE_TRY(cred_store.Set(request.name, trimmed_key));
    credential_saved = true;
  }

  pike::config::UserSettingsPatch patch{};
  patch.providers.emplace(request.name, std::move(ep));

  std::optional<std::string> resolved_default_model{};
  if (request.default_model.has_value()) {
    const std::string_view dm = TrimAscii(*request.default_model);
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
    if (credential_saved && !had_previous_cred) {
      (void)cred_store.Remove(request.name);
    }
    return std::unexpected(cfg_st.error());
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

pike::Status ProviderManager::LoginProvider(std::string_view name,
                                            std::string_view api_key) const {
  PIKE_TRY(ValidateProviderName(name));
  const std::string_view trimmed_key = TrimAscii(api_key);
  if (trimmed_key.empty()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "API key must not be empty");
  }

  PIKE_ASSIGN_OR_RETURN(const ResolvedDirs dirs, ResolveManagerDirs(paths_));
  const pike::config::LoadedSettings loaded = pike::config::LoadSettings(
      dirs.cwd, dirs.config_dir, /*project_trusted=*/false);
  const std::string name_str{name};
  const bool known = pike::ai::FindProviderPreset(name) != nullptr ||
                     loaded.merged.providers.contains(name_str);
  if (!known) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Unknown provider '" + name_str +
                          "'. Run 'pike provider add " + name_str +
                          " --url <url>' first.");
  }

  const pike::config::ProviderCredentialStore cred_store{dirs.data_dir};
  return cred_store.Set(name, trimmed_key);
}

pike::Result<bool> ProviderManager::LogoutProvider(
    std::string_view name) const {
  PIKE_TRY(ValidateProviderName(name));
  PIKE_ASSIGN_OR_RETURN(const ResolvedDirs dirs, ResolveManagerDirs(paths_));
  const pike::config::ProviderCredentialStore cred_store{dirs.data_dir};
  return cred_store.Remove(name);
}

pike::Result<RemoveProviderResult> ProviderManager::RemoveProvider(
    std::string_view name) const {
  PIKE_TRY(ValidateProviderName(name));
  PIKE_ASSIGN_OR_RETURN(const ResolvedDirs dirs, ResolveManagerDirs(paths_));

  const pike::config::LoadedSettings loaded = pike::config::LoadSettings(
      dirs.cwd, dirs.config_dir, /*project_trusted=*/false);
  const std::string name_str{name};
  const bool is_preset = pike::ai::FindProviderPreset(name) != nullptr;
  const bool in_user_config = loaded.user.providers.contains(name_str);
  const bool clear_default =
      loaded.user.default_model.has_value() &&
      DefaultModelBelongsToProvider(*loaded.user.default_model, name);

  const pike::config::ProviderCredentialStore cred_store{dirs.data_dir};
  PIKE_ASSIGN_OR_RETURN(const bool removed_cred, cred_store.Remove(name));

  if (in_user_config || clear_default) {
    pike::config::UserSettingsPatch patch{};
    if (in_user_config) {
      patch.providers.emplace(name_str, std::nullopt);
    }
    if (clear_default) {
      patch.clear_default_model = true;
    }
    PIKE_TRY(pike::config::UpdateUserSettings(dirs.config_dir, patch));
  }

  return RemoveProviderResult{
      .removed_config = in_user_config,
      .removed_credential = removed_cred,
      .is_preset = is_preset,
  };
}

}  // namespace pike::frontend
