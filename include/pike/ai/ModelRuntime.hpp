#pragma once

#include "pike/ai/Catalog.hpp"
#include "pike/ai/HttpTransport.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/support/EventLoop.hpp"

#include <memory>
#include <string_view>
#include <vector>

namespace pike::ai {

// Selects among a snapshot of magpie models using one gateway connection.
class ModelRuntime final : public ProviderAdapter {
 public:
  [[nodiscard]] static Result<ModelRuntime> Create(EventLoop& loop,
                                                   HttpTransport& transport,
                                                   const Catalog& catalog);
  ~ModelRuntime() override;
  ModelRuntime(const ModelRuntime&) = delete;
  ModelRuntime& operator=(const ModelRuntime&) = delete;
  ModelRuntime(ModelRuntime&&) noexcept;
  ModelRuntime& operator=(ModelRuntime&&) noexcept;

  [[nodiscard]] Result<void> Stream(const InferenceRequest& request,
                                    EventCallback on_event) override;
  bool CancelActive() override;
  void SetSessionAffinity(std::string_view session_id) override;
  [[nodiscard]] Result<void> ValidateModel(
      std::string_view model) const override;
  [[nodiscard]] Result<void> SelectModel(std::string_view model) override;
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view model) const override;
  [[nodiscard]] const std::vector<ModelInfo>& Models() const noexcept;
  [[nodiscard]] std::string_view ActiveModel() const noexcept;

 private:
  ModelRuntime() = default;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
