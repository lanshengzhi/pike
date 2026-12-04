#include "CatalogEngine.hpp"

#include "CatalogParser.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::ai::model_catalog_cache_wire {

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
  std::string endpoint_url{};
  std::int64_t fetched_at_unix_sec{0};
  std::string etag{};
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

}  // namespace pike::ai::model_catalog_cache_wire

namespace pike::json {

template <>
struct JsonStruct<pike::ai::ModelPricing> {
  static constexpr auto Fields() noexcept {
    return std::make_tuple(
        Field("input_per_million", &pike::ai::ModelPricing::input_per_million),
        Field("output_per_million",
              &pike::ai::ModelPricing::output_per_million),
        Field("cache_read_per_million",
              &pike::ai::ModelPricing::cache_read_per_million),
        Field("cache_write_per_million",
              &pike::ai::ModelPricing::cache_write_per_million),
        Field("cache_write_1h_per_million",
              &pike::ai::ModelPricing::cache_write_1h_per_million));
  }
};

template <>
struct JsonStruct<pike::ai::PromptCacheMetadata> {
  static constexpr auto Fields() noexcept {
    return std::make_tuple(
        Field("short_ttl_seconds",
              &pike::ai::PromptCacheMetadata::short_ttl_seconds),
        Field("long_ttl_seconds",
              &pike::ai::PromptCacheMetadata::long_ttl_seconds));
  }
};

}  // namespace pike::json

