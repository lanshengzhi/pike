#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <functional>
#include <optional>
#include <string_view>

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

  // Cancels the transport operation currently owned by Stream(), if any.
  // Called from a reactor callback (interrupt command) while Stream() is
  // pumping; the pending Stream() resolves with ErrorCode::kCancelled.
  // Adapters without a cancellable transport return false.
  virtual bool CancelActive() { return false; }

  // Sets the Session Affinity correlation identity. Session coordinators
  // call this with the active session id after resume/fork so routed turns
  // keep belonging to the same session.
  virtual void SetSessionAffinity(std::string_view /*session_id*/) {}

  // Validates that `model` can be routed by this adapter. Plain adapters
  // accept any model id (the id is passed through on the wire); a routing
  // adapter rejects ids it has no configured endpoint for.
  [[nodiscard]] virtual pike::Result<void> ValidateModel(
      std::string_view /*model*/) const {
    return pike::Ok();
  }

  // Makes `model` the adapter's current route after validation. Routing
  // adapters use it for metadata lookups; request routing itself follows the
  // InferenceRequest::model carried by each call.
  [[nodiscard]] virtual pike::Result<void> SelectModel(std::string_view model) {
    return ValidateModel(model);
  }

  // Returns the model metadata when this adapter knows the id. A nullopt
  // means "unknown/unmanaged model" and is not an error.
  [[nodiscard]] virtual std::optional<ModelInfo> ResolveModel(
      std::string_view /*model*/) const {
    return std::nullopt;
  }
};

}  // namespace pike::ai
