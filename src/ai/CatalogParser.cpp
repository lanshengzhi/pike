#include "CatalogParser.hpp"

#include "AdapterCommon.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai::detail {
namespace {

constexpr std::chrono::milliseconds kDefaultCatalogConnectTimeout{1'500};
constexpr std::chrono::milliseconds kDefaultCatalogTotalTimeout{10'000};

constexpr std::array<std::string_view, 5> kContextKeys = {
    "context_length", "context_window", "max_model_len", "input_token_limit",
    "inputTokenLimit"};
constexpr std::array<std::string_view, 4> kOutputKeys = {
    "max_output_tokens", "max_completion_tokens", "output_token_limit",
    "outputTokenLimit"};
constexpr std::array<std::string_view, 2> kTopProviderContextKeys = {
    "context_length", "context_window"};
constexpr std::array<std::string_view, 2> kTopProviderOutputKeys = {
    "max_completion_tokens", "max_output_tokens"};
constexpr std::array<std::string_view, 2> kGeminiIdKeys = {"id", "name"};
constexpr std::array<std::string_view, 1> kDefaultIdKeys = {"id"};
constexpr std::array<std::string_view, 2> kGeminiNameKeys = {"displayName",
                                                             "display_name"};
constexpr std::array<std::string_view, 3> kDefaultNameKeys = {
    "name", "display_name", "displayName"};

std::optional<double> ParseJsonDouble(pike::json::View val) noexcept {
  if (const auto d = val.AsDouble(); d.has_value()) {
    return std::isfinite(*d) ? d : std::nullopt;
  }
  if (const auto s = val.AsString(); s.has_value()) {
    const std::string_view trimmed = pike::TrimAscii(*s);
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
    pike::json::View obj, std::span<const std::string_view> keys) noexcept {
  for (std::string_view key : keys) {
    const pike::json::View v = obj.Find(key);
    if (!v) continue;
    if (const auto i = v.AsInt64(); i.has_value()) {
      if (*i > 0) return i;
      continue;
    }
    if (const auto d = ParseJsonDouble(v); d.has_value() && *d > 0.0) {
      return static_cast<std::int64_t>(*d);
    }
  }
  return std::nullopt;
}

std::optional<std::string> FindNonEmptyString(
    pike::json::View obj, std::span<const std::string_view> keys) {
  for (std::string_view key : keys) {
    if (const auto s = obj.GetString(key); s.has_value() && !s->empty()) {
      return std::string{*s};
    }
  }
  return std::nullopt;
}

std::optional<double> ParseNonNegativeDouble(pike::json::View obj,
                                             std::string_view key) noexcept {
  const pike::json::View v = obj.Find(key);
  if (!v) return std::nullopt;
  const auto val = ParseJsonDouble(v);
  return (val.has_value() && *val >= 0.0) ? val : std::nullopt;
}

std::optional<std::vector<InputModality>> ExtractRemoteModalities(
    pike::json::View obj) {
  pike::json::View mod_arr{};
  if (const pike::json::View v = obj.Find("input_modalities"); v.IsArray()) {
    mod_arr = v;
  } else if (const pike::json::View mobj = obj.Find("modalities");
             mobj.IsObject()) {
    if (const pike::json::View in_v = mobj.Find("input"); in_v.IsArray()) {
      mod_arr = in_v;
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
        const std::string lower_mod = pike::ToLowerAscii(*amod);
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
    if (!s.has_value()) continue;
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
  pike::json::View explicit_levels = obj.Find("reasoning_levels");
  if (!explicit_levels.IsArray()) {
    explicit_levels = obj.Find("supported_reasoning_levels");
  }
  if (explicit_levels.IsArray()) {
    std::vector<ThinkingLevel> levels;
    for (auto it = explicit_levels.ArrayIter(); it.Next();) {
      const auto s = it.Value().AsString();
      if (!s.has_value()) continue;
      const auto parsed = ParseThinkingLevel(pike::TrimAscii(*s));
      if (!parsed.has_value() || *parsed == ThinkingLevel::kOff) continue;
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
      if (!s.has_value()) continue;
      const std::string lower = pike::ToLowerAscii(*s);
      if (lower == "reasoning" || lower == "include_reasoning") {
        return ThinkingLevelsUpTo(ThinkingLevel::kHigh);
      }
    }
    return std::vector<ThinkingLevel>{};
  }
  return std::nullopt;
}

struct PricingLayout {
  std::string_view input_key;
  std::string_view output_key;
  std::string_view cache_read_key;
  std::string_view cache_write_key;
  std::string_view cache_write_1h_key;
  double scale;
};

constexpr std::array<PricingLayout, 2> kPricingLayouts = {{
    {"input_per_million", "output_per_million", "cache_read_per_million",
     "cache_write_per_million", "cache_write_1h_per_million", 1.0},
    {"prompt", "completion", "input_cache_read", "input_cache_write", "",
     1'000'000.0},
}};

std::optional<ModelPricing> ExtractRemotePricing(pike::json::View obj) {
  const pike::json::View pobj = obj.Find("pricing");
  if (!pobj.IsObject()) {
    return std::nullopt;
  }
  for (const PricingLayout& layout : kPricingLayouts) {
    const pike::json::View in_v = pobj.Find(layout.input_key);
    const pike::json::View out_v = pobj.Find(layout.output_key);
    if (!in_v && !out_v) continue;
    const auto in_val = in_v ? ParseJsonDouble(in_v) : std::nullopt;
    const auto out_val = out_v ? ParseJsonDouble(out_v) : std::nullopt;
    if ((!in_val.has_value() && !out_val.has_value()) ||
        in_val.value_or(0.0) < 0.0 || out_val.value_or(0.0) < 0.0) {
      return std::nullopt;
    }
    ModelPricing pricing{};
    pricing.input_per_million = in_val.value_or(0.0) * layout.scale;
    pricing.output_per_million = out_val.value_or(0.0) * layout.scale;
    if (const auto cr = ParseNonNegativeDouble(pobj, layout.cache_read_key)) {
      pricing.cache_read_per_million = *cr * layout.scale;
    }
    if (const auto cw = ParseNonNegativeDouble(pobj, layout.cache_write_key)) {
      pricing.cache_write_per_million = *cw * layout.scale;
    }
    if (!layout.cache_write_1h_key.empty()) {
      if (const auto cw1h =
              ParseNonNegativeDouble(pobj, layout.cache_write_1h_key)) {
        pricing.cache_write_1h_per_million = *cw1h * layout.scale;
      }
    }
    return pricing;
  }
  return std::nullopt;
}

}  // namespace

std::string ResolveModelsEndpointUrl(const ProviderRouteConfig& route) {
  if (!route.protocol.has_value()) {
    return {};
  }
  const ProtocolSpec& spec = ProtocolSpecFor(*route.protocol);
  return BuildEndpointUrl(route.base_url, spec.default_base_url,
                          spec.version_prefix, spec.models_path);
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

  const bool is_gemini = (protocol == ProviderProtocol::kGeminiGenerateContent);
  std::vector<ParsedCatalogEntry> entries;
  entries.reserve(arr.Size());
  for (auto arr_it = arr.ArrayIter(); arr_it.Next();) {
    const pike::json::View obj = arr_it.Value();
    if (!obj.IsObject()) continue;

    if (is_gemini) {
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
        if (!supports_generate) continue;
      }
    }

    std::string id =
        FindNonEmptyString(
            obj, is_gemini ? std::span<const std::string_view>{kGeminiIdKeys}
                           : std::span<const std::string_view>{kDefaultIdKeys})
            .value_or("");
    if (is_gemini && id.starts_with("models/")) {
      id.erase(0, 7);
    }
    if (id.empty()) continue;

    std::optional<std::string> explicit_name = FindNonEmptyString(
        obj, is_gemini ? std::span<const std::string_view>{kGeminiNameKeys}
                       : std::span<const std::string_view>{kDefaultNameKeys});

    std::int64_t ctx_win = FindPositiveInt(obj, kContextKeys).value_or(0);
    std::int64_t max_out = FindPositiveInt(obj, kOutputKeys).value_or(0);
    if (const pike::json::View tp = obj.Find("top_provider"); tp.IsObject()) {
      if (ctx_win <= 0) {
        ctx_win = FindPositiveInt(tp, kTopProviderContextKeys).value_or(0);
      }
      if (max_out <= 0) {
        max_out = FindPositiveInt(tp, kTopProviderOutputKeys).value_or(0);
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

  const ProtocolSpec& spec = ProtocolSpecFor(*route.protocol);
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
  if (std::string auth_val = FormatProtocolAuthValue(spec, auth.api_key);
      !auth_val.empty()) {
    req.headers.push_back(
        {std::string{spec.auth_header_name}, std::move(auth_val)});
  }
  if (!spec.default_api_version_header.empty()) {
    req.headers.push_back({std::string{spec.default_api_version_header},
                           std::string{spec.default_api_version_value}});
  }
  for (const auto& [hk, hv] : route.extra_headers) {
    req.headers.push_back({hk, hv});
  }
  return req;
}

}  // namespace pike::ai::detail
