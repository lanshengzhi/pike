#pragma once

#include "pike/ai/Catalog.hpp"
#include "pike/ai/HttpTransport.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// One routable endpoint plus the credential used to construct its adapter.
// `model.auth_ref` names the credential source for listings; `api_key` is
// the resolved secret and is never exposed through Model Runtime metadata.
struct ModelRouteConfig {
  ModelInfo model{};
  std::string api_key{};
  std::string anthropic_version{"2023-06-01"};
};

struct ModelRuntimeConfig {
  std::vector<ModelRouteConfig> routes{};
  std::string default_model{};
};

// In-process routing layer over Provider Adapters. Routes every
// InferenceRequest to the adapter selected by its model id, enforces the
// routed model's thinking capability, and owns all endpoint adapters for the
// process lifetime. Requests sharing an endpoint, credential, and protocol
// reuse one adapter.
//
// The runtime never creates endpoints by itself: only explicitly configured
// routes are available. Stream() is synchronous and runs on the reactor
// thread like every other adapter; CancelActive() and SetSessionAffinity()
// fan out to every owned adapter so switching routes preserves interruption
// and Session Affinity behavior.
class ModelRuntime final : public ProviderAdapter {
 public:
  // Uses a caller-owned transport (shared with MCP and other adapters).
  [[nodiscard]] static pike::Result<ModelRuntime> Create(
      pike::EventLoop& loop, HttpTransport& transport,
      ModelRuntimeConfig config);

  // Creates and owns a private transport, for hosts that have no other live
  // network user. Both forms have the same routing behavior.
  [[nodiscard]] static pike::Result<ModelRuntime> Create(
      pike::EventLoop& loop, ModelRuntimeConfig config);

  ~ModelRuntime() override;
  ModelRuntime(const ModelRuntime&) = delete;
  ModelRuntime& operator=(const ModelRuntime&) = delete;
  ModelRuntime(ModelRuntime&& other) noexcept;
  ModelRuntime& operator=(ModelRuntime&& other) noexcept;

  [[nodiscard]] pike::Result<void> Stream(
      const InferenceRequest& request, EventCallback on_event) override;

  bool CancelActive() override;
  void SetSessionAffinity(std::string_view session_id) override;

  [[nodiscard]] pike::Result<void> ValidateModel(
      std::string_view model) const override;
  [[nodiscard]] pike::Result<void> SelectModel(std::string_view model) override;
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view model) const override;

  // Every configured model in declaration order, with normalized thinking
  // wire formats. Used by model selectors and `pike models`-style listings.
  [[nodiscard]] const std::vector<ModelInfo>& Models() const noexcept;
  [[nodiscard]] std::string_view ActiveModel() const noexcept;
  // Number of distinct adapters constructed. Multiple model ids on the same
  // endpoint share one adapter.
  [[nodiscard]] std::size_t AdapterCount() const noexcept;

 private:
  ModelRuntime() = default;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Converts catalog endpoints into runtime routes, preserving credential
// references and model metadata.
[[nodiscard]] ModelRuntimeConfig RuntimeConfigFromCatalog(
    const Catalog& catalog);

}  // namespace pike::ai
