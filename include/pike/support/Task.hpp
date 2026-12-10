#pragma once

#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/ScopedLoopTimer.hpp"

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

struct DetachedTaskExecutionState {
  EventLoop& loop;
  OpId op{0};
  std::weak_ptr<DetachedTaskExecutionState> self_weak{};
  std::coroutine_handle<> handle{};
  std::move_only_function<void()> deliver{};
  OpId defer_destroy_timer{0};
  bool in_initial_launch{false};
  bool in_coro{false};
  bool done{false};
  bool op_completed{false};
  bool cancel_requested{false};

  explicit DetachedTaskExecutionState(EventLoop& loop_ref, OpId op_id) noexcept
      : loop(loop_ref), op(op_id) {}

  void CompleteOpOnce() noexcept {
    if (!op_completed && op != 0) {
      op_completed = true;
      loop.Complete(op);
    }
  }

  void OnSuspendPoint() {
    in_coro = false;
    if (cancel_requested && !done && !in_initial_launch &&
        defer_destroy_timer == 0) {
      if (auto self = self_weak.lock()) {
        defer_destroy_timer = loop.ScheduleTimerAfter(
            EventLoop::Milliseconds{0}, [st = std::move(self)]() {
              st->defer_destroy_timer = 0;
              if (!st->done && !st->in_coro) {
                st->done = true;
                st->deliver = {};
                auto h = std::exchange(st->handle, {});
                if (h) {
                  h.destroy();
                }
                st->CompleteOpOnce();
              }
            });
      }
    }
  }
};

template <typename>
struct IsPikeTask : std::false_type {};

template <typename U>
struct IsPikeTask<Task<U>> : std::true_type {};

template <typename AwaiterStorage>
struct TrackedLeafAwaiter {
  AwaiterStorage inner;
  DetachedTaskExecutionState* exec_state{nullptr};

  [[nodiscard]] auto await_ready() -> decltype(inner.await_ready()) {
    return inner.await_ready();
  }

  auto await_suspend(std::coroutine_handle<> awaiting)
      -> decltype(inner.await_suspend(awaiting)) {
    std::shared_ptr<DetachedTaskExecutionState> st =
        exec_state != nullptr ? exec_state->self_weak.lock() : nullptr;
    using SuspendResult = decltype(inner.await_suspend(awaiting));
    if constexpr (std::is_void_v<SuspendResult>) {
      inner.await_suspend(awaiting);
      if (st) {
        st->OnSuspendPoint();
      }
    } else if constexpr (std::is_same_v<SuspendResult, bool>) {
      const bool suspended = inner.await_suspend(awaiting);
      if (st) {
        if (suspended) {
          st->OnSuspendPoint();
        } else {
          st->in_coro = true;
        }
      }
      return suspended;
    } else {
      std::coroutine_handle<> next = inner.await_suspend(awaiting);
      if (st && next == std::noop_coroutine()) {
        st->OnSuspendPoint();
      }
      return next;
    }
  }

  auto await_resume() -> decltype(inner.await_resume()) {
    if (exec_state != nullptr) {
      exec_state->in_coro = true;
    }
    return inner.await_resume();
  }
};

template <typename WhenAllStorage>
struct TrackedWhenAllAwaiter {
  WhenAllStorage inner;

  [[nodiscard]] bool await_ready() const noexcept {
    return inner.await_ready();
  }

  bool await_suspend(std::coroutine_handle<> awaiting) noexcept {
    return inner.await_suspend(awaiting);
  }

  auto await_resume() -> decltype(inner.await_resume()) {
    if (inner.ExecState() != nullptr) {
      inner.ExecState()->in_coro = true;
    }
    return inner.await_resume();
  }
};

template <typename Expr>
decltype(auto) TransformTaskAwaitable(DetachedTaskExecutionState* exec_state,
                                      Expr&& expr) {
  using Decayed = std::remove_cvref_t<Expr>;
  if constexpr (IsPikeTask<Decayed>::value) {
    expr.SetExecState(exec_state);
    return std::forward<Expr>(expr).operator co_await();
  } else if constexpr (requires(Expr& e, DetachedTaskExecutionState* s) {
                         e.SetExecState(s);
                         e.ExecState();
                       }) {
    expr.SetExecState(exec_state);
    return TrackedWhenAllAwaiter<Expr&&>{std::forward<Expr>(expr)};
  } else if constexpr (requires {
                         std::forward<Expr>(expr).operator co_await();
                       }) {
    using ObtainedAwaiter =
        decltype(std::forward<Expr>(expr).operator co_await());
    return TrackedLeafAwaiter<ObtainedAwaiter>{
        std::forward<Expr>(expr).operator co_await(), exec_state};
  } else {
    return TrackedLeafAwaiter<Expr&&>{std::forward<Expr>(expr), exec_state};
  }
}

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