namespace pike::ai {
namespace {

constexpr std::size_t kMaxCacheFileBytes = std::size_t{32} * 1024U * 1024U;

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
struct FamilyRule {
  std::string_view prefix{};
  bool short_boundary{false};
  std::int64_t context_window{0};
  std::int64_t max_output_tokens{0};
  ThinkingLevel max_reasoning{ThinkingLevel::kOff};
};

constexpr std::array<FamilyRule, 19> kFamilyHeuristics = {{
    {"claude-opus-4", false, 200'000, 64'000, ThinkingLevel::kMax},
    {"claude-sonnet-4", false, 200'000, 64'000, ThinkingLevel::kMax},
    {"claude-haiku-4", false, 200'000, 64'000, ThinkingLevel::kMax},
    {"claude-3-7", false, 200'000, 64'000, ThinkingLevel::kMax},
    {"claude-3.7", false, 200'000, 64'000, ThinkingLevel::kMax},
    {"claude-3-5", false, 200'000, 8'192, ThinkingLevel::kOff},
    {"claude-3.5", false, 200'000, 8'192, ThinkingLevel::kOff},
    {"claude-3-", false, 200'000, 8'192, ThinkingLevel::kOff},
    {"gpt-5", false, 400'000, 128'000, ThinkingLevel::kHigh},
    {"o1", true, 200'000, 100'000, ThinkingLevel::kHigh},
    {"o3", true, 200'000, 100'000, ThinkingLevel::kHigh},
    {"o4", true, 200'000, 100'000, ThinkingLevel::kHigh},
    {"gpt-4.1", false, 1'047'576, 32'768, ThinkingLevel::kOff},
    {"gpt-4o", false, 128'000, 16'384, ThinkingLevel::kOff},
    {"gemini-2.5", false, 1'048'576, 65'536, ThinkingLevel::kMax},
    {"gemini-3", false, 1'048'576, 65'536, ThinkingLevel::kMax},
    {"gemini-2.0", false, 1'048'576, 8'192, ThinkingLevel::kOff},
    {"deepseek-r1", false, 128'000, 32'768, ThinkingLevel::kHigh},
    {"qwq", false, 128'000, 32'768, ThinkingLevel::kHigh},
}};

const FamilyRule* MatchFamilyHeuristic(std::string_view model_id) {
  const std::string lower_full = pike::ToLowerAscii(pike::TrimAscii(model_id));
  if (lower_full.empty()) {
    return nullptr;
  }
  std::string_view tail = lower_full;
  if (const std::size_t slash = tail.rfind('/');
      slash != std::string_view::npos && slash + 1 < tail.size()) {
    tail = tail.substr(slash + 1);
  }
  for (const FamilyRule& rule : kFamilyHeuristics) {
    const bool matched = rule.short_boundary
                             ? MatchesShortFamilyPrefix(tail, rule.prefix)
                             : tail.starts_with(rule.prefix);
    if (matched) {
      return &rule;
    }
  }
  return nullptr;
}

model_catalog_cache_wire::CachedModelWire ToCachedModelWire(
    const detail::ParsedCatalogEntry& entry) {
  model_catalog_cache_wire::CachedModelWire w{};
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
                                std::string_view fallback_id,
                                const DeclaredModelEntry* declared,
                                const detail::ParsedCatalogEntry* remote,
                                MetadataProvenance remote_provenance) {
  const std::string id =
      declared != nullptr
          ? declared->id
          : (remote != nullptr ? remote->info.id : std::string{fallback_id});
  const FamilyRule* rule = MatchFamilyHeuristic(id);

  ModelInfo out{};
  out.id = id;
  out.provider = std::string{provider_name};

  if (declared != nullptr && !declared->name.empty()) {
    out.name = declared->name;
  } else if (remote != nullptr && remote->has_explicit_name &&
             !remote->info.name.empty()) {
    out.name = remote->info.name;
  } else {
    out.name = id;
  }

  if (declared != nullptr) {
    out.kind = declared->kind;
  } else if (remote != nullptr) {
    out.kind = remote->info.kind;
  } else {
    out.kind = ModelKind::kChat;
  }

  if (declared != nullptr && !declared->input_modalities.empty()) {
    out.input_modalities = declared->input_modalities;
  } else if (remote != nullptr && remote->has_explicit_modalities &&
             !remote->info.input_modalities.empty()) {
    out.input_modalities = remote->info.input_modalities;
  } else {
    out.input_modalities = {InputModality::kText};
  }

  if (declared != nullptr && declared->context_window > 0) {
    out.context_window = declared->context_window;
    out.context_window_provenance = MetadataProvenance::kDeclared;
  } else if (remote != nullptr && remote->info.context_window > 0) {
    out.context_window = remote->info.context_window;
    out.context_window_provenance = remote_provenance;
  } else if (rule != nullptr && rule->context_window > 0) {
    out.context_window = rule->context_window;
    out.context_window_provenance = MetadataProvenance::kHeuristic;
  } else {
    out.context_window = 0;
    out.context_window_provenance = MetadataProvenance::kUnknown;
  }

  if (declared != nullptr && declared->max_output_tokens > 0) {
    out.max_output_tokens = declared->max_output_tokens;
  } else if (remote != nullptr && remote->info.max_output_tokens > 0) {
    out.max_output_tokens = remote->info.max_output_tokens;
  } else if (rule != nullptr && rule->max_output_tokens > 0) {
    out.max_output_tokens = rule->max_output_tokens;
  } else {
    out.max_output_tokens = 0;
  }

  if (declared != nullptr && declared->reasoning_levels.has_value()) {
    out.reasoning_levels = *declared->reasoning_levels;
    out.reasoning_provenance = MetadataProvenance::kDeclared;
  } else if (remote != nullptr && remote->has_explicit_reasoning) {
    out.reasoning_levels = remote->info.reasoning_levels;
    out.reasoning_provenance = remote_provenance;
  } else if (rule != nullptr && rule->max_reasoning != ThinkingLevel::kOff) {
    out.reasoning_levels = ThinkingLevelsUpTo(rule->max_reasoning);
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

  if (declared != nullptr && declared->prompt_cache.has_value()) {
    out.prompt_cache = declared->prompt_cache;
  } else if (remote != nullptr && remote->info.prompt_cache.has_value()) {
    out.prompt_cache = remote->info.prompt_cache;
  } else {
    out.prompt_cache = std::nullopt;
  }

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

CatalogEngine::CatalogEngine(pike::HttpClient& http, Config config)
    : http_(http), config_(std::move(config)) {}

CatalogEngine::CatalogEngine(pike::HttpClient& http)
    : CatalogEngine(http, Config{}) {}

CatalogEngine::~CatalogEngine() {
  lifetime_.Invalidate();
  auto ops = std::move(active_refresh_ops_);
  active_refresh_ops_.clear();
  for (const pike::OpId op : ops) {
    (void)http_.Cancel(op);
  }
}

void CatalogEngine::UpdateConfig(Config config) { config_ = std::move(config); }

std::int64_t CatalogEngine::NowUnixSec() const {
  return config_.clock ? config_.clock() : SystemNowUnixSec();
}

CacheLoadReport CatalogEngine::LoadCache() {
  remote_by_provider_.clear();
  if (config_.cache_path.empty()) {
    return CacheLoadReport{.missing = true};
  }

  pike::UniqueFd fd{::open(config_.cache_path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    if (errno == ENOENT) {
      return CacheLoadReport{.missing = true};
    }
    return CacheLoadReport{
        .corrupted = true,
        .warning = "Cannot read model catalog cache '" + config_.cache_path +
                   "': " + std::strerror(errno),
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
            .warning = "Model catalog cache '" + config_.cache_path +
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
          .warning = "Cannot read model catalog cache '" + config_.cache_path +
                     "': " + std::strerror(errno),
      };
    }
    break;
  }

  model_catalog_cache_wire::CatalogCacheWire wire{};
  if (const pike::Status st = pike::json::FromJsonString(
          raw, wire, {.unknown_keys = pike::json::UnknownKeyPolicy::kIgnore});
      !st.has_value()) {
    return CacheLoadReport{
        .corrupted = true,
        .warning = "Ignoring corrupted model catalog cache '" +
                   config_.cache_path + "': " + st.error().message,
    };
  }
  if (wire.version != model_catalog_cache_wire::kCacheSchemaVersion) {
    return CacheLoadReport{
        .corrupted = true,
        .warning = "Ignoring model catalog cache '" + config_.cache_path +
                   "' with unsupported version " + std::to_string(wire.version),
    };
  }

  for (const auto& [prov_name, prov_wire] : wire.providers) {
    if (prov_name.empty() || prov_wire.endpoint_url.empty()) {
      continue;
    }
    ProviderRemoteState state{};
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
    remote_by_provider_.emplace(prov_name, std::move(state));
  }

  return CacheLoadReport{
      .loaded = true,
      .provider_count = remote_by_provider_.size(),
  };
}

pike::Status CatalogEngine::SaveCache() const {
  if (config_.cache_path.empty()) {
    return pike::Ok();
  }

  model_catalog_cache_wire::CatalogCacheWire wire{};
  wire.version = model_catalog_cache_wire::kCacheSchemaVersion;
  for (const auto& [prov_name, state] : remote_by_provider_) {
    model_catalog_cache_wire::CachedProviderWire pw{};
    pw.endpoint_url = state.endpoint_url;
    pw.fetched_at_unix_sec = state.fetched_at_unix_sec;
    pw.etag = state.etag;
    pw.models.reserve(state.entries.size());
    for (const ParsedCatalogEntry& entry : state.entries) {
      pw.models.push_back(ToCachedModelWire(entry));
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
  if (provider_name.empty()) {
    return false;
  }
  const std::string key{provider_name};
  const auto it = source.remote_by_provider_.find(key);
  if (it == source.remote_by_provider_.end()) {
    return false;
  }
  remote_by_provider_[key] = it->second;
  return true;
}

std::vector<std::string> CatalogEngine::AllKnownProviderNames() const {
  const auto presets = ProviderPresets();
  std::vector<std::string> names;
  names.reserve(presets.size() + config_.providers.size());
  for (const ProviderPreset& preset : presets) {
    names.emplace_back(preset.name);
  }
  for (const auto& [name, _] : config_.providers) {
    if (std::find(names.begin(), names.end(), name) == names.end()) {
      names.push_back(name);
    }
  }
  std::sort(names.begin(), names.end());
  return names;
}

std::optional<ProviderRouteConfig> CatalogEngine::EffectiveRoute(
    std::string_view provider_name) const {
  const std::string key{provider_name};
  const auto cfg_it = config_.providers.find(key);
  const ProviderPreset* preset = FindProviderPreset(provider_name);
  if (cfg_it == config_.providers.end() && preset == nullptr) {
    return std::nullopt;
  }

  ProviderRouteConfig route{};
  if (cfg_it != config_.providers.end()) {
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
    if (const auto sit = config_.stored_api_keys.find(key);
        sit != config_.stored_api_keys.end() && !sit->second.empty()) {
      route.stored_api_key = sit->second;
    }
  }
  return route;
}

const CatalogEngine::ProviderRemoteState* CatalogEngine::ActiveRemoteFor(
    std::string_view provider_name, const std::string& current_endpoint) const {
  const auto it = remote_by_provider_.find(std::string{provider_name});
  if (it == remote_by_provider_.end() ||
      it->second.endpoint_url != current_endpoint) {
    return nullptr;
  }
  return &it->second;
}

bool CatalogEngine::IsRemoteStale(const ProviderRemoteState* remote) const {
  if (remote == nullptr || config_.cache_ttl.count() <= 0 ||
      remote->fetched_at_unix_sec <= 0) {
    return true;
  }
  const std::int64_t now = NowUnixSec();
  return now < remote->fetched_at_unix_sec ||
         (now - remote->fetched_at_unix_sec) >= config_.cache_ttl.count();
}

bool CatalogEngine::HasProviderCache(std::string_view provider_name) const {
  const auto route = EffectiveRoute(provider_name);
  if (!route.has_value()) {
    return false;
  }
  return ActiveRemoteFor(provider_name, ResolveModelsEndpointUrl(*route)) !=
         nullptr;
}

bool CatalogEngine::IsProviderCacheStale(std::string_view provider_name) const {
  const auto route = EffectiveRoute(provider_name);
  if (!route.has_value()) {
    return true;
  }
  return IsRemoteStale(
      ActiveRemoteFor(provider_name, ResolveModelsEndpointUrl(*route)));
}

std::string CatalogEngine::EndpointUrlForProvider(
    std::string_view provider_name) const {
  const auto route = EffectiveRoute(provider_name);
  return route.has_value() ? ResolveModelsEndpointUrl(*route) : std::string{};
}

std::vector<ModelInfo> CatalogEngine::AssembleProviderModels(
    std::string_view provider_name, const ProviderRouteConfig& route) const {
  const ProviderRemoteState* remote_state =
      ActiveRemoteFor(provider_name, ResolveModelsEndpointUrl(route));
  static const std::vector<DeclaredModelEntry> kEmptyDeclared{};
  const auto decl_it = config_.declared_models.find(std::string{provider_name});
  const std::vector<DeclaredModelEntry>& declared =
      decl_it != config_.declared_models.end() ? decl_it->second
                                               : kEmptyDeclared;

  std::vector<bool> declared_used(declared.size(), false);
  std::vector<ModelInfo> resolved;

  if (remote_state != nullptr) {
    resolved.reserve(remote_state->entries.size() + declared.size());
    for (const ParsedCatalogEntry& remote_entry : remote_state->entries) {
      const std::string lower_remote_id =
          pike::ToLowerAscii(remote_entry.info.id);
      const DeclaredModelEntry* matched_decl = nullptr;
      for (std::size_t i = 0; i < declared.size(); ++i) {
        if (!declared_used[i] &&
            pike::ToLowerAscii(declared[i].id) == lower_remote_id) {
          matched_decl = &declared[i];
          declared_used[i] = true;
          break;
        }
      }
      resolved.push_back(ResolveModelFromTiers(provider_name, {}, matched_decl,
                                               &remote_entry,
                                               remote_state->provenance));
    }
  }

  for (std::size_t i = 0; i < declared.size(); ++i) {
    if (declared_used[i] || declared[i].id.empty()) {
      continue;
    }
    resolved.push_back(ResolveModelFromTiers(provider_name, {}, &declared[i],
                                             nullptr,
                                             MetadataProvenance::kUnknown));
  }
  return resolved;
}

std::vector<ModelInfo> CatalogEngine::ReadyModels() const {
  std::vector<ModelInfo> out;
  for (const std::string& name : AllKnownProviderNames()) {
    const auto route = EffectiveRoute(name);
    if (!route.has_value() || !ResolveProviderAuth(name, *route).IsReady()) {
      continue;
    }
    auto models = AssembleProviderModels(name, *route);
    out.insert(out.end(), std::make_move_iterator(models.begin()),
               std::make_move_iterator(models.end()));
  }
  return out;
}

std::vector<ModelInfo> CatalogEngine::ModelsForProvider(
    std::string_view provider_name, bool include_unready) const {
  const auto route = EffectiveRoute(provider_name);
  if (!route.has_value() ||
      (!include_unready &&
       !ResolveProviderAuth(provider_name, *route).IsReady())) {
    return {};
  }
  return AssembleProviderModels(provider_name, *route);
}

std::optional<ModelInfo> CatalogEngine::ResolveModel(
    std::string_view provider_name, std::string_view model_id) const {
  const auto route = EffectiveRoute(provider_name);
  if (!route.has_value() || model_id.empty()) {
    return std::nullopt;
  }
  const std::string lower_target = pike::ToLowerAscii(model_id);
  for (const ModelInfo& m : AssembleProviderModels(provider_name, *route)) {
    if (pike::ToLowerAscii(m.id) == lower_target) {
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
  return ResolveModelFromTiers(provider_name, model_id, nullptr, nullptr,
                               MetadataProvenance::kUnknown);
}

std::optional<ProviderStatus> CatalogEngine::FindProviderStatus(
    std::string_view provider_name) const {
  const auto route = EffectiveRoute(provider_name);
  if (!route.has_value()) {
    return std::nullopt;
  }
  const std::string key{provider_name};
  const ProviderPreset* preset = FindProviderPreset(provider_name);
  const ProviderAuthResolution auth =
      ResolveProviderAuth(provider_name, *route);
  const bool ready = auth.IsReady();
  const std::string endpoint_url = ResolveModelsEndpointUrl(*route);
  const ProviderRemoteState* remote_state =
      ActiveRemoteFor(provider_name, endpoint_url);
  const auto stored_it = config_.stored_api_keys.find(key);

  ProviderStatus st{};
  st.name = key;
  st.protocol = route->protocol;
  st.protocol_name = route->protocol.has_value()
                         ? std::string{ProviderProtocolName(*route->protocol)}
                         : route->protocol_name;
  st.base_url = route->base_url;
  st.endpoint_url = endpoint_url;
  st.is_preset = (preset != nullptr);
  st.configured = config_.providers.contains(key);
  st.ready = ready;
  st.has_stored_key = !route->stored_api_key.empty() ||
                      (stored_it != config_.stored_api_keys.end() &&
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

std::vector<ProviderStatus> CatalogEngine::ProviderStatuses() const {
  std::vector<ProviderStatus> out;
  const auto names = AllKnownProviderNames();
  out.reserve(names.size());
  for (const std::string& name : names) {
    if (auto st = FindProviderStatus(name); st.has_value()) {
      out.push_back(std::move(*st));
    }
  }
  return out;
}

void CatalogEngine::PrepareRefreshFetches(
    const std::vector<std::string>& targets,
    const CatalogRefreshOptions& options,
    std::vector<ProviderRefreshResult>& results,
    std::vector<FetchSpec>& fetches) const {
  results.reserve(targets.size());
  for (const std::string& prov_name : targets) {
    const auto route = EffectiveRoute(prov_name);
    if (!route.has_value()) {
      results.push_back(ProviderRefreshResult{
          .provider = prov_name,
          .outcome = ProviderRefreshOutcome::kFailed,
          .error_message = "Unknown provider '" + prov_name + "'",
      });
      continue;
    }
    const ProviderAuthResolution auth = ResolveProviderAuth(prov_name, *route);
    if (!auth.IsReady()) {
      results.push_back(ProviderRefreshResult{
          .provider = prov_name,
          .outcome = ProviderRefreshOutcome::kSkippedNotReady,
          .error_message = auth.missing_hint,
      });
      continue;
    }

    const std::string endpoint_url = ResolveModelsEndpointUrl(*route);
    const ProviderRemoteState* remote =
        ActiveRemoteFor(prov_name, endpoint_url);
    if (!options.force_refresh && remote != nullptr && !IsRemoteStale(remote)) {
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
    auto req = BuildCatalogRefreshRequest(prov_name, *route, if_none_match,
                                          options.connect_timeout,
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

bool CatalogEngine::ApplyProviderRefreshResponse(
    const std::string& prov_name, const ProviderRouteConfig& route,
    const std::string& endpoint_url,
    const pike::Result<pike::HttpResponse>& resp, ProviderRefreshResult& slot) {
  if (!resp.has_value()) {
    slot.outcome = ProviderRefreshOutcome::kFailed;
    slot.error_message = resp.error().message;
    return false;
  }
  slot.http_status = resp->http_status;
  if (resp->http_status == 304) {
    auto it = remote_by_provider_.find(prov_name);
    if (it == remote_by_provider_.end() ||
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
    slot.error_message = "remote /models response exceeded maximum buffer size";
    return false;
  }
  if (!route.protocol.has_value()) {
    slot.outcome = ProviderRefreshOutcome::kFailed;
    slot.error_message = "invalid provider protocol '" + route.protocol_name +
                         "' for provider '" + prov_name + "'";
    return false;
  }
  auto parsed =
      ParseRemoteCatalogPayload(prov_name, *route.protocol, resp->body);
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
  remote_by_provider_[prov_name] = std::move(next);
  slot.outcome = ProviderRefreshOutcome::kUpdated;
  slot.model_count = AssembleProviderModels(prov_name, route).size();
  return true;
}

pike::AsyncOp CatalogEngine::StartRefreshTargets(
    const std::vector<std::string>& targets, RefreshCallback on_complete,
    CatalogRefreshOptions options) {
  std::vector<ProviderRefreshResult> results;
  std::vector<FetchSpec> fetches;
  PrepareRefreshFetches(targets, options, results, fetches);

  if (fetches.empty()) {
    if (on_complete) {
      on_complete(CatalogRefreshReport{
          .models = ReadyModels(),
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

  const auto self = lifetime_.Weak();
  pike::EventLoop* loop = &http_.Loop();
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
        if (auto save_st = owner->SaveCache(); !save_st.has_value()) {
          report.cache_save_error = save_st.error().message;
        }
      }
      report.models = owner->ReadyModels();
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
    auto started = http_.StartBuffered(
        std::move(spec.request), kMaxCatalogResponseBytes,
        [self, state, res_idx, prov_name, route, endpoint_url, op_holder,
         maybe_finish](pike::Result<pike::HttpResponse> resp) {
          auto* owner = self.Get();
          if (*op_holder != 0) {
            state->in_flight_ops.erase(*op_holder);
            if (owner != nullptr) {
              owner->active_refresh_ops_.erase(*op_holder);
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
      active_refresh_ops_.insert(*started);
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
                owner->active_refresh_ops_.erase(sub_op);
                (void)owner->http_.Cancel(sub_op);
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

pike::AsyncOp CatalogEngine::StartRefreshAll(RefreshCallback on_complete,
                                             CatalogRefreshOptions options) {
  std::vector<std::string> ready_targets;
  for (const std::string& name : AllKnownProviderNames()) {
    const auto route = EffectiveRoute(name);
    if (route.has_value() && ResolveProviderAuth(name, *route).IsReady()) {
      ready_targets.push_back(name);
    }
  }
  return StartRefreshTargets(ready_targets, std::move(on_complete), options);
}

pike::AsyncOp CatalogEngine::StartRefreshProvider(
    std::string_view provider_name, RefreshCallback on_complete,
    CatalogRefreshOptions options) {
  std::vector<std::string> target{std::string{provider_name}};
  return StartRefreshTargets(target, std::move(on_complete), options);
}

}  // namespace detail
}  // namespace pike::ai
