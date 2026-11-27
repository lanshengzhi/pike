#include "pike/ai/ModelRouter.hpp"

#include "AdapterCommon.hpp"
#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/GeminiAdapter.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
#include "pike/ai/OpenAiResponsesAdapter.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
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

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string_view TrimAscii(std::string_view s) noexcept {
  const std::size_t first = s.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) {
    return {};
  }
  const std::size_t last = s.find_last_not_of(" \t\r\n");
  return s.substr(first, last - first + 1);
}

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

struct BuiltinProviderSpec {
  std::string_view name;
  ProviderProtocol protocol;
  std::string_view base_url;
  const char* api_key_env;
  const char* fallback_api_key_env;
};

constexpr BuiltinProviderSpec kBuiltinProviders[] = {
    {.name = "anthropic",
     .protocol = ProviderProtocol::kAnthropicMessages,
     .base_url = "https://api.anthropic.com",
     .api_key_env = "ANTHROPIC_API_KEY",
     .fallback_api_key_env = nullptr},
    {.name = "openai",
     .protocol = ProviderProtocol::kOpenAiResponses,
     .base_url = "https://api.openai.com",
     .api_key_env = "OPENAI_API_KEY",
     .fallback_api_key_env = nullptr},
    {.name = "gemini",
     .protocol = ProviderProtocol::kGeminiGenerateContent,
     .base_url = "https://generativelanguage.googleapis.com",
     .api_key_env = "GEMINI_API_KEY",
     .fallback_api_key_env = "GOOGLE_API_KEY"},
    {.name = "openrouter",
     .protocol = ProviderProtocol::kOpenAiChatCompletions,
     .base_url = "https://openrouter.ai/api/v1",
     .api_key_env = "OPENROUTER_API_KEY",
     .fallback_api_key_env = nullptr},
};

const BuiltinProviderSpec* FindBuiltinProvider(std::string_view name) noexcept {
  for (const BuiltinProviderSpec& spec : kBuiltinProviders) {
    if (spec.name == name) {
      return &spec;
    }
  }
  return nullptr;
}

std::string_view DefaultBaseUrlForProtocol(ProviderProtocol protocol) noexcept {
  for (const BuiltinProviderSpec& spec : kBuiltinProviders) {
    if (spec.protocol == protocol) {
      return spec.base_url;
    }
  }
  return "https://openrouter.ai/api/v1";
}

void SeedBuiltinProviderRoutes(
    std::map<std::string, ProviderRouteConfig>& providers) {
  for (const BuiltinProviderSpec& spec : kBuiltinProviders) {
    auto it = providers.find(std::string{spec.name});
    if (it == providers.end()) {
      providers.emplace(std::string{spec.name},
                        ProviderRouteConfig{
                            .protocol = spec.protocol,
                            .base_url = std::string{spec.base_url},
                            .api_key_env = spec.api_key_env,
                        });
      continue;
    }
    if (it->second.base_url.empty()) {
      it->second.base_url = std::string{spec.base_url};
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

constexpr std::size_t kMaxCatalogResponseBytes = std::size_t{8} * 1024U * 1024U;

std::optional<double> ParseJsonDouble(const glz::generic& val) noexcept {
  if (val.is_number()) {
    const double d = val.get<double>();
    if (std::isfinite(d)) {
      return d;
    }
    return std::nullopt;
  }
  if (val.is_string()) {
    const std::string_view sv = val.get<std::string>();
    const std::size_t first = sv.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
      return std::nullopt;
    }
    const std::size_t last = sv.find_last_not_of(" \t\r\n");
    const std::string_view trimmed = sv.substr(first, last - first + 1);
    double d = 0.0;
    const auto [ptr, ec] =
        std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), d);
    if (ec == std::errc{} && ptr == trimmed.data() + trimmed.size() &&
        std::isfinite(d)) {
      return d;
    }
  }
  return std::nullopt;
}

std::optional<std::int64_t> FindPositiveInt(
    const glz::generic::object_t& obj,
    std::initializer_list<std::string_view> keys) noexcept {
  for (std::string_view key : keys) {
    const auto it = obj.find(key);
    if (it == obj.end()) {
      continue;
    }
    if (const auto d = ParseJsonDouble(it->second); d.has_value() && *d > 0.0) {
      return static_cast<std::int64_t>(*d);
    }
  }
  return std::nullopt;
}

