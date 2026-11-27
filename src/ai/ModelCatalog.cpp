#include "pike/ai/ModelCatalog.hpp"

#include "CatalogParser.hpp"

#include <glaze/glaze.hpp>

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

// Named (not anonymous) so glaze reflection instantiates cleanly across TUs.
namespace model_catalog_cache_wire {

constexpr std::uint32_t kCacheSchemaVersion = 1;
constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
constexpr glz::opts kWriteOpts{.prettify = true};

struct CachedPricingWire {
  double input_per_million{0.0};
  double output_per_million{0.0};
  double cache_read_per_million{0.0};
  double cache_write_per_million{0.0};
  std::optional<double> cache_write_1h_per_million{};
};

struct CachedPromptCacheWire {
  std::optional<std::int64_t> short_ttl_seconds{};
  std::optional<std::int64_t> long_ttl_seconds{};
};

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
  std::optional<CachedPricingWire> pricing{};
  std::optional<CachedPromptCacheWire> prompt_cache{};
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

}  // namespace model_catalog_cache_wire

namespace {

constexpr std::size_t kMaxCacheFileBytes = std::size_t{32} * 1024U * 1024U;

constexpr std::array<ProviderPreset, 4> kProviderPresets = {{
    {
        .name = "anthropic",
        .protocol = ProviderProtocol::kAnthropicMessages,
        .default_base_url = "https://api.anthropic.com",
        .primary_api_key_env = "ANTHROPIC_API_KEY",
        .fallback_api_key_env = "",
    },
    {
        .name = "openai",
        .protocol = ProviderProtocol::kOpenAiResponses,
        .default_base_url = "https://api.openai.com",
        .primary_api_key_env = "OPENAI_API_KEY",
        .fallback_api_key_env = "",
    },
    {
        .name = "gemini",
        .protocol = ProviderProtocol::kGeminiGenerateContent,
        .default_base_url = "https://generativelanguage.googleapis.com",
        .primary_api_key_env = "GEMINI_API_KEY",
        .fallback_api_key_env = "GOOGLE_API_KEY",
    },
    {
        .name = "openrouter",
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .default_base_url = "https://openrouter.ai/api/v1",
        .primary_api_key_env = "OPENROUTER_API_KEY",
        .fallback_api_key_env = "",
    },
}};

class ScopedFd {
 public:
  explicit ScopedFd(int fd = -1) noexcept : fd_(fd) {}
  ~ScopedFd() { Close(); }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  ScopedFd(ScopedFd&&) = delete;
  ScopedFd& operator=(ScopedFd&&) = delete;

  [[nodiscard]] int get() const noexcept { return fd_; }

  int Close() noexcept {
    if (fd_ < 0) {
      return 0;
    }
    const int rc = ::close(fd_);
    fd_ = -1;
    return rc;
  }

 private:
  int fd_{-1};
};

pike::Status WriteAll(int fd, std::string_view bytes) {
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
    if (n > 0) {
      offset += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot write model catalog cache: " +
                          std::string{std::strerror(errno)});
  }
  return pike::Ok();
}

pike::Status WriteFileAtomically(const std::string& path,
                                 std::string_view bytes) {
  namespace fs = std::filesystem;
  const fs::path target{path};
  if (target.has_parent_path()) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    if (ec) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot create model catalog cache directory '" +
                            target.parent_path().string() +
                            "': " + ec.message());
    }
  }

  static std::uint64_t tmp_counter = 0;
  const std::string tmp_path = path + ".tmp." + std::to_string(::getpid()) +
                               "." + std::to_string(++tmp_counter);
  ScopedFd fd(
      ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644));
  if (fd.get() < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot create temp cache file '" + tmp_path +
                          "': " + std::strerror(errno));
  }

  if (auto st = WriteAll(fd.get(), bytes); !st.has_value()) {
    (void)fd.Close();
    (void)::unlink(tmp_path.c_str());
    return st;
  }
  if (::fsync(fd.get()) != 0) {
    const int err = errno;
    (void)fd.Close();
    (void)::unlink(tmp_path.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot fsync temp cache file '" + tmp_path +
                          "': " + std::strerror(err));
  }
  if (fd.Close() != 0) {
    const int err = errno;
    (void)::unlink(tmp_path.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot close temp cache file '" + tmp_path +
                          "': " + std::strerror(err));
  }
  if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
    const int err = errno;
    (void)::unlink(tmp_path.c_str());
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot replace model catalog cache '" + path +
                          "': " + std::strerror(err));
  }
  return pike::Ok();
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

