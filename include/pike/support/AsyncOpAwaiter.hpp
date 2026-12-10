#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <concepts>
#include <coroutine>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace pike {

// Controls how `AsyncOpAwaiter` reacts when its `CancelToken` fires while the
// underlying `AsyncOp` is suspended.
enum class AsyncCancelMode : std::uint8_t {
  // Cancels the underlying `AsyncOp` and resumes immediately with the fallback
  // cancelled result, ignoring any late completion callback.
  kImmediate = 0,
  // Signals cancellation to the underlying `AsyncOp` once and waits for its
  // completion callback to deliver the final settled outcome.
  kGracefulSettle,
};

// Reason passed to abort-result factories that accept `AsyncAbortReason`.
enum class AsyncAbortReason : std::uint8_t {
  kCancelled = 0,
  kOwnerDestroyed,
};

namespace detail {

struct EmptyAwaiterOwner {};

template <typename ResultT>
struct NoCancelFallback {
  [[nodiscard]] ResultT operator()() const noexcept { __builtin_trap(); }
};

template <typename ResultT, typename CancelledFn>
[[nodiscard]] ResultT InvokeAbortResult(CancelledFn& fn,
                                        AsyncAbortReason reason) {
  if constexpr (std::invocable<CancelledFn&, AsyncAbortReason>) {
    return fn(reason);
  } else {
    (void)reason;
    return fn();
  }
}

}  // namespace detail

// Lifetime-guarded, cancellation-aware coroutine awaiter bridging any
// callback-based `AsyncOp` producer into `co_await pike::Task<T>`.
//
// Invariants:
// - Synchronous completion fast path: if `start_fn` resolves synchronously
//   before returning `AsyncOp`, `await_suspend` returns `false` without
//   suspending or double-resuming.
// - Synchronous and asynchronous `CancelToken` firing: if cancellation fires
//   synchronously during `start_fn` or asynchronously while suspended, the
//   coroutine is resumed at most once with zero double-resume UB.
// - RAII teardown detach: destroying the coroutine frame while suspended marks
//   the shared state detached, unregisters cancellation, and cancels the
//   underlying `AsyncOp` so late callbacks never touch a destroyed handle.
template <typename ResultT, typename StartFn,
          typename CancelledFn = detail::NoCancelFallback<ResultT>,
          typename OwnerT = void>
class AsyncOpAwaiter {
  static constexpr bool kHasOwner = !std::is_void_v<OwnerT>;
  using OwnerStorage = std::conditional_t<kHasOwner, WeakHandle<OwnerT>,
                                          detail::EmptyAwaiterOwner>;

 public:
  AsyncOpAwaiter(StartFn start_fn, CancelledFn make_cancelled,
                 CancelToken token = {},
                 AsyncCancelMode cancel_mode = AsyncCancelMode::kImmediate)
    requires(!kHasOwner)
      : start_fn_(std::move(start_fn)),
        make_cancelled_(std::move(make_cancelled)),
        token_(std::move(token)),
        cancel_mode_(cancel_mode) {}

  AsyncOpAwaiter(WeakHandle<OwnerT> owner, StartFn start_fn,
                 CancelledFn make_cancelled, CancelToken token = {},
                 AsyncCancelMode cancel_mode = AsyncCancelMode::kImmediate)
    requires(kHasOwner)
      : owner_(std::move(owner)),
        start_fn_(std::move(start_fn)),
        make_cancelled_(std::move(make_cancelled)),
        token_(std::move(token)),
        cancel_mode_(cancel_mode) {}

  AsyncOpAwaiter(const AsyncOpAwaiter&) = delete;
  AsyncOpAwaiter& operator=(const AsyncOpAwaiter&) = delete;
  AsyncOpAwaiter(AsyncOpAwaiter&&) = delete;
  AsyncOpAwaiter& operator=(AsyncOpAwaiter&&) = delete;

  ~AsyncOpAwaiter() {
    cancel_reg_.Reset();
    if (auto state = std::move(state_)) {
      state->detached = true;
      state->awaiting = {};
      if (!state->done) {
        state->done = true;
        AsyncOp inner = std::exchange(state->op, {});
        inner.Cancel();
      }
    }
  }

