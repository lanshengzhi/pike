#include "CatalogEngine.hpp"

#include "CatalogParser.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::ai {

namespace model_catalog_cache_wire {

constexpr std::uint32_t kCacheSchemaVersion = 1;

struct CachedModelWire {
  std::string id{};
  std::string name{};
  std::string kind{"chat"};
  std::vector<std::string> input_modalities{};
  bool has_explicit_modalities{false};
  std::vector<std::string> reasoning_levels{};
  bool has_explicit_reasoning{false};
  std::int64_t context_window{0};
  std::int64_t max_output_tokens{0};
  std::optional<ModelPricing> pricing{};
  std::optional<PromptCacheMetadata> prompt_cache{};
};

struct CachedProviderWire {
  std::string endpoint_url{};
  std::int64_t fetched_at_unix_sec{0};
  std::string etag{};
  std::vector<CachedModelWire> models{};
};

struct CatalogCacheWire {
  std::uint32_t version{kCacheSchemaVersion};
  std::map<std::string, CachedProviderWire> providers{};
};

pike::Status ReadStringField(pike::json::View obj, std::string_view key,
                             std::string& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) return pike::Ok();
  const auto s = v.AsString();
  if (!s.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected string for '" + std::string{key} + "'");
  }
  out = std::string{*s};
  return pike::Ok();
}

pike::Status ReadBoolField(pike::json::View obj, std::string_view key,
                           bool& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) return pike::Ok();
  const auto b = v.AsBool();
  if (!b.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected boolean for '" + std::string{key} + "'");
  }
  out = *b;
  return pike::Ok();
}

pike::Status ReadInt64Field(pike::json::View obj, std::string_view key,
                            std::int64_t& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) return pike::Ok();
  const auto i = v.AsInt64();
  if (!i.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected integer for '" + std::string{key} + "'");
  }
  out = *i;
  return pike::Ok();
}

pike::Status ReadDoubleField(pike::json::View obj, std::string_view key,
                             double& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) return pike::Ok();
  const auto d = v.AsDouble();
  if (!d.has_value()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected number for '" + std::string{key} + "'");
  }
  out = *d;
  return pike::Ok();
}

pike::Status ReadStringArrayField(pike::json::View obj, std::string_view key,
                                  std::vector<std::string>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) return pike::Ok();
  if (!v.IsArray()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected array for '" + std::string{key} + "'");
  }
  out.clear();
  out.reserve(v.Size());
  for (auto it = v.ArrayIter(); it.Next();) {
    const auto s = it.Value().AsString();
    if (!s.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "expected string element in '" + std::string{key} + "'");
    }
    out.emplace_back(*s);
  }
  return pike::Ok();
}

pike::Status ParsePricing(pike::json::View v,
                          std::optional<ModelPricing>& out) {
  if (!v || v.IsNull()) return pike::Ok();
  if (!v.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected object for 'pricing'");
  }
  ModelPricing p{};
  PIKE_TRY(ReadDoubleField(v, "input_per_million", p.input_per_million));
  PIKE_TRY(ReadDoubleField(v, "output_per_million", p.output_per_million));
  PIKE_TRY(
      ReadDoubleField(v, "cache_read_per_million", p.cache_read_per_million));
  PIKE_TRY(
      ReadDoubleField(v, "cache_write_per_million", p.cache_write_per_million));
  if (const pike::json::View cw1h = v.Find("cache_write_1h_per_million");
      cw1h && !cw1h.IsNull()) {
    const auto d = cw1h.AsDouble();
    if (!d.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "expected number for 'cache_write_1h_per_million'");
    }
    p.cache_write_1h_per_million = d;
  }
  out = p;
  return pike::Ok();
}

pike::Status ParsePromptCache(pike::json::View v,
                              std::optional<PromptCacheMetadata>& out) {
  if (!v || v.IsNull()) return pike::Ok();
  if (!v.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected object for 'prompt_cache'");
  }
  PromptCacheMetadata pc{};
  if (const pike::json::View sv = v.Find("short_ttl_seconds");
      sv && !sv.IsNull()) {
    const auto i = sv.AsInt64();
    if (!i.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "expected integer for 'short_ttl_seconds'");
    }
    pc.short_ttl_seconds = i;
  }
  if (const pike::json::View lv = v.Find("long_ttl_seconds");
      lv && !lv.IsNull()) {
    const auto i = lv.AsInt64();
    if (!i.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "expected integer for 'long_ttl_seconds'");
    }
    pc.long_ttl_seconds = i;
  }
  out = pc;
  return pike::Ok();
}

pike::Status ParseCachedModel(pike::json::View v, CachedModelWire& out) {
  if (!v.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected object for cached model entry");
  }
  PIKE_TRY(ReadStringField(v, "id", out.id));
  PIKE_TRY(ReadStringField(v, "name", out.name));
  PIKE_TRY(ReadStringField(v, "kind", out.kind));
  PIKE_TRY(ReadStringArrayField(v, "input_modalities", out.input_modalities));
  PIKE_TRY(
      ReadBoolField(v, "has_explicit_modalities", out.has_explicit_modalities));
  PIKE_TRY(ReadStringArrayField(v, "reasoning_levels", out.reasoning_levels));
  PIKE_TRY(
      ReadBoolField(v, "has_explicit_reasoning", out.has_explicit_reasoning));
  PIKE_TRY(ReadInt64Field(v, "context_window", out.context_window));
  PIKE_TRY(ReadInt64Field(v, "max_output_tokens", out.max_output_tokens));
  PIKE_TRY(ParsePricing(v.Find("pricing"), out.pricing));
  PIKE_TRY(ParsePromptCache(v.Find("prompt_cache"), out.prompt_cache));
  return pike::Ok();
}