// Single-threaded, lazy C++23 coroutine compiled with `-fno-exceptions`.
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
    detail::DetachedTaskExecutionState* exec_state{nullptr};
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

    template <typename Expr>
    decltype(auto) await_transform(Expr&& expr) {
      return detail::TransformTaskAwaitable(exec_state,
                                            std::forward<Expr>(expr));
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
      if (!coro) {
        __builtin_trap();
      }
      // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access
      // cannot track optionals through nested member calls, and
      // __builtin_trap() is not modeled as noreturn.
      auto& result = coro.promise().result;
      if (!result.has_value()) {
        __builtin_trap();
      }
      return std::move(*result);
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

  void SetExecState(detail::DetachedTaskExecutionState* state) noexcept {
    if (handle_) {
      handle_.promise().exec_state = state;
    }
  }

 private:
  handle_type handle_{nullptr};
};

template <>
class [[nodiscard]] Task<void> {
 public:
  struct promise_type {  // NOLINT(readability-identifier-naming)
    std::coroutine_handle<> continuation{std::noop_coroutine()};
    detail::DetachedTaskExecutionState* exec_state{nullptr};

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

    template <typename Expr>
    decltype(auto) await_transform(Expr&& expr) {
      return detail::TransformTaskAwaitable(exec_state,
                                            std::forward<Expr>(expr));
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

  void SetExecState(detail::DetachedTaskExecutionState* state) noexcept {
    if (handle_) {
      handle_.promise().exec_state = state;
    }
  }

 private:
  handle_type handle_{nullptr};
};

namespace detail {

class SleepAwaiter {
 public:
  SleepAwaiter(EventLoop& loop, EventLoop::Milliseconds delay,
               CancelToken token) noexcept
      : delay_(delay), token_(std::move(token)), timer_(loop) {}

