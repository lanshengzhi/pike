#include "pike/support/AsyncOpAwaiter.hpp"

#include <utility>

namespace pike::detail {

void DetachAsyncOpAwaiterState(std::shared_ptr<AsyncOpAwaiterStateBase> state,
                               CancelToken::Registration& cancel_reg) noexcept {
  cancel_reg.Reset();
  if (state != nullptr) {
    state->detached = true;
    state->awaiting = {};
    if (!state->done) {
      state->done = true;
      AsyncOp inner = std::exchange(state->op, {});
      inner.Cancel();
    }
  }
}

void CompleteAsyncOpAwaiterState(
    const std::shared_ptr<AsyncOpAwaiterStateBase>& state) noexcept {
  AsyncOp old_op = std::exchange(state->op, {});
  old_op = {};
  if (!state->suspending && !state->detached && state->awaiting) {
    const auto handle = std::exchange(state->awaiting, {});
    handle.resume();
  }
}

bool FinishAsyncOpAwaiterSuspend(
    const std::shared_ptr<AsyncOpAwaiterStateBase>& state, AsyncOp op,
    const CancelToken& token, CancelToken::Registration& cancel_reg) {
  if (state->done) {
    state->awaiting = {};
    state->suspending = false;
    return false;
  }

  state->op = std::move(op);
  if (token.CanBeCancelled()) {
    cancel_reg = token.OnCancel([state]() {
      // Keep AsyncOpAwaiterStateBase alive on the stack across
      // `inner.Cancel()`.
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
    cancel_reg.Reset();
    state->awaiting = {};
    return false;
  }
  return true;
}

}  // namespace pike::detail
