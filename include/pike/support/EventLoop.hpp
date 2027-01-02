#pragma once

#include "pike/support/Result.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pike {

// Identifies an asynchronous operation tracked by the reactor's completion
// registry. Also used as a timer handle for ScheduleTimer()/CancelTimer().
using OpId = std::uint64_t;

// Cancellable handle for one non-blocking reactor operation across all layers.
// Calling `Cancel()` moves out and invokes `cancel` (when set),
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

class ProcDriver;

// Single-threaded Linux epoll reactor with monotonic timer deadlines
// (timerfd) and a non-reentrant event pump (RunUntil) used by outer CLI/test
// boundaries to drive asynchronous operations to completion on the same
// thread.
//
// All methods must be called from the reactor's single thread. Timers are
// ordered by deadline; simultaneous deadlines fire in schedule order.
class EventLoop {
 public:
  // Bounded ring of recently completed OpIds so pre-completed operations can be
  // observed by IsComplete()/RunUntil() without unbounded retention when
  // CreateOp()/Complete() run in pure coroutine/callback mode.
  static constexpr std::size_t kCompletedRingSize = 1024;

  using TimerCallback = std::move_only_function<void()>;
  using FdCallback = std::move_only_function<void(std::uint32_t events)>;
  using Clock = std::chrono::steady_clock;
  using Deadline = Clock::time_point;
  using Milliseconds = std::chrono::milliseconds;

  EventLoop();
  // Allow detached process cleanup up to three seconds across all drivers.
  // Only cleanup watches run during teardown.
  ~EventLoop();
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;
  EventLoop(EventLoop&&) = delete;
  EventLoop& operator=(EventLoop&&) = delete;

  [[nodiscard]] static Deadline Now() noexcept { return Clock::now(); }

  // Returns Now() + delay, saturating at Clock::duration::max() instead of
  // overflowing the signed nanosecond count for very large delays.
  [[nodiscard]] static Deadline DeadlineAfter(Milliseconds delay) noexcept {
    const Deadline now = Now();
    if (delay <= Milliseconds{0}) return now;
    constexpr auto kMaxNs = Clock::duration::max();
    constexpr auto kMaxMs = std::chrono::duration_cast<Milliseconds>(kMaxNs);
    if (delay >= kMaxMs) return Deadline{kMaxNs};
    const auto d = std::chrono::duration_cast<Clock::duration>(delay);
    const auto now_ns = now.time_since_epoch();
    if (now_ns > kMaxNs - d) return Deadline{kMaxNs};
    return Deadline{now_ns + d};
  }

  // Final cleanup is idempotent. All later pumps and worker shutdown use
  // this same absolute deadline, including a pump already in progress.
  static constexpr Milliseconds kCleanupTimeout{3000};
  void BeginCleanup() noexcept;
  [[nodiscard]] bool IsCleaningUp() const noexcept {
    return CleanupDeadline() != Deadline::max();
  }
  // Workers check this before claiming work. All other loop state stays on
  // the reactor thread.
  [[nodiscard]] Deadline CleanupDeadline() const noexcept {
    return cleanup_deadline_.load(std::memory_order_acquire);
  }

  // Detached child reapers share one operation on final exit. The outer
  // reactor owner may wait for this operation within CleanupDeadline().
  void TrackCleanup();
  void FinishCleanup() noexcept;
  [[nodiscard]] OpId PendingCleanup() const noexcept { return cleanup_op_; }
  // Best-effort cleanup diagnostics and terminal recovery must never wait on
  // a full pipe or terminal. Restore any changed file status flags on return.
  static bool WriteCleanupOutput(int fd, std::string_view text) noexcept;
  // ---- Operation completion registry ----
  // An OpId identifies an asynchronous operation. CreateOp() registers the
  // operation as pending; drivers call Complete() when it resolves, erasing
  // the pending entry immediately while notifying any active RunUntil() waiter
  // and recording the OpId in a fixed-size completion ring.
  [[nodiscard]] OpId CreateOp();
  void Complete(OpId op) noexcept;
  [[nodiscard]] bool IsComplete(OpId op) const noexcept;

