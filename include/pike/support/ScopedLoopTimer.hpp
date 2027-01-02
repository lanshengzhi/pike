#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/TimerHooks.hpp"

#include <memory>
#include <utility>

namespace pike {

// Move-only RAII guard for a single pending `EventLoop` timer.
//
// Automatically cancels any armed timer on `Cancel()`, `Reset()`, re-arming via
// `Schedule()` / `ScheduleAfter()`, move-assignment, or destruction. When the
// timer fires, `Active()` transitions to `false` before the callback executes,
// so the callback may safely query `Active()`, re-arm the timer, or destroy
// the owning object.
class ScopedLoopTimer {
 public:
  ScopedLoopTimer() noexcept = default;
  explicit ScopedLoopTimer(EventLoop& loop) noexcept : loop_(&loop) {}

  ~ScopedLoopTimer() noexcept { (void)Cancel(); }

  ScopedLoopTimer(const ScopedLoopTimer&) = delete;
  ScopedLoopTimer& operator=(const ScopedLoopTimer&) = delete;

  ScopedLoopTimer(ScopedLoopTimer&& other) noexcept
      : loop_(std::exchange(other.loop_, nullptr)),
        armed_id_(std::move(other.armed_id_)) {}

  ScopedLoopTimer& operator=(ScopedLoopTimer&& other) noexcept {
    if (this != &other) {
      (void)Cancel();
      loop_ = std::exchange(other.loop_, nullptr);
      armed_id_ = std::move(other.armed_id_);
    }
    return *this;
  }

  void Schedule(EventLoop& loop, EventLoop::Deadline at,
                EventLoop::TimerCallback cb) {
    (void)Cancel();
    loop_ = &loop;
    auto token = std::make_shared<OpId>(0U);
    const OpId id =
        loop.ScheduleTimer(at, [token, callback = std::move(cb)]() mutable {
          *token = 0U;
          if (callback) {
            auto local_cb = std::move(callback);
            local_cb();
          }
        });
    *token = id;
    armed_id_ = std::move(token);
  }

  void Schedule(EventLoop::Deadline at, EventLoop::TimerCallback cb) {
    if (loop_ == nullptr) {
      (void)Cancel();
      return;
    }
    Schedule(*loop_, at, std::move(cb));
  }

  void ScheduleAfter(EventLoop& loop, EventLoop::Milliseconds delay,
                     EventLoop::TimerCallback cb) {
    Schedule(loop, EventLoop::DeadlineAfter(delay), std::move(cb));
  }

  void ScheduleAfter(EventLoop::Milliseconds delay,
                     EventLoop::TimerCallback cb) {
    if (loop_ == nullptr) {
      (void)Cancel();
      return;
    }
    Schedule(*loop_, EventLoop::DeadlineAfter(delay), std::move(cb));
  }

  // Cancels any pending timer without unbinding `loop_`. Returns true if an
  // armed timer was actually cancelled before firing.
  bool Cancel() noexcept {
    auto token = std::exchange(armed_id_, nullptr);
    if (token == nullptr || *token == 0U) {
      return false;
    }
    const OpId id = std::exchange(*token, 0U);
    return loop_ != nullptr && loop_->CancelTimer(id);
  }

  void Reset() noexcept { (void)Cancel(); }

  [[nodiscard]] OpId Id() const noexcept {
    return armed_id_ != nullptr ? *armed_id_ : 0U;
  }

  [[nodiscard]] bool Active() const noexcept { return Id() != 0U; }
  [[nodiscard]] explicit operator bool() const noexcept { return Active(); }

 private:
  EventLoop* loop_{nullptr};
  std::shared_ptr<OpId> armed_id_{};
};

// Move-only RAII timer that behaves like ScopedLoopTimer on `EventLoop` by
// default, or schedules through injected `TimerHooks` when both hooks are
// enabled. Re-scheduling, Cancel(), Reset(), and destruction cancel any pending
// timer; when a timer fires, Active() is false before the callback runs.
class ScopedTimer {
 public:
  ScopedTimer() noexcept = default;
  explicit ScopedTimer(EventLoop& loop) noexcept : loop_timer_(loop) {}

  ~ScopedTimer() noexcept { (void)Cancel(); }

  ScopedTimer(const ScopedTimer&) = delete;
  ScopedTimer& operator=(const ScopedTimer&) = delete;

  ScopedTimer(ScopedTimer&& other) noexcept
      : loop_timer_(std::move(other.loop_timer_)),
        hooks_(std::move(other.hooks_)),
        hook_slot_(std::move(other.hook_slot_)) {}

  ScopedTimer& operator=(ScopedTimer&& other) noexcept {
    if (this != &other) {
      (void)Cancel();
      loop_timer_ = std::move(other.loop_timer_);
      hooks_ = std::move(other.hooks_);
      hook_slot_ = std::move(other.hook_slot_);
    }
    return *this;
  }

  void Schedule(EventLoop& loop, EventLoop::Milliseconds delay,
                EventLoop::TimerCallback cb, TimerHooks hooks = {}) {
    (void)Cancel();
    if (!hooks.Enabled()) {
      loop_timer_.Schedule(loop, EventLoop::DeadlineAfter(delay),
                           std::move(cb));
      return;
    }
    hooks_ = std::move(hooks);
    auto slot = std::make_shared<Slot>();
    hook_slot_ = slot;
    EventLoop::TimerCallback wrapped = [slot,
                                        callback = std::move(cb)]() mutable {
      slot->id = 0U;
      slot->fired = true;
      if (callback) {
        auto local_cb = std::move(callback);
        local_cb();
      }
    };
    // Snapshot schedule and cancel before invoking schedule(): schedule() may
    // re-enter Cancel() or destroy *this, and only locals are touched below.
    auto schedule = hooks_.schedule;
    auto cancel = hooks_.cancel;
    const OpId id = schedule(delay, std::move(wrapped));
    if (slot->cancelled) {
      if (id != 0U) cancel(id);
    } else if (!slot->fired) {
      slot->id = id;
    }
  }

  bool Cancel() noexcept {
    bool cancelled = loop_timer_.Cancel();
    auto slot = std::exchange(hook_slot_, nullptr);
    if (slot == nullptr) {
      return cancelled;
    }
    slot->cancelled = true;
    const OpId id = std::exchange(slot->id, 0U);
    if (id == 0U || !hooks_.cancel) {
      return cancelled;
    }
    auto cancel = hooks_.cancel;
    cancel(id);
    return true;
  }

  void Reset() noexcept { (void)Cancel(); }

  [[nodiscard]] OpId Id() const noexcept {
    if (hook_slot_ != nullptr) return hook_slot_->id;
    return loop_timer_.Id();
  }

  [[nodiscard]] bool Active() const noexcept { return Id() != 0U; }
  [[nodiscard]] explicit operator bool() const noexcept { return Active(); }

 private:
  struct Slot {
    OpId id{0};
    bool fired{false};
    bool cancelled{false};
  };

  ScopedLoopTimer loop_timer_{};
  TimerHooks hooks_{};
  std::shared_ptr<Slot> hook_slot_{};
};

}  // namespace pike