pike::Status ParseCatalogCache(pike::json::View root, CatalogCacheWire& out) {
  if (!root.IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "expected JSON object for model catalog cache");
  }
  if (const pike::json::View ver = root.Find("version"); ver) {
    const auto u = ver.AsUint64();
    if (!u.has_value() || *u > std::numeric_limits<std::uint32_t>::max()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "expected unsigned integer for 'version'");
    }
    out.version = static_cast<std::uint32_t>(*u);
  }
  if (const pike::json::View provs = root.Find("providers"); provs) {
    if (!provs.IsObject()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "expected object for 'providers'");
    }
    for (auto pit = provs.ObjectIter(); pit.Next();) {
      const pike::json::View pv = pit.Value();
      if (!pv.IsObject()) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "expected object for provider entry");
      }
      CachedProviderWire pw{};
      PIKE_TRY(ReadStringField(pv, "endpoint_url", pw.endpoint_url));
      PIKE_TRY(
          ReadInt64Field(pv, "fetched_at_unix_sec", pw.fetched_at_unix_sec));
      PIKE_TRY(ReadStringField(pv, "etag", pw.etag));
      if (const pike::json::View mv = pv.Find("models"); mv) {
        if (!mv.IsArray()) {
          return pike::Fail(pike::ErrorCode::kInvalidArgument,
                            "expected array for 'models'");
        }
        pw.models.reserve(mv.Size());
        for (auto mit = mv.ArrayIter(); mit.Next();) {
          CachedModelWire mw{};
          PIKE_TRY(ParseCachedModel(mit.Value(), mw));
          pw.models.push_back(std::move(mw));
        }
      }
      out.providers.emplace(std::string{pit.Key()}, std::move(pw));
    }
  }
  return pike::Ok();
}

std::string WriteCatalogCachePretty(const CatalogCacheWire& wire) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("version", wire.version);
  w.BeginObject("providers");
  for (const auto& [prov_name, pw] : wire.providers) {
    w.BeginObject(prov_name);
    w.Field("endpoint_url", pw.endpoint_url);
    w.Field("fetched_at_unix_sec", pw.fetched_at_unix_sec);
    w.Field("etag", pw.etag);
    w.BeginArray("models");
    for (const CachedModelWire& mw : pw.models) {
      w.BeginObject();
      w.Field("id", mw.id);
      w.Field("name", mw.name);
      w.Field("kind", mw.kind);
      w.StrArrayField("input_modalities", mw.input_modalities);
      w.Field("has_explicit_modalities", mw.has_explicit_modalities);
      w.StrArrayField("reasoning_levels", mw.reasoning_levels);
      w.Field("has_explicit_reasoning", mw.has_explicit_reasoning);
      w.Field("context_window", mw.context_window);
      w.Field("max_output_tokens", mw.max_output_tokens);
      if (mw.pricing.has_value()) {
        w.BeginObject("pricing");
        w.Field("input_per_million", mw.pricing->input_per_million);
        w.Field("output_per_million", mw.pricing->output_per_million);
        w.Field("cache_read_per_million", mw.pricing->cache_read_per_million);
        w.Field("cache_write_per_million", mw.pricing->cache_write_per_million);
        w.OptField("cache_write_1h_per_million",
                   mw.pricing->cache_write_1h_per_million);
        w.EndObject();
      }
      if (mw.prompt_cache.has_value()) {
        w.BeginObject("prompt_cache");
        w.OptField("short_ttl_seconds", mw.prompt_cache->short_ttl_seconds);
        w.OptField("long_ttl_seconds", mw.prompt_cache->long_ttl_seconds);
        w.EndObject();
      }
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
  }
  w.EndObject();
  w.EndObject();
  return w.FinishPretty();
}

}  // namespace model_catalog_cache_wire

namespace {

constexpr std::size_t kMaxCacheFileBytes = std::size_t{32} * 1024U * 1024U;

pike::Status WriteFileAtomically(const std::string& path,
                                 std::string_view bytes) {
  return pike::WriteFileAtomically(path, bytes,
                                   {.mode = 0644,
                                    .create_parent_dirs = true,
                                    .fsync = true,
                                    .label = "model catalog cache"});
}

std::int64_t SystemNowUnixSec() noexcept {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool MatchesShortFamilyPrefix(std::string_view id,
                              std::string_view prefix) noexcept {
  if (!id.starts_with(prefix)) {
    return false;
  }
  if (id.size() == prefix.size()) {
    return true;
  }
  const char next = id[prefix.size()];
  return next == '-' || next == '.' || next == '_' || next == ':';
}

// Lightweight model-family heuristics for well-known context/output/reasoning
// ceilings when absent from declaration and discovery. Structurally omits
// pricing so heuristics can never fabricate spend (ADR-0008).
struct FamilyHeuristics {
  std::int64_t context_window{0};
  std::int64_t max_output_tokens{0};
  std::optional<std::vector<ThinkingLevel>> reasoning_levels{};
};

FamilyHeuristics InferFamilyHeuristics(std::string_view model_id) {
  const std::string lower_full =
      detail::ToLowerAscii(detail::TrimAscii(model_id));
  if (lower_full.empty()) {
    return {};
  }
  std::string_view tail = lower_full;
  if (const std::size_t slash = tail.rfind('/');
      slash != std::string_view::npos && slash + 1 < tail.size()) {
    tail = tail.substr(slash + 1);
  }

  if (tail.starts_with("claude-opus-4") ||
      tail.starts_with("claude-sonnet-4") ||
      tail.starts_with("claude-haiku-4") || tail.starts_with("claude-3-7") ||
      tail.starts_with("claude-3.7")) {
    return FamilyHeuristics{
        .context_window = 200'000,
        .max_output_tokens = 64'000,
        .reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kMax),
    };
  }
  if (tail.starts_with("claude-3-5") || tail.starts_with("claude-3.5") ||
      tail.starts_with("claude-3-")) {
    return FamilyHeuristics{
        .context_window = 200'000,
        .max_output_tokens = 8'192,
        .reasoning_levels = std::nullopt,
    };
  }
  if (tail.starts_with("gpt-5")) {
    return FamilyHeuristics{
        .context_window = 400'000,
        .max_output_tokens = 128'000,
        .reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kHigh),
    };
  }
  if (MatchesShortFamilyPrefix(tail, "o1") ||
      MatchesShortFamilyPrefix(tail, "o3") ||
      MatchesShortFamilyPrefix(tail, "o4")) {
    return FamilyHeuristics{
        .context_window = 200'000,
        .max_output_tokens = 100'000,
        .reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kHigh),
    };
  }
  if (tail.starts_with("gpt-4.1")) {
    return FamilyHeuristics{
        .context_window = 1'047'576,
        .max_output_tokens = 32'768,
        .reasoning_levels = std::nullopt,
    };
  }
  if (tail.starts_with("gpt-4o")) {
    return FamilyHeuristics{
        .context_window = 128'000,
        .max_output_tokens = 16'384,
        .reasoning_levels = std::nullopt,
    };
  }
  if (tail.starts_with("gemini-2.5") || tail.starts_with("gemini-3")) {
    return FamilyHeuristics{
        .context_window = 1'048'576,
        .max_output_tokens = 65'536,
        .reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kMax),
    };
  }
  if (tail.starts_with("gemini-2.0")) {
    return FamilyHeuristics{
        .context_window = 1'048'576,
        .max_output_tokens = 8'192,
        .reasoning_levels = std::nullopt,
    };
  }
  if (tail.starts_with("deepseek-r1") || tail.starts_with("qwq")) {
    return FamilyHeuristics{
        .context_window = 128'000,
        .max_output_tokens = 32'768,
        .reasoning_levels = ThinkingLevelsUpTo(ThinkingLevel::kHigh),
    };
  }
  return {};
}

