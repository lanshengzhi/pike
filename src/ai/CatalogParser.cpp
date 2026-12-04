#include "CatalogParser.hpp"

#include "AdapterCommon.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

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

std::optional<double> ParseJsonDouble(pike::json::View val) noexcept {
  if (const auto d = val.AsDouble(); d.has_value()) {
    if (std::isfinite(*d)) {
      return d;
    }
    return std::nullopt;
  }
  if (const auto s = val.AsString(); s.has_value()) {
    const std::string_view trimmed = TrimAscii(*s);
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
    pike::json::View obj,
    std::initializer_list<std::string_view> keys) noexcept {
  for (std::string_view key : keys) {
    const pike::json::View v = obj.Find(key);
    if (!v) {
      continue;
    }
    if (const auto i = v.AsInt64(); i.has_value()) {
      if (*i > 0) {
        return i;
      }
      continue;
    }
    if (const auto d = ParseJsonDouble(v); d.has_value() && *d > 0.0) {
      return static_cast<std::int64_t>(*d);
    }
  }
  return std::nullopt;
}

std::optional<std::string> FindNonEmptyString(
    pike::json::View obj, std::initializer_list<std::string_view> keys) {
  for (std::string_view key : keys) {
    if (const auto s = obj.GetString(key); s.has_value() && !s->empty()) {
      return std::string{*s};
    }
  }
  return std::nullopt;
}

std::optional<std::vector<InputModality>> ExtractRemoteModalities(
    pike::json::View obj) {
  pike::json::View mod_arr{};
  if (const pike::json::View v = obj.Find("input_modalities"); v.IsArray()) {
    mod_arr = v;
  }
  if (!mod_arr) {
    if (const pike::json::View mobj = obj.Find("modalities"); mobj.IsObject()) {
      if (const pike::json::View in_v = mobj.Find("input"); in_v.IsArray()) {
        mod_arr = in_v;
      }
    }
  }
  if (!mod_arr) {
    if (const pike::json::View aobj = obj.Find("architecture");
        aobj.IsObject()) {
      if (const pike::json::View im_v = aobj.Find("input_modalities");
          im_v.IsArray()) {
        mod_arr = im_v;
      } else if (const auto amod = aobj.GetString("modality");
                 amod.has_value()) {
        const std::string lower_mod = ToLowerAscii(*amod);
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

  if (!mod_arr) {
    return std::nullopt;
  }
  std::vector<InputModality> out;
  for (auto it = mod_arr.ArrayIter(); it.Next();) {
    const auto s = it.Value().AsString();
    if (!s.has_value()) {
      continue;
    }
    if (const auto parsed = ParseInputModality(*s);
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
    pike::json::View obj, ProviderProtocol protocol) {
  pike::json::View explicit_levels{};
  if (const pike::json::View v = obj.Find("reasoning_levels"); v.IsArray()) {
    explicit_levels = v;
  } else if (const pike::json::View sv = obj.Find("supported_reasoning_levels");
             sv.IsArray()) {
    explicit_levels = sv;
  }
  if (explicit_levels) {
    std::vector<ThinkingLevel> levels;
    for (auto it = explicit_levels.ArrayIter(); it.Next();) {
      const auto s = it.Value().AsString();
      if (!s.has_value()) {
        continue;
      }
      const auto parsed = ParseThinkingLevel(TrimAscii(*s));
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

  if (const auto thinking = obj.GetBool("thinking"); thinking.has_value()) {
    return *thinking ? ThinkingLevelsUpTo(ThinkingLevel::kMax)
                     : std::vector<ThinkingLevel>{};
  }
  if (const auto reasoning = obj.GetBool("reasoning"); reasoning.has_value()) {
    const ThinkingLevel cap =
        (protocol == ProviderProtocol::kAnthropicMessages ||
         protocol == ProviderProtocol::kGeminiGenerateContent)
            ? ThinkingLevel::kMax
            : ThinkingLevel::kHigh;
    return *reasoning ? ThinkingLevelsUpTo(cap) : std::vector<ThinkingLevel>{};
  }
  if (const pike::json::View sp = obj.Find("supported_parameters");
      sp.IsArray()) {
    for (auto it = sp.ArrayIter(); it.Next();) {
      const auto s = it.Value().AsString();
      if (!s.has_value()) {
        continue;
      }
      const std::string lower = ToLowerAscii(*s);
      if (lower == "reasoning" || lower == "include_reasoning") {
        return ThinkingLevelsUpTo(ThinkingLevel::kHigh);
      }
    }
    return std::vector<ThinkingLevel>{};
  }
  return std::nullopt;
}

std::optional<ModelPricing> ExtractRemotePricing(pike::json::View obj) {
  const pike::json::View pobj = obj.Find("pricing");
  if (!pobj.IsObject()) {
    return std::nullopt;
  }

  const pike::json::View in_pm_v = pobj.Find("input_per_million");
  const pike::json::View out_pm_v = pobj.Find("output_per_million");
  if (in_pm_v || out_pm_v) {
    const auto in_pm = in_pm_v ? ParseJsonDouble(in_pm_v) : std::nullopt;
    const auto out_pm = out_pm_v ? ParseJsonDouble(out_pm_v) : std::nullopt;
    if (!in_pm.has_value() && !out_pm.has_value()) {
      return std::nullopt;
    }
    if (in_pm.value_or(0.0) < 0.0 || out_pm.value_or(0.0) < 0.0) {
      return std::nullopt;
    }
    ModelPricing pricing{};
    pricing.input_per_million = in_pm.value_or(0.0);
    pricing.output_per_million = out_pm.value_or(0.0);
    if (const pike::json::View cr_v = pobj.Find("cache_read_per_million");
        cr_v) {
      if (const auto val = ParseJsonDouble(cr_v);
          val.has_value() && *val >= 0.0) {
        pricing.cache_read_per_million = *val;
      }
    }
    if (const pike::json::View cw_v = pobj.Find("cache_write_per_million");
        cw_v) {
      if (const auto val = ParseJsonDouble(cw_v);
          val.has_value() && *val >= 0.0) {
        pricing.cache_write_per_million = *val;
      }
    }
    if (const pike::json::View cw1h_v = pobj.Find("cache_write_1h_per_million");
        cw1h_v) {
      if (const auto val = ParseJsonDouble(cw1h_v);
          val.has_value() && *val >= 0.0) {
        pricing.cache_write_1h_per_million = val;
      }
    }
    return pricing;
  }

  // OpenRouter per-token USD rates (`prompt`, `completion`, `input_cache_read`,
  // `input_cache_write`).
  const pike::json::View prompt_v = pobj.Find("prompt");
  const pike::json::View comp_v = pobj.Find("completion");
  if (!prompt_v && !comp_v) {
    return std::nullopt;
  }
  const auto prompt_tok = prompt_v ? ParseJsonDouble(prompt_v) : std::nullopt;
  const auto comp_tok = comp_v ? ParseJsonDouble(comp_v) : std::nullopt;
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
  if (const pike::json::View cr_v = pobj.Find("input_cache_read"); cr_v) {
    if (const auto val = ParseJsonDouble(cr_v);
        val.has_value() && *val >= 0.0) {
      pricing.cache_read_per_million = *val * kMillion;
    }
  }
  if (const pike::json::View cw_v = pobj.Find("input_cache_write"); cw_v) {
    if (const auto val = ParseJsonDouble(cw_v);
        val.has_value() && *val >= 0.0) {
      pricing.cache_write_per_million = *val * kMillion;
    }
  }
  return pricing;
}

}  // namespace

std::string ToLowerAscii(std::string_view s) { return pike::ToLowerAscii(s); }

std::string_view TrimAscii(std::string_view s) noexcept {
  return pike::TrimAscii(s);
}

std::string ResolveModelsEndpointUrl(const ProviderRouteConfig& route) {
  if (!route.protocol.has_value()) {
    return {};
  }
  const std::string effective_base =
      route.base_url.empty()
          ? std::string{DefaultBaseUrlForProtocol(*route.protocol)}
          : route.base_url;
  switch (*route.protocol) {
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

std::optional<std::vector<ParsedCatalogEntry>> ParseRemoteCatalogPayload(
    std::string_view provider_name, ProviderProtocol protocol,
    std::string_view body) {
  const auto parsed = pike::json::ParseDoc(body);
  if (!parsed.has_value()) {
    return std::nullopt;
  }
  const pike::json::View root = parsed->Root();
  pike::json::View arr{};
  if (root.IsArray()) {
    arr = root;
  } else if (root.IsObject()) {
    if (const pike::json::View d = root.Find("data"); d.IsArray()) {
      arr = d;
    } else if (const pike::json::View m = root.Find("models"); m.IsArray()) {
      arr = m;
    }
  }
  if (!arr) {
    return std::nullopt;
  }

  std::vector<ParsedCatalogEntry> entries;
  entries.reserve(arr.Size());
  for (auto arr_it = arr.ArrayIter(); arr_it.Next();) {
    const pike::json::View obj = arr_it.Value();
    if (!obj.IsObject()) {
      continue;
    }

    if (protocol == ProviderProtocol::kGeminiGenerateContent) {
      if (const pike::json::View sm = obj.Find("supportedGenerationMethods");
          sm.IsArray() && sm.Size() > 0) {
        bool supports_generate = false;
        for (auto m_it = sm.ArrayIter(); m_it.Next();) {
          if (const auto s = m_it.Value().AsString();
              s.has_value() && *s == "generateContent") {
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
    if (const pike::json::View tp = obj.Find("top_provider"); tp.IsObject()) {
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
  if (!route.protocol.has_value()) {
    return std::nullopt;
  }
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
  req.record_trace = false;
  req.headers.push_back({"accept", "application/json"});
  if (!if_none_match.empty()) {
    req.headers.push_back({"if-none-match", std::string{if_none_match}});
  }

  switch (*route.protocol) {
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
