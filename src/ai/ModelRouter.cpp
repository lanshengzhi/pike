#include "pike/ai/ModelRouter.hpp"

#include "AdapterCommon.hpp"
#include "CatalogParser.hpp"
#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/GeminiAdapter.hpp"
#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
#include "pike/ai/OpenAiResponsesAdapter.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::ai {
namespace {

using detail::BuildCatalogRefreshRequest;
using detail::InferFallbackReasoning;
using detail::kMaxCatalogResponseBytes;
using detail::ParsedCatalogEntry;
using detail::ParseRemoteCatalogPayload;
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

std::vector<ModelInfo> BuildDefaultCatalog() {
  const auto text_and_image =
      std::vector<InputModality>{InputModality::kText, InputModality::kImage};
  const auto full_thinking = ThinkingLevelsUpTo(ThinkingLevel::kMax);
  const auto high_thinking = ThinkingLevelsUpTo(ThinkingLevel::kHigh);

  return {
      ModelInfo{
          .id = "claude-sonnet-4-5",
          .name = "Claude Sonnet 4.5",
          .provider = "anthropic",
          .kind = ModelKind::kChat,
          .input_modalities = text_and_image,
          .reasoning_levels = full_thinking,
          .context_window = 200'000,
          .max_output_tokens = 64'000,
          .pricing =
              ModelPricing{
                  .input_per_million = 3.0,
                  .output_per_million = 15.0,
                  .cache_read_per_million = 0.30,
                  .cache_write_per_million = 3.75,
              },
      },
      ModelInfo{
          .id = "claude-opus-4-6",
          .name = "Claude Opus 4.6",
          .provider = "anthropic",
          .kind = ModelKind::kChat,
          .input_modalities = text_and_image,
          .reasoning_levels = full_thinking,
          .context_window = 200'000,
          .max_output_tokens = 64'000,
          .pricing =
              ModelPricing{
                  .input_per_million = 5.0,
                  .output_per_million = 25.0,
                  .cache_read_per_million = 0.50,
                  .cache_write_per_million = 6.25,
              },
      },
      ModelInfo{
          .id = "claude-haiku-4-5",
          .name = "Claude Haiku 4.5",
          .provider = "anthropic",
          .kind = ModelKind::kChat,
          .input_modalities = text_and_image,
          .reasoning_levels = full_thinking,
          .context_window = 200'000,
          .max_output_tokens = 64'000,
          .pricing =
              ModelPricing{
                  .input_per_million = 1.0,
                  .output_per_million = 5.0,
                  .cache_read_per_million = 0.10,
                  .cache_write_per_million = 1.25,
              },
      },
      ModelInfo{
          .id = "gpt-5.2-codex",
          .name = "GPT-5.2 Codex",
          .provider = "openai",
          .kind = ModelKind::kChat,
          .input_modalities = text_and_image,
          .reasoning_levels = high_thinking,
          .context_window = 400'000,
          .max_output_tokens = 128'000,
          .pricing =
              ModelPricing{
                  .input_per_million = 1.75,
                  .output_per_million = 14.0,
                  .cache_read_per_million = 0.175,
                  .cache_write_per_million = 0.0,
              },
      },
      ModelInfo{
          .id = "gpt-5.2",
          .name = "GPT-5.2",
          .provider = "openai",
          .kind = ModelKind::kChat,
          .input_modalities = text_and_image,
          .reasoning_levels = high_thinking,
          .context_window = 400'000,
          .max_output_tokens = 128'000,
          .pricing =
              ModelPricing{
                  .input_per_million = 1.75,
                  .output_per_million = 14.0,
                  .cache_read_per_million = 0.175,
                  .cache_write_per_million = 0.0,
              },
      },
      ModelInfo{
          .id = "gpt-5-mini",
          .name = "GPT-5 Mini",
          .provider = "openai",
          .kind = ModelKind::kChat,
          .input_modalities = text_and_image,
          .reasoning_levels = high_thinking,
          .context_window = 400'000,
          .max_output_tokens = 128'000,
          .pricing =
              ModelPricing{
                  .input_per_million = 0.25,
                  .output_per_million = 2.0,
                  .cache_read_per_million = 0.025,
                  .cache_write_per_million = 0.0,
              },
      },
      ModelInfo{
          .id = "gemini-2.5-pro",
          .name = "Gemini 2.5 Pro",
          .provider = "gemini",
          .kind = ModelKind::kChat,
          .input_modalities = text_and_image,
          .reasoning_levels = full_thinking,
          .context_window = 1'048'576,
          .max_output_tokens = 65'536,
          .pricing =
              ModelPricing{
                  .input_per_million = 1.25,
                  .output_per_million = 10.0,
                  .cache_read_per_million = 0.31,
                  .cache_write_per_million = 0.0,
              },
      },
      ModelInfo{
          .id = "gemini-2.5-flash",
          .name = "Gemini 2.5 Flash",
          .provider = "gemini",
          .kind = ModelKind::kChat,
          .input_modalities = text_and_image,
          .reasoning_levels = full_thinking,
          .context_window = 1'048'576,
          .max_output_tokens = 65'536,
          .pricing =
              ModelPricing{
                  .input_per_million = 0.30,
                  .output_per_million = 2.50,
                  .cache_read_per_million = 0.075,
                  .cache_write_per_million = 0.0,
              },
      },
      ModelInfo{
          .id = "anthropic/claude-sonnet-4-5",
          .name = "Claude Sonnet 4.5 (OpenRouter)",
          .provider = "openrouter",
          .kind = ModelKind::kChat,
          .input_modalities = text_and_image,
          .reasoning_levels = high_thinking,
          .context_window = 200'000,
          .max_output_tokens = 64'000,
          .pricing =
              ModelPricing{
                  .input_per_million = 3.0,
                  .output_per_million = 15.0,
                  .cache_read_per_million = 0.30,
                  .cache_write_per_million = 3.75,
              },
      },
  };
}

void SeedBuiltinProviderRoutes(
    std::map<std::string, ProviderRouteConfig>& providers) {
  for (const ProviderPreset& preset : ProviderPresets()) {
    auto it = providers.find(std::string{preset.name});
    if (it == providers.end()) {
      providers.emplace(
          std::string{preset.name},
          ProviderRouteConfig{
              .protocol = preset.protocol,
              .base_url = std::string{preset.default_base_url},
              .api_key_env = std::string{preset.primary_api_key_env},
          });
      continue;
    }
    if (it->second.base_url.empty()) {
      it->second.base_url = std::string{preset.default_base_url};
    }
  }
}

ModelInfo SynthesizePassthroughInfo(std::string_view provider_name,
                                    std::string_view bare_id) {
  return ModelInfo{
      .id = std::string{bare_id},
      .name = std::string{bare_id},
      .provider = std::string{provider_name},
      .kind = ModelKind::kChat,
      .input_modalities = {InputModality::kText, InputModality::kImage},
      .reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kMax),
  };
}

