#pragma once

#include "pike/support/EventLoop.hpp"

#include <memory>
#include <utility>

namespace pike {

// Move-only RAII guard for a single pending `EventLoop` timer (ADR-0001).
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
    Schedule(loop, EventLoop::Now() + delay, std::move(cb));
  }

  void ScheduleAfter(EventLoop::Milliseconds delay,
                     EventLoop::TimerCallback cb) {
    if (loop_ == nullptr) {
      (void)Cancel();
      return;
    }
    Schedule(*loop_, EventLoop::Now() + delay, std::move(cb));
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

}  // namespace pike
