#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike {
namespace detail {

struct OffloadJobTicket {
  std::atomic<bool> abandoned{false};
  // Only the reactor touches the timer. A worker publishes expiration under
  // the same lock as its completion, before the reactor reads it.
  OpId wait_timer{0};
  bool expired{false};
};

template <typename T>
struct IsPikeExpected : std::false_type {};

template <typename V>
struct IsPikeExpected<std::expected<V, Error>> : std::true_type {};

template <typename V>
struct IsPikeExpected<Result<V>> : std::true_type {};

}  // namespace detail

// Owned work runs off-thread and returns to the reactor via eventfd. A worker
// may outlive the awaiting task. Never capture borrowed Session or loop state.
class OffloadPool {
 public:
  // Production uses the available CPU count clamped to two through four.
  [[nodiscard]] static Result<std::unique_ptr<OffloadPool>> Create(
      EventLoop& loop);
  // Explicit sizing and a shorter queue wait support deterministic tests.
  [[nodiscard]] static Result<std::unique_ptr<OffloadPool>> Create(
      EventLoop& loop, std::size_t num_threads,
      EventLoop::Milliseconds worker_wait = std::chrono::seconds{30});
  [[nodiscard]] static Result<std::unique_ptr<OffloadPool>> CreateInline(
      EventLoop& loop);

  ~OffloadPool();
  OffloadPool(const OffloadPool&) = delete;
  OffloadPool& operator=(const OffloadPool&) = delete;
  OffloadPool(OffloadPool&&) = delete;
  OffloadPool& operator=(OffloadPool&&) = delete;

  // Seal the pool and notify the loop once all workers have returned.
  // Zero means the pool is already stopped.
  [[nodiscard]] OpId BeginShutdown();
  [[nodiscard]] bool IsInline() const noexcept;
  [[nodiscard]] std::size_t ThreadCount() const noexcept;

  // Result-returning jobs can expire before starting (kBusy) or resolve early
  // on cancellation (kCancelled). The wait limit never times running work.
  template <typename Fn>
  Task<std::invoke_result_t<Fn&>> Run(Fn work, CancelToken token = {}) {
    using R = std::invoke_result_t<Fn&>;
    co_return co_await Awaiter<R, Fn>{*this, std::move(work), std::move(token)};
  }

  // Blocking attachment reads own their inputs through physical release.
  // Explicit inline fixtures also offload these reads to keep the loop live.
  template <typename Fn>
    requires detail::IsPikeExpected<std::invoke_result_t<Fn&>>::value
  Task<std::invoke_result_t<Fn&>> RunOwned(Fn work, CancelToken token) {
    if (IsInline() && !read_pool_) {
      auto pool = Create(Loop());
      if (!pool) co_return std::unexpected(pool.error());
      read_pool_ = std::move(*pool);
    }
    auto& pool = read_pool_ ? *read_pool_ : *this;
    co_return co_await pool.Run(std::move(work), std::move(token));
  }

  // Across all searches, reserve one worker for general work. Each search
  // traverses its own tree without waiting for additional workers.
  template <typename Fn>
    requires detail::IsPikeExpected<std::invoke_result_t<Fn&>>::value
  Task<std::invoke_result_t<Fn&>> RunSearch(Fn work, CancelToken token = {}) {
    using R = std::invoke_result_t<Fn&>;
    co_return co_await Awaiter<R, Fn>{*this, std::move(work), std::move(token),
                                      JobKind::kSearch};
  }

  // An effectful job observes cancellation itself. After cancellation, wait for
  // its actual result or report kTimeout (unknown outcome) at settle_timeout.
  // Retain its description through physical completion for exit diagnostics.
  template <typename Fn>
    requires detail::IsPikeExpected<std::invoke_result_t<Fn&>>::value
  Task<std::invoke_result_t<Fn&>> RunSettled(
      Fn work, CancelToken token, EventLoop::Milliseconds settle_timeout,
      std::vector<std::string> write_paths = {}) {
    using R = std::invoke_result_t<Fn&>;
    co_return co_await Awaiter<R, Fn>{*this,
                                      std::move(work),
                                      std::move(token),
                                      JobKind::kGeneral,
                                      settle_timeout,
                                      std::move(write_paths)};
  }

 private:
  struct Impl;
  enum class JobKind { kGeneral, kSearch };
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  OffloadPool(PassKey, std::shared_ptr<Impl> impl) noexcept;

 private:
  [[nodiscard]] EventLoop& Loop() const noexcept;
  static bool Withdraw(const std::weak_ptr<Impl>& pool,
                       const std::shared_ptr<detail::OffloadJobTicket>& ticket);
  Status SubmitJob(std::shared_ptr<detail::OffloadJobTicket> ticket,
                   JobKind kind, bool limit_worker_wait,
                   std::size_t queued_bytes,
                   std::vector<std::string> write_paths,
                   std::move_only_function<void()> compute,
                   std::move_only_function<void()> complete_on_loop);

  template <typename R, typename Fn>
  class Awaiter {
    using StoredResult =
        std::conditional_t<std::is_void_v<R>, std::monostate, R>;
    static constexpr bool kCanFail = detail::IsPikeExpected<R>::value;