std::optional<std::string> FindNonEmptyString(
    const glz::generic::object_t& obj,
    std::initializer_list<std::string_view> keys) {
  for (std::string_view key : keys) {
    const auto it = obj.find(key);
    if (it != obj.end() && it->second.is_string()) {
      const std::string& s = it->second.get<std::string>();
      if (!s.empty()) {
        return s;
      }
    }
  }
  return std::nullopt;
}

struct ParsedCatalogEntry {
  ModelInfo info{};
  bool has_explicit_name{false};
  bool has_explicit_modalities{false};
  bool has_explicit_reasoning{false};
};

std::optional<std::vector<InputModality>> ExtractRemoteModalities(
    const glz::generic::object_t& obj) {
  const glz::generic::array_t* mod_arr = nullptr;
  if (const auto it = obj.find("input_modalities");
      it != obj.end() && it->second.is_array()) {
    mod_arr = &it->second.get_array();
  }
  if (mod_arr == nullptr) {
    if (const auto mit = obj.find("modalities");
        mit != obj.end() && mit->second.is_object()) {
      const auto& mobj = mit->second.get_object();
      if (const auto in_it = mobj.find("input");
          in_it != mobj.end() && in_it->second.is_array()) {
        mod_arr = &in_it->second.get_array();
      }
    }
  }
  if (mod_arr == nullptr) {
    if (const auto ait = obj.find("architecture");
        ait != obj.end() && ait->second.is_object()) {
      const auto& aobj = ait->second.get_object();
      if (const auto imit = aobj.find("input_modalities");
          imit != aobj.end() && imit->second.is_array()) {
        mod_arr = &imit->second.get_array();
      } else if (const auto amod = aobj.find("modality");
                 amod != aobj.end() && amod->second.is_string()) {
        const std::string lower_mod =
            ToLowerAscii(amod->second.get<std::string>());
        const auto arrow = lower_mod.find("->");
        const std::string_view in_part =
            arrow == std::string::npos
                ? std::string_view{lower_mod}
                : std::string_view{lower_mod}.substr(0, arrow);
        std::vector<InputModality> mods{InputModality::kText};
        if (in_part.find("image") != std::string_view::npos) {
          mods.push_back(InputModality::kImage);
        }
        return mods;
      }
    }
  }

  if (mod_arr == nullptr) {
    return std::nullopt;
  }
  std::vector<InputModality> out;
  for (const glz::generic& item : *mod_arr) {
    if (!item.is_string()) {
      continue;
    }
    if (const auto parsed = ParseInputModality(item.get<std::string>());
        parsed.has_value() &&
        std::find(out.begin(), out.end(), *parsed) == out.end()) {
      out.push_back(*parsed);
    }
  }
  if (out.empty()) {
    out.push_back(InputModality::kText);
  }
  return out;
}

std::optional<std::vector<ThinkingLevel>> ExtractRemoteReasoning(
    const glz::generic::object_t& obj, ProviderProtocol protocol) {
  const glz::generic::array_t* explicit_levels = nullptr;
  if (const auto it = obj.find("reasoning_levels");
      it != obj.end() && it->second.is_array()) {
    explicit_levels = &it->second.get_array();
  } else if (const auto sit = obj.find("supported_reasoning_levels");
             sit != obj.end() && sit->second.is_array()) {
    explicit_levels = &sit->second.get_array();
  }
  if (explicit_levels != nullptr) {
    std::vector<ThinkingLevel> levels;
    for (const glz::generic& item : *explicit_levels) {
      if (!item.is_string()) {
        continue;
      }
      const auto parsed =
          ParseThinkingLevel(TrimAscii(item.get<std::string>()));
      if (!parsed.has_value() || *parsed == ThinkingLevel::kOff) {
        continue;
      }
      if (std::find(levels.begin(), levels.end(), *parsed) == levels.end()) {
        levels.push_back(*parsed);
      }
    }
    std::sort(
        levels.begin(), levels.end(), [](ThinkingLevel a, ThinkingLevel b) {
          return static_cast<std::uint8_t>(a) < static_cast<std::uint8_t>(b);
        });
    return levels;
  }

  if (const auto it = obj.find("thinking");
      it != obj.end() && it->second.is_boolean()) {
    return it->second.get<bool>() ? ThinkingLevelsUpTo(ThinkingLevel::kMax)
                                  : std::vector<ThinkingLevel>{};
  }
  if (const auto it = obj.find("reasoning");
      it != obj.end() && it->second.is_boolean()) {
    const ThinkingLevel cap =
        (protocol == ProviderProtocol::kAnthropicMessages ||
         protocol == ProviderProtocol::kGeminiGenerateContent)
            ? ThinkingLevel::kMax
            : ThinkingLevel::kHigh;
    return it->second.get<bool>() ? ThinkingLevelsUpTo(cap)
                                  : std::vector<ThinkingLevel>{};
  }
  if (const auto spit = obj.find("supported_parameters");
      spit != obj.end() && spit->second.is_array()) {
    for (const glz::generic& p : spit->second.get_array()) {
      if (!p.is_string()) {
        continue;
      }
      const std::string lower = ToLowerAscii(p.get<std::string>());
      if (lower == "reasoning" || lower == "include_reasoning") {
        return ThinkingLevelsUpTo(ThinkingLevel::kHigh);
      }
    }
    return std::vector<ThinkingLevel>{};
  }
  return std::nullopt;
}

