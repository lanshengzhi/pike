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

 private:
  struct Impl;
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  OffloadPool(PassKey, std::unique_ptr<Impl> impl) noexcept;

 private:
  [[nodiscard]] EventLoop& Loop() const noexcept;
  void SubmitJob(std::shared_ptr<detail::OffloadJobTicket> ticket,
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

    RunAwaiter(OffloadPool& pool, Fn&& work, CancelToken token)
        : pool_(pool),
          state_(std::make_shared<SharedState>(std::move(work))),
          token_(std::move(token)) {}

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

  std::unique_ptr<Impl> impl_{};
};

}  // namespace pike
