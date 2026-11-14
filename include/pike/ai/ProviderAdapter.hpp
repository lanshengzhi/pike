#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <functional>

namespace pike::ai {

// Protocol translator that streams an Inference Request to a model endpoint
// and emits normalized StreamEvents plus a structured terminal outcome.
class ProviderAdapter {
 public:
  using EventCallback = std::function<void(const StreamEvent&)>;

  virtual ~ProviderAdapter() = default;

  // Terminal structured failures are returned as the Result; when output was
  // emitted before the failure, Error::partial_output_emitted is set.
  [[nodiscard]] virtual pike::Result<void> Stream(
      const InferenceRequest& request, EventCallback on_event) = 0;
};

}  // namespace pike::ai