std::vector<ThinkingLevel> InferFallbackReasoning(std::string_view model_id,
                                                  ProviderProtocol protocol) {
  const std::string lower = ToLowerAscii(model_id);
  if (lower.find("claude-3-7") != std::string::npos ||
      lower.find("claude-sonnet-4") != std::string::npos ||
      lower.find("claude-opus-4") != std::string::npos ||
      lower.find("claude-haiku-4") != std::string::npos ||
      lower.find("gemini-2.5") != std::string::npos ||
      lower.find("gemini-3") != std::string::npos) {
    return ThinkingLevelsUpTo(ThinkingLevel::kMax);
  }
  if (lower.starts_with("gpt-5") || lower.starts_with("o1") ||
      lower.starts_with("o3") || lower.starts_with("o4") ||
      lower.find("/gpt-5") != std::string::npos ||
      lower.find("/o1") != std::string::npos ||
      lower.find("/o3") != std::string::npos ||
      lower.find("/o4") != std::string::npos ||
      lower.find("deepseek-r1") != std::string::npos ||
      lower.find("qwq") != std::string::npos) {
    return ThinkingLevelsUpTo(ThinkingLevel::kHigh);
  }
  if (protocol == ProviderProtocol::kAnthropicMessages ||
      protocol == ProviderProtocol::kOpenAiResponses) {
    return ThinkingLevelsUpTo(ThinkingLevel::kHigh);
  }
  return {};
}

std::optional<ModelPricing> ExtractRemotePricing(
    const glz::generic::object_t& obj) {
  const auto pit = obj.find("pricing");
  if (pit == obj.end() || !pit->second.is_object()) {
    return std::nullopt;
  }
  const auto& pobj = pit->second.get_object();

  const auto in_pm_it = pobj.find("input_per_million");
  const auto out_pm_it = pobj.find("output_per_million");
  if (in_pm_it != pobj.end() || out_pm_it != pobj.end()) {
    const auto in_pm = in_pm_it != pobj.end()
                           ? ParseJsonDouble(in_pm_it->second)
                           : std::nullopt;
    const auto out_pm = out_pm_it != pobj.end()
                            ? ParseJsonDouble(out_pm_it->second)
                            : std::nullopt;
    if (!in_pm.has_value() && !out_pm.has_value()) {
      return std::nullopt;
    }
    if (in_pm.value_or(0.0) < 0.0 || out_pm.value_or(0.0) < 0.0) {
      return std::nullopt;
    }
    ModelPricing pricing{};
    pricing.input_per_million = in_pm.value_or(0.0);
    pricing.output_per_million = out_pm.value_or(0.0);
    if (const auto it = pobj.find("cache_read_per_million"); it != pobj.end()) {
      if (const auto v = ParseJsonDouble(it->second);
          v.has_value() && *v >= 0.0) {
        pricing.cache_read_per_million = *v;
      }
    }
    if (const auto it = pobj.find("cache_write_per_million");
        it != pobj.end()) {
      if (const auto v = ParseJsonDouble(it->second);
          v.has_value() && *v >= 0.0) {
        pricing.cache_write_per_million = *v;
      }
    }
    if (const auto it = pobj.find("cache_write_1h_per_million");
        it != pobj.end()) {
      if (const auto v = ParseJsonDouble(it->second);
          v.has_value() && *v >= 0.0) {
        pricing.cache_write_1h_per_million = v;
      }
    }
    return pricing;
  }

  // OpenRouter per-token USD rates (`prompt`, `completion`, `input_cache_read`,
  // `input_cache_write`).
  const auto prompt_it = pobj.find("prompt");
  const auto comp_it = pobj.find("completion");
  if (prompt_it == pobj.end() && comp_it == pobj.end()) {
    return std::nullopt;
  }
  const auto prompt_tok = prompt_it != pobj.end()
                              ? ParseJsonDouble(prompt_it->second)
                              : std::nullopt;
  const auto comp_tok =
      comp_it != pobj.end() ? ParseJsonDouble(comp_it->second) : std::nullopt;
  if (!prompt_tok.has_value() && !comp_tok.has_value()) {
    return std::nullopt;
  }
  if (prompt_tok.value_or(0.0) < 0.0 || comp_tok.value_or(0.0) < 0.0) {
    return std::nullopt;
  }
  constexpr double kMillion = 1'000'000.0;
  ModelPricing pricing{};
  pricing.input_per_million = prompt_tok.value_or(0.0) * kMillion;
  pricing.output_per_million = comp_tok.value_or(0.0) * kMillion;
  if (const auto it = pobj.find("input_cache_read"); it != pobj.end()) {
    if (const auto v = ParseJsonDouble(it->second);
        v.has_value() && *v >= 0.0) {
      pricing.cache_read_per_million = *v * kMillion;
    }
  }
  if (const auto it = pobj.find("input_cache_write"); it != pobj.end()) {
    if (const auto v = ParseJsonDouble(it->second);
        v.has_value() && *v >= 0.0) {
      pricing.cache_write_per_million = *v * kMillion;
    }
  }
  return pricing;
}

