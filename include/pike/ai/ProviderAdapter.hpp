#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <functional>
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
};

}  // namespace pike::ai
