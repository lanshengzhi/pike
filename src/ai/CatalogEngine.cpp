#include "AiInternal.hpp"
#include "GatewayErrors.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::ai::catalog_wire {

constexpr std::uint32_t kCacheSchemaVersion = 1;

struct CachedModelWire {
  std::string id{}, name{}, kind{"chat"};
  std::vector<std::string> input_modalities{}, reasoning_levels{};
  bool has_explicit_modalities{false}, has_explicit_reasoning{false};
  std::int64_t context_window{0}, max_output_tokens{0};
  std::optional<ModelPricing> pricing{};
  std::optional<PromptCacheMetadata> prompt_cache{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::make_tuple(
        Field("id", &CachedModelWire::id),
        Field("name", &CachedModelWire::name),
        Field("kind", &CachedModelWire::kind),
        Field("input_modalities", &CachedModelWire::input_modalities),
        Field("has_explicit_modalities",
              &CachedModelWire::has_explicit_modalities),
        Field("reasoning_levels", &CachedModelWire::reasoning_levels),
        Field("has_explicit_reasoning",
              &CachedModelWire::has_explicit_reasoning),
        Field("context_window", &CachedModelWire::context_window),
        Field("max_output_tokens", &CachedModelWire::max_output_tokens),
        Field("pricing", &CachedModelWire::pricing),
        Field("prompt_cache", &CachedModelWire::prompt_cache));
  }
};

struct CachedProviderWire {
  std::string endpoint_url{}, etag{};
  std::int64_t fetched_at_unix_sec{0};
  std::vector<CachedModelWire> models{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::make_tuple(
        Field("endpoint_url", &CachedProviderWire::endpoint_url),
        Field("fetched_at_unix_sec", &CachedProviderWire::fetched_at_unix_sec),
        Field("etag", &CachedProviderWire::etag),
        Field("models", &CachedProviderWire::models));
  }
};

struct CatalogCacheWire {
  std::uint32_t version{kCacheSchemaVersion};
  std::map<std::string, CachedProviderWire> providers{};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::make_tuple(Field("version", &CatalogCacheWire::version),
                           Field("providers", &CatalogCacheWire::providers));
  }
};

}  // namespace pike::ai::catalog_wire

namespace pike::json {

template <>
struct JsonStruct<pike::ai::ModelPricing> {
  static constexpr auto Fields() noexcept {
    using T = pike::ai::ModelPricing;
    return std::make_tuple(
        Field("input_per_million", &T::input_per_million),
        Field("output_per_million", &T::output_per_million),
        Field("cache_read_per_million", &T::cache_read_per_million),
        Field("cache_write_per_million", &T::cache_write_per_million),
        Field("cache_write_1h_per_million", &T::cache_write_1h_per_million));
  }
};

template <>
struct JsonStruct<pike::ai::PromptCacheMetadata> {
  static constexpr auto Fields() noexcept {
    using T = pike::ai::PromptCacheMetadata;
    return std::make_tuple(Field("short_ttl_seconds", &T::short_ttl_seconds),
                           Field("long_ttl_seconds", &T::long_ttl_seconds));
  }
};

}  // namespace pike::json

