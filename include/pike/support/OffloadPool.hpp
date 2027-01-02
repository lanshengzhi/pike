#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace pike {

// Bounded work-stealing queue for parallel CPU/filesystem fan-out driven via
// `OffloadPool::RunParallelSlices`. Threading primitives stay confined to
// `OffloadPool.cpp`.
class ParallelWorkQueue {
 public:
  ParallelWorkQueue();
  ~ParallelWorkQueue();

  ParallelWorkQueue(const ParallelWorkQueue&) = delete;
  ParallelWorkQueue& operator=(const ParallelWorkQueue&) = delete;
  ParallelWorkQueue(ParallelWorkQueue&&) = delete;
  ParallelWorkQueue& operator=(ParallelWorkQueue&&) = delete;

  void PushInitial(std::shared_ptr<void> item);
  void MaybeSpill(std::vector<std::shared_ptr<void>>& local_stack);
  bool PopInitialOrWait(std::shared_ptr<void>& out_item, bool& holding_busy);
  void RequestStop();
  void RequestCancel();
  [[nodiscard]] bool ShouldStop() const noexcept;
  [[nodiscard]] bool WasCancelled() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

namespace detail {

struct OffloadJobTicket {
  std::atomic<bool> abandoned{false};
  bool owns_inputs{false};
};

template <typename T>
struct IsPikeExpected : std::false_type {};

template <typename V>
struct IsPikeExpected<std::expected<V, Error>> : std::true_type {};

template <typename V>
struct IsPikeExpected<Result<V>> : std::true_type {};

}  // namespace detail

// Controlled background worker pool attached to `EventLoop` via Linux
// `eventfd`.
//
// Executes pure value computations off-thread (or deterministically with zero
// threads in `CreateInline` mode) and resumes awaiting coroutines on the
// owning `EventLoop` thread when `eventfd` signals readiness.
class OffloadPool {
 public:
  // Creates a worker pool with `num_threads` OS threads (when `num_threads ==
  // 0`, behaves identically to `CreateInline`).
  [[nodiscard]] static Result<std::unique_ptr<OffloadPool>> Create(
      EventLoop& loop, std::size_t num_threads = 2);

  // Deterministic zero-thread execution mode for unit tests: jobs still round-
  // trip through `eventfd` readiness on `loop` without spawning OS threads.
  [[nodiscard]] static Result<std::unique_ptr<OffloadPool>> CreateInline(
      EventLoop& loop);

  ~OffloadPool();

  OffloadPool(const OffloadPool&) = delete;
  OffloadPool& operator=(const OffloadPool&) = delete;
  OffloadPool(OffloadPool&&) = delete;
  OffloadPool& operator=(OffloadPool&&) = delete;

  [[nodiscard]] bool IsInline() const noexcept;
  [[nodiscard]] std::size_t ThreadCount() const noexcept;

  // Executes `fn(worker_id, worker_count)` across up to `max_workers` bounded
  // worker threads (respecting `BuildWorkerSignalMask()` and joining before
  // return). Intended for CPU/file-scan fan-out inside an offloaded task.
  static void RunParallelSlices(
      std::size_t max_workers, std::size_t item_count,
      const std::function<void(std::size_t worker_id,
                               std::size_t worker_count)>& fn);

  // Schedules `work` on the pool and resumes the awaiting coroutine on `loop`'s
  // thread with the computed result.
  //
  // - If the awaiting `Task` is destroyed before completion, unstarted jobs are
  //   skipped and in-flight completions are discarded without resuming the
  //   destroyed coroutine frame.
  // - When `Fn` returns `Status` or `Result<U>`, triggering `token` cancels any
  //   unstarted job and resolves early on `loop` with `ErrorCode::kCancelled`.
  template <typename Fn>
  Task<std::invoke_result_t<Fn&>> Run(Fn work, CancelToken token = {}) {
    using R = std::invoke_result_t<Fn&>;
    co_return co_await RunAwaiter<R, Fn>{*this, std::move(work),
                                         std::move(token)};
  }

  // For potentially blocking reads. The closure must own everything it uses
  // and may outlive the pool after cancellation. Even inline pools run these
  // jobs on workers, so a stalled filesystem cannot stop the loop.
  template <typename Fn>
    requires detail::IsPikeExpected<std::invoke_result_t<Fn&>>::value
  Task<std::invoke_result_t<Fn&>> RunOwned(Fn work, CancelToken token) {
    using R = std::invoke_result_t<Fn&>;
    if (IsInline() && !read_pool_) {
      auto pool = Create(Loop());
      if (!pool) co_return std::unexpected(pool.error());
      read_pool_ = std::move(*pool);
    }
    auto& pool = read_pool_ ? *read_pool_ : *this;
    co_return co_await RunAwaiter<R, Fn>{pool, std::move(work),
                                         std::move(token), true};
  }

