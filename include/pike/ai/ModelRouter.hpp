#pragma once

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// Zero-daemon multi-provider router backed by `ModelCatalog`, dispatching
// `<provider>/<model>` (or bare catalog model IDs) to `AnthropicAdapter`,
// `OpenAiResponsesAdapter`, `GeminiAdapter`, or `OpenAiCompatAdapter` with
// lazy credential resolution on stream dispatch (ADR-0001, ADR-0008).
class ModelRouter final : public ProviderAdapter {
 public:
  struct Config {
    std::map<std::string, ProviderRouteConfig> providers{};
    std::map<std::string, std::string> stored_api_keys{};
    std::map<std::string, std::vector<DeclaredModelEntry>> declared_models{};
    std::string default_provider{};
    std::string default_model{};
    std::string cache_path{};
    std::chrono::seconds cache_ttl{ModelCatalog::kDefaultCacheTtl};
    ModelCatalog::ClockFn clock{};
    bool auto_load_cache{true};
  };

  ModelRouter(pike::HttpClient& http, Config config);
  explicit ModelRouter(pike::HttpClient& http);
  ~ModelRouter() override;

  ModelRouter(const ModelRouter&) = delete;
  ModelRouter& operator=(const ModelRouter&) = delete;
  ModelRouter(ModelRouter&&) noexcept;
  ModelRouter& operator=(ModelRouter&&) noexcept;

  // Updates provider routes, stored credentials, declared models, and cache
  // settings in place without invalidating references to this router or its
  // ProviderAdapter base (supporting zero-restart hot reload in CLI/TUI).
  void ReloadConfig(Config config);

  [[nodiscard]] const ModelCatalog& Catalog() const noexcept;
  [[nodiscard]] ModelCatalog& Catalog() noexcept;

  [[nodiscard]] std::vector<ProviderStatus> ProviderStatuses() const;
  [[nodiscard]] bool HasProviderCache(std::string_view provider_name) const;
  [[nodiscard]] bool IsProviderCacheStale(std::string_view provider_name) const;
  CacheLoadReport LoadCatalogCache();
  [[nodiscard]] const CacheLoadReport& LastCacheLoadReport() const noexcept;

  // Returns all resolved models for ready providers only (excluding inactive
  // Provider Presets and uncredentialed routes).
  [[nodiscard]] std::vector<ModelInfo> AvailableModels() const;

  [[nodiscard]] std::string_view ActiveProvider() const noexcept
      PIKE_LIFETIMEBOUND;
  [[nodiscard]] std::string_view ActiveModel() const noexcept
      PIKE_LIFETIMEBOUND;

  [[nodiscard]] pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) override;

  bool Cancel(pike::OpId op) override;
  [[nodiscard]] pike::Result<void> ValidateModel(
      std::string_view model) const override;
  [[nodiscard]] pike::Result<void> SelectModel(std::string_view model) override;
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view model) const override;
  [[nodiscard]] std::vector<ModelInfo> CatalogModels() const override;
  [[nodiscard]] pike::AsyncOp StartRefreshCatalog(
      CatalogRefreshCallback on_complete) override;

  // Full-report catalog refresh entry points forwarding directly to
  // `ModelCatalog`.
  [[nodiscard]] pike::AsyncOp StartRefreshCatalog(
      ModelCatalog::RefreshCallback on_complete,
      CatalogRefreshOptions options = {});
  [[nodiscard]] pike::AsyncOp StartRefreshProvider(
      std::string_view provider_name, ModelCatalog::RefreshCallback on_complete,
      CatalogRefreshOptions options = {});

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
