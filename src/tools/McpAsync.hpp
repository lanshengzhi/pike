#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Task.hpp"

#include <coroutine>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace pike::tools::detail {

// Completes a synchronous early-return AsyncOp on `loop` after invoking `cb`.
template <typename T, typename Callback>
[[nodiscard]] pike::AsyncOp CompleteNow(pike::EventLoop& loop, Callback& cb,
                                        T value) {
  const pike::OpId op = loop.CreateOp();
  if (auto done = std::move(cb)) {
    done(std::move(value));
  }
  loop.Complete(op);
  return pike::AsyncOp{.op = op};
}

// Coroutine awaiter wrapping any callback-based AsyncOp producer. Destroying
// the coroutine frame mid-flight cancels the underlying AsyncOp and ignores any
// subsequent completion callback.
template <typename T, typename StartFn>
class OpAwaiter {
 public:
  explicit OpAwaiter(StartFn start) : start_(std::move(start)) {}
  OpAwaiter(const OpAwaiter&) = delete;
  OpAwaiter& operator=(const OpAwaiter&) = delete;
  OpAwaiter(OpAwaiter&&) = delete;
  OpAwaiter& operator=(OpAwaiter&&) = delete;

  ~OpAwaiter() {
    if (state_) {
      state_->abandoned = true;
      state_->continuation = {};
    }
    op_.Cancel();
  }

  [[nodiscard]] bool await_ready() const noexcept { return false; }

  bool await_suspend(std::coroutine_handle<> h) {
    state_ = std::make_shared<State>();
    state_->continuation = h;
    auto st = state_;
    op_ = start_([st](T value) {
      if (st->abandoned) {
        return;
      }
      st->result.emplace(std::move(value));
      if (st->suspended) {
        auto cont = std::exchange(st->continuation, {});
        if (cont) {
          cont.resume();
        }
      }
    });
    if (state_->result.has_value()) {
      state_->continuation = {};
      return false;
    }
    state_->suspended = true;
    return true;
  }

  T await_resume() {
    op_ = {};
    if (!state_ || !state_->result.has_value()) {
      __builtin_trap();
    }
    return std::move(*state_->result);
  }

 private:
  struct State {
    std::coroutine_handle<> continuation{};
    std::optional<T> result{};
    bool suspended{false};
    bool abandoned{false};
  };

  StartFn start_;
  std::shared_ptr<State> state_{};
  pike::AsyncOp op_{};
};

template <typename T, typename StartFn>
[[nodiscard]] OpAwaiter<T, std::decay_t<StartFn>> AwaitOp(StartFn&& start) {
  return OpAwaiter<T, std::decay_t<StartFn>>{std::forward<StartFn>(start)};
}

// Runs `task` via `pike::StartTask` and bridges `.Cancel()` to destroy the
// coroutine frame (RAII-cancelling its active child op) and then deliver the
// cancellation result returned by `on_cancel()` to `on_complete`.
template <typename T, typename OnCancel>
[[nodiscard]] pike::AsyncOp LaunchCancelableTask(
    pike::EventLoop& loop, pike::Task<T> task,
    std::move_only_function<void(T)> on_complete, OnCancel&& on_cancel) {
  struct Bridge {
    std::move_only_function<void(T)> cb{};
    std::decay_t<OnCancel> cancel_fn;
    bool done{false};
    pike::AsyncOp inner{};
  };

  auto bridge = std::make_shared<Bridge>(Bridge{
      std::move(on_complete), std::forward<OnCancel>(on_cancel), false, {}});
  bridge->inner = pike::StartTask<T>(loop, std::move(task), [bridge](T result) {
    if (bridge->done) {
      return;
    }
    bridge->done = true;
    bridge->inner = {};
    if (auto cb = std::move(bridge->cb)) {
      cb(std::move(result));
    }
  });
  const pike::OpId op = bridge->inner.op;
  if (bridge->done) {
    return pike::AsyncOp{.op = op};
  }
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [bridge]() {
            if (bridge->done) {
              return;
            }
            bridge->done = true;
            auto inner = std::exchange(bridge->inner, {});
            inner.Cancel();
            auto cb = std::move(bridge->cb);
            using CancelRet = std::invoke_result_t<decltype(bridge->cancel_fn)>;
            if constexpr (std::is_same_v<CancelRet, std::optional<T>>) {
              if (auto val = bridge->cancel_fn(); cb && val.has_value()) {
                cb(std::move(*val));
              }
            } else {
              T val = bridge->cancel_fn();
              if (cb) {
                cb(std::move(val));
              }
            }
          },
  };
}

}  // namespace pike::tools::detail