DeclaredModelEntry ModelInfoToDeclared(const ModelInfo& info) {
  DeclaredModelEntry entry{};
  entry.id = info.id;
  if (!info.name.empty() && info.name != info.id) {
    entry.name = info.name;
  }
  entry.kind = info.kind;
  entry.context_window = info.context_window;
  entry.max_output_tokens = info.max_output_tokens;
  entry.input_modalities = info.input_modalities;
  if (!info.reasoning_levels.empty()) {
    entry.reasoning_levels = info.reasoning_levels;
  }
  entry.pricing = info.pricing;
  entry.prompt_cache = info.prompt_cache;
  return entry;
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
  if (entry.info.pricing.has_value()) {
    w.pricing = CachedPricingWire{
        .input_per_million = entry.info.pricing->input_per_million,
        .output_per_million = entry.info.pricing->output_per_million,
        .cache_read_per_million = entry.info.pricing->cache_read_per_million,
        .cache_write_per_million = entry.info.pricing->cache_write_per_million,
        .cache_write_1h_per_million =
            entry.info.pricing->cache_write_1h_per_million,
    };
  }
  if (entry.info.prompt_cache.has_value()) {
    w.prompt_cache = CachedPromptCacheWire{
        .short_ttl_seconds = entry.info.prompt_cache->short_ttl_seconds,
        .long_ttl_seconds = entry.info.prompt_cache->long_ttl_seconds,
    };
  }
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
  if (w.pricing.has_value()) {
    entry.info.pricing = ModelPricing{
        .input_per_million = w.pricing->input_per_million,
        .output_per_million = w.pricing->output_per_million,
        .cache_read_per_million = w.pricing->cache_read_per_million,
        .cache_write_per_million = w.pricing->cache_write_per_million,
        .cache_write_1h_per_million = w.pricing->cache_write_1h_per_million,
    };
  }
  if (w.prompt_cache.has_value()) {
    entry.info.prompt_cache = PromptCacheMetadata{
        .short_ttl_seconds = w.prompt_cache->short_ttl_seconds,
        .long_ttl_seconds = w.prompt_cache->long_ttl_seconds,
    };
  }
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

std::span<const ProviderPreset> ProviderPresets() noexcept {
  return std::span<const ProviderPreset>{kProviderPresets};
}

const ProviderPreset* FindProviderPreset(std::string_view name) noexcept {
  for (const ProviderPreset& preset : kProviderPresets) {
    if (preset.name == name) {
      return &preset;
    }
  }
  return nullptr;
}

std::string_view DefaultBaseUrlForProtocol(ProviderProtocol protocol) noexcept {
  for (const ProviderPreset& preset : kProviderPresets) {
    if (preset.protocol == protocol) {
      return preset.default_base_url;
    }
  }
  return "https://openrouter.ai/api/v1";
}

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

struct ModelCatalog::Impl {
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
    *alive = false;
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

    std::string json;
    if (const auto ec =
            glz::write<model_catalog_cache_wire::kWriteOpts>(wire, json);
        ec) {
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
        route.base_url =
            preset != nullptr
                ? std::string{preset->default_base_url}
                : std::string{DefaultBaseUrlForProtocol(route.protocol)};
      }
    } else {
      route.protocol = preset->protocol;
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
    std::vector<std::string> names;
    names.reserve(kProviderPresets.size() + config.providers.size());
    for (const ProviderPreset& preset : kProviderPresets) {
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
    std::vector<DeclaredModelEntry> result;
    const std::string key{provider_name};
    if (const auto it = config.declared_models.find(key);
        it != config.declared_models.end()) {
      result = it->second;
    }
    if (const auto pit = config.providers.find(key);
        pit != config.providers.end() && !pit->second.extra_models.empty()) {
      for (const ModelInfo& extra : pit->second.extra_models) {
        if (extra.id.empty()) {
          continue;
        }
        const std::string lower_id = detail::ToLowerAscii(extra.id);
        const bool already_declared = std::any_of(
            result.begin(), result.end(), [&](const DeclaredModelEntry& d) {
              return detail::ToLowerAscii(d.id) == lower_id;
            });
        if (!already_declared) {
          result.push_back(ModelInfoToDeclared(extra));
        }
      }
    }
    return result;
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
    st.base_url = route->base_url;
    st.endpoint_url = endpoint_url;
    st.is_preset = (preset != nullptr);
    st.configured = configured;
    st.ready = ready;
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
    auto parsed = detail::ParseRemoteCatalogPayload(prov_name, route.protocol,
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

    const std::shared_ptr<bool> is_alive = alive;
    Impl* raw_impl = this;
    pike::EventLoop* loop = &http.Loop();
    const pike::OpId outer_op = loop->CreateOp();

    auto maybe_finish = [raw_impl, is_alive, state, loop, outer_op]() {
      if (state->starting || state->completed || state->cancelled ||
          state->remaining != 0) {
        return;
      }
      state->completed = true;
      CatalogRefreshReport report{};
      if (*is_alive) {
        if (state->any_cache_changed && state->save_cache) {
          if (auto save_st = raw_impl->SaveCacheToDisk();
              !save_st.has_value()) {
            report.cache_save_error = save_st.error().message;
          }
        }
        report.models = raw_impl->CollectReadyModels();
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
          [raw_impl, is_alive, state, res_idx, prov_name, route, endpoint_url,
           op_holder, maybe_finish](pike::Result<pike::HttpResponse> resp) {
            if (*op_holder != 0) {
              state->in_flight_ops.erase(*op_holder);
              if (*is_alive) {
                raw_impl->active_refresh_ops.erase(*op_holder);
              }
            }
            if (!*is_alive || state->completed || state->cancelled) {
              return;
            }
            if (raw_impl->ApplyProviderRefreshResponse(
                    prov_name, route, endpoint_url, resp,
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
                              "model catalog refresh cancelled"));
              }
              if (*is_alive) {
                loop->Complete(outer_op);
              }
            },
    };
  }

  pike::HttpClient& http;
  Config config;
  std::map<std::string, ProviderRemoteState> remote_by_provider{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
  std::unordered_set<pike::OpId> active_refresh_ops{};
};

ModelCatalog::ModelCatalog(pike::HttpClient& http, Config config)
    : impl_(std::make_unique<Impl>(http, std::move(config))) {}

ModelCatalog::ModelCatalog(pike::HttpClient& http)
    : ModelCatalog(http, Config{}) {}

ModelCatalog::~ModelCatalog() = default;
ModelCatalog::ModelCatalog(ModelCatalog&&) noexcept = default;
ModelCatalog& ModelCatalog::operator=(ModelCatalog&&) noexcept = default;

void ModelCatalog::UpdateConfig(Config config) {
  impl_->config = std::move(config);
}

CacheLoadReport ModelCatalog::LoadCache() {
  impl_->remote_by_provider.clear();
  if (impl_->config.cache_path.empty()) {
    return CacheLoadReport{.missing = true};
  }

  ScopedFd fd(::open(impl_->config.cache_path.c_str(), O_RDONLY | O_CLOEXEC));
  if (fd.get() < 0) {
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
  char buf[8192];
  while (true) {
    const ssize_t n = ::read(fd.get(), buf, sizeof(buf));
    if (n > 0) {
      if (raw.size() + static_cast<std::size_t>(n) > kMaxCacheFileBytes) {
        return CacheLoadReport{
            .corrupted = true,
            .warning = "Model catalog cache '" + impl_->config.cache_path +
                       "' exceeds maximum allowed size; ignoring",
        };
      }
      raw.append(buf, static_cast<std::size_t>(n));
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

  model_catalog_cache_wire::CatalogCacheWire wire{};
  if (const auto ec = glz::read<model_catalog_cache_wire::kReadOpts>(wire, raw);
      ec) {
    return CacheLoadReport{
        .corrupted = true,
        .warning = "Ignoring corrupted model catalog cache '" +
                   impl_->config.cache_path +
                   "': " + glz::format_error(ec, raw),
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

pike::Status ModelCatalog::SaveCache() const {
  return impl_->SaveCacheToDisk();
}

bool ModelCatalog::HasProviderCache(std::string_view provider_name) const {
  const auto route = impl_->BuildEffectiveRoute(provider_name);
  if (!route.has_value()) {
    return false;
  }
  const std::string endpoint_url = detail::ResolveModelsEndpointUrl(*route);
  return impl_->ActiveRemoteFor(provider_name, endpoint_url) != nullptr;
}

bool ModelCatalog::IsProviderCacheStale(std::string_view provider_name) const {
  const auto route = impl_->BuildEffectiveRoute(provider_name);
  if (!route.has_value()) {
    return true;
  }
  const std::string endpoint_url = detail::ResolveModelsEndpointUrl(*route);
  const auto* remote = impl_->ActiveRemoteFor(provider_name, endpoint_url);
  return impl_->IsRemoteStale(remote);
}

std::string ModelCatalog::EndpointUrlForProvider(
    std::string_view provider_name) const {
  const auto route = impl_->BuildEffectiveRoute(provider_name);
  if (!route.has_value()) {
    return {};
  }
  return detail::ResolveModelsEndpointUrl(*route);
}

std::optional<ProviderRouteConfig> ModelCatalog::EffectiveRoute(
    std::string_view provider_name) const {
  return impl_->BuildEffectiveRoute(provider_name);
}

std::vector<ModelInfo> ModelCatalog::ReadyModels() const {
  return impl_->CollectReadyModels();
}

std::vector<ModelInfo> ModelCatalog::ModelsForProvider(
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

std::optional<ModelInfo> ModelCatalog::ResolveModel(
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

ModelInfo ModelCatalog::ResolveModelWithHeuristics(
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

std::vector<ProviderStatus> ModelCatalog::ProviderStatuses() const {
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

std::optional<ProviderStatus> ModelCatalog::FindProviderStatus(
    std::string_view provider_name) const {
  return impl_->BuildProviderStatus(provider_name);
}

pike::AsyncOp ModelCatalog::StartRefreshAll(RefreshCallback on_complete,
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

pike::AsyncOp ModelCatalog::StartRefreshProvider(
    std::string_view provider_name, RefreshCallback on_complete,
    CatalogRefreshOptions options) {
  std::vector<std::string> target{std::string{provider_name}};
  return impl_->StartRefreshTargets(target, std::move(on_complete), options);
}

}  // namespace pike::ai