  // Runs `work` for operations whose effect has an atomic publication point
  // (such as file replacement). Unlike Run(), cancelling `token` never
  // abandons the pool job or treats job abandonment as proof of cancellation:
  // `work` observes `token` itself (cleaning up before publication) and its
  // result is awaited. Only when `token` has been cancelled and the worker has
  // still not completed after `settle_timeout` does the coroutine resume with
  // ErrorCode::kTimeout (an unknown outcome). Late worker completions after
  // timeout or coroutine teardown are ignored safely and never resume the
  // coroutine a second time. If `token` is already cancelled before submission,
  // `work` never runs and the coroutine resumes with ErrorCode::kCancelled;
  // if a stopping pool rejects submission before it runs, it resumes with
  // ErrorCode::kIoError. As with Run(), `pool` and its EventLoop must outlive
  // the suspended `co_await` (cancel `token` or destroy the coroutine frame
  // before destroying the pool).
  template <typename Fn>
    requires detail::IsPikeExpected<std::invoke_result_t<Fn&>>::value
  Task<std::invoke_result_t<Fn&>> RunSettled(
      Fn work, CancelToken token, EventLoop::Milliseconds settle_timeout) {
    using R = std::invoke_result_t<Fn&>;
    co_return co_await SettledAwaiter<R, Fn>{*this, std::move(work),
                                             std::move(token), settle_timeout};
  }

 private:
  struct Impl;
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  OffloadPool(PassKey, std::shared_ptr<Impl> impl) noexcept;

 private:
  [[nodiscard]] EventLoop& Loop() const noexcept;
  bool SubmitJob(std::shared_ptr<detail::OffloadJobTicket> ticket,
                 std::move_only_function<void()> compute,
                 std::move_only_function<void()> complete_on_loop);

  template <typename R, typename Fn>
  class RunAwaiter {
   public:
    using StoredResult =
        std::conditional_t<std::is_void_v<R>, std::monostate, R>;

    struct SharedState {
      std::shared_ptr<detail::OffloadJobTicket> ticket{
          std::make_shared<detail::OffloadJobTicket>()};
      Fn work;
      std::optional<StoredResult> output{};
      std::coroutine_handle<> continuation{};
      bool resumed{false};

      explicit SharedState(Fn&& fn) : work(std::move(fn)) {}
    };

    RunAwaiter(OffloadPool& pool, Fn&& work, CancelToken token,
               bool owns_inputs = false)
        : pool_(pool),
          state_(std::make_shared<SharedState>(std::move(work))),
          token_(std::move(token)) {
      state_->ticket->owns_inputs = owns_inputs;
    }

    ~RunAwaiter() {
      cancel_reg_.Reset();
      if (cancel_timer_id_ != 0) {
        (void)pool_.Loop().CancelTimer(cancel_timer_id_);
        cancel_timer_id_ = 0;
      }
      if (state_) {
        state_->ticket->abandoned.store(true, std::memory_order_release);
        state_->resumed = true;
      }
    }

    RunAwaiter(const RunAwaiter&) = delete;
    RunAwaiter& operator=(const RunAwaiter&) = delete;
    RunAwaiter(RunAwaiter&&) = delete;
    RunAwaiter& operator=(RunAwaiter&&) = delete;

    [[nodiscard]] bool await_ready() noexcept {
      if constexpr (detail::IsPikeExpected<R>::value) {
        if (token_.IsCancelled()) {
          cancelled_ = true;
          return true;
        }
      }
      return false;
    }

    void await_suspend(std::coroutine_handle<> awaiting) {
      state_->continuation = awaiting;

      if constexpr (detail::IsPikeExpected<R>::value) {
        if (token_.CanBeCancelled()) {
          cancel_reg_ = token_.OnCancel([this]() {
            cancelled_ = true;
            state_->ticket->abandoned.store(true, std::memory_order_release);
            if (state_->resumed || cancel_timer_id_ != 0) {
              return;
            }
            cancel_timer_id_ = pool_.Loop().ScheduleTimerAfter(
                EventLoop::Milliseconds{0}, [this]() {
                  cancel_timer_id_ = 0;
                  if (state_->resumed) {
                    return;
                  }
                  state_->resumed = true;
                  state_->continuation.resume();
                });
          });
        }
      }

      std::shared_ptr<SharedState> st = state_;
      pool_.SubmitJob(
          st->ticket,
          [st]() {
            if constexpr (std::is_void_v<R>) {
              st->work();
              st->output.emplace(std::monostate{});
            } else {
              st->output.emplace(st->work());
            }
          },
          [this, st]() {
            if (st->resumed ||
                st->ticket->abandoned.load(std::memory_order_acquire)) {
              return;
            }
            st->resumed = true;
            cancel_reg_.Reset();
            if (cancel_timer_id_ != 0) {
              (void)pool_.Loop().CancelTimer(cancel_timer_id_);
              cancel_timer_id_ = 0;
            }
            st->continuation.resume();
          });
    }

    R await_resume() {
      cancel_reg_.Reset();
      if (cancel_timer_id_ != 0) {
        (void)pool_.Loop().CancelTimer(cancel_timer_id_);
        cancel_timer_id_ = 0;
      }
      if constexpr (detail::IsPikeExpected<R>::value) {
        if (cancelled_ || !state_->output.has_value()) {
          return std::unexpected(
              MakeError(ErrorCode::kCancelled, "offload task cancelled"));
        }
      }
      if constexpr (std::is_void_v<R>) {
        return;
      } else {
        // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access
        // cannot track optionals through pointer-member indirection, and
        // __builtin_trap() is not modeled as noreturn.
        auto& output = state_->output;
        if (!output.has_value()) {
          __builtin_trap();
        }
        return std::move(*output);
      }
    }