model_catalog_cache_wire::CachedModelWire ToCachedModelWire(
    const detail::ParsedCatalogEntry& entry) {
  using namespace model_catalog_cache_wire;
  CachedModelWire w{};
  w.id = entry.info.id;
  w.name = entry.has_explicit_name ? entry.info.name : std::string{};
  w.kind = std::string{ModelKindName(entry.info.kind)};
  w.has_explicit_modalities = entry.has_explicit_modalities;
  if (entry.has_explicit_modalities) {
    w.input_modalities.reserve(entry.info.input_modalities.size());
    for (const InputModality mod : entry.info.input_modalities) {
      w.input_modalities.emplace_back(InputModalityName(mod));
    }
  }
  w.has_explicit_reasoning = entry.has_explicit_reasoning;
  if (entry.has_explicit_reasoning) {
    w.reasoning_levels.reserve(entry.info.reasoning_levels.size());
    for (const ThinkingLevel lvl : entry.info.reasoning_levels) {
      w.reasoning_levels.emplace_back(ThinkingLevelName(lvl));
    }
  }
  w.context_window = entry.info.context_window;
  w.max_output_tokens = entry.info.max_output_tokens;
  w.pricing = entry.info.pricing;
  w.prompt_cache = entry.info.prompt_cache;
  return w;
}

std::optional<detail::ParsedCatalogEntry> FromCachedModelWire(
    std::string_view provider_name,
    const model_catalog_cache_wire::CachedModelWire& w) {
  if (w.id.empty()) {
    return std::nullopt;
  }
  detail::ParsedCatalogEntry entry{};
  entry.info.id = w.id;
  entry.has_explicit_name = !w.name.empty() && w.name != w.id;
  entry.info.name = w.name.empty() ? w.id : w.name;
  entry.info.provider = std::string{provider_name};
  entry.info.kind = ParseModelKind(w.kind).value_or(ModelKind::kChat);

  entry.has_explicit_modalities =
      w.has_explicit_modalities || !w.input_modalities.empty();
  if (entry.has_explicit_modalities) {
    entry.info.input_modalities.clear();
    for (const std::string& raw : w.input_modalities) {
      if (const auto parsed = ParseInputModality(raw);
          parsed.has_value() &&
          std::find(entry.info.input_modalities.begin(),
                    entry.info.input_modalities.end(),
                    *parsed) == entry.info.input_modalities.end()) {
        entry.info.input_modalities.push_back(*parsed);
      }
    }
    if (entry.info.input_modalities.empty()) {
      entry.info.input_modalities.push_back(InputModality::kText);
    }
  } else {
    entry.info.input_modalities = {InputModality::kText};
  }

  entry.has_explicit_reasoning =
      w.has_explicit_reasoning || !w.reasoning_levels.empty();
  if (entry.has_explicit_reasoning) {
    entry.info.reasoning_levels.clear();
    for (const std::string& raw : w.reasoning_levels) {
      if (const auto parsed = ParseThinkingLevel(raw);
          parsed.has_value() && *parsed != ThinkingLevel::kOff &&
          std::find(entry.info.reasoning_levels.begin(),
                    entry.info.reasoning_levels.end(),
                    *parsed) == entry.info.reasoning_levels.end()) {
        entry.info.reasoning_levels.push_back(*parsed);
      }
    }
    std::sort(
        entry.info.reasoning_levels.begin(), entry.info.reasoning_levels.end(),
        [](ThinkingLevel a, ThinkingLevel b) {
          return static_cast<std::uint8_t>(a) < static_cast<std::uint8_t>(b);
        });
  }

  entry.info.context_window = w.context_window > 0 ? w.context_window : 0;
  entry.info.max_output_tokens =
      w.max_output_tokens > 0 ? w.max_output_tokens : 0;
  entry.info.pricing = w.pricing;
  entry.info.prompt_cache = w.prompt_cache;
  return entry;
}