std::optional<std::vector<ParsedCatalogEntry>> ParseRemoteCatalogPayload(
    std::string_view provider_name, ProviderProtocol protocol,
    std::string_view body) {
  glz::generic root{};
  if (glz::read_json(root, body)) {
    return std::nullopt;
  }
  const glz::generic::array_t* arr = nullptr;
  if (root.is_array()) {
    arr = &root.get_array();
  } else if (root.is_object()) {
    const auto& obj = root.get_object();
    if (const auto dit = obj.find("data");
        dit != obj.end() && dit->second.is_array()) {
      arr = &dit->second.get_array();
    } else if (const auto mit = obj.find("models");
               mit != obj.end() && mit->second.is_array()) {
      arr = &mit->second.get_array();
    }
  }
  if (arr == nullptr) {
    return std::nullopt;
  }

  std::vector<ParsedCatalogEntry> entries;
  entries.reserve(arr->size());
  for (const glz::generic& item : *arr) {
    if (!item.is_object()) {
      continue;
    }
    const auto& obj = item.get_object();

    if (protocol == ProviderProtocol::kGeminiGenerateContent) {
      if (const auto sm = obj.find("supportedGenerationMethods");
          sm != obj.end() && sm->second.is_array() &&
          !sm->second.get_array().empty()) {
        bool supports_generate = false;
        for (const glz::generic& m : sm->second.get_array()) {
          if (m.is_string() && m.get<std::string>() == "generateContent") {
            supports_generate = true;
            break;
          }
        }
        if (!supports_generate) {
          continue;
        }
      }
    }

    std::string id = protocol == ProviderProtocol::kGeminiGenerateContent
                         ? FindNonEmptyString(obj, {"id", "name"}).value_or("")
                         : FindNonEmptyString(obj, {"id"}).value_or("");
    if (protocol == ProviderProtocol::kGeminiGenerateContent &&
        id.starts_with("models/")) {
      id.erase(0, 7);
    }
    if (id.empty()) {
      continue;
    }

    std::optional<std::string> explicit_name =
        protocol == ProviderProtocol::kGeminiGenerateContent
            ? FindNonEmptyString(obj, {"displayName", "display_name"})
            : FindNonEmptyString(obj, {"name", "display_name", "displayName"});

    std::int64_t ctx_win =
        FindPositiveInt(obj,
                        {"context_length", "context_window", "max_model_len",
                         "input_token_limit", "inputTokenLimit"})
            .value_or(0);
    std::int64_t max_out =
        FindPositiveInt(obj, {"max_output_tokens", "max_completion_tokens",
                              "output_token_limit", "outputTokenLimit"})
            .value_or(0);
    if (const auto tpit = obj.find("top_provider");
        tpit != obj.end() && tpit->second.is_object()) {
      const auto& tp = tpit->second.get_object();
      if (ctx_win <= 0) {
        ctx_win = FindPositiveInt(tp, {"context_length", "context_window"})
                      .value_or(0);
      }
      if (max_out <= 0) {
        max_out =
            FindPositiveInt(tp, {"max_completion_tokens", "max_output_tokens"})
                .value_or(0);
      }
    }

    auto explicit_mods = ExtractRemoteModalities(obj);
    auto explicit_reasoning = ExtractRemoteReasoning(obj, protocol);

    ModelInfo info{
        .id = id,
        .name = explicit_name.value_or(id),
        .provider = std::string{provider_name},
        .kind = ModelKind::kChat,
        .input_modalities = explicit_mods.value_or(
            std::vector<InputModality>{InputModality::kText}),
        .reasoning_levels =
            explicit_reasoning.value_or(InferFallbackReasoning(id, protocol)),
        .context_window = ctx_win,
        .max_output_tokens = max_out,
        .pricing = ExtractRemotePricing(obj),
    };
    entries.push_back(ParsedCatalogEntry{
        .info = std::move(info),
        .has_explicit_name = explicit_name.has_value(),
        .has_explicit_modalities = explicit_mods.has_value(),
        .has_explicit_reasoning = explicit_reasoning.has_value(),
    });
  }
  return entries;
}