   private:
    OffloadPool& pool_;
    std::shared_ptr<SharedState> state_{};
    CancelToken token_{};
    CancelToken::Registration cancel_reg_{};
    OpId cancel_timer_id_{0};
    bool cancelled_{false};
  };

  template <typename R, typename Fn>
  class SettledAwaiter {
   public:
    struct SharedState {
      EventLoop* loop{nullptr};
      std::shared_ptr<detail::OffloadJobTicket> ticket{
          std::make_shared<detail::OffloadJobTicket>()};
      Fn work;
      std::optional<R> output{};
      std::coroutine_handle<> continuation{};
      CancelToken::Registration cancel_reg{};
      OpId timer_id{0};
      bool resumed{false};
      bool timed_out{false};
      bool submit_rejected{false};

      SharedState(EventLoop& loop_ref, Fn&& fn)
          : loop(&loop_ref), work(std::move(fn)) {}
    };

    SettledAwaiter(OffloadPool& pool, Fn&& work, CancelToken token,
                   EventLoop::Milliseconds settle_timeout)
        : pool_(pool),
          state_(std::make_shared<SharedState>(pool.Loop(), std::move(work))),
          token_(std::move(token)),
          settle_timeout_(settle_timeout) {}

    ~SettledAwaiter() {
      const std::shared_ptr<SharedState> st = state_;
      if (!st) return;
      st->resumed = true;
      DisarmWait(*st);
      st->continuation = {};
      st->ticket->abandoned.store(true, std::memory_order_release);
    }

    SettledAwaiter(const SettledAwaiter&) = delete;
    SettledAwaiter& operator=(const SettledAwaiter&) = delete;
    SettledAwaiter(SettledAwaiter&&) = delete;
    SettledAwaiter& operator=(SettledAwaiter&&) = delete;

    [[nodiscard]] bool await_ready() noexcept { return token_.IsCancelled(); }

    bool await_suspend(std::coroutine_handle<> awaiting) {
      const std::shared_ptr<SharedState> st = state_;
      st->continuation = awaiting;
      if (token_.CanBeCancelled()) {
        st->cancel_reg = token_.OnCancel([st, timeout = settle_timeout_] {
          if (st->resumed || st->timer_id != 0) return;
          st->timer_id = st->loop->ScheduleTimerAfter(timeout, [st] {
            // Keep SharedState alive across resuming the coroutine, which may
            // destroy this callback mid-call.
            // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
            auto keep = st;
            if (keep->resumed) return;
            keep->resumed = true;
            keep->timed_out = true;
            keep->timer_id = 0;
            DisarmWait(*keep);
            keep->ticket->abandoned.store(true, std::memory_order_release);
            auto continuation = std::exchange(keep->continuation, {});
            if (continuation) continuation.resume();
          });
        });
      }

      const bool queued = pool_.SubmitJob(
          st->ticket, [st]() { st->output.emplace(st->work()); },
          [st]() {
            // Keep SharedState alive even if resuming destroys this callback.
            // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
            auto keep = st;
            if (keep->resumed) return;
            keep->resumed = true;
            DisarmWait(*keep);
            auto continuation = std::exchange(keep->continuation, {});
            if (continuation) continuation.resume();
          });
      if (!queued) {
        st->resumed = true;
        st->submit_rejected = true;
        DisarmWait(*st);
        st->continuation = {};
        return false;
      }
      return true;
    }

    R await_resume() {
      const std::shared_ptr<SharedState> st = state_;
      DisarmWait(*st);
      // Check timed_out before touching output: on timeout the worker thread
      // may still be writing `output` without a loop-side happens-before edge,
      // whereas `timed_out` is written and read only on the loop thread.
      if (st->timed_out) {
        return std::unexpected(MakeError(
            ErrorCode::kTimeout, "offload task did not settle in time"));
      }
      if (st->submit_rejected) {
        return std::unexpected(
            MakeError(ErrorCode::kIoError, "offload pool is stopping"));
      }
      if (st->output.has_value()) {
        return std::move(*st->output);
      }
      return std::unexpected(MakeError(ErrorCode::kCancelled,
                                       "offload task cancelled before start"));
    }

   private:
    static void DisarmWait(SharedState& st) noexcept {
      st.cancel_reg.Reset();
      if (st.timer_id != 0) {
        (void)st.loop->CancelTimer(st.timer_id);
        st.timer_id = 0;
      }
    }

    OffloadPool& pool_;
    std::shared_ptr<SharedState> state_{};
    CancelToken token_{};
    EventLoop::Milliseconds settle_timeout_{};
  };

  std::shared_ptr<Impl> impl_{};
  std::unique_ptr<OffloadPool> read_pool_{};
};

}  // namespace pike
