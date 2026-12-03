#pragma once

#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

class MockAdapter final : public ProviderAdapter {
 public:
  explicit MockAdapter(MockScript script);

  [[nodiscard]] pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) override;

  // Every request received so far, in call order. Lets tests verify the
  // Tool Pipeline feedback (tool messages appended between turns).
  [[nodiscard]] const std::vector<InferenceRequest>& Requests() const noexcept;

  bool Cancel(pike::OpId op) override;
  [[nodiscard]] pike::Result<void> ValidateModel(
      std::string_view model) const override;
  [[nodiscard]] pike::Result<void> SelectModel(std::string_view model) override;
  [[nodiscard]] std::optional<ModelInfo> ResolveModel(
      std::string_view model) const override;
  [[nodiscard]] std::vector<ModelInfo> CatalogModels() const override;

 private:
  [[nodiscard]] pike::Result<void> StreamOne(const MockTurn& turn,
                                             EventCallback& on_event);

  MockScript script_;
  std::size_t next_turn_{0};
  std::vector<InferenceRequest> requests_;
  std::string capture_dir_{};  // PIKE_MOCK_CAPTURE_DIR at construction.
  pike::OpId next_op_id_{1};
  std::optional<pike::OpId> active_op_{};
  bool cancel_requested_{false};
};

}  // namespace pike::ai
