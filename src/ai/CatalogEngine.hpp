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
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai::detail {

// Internal catalog storage, four-tier provenance assembly
// (`declared > discovered > cached > heuristic > unknown`), ETag/TTL atomic
// disk cache, and Provider Preset readiness engine backing `ModelRuntime`
// (ADR-0008).
class CatalogEngine {
 public:
  static constexpr std::chrono::seconds kDefaultCacheTtl{3600};

  using ClockFn = std::function<std::int64_t()>;
  using RefreshCallback =
      std::move_only_function<void(pike::Result<CatalogRefreshReport>)>;

  struct Config {
    std::map<std::string, ProviderRouteConfig> providers{};
    std::map<std::string, std::string> stored_api_keys{};
    std::map<std::string, std::vector<DeclaredModelEntry>> declared_models{};
    std::string cache_path{};
    std::chrono::seconds cache_ttl{kDefaultCacheTtl};
    ClockFn clock{};
  };

  CatalogEngine(pike::HttpClient& http, Config config);
  explicit CatalogEngine(pike::HttpClient& http);
  ~CatalogEngine();

  CatalogEngine(const CatalogEngine&) = delete;
  CatalogEngine& operator=(const CatalogEngine&) = delete;
  CatalogEngine(CatalogEngine&&) noexcept;
  CatalogEngine& operator=(CatalogEngine&&) noexcept;

  void UpdateConfig(Config config);

  CacheLoadReport LoadCache();
  [[nodiscard]] pike::Status SaveCache() const;
  bool ImportProviderRemote(std::string_view provider_name,
                            const CatalogEngine& source);

  [[nodiscard]] bool HasProviderCache(std::string_view provider_name) const;
  [[nodiscard]] bool IsProviderCacheStale(std::string_view provider_name) const;

  [[nodiscard]] std::string EndpointUrlForProvider(
      std::string_view provider_name) const;
  [[nodiscard]] std::optional<ProviderRouteConfig> EffectiveRoute(
      std::string_view provider_name) const;

  [[nodiscard]] std::vector<ModelInfo> ReadyModels() const;
  [[nodiscard]] std::vector<ModelInfo> ModelsForProvider(
      std::string_view provider_name, bool include_unready = false) const;
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view provider_name, std::string_view model_id) const;
  [[nodiscard]] ModelInfo ResolveModelWithHeuristics(
      std::string_view provider_name, std::string_view model_id) const;

  [[nodiscard]] std::vector<ProviderStatus> ProviderStatuses() const;
  [[nodiscard]] std::optional<ProviderStatus> FindProviderStatus(
      std::string_view provider_name) const;

  [[nodiscard]] pike::AsyncOp StartRefreshAll(
      RefreshCallback on_complete, CatalogRefreshOptions options = {});
  [[nodiscard]] pike::AsyncOp StartRefreshProvider(
      std::string_view provider_name, RefreshCallback on_complete,
      CatalogRefreshOptions options = {});

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai::detail
