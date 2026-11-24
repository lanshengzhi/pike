#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <coroutine>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::ai {

class ProviderAdapter;

namespace detail {

class StreamAwaiter {
 public:
  StreamAwaiter(ProviderAdapter& adapter, InferenceRequest request,
                std::function<void(const StreamEvent&)> on_event,
                pike::CancelToken token)
      : adapter_(adapter),
        request_(std::move(request)),
        on_event_(std::move(on_event)),
        token_(std::move(token)) {}

  StreamAwaiter(const StreamAwaiter&) = delete;
  StreamAwaiter& operator=(const StreamAwaiter&) = delete;
  StreamAwaiter(StreamAwaiter&&) = delete;
  StreamAwaiter& operator=(StreamAwaiter&&) = delete;

  ~StreamAwaiter();

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled()) {
      immediate_status_ =
          pike::Fail(pike::ErrorCode::kCancelled, "stream cancelled");
      return true;
    }
    return false;
  }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting);

  [[nodiscard]] pike::Status await_resume() {
    cancel_reg_.Reset();
    if (state_ != nullptr) {
      return std::move(state_->result);
    }
    return std::move(immediate_status_);
  }

 private:
  struct SharedState {
    std::coroutine_handle<> awaiting{};
    pike::Status result{pike::Ok()};
    pike::OpId op{0};
    bool suspending{false};
    bool completed{false};
    bool detached{false};
  };

  ProviderAdapter& adapter_;
  InferenceRequest request_;
  std::function<void(const StreamEvent&)> on_event_;
  pike::CancelToken token_;
  pike::CancelToken::Registration cancel_reg_{};
  std::shared_ptr<SharedState> state_{};
  pike::Status immediate_status_{pike::Ok()};
};

}  // namespace detail

// Protocol translator that streams an Inference Request to a model endpoint
// on the single-threaded EventLoop without blocking, emitting normalized
// StreamEvents and a structured terminal outcome (ADR-0014).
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

  // Coroutine streaming entry point bridging StartStream() + Cancel() with
  // cooperative CancelToken propagation and RAII destructor cancellation:
  // destroying a suspended Stream() task immediately aborts the underlying
  // HTTP transfer without resuming the destroyed coroutine frame.
  [[nodiscard]] pike::Task<pike::Status> Stream(InferenceRequest request,
                                                EventCallback on_event,
                                                pike::CancelToken token = {}) {
    co_return co_await detail::StreamAwaiter{
        *this, std::move(request), std::move(on_event), std::move(token)};
  }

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
  // the EventLoop. Default implementation is a deterministic offline return of
  // CatalogModels().
  [[nodiscard]] virtual pike::AsyncOp StartRefreshCatalog(
      CatalogRefreshCallback on_complete) {
    if (on_complete) {
      on_complete(CatalogModels());
    }
    return {};
  }
};

namespace detail {

inline StreamAwaiter::~StreamAwaiter() {
  cancel_reg_.Reset();
  if (state_ != nullptr && !state_->completed) {
    state_->detached = true;
    if (state_->op != 0) {
      (void)adapter_.Cancel(state_->op);
    }
  }
}

inline bool StreamAwaiter::await_suspend(std::coroutine_handle<> awaiting) {
  auto state = std::make_shared<SharedState>();
  state->awaiting = awaiting;
  state->suspending = true;
  state_ = state;

  auto ev_cb = std::move(on_event_);
  auto started = adapter_.StartStream(
      request_,
      [state, ev_cb = std::move(ev_cb)](const StreamEvent& ev) {
        if (state->completed || state->detached || !ev_cb) {
          return;
        }
        ev_cb(ev);
      },
      [state](pike::Status st) {
        if (state->completed) {
          return;
        }
        state->completed = true;
        state->result = std::move(st);
        if (!state->suspending && !state->detached && state->awaiting) {
          const auto handle = state->awaiting;
          state->awaiting = {};
          handle.resume();
        }
      });

  state->suspending = false;
  if (!started.has_value()) {
    state->completed = true;
    state->result = std::unexpected(std::move(started.error()));
    return false;
  }
  if (state->completed) {
    return false;
  }

  state->op = *started;
  ProviderAdapter* adapter_ptr = &adapter_;
  cancel_reg_ = token_.OnCancel([adapter_ptr, state]() {
    if (state->completed || state->detached) {
      return;
    }
    if (state->op != 0) {
      (void)adapter_ptr->Cancel(state->op);
    }
    if (!state->completed) {
      state->completed = true;
      state->result =
          pike::Fail(pike::ErrorCode::kCancelled, "stream cancelled");
      if (!state->suspending && !state->detached && state->awaiting) {
        const auto handle = state->awaiting;
        state->awaiting = {};
        handle.resume();
      }
    }
  });
  if (state->completed) {
    cancel_reg_.Reset();
    return false;
  }
  return true;
}

}  // namespace detail

}  // namespace pike::ai