std::optional<std::vector<ParsedCatalogEntry>> ParseRemoteCatalogWithFallback(
    std::string_view provider_name, ProviderProtocol protocol,
    std::string_view body) {
  auto parsed = ParseRemoteCatalogPayload(provider_name, protocol, body);
  if (!parsed.has_value()) {
    return std::nullopt;
  }
  for (ParsedCatalogEntry& entry : *parsed) {
    if (!entry.has_explicit_reasoning) {
      entry.info.reasoning_levels =
          InferFallbackReasoning(entry.info.id, protocol);
    }
  }
  return parsed;
}

void MergeProviderEntriesIntoCatalog(
    std::vector<ModelInfo>& catalog,
    const std::vector<ParsedCatalogEntry>& remote_entries) {
  for (const ParsedCatalogEntry& remote : remote_entries) {
    const std::string lower_prov = ToLowerAscii(remote.info.provider);
    const std::string lower_id = ToLowerAscii(remote.info.id);
    auto it = std::find_if(
        catalog.begin(), catalog.end(), [&](const ModelInfo& existing) {
          return ToLowerAscii(existing.provider) == lower_prov &&
                 ToLowerAscii(existing.id) == lower_id;
        });
    if (it == catalog.end()) {
      catalog.push_back(remote.info);
      continue;
    }
    if (remote.has_explicit_name && !remote.info.name.empty()) {
      it->name = remote.info.name;
    }
    if (remote.info.context_window > 0) {
      it->context_window = remote.info.context_window;
    }
    if (remote.info.max_output_tokens > 0) {
      it->max_output_tokens = remote.info.max_output_tokens;
    }
    if (remote.has_explicit_modalities) {
      it->input_modalities = remote.info.input_modalities;
    }
    if (remote.has_explicit_reasoning) {
      it->reasoning_levels = remote.info.reasoning_levels;
    }
    if (remote.info.pricing.has_value()) {
      it->pricing = remote.info.pricing;
    }
  }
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

const std::vector<ModelInfo>& BuiltinCatalog() {
  static const std::vector<ModelInfo> kCatalog = BuildDefaultCatalog();
  return kCatalog;
}

struct ModelRouter::Impl {
  struct ResolvedRoute {
    std::string provider{};
    std::string bare_model{};
    std::optional<ModelInfo> model_info{};
  };

  Impl(pike::HttpClient& http_ref, Config cfg)
      : http(http_ref), config(std::move(cfg)) {
    SeedBuiltinProviderRoutes(config.providers);
    base_catalog = config.catalog_overrides.empty() ? BuiltinCatalog()
                                                    : config.catalog_overrides;
    for (const auto& [prov_name, route_cfg] : config.providers) {
      for (ModelInfo m : route_cfg.extra_models) {
        if (m.provider.empty()) {
          m.provider = prov_name;
        }
        base_catalog.push_back(std::move(m));
      }
    }
    catalog = base_catalog;

    default_provider = config.default_provider;
    if (!config.default_model.empty()) {
      if (const auto r = ResolveRouteExplicit(
              config.default_model, default_provider.empty()
                                        ? std::string_view{"anthropic"}
                                        : std::string_view{default_provider});
          r.has_value()) {
        if (config.default_provider.empty()) {
          default_provider = r->provider;
        }
        active_provider = r->provider;
        active_model = r->bare_model;
      }
    }
    if (default_provider.empty()) {
      default_provider = "anthropic";
    }
    if (active_provider.empty()) {
      active_provider = default_provider;
    }
    if (active_model.empty()) {
      active_model = "claude-sonnet-4-5";
    }
  }

  pike::Result<ResolvedRoute> ResolveRoute(std::string_view spec) const {
    if (spec.empty()) {
      if (!active_provider.empty() && !active_model.empty()) {
        const std::string fallback = active_provider + "/" + active_model;
        return ResolveRouteExplicit(fallback, active_provider);
      }
      return ResolveRouteExplicit(active_model, active_provider);
    }
    return ResolveRouteExplicit(spec, default_provider);
  }

  pike::Result<ResolvedRoute> ResolveRouteExplicit(
      std::string_view effective, std::string_view preferred_provider) const {
    if (effective.empty()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "ModelRouter requires a non-empty model id");
    }

    // 1. Check explicit `<provider>/<model>` prefix against configured
    // providers (longest provider name wins).
    const std::string lower_spec = ToLowerAscii(effective);
    std::string matched_provider;
    std::string remainder;
    for (const auto& [prov_name, _] : config.providers) {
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
      std::optional<ModelInfo> found_info;
      const std::string lower_rem = ToLowerAscii(remainder);
      for (const ModelInfo& m : catalog) {
        if (ToLowerAscii(m.provider) == ToLowerAscii(matched_provider) &&
            ToLowerAscii(m.id) == lower_rem) {
          found_info = m;
          break;
        }
      }
      if (!found_info.has_value()) {
        found_info = SynthesizePassthroughInfo(matched_provider, remainder);
      }
      return ResolvedRoute{
          .provider = matched_provider,
          .bare_model = remainder,
          .model_info = std::move(found_info),
      };
    }

    // 2. Match bare model id against catalog (preferring preferred_provider
    // when multiple providers expose the same bare id).
    const ModelInfo* first_match = nullptr;
    for (const ModelInfo& m : catalog) {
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
    if (first_match != nullptr &&
        config.providers.contains(first_match->provider)) {
      return ResolvedRoute{
          .provider = first_match->provider,
          .bare_model = first_match->id,
          .model_info = *first_match,
      };
    }

    // 3. Infer provider from well-known model family prefixes if configured.
    if (lower_spec.starts_with("claude-") &&
        config.providers.contains("anthropic")) {
      return ResolvedRoute{
          .provider = "anthropic",
          .bare_model = std::string{effective},
          .model_info = SynthesizePassthroughInfo("anthropic", effective),
      };
    }
    if ((lower_spec.starts_with("gpt-") || lower_spec.starts_with("o1") ||
         lower_spec.starts_with("o3") || lower_spec.starts_with("o4") ||
         lower_spec.starts_with("codex-")) &&
        config.providers.contains("openai")) {
      return ResolvedRoute{
          .provider = "openai",
          .bare_model = std::string{effective},
          .model_info = SynthesizePassthroughInfo("openai", effective),
      };
    }
    if (lower_spec.starts_with("gemini-") &&
        config.providers.contains("gemini")) {
      return ResolvedRoute{
          .provider = "gemini",
          .bare_model = std::string{effective},
          .model_info = SynthesizePassthroughInfo("gemini", effective),
      };
    }

    // 4. If `effective` has a `<unknown_provider>/<model>` slash and doesn't
    // match any configured provider, fail with actionable error unless
    // preferred_provider is an aggregator like `openrouter`.
    if (effective.find('/') != std::string_view::npos) {
      if (preferred_provider == "openrouter" &&
          config.providers.contains("openrouter")) {
        return ResolvedRoute{
            .provider = "openrouter",
            .bare_model = std::string{effective},
            .model_info = SynthesizePassthroughInfo("openrouter", effective),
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

    if (!preferred_provider.empty() &&
        config.providers.contains(std::string{preferred_provider})) {
      return ResolvedRoute{
          .provider = std::string{preferred_provider},
          .bare_model = std::string{effective},
          .model_info =
              SynthesizePassthroughInfo(preferred_provider, effective),
      };
    }

    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Cannot route model '" + std::string{effective} + "'");
  }

  pike::Result<std::unique_ptr<ProviderAdapter>> BuildAdapter(
      const ResolvedRoute& resolved) {
    const auto it = config.providers.find(resolved.provider);
    if (it == config.providers.end()) {
      return pike::Fail(
          pike::ErrorCode::kNotFound,
          "Provider '" + resolved.provider + "' is not configured");
    }
    const ProviderRouteConfig& route = it->second;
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
  Config config;
  std::vector<ModelInfo> base_catalog{};
  std::vector<ModelInfo> catalog{};
  std::string default_provider{};
  std::string active_provider{};
  std::string active_model{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
  std::unordered_map<pike::OpId, std::shared_ptr<ProviderAdapter>> in_flight{};
  std::unordered_set<pike::OpId> active_refresh_ops{};

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    *alive = false;
    auto refresh_copy = std::move(active_refresh_ops);
    active_refresh_ops.clear();
    for (const pike::OpId op : refresh_copy) {
      (void)http.Cancel(op);
    }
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
  return impl_->catalog;
}

pike::AsyncOp ModelRouter::StartRefreshCatalog(
    CatalogRefreshCallback on_complete) {
  struct ProviderFetchSpec {
    std::string provider_name{};
    ProviderProtocol protocol{ProviderProtocol::kOpenAiChatCompletions};
    pike::HttpRequest request{};
  };

  std::vector<ProviderFetchSpec> targets;
  for (const auto& [prov_name, route] : impl_->config.providers) {
    if (auto req = BuildCatalogRefreshRequest(prov_name, route);
        req.has_value()) {
      targets.push_back(ProviderFetchSpec{
          .provider_name = prov_name,
          .protocol = route.protocol,
          .request = std::move(*req),
      });
    }
  }

  if (targets.empty()) {
    impl_->catalog = impl_->base_catalog;
    if (on_complete) {
      on_complete(impl_->catalog);
    }
    return {};
  }

  struct RefreshState {
    CatalogRefreshCallback on_complete{};
    std::vector<ModelInfo> base_catalog{};
    std::vector<std::optional<std::vector<ParsedCatalogEntry>>> results{};
    std::unordered_set<pike::OpId> in_flight_ops{};
    std::size_t remaining{0};
    bool starting{true};
    bool completed{false};
    bool cancelled{false};
  };

  auto state = std::make_shared<RefreshState>();
  state->on_complete = std::move(on_complete);
  state->base_catalog = impl_->base_catalog;
  state->results.resize(targets.size());
  state->remaining = targets.size();

  const std::shared_ptr<bool> is_alive = impl_->alive;
  Impl* raw_impl = impl_.get();
  // The outer op spans every per-provider transfer and completes only after
  // on_complete has observed the merged catalog (or the cancellation).
  pike::EventLoop* loop = &impl_->http.Loop();
  const pike::OpId outer_op = loop->CreateOp();

  auto maybe_finish = [raw_impl, is_alive, state, loop, outer_op]() {
    if (state->starting || state->completed || state->cancelled ||
        state->remaining != 0) {
      return;
    }
    state->completed = true;
    std::vector<ModelInfo> merged = state->base_catalog;
    for (const auto& slot : state->results) {
      if (slot.has_value()) {
        MergeProviderEntriesIntoCatalog(merged, *slot);
      }
    }
    if (*is_alive) {
      raw_impl->catalog = merged;
    }
    if (state->on_complete) {
      auto cb = std::move(state->on_complete);
      cb(std::move(merged));
    }
    loop->Complete(outer_op);
  };

  for (std::size_t idx = 0; idx < targets.size(); ++idx) {
    const std::string prov_name = targets[idx].provider_name;
    const ProviderProtocol proto = targets[idx].protocol;
    auto op_holder = std::make_shared<pike::OpId>(0);
    auto started = impl_->http.StartBuffered(
        std::move(targets[idx].request), kMaxCatalogResponseBytes,
        [raw_impl, is_alive, state, idx, prov_name, proto, op_holder,
         maybe_finish](pike::Result<pike::HttpResponse> resp) {
          if (*op_holder != 0) {
            state->in_flight_ops.erase(*op_holder);
            if (*is_alive) {
              raw_impl->active_refresh_ops.erase(*op_holder);
            }
          }
          if (!*is_alive || state->completed || state->cancelled) {
            return;
          }
          if (resp.has_value() && resp->http_status >= 200 &&
              resp->http_status < 300 && !resp->truncated) {
            state->results[idx] =
                ParseRemoteCatalogWithFallback(prov_name, proto, resp->body);
          }
          if (state->remaining > 0) {
            --state->remaining;
          }
          maybe_finish();
        });
    if (!started.has_value()) {
      if (state->remaining > 0) {
        --state->remaining;
      }
      continue;
    }
    *op_holder = *started;
    if (!state->completed) {
      state->in_flight_ops.insert(*started);
      impl_->active_refresh_ops.insert(*started);
    }
  }

  state->starting = false;
  if (state->remaining == 0) {
    maybe_finish();
    return pike::AsyncOp{.op = outer_op};
  }

  return pike::AsyncOp{
      .op = outer_op,
      .cancel =
          [raw_impl, is_alive, state, loop, outer_op]() {
            if (state->completed || state->cancelled) {
              return;
            }
            state->cancelled = true;
            const auto ops = std::move(state->in_flight_ops);
            state->in_flight_ops.clear();
            if (*is_alive) {
              for (const pike::OpId sub_op : ops) {
                raw_impl->active_refresh_ops.erase(sub_op);
                (void)raw_impl->http.Cancel(sub_op);
              }
            }
            state->completed = true;
            if (state->on_complete) {
              auto cb = std::move(state->on_complete);
              cb(pike::Fail(pike::ErrorCode::kCancelled,
                            "catalog refresh cancelled"));
            }
            if (*is_alive) {
              loop->Complete(outer_op);
            }
          },
  };
}

}  // namespace pike::ai
