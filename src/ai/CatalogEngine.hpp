#pragma once

#include "CatalogParser.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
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
  CatalogEngine(CatalogEngine&&) = delete;
  CatalogEngine& operator=(CatalogEngine&&) = delete;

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
  struct ProviderRemoteState {
    std::string endpoint_url{};
    std::int64_t fetched_at_unix_sec{0};
    std::string etag{};
    MetadataProvenance provenance{MetadataProvenance::kCached};
    std::vector<ParsedCatalogEntry> entries{};
  };

  struct FetchSpec {
    std::size_t result_index{0};
    std::string provider_name{};
    ProviderRouteConfig route{};
    std::string endpoint_url{};
    pike::HttpRequest request{};
  };

  [[nodiscard]] std::int64_t NowUnixSec() const;
  [[nodiscard]] std::vector<std::string> AllKnownProviderNames() const;
  [[nodiscard]] const ProviderRemoteState* ActiveRemoteFor(
      std::string_view provider_name,
      const std::string& current_endpoint) const;
  [[nodiscard]] bool IsRemoteStale(const ProviderRemoteState* remote) const;
  [[nodiscard]] std::vector<ModelInfo> AssembleProviderModels(
      std::string_view provider_name, const ProviderRouteConfig& route) const;
  void PrepareRefreshFetches(const std::vector<std::string>& targets,
                             const CatalogRefreshOptions& options,
                             std::vector<ProviderRefreshResult>& results,
                             std::vector<FetchSpec>& fetches) const;
  bool ApplyProviderRefreshResponse(
      const std::string& prov_name, const ProviderRouteConfig& route,
      const std::string& endpoint_url,
      const pike::Result<pike::HttpResponse>& resp,
      ProviderRefreshResult& slot);
  [[nodiscard]] pike::AsyncOp StartRefreshTargets(
      const std::vector<std::string>& targets, RefreshCallback on_complete,
      CatalogRefreshOptions options);

  pike::HttpClient& http_;
  Config config_;
  std::map<std::string, ProviderRemoteState> remote_by_provider_{};
  pike::LifetimeOwner<CatalogEngine> lifetime_{this};
  std::unordered_set<pike::OpId> active_refresh_ops_{};
};

}  // namespace pike::ai::detail