    struct SharedState {
      EventLoop& loop;
      std::shared_ptr<detail::OffloadJobTicket> ticket{
          std::make_shared<detail::OffloadJobTicket>()};
      Fn work;
      std::optional<StoredResult> output{};
      std::coroutine_handle<> continuation{};
      CancelToken::Registration cancel_reg{};
      OpId cancel_timer{0};
      std::optional<Error> failure{};

      SharedState(EventLoop& owner, Fn&& fn)
          : loop(owner), work(std::move(fn)) {}

      void Disarm() noexcept {
        cancel_reg.Reset();
        if (cancel_timer != 0)
          (void)loop.CancelTimer(std::exchange(cancel_timer, 0));
        if (ticket->wait_timer != 0) {
          (void)loop.CancelTimer(std::exchange(ticket->wait_timer, 0));
        }
      }

      void Resume() {
        if (!continuation) return;
        Disarm();
        std::exchange(continuation, {}).resume();
      }
    };

   public:
    Awaiter(OffloadPool& pool, Fn&& work, CancelToken token,
            JobKind kind = JobKind::kGeneral,
            std::optional<EventLoop::Milliseconds> settle_timeout = {},
            std::vector<std::string> write_paths = {})
        : pool_(pool),
          state_(std::make_shared<SharedState>(pool.Loop(), std::move(work))),
          token_(std::move(token)),
          kind_(kind),
          settle_timeout_(settle_timeout),
          write_paths_(std::move(write_paths)) {}

    ~Awaiter() {
      state_->continuation = {};
      state_->ticket->abandoned.store(true, std::memory_order_release);
      if (state_->ticket->wait_timer != 0)
        (void)Withdraw(pool_impl_, state_->ticket);
      state_->Disarm();
    }
    Awaiter(const Awaiter&) = delete;
    Awaiter& operator=(const Awaiter&) = delete;
    Awaiter(Awaiter&&) = delete;
    Awaiter& operator=(Awaiter&&) = delete;

    [[nodiscard]] bool await_ready() noexcept {
      if constexpr (kCanFail) return token_.IsCancelled();
      return false;
    }

    bool await_suspend(std::coroutine_handle<> awaiting) {
      const auto st = state_;
      st->continuation = awaiting;
      if constexpr (kCanFail) {
        if (token_.CanBeCancelled()) {
          st->cancel_reg = token_.OnCancel([st, pool = pool_impl_,
                                            timeout = settle_timeout_] {
            if (!st->continuation || st->cancel_timer != 0) return;
            // A queued publication can be withdrawn conclusively. Only work
            // that a worker has claimed needs a settlement window.
            const bool queued = Withdraw(pool, st->ticket);
            const bool expired = st->ticket->expired;
            if (!timeout || queued || expired) {
              st->ticket->abandoned.store(true, std::memory_order_release);
              if (!expired)
                st->failure =
                    MakeError(ErrorCode::kCancelled, "offload task cancelled");
            }
            st->cancel_timer = st->loop.ScheduleTimerAfter(
                queued || expired
                    ? EventLoop::Milliseconds{0}
                    : timeout.value_or(EventLoop::Milliseconds{0}),
                [st] {
                  st->cancel_timer = 0;
                  if (!st->failure && !st->ticket->expired) {
                    st->failure =
                        MakeError(ErrorCode::kTimeout,
                                  "offload task did not settle in time");
                  }
                  st->Resume();
                });
          });
        }
      }
      const auto queued = pool_.SubmitJob(
          st->ticket, kind_, kCanFail, sizeof(Fn), std::move(write_paths_),
          [st] {
            if constexpr (std::is_void_v<R>) {
              st->work();
              st->output.emplace(std::monostate{});
            } else {
              st->output.emplace(st->work());
            }
          },
          [st] { st->Resume(); });
      if (queued) return true;
      st->failure = std::move(queued.error());
      return false;
    }

    R await_resume() {
      if constexpr (kCanFail) {
        // A cancelled worker may still be writing output. Never read it on
        // early release, and distinguish a queue timeout from a late write.
        if (state_->failure)
          return std::unexpected(std::move(*state_->failure));
        if (state_->ticket->expired) {
          return Fail(ErrorCode::kBusy,
                      "waited too long for a worker; tool did not run");
        }
        if (token_.IsCancelled() && !state_->output.has_value()) {
          return Fail(ErrorCode::kCancelled,
                      "offload task cancelled before start");
        }
      }
      if constexpr (!std::is_void_v<R>) {
        auto& output = state_->output;
        if (!output.has_value()) __builtin_trap();
        return std::move(*output);
      }
    }

   private:
    OffloadPool& pool_;
    std::weak_ptr<Impl> pool_impl_{pool_.impl_};
    std::shared_ptr<SharedState> state_;
    CancelToken token_;
    JobKind kind_;
    std::optional<EventLoop::Milliseconds> settle_timeout_;
    std::vector<std::string> write_paths_;
  };

  std::shared_ptr<Impl> impl_;
  std::unique_ptr<OffloadPool> read_pool_{};
};

}  // namespace pike
