#pragma once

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

// Snapshot of models and connection metadata discovered from a magpie Model
// Gateway (ADR-0006, GLOSSARY.md "Model Catalog").
struct MagpieCatalog {
  std::vector<ModelInfo> models{};
  std::string default_model{};
  std::string base_url{};
  std::string api_key{};

  [[nodiscard]] const ModelInfo* FindModel(
      std::string_view model) const noexcept;
};

// Deep production Provider Adapter for the magpie Model Gateway (ADR-0006).
//
// Owns Model Catalog discovery (/api/hello + /v1/models), model validation and
// switching, unified thinking-level clamping, Chat Completions wire encoding,
// Session Affinity (X-Magpie-Session), typed HTTP error / Retry-After
// classification, and SSE streaming (via SseParser + OpenAiStreamDecoder).
//
// Together with MockAdapter, this forms Pike's two-adapter inference seam.
class MagpieGateway final : public ProviderAdapter {
 public:
  struct Config {
    // e.g. "http://127.0.0.1:3425/v1"; trailing slashes are tolerated.
    std::string base_url{};
    std::string api_key{};  // empty -> no Authorization header
    std::string session_affinity{};
    // Model catalog snapshot. When non-empty, model validation, switching, and
    // thinking-level clamping enforce this snapshot; when empty, the gateway
    // acts as a pass-through Chat Completions endpoint (direct loopback tests).
    std::vector<ModelInfo> models{};
    std::string default_model{};
    std::chrono::milliseconds total_timeout{60'000};
    // SSE stall guard: abort when fewer than 1 byte/s flow for this long.
    std::chrono::milliseconds idle_timeout{30'000};
  };

  // Discovers the local magpie gateway (PIKE_MAGPIE_URL or
  // ~/.config/magpie/settings.json) and reads its current chat model catalog.
  // Reusing a caller's HttpClient includes discovery in PIKE_TRACE.
  [[nodiscard]] static Result<MagpieCatalog> DiscoverCatalog(
      pike::HttpClient& http);
  [[nodiscard]] static Result<MagpieCatalog> DiscoverCatalog(EventLoop& loop);

  // Discovers the gateway catalog and builds a ready-to-stream MagpieGateway.
  // Fails with kNotFound when the gateway has no chat models or when
  // PIKE_MODEL names an unavailable model. `http` must outlive this gateway.
  [[nodiscard]] static Result<MagpieGateway> Connect(EventLoop& loop,
                                                     pike::HttpClient& http);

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

  [[nodiscard]] const std::vector<ModelInfo>& Models() const noexcept;
  [[nodiscard]] std::string_view ActiveModel() const noexcept;
  [[nodiscard]] bool Tracing() const noexcept;

 private:
  MagpieGateway() = default;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
