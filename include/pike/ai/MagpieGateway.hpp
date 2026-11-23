#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// Default Session Affinity header understood by local magpie gateways.
inline constexpr std::string_view kDefaultSessionAffinityHeader =
    "X-Magpie-Session";

// Settings hooks for discovering or connecting to a local Model Gateway
// (ADR-0011). Environment variables (PIKE_GATEWAY_URL / PIKE_GATEWAY_KEY, and
// legacy aliases PIKE_MAGPIE_URL / PIKE_MAGPIE_KEY) take precedence over
// settings fields; when neither is set, Pike auto-discovers a local magpie
// gateway ($XDG_CONFIG_HOME/magpie/settings.json port, fallback
// http://127.0.0.1:3425).
struct GatewayDiscoveryOptions {
  // Configured local gateway URL from settings (e.g. "http://127.0.0.1:8080"
  // or "http://127.0.0.1:8080/v1").
  std::string base_url{};
  // Configured API key from settings.
  std::string api_key{};
  // Session Affinity header name; defaults to "X-Magpie-Session".
  std::string session_affinity_header{};
  // Optional prompt-cache retention preference from settings.
  std::optional<CacheRetention> cache_retention{};
  // When set, explicitly requires or skips /api/hello magpie identity probing.
  // When unset (default), /api/hello is verified for local magpie
  // auto-discovery and PIKE_MAGPIE_URL, and skipped for generic gateways
  // configured via PIKE_GATEWAY_URL or settings `base_url`.
  std::optional<bool> verify_magpie_hello{};
};

// Snapshot of models and connection metadata discovered from a local Model
// Gateway (ADR-0011, GLOSSARY.md "Model Catalog").
struct MagpieCatalog {
  std::vector<ModelInfo> models{};
  std::string default_model{};
  std::string base_url{};
  std::string api_key{};
  std::string session_affinity_header{kDefaultSessionAffinityHeader};
  std::optional<CacheRetention> cache_retention{};

  [[nodiscard]] const ModelInfo* FindModel(
      std::string_view model) const noexcept;
};

// Deep production Provider Adapter for a local Model Gateway (ADR-0011).
//
// Owns Model Catalog discovery (default local magpie auto-discovery via
// /api/hello + /v1/models, or any compatible local gateway via
// PIKE_GATEWAY_URL / settings), model validation and switching, lossless
// thinking-level clamping, multimodal Chat Completions wire encoding,
// Session Affinity header forwarding, prompt-cache retention hints, typed HTTP
// error / Retry-After classification, SSE streaming (via SseParser +
// OpenAiStreamDecoder), and catalog-derived cost fallback.
//
// Together with MockAdapter, this forms Pike's two-adapter inference seam.
class MagpieGateway final : public ProviderAdapter {
 public:
  struct Config {
    // e.g. "http://127.0.0.1:3425/v1"; trailing slashes are tolerated.
    std::string base_url{};
    std::string api_key{};  // empty -> no Authorization header
    std::string session_affinity{};
    // Header carrying `session_affinity` on inference requests.
    std::string session_affinity_header{kDefaultSessionAffinityHeader};
    // Optional default prompt-cache retention hint (overridden by
    // InferenceRequest::cache_retention; falls back to PIKE_CACHE_RETENTION).
    std::optional<CacheRetention> cache_retention{};
    // Model catalog snapshot. When non-empty, model validation, switching, and
    // thinking-level clamping enforce this snapshot; when empty, the gateway
    // acts as a pass-through Chat Completions endpoint (direct loopback tests).
    std::vector<ModelInfo> models{};
    std::string default_model{};
    std::chrono::milliseconds total_timeout{60'000};
    // SSE stall guard: abort when fewer than 1 byte/s flow for this long.
    std::chrono::milliseconds idle_timeout{30'000};
  };

  using CatalogCallback = std::move_only_function<void(Result<MagpieCatalog>)>;

  // Discovers the local Model Gateway (PIKE_GATEWAY_URL / PIKE_MAGPIE_URL,
  // settings hooks, or ~/.config/magpie/settings.json auto-discovery) and
  // reads its model catalog. Reusing a caller's HttpClient includes discovery
  // in PIKE_TRACE.
  [[nodiscard]] static Result<MagpieCatalog> DiscoverCatalog(
      pike::HttpClient& http, GatewayDiscoveryOptions options = {});
  [[nodiscard]] static Result<MagpieCatalog> DiscoverCatalog(
      EventLoop& loop, GatewayDiscoveryOptions options = {});

  // Non-blocking reactor-native catalog discovery on `loop` using `http`
  // (ADR-0011, ADR-0012). Delivers the refreshed catalog to `on_complete`
  // without pumping EventLoop::RunUntil. `http` must outlive the operation.
  [[nodiscard]] static pike::AsyncOp StartDiscoverCatalog(
      EventLoop& loop, pike::HttpClient& http, CatalogCallback on_complete,
      GatewayDiscoveryOptions options = {});

  // Discovers the gateway catalog and builds a ready-to-stream MagpieGateway.
  // Fails with kNotFound when the gateway has no chat models or when
  // PIKE_MODEL names an unavailable model. `http` must outlive this gateway.
  [[nodiscard]] static Result<MagpieGateway> Connect(
      EventLoop& loop, pike::HttpClient& http,
      GatewayDiscoveryOptions options = {});

  // Builds a gateway from an explicit Config or catalog snapshot. `http` must
  // outlive this gateway.
  [[nodiscard]] static Result<MagpieGateway> Create(EventLoop& loop,
                                                    pike::HttpClient& http,
                                                    Config config);
  [[nodiscard]] static Result<MagpieGateway> FromCatalog(
      EventLoop& loop, pike::HttpClient& http, const MagpieCatalog& catalog);

  ~MagpieGateway() override;
  MagpieGateway(const MagpieGateway&) = delete;
  MagpieGateway& operator=(const MagpieGateway&) = delete;
  MagpieGateway(MagpieGateway&& other) noexcept;
  MagpieGateway& operator=(MagpieGateway&& other) noexcept;

  [[nodiscard]] Result<pike::OpId> StartStream(
      const InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) override;
  bool Cancel(pike::OpId op) override;
  bool CancelActive() override;
  void SetSessionAffinity(std::string_view session_id) override;
  [[nodiscard]] Result<void> ValidateModel(
      std::string_view model) const override;
  [[nodiscard]] Result<void> SelectModel(std::string_view model) override;
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view model) const override;
  [[nodiscard]] std::vector<ModelInfo> CatalogModels() const override;
  [[nodiscard]] pike::AsyncOp StartRefreshCatalog(
      CatalogRefreshCallback on_complete) override;
  [[nodiscard]] pike::AsyncOp StartClassify(
      std::string_view model, std::string_view request_json,
      std::chrono::milliseconds timeout,
      JsonCompletionCallback on_complete) override;
  [[nodiscard]] pike::AsyncOp StartGenerateImages(
      std::string_view model, std::string_view request_json,
      std::chrono::milliseconds timeout,
      JsonCompletionCallback on_complete) override;

  // Atomically replaces the gateway's model catalog snapshot and connection
  // metadata without disrupting in-flight streams. Preserves ActiveModel() when
  // still present in `catalog`, otherwise selects the catalog's default/first
  // chat model.
  [[nodiscard]] Result<void> UpdateCatalog(const MagpieCatalog& catalog);

  [[nodiscard]] const std::vector<ModelInfo>& Models() const noexcept;
  [[nodiscard]] std::string_view ActiveModel() const noexcept;
  [[nodiscard]] bool Tracing() const noexcept;

 private:
  MagpieGateway() = default;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
