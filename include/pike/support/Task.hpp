#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <coroutine>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike {

template <typename T = Status>
class [[nodiscard]] Task;

namespace detail {

template <typename Promise>
struct TaskFinalAwaiter {
  [[nodiscard]] bool await_ready() const noexcept { return false; }

  std::coroutine_handle<> await_suspend(
      std::coroutine_handle<Promise> handle) noexcept {
    return handle.promise().continuation;
  }

  void await_resume() const noexcept {}
};

}  // namespace detail

// Single-threaded, lazy C++23 coroutine compiled with `-fno-exceptions`
// (ADR-0014).
//
// Uses symmetric transfer at both suspension and `final_suspend` so arbitrarily
// deep `co_await` chains run in O(1) C++ stack space. Destroying an unfinished
// `Task` destroys its coroutine frame and active awaiter, cancelling underlying
// timers and `AsyncOp`s via RAII.
template <typename T>
class [[nodiscard]] Task {
 public:
  struct promise_type {  // NOLINT(readability-identifier-naming)
    std::coroutine_handle<> continuation{std::noop_coroutine()};
    std::optional<T> result{};

    Task get_return_object() noexcept {
      return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    [[nodiscard]] std::suspend_always initial_suspend() const noexcept {
      return {};
    }

    [[nodiscard]] detail::TaskFinalAwaiter<promise_type> final_suspend()
        const noexcept {
      return {};
    }

    template <typename U>
      requires std::convertible_to<U, T>
    void return_value(U&& value) {
      result.emplace(std::forward<U>(value));
    }

    void unhandled_exception() noexcept { __builtin_trap(); }
  };

  using handle_type =  // NOLINT(readability-identifier-naming)
      std::coroutine_handle<promise_type>;

  struct Awaiter {
    handle_type coro{};

    [[nodiscard]] bool await_ready() const noexcept {
      return !coro || coro.done();
    }

    std::coroutine_handle<> await_suspend(
        std::coroutine_handle<> awaiting) noexcept {
      coro.promise().continuation = awaiting;
      return coro;
    }

    T await_resume() {
      if (!coro || !coro.promise().result.has_value()) {
        __builtin_trap();
      }
      return std::move(*coro.promise().result);
    }
  };

  Task() noexcept = default;
  explicit Task(handle_type handle) noexcept : handle_(handle) {}

  ~Task() {
    if (handle_) {
      handle_.destroy();
    }
  }

  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  Task(Task&& other) noexcept
      : handle_(std::exchange(other.handle_, nullptr)) {}

  Task& operator=(Task&& other) noexcept {
    if (this != &other) {
      if (handle_) {
        handle_.destroy();
      }
      handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
  }

  [[nodiscard]] bool Valid() const noexcept { return handle_ != nullptr; }
  [[nodiscard]] bool Done() const noexcept {
    return !handle_ || handle_.done();
  }

  Awaiter operator co_await() && noexcept { return Awaiter{handle_}; }
  Awaiter operator co_await() & noexcept { return Awaiter{handle_}; }

 private:
  handle_type handle_{nullptr};
};

template <>
class [[nodiscard]] Task<void> {
 public:
  struct promise_type {  // NOLINT(readability-identifier-naming)
    std::coroutine_handle<> continuation{std::noop_coroutine()};