  [[nodiscard]] bool await_ready() {
    if (token_.IsCancelled()) {
      immediate_.emplace(detail::InvokeAbortResult<ResultT>(
          make_cancelled_, AsyncAbortReason::kCancelled));
      return true;
    }
    if constexpr (kHasOwner) {
      if (!owner_.Alive()) {
        immediate_.emplace(detail::InvokeAbortResult<ResultT>(
            make_cancelled_, AsyncAbortReason::kOwnerDestroyed));
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool await_suspend(std::coroutine_handle<> awaiting) {
    OwnerT* live_owner = nullptr;
    if constexpr (kHasOwner) {
      live_owner = owner_.Get();
      if (live_owner == nullptr) {
        immediate_.emplace(detail::InvokeAbortResult<ResultT>(
            make_cancelled_, AsyncAbortReason::kOwnerDestroyed));
        return false;
      }
    }

    auto state = std::make_shared<SharedState>(awaiting, cancel_mode_,
                                               std::move(make_cancelled_));
    state->suspending = true;
    state_ = state;

    auto on_complete = [state](ResultT result) {
      // Keep SharedState alive on the stack even if clearing `op` destroys the
      // active `on_complete` closure mid-call.
      // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
      auto self = state;
      if (self->done) {
        return;
      }
      self->done = true;
      self->result.emplace(std::move(result));
      AsyncOp old_op = std::exchange(self->op, {});
      old_op = {};
      if (!self->suspending && !self->detached && self->awaiting) {
        const auto handle = std::exchange(self->awaiting, {});
        handle.resume();
      }
    };

    AsyncOp op = [&]() -> AsyncOp {
      if constexpr (kHasOwner) {
        return start_fn_(*live_owner, std::move(on_complete));
      } else {
        return start_fn_(std::move(on_complete));
      }
    }();

    if (state->done) {
      state->awaiting = {};
      state->suspending = false;
      return false;
    }

    state->op = std::move(op);
    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([state]() {
        // Keep SharedState alive on the stack across `inner.Cancel()`.
        // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
        auto self = state;
        if (self->done || self->detached) {
          return;
        }
        if (self->cancel_mode == AsyncCancelMode::kGracefulSettle) {
          if (self->cancel_requested) {
            return;
          }
          self->cancel_requested = true;
          AsyncOp inner = std::exchange(self->op, {});
          inner.Cancel();
          return;
        }
        self->done = true;
        self->result.emplace(detail::InvokeAbortResult<ResultT>(
            self->make_cancelled, AsyncAbortReason::kCancelled));
        AsyncOp inner = std::exchange(self->op, {});
        inner.Cancel();
        if (!self->suspending && !self->detached && self->awaiting) {
          const auto handle = std::exchange(self->awaiting, {});
          handle.resume();
        }
      });
    }

    state->suspending = false;
    if (state->done) {
      cancel_reg_.Reset();
      state->awaiting = {};
      return false;
    }
    return true;
  }

  [[nodiscard]] ResultT await_resume() {
    cancel_reg_.Reset();
    // Bind locals before checking: clang-tidy-19's
    // bugprone-unchecked-optional-access cannot track optionals through
    // pointer-member indirection (state_->result).
    if (state_ != nullptr) {
      auto& result = state_->result;
      if (result.has_value()) {
        return std::move(*result);
      }
    }
    if (immediate_.has_value()) {
      return std::move(*immediate_);
    }
    if (immediate_.has_value()) {
      return std::move(*immediate_);
    }
    if (state_ != nullptr) {
      return detail::InvokeAbortResult<ResultT>(state_->make_cancelled,
                                                AsyncAbortReason::kCancelled);
    }
    return detail::InvokeAbortResult<ResultT>(make_cancelled_,
                                              AsyncAbortReason::kCancelled);
  }

 private:
  struct SharedState {
    SharedState(std::coroutine_handle<> awaiting_in, AsyncCancelMode mode_in,
                CancelledFn make_cancelled_in)
        : awaiting(awaiting_in),
          cancel_mode(mode_in),
          make_cancelled(std::move(make_cancelled_in)) {}

    std::coroutine_handle<> awaiting{};
    AsyncOp op{};
    std::optional<ResultT> result{};
    AsyncCancelMode cancel_mode{AsyncCancelMode::kImmediate};
    bool suspending{false};
    bool done{false};
    bool detached{false};
    bool cancel_requested{false};
    CancelledFn make_cancelled;
  };

  [[no_unique_address]] OwnerStorage owner_{};
  StartFn start_fn_;
  CancelledFn make_cancelled_;
  CancelToken token_;
  AsyncCancelMode cancel_mode_{AsyncCancelMode::kImmediate};
  std::optional<ResultT> immediate_{};
  std::shared_ptr<SharedState> state_{};
  CancelToken::Registration cancel_reg_{};
};

// Simple awaiter for non-token-cancelled `AsyncOp` producers (teardown detach
// still cancels the underlying `AsyncOp`).
template <typename ResultT, typename StartFn>
[[nodiscard]] auto AwaitAsyncOp(StartFn&& start_fn) {
  return AsyncOpAwaiter<ResultT, std::decay_t<StartFn>>{
      std::forward<StartFn>(start_fn), detail::NoCancelFallback<ResultT>{}};
}

// Cancellation-aware awaiter for `AsyncOp` producers.
template <typename ResultT, typename StartFn, typename CancelledFn>
[[nodiscard]] auto AwaitAsyncOp(
    StartFn&& start_fn, CancelledFn&& make_cancelled, CancelToken token = {},
    AsyncCancelMode cancel_mode = AsyncCancelMode::kImmediate) {
  return AsyncOpAwaiter<ResultT, std::decay_t<StartFn>,
                        std::decay_t<CancelledFn>>{
      std::forward<StartFn>(start_fn),
      std::forward<CancelledFn>(make_cancelled), std::move(token), cancel_mode};
}

// Lifetime-guarded and cancellation-aware awaiter for `AsyncOp` producers
// anchored to a `WeakHandle<OwnerT>`.
template <typename ResultT, typename OwnerT, typename StartFn,
          typename CancelledFn>
[[nodiscard]] auto AwaitAsyncOp(
    WeakHandle<OwnerT> owner, StartFn&& start_fn, CancelledFn&& make_cancelled,
    CancelToken token = {},
    AsyncCancelMode cancel_mode = AsyncCancelMode::kImmediate) {
  return AsyncOpAwaiter<ResultT, std::decay_t<StartFn>,
                        std::decay_t<CancelledFn>, OwnerT>{
      std::move(owner), std::forward<StartFn>(start_fn),
      std::forward<CancelledFn>(make_cancelled), std::move(token), cancel_mode};
}

}  // namespace pike