namespace pike::ai::detail {
namespace catalog_detail {

constexpr std::size_t kMaxCacheFileBytes = std::size_t{32} * 1024U * 1024U;
constexpr std::size_t kMaxCatalogResponseBytes = std::size_t{8} * 1024U * 1024U;
constexpr std::chrono::milliseconds kDefaultConnectTimeout{1'500};
constexpr std::chrono::milliseconds kDefaultTotalTimeout{10'000};

std::optional<double> ParseJsonDouble(pike::json::View v) noexcept {
  if (const auto d = v.AsDouble()) return std::isfinite(*d) ? d : std::nullopt;
  if (const auto s = v.AsString()) {
    const auto t = pike::TrimAscii(*s);
    double d = 0.0;
    const auto [ptr, ec] = std::from_chars(t.data(), t.data() + t.size(), d);
    if (!t.empty() && ec == std::errc{} && ptr == t.data() + t.size() &&
        std::isfinite(d)) {
      return d;
    }
  }
  return std::nullopt;
}

std::optional<std::int64_t> FindPositiveInt(
    pike::json::View obj, std::span<const std::string_view> keys) noexcept {
  for (std::string_view k : keys) {
    const auto v = obj.Find(k);
    if (!v) continue;
    if (const auto i = v.AsInt64()) {
      if (*i > 0) return i;
      continue;
    }
    if (const auto d = ParseJsonDouble(v); d && *d > 0.0) {
      return static_cast<std::int64_t>(*d);
    }
  }
  return std::nullopt;
}

std::optional<std::string> FindNonEmptyStr(
    pike::json::View obj, std::span<const std::string_view> keys) {
  for (std::string_view k : keys) {
    if (const auto s = obj.GetString(k); s && !s->empty()) {
      return std::string{*s};
    }
  }
  return std::nullopt;
}

std::string ResolveModelsEndpointUrl(const ProviderRouteConfig& route) {
  if (!route.protocol) return {};
  const auto& spec = ProtocolSpecFor(*route.protocol);
  return BuildEndpointUrl(route.base_url, spec.default_base_url,
                          spec.version_prefix, spec.models_path);
}

std::optional<std::vector<InputModality>> ParseEntryModalities(
    pike::json::View obj) {
  pike::json::View mod_arr{};
  if (const auto v = obj.Find("input_modalities"); v.IsArray()) {
    mod_arr = v;
  } else if (const auto mo = obj.Find("modalities"); mo.IsObject()) {
    if (const auto iv = mo.Find("input"); iv.IsArray()) mod_arr = iv;
  } else if (const auto ao = obj.Find("architecture"); ao.IsObject()) {
    if (const auto im = ao.Find("input_modalities"); im.IsArray()) {
      mod_arr = im;
    } else if (const auto amod = ao.GetString("modality")) {
      const std::string lm = pike::ToLowerAscii(*amod);
      const auto arrow = lm.find("->");
      const auto in_part = arrow == std::string::npos
                               ? std::string_view{lm}
                               : std::string_view{lm}.substr(0, arrow);
      std::vector<InputModality> ms{InputModality::kText};
      if (in_part.find("image") != std::string_view::npos) {
        ms.push_back(InputModality::kImage);
      }
      if (in_part.find("document") != std::string_view::npos ||
          in_part.find("file") != std::string_view::npos ||
          in_part.find("pdf") != std::string_view::npos) {
        ms.push_back(InputModality::kDocument);
      }
      return ms;
    }
  }
  if (!mod_arr) return std::nullopt;
  std::vector<InputModality> ms;
  for (auto mit = mod_arr.ArrayIter(); mit.Next();) {
    if (const auto s = mit.Value().AsString()) {
      if (pike::EqualsIgnoreCaseAscii(*s, "file") ||
          pike::EqualsIgnoreCaseAscii(*s, "pdf")) {
        PushUniqueModality(ms, "document");
      } else {
        PushUniqueModality(ms, *s);
      }
    }
  }
  if (ms.empty()) ms.push_back(InputModality::kText);
  return ms;
}

std::optional<std::vector<ThinkingLevel>> ParseEntryReasoning(
    pike::json::View obj, ProviderProtocol protocol) {
  auto rl = obj.Find("reasoning_levels");
  if (!rl.IsArray()) rl = obj.Find("supported_reasoning_levels");
  if (rl.IsArray()) {
    std::vector<ThinkingLevel> lvls;
    for (auto rit = rl.ArrayIter(); rit.Next();) {
      if (const auto s = rit.Value().AsString()) {
        PushUniqueReasoning(lvls, pike::TrimAscii(*s));
      }
    }
    SortReasoningLevels(lvls);
    return lvls;
  }
  if (const auto th = obj.GetBool("thinking")) {
    return *th ? ThinkingLevelsUpTo(ThinkingLevel::kMax)
               : std::vector<ThinkingLevel>{};
  }
  if (const auto rs = obj.GetBool("reasoning")) {
    const auto cap = (protocol == ProviderProtocol::kAnthropicMessages ||
                      protocol == ProviderProtocol::kGeminiGenerateContent)
                         ? ThinkingLevel::kMax
                         : ThinkingLevel::kHigh;
    return *rs ? ThinkingLevelsUpTo(cap) : std::vector<ThinkingLevel>{};
  }
  if (const auto sp = obj.Find("supported_parameters"); sp.IsArray()) {
    for (auto sit = sp.ArrayIter(); sit.Next();) {
      if (const auto s = sit.Value().AsString()) {
        const std::string l = pike::ToLowerAscii(*s);
        if (l == "reasoning" || l == "include_reasoning") {
          return ThinkingLevelsUpTo(ThinkingLevel::kHigh);
        }
      }
    }
    return std::vector<ThinkingLevel>{};
  }
  return std::nullopt;
}

std::optional<ModelPricing> ParseEntryPricing(pike::json::View obj) {
  const auto pobj = obj.Find("pricing");
  if (!pobj.IsObject()) return std::nullopt;
  struct PricingLayout {
    std::string_view in_k, out_k, cr_k, cw_k, cw1h_k;
    double scale;
  };
  constexpr std::array<PricingLayout, 2> kLayouts = {{
      {"input_per_million", "output_per_million", "cache_read_per_million",
       "cache_write_per_million", "cache_write_1h_per_million", 1.0},
      {"prompt", "completion", "input_cache_read", "input_cache_write", "",
       1'000'000.0},
  }};
  auto non_neg = [&](std::string_view k) -> std::optional<double> {
    if (k.empty()) return std::nullopt;
    const auto v = pobj.Find(k);
    if (!v) return std::nullopt;
    const auto d = ParseJsonDouble(v);
    return (d && *d >= 0.0) ? d : std::nullopt;
  };
  for (const auto& ly : kLayouts) {
    const auto iv = pobj.Find(ly.in_k), ov = pobj.Find(ly.out_k);
    if (!iv && !ov) continue;
    // ParseJsonDouble already yields nullopt for a missing key; spelling it
    // without the ternary keeps GCC 14's -Wmaybe-uninitialized quiet.
    const std::optional<double> in_d = ParseJsonDouble(iv);
    const std::optional<double> out_d = ParseJsonDouble(ov);
    if ((!in_d && !out_d) || in_d.value_or(0.0) < 0.0 ||
        out_d.value_or(0.0) < 0.0) {
      return std::nullopt;
    }
    ModelPricing p{
        .input_per_million = in_d.value_or(0.0) * ly.scale,
        .output_per_million = out_d.value_or(0.0) * ly.scale,
    };
    if (const auto cr = non_neg(ly.cr_k))
      p.cache_read_per_million = *cr * ly.scale;
    if (const auto cw = non_neg(ly.cw_k))
      p.cache_write_per_million = *cw * ly.scale;
    if (const auto cw1h = non_neg(ly.cw1h_k)) {
      p.cache_write_1h_per_million = *cw1h * ly.scale;
    }
    return p;
  }
  return std::nullopt;
}

bool GeminiSupportsGenerateContent(pike::json::View obj) {
  const auto sm = obj.Find("supportedGenerationMethods");
  if (!sm.IsArray() || sm.Size() == 0) return true;
  for (auto mit = sm.ArrayIter(); mit.Next();) {
    if (mit.Value().AsString() == "generateContent") return true;
  }
  return false;
}

std::optional<std::vector<ParsedCatalogEntry>> ParseRemoteCatalogPayload(
    std::string_view provider_name, ProviderProtocol protocol,
    pike::json::View root) {
  pike::json::View arr{};
  if (root.IsArray()) {
    arr = root;
  } else if (root.IsObject()) {
    if (const auto d = root.Find("data"); d.IsArray())
      arr = d;
    else if (const auto m = root.Find("models"); m.IsArray())
      arr = m;
  }
  if (!arr) return std::nullopt;

  constexpr std::array<std::string_view, 5> kCtxKeys = {
      "context_length", "context_window", "max_model_len", "input_token_limit",
      "inputTokenLimit"};
  constexpr std::array<std::string_view, 4> kOutKeys = {
      "max_output_tokens", "max_completion_tokens", "output_token_limit",
      "outputTokenLimit"};
  constexpr std::array<std::string_view, 2> kTpCtx = {"context_length",
                                                      "context_window"};
  constexpr std::array<std::string_view, 2> kTpOut = {"max_completion_tokens",
                                                      "max_output_tokens"};
  constexpr std::array<std::string_view, 2> kGemId = {"id", "name"};
  constexpr std::array<std::string_view, 1> kDefId = {"id"};
  constexpr std::array<std::string_view, 2> kGemNm = {"displayName",
                                                      "display_name"};
  constexpr std::array<std::string_view, 3> kDefNm = {"name", "display_name",
                                                      "displayName"};

  const bool is_gemini = protocol == ProviderProtocol::kGeminiGenerateContent;
  std::vector<ParsedCatalogEntry> entries;
  entries.reserve(arr.Size());

  for (auto it = arr.ArrayIter(); it.Next();) {
    const auto obj = it.Value();
    if (!obj.IsObject() || (is_gemini && !GeminiSupportsGenerateContent(obj))) {
      continue;
    }
    std::string id =
        FindNonEmptyStr(obj, is_gemini
                                 ? std::span<const std::string_view>{kGemId}
                                 : std::span<const std::string_view>{kDefId})
            .value_or("");
    if (is_gemini && id.starts_with("models/")) id.erase(0, 7);
    if (id.empty()) continue;

    auto exp_name = FindNonEmptyStr(
        obj, is_gemini ? std::span<const std::string_view>{kGemNm}
                       : std::span<const std::string_view>{kDefNm});
    std::int64_t ctx = FindPositiveInt(obj, kCtxKeys).value_or(0);
    std::int64_t max_out = FindPositiveInt(obj, kOutKeys).value_or(0);
    if (const auto tp = obj.Find("top_provider"); tp.IsObject()) {
      if (ctx <= 0) ctx = FindPositiveInt(tp, kTpCtx).value_or(0);
      if (max_out <= 0) max_out = FindPositiveInt(tp, kTpOut).value_or(0);
    }
    auto exp_mods = ParseEntryModalities(obj);
    auto exp_reason = ParseEntryReasoning(obj, protocol);
    auto pricing = ParseEntryPricing(obj);

    entries.push_back(
        {.info =
             ModelInfo{
                 .id = id,
                 .name = exp_name.value_or(id),
                 .provider = std::string{provider_name},
                 .kind = ModelKind::kChat,
                 .input_modalities = exp_mods.value_or(
                     std::vector<InputModality>{InputModality::kText}),
                 .reasoning_levels =
                     exp_reason.value_or(std::vector<ThinkingLevel>{}),
                 .context_window = ctx,
                 .max_output_tokens = max_out,
                 .pricing = pricing,
             },
         .has_explicit_name = exp_name.has_value(),
         .has_explicit_modalities = exp_mods.has_value(),
         .has_explicit_reasoning = exp_reason.has_value()});
  }
  return entries;
}

std::optional<pike::HttpRequest> BuildCatalogRefreshRequest(
    std::string_view provider_name, const ProviderRouteConfig& route,
    std::string_view if_none_match, std::chrono::milliseconds connect_timeout,
    std::chrono::milliseconds total_timeout) {
  if (!route.protocol) return std::nullopt;
  const auto auth = ResolveProviderAuth(provider_name, route);
  if (!auth.IsReady()) return std::nullopt;
  const auto& spec = ProtocolSpecFor(*route.protocol);
  const auto eff_total =
      total_timeout.count() > 0 ? total_timeout : kDefaultTotalTimeout;
  const auto eff_connect = connect_timeout.count() > 0
                               ? connect_timeout
                               : std::min(kDefaultConnectTimeout, eff_total);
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
  const bool use_oauth_bearer =
      auth.auth_mode == RouteAuthMode::kOAuthBearer ||
      (*route.protocol == ProviderProtocol::kAnthropicMessages &&
       IsAnthropicOAuthToken(auth.api_key));
  if (!auth.api_key.empty()) {
    if (use_oauth_bearer) {
      req.headers.push_back({"authorization", "Bearer " + auth.api_key});
    } else if (auto av = FormatProtocolAuthValue(spec, auth.api_key);
               !av.empty()) {
      req.headers.push_back(
          {std::string{spec.auth_header_name}, std::move(av)});
    }
  }
  if (!spec.default_api_version_header.empty()) {
    req.headers.push_back({std::string{spec.default_api_version_header},
                           std::string{spec.default_api_version_value}});
  }
  if (*route.protocol == ProviderProtocol::kAnthropicMessages &&
      use_oauth_bearer) {
    req.headers.push_back({"anthropic-beta", "oauth-2025-04-20"});
  }
  for (const auto& [k, v] : route.extra_headers) req.headers.push_back({k, v});
  return req;
}

struct FamilyRule {
  std::string_view prefix;
  bool short_boundary;
  std::int64_t context_window, max_output_tokens;
  ThinkingLevel max_reasoning;
  bool supports_image{false};
  bool supports_document{false};
};

constexpr std::array<FamilyRule, 28> kFamilyHeuristics = {{
    {"claude-opus-5", false, 200'000, 64'000, ThinkingLevel::kMax, true, true},
    {"claude-sonnet-5", false, 200'000, 64'000, ThinkingLevel::kMax, true,
     true},
    {"claude-haiku-5", false, 200'000, 64'000, ThinkingLevel::kMax, true, true},
    {"claude-opus-4-0", false, 200'000, 32'000, ThinkingLevel::kMax, true,
     true},
    {"claude-opus-4-1", false, 200'000, 32'000, ThinkingLevel::kMax, true,
     true},
    {"claude-opus-4-2025", false, 200'000, 32'000, ThinkingLevel::kMax, true,
     true},
    {"claude-opus-4", false, 200'000, 64'000, ThinkingLevel::kMax, true, true},
    {"claude-sonnet-4", false, 200'000, 64'000, ThinkingLevel::kMax, true,
     true},
    {"claude-haiku-4", false, 200'000, 64'000, ThinkingLevel::kMax, true, true},
    {"claude-3-7", false, 200'000, 64'000, ThinkingLevel::kMax, true, true},
    {"claude-3.7", false, 200'000, 64'000, ThinkingLevel::kMax, true, true},
    {"claude-3-5", false, 200'000, 8'192, ThinkingLevel::kOff, true, true},
    {"claude-3.5", false, 200'000, 8'192, ThinkingLevel::kOff, true, true},
    {"claude-3-", false, 200'000, 8'192, ThinkingLevel::kOff, true, true},
    {"gpt-5", false, 400'000, 128'000, ThinkingLevel::kHigh, true, true},
    {"o1", true, 200'000, 100'000, ThinkingLevel::kHigh, true, true},
    {"o3", true, 200'000, 100'000, ThinkingLevel::kHigh, true, true},
    {"o4", true, 200'000, 100'000, ThinkingLevel::kHigh, true, true},
    {"gpt-4.1", false, 1'047'576, 32'768, ThinkingLevel::kOff, true, true},
    {"gpt-4o", false, 128'000, 16'384, ThinkingLevel::kOff, true, true},
    {"gemini-4", false, 1'048'576, 65'536, ThinkingLevel::kMax, true, true},
    {"gemini-3", false, 1'048'576, 65'536, ThinkingLevel::kMax, true, true},
    {"gemini-2.5", false, 1'048'576, 65'536, ThinkingLevel::kMax, true, true},
    {"gemini-2.0", false, 1'048'576, 8'192, ThinkingLevel::kOff, true, true},
    {"gemma-4", false, 131'072, 32'768, ThinkingLevel::kHigh, true, false},
    {"gemma4", false, 131'072, 32'768, ThinkingLevel::kHigh, true, false},
    {"deepseek-r1", false, 128'000, 32'768, ThinkingLevel::kHigh, false, false},
    {"qwq", false, 128'000, 32'768, ThinkingLevel::kHigh, false, false},
}};

const FamilyRule* MatchFamilyHeuristic(std::string_view model_id) {
  const std::string lower = pike::ToLowerAscii(pike::TrimAscii(model_id));
  if (lower.empty()) return nullptr;
  std::string_view tail = lower;
  if (const auto slash = tail.rfind('/');
      slash != std::string_view::npos && slash + 1 < tail.size()) {
    tail = tail.substr(slash + 1);
  }
  for (const auto& rule : kFamilyHeuristics) {
    if (!tail.starts_with(rule.prefix)) continue;
    if (!rule.short_boundary || tail.size() == rule.prefix.size()) return &rule;
    const char c = tail[rule.prefix.size()];
    if (c == '-' || c == '.' || c == '_' || c == ':') return &rule;
  }
  return nullptr;
}

ModelInfo ResolveModelFromTiers(std::string_view provider_name,
                                std::string_view fallback_id,
                                const DeclaredModelEntry* decl,
                                const ParsedCatalogEntry* rem,
                                MetadataProvenance rem_prov) {
  const std::string id =
      decl ? decl->id : (rem ? rem->info.id : std::string{fallback_id});
  const FamilyRule* rule = MatchFamilyHeuristic(id);

  ModelInfo out{.id = id, .provider = std::string{provider_name}};
  out.name = (decl && !decl->name.empty())
                 ? decl->name
                 : (rem && rem->has_explicit_name && !rem->info.name.empty()
                        ? rem->info.name
                        : id);
  out.kind = decl ? decl->kind : (rem ? rem->info.kind : ModelKind::kChat);
  if (decl && !decl->input_modalities.empty()) {
    out.input_modalities = decl->input_modalities;
    out.input_modalities_provenance = MetadataProvenance::kDeclared;
  } else if (rem && rem->has_explicit_modalities &&
             !rem->info.input_modalities.empty()) {
    out.input_modalities = rem->info.input_modalities;
    out.input_modalities_provenance = rem_prov;
  } else if (rule != nullptr) {
    out.input_modalities = {InputModality::kText};
    if (rule->supports_image) {
      out.input_modalities.push_back(InputModality::kImage);
    }
    if (rule->supports_document) {
      out.input_modalities.push_back(InputModality::kDocument);
    }
    out.input_modalities_provenance = MetadataProvenance::kHeuristic;
  } else {
    out.input_modalities = {InputModality::kText};
    out.input_modalities_provenance = MetadataProvenance::kUnknown;
  }

  if (decl && decl->context_window > 0) {
    out.context_window = decl->context_window;
    out.context_window_provenance = MetadataProvenance::kDeclared;
  } else if (rem && rem->info.context_window > 0) {
    out.context_window = rem->info.context_window;
    out.context_window_provenance = rem_prov;
  } else if (rule && rule->context_window > 0) {
    out.context_window = rule->context_window;
    out.context_window_provenance = MetadataProvenance::kHeuristic;
  }

  out.max_output_tokens =
      (decl && decl->max_output_tokens > 0)      ? decl->max_output_tokens
      : (rem && rem->info.max_output_tokens > 0) ? rem->info.max_output_tokens
      : (rule && rule->max_output_tokens > 0)    ? rule->max_output_tokens
                                                 : 0;

  if (decl && decl->reasoning_levels) {
    out.reasoning_levels = *decl->reasoning_levels;
    out.reasoning_provenance = MetadataProvenance::kDeclared;
  } else if (rem && rem->has_explicit_reasoning) {
    out.reasoning_levels = rem->info.reasoning_levels;
    out.reasoning_provenance = rem_prov;
  } else if (rule && rule->max_reasoning != ThinkingLevel::kOff) {
    out.reasoning_levels = ThinkingLevelsUpTo(rule->max_reasoning);
    out.reasoning_provenance = MetadataProvenance::kHeuristic;
  }

  // Pricing: declared > remote > unknown (NEVER heuristic).
  if (decl && decl->pricing) {
    out.pricing = decl->pricing;
    out.pricing_provenance = MetadataProvenance::kDeclared;
  } else if (rem && rem->info.pricing) {
    out.pricing = rem->info.pricing;
    out.pricing_provenance = rem_prov;
  }
  out.prompt_cache = (decl && decl->prompt_cache)
                         ? decl->prompt_cache
                         : (rem ? rem->info.prompt_cache : std::nullopt);
  out.provenance =
      decl  ? MetadataProvenance::kDeclared
      : rem ? rem_prov
      : (out.context_window_provenance == MetadataProvenance::kHeuristic ||
         out.reasoning_provenance == MetadataProvenance::kHeuristic ||
         out.input_modalities_provenance == MetadataProvenance::kHeuristic)
          ? MetadataProvenance::kHeuristic
          : MetadataProvenance::kUnknown;
  return out;
}

}  // namespace catalog_detail

CatalogEngine::CatalogEngine(pike::HttpClient& http, Config config)
    : http_(http), config_(std::move(config)) {}

CatalogEngine::~CatalogEngine() {
  lifetime_.Invalidate();
  auto ops = std::move(active_refresh_ops_);
  active_refresh_ops_.clear();
  for (const auto op : ops) (void)http_.Cancel(op);
}

void CatalogEngine::UpdateConfig(Config config) { config_ = std::move(config); }

std::int64_t CatalogEngine::NowUnixSec() const {
  if (config_.clock) return config_.clock();
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

CacheLoadReport CatalogEngine::LoadCache() {
  remote_by_provider_.clear();
  if (config_.cache_path.empty()) return {.missing = true};

  pike::UniqueFd fd{::open(config_.cache_path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    if (errno == ENOENT) return {.missing = true};
    return {.corrupted = true,
            .warning = "Cannot read model catalog cache '" +
                       config_.cache_path + "': " + std::strerror(errno)};
  }
  std::string raw;
  std::array<char, 8192> buf{};
  while (true) {
    const ssize_t n = ::read(fd.Get(), buf.data(), buf.size());
    if (n > 0) {
      if (raw.size() + static_cast<std::size_t>(n) >
          catalog_detail::kMaxCacheFileBytes) {
        return {.corrupted = true,
                .warning = "Model catalog cache '" + config_.cache_path +
                           "' exceeds maximum allowed size; ignoring"};
      }
      raw.append(buf.data(), static_cast<std::size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      return {.corrupted = true,
              .warning = "Cannot read model catalog cache '" +
                         config_.cache_path + "': " + std::strerror(errno)};
    }
  }

  catalog_wire::CatalogCacheWire wire{};
  if (const auto st = pike::json::FromJsonString(
          raw, wire, {.unknown_keys = pike::json::UnknownKeyPolicy::kIgnore});
      !st) {
    return {.corrupted = true,
            .warning = "Ignoring corrupted model catalog cache '" +
                       config_.cache_path + "': " + st.error().message};
  }
  if (wire.version != catalog_wire::kCacheSchemaVersion) {
    return {.corrupted = true,
            .warning = "Ignoring model catalog cache '" + config_.cache_path +
                       "' with unsupported version " +
                       std::to_string(wire.version)};
  }

  for (const auto& [prov_name, pw] : wire.providers) {
    if (prov_name.empty() || pw.endpoint_url.empty()) continue;
    ProviderRemoteState st{.endpoint_url = pw.endpoint_url,
                           .etag = pw.etag,
                           .fetched_at_unix_sec = pw.fetched_at_unix_sec,
                           .provenance = MetadataProvenance::kCached};
    st.entries.reserve(pw.models.size());
    for (const auto& mw : pw.models) {
      if (mw.id.empty()) continue;
      ParsedCatalogEntry e{
          .info =
              ModelInfo{
                  .id = mw.id,
                  .name = mw.name.empty() ? mw.id : mw.name,
                  .provider = prov_name,
                  .kind = ParseModelKind(mw.kind).value_or(ModelKind::kChat),
                  .input_modalities = {InputModality::kText},
                  .context_window =
                      std::max<std::int64_t>(0, mw.context_window),
                  .max_output_tokens =
                      std::max<std::int64_t>(0, mw.max_output_tokens),
                  .pricing = mw.pricing,
                  .prompt_cache = mw.prompt_cache,
              },
          .has_explicit_name = !mw.name.empty() && mw.name != mw.id,
          .has_explicit_modalities =
              mw.has_explicit_modalities || !mw.input_modalities.empty(),
          .has_explicit_reasoning =
              mw.has_explicit_reasoning || !mw.reasoning_levels.empty(),
      };
      if (e.has_explicit_modalities) {
        e.info.input_modalities.clear();
        for (const auto& s : mw.input_modalities) {
          PushUniqueModality(e.info.input_modalities, s);
        }
        if (e.info.input_modalities.empty()) {
          e.info.input_modalities.push_back(InputModality::kText);
        }
      }
      if (e.has_explicit_reasoning) {
        for (const auto& s : mw.reasoning_levels) {
          PushUniqueReasoning(e.info.reasoning_levels, s);
        }
        SortReasoningLevels(e.info.reasoning_levels);
      }
      st.entries.push_back(std::move(e));
    }
    remote_by_provider_.emplace(prov_name, std::move(st));
  }
  return {.loaded = true, .provider_count = remote_by_provider_.size()};
}

pike::Status CatalogEngine::SaveCache() const {
  if (config_.cache_path.empty()) return pike::Ok();
  catalog_wire::CatalogCacheWire wire{};
  for (const auto& [prov_name, st] : remote_by_provider_) {
    catalog_wire::CachedProviderWire pw{
        .endpoint_url = st.endpoint_url,
        .etag = st.etag,
        .fetched_at_unix_sec = st.fetched_at_unix_sec};
    pw.models.reserve(st.entries.size());
    for (const auto& e : st.entries) {
      catalog_wire::CachedModelWire mw{
          .id = e.info.id,
          .name = e.has_explicit_name ? e.info.name : std::string{},
          .kind = std::string{ModelKindName(e.info.kind)},
          .has_explicit_modalities = e.has_explicit_modalities,
          .has_explicit_reasoning = e.has_explicit_reasoning,
          .context_window = e.info.context_window,
          .max_output_tokens = e.info.max_output_tokens,
          .pricing = e.info.pricing,
          .prompt_cache = e.info.prompt_cache,
      };
      if (e.has_explicit_modalities) {
        for (auto m : e.info.input_modalities) {
          mw.input_modalities.emplace_back(InputModalityName(m));
        }
      }
      if (e.has_explicit_reasoning) {
        for (auto l : e.info.reasoning_levels) {
          mw.reasoning_levels.emplace_back(ThinkingLevelName(l));
        }
      }
      pw.models.push_back(std::move(mw));
    }
    wire.providers.emplace(prov_name, std::move(pw));
  }
  std::string json = pike::json::ToPrettyJsonString(wire);
  if (json.empty()) {
    return pike::Fail(pike::ErrorCode::kInternal,
                      "cannot serialize model catalog cache");
  }
  json.push_back('\n');
  return pike::WriteFileAtomically(config_.cache_path, json,
                                   {.mode = 0644,
                                    .create_parent_dirs = true,
                                    .fsync = true,
                                    .label = "model catalog cache"});
}

bool CatalogEngine::ImportProviderRemote(std::string_view provider_name,
                                         const CatalogEngine& source) {
  if (provider_name.empty()) return false;
  const std::string key{provider_name};
  const auto it = source.remote_by_provider_.find(key);
  if (it == source.remote_by_provider_.end()) return false;
  remote_by_provider_[key] = it->second;
  return true;
}

std::vector<std::string> CatalogEngine::AllKnownProviderNames() const {
  std::vector<std::string> names;
  for (const auto& p : ProviderPresets()) names.emplace_back(p.name);
  for (const auto& [name, _] : config_.providers) {
    if (!std::ranges::contains(names, name)) names.push_back(name);
  }
  std::ranges::sort(names);
  return names;
}

std::optional<ProviderRouteConfig> CatalogEngine::EffectiveRoute(
    std::string_view provider_name) const {
  const std::string key{provider_name};
  const auto cfg_it = config_.providers.find(key);
  const ProviderPreset* preset = FindProviderPreset(provider_name);
  if (cfg_it == config_.providers.end() && !preset) return std::nullopt;
  ProviderRouteConfig route{};
  if (cfg_it != config_.providers.end()) {
    route = cfg_it->second;
    if (route.base_url.empty()) {
      route.base_url =
          preset ? std::string{preset->default_base_url}
          : route.protocol
              ? std::string{DefaultBaseUrlForProtocol(*route.protocol)}
              : std::string{};
    }
  } else {
    route.protocol = preset->protocol;
    route.protocol_name = std::string{ProviderProtocolName(preset->protocol)};
    route.base_url = std::string{preset->default_base_url};
    route.prompt_cache_scope = DefaultPromptCacheScope(preset->protocol);
  }
  if (!route.api_key.empty()) {
    // An inline key replaces the login as a whole: its token, its endpoint, and
    // its models.
    route.stored_oauth.reset();
    route.stored_api_key.clear();
    return route;
  }
  if (!route.stored_oauth.has_value()) {
    if (const auto oit = config_.stored_oauth_credentials.find(key);
        oit != config_.stored_oauth_credentials.end() &&
        !oit->second.access_token.empty()) {
      route.stored_oauth = oit->second;
    }
  }
  if (route.stored_api_key.empty()) {
    if (const auto sit = config_.stored_api_keys.find(key);
        sit != config_.stored_api_keys.end() && !sit->second.empty()) {
      route.stored_api_key = sit->second;
    }
  }
  return route;
}

const CatalogEngine::ProviderRemoteState* CatalogEngine::ActiveRemoteFor(
    std::string_view provider_name, const std::string& endpoint) const {
  const auto it = remote_by_provider_.find(std::string{provider_name});
  return (it != remote_by_provider_.end() &&
          it->second.endpoint_url == endpoint)
             ? &it->second
             : nullptr;
}

bool CatalogEngine::IsRemoteStale(const ProviderRemoteState* remote) const {
  if (!remote || config_.cache_ttl.count() <= 0 ||
      remote->fetched_at_unix_sec <= 0) {
    return true;
  }
  const std::int64_t now = NowUnixSec();
  return now < remote->fetched_at_unix_sec ||
         (now - remote->fetched_at_unix_sec) >= config_.cache_ttl.count();
}

bool CatalogEngine::HasProviderCache(std::string_view name) const {
  const auto route = EffectiveRoute(name);
  return route &&
         ActiveRemoteFor(
             name, catalog_detail::ResolveModelsEndpointUrl(*route)) != nullptr;
}

bool CatalogEngine::IsProviderCacheStale(std::string_view name) const {
  const auto route = EffectiveRoute(name);
  return !route || IsRemoteStale(ActiveRemoteFor(
                       name, catalog_detail::ResolveModelsEndpointUrl(*route)));
}

std::string CatalogEngine::EndpointUrlForProvider(std::string_view name) const {
  const auto route = EffectiveRoute(name);
  return route ? catalog_detail::ResolveModelsEndpointUrl(*route)
               : std::string{};
}

std::vector<ModelInfo> CatalogEngine::AssembleProviderModels(
    std::string_view provider_name, const ProviderRouteConfig& route) const {
  const auto* remote = ActiveRemoteFor(
      provider_name, catalog_detail::ResolveModelsEndpointUrl(route));
  static const std::vector<DeclaredModelEntry> kEmpty{};
  const auto dit = config_.declared_models.find(std::string{provider_name});
  const auto& decls =
      dit != config_.declared_models.end() ? dit->second : kEmpty;

  std::vector<bool> used(decls.size(), false);
  std::vector<ModelInfo> out;
  if (remote) {
    out.reserve(remote->entries.size() + decls.size());
    for (const auto& re : remote->entries) {
      const std::string lrid = pike::ToLowerAscii(re.info.id);
      const DeclaredModelEntry* matched = nullptr;
      for (std::size_t i = 0; i < decls.size(); ++i) {
        if (!used[i] && pike::ToLowerAscii(decls[i].id) == lrid) {
          matched = &decls[i];
          used[i] = true;
          break;
        }
      }
      out.push_back(catalog_detail::ResolveModelFromTiers(
          provider_name, {}, matched, &re, remote->provenance));
    }
  }
  for (std::size_t i = 0; i < decls.size(); ++i) {
    if (!used[i] && !decls[i].id.empty()) {
      out.push_back(catalog_detail::ResolveModelFromTiers(
          provider_name, {}, &decls[i], nullptr, MetadataProvenance::kUnknown));
    }
  }
  if (out.empty() && IsOpenAiCodexOAuthRoute(route)) {
    static const std::vector<DeclaredModelEntry> kCodexFallback = [] {
      const std::vector<ThinkingLevel> reasoning = {
          ThinkingLevel::kMinimal, ThinkingLevel::kLow, ThinkingLevel::kMedium,
          ThinkingLevel::kHigh, ThinkingLevel::kXHigh};
      std::vector<DeclaredModelEntry> models;
      for (const auto& [id, name, context_window] : std::initializer_list<
               std::tuple<std::string_view, std::string_view, std::int64_t>>{
               {"gpt-5.6-luna", "GPT-5.6 Luna", 272000},
               {"gpt-5.6-sol", "GPT-5.6 Sol", 272000},
               {"gpt-5.6-terra", "GPT-5.6 Terra", 272000},
               {"gpt-6-astra", "GPT-6 Astra", 272000},
               {"gpt-6-luna", "GPT-6 Luna", 272000},
               {"gpt-6-sol", "GPT-6 Sol", 272000},
               {"gpt-6.1-sol", "GPT-6.1 Sol", 500000},
               {"gpt-6.1-terra", "GPT-6.1 Terra", 500000},
               {"gpt-6.3-astra", "GPT-6.3 Astra", 272000},
               {"gpt-6.2-astra", "GPT-6.2 Astra", 272000},
               {"gpt-6.2-sol", "GPT-6.2 Sol", 500000}}) {
        const bool no_minimal = id == "gpt-6.3-astra";
        models.push_back(
            {.id = std::string{id},
             .name = std::string{name},
             .context_window = context_window,
             .max_output_tokens = 128000,
             .input_modalities = {InputModality::kText, InputModality::kImage},
             .reasoning_levels =
                 no_minimal ? std::vector<ThinkingLevel>{ThinkingLevel::kLow,
                                                         ThinkingLevel::kMedium,
                                                         ThinkingLevel::kHigh,
                                                         ThinkingLevel::kXHigh}
                            : reasoning});
      }
      return models;
    }();
    out.reserve(kCodexFallback.size());
    for (const auto& model : kCodexFallback) {
      out.push_back(catalog_detail::ResolveModelFromTiers(
          provider_name, {}, &model, nullptr, MetadataProvenance::kDeclared));
    }
  }
  return out;
}

std::vector<ModelInfo> CatalogEngine::ReadyModels() const {
  std::vector<ModelInfo> out;
  for (const auto& name : AllKnownProviderNames()) {
    const auto route = EffectiveRoute(name);
    if (!route || !ResolveProviderAuth(name, *route).IsReady()) continue;
    auto ms = AssembleProviderModels(name, *route);
    out.insert(out.end(), std::make_move_iterator(ms.begin()),
               std::make_move_iterator(ms.end()));
  }
  return out;
}
std::vector<ModelInfo> CatalogEngine::ModelsForProvider(
    std::string_view name, bool include_unready) const {
  const auto route = EffectiveRoute(name);
  if (!route ||
      (!include_unready && !ResolveProviderAuth(name, *route).IsReady())) {
    return {};
  }
  return AssembleProviderModels(name, *route);
}

std::optional<ModelInfo> CatalogEngine::ResolveModel(
    std::string_view provider_name, std::string_view model_id) const {
  const auto route = EffectiveRoute(provider_name);
  if (!route || model_id.empty()) return std::nullopt;
  const std::string target = pike::ToLowerAscii(model_id);
  for (const auto& m : AssembleProviderModels(provider_name, *route)) {
    if (pike::ToLowerAscii(m.id) == target) return m;
  }
  return std::nullopt;
}

ModelInfo CatalogEngine::ResolveModelWithHeuristics(
    std::string_view provider_name, std::string_view model_id) const {
  if (auto found = ResolveModel(provider_name, model_id)) return *found;
  return catalog_detail::ResolveModelFromTiers(
      provider_name, model_id, nullptr, nullptr, MetadataProvenance::kUnknown);
}

std::optional<ProviderStatus> CatalogEngine::FindProviderStatus(
    std::string_view provider_name) const {
  const auto route = EffectiveRoute(provider_name);
  if (!route) return std::nullopt;
  const std::string key{provider_name};
  const auto auth = ResolveProviderAuth(provider_name, *route);
  const bool ready = auth.IsReady();
  const std::string ep = catalog_detail::ResolveModelsEndpointUrl(*route);
  const auto* rem = ActiveRemoteFor(provider_name, ep);
  const auto sit = config_.stored_api_keys.find(key);
  return ProviderStatus{
      .name = key,
      .protocol = route->protocol,
      .protocol_name = route->protocol
                           ? std::string{ProviderProtocolName(*route->protocol)}
                           : route->protocol_name,
      .base_url = route->base_url,
      .endpoint_url = ep,
      .is_preset = FindProviderPreset(provider_name) != nullptr,
      .configured = config_.providers.contains(key),
      .ready = ready,
      .has_stored_key =
          !route->stored_api_key.empty() ||
          (route->stored_oauth.has_value() &&
           !route->stored_oauth->access_token.empty()) ||
          (sit != config_.stored_api_keys.end() && !sit->second.empty()) ||
          auth.source == ProviderAuthSource::kStored,
      .auth_source = auth.source,
      .auth_mode = auth.auth_mode,
      .missing_reason = ready ? std::string{} : auth.missing_hint,
      .model_count =
          ready ? AssembleProviderModels(provider_name, *route).size() : 0,
      .has_cache = rem != nullptr,
      .cache_stale = IsRemoteStale(rem),
      .cache_fetched_at_unix_sec = rem ? rem->fetched_at_unix_sec : 0,
  };
}

std::vector<ProviderStatus> CatalogEngine::ProviderStatuses() const {
  std::vector<ProviderStatus> out;
  for (const auto& name : AllKnownProviderNames()) {
    if (auto st = FindProviderStatus(name)) out.push_back(std::move(*st));
  }
  return out;
}

bool CatalogEngine::ApplyRefreshResponse(
    const std::string& prov_name, const ProviderRouteConfig& route,
    const std::string& endpoint_url,
    const pike::Result<pike::HttpResponse>& resp, ProviderRefreshResult& slot) {
  auto fail = [&](std::string msg) {
    slot.outcome = ProviderRefreshOutcome::kFailed;
    slot.error_message = std::move(msg);
    return false;
  };
  if (!resp) return fail("Gateway Model Discovery " + resp.error().message);
  slot.http_status = resp->http_status;
  if (resp->http_status == 304) {
    auto it = remote_by_provider_.find(prov_name);
    if (it == remote_by_provider_.end() ||
        it->second.endpoint_url != endpoint_url) {
      return fail(
          "HTTP 304 Not Modified received without matching cached catalog");
    }
    it->second.fetched_at_unix_sec = NowUnixSec();
    if (const auto etag = pike::FindHttpHeader(resp->headers, "etag");
        etag && !etag->empty()) {
      it->second.etag = std::string{*etag};
    }
    slot.outcome = ProviderRefreshOutcome::kNotModified;
    slot.model_count = AssembleProviderModels(prov_name, route).size();
    return true;
  }
  const auto doc = pike::json::ParseDoc(resp->body);
  const auto root = doc ? doc->Root() : pike::json::View{};
  const auto error = root.Find("error");
  if (resp->http_status < 200 || resp->http_status >= 300 ||
      (error && !error.IsNull())) {
    auto failure = proto_detail::GatewayHttpError(
        proto_detail::GatewayStage::kDiscovery, resp->http_status, root);
    proto_detail::AddGatewayResponseFacts(
        failure, resp->http_status,
        proto_detail::ParseRetryAfterMs(resp->headers));
    return fail(std::move(failure.message));
  }
  if (resp->truncated) {
    return fail("remote /models response exceeded maximum buffer size");
  }
  if (!route.protocol) {
    return fail("invalid provider protocol '" + route.protocol_name +
                "' for provider '" + prov_name + "'");
  }
  auto parsed = catalog_detail::ParseRemoteCatalogPayload(
      prov_name, *route.protocol, root);
  if (!parsed) {
    return fail("Gateway Model Discovery returned an invalid /models response");
  }
  ProviderRemoteState next{
      .endpoint_url = endpoint_url,
      .etag =
          std::string{pike::FindHttpHeader(resp->headers, "etag").value_or("")},
      .fetched_at_unix_sec = NowUnixSec(),
      .provenance = MetadataProvenance::kDiscovered,
      .entries = std::move(*parsed),
  };
  remote_by_provider_[prov_name] = std::move(next);
  slot.outcome = ProviderRefreshOutcome::kUpdated;
  slot.model_count = AssembleProviderModels(prov_name, route).size();
  return true;
}

void CatalogEngine::PlanRefreshTarget(
    const std::string& name, const CatalogRefreshOptions& options,
    std::vector<ProviderRefreshResult>& results,
    std::vector<FetchSpec>& fetches) {
  const auto route = EffectiveRoute(name);
  if (!route) {
    results.push_back({.provider = name,
                       .outcome = ProviderRefreshOutcome::kFailed,
                       .error_message = "Unknown provider '" + name + "'"});
    return;
  }
  const auto auth = ResolveProviderAuth(name, *route);
  if (!auth.IsReady()) {
    results.push_back({.provider = name,
                       .outcome = ProviderRefreshOutcome::kSkippedNotReady,
                       .error_message = auth.missing_hint});
    return;
  }
  if (IsOpenAiCodexOAuthRoute(*route)) {
    results.push_back(
        {.provider = name,
         .outcome = ProviderRefreshOutcome::kSkippedFresh,
         .model_count = AssembleProviderModels(name, *route).size()});
    return;
  }
  const std::string ep = catalog_detail::ResolveModelsEndpointUrl(*route);
  const auto* rem = ActiveRemoteFor(name, ep);
  if (!options.force_refresh && rem && !IsRemoteStale(rem)) {
    results.push_back(
        {.provider = name,
         .outcome = ProviderRefreshOutcome::kSkippedFresh,
         .model_count = AssembleProviderModels(name, *route).size()});
    return;
  }
  auto req = catalog_detail::BuildCatalogRefreshRequest(
      name, *route, rem ? std::string_view{rem->etag} : std::string_view{},
      options.connect_timeout, options.total_timeout);
  if (!req) {
    results.push_back({.provider = name,
                       .outcome = ProviderRefreshOutcome::kSkippedNotReady,
                       .error_message = auth.missing_hint});
    return;
  }
  fetches.push_back({results.size(), name, ep, *route, std::move(*req)});
  results.push_back(
      {.provider = name, .outcome = ProviderRefreshOutcome::kFailed});
}

pike::AsyncOp CatalogEngine::StartRefreshTargets(
    const std::vector<std::string>& targets, RefreshCallback on_complete,
    CatalogRefreshOptions options) {
  std::vector<ProviderRefreshResult> results;
  std::vector<FetchSpec> fetches;
  results.reserve(targets.size());
  for (const auto& name : targets) {
    PlanRefreshTarget(name, options, results, fetches);
  }

  if (fetches.empty()) {
    if (on_complete) {
      on_complete(CatalogRefreshReport{.models = ReadyModels(),
                                       .providers = std::move(results)});
    }
    return {};
  }

  struct State {
    RefreshCallback on_complete{};
    std::vector<ProviderRefreshResult> results{};
    std::unordered_set<pike::OpId> in_flight{};
    std::size_t remaining{0};
    bool save_cache{true}, changed{false}, starting{true}, done{false},
        cancelled{false};
  };
  auto st = std::make_shared<State>(State{.on_complete = std::move(on_complete),
                                          .results = std::move(results),
                                          .remaining = fetches.size(),
                                          .save_cache = options.save_cache});
  const auto self = lifetime_.Weak();
  pike::EventLoop* loop = &http_.Loop();
  const pike::OpId outer_op = loop->CreateOp();

  auto maybe_finish = [self, st, loop, outer_op]() {
    if (st->starting || st->done || st->cancelled || st->remaining != 0) return;
    st->done = true;
    CatalogRefreshReport report{.providers = std::move(st->results)};
    if (auto* owner = self.Get()) {
      if (st->changed && st->save_cache) {
        if (auto s = owner->SaveCache(); !s) {
          report.cache_save_error = s.error().message;
        }
      }
      report.models = owner->ReadyModels();
    }
    if (auto cb = std::move(st->on_complete)) cb(std::move(report));
    loop->Complete(outer_op);
  };

  for (auto& spec : fetches) {
    auto op_holder = std::make_shared<pike::OpId>(0);
    auto started = http_.StartBuffered(
        std::move(spec.request), catalog_detail::kMaxCatalogResponseBytes,
        [self, st, idx = spec.result_index, name = spec.provider_name,
         route = spec.route, ep = spec.endpoint_url, op_holder,
         maybe_finish](pike::Result<pike::HttpResponse> resp) {
          auto* owner = self.Get();
          if (*op_holder != 0) {
            st->in_flight.erase(*op_holder);
            if (owner) owner->active_refresh_ops_.erase(*op_holder);
          }
          if (!owner || st->done || st->cancelled) return;
          if (owner->ApplyRefreshResponse(name, route, ep, resp,
                                          st->results[idx])) {
            st->changed = true;
          }
          if (st->remaining > 0) --st->remaining;
          maybe_finish();
        });
    if (!started) {
      st->results[spec.result_index].outcome = ProviderRefreshOutcome::kFailed;
      st->results[spec.result_index].error_message = started.error().message;
      if (st->remaining > 0) --st->remaining;
      continue;
    }
    *op_holder = *started;
    if (!st->done) {
      st->in_flight.insert(*started);
      active_refresh_ops_.insert(*started);
    }
  }

  st->starting = false;
  if (st->remaining == 0) {
    maybe_finish();
    return {.op = outer_op};
  }
  return {
      .op = outer_op,
      .cancel =
          [self, st, loop, outer_op]() {
            if (st->done || st->cancelled) return;
            st->cancelled = true;
            const auto ops = std::move(st->in_flight);
            st->in_flight.clear();
            if (auto* owner = self.Get()) {
              for (const auto op : ops) {
                owner->active_refresh_ops_.erase(op);
                (void)owner->http_.Cancel(op);
              }
            }
            st->done = true;
            if (auto cb = std::move(st->on_complete)) {
              cb(pike::Fail(pike::ErrorCode::kCancelled,
                            "model catalog refresh cancelled"));
            }
            if (self.Alive()) loop->Complete(outer_op);
          },
  };
}

pike::AsyncOp CatalogEngine::StartRefreshAll(RefreshCallback on_complete,
                                             CatalogRefreshOptions options) {
  std::vector<std::string> targets;
  for (const auto& name : AllKnownProviderNames()) {
    const auto route = EffectiveRoute(name);
    if (route && ResolveProviderAuth(name, *route).IsReady()) {
      targets.push_back(name);
    }
  }
  return StartRefreshTargets(targets, std::move(on_complete), options);
}

pike::AsyncOp CatalogEngine::StartRefreshProvider(
    std::string_view provider_name, RefreshCallback on_complete,
    CatalogRefreshOptions options) {
  return StartRefreshTargets({std::string{provider_name}},
                             std::move(on_complete), options);
}

}  // namespace pike::ai::detail