  ~SleepAwaiter() {
    cancel_reg_.Reset();
    timer_.Reset();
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
    timer_.ScheduleAfter(delay_, [this]() {
      cancel_reg_.Reset();
      continuation_.resume();
    });
    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([this]() {
        cancelled_ = true;
        timer_.ScheduleAfter(EventLoop::Milliseconds{0},
                             [this]() { continuation_.resume(); });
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
  EventLoop::Milliseconds delay_;
  CancelToken token_;
  std::coroutine_handle<> continuation_{};
  bool cancelled_{false};
  ScopedLoopTimer timer_;
  CancelToken::Registration cancel_reg_{};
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
    DetachedTaskExecutionState* exec_state{nullptr};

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

    template <typename U>
    typename Task<U>::Awaiter await_transform(Task<U>&& task) noexcept {
      task.SetExecState(exec_state);
      return std::move(task).operator co_await();
    }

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

  void Start(WhenAllCounter& counter,
             DetachedTaskExecutionState* exec_state) noexcept {
    if (exec_state != nullptr) {
      exec_state->in_coro = true;
    }
    handle_.promise().counter = &counter;
    handle_.promise().exec_state = exec_state;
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

  void SetExecState(DetachedTaskExecutionState* state) noexcept {
    exec_state_ = state;
  }

  [[nodiscard]] DetachedTaskExecutionState* ExecState() const noexcept {
    return exec_state_;
  }

  [[nodiscard]] bool await_ready() const noexcept { return sizeof...(Ts) == 0; }

  bool await_suspend(std::coroutine_handle<> awaiting) noexcept {
    std::shared_ptr<DetachedTaskExecutionState> st =
        exec_state_ != nullptr ? exec_state_->self_weak.lock() : nullptr;
    counter_.continuation = awaiting;
    counter_.remaining = sizeof...(Ts) + 1;
    StartAll(std::index_sequence_for<Ts...>{});
    const bool suspended = (--counter_.remaining != 0);
    if (st) {
      if (suspended) {
        st->OnSuspendPoint();
      } else {
        st->in_coro = true;
      }
    }
    return suspended;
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
    (branches_[Is].Start(counter_, exec_state_), ...);
  }

  template <std::size_t... Is>
  ResultTuple TakeResults(std::index_sequence<Is...>) {
    return ResultTuple{std::move(*std::get<Is>(slots_))...};
  }

  DetachedTaskExecutionState* exec_state_{nullptr};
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

  void SetExecState(DetachedTaskExecutionState* state) noexcept {
    exec_state_ = state;
  }

  [[nodiscard]] DetachedTaskExecutionState* ExecState() const noexcept {
    return exec_state_;
  }

  [[nodiscard]] bool await_ready() const noexcept { return branches_.empty(); }

  bool await_suspend(std::coroutine_handle<> awaiting) noexcept {
    std::shared_ptr<DetachedTaskExecutionState> st =
        exec_state_ != nullptr ? exec_state_->self_weak.lock() : nullptr;
    counter_.continuation = awaiting;
    counter_.remaining = branches_.size() + 1;
    for (WhenAllBranch& branch : branches_) {
      branch.Start(counter_, exec_state_);
    }
    const bool suspended = (--counter_.remaining != 0);
    if (st) {
      if (suspended) {
        st->OnSuspendPoint();
      } else {
        st->in_coro = true;
      }
    }
    return suspended;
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
  DetachedTaskExecutionState* exec_state_{nullptr};
  WhenAllCounter counter_{};
  std::vector<std::optional<NonVoidTaskResult<T>>> slots_{};
  std::vector<WhenAllBranch> branches_{};
};

struct DetachedTaskDriver {
  using State = DetachedTaskExecutionState;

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
        if (st) {
          st->in_coro = false;
          if (st->defer_destroy_timer != 0) {
            (void)st->loop.CancelTimer(st->defer_destroy_timer);
            st->defer_destroy_timer = 0;
          }
          st->handle = {};
        }
        h.destroy();
        if (st && !st->done) {
          st->done = true;
          if (!st->cancel_requested) {
            if (auto fn = std::move(st->deliver)) {
              fn();
            }
          }
          st->CompleteOpOnce();
        }
        return std::noop_coroutine();
      }

      void await_resume() const noexcept {}
    };

    [[nodiscard]] FinalAwaiter final_suspend() const noexcept { return {}; }

    template <typename U>
    typename Task<U>::Awaiter await_transform(Task<U>&& task) noexcept {
      task.SetExecState(state.get());
      return std::move(task).operator co_await();
    }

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
    if (!state->cancel_requested) {
      state->deliver = [cb = std::move(on_complete),
                        val = std::move(value)]() mutable {
        cb(std::move(val));
      };
    }
  } else {
    (void)co_await std::move(task);
  }
}

inline DetachedTaskDriver MakeDetachedVoidTaskDriver(
    Task<void> task, std::shared_ptr<DetachedTaskDriver::State> state,
    std::move_only_function<void()> on_complete) {
  co_await std::move(task);
  if (!state->cancel_requested) {
    state->deliver = std::move(on_complete);
  }
}

inline AsyncOp LaunchDetachedDriver(
    DetachedTaskDriver driver,
    std::shared_ptr<DetachedTaskDriver::State> state) {
  state->self_weak = state;
  driver.handle.promise().state = state;
  state->handle = driver.handle;
  state->in_initial_launch = true;
  state->in_coro = true;
  driver.handle.resume();
  state->in_initial_launch = false;
  state->in_coro = false;

  if (state->done) {
    return AsyncOp{.op = state->op};
  }
  if (state->cancel_requested) {
    if (state->defer_destroy_timer != 0) {
      (void)state->loop.CancelTimer(state->defer_destroy_timer);
      state->defer_destroy_timer = 0;
    }
    state->done = true;
    state->deliver = {};
    auto h = std::exchange(state->handle, {});
    if (h) {
      h.destroy();
    }
    state->CompleteOpOnce();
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
            st->cancel_requested = true;
            st->deliver = {};
            if (st->in_coro) {
              // Coroutine frame is actively executing on the C++ call stack:
              // never call h.destroy() inline. FinalAwaiter (on co_return) or
              // OnSuspendPoint / LaunchDetachedDriver (on re-suspension) will
              // destroy the frame once execution leaves the coroutine stack.
              st->CompleteOpOnce();
              return;
            }
            if (st->defer_destroy_timer != 0) {
              (void)st->loop.CancelTimer(st->defer_destroy_timer);
              st->defer_destroy_timer = 0;
            }
            st->done = true;
            auto h = std::exchange(st->handle, {});
            if (h) {
              h.destroy();
            }
            st->CompleteOpOnce();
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
