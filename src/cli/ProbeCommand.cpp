#include "pike/cli/ProbeCommand.hpp"

#include "CliUtils.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Diagnostics.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Version.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::cli {
namespace probe_detail {

struct ResolvedProbeDirs {
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
  std::string cache_path{};
};

std::string_view SeverityName(pike::config::DiagnosticSeverity sev) noexcept {
  return sev == pike::config::DiagnosticSeverity::kError ? "error" : "warning";
}

std::string_view TrustDecisionName(pike::config::TrustDecision dec) noexcept {
  switch (dec) {
    case pike::config::TrustDecision::kUndecided:
      return "undecided";
    case pike::config::TrustDecision::kTrusted:
      return "trusted";
    case pike::config::TrustDecision::kUntrusted:
      return "untrusted";
  }
  return "undecided";
}

std::string_view ResourceScopeName(pike::config::ResourceScope scope) noexcept {
  switch (scope) {
    case pike::config::ResourceScope::kUser:
      return "user";
    case pike::config::ResourceScope::kProject:
      return "project";
    case pike::config::ResourceScope::kExplicit:
      return "explicit";
  }
  return "user";
}

bool IsOfflineFromEnv() noexcept {
  const char* raw = std::getenv("PIKE_OFFLINE");
  return raw != nullptr && detail::IsTruthyEnvFlag(raw);
}

bool IsMockEnvProvider() noexcept {
  const char* raw = std::getenv("PIKE_PROVIDER");
  return raw != nullptr && std::string_view{raw} == "mock";
}

pike::Result<ResolvedProbeDirs> ResolveProbeDirs(
    std::string_view config_dir_override, std::string_view data_dir_override,
    std::string_view state_dir_override) {
  ResolvedProbeDirs out{};
  PIKE_ASSIGN_OR_RETURN(out.config_dir,
                        pike::config::ResolveConfigDir(config_dir_override));
  PIKE_ASSIGN_OR_RETURN(out.data_dir,
                        pike::config::ResolveDataDir(data_dir_override));
  if (!state_dir_override.empty()) {
    out.state_dir = pike::config::ResolvePath(state_dir_override);
  } else if (auto st = pike::config::ResolveStateDir(); st.has_value()) {
    out.state_dir = std::move(*st);
  }
  if (!out.state_dir.empty()) {
    out.cache_path = pike::config::ModelCatalogCachePath(out.state_dir);
  }
  return out;
}

std::string ResolveDefaultCodemode(const pike::config::Settings& settings) {
  if (!settings.default_tools.has_value()) {
    return "off";
  }
  const auto& entries = *settings.default_tools;
  std::vector<std::string> explicit_base;
  bool has_explicit = false;
  bool has_modifier = false;
  for (const std::string& raw : entries) {
    const std::string_view trimmed = pike::TrimAscii(raw);
    if (trimmed.empty()) continue;
    if (pike::config::IsToolModifier(trimmed)) {
      has_modifier = true;
    } else {
      has_explicit = true;
      if (std::find(explicit_base.begin(), explicit_base.end(), trimmed) ==
          explicit_base.end()) {
        explicit_base.emplace_back(trimmed);
      }
    }
  }
  std::vector<std::string> resolved;
  if (!has_explicit) {
    if (has_modifier) {
      std::vector<std::string> base{"read", "grep",  "find",
                                    "edit", "write", "bash"};
      resolved = pike::config::ApplyToolModifiers(base, entries);
    }
  } else {
    resolved = pike::config::ApplyToolModifiers(explicit_base, entries);
  }
  const bool active =
      std::find(resolved.begin(), resolved.end(), "codemode") != resolved.end();
  if (!active) {
    return "off";
  }
  return settings.codemode.mode == "only" ? "only" : "on";
}

pike::ai::DeclaredModelEntry ConvertDeclaredModel(
    const pike::config::DeclaredModelConfig& src) {
  pike::ai::DeclaredModelEntry out{
      .id = src.id,
      .name = src.name,
      .context_window = src.context_window,
      .max_output_tokens = src.max_output_tokens,
  };
  for (const std::string& raw_mod : src.input_modalities) {
    if (const auto parsed = pike::ai::ParseInputModality(raw_mod);
        parsed.has_value()) {
      if (std::find(out.input_modalities.begin(), out.input_modalities.end(),
                    *parsed) == out.input_modalities.end()) {
        out.input_modalities.push_back(*parsed);
      }
    }
  }
  if (src.reasoning_levels.has_value()) {
    std::vector<pike::ai::ThinkingLevel> lvls;
    for (const std::string& raw_lvl : *src.reasoning_levels) {
      if (const auto parsed = pike::ai::ParseThinkingLevel(raw_lvl);
          parsed.has_value()) {
        if (std::find(lvls.begin(), lvls.end(), *parsed) == lvls.end()) {
          lvls.push_back(*parsed);
        }
      }
    }
    std::sort(lvls.begin(), lvls.end(),
              [](pike::ai::ThinkingLevel a, pike::ai::ThinkingLevel b) {
                return static_cast<std::uint8_t>(a) <
                       static_cast<std::uint8_t>(b);
              });
    out.reasoning_levels = std::move(lvls);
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
  if (src.prompt_cache.has_value() &&
      (src.prompt_cache->short_ttl_seconds.has_value() ||
       src.prompt_cache->long_ttl_seconds.has_value())) {
    out.prompt_cache = pike::ai::PromptCacheMetadata{
        .short_ttl_seconds = src.prompt_cache->short_ttl_seconds,
        .long_ttl_seconds = src.prompt_cache->long_ttl_seconds,
    };
  }
  return out;
}

std::map<std::string, std::string> LoadStoredCredentialsSafe(
    std::string_view data_dir, std::vector<ProbeDiagnosticWire>& diagnostics) {
  std::map<std::string, std::string> keys;
  if (data_dir.empty()) {
    return keys;
  }
  const pike::config::ProviderCredentialStore store{data_dir};
  auto loaded = store.LoadAll();
  if (!loaded.has_value()) {
    const std::string code =
        loaded.error().code == pike::ErrorCode::kPermissionDenied
            ? "credential_store_permissions"
            : "credential_store_error";
    diagnostics.push_back(ProbeDiagnosticWire{
        .severity = "warning",
        .code = code,
        .scope = "credentials",
        .path = store.path(),
        .message = loaded.error().message,
    });
    return keys;
  }
  for (const auto& [name, cred] : *loaded) {
    if (!cred.api_key.empty()) {
      keys.emplace(name, cred.api_key);
    }
  }
  return keys;
}

void AppendConfigDiagnostics(
    const std::vector<pike::config::ResourceDiagnostic>& src,
    std::vector<ProbeDiagnosticWire>& out) {
  for (const auto& d : src) {
    if (d.message.empty()) continue;
    const bool is_err = d.severity == pike::config::DiagnosticSeverity::kError;
    std::string code;
    if (d.scope == "trust") {
      code = "trust_store_error";
    } else if (d.scope == "settings" || d.scope == "config") {
      code = is_err ? "config_error" : "config_warning";
    } else {
      code = is_err ? "resource_error" : "resource_warning";
    }
    out.push_back(ProbeDiagnosticWire{
        .severity = std::string{SeverityName(d.severity)},
        .code = std::move(code),
        .scope = d.scope.empty() ? std::string{"config"} : d.scope,
        .path = d.path,
        .message = d.message,
    });
  }
}

pike::ai::RuntimeConfig BuildRuntimeConfig(
    const pike::config::Settings& settings,
    const std::map<std::string, std::string>& stored_api_keys,
    const std::string& cache_path, bool offline) {
  pike::ai::RuntimeConfig cfg{};
  cfg.stored_api_keys = stored_api_keys;
  cfg.cache_path = cache_path;
  cfg.offline = offline;
  if (settings.http_idle_timeout_ms.has_value()) {
    cfg.idle_timeout = std::chrono::milliseconds{
        static_cast<std::int64_t>(*settings.http_idle_timeout_ms)};
  }
  if (settings.default_model.has_value() && !settings.default_model->empty()) {
    cfg.default_model = *settings.default_model;
  }
  cfg.enabled_models = settings.enabled_models;

  const pike::ai::PromptCacheScope default_scope =
      settings.prompt_cache_scope.has_value()
          ? pike::ai::ParsePromptCacheScope(*settings.prompt_cache_scope)
                .value_or(pike::ai::PromptCacheScope::kPrefix)
          : pike::ai::PromptCacheScope::kPrefix;

  for (const auto& [name, ep] : settings.providers) {
    const auto proto = pike::ai::ParseProviderProtocol(ep.protocol);
    const auto scope =
        ep.prompt_cache_scope.has_value()
            ? pike::ai::ParsePromptCacheScope(*ep.prompt_cache_scope)
                  .value_or(default_scope)
            : default_scope;
    cfg.providers.emplace(
        name, pike::ai::ProviderRouteConfig{
                  .protocol = proto,
                  .protocol_name =
                      proto.has_value()
                          ? std::string{pike::ai::ProviderProtocolName(*proto)}
                          : ep.protocol,
                  .base_url = ep.base_url,
                  .api_key_env = ep.api_key_env,
                  .extra_headers = ep.extra_headers,
                  .prompt_cache_scope = scope,
              });
    std::vector<pike::ai::DeclaredModelEntry> decls;
    for (const auto& dm : ep.models) {
      if (!dm.id.empty()) {
        decls.push_back(ConvertDeclaredModel(dm));
      }
    }
    if (!decls.empty()) {
      cfg.declared_models.emplace(name, std::move(decls));
    }
  }

  if (const char* pe = std::getenv("PIKE_PROVIDER");
      pe != nullptr && pe[0] != '\0' && std::string_view{pe} != "mock") {
    const std::string env_prov{pe};
    if (pike::ai::FindProviderPreset(env_prov) != nullptr ||
        cfg.providers.contains(env_prov)) {
      cfg.default_provider = env_prov;
    }
  }
  return cfg;
}

void AppendRuntimeInitDiagnostics(const pike::ai::ModelRuntime& runtime,
                                  const std::string& cache_path,
                                  std::vector<ProbeDiagnosticWire>& out) {
  const auto cache_rep = runtime.Catalog().LastCacheLoadReport();
  if (cache_rep.corrupted && !cache_rep.warning.empty()) {
    out.push_back(ProbeDiagnosticWire{
        .severity = "warning",
        .code = "catalog_cache_corrupted",
        .scope = "catalog",
        .path = cache_path,
        .message = cache_rep.warning,
    });
  }
  for (const auto& st : runtime.Catalog().ProviderStatuses()) {
    if (!st.protocol.has_value()) {
      out.push_back(ProbeDiagnosticWire{
          .severity = "warning",
          .code = "invalid_protocol",
          .scope = "config",
          .message = "Invalid protocol '" + st.protocol_name +
                     "' for provider '" + st.name + "'",
      });
    }
  }
}

void AppendRefreshReportDiagnostics(const pike::ai::CatalogRefreshReport& rep,
                                    const std::string& cache_path,
                                    std::vector<ProbeDiagnosticWire>& out) {
  for (const auto& pr : rep.providers) {
    if (pr.outcome == pike::ai::ProviderRefreshOutcome::kFailed &&
        !pr.error_message.empty()) {
      out.push_back(ProbeDiagnosticWire{
          .severity = "warning",
          .code = "catalog_refresh_failed",
          .scope = "catalog",
          .message = "Failed refreshing models from '" + pr.provider +
                     "': " + pr.error_message,
      });
    }
  }
  if (!rep.cache_save_error.empty()) {
    out.push_back(ProbeDiagnosticWire{
        .severity = "warning",
        .code = "catalog_cache_save_failed",
        .scope = "catalog",
        .path = cache_path,
        .message = rep.cache_save_error,
    });
  }
}

// Performs either explicit ETag refresh (`refresh == true`) or bounded 1.5 s
// cold probe ONLY for ready routes that have zero cached and zero declared
// models. Never performs network I/O when `offline == true` or when every ready
// provider already has cached or declared models.
pike::Task<pike::Result<bool>> SyncCatalogForProbe(
    pike::HttpClient& http, pike::ai::ModelRuntime& runtime,
    const std::string& cache_path, bool refresh, bool offline,
    std::chrono::milliseconds cold_probe_timeout,
    std::vector<ProbeDiagnosticWire>& diagnostics, pike::CancelToken token) {
  if (token.IsCancelled()) {
    co_return pike::Fail(pike::ErrorCode::kCancelled, "probe cancelled");
  }
  if (runtime.Inference().IsMock()) {
    co_return false;
  }
  if (offline) {
    if (refresh) {
      diagnostics.push_back(ProbeDiagnosticWire{
          .severity = "warning",
          .code = "offline_refresh_skipped",
          .scope = "catalog",
          .message = "Skipped remote /models refresh while offline",
      });
    }
    co_return false;
  }

  if (refresh) {
    auto rep = co_await runtime.Catalog().Refresh(
        pike::ai::CatalogRefreshOptions{
            .force_refresh = true,
            .save_cache = true,
        },
        std::move(token));
    if (!rep.has_value()) {
      if (rep.error().code == pike::ErrorCode::kCancelled) {
        co_return std::unexpected(std::move(rep.error()));
      }
      diagnostics.push_back(ProbeDiagnosticWire{
          .severity = "warning",
          .code = rep.error().code == pike::ErrorCode::kTimeout
                      ? "catalog_refresh_timeout"
                      : "catalog_refresh_failed",
          .scope = "catalog",
          .message = rep.error().message,
      });
      co_return true;
    }
    AppendRefreshReportDiagnostics(*rep, cache_path, diagnostics);
    co_return true;
  }

  // Offline-first default: zero network I/O when every ready provider already
  // has cached or declared models. Only ready routes with zero cached AND zero
  // declared models trigger a bounded 1.5 s cold probe.
  std::vector<std::string> cold_targets;
  for (const auto& st : runtime.Catalog().ProviderStatuses()) {
    if (st.ready && !st.has_cache && st.model_count == 0U) {
      cold_targets.push_back(st.name);
    }
  }
  if (cold_targets.empty()) {
    co_return false;
  }

  const auto bounded = cold_probe_timeout.count() > 0
                           ? cold_probe_timeout
                           : ProbeOptions::kDefaultColdProbeTimeout;
  struct ColdControl {
    pike::CancelSource cancel{};
    bool caller_cancelled{false};
    bool timed_out{false};
  };
  auto ctl = std::make_shared<ColdControl>();
  pike::CancelToken::Registration cancel_reg;
  if (token.CanBeCancelled()) {
    cancel_reg = token.OnCancel([ctl]() {
      ctl->caller_cancelled = true;
      ctl->cancel.Cancel();
    });
  }
  pike::ScopedLoopTimer timer;
  timer.ScheduleAfter(http.Loop(), bounded, [ctl]() {
    ctl->timed_out = true;
    ctl->cancel.Cancel();
  });

  std::vector<pike::Task<pike::Result<pike::ai::CatalogRefreshReport>>> tasks;
  tasks.reserve(cold_targets.size());
  for (const std::string& prov : cold_targets) {
    tasks.push_back(runtime.Catalog().Refresh(
        pike::ai::CatalogRefreshOptions{
            .provider = prov,
            .force_refresh = true,
            .connect_timeout = bounded,
            .total_timeout = bounded,
            .save_cache = true,
        },
        ctl->cancel.Token()));
  }
  auto results = co_await pike::WhenAll(std::move(tasks));
  timer.Cancel();
  cancel_reg.Reset();

  if (ctl->caller_cancelled) {
    co_return pike::Fail(pike::ErrorCode::kCancelled, "probe cancelled");
  }
  if (ctl->timed_out) {
    diagnostics.push_back(ProbeDiagnosticWire{
        .severity = "warning",
        .code = "catalog_refresh_timeout",
        .scope = "catalog",
        .message = "Timed out cold-probing /models (" +
                   std::to_string(bounded.count()) +
                   "ms); returning offline catalog",
    });
    co_return false;
  }
  for (const auto& res : results) {
    if (!res.has_value()) {
      diagnostics.push_back(ProbeDiagnosticWire{
          .severity = "warning",
          .code = res.error().code == pike::ErrorCode::kTimeout
                      ? "catalog_refresh_timeout"
                      : "catalog_refresh_failed",
          .scope = "catalog",
          .message = res.error().message,
      });
      continue;
    }
    AppendRefreshReportDiagnostics(*res, cache_path, diagnostics);
  }
  co_return false;
}

std::vector<ProbeProviderWire> BuildProviderWires(
    const pike::ai::ModelRuntime& runtime, std::size_t mock_model_count) {
  std::vector<ProbeProviderWire> out;
  if (runtime.Inference().IsMock()) {
    out.push_back(ProbeProviderWire{
        .name = "mock",
        .protocol = std::string{pike::ai::ProviderProtocolName(
            pike::ai::ProviderProtocol::kOpenAiChatCompletions)},
        .base_url = "mock://local",
        .endpoint_url = "mock://local/models",
        .is_preset = false,
        .configured = true,
        .ready = true,
        .has_stored_key = false,
        .auth_source = "direct",
        .model_count = mock_model_count,
        .has_cache = false,
        .cache_stale = false,
        .cache_fetched_at_unix_sec = 0,
    });
    return out;
  }
  const auto statuses = runtime.Catalog().ProviderStatuses();
  out.reserve(statuses.size());
  for (const auto& st : statuses) {
    out.push_back(ProbeProviderWire{
        .name = st.name,
        .protocol =
            st.protocol.has_value()
                ? std::string{pike::ai::ProviderProtocolName(*st.protocol)}
                : st.protocol_name,
        .base_url = st.base_url,
        .endpoint_url = st.endpoint_url,
        .is_preset = st.is_preset,
        .configured = st.configured,
        .ready = st.ready,
        .has_stored_key = st.has_stored_key,
        .auth_source =
            std::string{pike::ai::ProviderAuthSourceName(st.auth_source)},
        .missing_reason = st.ready ? std::string{} : st.missing_reason,
        .model_count = st.model_count,
        .has_cache = st.has_cache,
        .cache_stale = st.cache_stale,
        .cache_fetched_at_unix_sec = st.cache_fetched_at_unix_sec,
    });
  }
  return out;
}

std::vector<ProbeModelWire> BuildModelWires(
    const pike::ai::ModelRuntime& runtime,
    const std::vector<ProbeProviderWire>& providers) {
  std::unordered_map<std::string_view, std::string_view> proto_by_provider;
  for (const auto& p : providers) {
    proto_by_provider.emplace(p.name, p.protocol);
  }

  std::vector<pike::ai::ModelInfo> raw = runtime.Catalog().AvailableModels();
  if (runtime.Inference().IsMock() && raw.empty()) {
    raw.push_back(pike::ai::ModelInfo{
        .id = "mock",
        .name = "Mock Model",
        .provider = "mock",
        .kind = pike::ai::ModelKind::kChat,
        .input_modalities = {pike::ai::InputModality::kText,
                             pike::ai::InputModality::kImage},
        .reasoning_levels =
            pike::ai::ThinkingLevelsUpTo(pike::ai::ThinkingLevel::kMax),
        .context_window = 200000,
        .max_output_tokens = 16384,
        .provenance = pike::ai::MetadataProvenance::kDeclared,
    });
  }

  std::vector<ProbeModelWire> out;
  out.reserve(raw.size());
  for (const auto& m : raw) {
    const std::string prov =
        m.provider.empty() ? std::string{"mock"} : m.provider;
    std::string proto;
    if (const auto it = proto_by_provider.find(prov);
        it != proto_by_provider.end()) {
      proto = std::string{it->second};
    } else if (runtime.Inference().IsMock()) {
      proto = std::string{pike::ai::ProviderProtocolName(
          pike::ai::ProviderProtocol::kOpenAiChatCompletions)};
    }

    ProbeModelWire wire{
        .key = prov + "/" + m.id,
        .id = m.id,
        .name = m.name.empty() ? m.id : m.name,
        .provider = prov,
        .protocol = std::move(proto),
        .kind = std::string{pike::ai::ModelKindName(m.kind)},
        .context_window = m.context_window,
        .max_output_tokens = m.max_output_tokens,
        .supports_reasoning = m.SupportsReasoning(),
        .provenance =
            std::string{pike::ai::MetadataProvenanceName(m.provenance)},
        .context_window_provenance =
            std::string{
                pike::ai::MetadataProvenanceName(m.context_window_provenance)},
        .pricing_provenance =
            std::string{pike::ai::MetadataProvenanceName(m.pricing_provenance)},
        .reasoning_provenance = std::string{pike::ai::MetadataProvenanceName(
            m.reasoning_provenance)},
    };
    wire.reasoning_levels.reserve(m.reasoning_levels.size());
    for (const auto lvl : m.reasoning_levels) {
      wire.reasoning_levels.emplace_back(pike::ai::ThinkingLevelName(lvl));
    }
    wire.input_modalities.reserve(m.input_modalities.size());
    for (const auto mod : m.input_modalities) {
      wire.input_modalities.emplace_back(pike::ai::InputModalityName(mod));
    }
    if (const auto pc = m.prompt_cache;
        pc.has_value() && (pc->short_ttl_seconds.has_value() ||
                           pc->long_ttl_seconds.has_value())) {
      wire.prompt_cache = ProbePromptCacheWire{
          .short_ttl_seconds = pc->short_ttl_seconds,
          .long_ttl_seconds = pc->long_ttl_seconds,
      };
    }
    if (const auto pr = m.pricing; pr.has_value()) {
      wire.pricing = ProbePricingWire{
          .input_per_million = pr->input_per_million,
          .output_per_million = pr->output_per_million,
          .cache_read_per_million = pr->cache_read_per_million,
          .cache_write_per_million = pr->cache_write_per_million,
          .cache_write_1h_per_million = pr->cache_write_1h_per_million,
      };
    }
    out.push_back(std::move(wire));
  }
  return out;
}

std::optional<std::string> ResolveDefaultModelWire(
    const pike::ai::ModelRuntime& runtime,
    const std::vector<ProbeModelWire>& models) {
  if (const std::string dm = runtime.Catalog().DefaultModel(); !dm.empty()) {
    if (runtime.Inference().IsMock() && dm.find('/') == std::string::npos) {
      return "mock/" + dm;
    }
    return dm;
  }
  if (runtime.Inference().IsMock() && !models.empty()) {
    return models.front().key;
  }
  return std::nullopt;
}

pike::Result<pike::ai::ModelRuntime> OpenProbeRuntime(
    pike::HttpClient& http, const pike::config::Settings& settings,
    const std::map<std::string, std::string>& stored_api_keys,
    const std::string& cache_path, bool offline) {
  if (IsMockEnvProvider()) {
    PIKE_ASSIGN_OR_RETURN(auto script, pike::ai::MockScriptFromEnv());
    return pike::ai::ModelRuntime::CreateMock(std::move(script));
  }
  return pike::ai::ModelRuntime::FromConfig(
      http, BuildRuntimeConfig(settings, stored_api_keys, cache_path, offline));
}

pike::Task<pike::Result<ProbeWorkspaceWire>> EvaluateWorkspaceSnapshot(
    pike::HttpClient& http, const ResolvedProbeDirs& dirs,
    std::string_view raw_cwd, std::optional<bool> project_trust_override,
    bool refresh, bool offline, std::chrono::milliseconds cold_probe_timeout,
    const std::map<std::string, std::string>& stored_api_keys,
    const std::vector<ProbeModelWire>& global_models,
    const std::optional<std::string>& global_default_model,
    const std::vector<std::string>& global_enabled_models,
    pike::CancelToken token) {
  if (raw_cwd.empty()) {
    co_return pike::Fail(pike::ErrorCode::kInvalidArgument,
                         "workspace snapshot requires a non-empty 'cwd'");
  }
  const std::string canonical_cwd = pike::config::CanonicalizePath(raw_cwd);
  std::error_code ec;
  if (!std::filesystem::exists(std::filesystem::path{canonical_cwd}, ec) ||
      !std::filesystem::is_directory(std::filesystem::path{canonical_cwd},
                                     ec)) {
    co_return pike::Fail(
        pike::ErrorCode::kNotFound,
        "workspace directory does not exist: " + canonical_cwd);
  }

  pike::config::ResourceLoader loader{pike::config::ResourceLoaderOptions{
      .cwd = canonical_cwd,
      .config_dir = dirs.config_dir,
      .project_trust_override = project_trust_override,
      .has_ui = false,
  }};
  auto loaded_res = loader.Reload();
  if (!loaded_res.has_value()) {
    co_return std::unexpected(std::move(loaded_res.error()));
  }
  const pike::config::ResourceSnapshot& snap = *loaded_res;

  ProbeWorkspaceWire ws{
      .cwd = canonical_cwd,
      .project_trust =
          ProbeProjectTrustWire{
              .state = snap.trust.state,
              .trusted = snap.trust.trusted,
              .saved_decision =
                  std::string{TrustDecisionName(snap.trust.saved_decision)},
              .has_trust_requiring_resources =
                  snap.trust.has_trust_requiring_resources,
              .detected_local_resources = snap.trust.detected_local_resources,
              .matched_trust_path = snap.trust.matched_trust_path,
          },
      .project_config_loaded = snap.settings.project_loaded,
      .default_model = global_default_model,
      .enabled_models = snap.settings.merged.enabled_models,
      .default_codemode = ResolveDefaultCodemode(snap.settings.merged),
  };

  AppendConfigDiagnostics(snap.diagnostics, ws.diagnostics);

  ws.skills.reserve(snap.skills.size());
  for (const auto& s : snap.skills) {
    ws.skills.push_back(ProbeSkillWire{
        .name = s.name,
        .description = s.description,
        .file_path = s.file_path,
        .scope = std::string{ResourceScopeName(s.scope)},
        .disable_model_invocation = s.disable_model_invocation,
    });
  }

  ws.slash_commands.push_back(ProbeSlashCommandWire{
      .name = "plan",
      .description =
          "Toggle Plan Mode or submit a prompt in read-only Plan Mode",
      .kind = "builtin",
      .scope = "builtin",
      .argument_hint = "[on|off|<prompt>]",
  });
  ws.slash_commands.push_back(ProbeSlashCommandWire{
      .name = "compact",
      .description = "Compact conversation history",
      .kind = "builtin",
      .scope = "builtin",
      .argument_hint = "[instructions]",
  });

  for (const auto& pt : snap.prompt_templates) {
    ws.slash_commands.push_back(ProbeSlashCommandWire{
        .name = pt.name,
        .description = pt.description,
        .kind = "prompt_template",
        .scope = std::string{ResourceScopeName(pt.scope)},
        .file_path = pt.file_path,
        .argument_hint = pt.argument_hint,
    });
  }
  if (snap.settings.merged.tui.enable_skill_commands) {
    for (const auto& s : snap.skills) {
      ws.slash_commands.push_back(ProbeSlashCommandWire{
          .name = "skill:" + s.name,
          .description = s.description,
          .kind = "skill",
          .scope = std::string{ResourceScopeName(s.scope)},
          .file_path = s.file_path,
      });
    }
  }

  // Only populate `workspace_models` when a TRUSTED `<cwd>/.pike/config.json`
  // was loaded AND alters the effective model catalog (models, enabled_models,
  // or default_model).
  if (snap.trust.trusted && snap.settings.project_loaded) {
    auto ws_rt = OpenProbeRuntime(http, snap.settings.merged, stored_api_keys,
                                  dirs.cache_path, offline);
    if (!ws_rt.has_value()) {
      co_return std::unexpected(std::move(ws_rt.error()));
    }
    AppendRuntimeInitDiagnostics(*ws_rt, dirs.cache_path, ws.diagnostics);
    auto synced = co_await SyncCatalogForProbe(
        http, *ws_rt, dirs.cache_path, refresh, offline, cold_probe_timeout,
        ws.diagnostics, std::move(token));
    if (!synced.has_value()) {
      co_return std::unexpected(std::move(synced.error()));
    }
    const std::size_t mock_count =
        ws_rt->Inference().IsMock()
            ? std::max<std::size_t>(1U,
                                    ws_rt->Catalog().AvailableModels().size())
            : 0U;
    const auto ws_providers = BuildProviderWires(*ws_rt, mock_count);
    auto ws_models = BuildModelWires(*ws_rt, ws_providers);
    const auto ws_default_model = ResolveDefaultModelWire(*ws_rt, ws_models);
    ws.default_model = ws_default_model;

    const bool catalog_changed = ws_models != global_models ||
                                 ws.enabled_models != global_enabled_models ||
                                 ws_default_model != global_default_model;
    if (catalog_changed) {
      ws.workspace_models = std::move(ws_models);
    }
  }

  co_return ws;
}

}  // namespace probe_detail

pike::Task<pike::Result<ProbeResultWire>> RunProbeAsync(
    pike::HttpClient& http, ProbeOptions options, pike::CancelToken token) {
  auto dirs_res = probe_detail::ResolveProbeDirs(
      options.config_dir, options.data_dir, options.state_dir);
  if (!dirs_res.has_value()) {
    co_return std::unexpected(std::move(dirs_res.error()));
  }
  const probe_detail::ResolvedProbeDirs dirs = std::move(*dirs_res);
  const bool offline = options.offline || probe_detail::IsOfflineFromEnv();

  // Strictly workspace-free global load: empty cwd + project_trusted = false.
  const auto loaded = pike::config::LoadSettings(/*cwd=*/"", dirs.config_dir,
                                                 /*project_trusted=*/false);
  std::vector<ProbeDiagnosticWire> diagnostics;
  probe_detail::AppendConfigDiagnostics(loaded.diagnostics, diagnostics);
  const auto stored_keys =
      probe_detail::LoadStoredCredentialsSafe(dirs.data_dir, diagnostics);

  auto rt_res = probe_detail::OpenProbeRuntime(http, loaded.user, stored_keys,
                                               dirs.cache_path, offline);
  if (!rt_res.has_value()) {
    co_return std::unexpected(std::move(rt_res.error()));
  }
  pike::ai::ModelRuntime runtime = std::move(*rt_res);
  probe_detail::AppendRuntimeInitDiagnostics(runtime, dirs.cache_path,
                                             diagnostics);

  auto refreshed_res = co_await probe_detail::SyncCatalogForProbe(
      http, runtime, dirs.cache_path, options.refresh, offline,
      options.cold_probe_timeout, diagnostics, token);
  if (!refreshed_res.has_value()) {
    co_return std::unexpected(std::move(refreshed_res.error()));
  }

  const std::size_t mock_count =
      runtime.Inference().IsMock()
          ? std::max<std::size_t>(1U,
                                  runtime.Catalog().AvailableModels().size())
          : 0U;
  auto providers = probe_detail::BuildProviderWires(runtime, mock_count);
  auto models = probe_detail::BuildModelWires(runtime, providers);
  auto default_model = probe_detail::ResolveDefaultModelWire(runtime, models);

  ProbeResultWire out{
      .pike_version = std::string{pike::kVersion},
      .protocol_version = kHostProtocolVersion,
      .config_dir = dirs.config_dir,
      .data_dir = dirs.data_dir,
      .state_dir = dirs.state_dir,
      .offline = offline,
      .refreshed = *refreshed_res,
      .default_model = default_model,
      .enabled_models = loaded.user.enabled_models,
      .default_codemode = probe_detail::ResolveDefaultCodemode(loaded.user),
      .default_thinking = loaded.user.default_thinking,
      .cache_retention = loaded.user.cache_retention.value_or("short"),
      .prompt_cache_scope = loaded.user.prompt_cache_scope.value_or("prefix"),
      .default_project_trust =
          std::string{pike::config::DefaultProjectTrustName(
              loaded.user.default_project_trust)},
      .providers = std::move(providers),
      .models = std::move(models),
      .diagnostics = std::move(diagnostics),
  };
  out.capabilities.reserve(kHostCapabilityCount);
  ForEachHostCapability(
      [&](std::string_view cap) { out.capabilities.emplace_back(cap); });

  if (!options.cwd.empty()) {
    auto ws_res = co_await probe_detail::EvaluateWorkspaceSnapshot(
        http, dirs, options.cwd, options.project_trust_override,
        options.refresh, offline, options.cold_probe_timeout, stored_keys,
        out.models, out.default_model, out.enabled_models, std::move(token));
    if (!ws_res.has_value()) {
      co_return std::unexpected(std::move(ws_res.error()));
    }
    out.workspace = std::move(*ws_res);
  }

  co_return out;
}

pike::Task<pike::Result<ProbeWorkspaceWire>> RunWorkspaceSnapshotAsync(
    pike::HttpClient& http, WorkspaceSnapshotOptions options,
    pike::CancelToken token) {
  auto dirs_res = probe_detail::ResolveProbeDirs(
      options.config_dir, options.data_dir, options.state_dir);
  if (!dirs_res.has_value()) {
    co_return std::unexpected(std::move(dirs_res.error()));
  }
  const probe_detail::ResolvedProbeDirs dirs = std::move(*dirs_res);
  const bool offline = options.offline || probe_detail::IsOfflineFromEnv();

  // Compute global baseline strictly offline (zero network I/O on user routes
  // unless the workspace itself triggers refresh/cold probe for trusted
  // routes).
  const auto loaded_user = pike::config::LoadSettings(
      /*cwd=*/"", dirs.config_dir, /*project_trusted=*/false);
  std::vector<ProbeDiagnosticWire> ignored_user_diags;
  const auto stored_keys = probe_detail::LoadStoredCredentialsSafe(
      dirs.data_dir, ignored_user_diags);
  auto user_rt = probe_detail::OpenProbeRuntime(
      http, loaded_user.user, stored_keys, dirs.cache_path, /*offline=*/true);
  if (!user_rt.has_value()) {
    co_return std::unexpected(std::move(user_rt.error()));
  }
  const std::size_t mock_count =
      user_rt->Inference().IsMock()
          ? std::max<std::size_t>(1U,
                                  user_rt->Catalog().AvailableModels().size())
          : 0U;
  const auto user_providers =
      probe_detail::BuildProviderWires(*user_rt, mock_count);
  const auto user_models =
      probe_detail::BuildModelWires(*user_rt, user_providers);
  const auto user_default_model =
      probe_detail::ResolveDefaultModelWire(*user_rt, user_models);

  co_return co_await probe_detail::EvaluateWorkspaceSnapshot(
      http, dirs, options.cwd, options.project_trust_override, options.refresh,
      offline, options.cold_probe_timeout, stored_keys, user_models,
      user_default_model, loaded_user.user.enabled_models, std::move(token));
}

namespace {

std::string FormatProbeHelp() {
  return "Usage:\n"
         "  pike probe --json [--refresh] [--offline] [--cwd <dir>]\n\n"
         "Options:\n"
         "  --json              Emit machine-readable snake_case JSON probe "
         "payload\n"
         "  --refresh           Perform conditional ETag GET /models refresh "
         "and update local cache\n"
         "  --offline           Disable all network I/O (including 1.5s cold "
         "probes)\n"
         "  --cwd <dir>         Include non-interactive workspace trust, "
         "skills, slash commands, and catalog diff\n"
         "  -h, --help          Show this help message and exit\n";
}

}  // namespace

int RunProbeCommand(std::span<const std::string_view> args) {
  bool json_mode = false;
  bool refresh = false;
  bool offline = false;
  std::optional<std::string> cwd;
  const std::array<detail::ArgSpec, 4> specs = {{
      detail::ArgSpec::Flag("--json", &json_mode),
      detail::ArgSpec::Flag("--refresh", &refresh),
      detail::ArgSpec::Flag("--offline", &offline),
      detail::ArgSpec::Opt("--cwd", &cwd, "DIR"),
  }};
  auto parsed =
      detail::ParseArgs(args, specs,
                        {.allow_positionals = false,
                         .error_style = detail::ArgErrorStyle::kTopLevel});
  if (!parsed.has_value()) {
    detail::EmitErr(parsed.error().message);
    return 2;
  }
  if (parsed->help_requested) {
    detail::EmitOut(FormatProbeHelp());
    return 0;
  }
  if (cwd.has_value() && cwd->empty()) {
    detail::EmitErr("Error: Option '--cwd' requires a directory");
    return 2;
  }

  pike::EventLoop loop;
  auto http_res = pike::HttpClient::Create(loop);
  if (!http_res.has_value()) {
    detail::EmitErr(pike::FormatError(http_res.error()));
    return 1;
  }
  pike::HttpClient http = std::move(*http_res);

  ProbeOptions opts{
      .cwd = cwd.value_or(std::string{}),
      .refresh = refresh,
      .offline = offline || probe_detail::IsOfflineFromEnv(),
  };

  pike::CancelSource cancel_src;
  std::optional<pike::Result<ProbeResultWire>> outcome;
  const pike::OpId done_op = loop.CreateOp();
  pike::AsyncOp running_op = pike::StartTask(
      loop, RunProbeAsync(http, std::move(opts), cancel_src.Token()),
      [&outcome, &loop, done_op](pike::Result<ProbeResultWire> res) {
        outcome = std::move(res);
        loop.Complete(done_op);
      });
  const auto deadline =
      pike::EventLoop::Now() + std::chrono::seconds{refresh ? 20 : 5};
  if (const pike::Status wait_st = loop.RunUntil(done_op, deadline);
      !wait_st.has_value()) {
    cancel_src.Cancel();
    running_op.Cancel();
    detail::EmitErr("Error: probe timed out");
    return 1;
  }
  if (!outcome.has_value()) {
    detail::EmitErr("Error: probe completed without a result");
    return 1;
  }
  if (!outcome->has_value()) {
    detail::EmitErr(pike::FormatError(outcome->error()));
    return 1;
  }

  const ProbeResultWire& result = **outcome;
  if (json_mode) {
    const std::string encoded = pike::json::ToJsonString(result);
    if (encoded.empty()) {
      detail::EmitErr("Error: failed to serialize probe payload as JSON");
      return 1;
    }
    detail::EmitOut(encoded);
    return 0;
  }

  std::size_t ready_count = 0;
  for (const auto& p : result.providers) {
    if (p.ready) ++ready_count;
  }
  detail::EmitOut("pike " + result.pike_version + " (protocol v" +
                  std::to_string(result.protocol_version) + ")");
  detail::EmitOut("  providers ready: " + std::to_string(ready_count) + "/" +
                  std::to_string(result.providers.size()));
  detail::EmitOut("  models: " + std::to_string(result.models.size()));
  if (result.default_model.has_value()) {
    detail::EmitOut("  default_model: " + *result.default_model);
  }
  detail::EmitOut("  default_codemode: " + result.default_codemode);
  for (const auto& d : result.diagnostics) {
    detail::EmitErr("[" + d.severity + "] " + d.code + ": " + d.message);
  }
  return 0;
}

}  // namespace pike::cli
