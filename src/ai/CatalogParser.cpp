#include "CatalogParser.hpp"

#include "AdapterCommon.hpp"
#include "pike/ai/ModelCatalog.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai::detail {
namespace {

constexpr std::chrono::milliseconds kDefaultCatalogConnectTimeout{1'500};
constexpr std::chrono::milliseconds kDefaultCatalogTotalTimeout{10'000};

std::optional<double> ParseJsonDouble(const glz::generic& val) noexcept {
  if (val.is_number()) {
    const double d = val.get<double>();
    if (std::isfinite(d)) {
      return d;
    }
    return std::nullopt;
  }
  if (val.is_string()) {
    const std::string_view trimmed = TrimAscii(val.get<std::string>());
    if (trimmed.empty()) {
      return std::nullopt;
    }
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

}  // namespace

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

std::string ResolveModelsEndpointUrl(const ProviderRouteConfig& route) {
  const std::string effective_base =
      route.base_url.empty()
          ? std::string{DefaultBaseUrlForProtocol(route.protocol)}
          : route.base_url;
  switch (route.protocol) {
    case ProviderProtocol::kAnthropicMessages:
      return BuildEndpointUrl(effective_base, "https://api.anthropic.com",
                              "/v1", "/models");
    case ProviderProtocol::kOpenAiResponses:
      return BuildEndpointUrl(effective_base, "https://api.openai.com", "/v1",
                              "/models");
    case ProviderProtocol::kGeminiGenerateContent:
      return BuildEndpointUrl(effective_base,
                              "https://generativelanguage.googleapis.com",
                              "/v1beta", "/models");
    case ProviderProtocol::kOpenAiChatCompletions:
      return BuildEndpointUrl(effective_base, "https://openrouter.ai/api/v1",
                              "/v1", "/models");
  }
  return BuildEndpointUrl(effective_base, "https://openrouter.ai/api/v1", "/v1",
                          "/models");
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
            explicit_reasoning.value_or(std::vector<ThinkingLevel>{}),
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
    std::string_view provider_name, const ProviderRouteConfig& route,
    std::string_view if_none_match, std::chrono::milliseconds connect_timeout,
    std::chrono::milliseconds total_timeout) {
  const ProviderAuthResolution auth = ResolveProviderAuth(provider_name, route);
  if (!auth.IsReady()) {
    return std::nullopt;
  }

  const std::chrono::milliseconds eff_total =
      total_timeout.count() > 0 ? total_timeout : kDefaultCatalogTotalTimeout;
  const std::chrono::milliseconds eff_connect =
      connect_timeout.count() > 0
          ? connect_timeout
          : std::min(kDefaultCatalogConnectTimeout, eff_total);

  pike::HttpRequest req;
  req.method = "GET";
  req.url = ResolveModelsEndpointUrl(route);
  req.connect_timeout = eff_connect;
  req.total_timeout = eff_total;
  req.headers.push_back({"accept", "application/json"});
  if (!if_none_match.empty()) {
    req.headers.push_back({"if-none-match", std::string{if_none_match}});
  }

  switch (route.protocol) {
    case ProviderProtocol::kAnthropicMessages:
      if (!auth.api_key.empty()) {
        req.headers.push_back({"x-api-key", auth.api_key});
      }
      req.headers.push_back({"anthropic-version", "2023-06-01"});
      break;
    case ProviderProtocol::kOpenAiResponses:
      if (!auth.api_key.empty()) {
        req.headers.push_back({"authorization", "Bearer " + auth.api_key});
      }
      break;
    case ProviderProtocol::kGeminiGenerateContent:
      if (!auth.api_key.empty()) {
        req.headers.push_back({"x-goog-api-key", auth.api_key});
      }
      break;
    case ProviderProtocol::kOpenAiChatCompletions:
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

}  // namespace pike::ai::detail