  // ---- Monotonic timers ----
  // Returns an OpId usable as a timer handle with CancelTimer().
  [[nodiscard]] OpId ScheduleTimer(Deadline at, TimerCallback cb);
  [[nodiscard]] OpId ScheduleTimerAfter(Milliseconds delay, TimerCallback cb) {
    return ScheduleTimer(DeadlineAfter(delay), std::move(cb));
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

  // ---- Non-reentrant event pump ----
  // Processes reactor events on the current thread until `target` completes
  // or `deadline` expires. Returns Ok() on completion, kTimeout when the
  // deadline expires first, or kRecursionLimitExceeded if called re-entrantly
  // while another RunUntil() pump is already active on this reactor. The
  // kTimeout message carries a DescribePending() dump of what the reactor
  // still held.
  [[nodiscard]] Status RunUntil(OpId target, Deadline deadline);

  // True while a RunUntil() pump is actively executing on this reactor.
  [[nodiscard]] bool IsPumping() const noexcept { return pumping_; }

  // ---- Re-entrant destruction ----
  // A CallFrame marks code that may synchronously call out to observers able
  // to destroy the object the code is running in. The reactor opens one around
  // every timer and fd callback it dispatches; facades open one around entry
  // points callers can reach without the reactor. While any frame is open,
  // ReleaseAfterFrames() parks `release` and runs it (in park order) when the
  // outermost frame closes, so the memory it frees outlives every frame that
  // may still be executing inside it. With no frame open, `release` runs
  // immediately.
  class CallFrame {
   public:
    explicit CallFrame(EventLoop& loop) noexcept;
    ~CallFrame();
    CallFrame(const CallFrame&) = delete;
    CallFrame& operator=(const CallFrame&) = delete;
    CallFrame(CallFrame&&) = delete;
    CallFrame& operator=(CallFrame&&) = delete;

   private:
    EventLoop& loop_;
  };
  void ReleaseAfterFrames(std::move_only_function<void()> release);
  [[nodiscard]] bool InCallFrame() const noexcept { return frame_depth_ > 0; }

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
  friend class ProcDriver;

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

  void RunParkedReleases() noexcept;
  void ArmTimerFd();
  void DrainTimerFd();
  void FireExpiredTimers();
  [[nodiscard]] bool ConsumeCompletedFromRing(OpId op) noexcept;
  // Waits are rounded UP to the next millisecond so a sub-millisecond timer
  // never degenerates into a zero-timeout epoll_wait spin.
  [[nodiscard]] static int CeilWaitMs(Deadline at) noexcept;
  [[nodiscard]] int ComputeWaitMs(Deadline deadline) const noexcept;

  UniqueFd epoll_fd_{};
  UniqueFd timer_fd_{};

  std::uint64_t next_seq_{0};
  std::set<TimerEntry, TimerByDeadline> timers_;
  std::unordered_map<OpId, std::set<TimerEntry, TimerByDeadline>::iterator>
      timer_index_;

  // Live incomplete operations created by CreateOp(); erased on Complete().
  std::unordered_set<OpId> pending_ops_;
  std::array<OpId, kCompletedRingSize> completed_ring_{};
  std::size_t completed_ring_cursor_{0};
  OpId next_op_id_{1};

  // Non-reentrant RunUntil() active-pump state.
  std::atomic<Deadline> cleanup_deadline_{Deadline::max()};
  OpId cleanup_op_{0};
  std::size_t cleanup_pending_{0};
  bool pumping_{false};
  OpId active_target_{0};
  bool active_target_completed_{false};

  struct FdEntry {
    std::uint32_t events;
    std::shared_ptr<FdCallback> callback;
  };
  std::unordered_map<int, FdEntry> fds_;

  std::size_t frame_depth_{0};
  std::vector<std::move_only_function<void()>> parked_releases_{};

  // Keep detached drivers alive through their last group signal and reap.
  // Destroy drivers before the fd and timer registries they use.
  std::unordered_map<OpId, std::shared_ptr<ProcDriver>> closing_drivers_;
};

}  // namespace pike
