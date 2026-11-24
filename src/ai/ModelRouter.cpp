#include "pike/ai/ModelRouter.hpp"

#include "AdapterCommon.hpp"
#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/GeminiAdapter.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
#include "pike/ai/OpenAiResponsesAdapter.hpp"

#include <algorithm>
#include <cctype>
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

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

bool IsLocalLoopbackUrl(std::string_view url) {
  const std::string lower = ToLowerAscii(url);
  return lower.starts_with("http://localhost") ||
         lower.starts_with("http://127.0.0.1") ||
         lower.starts_with("http://[::1]");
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
  auto ensure = [&](const std::string& key, ProviderRouteConfig def) {
    auto it = providers.find(key);
    if (it == providers.end()) {
      providers.emplace(key, std::move(def));
      return;
    }
    if (it->second.base_url.empty()) {
      it->second.base_url = std::move(def.base_url);
    }
    if (it->second.api_key_env.empty()) {
      it->second.api_key_env = std::move(def.api_key_env);
    }
  };

  ensure("anthropic", ProviderRouteConfig{
                          .protocol = WireProtocol::kAnthropicMessages,
                          .base_url = "https://api.anthropic.com",
                          .api_key_env = "ANTHROPIC_API_KEY",
                      });
  ensure("openai", ProviderRouteConfig{
                       .protocol = WireProtocol::kOpenAiResponses,
                       .base_url = "https://api.openai.com",
                       .api_key_env = "OPENAI_API_KEY",
                   });
  ensure("gemini", ProviderRouteConfig{
                       .protocol = WireProtocol::kGeminiGenerateContent,
                       .base_url = "https://generativelanguage.googleapis.com",
                       .api_key_env = "GEMINI_API_KEY",
                   });
  ensure("openrouter", ProviderRouteConfig{
                           .protocol = WireProtocol::kOpenAiChatCompletions,
                           .base_url = "https://openrouter.ai/api/v1",
                           .api_key_env = "OPENROUTER_API_KEY",
                       });
}

struct ResolvedKey {
  std::string key{};
  bool required{true};
  std::string missing_hint{};
};