std::optional<pike::HttpRequest> BuildCatalogRefreshRequest(
    std::string_view provider_name, const ProviderRouteConfig& route) {
  const ProviderAuthResolution auth = ResolveProviderAuth(provider_name, route);
  if (!auth.IsReady()) {
    return std::nullopt;
  }

  const std::string effective_base =
      route.base_url.empty()
          ? std::string{DefaultBaseUrlForProtocol(route.protocol)}
          : route.base_url;

  pike::HttpRequest req;
  req.method = "GET";
  req.connect_timeout = std::chrono::milliseconds{1'500};
  req.total_timeout = std::chrono::milliseconds{10'000};
  req.headers.push_back({"accept", "application/json"});

  switch (route.protocol) {
    case ProviderProtocol::kAnthropicMessages:
      req.url = detail::BuildEndpointUrl(
          effective_base, "https://api.anthropic.com", "/v1", "/models");
      if (!auth.api_key.empty()) {
        req.headers.push_back({"x-api-key", auth.api_key});
      }
      req.headers.push_back({"anthropic-version", "2023-06-01"});
      break;
    case ProviderProtocol::kOpenAiResponses:
      req.url = detail::BuildEndpointUrl(
          effective_base, "https://api.openai.com", "/v1", "/models");
      if (!auth.api_key.empty()) {
        req.headers.push_back({"authorization", "Bearer " + auth.api_key});
      }
      break;
    case ProviderProtocol::kGeminiGenerateContent:
      req.url = detail::BuildEndpointUrl(
          effective_base, "https://generativelanguage.googleapis.com",
          "/v1beta", "/models");
      if (!auth.api_key.empty()) {
        req.headers.push_back({"x-goog-api-key", auth.api_key});
      }
      break;
    case ProviderProtocol::kOpenAiChatCompletions:
      req.url = detail::BuildEndpointUrl(
          effective_base, "https://openrouter.ai/api/v1", "/v1", "/models");
      if (!auth.api_key.empty()) {
        req.headers.push_back({"authorization", "Bearer " + auth.api_key});
      }
      break;
  }
  for (const auto& [hk, hv] : route.extra_headers) {
    req.headers.push_back({hk, hv});
  }
  return req;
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
  return FindBuiltinProvider(name) != nullptr;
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

  const BuiltinProviderSpec* builtin = FindBuiltinProvider(provider_name);
  const std::string primary_env =
      !route.api_key_env.empty() ? route.api_key_env
      : (builtin != nullptr && builtin->api_key_env != nullptr)
          ? std::string{builtin->api_key_env}
          : std::string{};
  const bool has_fallback_env = builtin != nullptr &&
                                builtin->fallback_api_key_env != nullptr &&
                                primary_env == builtin->api_key_env;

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
      const std::string fallback =
          ReadEnvNonEmpty(builtin->fallback_api_key_env);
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
      hint += builtin->fallback_api_key_env;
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
                ParseRemoteCatalogPayload(prov_name, proto, resp->body);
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
