#pragma once

#include "pike/support/Result.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>

namespace pike {

// Identifies an asynchronous operation tracked by the reactor's completion
// registry. Also used as a timer handle for ScheduleTimer()/CancelTimer().
using OpId = std::uint64_t;

// Cancellable handle for one non-blocking reactor operation across all layers
// (ADR-0012). Calling `Cancel()` moves out and invokes `cancel` (when set),
// aborting the in-flight operation on the current reactor tick.
struct AsyncOp {
  OpId op{0};
  std::move_only_function<void()> cancel{};

  void Cancel() {
    if (cancel) {
      auto fn = std::move(cancel);
      op = 0;
      fn();
    }
  }
};

// Single-threaded Linux epoll reactor with monotonic timer deadlines
// (timerfd) and a bounded nested event pump (RunUntil) used by synchronous
// host callbacks to drive asynchronous operations to completion on the same
// thread. See docs/adr/0001-single-threaded-epoll-reactor-and-nested-pump.md.
//
// All methods must be called from the reactor's single thread. Timers are
// ordered by deadline; simultaneous deadlines fire in schedule order.
class EventLoop {
 public:
  // Maximum number of nested RunUntil pumps allowed on the call stack.
  // Exceeding this depth fails fast with ErrorCode::kRecursionLimitExceeded.
  static constexpr std::uint32_t kMaxPumpDepth = 64;

  using TimerCallback = std::move_only_function<void()>;
  using FdCallback = std::move_only_function<void(std::uint32_t events)>;
  using Clock = std::chrono::steady_clock;
  using Deadline = Clock::time_point;
  using Milliseconds = std::chrono::milliseconds;

  EventLoop();
  ~EventLoop();
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;
  EventLoop(EventLoop&&) = delete;
  EventLoop& operator=(EventLoop&&) = delete;

  [[nodiscard]] static Deadline Now() noexcept { return Clock::now(); }

  // ---- Operation completion registry ----
  // A OpId identifies an asynchronous operation. CreateOp() registers the
  // operation as pending; drivers call Complete() when it resolves, and a
  // successful RunUntil() consumes the completed entry. RunUntil() blocks
  // the current callback until the target operation completes or the
  // deadline expires.
  [[nodiscard]] OpId CreateOp();
  void Complete(OpId op) noexcept;
  [[nodiscard]] bool IsComplete(OpId op) const noexcept;

  // ---- Monotonic timers ----
  // Returns an OpId usable as a timer handle with CancelTimer().
  [[nodiscard]] OpId ScheduleTimer(Deadline at, TimerCallback cb);
  [[nodiscard]] OpId ScheduleTimerAfter(Milliseconds delay, TimerCallback cb) {
    return ScheduleTimer(Now() + delay, std::move(cb));
  }
  // Returns false if the timer already fired or was already cancelled.
  [[nodiscard]] bool CancelTimer(OpId timer) noexcept;

  // ---- File descriptor readiness ----
  // Registers `fd` with the epoll interest mask (`EPOLLIN`, `EPOLLOUT`, ...)
  // and dispatches readiness events to `cb` on the reactor thread.
  // Level-triggered: the callback keeps firing on each wait until the
  // condition is consumed, the mask is modified, or the fd is removed.
  [[nodiscard]] Status RegisterFd(int fd, std::uint32_t epoll_events,
                                  FdCallback cb);
  [[nodiscard]] Status ModifyFd(int fd, std::uint32_t epoll_events) noexcept;
  [[nodiscard]] Status RemoveFd(int fd) noexcept;

  // ---- Nested event pump ----
  // Processes reactor events on the current thread until `target` completes
  // or `deadline` expires. Returns Ok() on completion, kTimeout when the
  // deadline expires first, or kRecursionLimitExceeded when the maximum
  // nesting depth would be exceeded. The kTimeout message carries a
  // DescribePending() dump of what the reactor still held.
  [[nodiscard]] Status RunUntil(OpId target, Deadline deadline);

  // ---- Diagnostics ----
  // Renders the reactor's live state as a deterministic, human-readable
  // listing, suitable for bug reports and test assertions:
  //   - pending operation ids: count first, then ids sorted numerically;
  //   - timers in deadline order (equal deadlines in schedule order), each
  //     shown as a whole-millisecond duration relative to Now(), with
  //     already-overdue timers called out;
  //   - watched fds sorted by fd number, with symbolic epoll interest
  //     masks (EPOLLIN|EPOLLOUT|...; unknown bits fall back to hex).
  // The output contains no addresses or other run-specific values, so the
  // same reactor state renders byte-identically across runs. Completed
  // operations (including ones resolved after their pump timed out) are
  // omitted; only what the reactor still holds is listed. All string
  // building happens here, never on the scheduling paths.
  [[nodiscard]] std::string DescribePending() const;

 private:
  struct TimerEntry {
    Deadline deadline;
    std::uint64_t seq;
    OpId id;
    TimerCallback callback;
  };
  struct TimerByDeadline {
    bool operator()(const TimerEntry& a, const TimerEntry& b) const noexcept {
      if (a.deadline != b.deadline) {
        return a.deadline < b.deadline;
      }
      return a.seq < b.seq;
    }
  };

  void ArmTimerFd();
  void DrainTimerFd();
  void FireExpiredTimers();
  // Waits are rounded UP to the next millisecond so a sub-millisecond timer
  // never degenerates into a zero-timeout epoll_wait spin.
  [[nodiscard]] static int CeilWaitMs(Deadline at) noexcept;
  [[nodiscard]] int ComputeWaitMs(Deadline deadline) const noexcept;

  int epoll_fd_{-1};
  int timer_fd_{-1};

  std::uint64_t next_seq_{0};
  std::set<TimerEntry, TimerByDeadline> timers_;
  std::unordered_map<OpId, std::set<TimerEntry, TimerByDeadline>::iterator>
      timer_index_;

  // Operation registry: false = pending, true = completed but not yet
  // consumed by a successful RunUntil().
  std::unordered_map<OpId, bool> ops_;
  OpId next_op_id_{1};

  std::uint32_t pump_depth_{0};

  struct FdEntry {
    std::uint32_t events;
    std::shared_ptr<FdCallback> callback;
  };
  std::unordered_map<int, FdEntry> fds_;
};

}  // namespace pike