    Task<void> get_return_object() noexcept {
      return Task<void>{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    [[nodiscard]] std::suspend_always initial_suspend() const noexcept {
      return {};
    }

    [[nodiscard]] detail::TaskFinalAwaiter<promise_type> final_suspend()
        const noexcept {
      return {};
    }

    void return_void() const noexcept {}

    void unhandled_exception() noexcept { __builtin_trap(); }
  };

  using handle_type =  // NOLINT(readability-identifier-naming)
      std::coroutine_handle<promise_type>;

  struct Awaiter {
    handle_type coro{};

    [[nodiscard]] bool await_ready() const noexcept {
      return !coro || coro.done();
    }

    std::coroutine_handle<> await_suspend(
        std::coroutine_handle<> awaiting) noexcept {
      coro.promise().continuation = awaiting;
      return coro;
    }

    void await_resume() const noexcept {}
  };

  Task() noexcept = default;
  explicit Task(handle_type handle) noexcept : handle_(handle) {}

  ~Task() {
    if (handle_) {
      handle_.destroy();
    }
  }

  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  Task(Task&& other) noexcept
      : handle_(std::exchange(other.handle_, nullptr)) {}

  Task& operator=(Task&& other) noexcept {
    if (this != &other) {
      if (handle_) {
        handle_.destroy();
      }
      handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
  }

  [[nodiscard]] bool Valid() const noexcept { return handle_ != nullptr; }
  [[nodiscard]] bool Done() const noexcept {
    return !handle_ || handle_.done();
  }

  Awaiter operator co_await() && noexcept { return Awaiter{handle_}; }
  Awaiter operator co_await() & noexcept { return Awaiter{handle_}; }

 private:
  handle_type handle_{nullptr};
};

namespace detail {

class SleepAwaiter {
 public:
  SleepAwaiter(EventLoop& loop, EventLoop::Milliseconds delay,
               CancelToken token) noexcept
      : loop_(loop), delay_(delay), token_(std::move(token)) {}

  ~SleepAwaiter() {
    cancel_reg_.Reset();
    if (timer_id_ != 0) {
      (void)loop_.CancelTimer(timer_id_);
      timer_id_ = 0;
    }
  }

  SleepAwaiter(const SleepAwaiter&) = delete;
  SleepAwaiter& operator=(const SleepAwaiter&) = delete;
  SleepAwaiter(SleepAwaiter&&) = delete;
  SleepAwaiter& operator=(SleepAwaiter&&) = delete;

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled()) {
      cancelled_ = true;
      return true;
    }
    return false;
  }

  void await_suspend(std::coroutine_handle<> awaiting) {
    continuation_ = awaiting;
    timer_id_ = loop_.ScheduleTimerAfter(delay_, [this]() {
      timer_id_ = 0;
      cancel_reg_.Reset();
      continuation_.resume();
    });
    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([this]() {
        cancelled_ = true;
        if (timer_id_ != 0) {
          (void)loop_.CancelTimer(timer_id_);
          timer_id_ = 0;
        }
        timer_id_ =
            loop_.ScheduleTimerAfter(EventLoop::Milliseconds{0}, [this]() {
              timer_id_ = 0;
              continuation_.resume();
            });
      });
    }
  }

  [[nodiscard]] Status await_resume() {
    cancel_reg_.Reset();
    if (cancelled_ || token_.IsCancelled()) {
      return Fail(ErrorCode::kCancelled, "sleep cancelled");
    }
    return Ok();
  }

 private:
  EventLoop& loop_;
  EventLoop::Milliseconds delay_;
  CancelToken token_;
  OpId timer_id_{0};
  CancelToken::Registration cancel_reg_{};
  std::coroutine_handle<> continuation_{};
  bool cancelled_{false};
};

template <typename T>
using NonVoidTaskResult =
    std::conditional_t<std::is_void_v<T>, std::monostate, T>;

struct WhenAllCounter {
  std::size_t remaining{0};
  std::coroutine_handle<> continuation{std::noop_coroutine()};
};

class WhenAllBranch {
 public:
  struct promise_type {  // NOLINT(readability-identifier-naming)
    WhenAllCounter* counter{nullptr};

