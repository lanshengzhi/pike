#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// Deep Model Catalog module encapsulating four-tier metadata resolution
// (`declared > discovered > cached > heuristic > unknown`), per-provider
// atomic disk caching with TTL and `If-None-Match` (`304 Not Modified`)
// revalidation, per-provider replacement semantics on `200 OK`, and Provider
// Preset readiness reporting (ADR-0008).
class ModelCatalog {
 public:
  static constexpr std::chrono::seconds kDefaultCacheTtl{3600};

  using ClockFn = std::function<std::int64_t()>;
  using RefreshCallback =
      std::move_only_function<void(pike::Result<CatalogRefreshReport>)>;

  struct Config {
    std::map<std::string, ProviderRouteConfig> providers{};
    // Stored API keys injected from ProviderCredentialStore (keyed by provider
    // name). Applied to configured routes with empty `stored_api_key` and also
    // activates matching Provider Presets automatically.
    std::map<std::string, std::string> stored_api_keys{};
    // Operator-declared models keyed by provider name (`declared` tier).
    std::map<std::string, std::vector<DeclaredModelEntry>> declared_models{};
    // Absolute path to `model-catalog-cache.json` (empty disables disk I/O).
    std::string cache_path{};
    std::chrono::seconds cache_ttl{kDefaultCacheTtl};
    // Injectable Unix-seconds clock for deterministic TTL testing.
    ClockFn clock{};
  };

  ModelCatalog(pike::HttpClient& http, Config config);
  explicit ModelCatalog(pike::HttpClient& http);
  ~ModelCatalog();

  ModelCatalog(const ModelCatalog&) = delete;
  ModelCatalog& operator=(const ModelCatalog&) = delete;
  ModelCatalog(ModelCatalog&&) noexcept;
  ModelCatalog& operator=(ModelCatalog&&) noexcept;

  // Replaces runtime provider routes, stored credentials, declarations, and
  // cache settings in place while preserving compatible in-memory cache
  // entries.
  void UpdateConfig(Config config);

  // Synchronously loads the per-provider JSON disk cache. Missing or corrupted
  // files degrade cleanly to an empty cache.
  CacheLoadReport LoadCache();

  // Atomically persists the per-provider JSON disk cache (`<path>.tmp.<pid>` +
  // rename). No-op when `cache_path` is empty.
  [[nodiscard]] pike::Status SaveCache() const;

  // Returns true iff a cache entry exists for `provider_name` matching its
  // current resolved `/models` endpoint URL.
  [[nodiscard]] bool HasProviderCache(std::string_view provider_name) const;

  // Returns true iff `provider_name` has no valid cache entry or its cached
  // timestamp has exceeded `cache_ttl`.
  [[nodiscard]] bool IsProviderCacheStale(std::string_view provider_name) const;

  // Returns the resolved `/models` endpoint URL for `provider_name` (or empty
  // if the provider is neither configured nor a known Provider Preset).
  [[nodiscard]] std::string EndpointUrlForProvider(
      std::string_view provider_name) const;

  // Returns the effective route config for `provider_name` (merging preset
  // defaults and injected stored credentials), or `std::nullopt` if unknown.
  [[nodiscard]] std::optional<ProviderRouteConfig> EffectiveRoute(
      std::string_view provider_name) const;

  // Returns all resolved models for ready providers only (excluding inactive
  // Provider Presets and uncredentialed custom routes).
  [[nodiscard]] std::vector<ModelInfo> ReadyModels() const;

  // Returns all resolved models for a single provider (empty if unknown or not
  // ready unless `include_unready` is true).
  [[nodiscard]] std::vector<ModelInfo> ModelsForProvider(
      std::string_view provider_name, bool include_unready = false) const;

  // Looks up a resolved model entry for `(provider_name, model_id)` in the
  // assembled catalog (declared/discovered/cached with heuristic gap-filling).
  // Returns `std::nullopt` if no entry exists in those tiers.
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view provider_name, std::string_view model_id) const;

  // Resolves `(provider_name, model_id)` from the assembled catalog, or
  // synthesizes an entry with lightweight family heuristics (`heuristic` or
  // `unknown` provenance; pricing always `std::nullopt` when unknown).
  [[nodiscard]] ModelInfo ResolveModelWithHeuristics(
      std::string_view provider_name, std::string_view model_id) const;

  // Reports authoritative readiness status for every configured provider and
  // built-in Provider Preset (including inactive presets with missing reasons).
  [[nodiscard]] std::vector<ProviderStatus> ProviderStatuses() const;

  // Reports readiness status for a single configured provider or preset.
  [[nodiscard]] std::optional<ProviderStatus> FindProviderStatus(
      std::string_view provider_name) const;

  // Asynchronously refreshes all ready providers whose cache is stale (or all
  // ready providers when `options.force_refresh` is true). Sends
  // `If-None-Match` when a cached ETag exists for the same endpoint URL.
  [[nodiscard]] pike::AsyncOp StartRefreshAll(
      RefreshCallback on_complete, CatalogRefreshOptions options = {});

  // Asynchronously refreshes a single provider (useful for targeted cold
  // probes such as headless print/RPC runs with a short timeout or `pike
  // provider test`).
  [[nodiscard]] pike::AsyncOp StartRefreshProvider(
      std::string_view provider_name, RefreshCallback on_complete,
      CatalogRefreshOptions options = {});

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