ModelInfo ResolveModelFromTiers(std::string_view provider_name,
                                const DeclaredModelEntry* declared,
                                const detail::ParsedCatalogEntry* remote,
                                MetadataProvenance remote_provenance) {
  const std::string id =
      declared != nullptr
          ? declared->id
          : (remote != nullptr ? remote->info.id : std::string{});
  const FamilyHeuristics heuristics = InferFamilyHeuristics(id);

  ModelInfo out{};
  out.id = id;
  out.provider = std::string{provider_name};

  // Name: declared > remote explicit > id.
  if (declared != nullptr && !declared->name.empty()) {
    out.name = declared->name;
  } else if (remote != nullptr && remote->has_explicit_name &&
             !remote->info.name.empty()) {
    out.name = remote->info.name;
  } else {
    out.name = id;
  }

  // Kind: declared > remote > chat.
  if (declared != nullptr) {
    out.kind = declared->kind;
  } else if (remote != nullptr) {
    out.kind = remote->info.kind;
  } else {
    out.kind = ModelKind::kChat;
  }

  // Input modalities: declared > remote explicit > text default.
  if (declared != nullptr && !declared->input_modalities.empty()) {
    out.input_modalities = declared->input_modalities;
  } else if (remote != nullptr && remote->has_explicit_modalities &&
             !remote->info.input_modalities.empty()) {
    out.input_modalities = remote->info.input_modalities;
  } else {
    out.input_modalities = {InputModality::kText};
  }

  // Context window: declared > remote > heuristic > unknown (0).
  if (declared != nullptr && declared->context_window > 0) {
    out.context_window = declared->context_window;
    out.context_window_provenance = MetadataProvenance::kDeclared;
  } else if (remote != nullptr && remote->info.context_window > 0) {
    out.context_window = remote->info.context_window;
    out.context_window_provenance = remote_provenance;
  } else if (heuristics.context_window > 0) {
    out.context_window = heuristics.context_window;
    out.context_window_provenance = MetadataProvenance::kHeuristic;
  } else {
    out.context_window = 0;
    out.context_window_provenance = MetadataProvenance::kUnknown;
  }

  // Max output tokens: declared > remote > heuristic > unknown (0).
  if (declared != nullptr && declared->max_output_tokens > 0) {
    out.max_output_tokens = declared->max_output_tokens;
  } else if (remote != nullptr && remote->info.max_output_tokens > 0) {
    out.max_output_tokens = remote->info.max_output_tokens;
  } else if (heuristics.max_output_tokens > 0) {
    out.max_output_tokens = heuristics.max_output_tokens;
  } else {
    out.max_output_tokens = 0;
  }

  // Reasoning levels: declared (even if empty) > remote explicit (even if
  // empty) > heuristic > unknown (empty).
  if (declared != nullptr && declared->reasoning_levels.has_value()) {
    out.reasoning_levels = *declared->reasoning_levels;
    out.reasoning_provenance = MetadataProvenance::kDeclared;
  } else if (remote != nullptr && remote->has_explicit_reasoning) {
    out.reasoning_levels = remote->info.reasoning_levels;
    out.reasoning_provenance = remote_provenance;
  } else if (heuristics.reasoning_levels.has_value()) {
    out.reasoning_levels = *heuristics.reasoning_levels;
    out.reasoning_provenance = MetadataProvenance::kHeuristic;
  } else {
    out.reasoning_levels.clear();
    out.reasoning_provenance = MetadataProvenance::kUnknown;
  }

  // Pricing: declared > remote > unknown (std::nullopt). NEVER heuristic.
  if (declared != nullptr && declared->pricing.has_value()) {
    out.pricing = declared->pricing;
    out.pricing_provenance = MetadataProvenance::kDeclared;
  } else if (remote != nullptr && remote->info.pricing.has_value()) {
    out.pricing = remote->info.pricing;
    out.pricing_provenance = remote_provenance;
  } else {
    out.pricing = std::nullopt;
    out.pricing_provenance = MetadataProvenance::kUnknown;
  }

  // Prompt cache metadata: declared > remote > unknown.
  if (declared != nullptr && declared->prompt_cache.has_value()) {
    out.prompt_cache = declared->prompt_cache;
  } else if (remote != nullptr && remote->info.prompt_cache.has_value()) {
    out.prompt_cache = remote->info.prompt_cache;
  } else {
    out.prompt_cache = std::nullopt;
  }

  // Overall entry provenance.
  if (declared != nullptr) {
    out.provenance = MetadataProvenance::kDeclared;
  } else if (remote != nullptr) {
    out.provenance = remote_provenance;
  } else if (out.context_window_provenance == MetadataProvenance::kHeuristic ||
             out.reasoning_provenance == MetadataProvenance::kHeuristic) {
    out.provenance = MetadataProvenance::kHeuristic;
  } else {
    out.provenance = MetadataProvenance::kUnknown;
  }

  return out;
}

}  // namespace

namespace detail {

struct CatalogEngine::Impl {
  struct ProviderRemoteState {
    std::string endpoint_url{};
    std::int64_t fetched_at_unix_sec{0};
    std::string etag{};
    MetadataProvenance provenance{MetadataProvenance::kCached};
    std::vector<detail::ParsedCatalogEntry> entries{};
  };

  explicit Impl(pike::HttpClient& http_ref, Config cfg)
      : http(http_ref), config(std::move(cfg)) {}

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    lifetime.Invalidate();
    auto ops = std::move(active_refresh_ops);
    active_refresh_ops.clear();
    for (const pike::OpId op : ops) {
      (void)http.Cancel(op);
    }
  }

  [[nodiscard]] std::int64_t NowUnixSec() const {
    return config.clock ? config.clock() : SystemNowUnixSec();
  }