    WhenAllBranch get_return_object() noexcept {
      return WhenAllBranch{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    [[nodiscard]] std::suspend_always initial_suspend() const noexcept {
      return {};
    }

    struct FinalAwaiter {
      [[nodiscard]] bool await_ready() const noexcept { return false; }

      std::coroutine_handle<> await_suspend(
          std::coroutine_handle<promise_type> handle) noexcept {
        WhenAllCounter* c = handle.promise().counter;
        if (c != nullptr && --c->remaining == 0) {
          return c->continuation;
        }
        return std::noop_coroutine();
      }

      void await_resume() const noexcept {}
    };

    [[nodiscard]] FinalAwaiter final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    void unhandled_exception() noexcept { __builtin_trap(); }
  };

  using handle_type =  // NOLINT(readability-identifier-naming)
      std::coroutine_handle<promise_type>;

  WhenAllBranch() noexcept = default;
  explicit WhenAllBranch(handle_type handle) noexcept : handle_(handle) {}

  ~WhenAllBranch() {
    if (handle_) {
      handle_.destroy();
    }
  }

  WhenAllBranch(const WhenAllBranch&) = delete;
  WhenAllBranch& operator=(const WhenAllBranch&) = delete;

  WhenAllBranch(WhenAllBranch&& other) noexcept
      : handle_(std::exchange(other.handle_, nullptr)) {}

  WhenAllBranch& operator=(WhenAllBranch&& other) noexcept {
    if (this != &other) {
      if (handle_) {
        handle_.destroy();
      }
      handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
  }

  void Start(WhenAllCounter& counter) noexcept {
    handle_.promise().counter = &counter;
    handle_.resume();
  }

 private:
  handle_type handle_{nullptr};
};

template <typename T>
WhenAllBranch MakeWhenAllBranch(Task<T> task,
                                std::optional<NonVoidTaskResult<T>>& slot) {
  if constexpr (std::is_void_v<T>) {
    co_await std::move(task);
    slot.emplace(std::monostate{});
  } else {
    slot.emplace(co_await std::move(task));
  }
}

template <typename... Ts>
class WhenAllTupleAwaiter {
 public:
  using ResultTuple = std::tuple<NonVoidTaskResult<Ts>...>;

  explicit WhenAllTupleAwaiter(Task<Ts>&&... tasks)
      : branches_(MakeBranches(std::index_sequence_for<Ts...>{},
                               std::move(tasks)...)) {}

  [[nodiscard]] bool await_ready() const noexcept { return sizeof...(Ts) == 0; }

  bool await_suspend(std::coroutine_handle<> awaiting) noexcept {
    counter_.continuation = awaiting;
    counter_.remaining = sizeof...(Ts) + 1;
    StartAll(std::index_sequence_for<Ts...>{});
    return --counter_.remaining != 0;
  }

  ResultTuple await_resume() {
    return TakeResults(std::index_sequence_for<Ts...>{});
  }

 private:
  template <std::size_t... Is>
  std::array<WhenAllBranch, sizeof...(Ts)> MakeBranches(
      std::index_sequence<Is...>, Task<Ts>&&... tasks) {
    return {MakeWhenAllBranch(std::move(tasks), std::get<Is>(slots_))...};
  }

  template <std::size_t... Is>
  void StartAll(std::index_sequence<Is...>) noexcept {
    (branches_[Is].Start(counter_), ...);
  }

  template <std::size_t... Is>
  ResultTuple TakeResults(std::index_sequence<Is...>) {
    return ResultTuple{std::move(*std::get<Is>(slots_))...};
  }

  WhenAllCounter counter_{};
  std::tuple<std::optional<NonVoidTaskResult<Ts>>...> slots_{};
  std::array<WhenAllBranch, sizeof...(Ts)> branches_{};
};

template <typename T>
class WhenAllVectorAwaiter {
 public:
  explicit WhenAllVectorAwaiter(std::vector<Task<T>> tasks)
      : slots_(tasks.size()) {
    branches_.reserve(tasks.size());
    for (std::size_t i = 0; i < tasks.size(); ++i) {
      branches_.push_back(MakeWhenAllBranch(std::move(tasks[i]), slots_[i]));
    }
  }

  [[nodiscard]] bool await_ready() const noexcept { return branches_.empty(); }

  bool await_suspend(std::coroutine_handle<> awaiting) noexcept {
    counter_.continuation = awaiting;
    counter_.remaining = branches_.size() + 1;
    for (WhenAllBranch& branch : branches_) {
      branch.Start(counter_);
    }
    return --counter_.remaining != 0;
  }

  std::vector<NonVoidTaskResult<T>> await_resume() {
    std::vector<NonVoidTaskResult<T>> out;
    out.reserve(slots_.size());
    for (auto& slot : slots_) {
      if (slot.has_value()) {
        out.push_back(std::move(*slot));
      }
    }
    return out;
  }

 private:
  WhenAllCounter counter_{};
  std::vector<std::optional<NonVoidTaskResult<T>>> slots_{};
  std::vector<WhenAllBranch> branches_{};
};

struct DetachedTaskDriver {
  struct State {
    EventLoop& loop;
    OpId op{0};
    std::coroutine_handle<> handle{};
    std::move_only_function<void()> deliver{};
    bool running{false};
    bool done{false};
    bool cancel_after_run{false};

    explicit State(EventLoop& loop_ref, OpId op_id) noexcept
        : loop(loop_ref), op(op_id) {}
  };

  struct promise_type {  // NOLINT(readability-identifier-naming)
    std::shared_ptr<State> state{};

    DetachedTaskDriver get_return_object() noexcept {
      return DetachedTaskDriver{
          std::coroutine_handle<promise_type>::from_promise(*this)};
    }

    [[nodiscard]] std::suspend_always initial_suspend() const noexcept {
      return {};
    }

    struct FinalAwaiter {
      [[nodiscard]] bool await_ready() const noexcept { return false; }

      std::coroutine_handle<> await_suspend(
          std::coroutine_handle<promise_type> h) noexcept {
        std::shared_ptr<State> st = std::move(h.promise().state);
        h.destroy();
        if (st && !st->done) {
          st->done = true;
          st->handle = {};
          if (auto fn = std::move(st->deliver)) {
            fn();
          }
          st->loop.Complete(st->op);
        }
        return std::noop_coroutine();
      }

      void await_resume() const noexcept {}
    };

    [[nodiscard]] FinalAwaiter final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    void unhandled_exception() noexcept { __builtin_trap(); }
  };

  std::coroutine_handle<promise_type> handle{};
};

template <typename T>
DetachedTaskDriver MakeDetachedTaskDriver(
    Task<T> task, std::shared_ptr<DetachedTaskDriver::State> state,
    std::move_only_function<void(T)> on_complete) {
  if (on_complete) {
    T value = co_await std::move(task);
    state->deliver = [cb = std::move(on_complete),
                      val = std::move(value)]() mutable { cb(std::move(val)); };
  } else {
    (void)co_await std::move(task);
  }
}

inline DetachedTaskDriver MakeDetachedVoidTaskDriver(
    Task<void> task, std::shared_ptr<DetachedTaskDriver::State> state,
    std::move_only_function<void()> on_complete) {
  co_await std::move(task);
  state->deliver = std::move(on_complete);
}

inline AsyncOp LaunchDetachedDriver(
    DetachedTaskDriver driver,
    std::shared_ptr<DetachedTaskDriver::State> state) {
  driver.handle.promise().state = state;
  state->handle = driver.handle;
  state->running = true;
  driver.handle.resume();
  state->running = false;

  if (state->done) {
    return AsyncOp{.op = state->op};
  }
  if (state->cancel_after_run) {
    state->done = true;
    auto h = std::exchange(state->handle, {});
    if (h) {
      h.destroy();
    }
    state->loop.Complete(state->op);
    return AsyncOp{.op = state->op};
  }

  const OpId op = state->op;
  return AsyncOp{
      .op = op,
      .cancel =
          [st = std::move(state)]() {
            if (st->done) {
              return;
            }
            if (st->running) {
              st->cancel_after_run = true;
              return;
            }
            st->done = true;
            st->deliver = {};
            auto h = std::exchange(st->handle, {});
            if (h) {
              h.destroy();
            }
            st->loop.Complete(st->op);
          },
  };
}

}  // namespace detail

// Suspends on `loop` for `delay`, returning `ErrorCode::kCancelled` early when
// `token` is triggered. Destroying the returned `Task` while suspended cancels
// the underlying `EventLoop` timer immediately.
inline Task<Status> Sleep(EventLoop& loop, EventLoop::Milliseconds delay,
                          CancelToken token = {}) {
  co_return co_await detail::SleepAwaiter{loop, delay, std::move(token)};
}

// Runs multiple `Task`s concurrently on the single-threaded reactor and
// resolves once all complete. Destroying the `WhenAll` `Task` before completion
// destroys all unfinished child frames in place.
template <typename... Ts>
Task<std::tuple<detail::NonVoidTaskResult<Ts>...>> WhenAll(Task<Ts>... tasks) {
  co_return co_await detail::WhenAllTupleAwaiter<Ts...>{std::move(tasks)...};
}

template <typename T>
  requires(!std::is_void_v<T>)
Task<std::vector<T>> WhenAll(std::vector<Task<T>> tasks) {
  co_return co_await detail::WhenAllVectorAwaiter<T>{std::move(tasks)};
}

inline Task<void> WhenAll(std::vector<Task<void>> tasks) {
  (void)co_await detail::WhenAllVectorAwaiter<void>{std::move(tasks)};
}

// Starts `task` on `loop` without blocking (`RunUntil` is never called) and
// returns a cancellable `AsyncOp` whose `op` completes on `loop` when `task`
// finishes or is cancelled.
template <typename T>
  requires(!std::is_void_v<T>)
[[nodiscard]] AsyncOp StartTask(
    EventLoop& loop, Task<T> task,
    std::type_identity_t<std::move_only_function<void(T)>> on_complete = {}) {
  const OpId op = loop.CreateOp();
  auto state = std::make_shared<detail::DetachedTaskDriver::State>(loop, op);
  detail::DetachedTaskDriver driver = detail::MakeDetachedTaskDriver<T>(
      std::move(task), state, std::move(on_complete));
  return detail::LaunchDetachedDriver(driver, std::move(state));
}

[[nodiscard]] inline AsyncOp StartTask(
    EventLoop& loop, Task<void> task,
    std::move_only_function<void()> on_complete = {}) {
  const OpId op = loop.CreateOp();
  auto state = std::make_shared<detail::DetachedTaskDriver::State>(loop, op);
  detail::DetachedTaskDriver driver = detail::MakeDetachedVoidTaskDriver(
      std::move(task), state, std::move(on_complete));
  return detail::LaunchDetachedDriver(driver, std::move(state));
}

}  // namespace pike