ResolvedKey ResolveProviderApiKey(std::string_view provider_name,
                                  const ProviderRouteConfig& route) {
  if (!route.api_key.empty()) {
    return ResolvedKey{.key = route.api_key, .required = true};
  }
  if (!route.api_key_env.empty()) {
    const std::string from_cfg = ReadEnvNonEmpty(route.api_key_env.c_str());
    if (!from_cfg.empty()) {
      return ResolvedKey{.key = from_cfg, .required = true};
    }
    if (provider_name == "gemini" && route.api_key_env == "GEMINI_API_KEY") {
      const std::string fallback = ReadEnvNonEmpty("GOOGLE_API_KEY");
      if (!fallback.empty()) {
        return ResolvedKey{.key = fallback, .required = true};
      }
      return ResolvedKey{
          .key = {},
          .required = true,
          .missing_hint =
              "Missing API key for provider 'gemini': set GEMINI_API_KEY or "
              "GOOGLE_API_KEY in the environment",
      };
    }
    return ResolvedKey{
        .key = {},
        .required = true,
        .missing_hint = "Missing API key for provider '" +
                        std::string{provider_name} + "': set " +
                        route.api_key_env + " in the environment",
    };
  }

  // Standard fallback env vars when api_key_env was omitted on custom config.
  if (provider_name == "anthropic") {
    return ResolvedKey{
        .key = ReadEnvNonEmpty("ANTHROPIC_API_KEY"),
        .required = true,
        .missing_hint =
            "Missing API key for provider 'anthropic': set ANTHROPIC_API_KEY",
    };
  }
  if (provider_name == "openai") {
    return ResolvedKey{
        .key = ReadEnvNonEmpty("OPENAI_API_KEY"),
        .required = true,
        .missing_hint =
            "Missing API key for provider 'openai': set OPENAI_API_KEY",
    };
  }
  if (provider_name == "gemini") {
    std::string key = ReadEnvNonEmpty("GEMINI_API_KEY");
    if (key.empty()) {
      key = ReadEnvNonEmpty("GOOGLE_API_KEY");
    }
    return ResolvedKey{
        .key = std::move(key),
        .required = true,
        .missing_hint =
            "Missing API key for provider 'gemini': set GEMINI_API_KEY or "
            "GOOGLE_API_KEY",
    };
  }
  if (provider_name == "openrouter") {
    return ResolvedKey{
        .key = ReadEnvNonEmpty("OPENROUTER_API_KEY"),
        .required = true,
        .missing_hint =
            "Missing API key for provider 'openrouter': set OPENROUTER_API_KEY",
    };
  }

  // Custom OpenAI-compatible local server (e.g. llama.cpp / vLLM on loopback)
  // may run unauthenticated when no api_key_env is configured.
  const bool local_unauth_ok =
      route.protocol == WireProtocol::kOpenAiChatCompletions &&
      IsLocalLoopbackUrl(route.base_url);
  return ResolvedKey{
      .key = {},
      .required = !local_unauth_ok,
      .missing_hint = "Missing API key for provider '" +
                      std::string{provider_name} + "': configure providers." +
                      std::string{provider_name} +
                      ".api_key_env in config.json",
  };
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

}  // namespace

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
    catalog = config.catalog_overrides.empty() ? BuiltinCatalog()
                                               : config.catalog_overrides;
    for (const auto& [prov_name, route_cfg] : config.providers) {
      for (ModelInfo m : route_cfg.extra_models) {
        if (m.provider.empty()) {
          m.provider = prov_name;
        }
        catalog.push_back(std::move(m));
      }
    }
    if (!config.default_provider.empty()) {
      active_provider = config.default_provider;
    }
    if (!config.default_model.empty()) {
      if (const auto r = ResolveRoute(config.default_model); r.has_value()) {
        active_provider = r->provider;
        active_model = r->bare_model;
      }
    }
    if (active_provider.empty()) {
      active_provider = "anthropic";
    }
    if (active_model.empty()) {
      active_model = "claude-sonnet-4-5";
    }
  }

  pike::Result<ResolvedRoute> ResolveRoute(std::string_view spec) const {
    const std::string_view effective =
        spec.empty() ? std::string_view{active_model} : spec;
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

    // 2. Match bare model id against catalog (preferring active_provider when
    // multiple providers expose the same bare id).
    const ModelInfo* first_match = nullptr;
    for (const ModelInfo& m : catalog) {
      if (ToLowerAscii(m.id) == lower_spec) {
        if (ToLowerAscii(m.provider) == ToLowerAscii(active_provider)) {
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
    // active_provider is an aggregator like `openrouter`.
    if (effective.find('/') != std::string_view::npos) {
      if (active_provider == "openrouter" &&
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

    if (!active_provider.empty() &&
        config.providers.contains(active_provider)) {
      return ResolvedRoute{
          .provider = active_provider,
          .bare_model = std::string{effective},
          .model_info = SynthesizePassthroughInfo(active_provider, effective),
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
    const ResolvedKey key = ResolveProviderApiKey(resolved.provider, route);
    if (key.required && key.key.empty()) {
      return pike::Fail(pike::ErrorCode::kAuthError, key.missing_hint);
    }

    const std::optional<ModelPricing> pricing =
        resolved.model_info.has_value() ? resolved.model_info->pricing
                                        : std::nullopt;

    switch (route.protocol) {
      case WireProtocol::kAnthropicMessages:
        return std::make_unique<AnthropicAdapter>(
            http,
            AnthropicAdapter::Config{
                .base_url = route.base_url.empty() ? "https://api.anthropic.com"
                                                   : route.base_url,
                .api_key = key.key,
                .extra_headers = route.extra_headers,
                .pricing = pricing,
            });
      case WireProtocol::kOpenAiResponses:
        return std::make_unique<OpenAiResponsesAdapter>(
            http,
            OpenAiResponsesAdapter::Config{
                .base_url = route.base_url.empty() ? "https://api.openai.com"
                                                   : route.base_url,
                .api_key = key.key,
                .extra_headers = route.extra_headers,
                .pricing = pricing,
            });
      case WireProtocol::kGeminiGenerateContent:
        return std::make_unique<GeminiAdapter>(
            http,
            GeminiAdapter::Config{
                .base_url = route.base_url.empty()
                                ? "https://generativelanguage.googleapis.com"
                                : route.base_url,
                .api_key = key.key,
                .extra_headers = route.extra_headers,
                .pricing = pricing,
            });
      case WireProtocol::kOpenAiChatCompletions:
        return std::make_unique<OpenAiCompatAdapter>(
            http, OpenAiCompatAdapter::Config{
                      .provider_name = resolved.provider,
                      .base_url = route.base_url.empty()
                                      ? "https://openrouter.ai/api/v1"
                                      : route.base_url,
                      .api_key = key.key,
                      .require_api_key = key.required,
                      .extra_headers = route.extra_headers,
                      .pricing = pricing,
                  });
    }
    return pike::Fail(pike::ErrorCode::kInternal, "Unhandled WireProtocol");
  }

  pike::HttpClient& http;
  Config config;
  std::vector<ModelInfo> catalog{};
  std::string active_provider{};
  std::string active_model{};
  std::string session_affinity{};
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
  if (routed.session_id.empty() && !impl_->session_affinity.empty()) {
    routed.session_id = impl_->session_affinity;
  }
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

bool ModelRouter::CancelActive() {
  if (impl_->in_flight.empty()) {
    return false;
  }
  auto copy = std::move(impl_->in_flight);
  impl_->in_flight.clear();
  bool any = false;
  for (auto& [op, sub] : copy) {
    if (sub != nullptr) {
      any = sub->Cancel(op) || any;
    }
  }
  return any;
}

void ModelRouter::SetSessionAffinity(std::string_view session_id) {
  impl_->session_affinity.assign(session_id);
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

}  // namespace pike::ai
