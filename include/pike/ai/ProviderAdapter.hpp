#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

// Protocol translator that streams an Inference Request to a model endpoint
// on the single-threaded EventLoop without blocking, emitting normalized
// StreamEvents and a structured terminal outcome via callbacks (ADR-0012).
class ProviderAdapter {
 public:
  using EventCallback = std::function<void(const StreamEvent&)>;
  using CompletionCallback = std::move_only_function<void(pike::Result<void>)>;

  virtual ~ProviderAdapter() = default;

  // Starts streaming an Inference Request on the EventLoop without blocking.
  // Returns a non-zero OpId handle on admission; on immediate admission error,
  // returns the error and does not invoke on_event or on_complete.
  // Once admitted, on_event receives normalized StreamEvents and on_complete
  // is invoked exactly once with the terminal Result<void> (with
  // Error::partial_output_emitted set when output preceded failure).
  [[nodiscard]] virtual pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) = 0;

  // Cancels a specific in-flight stream started by StartStream(). Returns true
  // if the stream was active and cancellation was triggered; its on_complete
  // callback resolves with ErrorCode::kCancelled.
  virtual bool Cancel(pike::OpId /*op*/) { return false; }

  // Cancels any in-flight stream(s) currently owned by this adapter.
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

  // Returns the catalog of models advertised by this adapter (empty for
  // unmanaged adapters).
  [[nodiscard]] virtual std::vector<ModelInfo> CatalogModels() const {
    return {};
  }

  using CatalogRefreshCallback =
      std::move_only_function<void(pike::Result<std::vector<ModelInfo>>)>;

  // Re-fetches the model catalog from the backing provider without blocking
  // the EventLoop (ADR-0011, ADR-0012). Default implementation (e.g.
  // MockAdapter) is a deterministic no-op returning CatalogModels().
  [[nodiscard]] virtual pike::AsyncOp StartRefreshCatalog(
      CatalogRefreshCallback on_complete) {
    if (on_complete) {
      on_complete(CatalogModels());
    }
    return {};
  }

  using JsonCompletionCallback =
      std::move_only_function<void(pike::Result<std::string>)>;

  // Optional non-blocking Model Gateway capability endpoints for codemode
  // `models.*` forwarding (ADR-0011).
  [[nodiscard]] virtual pike::AsyncOp StartClassify(
      std::string_view /*model*/, std::string_view /*request_json*/,
      std::chrono::milliseconds /*timeout*/,
      JsonCompletionCallback on_complete) {
    if (on_complete) {
      on_complete(pike::Fail(pike::ErrorCode::kInvalidArgument,
                             "classify endpoint is not supported by this "
                             "provider adapter"));
    }
    return {};
  }

  [[nodiscard]] virtual pike::AsyncOp StartGenerateImages(
      std::string_view /*model*/, std::string_view /*request_json*/,
      std::chrono::milliseconds /*timeout*/,
      JsonCompletionCallback on_complete) {
    if (on_complete) {
      on_complete(pike::Fail(pike::ErrorCode::kInvalidArgument,
                             "image generation endpoint is not supported by "
                             "this provider adapter"));
    }
    return {};
  }
};

}  // namespace pike::ai