  [[nodiscard]] pike::Status SaveCacheToDisk() const {
    if (config.cache_path.empty()) {
      return pike::Ok();
    }

    model_catalog_cache_wire::CatalogCacheWire wire{};
    wire.version = model_catalog_cache_wire::kCacheSchemaVersion;
    for (const auto& [prov_name, state] : remote_by_provider) {
      model_catalog_cache_wire::CachedProviderWire pw{};
      pw.endpoint_url = state.endpoint_url;
      pw.fetched_at_unix_sec = state.fetched_at_unix_sec;
      pw.etag = state.etag;
      pw.models.reserve(state.entries.size());
      for (const detail::ParsedCatalogEntry& entry : state.entries) {
        pw.models.push_back(ToCachedModelWire(entry));
      }
      wire.providers.emplace(prov_name, std::move(pw));
    }

    std::string json = model_catalog_cache_wire::WriteCatalogCachePretty(wire);
    if (json.empty()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "cannot serialize model catalog cache");
    }
    json.push_back('\n');
    return WriteFileAtomically(config.cache_path, json);
  }

  [[nodiscard]] std::vector<ModelInfo> CollectReadyModels() const {
    std::vector<ModelInfo> out;
    for (const std::string& name : AllKnownProviderNames()) {
      const auto route = BuildEffectiveRoute(name);
      if (!route.has_value()) {
        continue;
      }
      if (!ResolveProviderAuth(name, *route).IsReady()) {
        continue;
      }
      auto models = AssembleProviderModels(name, *route);
      out.insert(out.end(), std::make_move_iterator(models.begin()),
                 std::make_move_iterator(models.end()));
    }
    return out;
  }

  std::optional<ProviderRouteConfig> BuildEffectiveRoute(
      std::string_view provider_name) const {
    const std::string key{provider_name};
    const auto cfg_it = config.providers.find(key);
    const ProviderPreset* preset = FindProviderPreset(provider_name);
    if (cfg_it == config.providers.end() && preset == nullptr) {
      return std::nullopt;
    }

    ProviderRouteConfig route{};
    if (cfg_it != config.providers.end()) {
      route = cfg_it->second;
      if (route.base_url.empty()) {
        if (preset != nullptr) {
          route.base_url = std::string{preset->default_base_url};
        } else if (route.protocol.has_value()) {
          route.base_url =
              std::string{DefaultBaseUrlForProtocol(*route.protocol)};
        }
      }
    } else {
      route.protocol = preset->protocol;
      route.protocol_name = std::string{ProviderProtocolName(preset->protocol)};
      route.base_url = std::string{preset->default_base_url};
    }

    if (route.stored_api_key.empty()) {
      if (const auto sit = config.stored_api_keys.find(key);
          sit != config.stored_api_keys.end() && !sit->second.empty()) {
        route.stored_api_key = sit->second;
      }
    }
    return route;
  }

  std::vector<std::string> AllKnownProviderNames() const {
    const auto presets = ProviderPresets();
    std::vector<std::string> names;
    names.reserve(presets.size() + config.providers.size());
    for (const ProviderPreset& preset : presets) {
      names.emplace_back(preset.name);
    }
    for (const auto& [name, _] : config.providers) {
      if (std::find(names.begin(), names.end(), name) == names.end()) {
        names.push_back(name);
      }
    }
    std::sort(names.begin(), names.end());
    return names;
  }

  std::vector<DeclaredModelEntry> DeclaredEntriesFor(
      std::string_view provider_name) const {
    const auto it = config.declared_models.find(std::string{provider_name});
    if (it == config.declared_models.end()) {
      return {};
    }
    return it->second;
  }

  const ProviderRemoteState* ActiveRemoteFor(
      std::string_view provider_name,
      const std::string& current_endpoint) const {
    const auto it = remote_by_provider.find(std::string{provider_name});
    if (it == remote_by_provider.end()) {
      return nullptr;
    }
    if (it->second.endpoint_url != current_endpoint) {
      return nullptr;
    }
    return &it->second;
  }

  bool IsRemoteStale(const ProviderRemoteState* remote) const {
    if (remote == nullptr) {
      return true;
    }
    if (config.cache_ttl.count() <= 0 || remote->fetched_at_unix_sec <= 0) {
      return true;
    }
    const std::int64_t now = NowUnixSec();
    if (now < remote->fetched_at_unix_sec) {
      return true;
    }
    return (now - remote->fetched_at_unix_sec) >= config.cache_ttl.count();
  }

  std::vector<ModelInfo> AssembleProviderModels(
      std::string_view provider_name, const ProviderRouteConfig& route) const {
    const std::string endpoint_url = detail::ResolveModelsEndpointUrl(route);
    const ProviderRemoteState* remote_state =
        ActiveRemoteFor(provider_name, endpoint_url);
    const std::vector<DeclaredModelEntry> declared =
        DeclaredEntriesFor(provider_name);

    std::vector<bool> declared_used(declared.size(), false);
    std::vector<ModelInfo> resolved;

    if (remote_state != nullptr) {
      resolved.reserve(remote_state->entries.size() + declared.size());
      for (const detail::ParsedCatalogEntry& remote_entry :
           remote_state->entries) {
        const std::string lower_remote_id =
            detail::ToLowerAscii(remote_entry.info.id);
        const DeclaredModelEntry* matched_decl = nullptr;
        for (std::size_t i = 0; i < declared.size(); ++i) {
          if (!declared_used[i] &&
              detail::ToLowerAscii(declared[i].id) == lower_remote_id) {
            matched_decl = &declared[i];
            declared_used[i] = true;
            break;
          }
        }
        resolved.push_back(ResolveModelFromTiers(provider_name, matched_decl,
                                                 &remote_entry,
                                                 remote_state->provenance));
      }
    }

    for (std::size_t i = 0; i < declared.size(); ++i) {
      if (declared_used[i] || declared[i].id.empty()) {
        continue;
      }
      resolved.push_back(ResolveModelFromTiers(
          provider_name, &declared[i], nullptr, MetadataProvenance::kUnknown));
    }
    return resolved;
  }

  std::optional<ProviderStatus> BuildProviderStatus(
      std::string_view provider_name) const {
    const auto route = BuildEffectiveRoute(provider_name);
    if (!route.has_value()) {
      return std::nullopt;
    }
    const std::string key{provider_name};
    const ProviderPreset* preset = FindProviderPreset(provider_name);
    const bool configured = config.providers.contains(key);
    const ProviderAuthResolution auth =
        ResolveProviderAuth(provider_name, *route);
    const bool ready = auth.IsReady();
    const std::string endpoint_url = detail::ResolveModelsEndpointUrl(*route);
    const ProviderRemoteState* remote_state =
        ActiveRemoteFor(provider_name, endpoint_url);

    ProviderStatus st{};
    st.name = key;
    st.protocol = route->protocol;
    st.protocol_name = route->protocol.has_value()
                           ? std::string{ProviderProtocolName(*route->protocol)}
                           : route->protocol_name;
    st.base_url = route->base_url;
    st.endpoint_url = endpoint_url;
    const auto stored_it = config.stored_api_keys.find(key);
    st.is_preset = (preset != nullptr);
    st.configured = configured;
    st.ready = ready;
    st.has_stored_key = !route->stored_api_key.empty() ||
                        (stored_it != config.stored_api_keys.end() &&
                         !stored_it->second.empty()) ||
                        auth.source == ProviderAuthSource::kStored;
    st.auth_source = auth.source;
    st.missing_reason = ready ? std::string{} : auth.missing_hint;
    st.model_count =
        ready ? AssembleProviderModels(provider_name, *route).size() : 0;
    st.has_cache = (remote_state != nullptr);
    st.cache_stale = IsRemoteStale(remote_state);
    st.cache_fetched_at_unix_sec =
        remote_state != nullptr ? remote_state->fetched_at_unix_sec : 0;
    return st;
  }

  struct FetchSpec {
    std::size_t result_index{0};
    std::string provider_name{};
    ProviderRouteConfig route{};
    std::string endpoint_url{};
    pike::HttpRequest request{};
  };

  void PrepareRefreshFetches(const std::vector<std::string>& targets,
                             const CatalogRefreshOptions& options,
                             std::vector<ProviderRefreshResult>& results,
                             std::vector<FetchSpec>& fetches) const {
    results.reserve(targets.size());
    for (const std::string& prov_name : targets) {
      const auto route = BuildEffectiveRoute(prov_name);
      if (!route.has_value()) {
        results.push_back(ProviderRefreshResult{
            .provider = prov_name,
            .outcome = ProviderRefreshOutcome::kFailed,
            .error_message = "Unknown provider '" + prov_name + "'",
        });
        continue;
      }
      const ProviderAuthResolution auth =
          ResolveProviderAuth(prov_name, *route);
      if (!auth.IsReady()) {
        results.push_back(ProviderRefreshResult{
            .provider = prov_name,
            .outcome = ProviderRefreshOutcome::kSkippedNotReady,
            .error_message = auth.missing_hint,
        });
        continue;
      }

      const std::string endpoint_url = detail::ResolveModelsEndpointUrl(*route);
      const ProviderRemoteState* remote =
          ActiveRemoteFor(prov_name, endpoint_url);
      if (!options.force_refresh && remote != nullptr &&
          !IsRemoteStale(remote)) {
        results.push_back(ProviderRefreshResult{
            .provider = prov_name,
            .outcome = ProviderRefreshOutcome::kSkippedFresh,
            .model_count = AssembleProviderModels(prov_name, *route).size(),
        });
        continue;
      }

      const std::string_view if_none_match =
          (remote != nullptr && !remote->etag.empty())
              ? std::string_view{remote->etag}
              : std::string_view{};
      auto req = detail::BuildCatalogRefreshRequest(
          prov_name, *route, if_none_match, options.connect_timeout,
          options.total_timeout);
      if (!req.has_value()) {
        results.push_back(ProviderRefreshResult{
            .provider = prov_name,
            .outcome = ProviderRefreshOutcome::kSkippedNotReady,
            .error_message = auth.missing_hint,
        });
        continue;
      }

      const std::size_t idx = results.size();
      results.push_back(ProviderRefreshResult{
          .provider = prov_name,
          .outcome = ProviderRefreshOutcome::kFailed,
      });
      fetches.push_back(FetchSpec{
          .result_index = idx,
          .provider_name = prov_name,
          .route = *route,
          .endpoint_url = endpoint_url,
          .request = std::move(*req),
      });
    }
  }

  // Applies one HTTP /models response to `remote_by_provider` and `slot`.
  // Returns true iff cached state changed and should be saved to disk.
  bool ApplyProviderRefreshResponse(
      const std::string& prov_name, const ProviderRouteConfig& route,
      const std::string& endpoint_url,
      const pike::Result<pike::HttpResponse>& resp,
      ProviderRefreshResult& slot) {
    if (!resp.has_value()) {
      slot.outcome = ProviderRefreshOutcome::kFailed;
      slot.error_message = resp.error().message;
      return false;
    }
    slot.http_status = resp->http_status;
    if (resp->http_status == 304) {
      auto it = remote_by_provider.find(prov_name);
      if (it == remote_by_provider.end() ||
          it->second.endpoint_url != endpoint_url) {
        slot.outcome = ProviderRefreshOutcome::kFailed;
        slot.error_message =
            "HTTP 304 Not Modified received without matching cached catalog";
        return false;
      }
      it->second.fetched_at_unix_sec = NowUnixSec();
      if (const auto etag = pike::FindHttpHeader(resp->headers, "etag");
          etag.has_value() && !etag->empty()) {
        it->second.etag = std::string{*etag};
      }
      slot.outcome = ProviderRefreshOutcome::kNotModified;
      slot.model_count = AssembleProviderModels(prov_name, route).size();
      return true;
    }
    if (resp->http_status < 200 || resp->http_status >= 300) {
      slot.outcome = ProviderRefreshOutcome::kFailed;
      slot.error_message =
          "remote /models returned HTTP " + std::to_string(resp->http_status);
      return false;
    }
    if (resp->truncated) {
      slot.outcome = ProviderRefreshOutcome::kFailed;
      slot.error_message =
          "remote /models response exceeded maximum buffer size";
      return false;
    }
    if (!route.protocol.has_value()) {
      slot.outcome = ProviderRefreshOutcome::kFailed;
      slot.error_message = "invalid provider protocol '" + route.protocol_name +
                           "' for provider '" + prov_name + "'";
      return false;
    }
    auto parsed = detail::ParseRemoteCatalogPayload(prov_name, *route.protocol,
                                                    resp->body);
    if (!parsed.has_value()) {
      slot.outcome = ProviderRefreshOutcome::kFailed;
      slot.error_message =
          "remote /models response is not a valid model list JSON";
      return false;
    }
    ProviderRemoteState next{};
    next.endpoint_url = endpoint_url;
    next.fetched_at_unix_sec = NowUnixSec();
    if (const auto etag = pike::FindHttpHeader(resp->headers, "etag");
        etag.has_value()) {
      next.etag = std::string{*etag};
    }
    next.provenance = MetadataProvenance::kDiscovered;
    next.entries = std::move(*parsed);
    remote_by_provider[prov_name] = std::move(next);
    slot.outcome = ProviderRefreshOutcome::kUpdated;
    slot.model_count = AssembleProviderModels(prov_name, route).size();
    return true;
  }

  pike::AsyncOp StartRefreshTargets(const std::vector<std::string>& targets,
                                    RefreshCallback on_complete,
                                    CatalogRefreshOptions options) {
    std::vector<ProviderRefreshResult> results;
    std::vector<FetchSpec> fetches;
    PrepareRefreshFetches(targets, options, results, fetches);

    if (fetches.empty()) {
      if (on_complete) {
        on_complete(CatalogRefreshReport{
            .models = CollectReadyModels(),
            .providers = std::move(results),
        });
      }
      return {};
    }

    struct RefreshState {
      RefreshCallback on_complete{};
      std::vector<ProviderRefreshResult> results{};
      std::unordered_set<pike::OpId> in_flight_ops{};
      std::size_t remaining{0};
      bool save_cache{true};
      bool any_cache_changed{false};
      bool starting{true};
      bool completed{false};
      bool cancelled{false};
    };

    auto state = std::make_shared<RefreshState>();
    state->on_complete = std::move(on_complete);
    state->results = std::move(results);
    state->remaining = fetches.size();
    state->save_cache = options.save_cache;

    const auto self = lifetime.Weak();
    pike::EventLoop* loop = &http.Loop();
    const pike::OpId outer_op = loop->CreateOp();

    auto maybe_finish = [self, state, loop, outer_op]() {
      if (state->starting || state->completed || state->cancelled ||
          state->remaining != 0) {
        return;
      }
      state->completed = true;
      CatalogRefreshReport report{};
      if (auto* owner = self.Get(); owner != nullptr) {
        if (state->any_cache_changed && state->save_cache) {
          if (auto save_st = owner->SaveCacheToDisk(); !save_st.has_value()) {
            report.cache_save_error = save_st.error().message;
          }
        }
        report.models = owner->CollectReadyModels();
      }
      report.providers = std::move(state->results);
      if (state->on_complete) {
        auto cb = std::move(state->on_complete);
        cb(std::move(report));
      }
      loop->Complete(outer_op);
    };

    for (FetchSpec& spec : fetches) {
      const std::size_t res_idx = spec.result_index;
      const std::string prov_name = spec.provider_name;
      const ProviderRouteConfig route = spec.route;
      const std::string endpoint_url = spec.endpoint_url;
      auto op_holder = std::make_shared<pike::OpId>(0);
      auto started = http.StartBuffered(
          std::move(spec.request), detail::kMaxCatalogResponseBytes,
          [self, state, res_idx, prov_name, route, endpoint_url, op_holder,
           maybe_finish](pike::Result<pike::HttpResponse> resp) {
            auto* owner = self.Get();
            if (*op_holder != 0) {
              state->in_flight_ops.erase(*op_holder);
              if (owner != nullptr) {
                owner->active_refresh_ops.erase(*op_holder);
              }
            }
            if (owner == nullptr || state->completed || state->cancelled) {
              return;
            }
            if (owner->ApplyProviderRefreshResponse(prov_name, route,
                                                    endpoint_url, resp,
                                                    state->results[res_idx])) {
              state->any_cache_changed = true;
            }
            if (state->remaining > 0) {
              --state->remaining;
            }
            maybe_finish();
          });
      if (!started.has_value()) {
        state->results[res_idx].outcome = ProviderRefreshOutcome::kFailed;
        state->results[res_idx].error_message = started.error().message;
        if (state->remaining > 0) {
          --state->remaining;
        }
        continue;
      }
      *op_holder = *started;
      if (!state->completed) {
        state->in_flight_ops.insert(*started);
        active_refresh_ops.insert(*started);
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
            [self, state, loop, outer_op]() {
              if (state->completed || state->cancelled) {
                return;
              }
              state->cancelled = true;
              const auto ops = std::move(state->in_flight_ops);
              state->in_flight_ops.clear();
              if (auto* owner = self.Get(); owner != nullptr) {
                for (const pike::OpId sub_op : ops) {
                  owner->active_refresh_ops.erase(sub_op);
                  (void)owner->http.Cancel(sub_op);
                }
              }
              state->completed = true;
              if (state->on_complete) {
                auto cb = std::move(state->on_complete);
                cb(pike::Fail(pike::ErrorCode::kCancelled,
                              "model catalog refresh cancelled"));
              }
              if (self.Alive()) {
                loop->Complete(outer_op);
              }
            },
    };
  }

  pike::HttpClient& http;
  Config config;
  std::map<std::string, ProviderRemoteState> remote_by_provider{};
  pike::LifetimeOwner<Impl> lifetime{this};
  std::unordered_set<pike::OpId> active_refresh_ops{};
};

CatalogEngine::CatalogEngine(pike::HttpClient& http, Config config)
    : impl_(std::make_unique<Impl>(http, std::move(config))) {}

CatalogEngine::CatalogEngine(pike::HttpClient& http)
    : CatalogEngine(http, Config{}) {}

CatalogEngine::~CatalogEngine() = default;
CatalogEngine::CatalogEngine(CatalogEngine&&) noexcept = default;
CatalogEngine& CatalogEngine::operator=(CatalogEngine&&) noexcept = default;

void CatalogEngine::UpdateConfig(Config config) {
  impl_->config = std::move(config);
}

CacheLoadReport CatalogEngine::LoadCache() {
  impl_->remote_by_provider.clear();
  if (impl_->config.cache_path.empty()) {
    return CacheLoadReport{.missing = true};
  }

  pike::UniqueFd fd{
      ::open(impl_->config.cache_path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    if (errno == ENOENT) {
      return CacheLoadReport{.missing = true};
    }
    return CacheLoadReport{
        .corrupted = true,
        .warning = "Cannot read model catalog cache '" +
                   impl_->config.cache_path + "': " + std::strerror(errno),
    };
  }

  std::string raw;
  std::array<char, 8192> buf{};
  while (true) {
    const ssize_t n = ::read(fd.Get(), buf.data(), buf.size());
    if (n > 0) {
      if (raw.size() + static_cast<std::size_t>(n) > kMaxCacheFileBytes) {
        return CacheLoadReport{
            .corrupted = true,
            .warning = "Model catalog cache '" + impl_->config.cache_path +
                       "' exceeds maximum allowed size; ignoring",
        };
      }
      raw.append(buf.data(), static_cast<std::size_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0) {
      return CacheLoadReport{
          .corrupted = true,
          .warning = "Cannot read model catalog cache '" +
                     impl_->config.cache_path + "': " + std::strerror(errno),
      };
    }
    break;
  }

  const auto doc = pike::json::ParseDoc(raw);
  if (!doc.has_value()) {
    return CacheLoadReport{
        .corrupted = true,
        .warning = "Ignoring corrupted model catalog cache '" +
                   impl_->config.cache_path + "': " + doc.error().message,
    };
  }
  model_catalog_cache_wire::CatalogCacheWire wire{};
  if (const pike::Status st =
          model_catalog_cache_wire::ParseCatalogCache(doc->Root(), wire);
      !st.has_value()) {
    return CacheLoadReport{
        .corrupted = true,
        .warning = "Ignoring corrupted model catalog cache '" +
                   impl_->config.cache_path + "': " + st.error().message,
    };
  }
  if (wire.version != model_catalog_cache_wire::kCacheSchemaVersion) {
    return CacheLoadReport{
        .corrupted = true,
        .warning = "Ignoring model catalog cache '" + impl_->config.cache_path +
                   "' with unsupported version " + std::to_string(wire.version),
    };
  }

  for (const auto& [prov_name, prov_wire] : wire.providers) {
    if (prov_name.empty() || prov_wire.endpoint_url.empty()) {
      continue;
    }
    Impl::ProviderRemoteState state{};
    state.endpoint_url = prov_wire.endpoint_url;
    state.fetched_at_unix_sec = prov_wire.fetched_at_unix_sec;
    state.etag = prov_wire.etag;
    state.provenance = MetadataProvenance::kCached;
    state.entries.reserve(prov_wire.models.size());
    for (const auto& m_wire : prov_wire.models) {
      if (auto parsed = FromCachedModelWire(prov_name, m_wire);
          parsed.has_value()) {
        state.entries.push_back(std::move(*parsed));
      }
    }
    impl_->remote_by_provider.emplace(prov_name, std::move(state));
  }

  return CacheLoadReport{
      .loaded = true,
      .provider_count = impl_->remote_by_provider.size(),
  };
}

pike::Status CatalogEngine::SaveCache() const {
  return impl_->SaveCacheToDisk();
}

bool CatalogEngine::ImportProviderRemote(std::string_view provider_name,
                                         const CatalogEngine& source) {
  if (impl_ == nullptr || source.impl_ == nullptr || provider_name.empty()) {
    return false;
  }
  const std::string key{provider_name};
  const auto it = source.impl_->remote_by_provider.find(key);
  if (it == source.impl_->remote_by_provider.end()) {
    return false;
  }
  impl_->remote_by_provider[key] = it->second;
  return true;
}

bool CatalogEngine::HasProviderCache(std::string_view provider_name) const {
  const auto route = impl_->BuildEffectiveRoute(provider_name);
  if (!route.has_value()) {
    return false;
  }
  const std::string endpoint_url = detail::ResolveModelsEndpointUrl(*route);
  return impl_->ActiveRemoteFor(provider_name, endpoint_url) != nullptr;
}

bool CatalogEngine::IsProviderCacheStale(std::string_view provider_name) const {
  const auto route = impl_->BuildEffectiveRoute(provider_name);
  if (!route.has_value()) {
    return true;
  }
  const std::string endpoint_url = detail::ResolveModelsEndpointUrl(*route);
  const auto* remote = impl_->ActiveRemoteFor(provider_name, endpoint_url);
  return impl_->IsRemoteStale(remote);
}

std::string CatalogEngine::EndpointUrlForProvider(
    std::string_view provider_name) const {
  const auto route = impl_->BuildEffectiveRoute(provider_name);
  if (!route.has_value()) {
    return {};
  }
  return detail::ResolveModelsEndpointUrl(*route);
}

std::optional<ProviderRouteConfig> CatalogEngine::EffectiveRoute(
    std::string_view provider_name) const {
  return impl_->BuildEffectiveRoute(provider_name);
}

std::vector<ModelInfo> CatalogEngine::ReadyModels() const {
  return impl_->CollectReadyModels();
}

std::vector<ModelInfo> CatalogEngine::ModelsForProvider(
    std::string_view provider_name, bool include_unready) const {
  const auto route = impl_->BuildEffectiveRoute(provider_name);
  if (!route.has_value()) {
    return {};
  }
  if (!include_unready &&
      !ResolveProviderAuth(provider_name, *route).IsReady()) {
    return {};
  }
  return impl_->AssembleProviderModels(provider_name, *route);
}

std::optional<ModelInfo> CatalogEngine::ResolveModel(
    std::string_view provider_name, std::string_view model_id) const {
  const auto route = impl_->BuildEffectiveRoute(provider_name);
  if (!route.has_value() || model_id.empty()) {
    return std::nullopt;
  }
  const std::string lower_target = detail::ToLowerAscii(model_id);
  const auto models = impl_->AssembleProviderModels(provider_name, *route);
  for (const ModelInfo& m : models) {
    if (detail::ToLowerAscii(m.id) == lower_target) {
      return m;
    }
  }
  return std::nullopt;
}

ModelInfo CatalogEngine::ResolveModelWithHeuristics(
    std::string_view provider_name, std::string_view model_id) const {
  if (auto found = ResolveModel(provider_name, model_id); found.has_value()) {
    return *found;
  }
  const FamilyHeuristics heuristics = InferFamilyHeuristics(model_id);
  ModelInfo out{};
  out.id = std::string{model_id};
  out.name = std::string{model_id};
  out.provider = std::string{provider_name};
  out.kind = ModelKind::kChat;
  out.input_modalities = {InputModality::kText};
  if (heuristics.context_window > 0) {
    out.context_window = heuristics.context_window;
    out.context_window_provenance = MetadataProvenance::kHeuristic;
  }
  if (heuristics.max_output_tokens > 0) {
    out.max_output_tokens = heuristics.max_output_tokens;
  }
  if (heuristics.reasoning_levels.has_value()) {
    out.reasoning_levels = *heuristics.reasoning_levels;
    out.reasoning_provenance = MetadataProvenance::kHeuristic;
  }
  out.pricing = std::nullopt;
  out.pricing_provenance = MetadataProvenance::kUnknown;
  out.provenance =
      (out.context_window_provenance == MetadataProvenance::kHeuristic ||
       out.reasoning_provenance == MetadataProvenance::kHeuristic)
          ? MetadataProvenance::kHeuristic
          : MetadataProvenance::kUnknown;
  return out;
}

std::vector<ProviderStatus> CatalogEngine::ProviderStatuses() const {
  std::vector<ProviderStatus> out;
  const auto names = impl_->AllKnownProviderNames();
  out.reserve(names.size());
  for (const std::string& name : names) {
    if (auto st = impl_->BuildProviderStatus(name); st.has_value()) {
      out.push_back(std::move(*st));
    }
  }
  return out;
}

std::optional<ProviderStatus> CatalogEngine::FindProviderStatus(
    std::string_view provider_name) const {
  return impl_->BuildProviderStatus(provider_name);
}

pike::AsyncOp CatalogEngine::StartRefreshAll(RefreshCallback on_complete,
                                             CatalogRefreshOptions options) {
  std::vector<std::string> ready_targets;
  for (const std::string& name : impl_->AllKnownProviderNames()) {
    const auto route = impl_->BuildEffectiveRoute(name);
    if (route.has_value() && ResolveProviderAuth(name, *route).IsReady()) {
      ready_targets.push_back(name);
    }
  }
  return impl_->StartRefreshTargets(ready_targets, std::move(on_complete),
                                    options);
}

pike::AsyncOp CatalogEngine::StartRefreshProvider(
    std::string_view provider_name, RefreshCallback on_complete,
    CatalogRefreshOptions options) {
  std::vector<std::string> target{std::string{provider_name}};
  return impl_->StartRefreshTargets(target, std::move(on_complete), options);
}

}  // namespace detail

}  // namespace pike::ai
