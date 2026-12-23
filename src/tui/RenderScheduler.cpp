#include "pike/tui/internal/RenderScheduler.hpp"

#include <algorithm>
#include <chrono>
#include <utility>

namespace pike::tui {
namespace {

pike::EventLoop::Milliseconds RemainingWindow(
    pike::EventLoop::Deadline now, pike::EventLoop::Deadline last_at,
    pike::EventLoop::Milliseconds min_interval) {
  const auto elapsed = now - last_at;
  if (elapsed >= min_interval) return pike::EventLoop::Milliseconds{0};
  return std::max(
      pike::EventLoop::Milliseconds{1},
      std::chrono::ceil<pike::EventLoop::Milliseconds>(min_interval - elapsed));
}

}  // namespace

RenderScheduler::RenderScheduler(Callbacks callbacks,
                                 pike::EventLoop::Milliseconds min_interval)
    : callbacks_(std::move(callbacks)),
      min_interval_(std::max(pike::EventLoop::Milliseconds{0}, min_interval)) {}

RenderScheduler::~RenderScheduler() {
  lifetime_.Invalidate();
  CancelPendingTimer();
}

pike::EventLoop::Deadline RenderScheduler::CurrentTime() const {
  if (callbacks_.now) {
    Clock fn = callbacks_.now;
    return fn();
  }
  return pike::EventLoop::Now();
}

void RenderScheduler::CancelPendingTimer() noexcept {
  ++timer_generation_;
  timer_fire_at_.reset();
  if (const pike::OpId id = std::exchange(timer_id_, 0);
      id != 0 && callbacks_.cancel_timer) {
    CancelTimer cancel = callbacks_.cancel_timer;
    cancel(id);
  }
}

void RenderScheduler::ArmTimer(pike::EventLoop::Milliseconds delay,
                               pike::EventLoop::Deadline fire_at) {
  if (!callbacks_.schedule_timer) return ExecuteRender(pending_resize_);
  const std::uint64_t gen = ++timer_generation_;
  const auto weak = lifetime_.Weak();
  ScheduleTimer schedule = callbacks_.schedule_timer;
  const pike::OpId id = schedule(delay, [weak, gen]() {
    auto* self = weak.Get();
    if (!self || gen != self->timer_generation_) return;
    self->timer_id_ = 0;
    self->timer_fire_at_.reset();
    if (self->dirty_) self->ExecuteRender(self->pending_resize_);
  });
  if (!weak.Alive() || gen != timer_generation_) return;
  timer_id_ = id;
  timer_fire_at_ = fire_at;
}

void RenderScheduler::ExecuteRender(bool is_resize) {
  dirty_ = false;
  pending_resize_ = false;
  const auto weak = lifetime_.Weak();
  CancelPendingTimer();
  if (!weak.Alive()) return;
  const auto now = CurrentTime();
  if (!weak.Alive()) return;
  last_render_at_ = now;
  if (is_resize) last_resize_at_ = now;
  if (!callbacks_.on_render) return;
  OnRender fn = callbacks_.on_render;
  in_render_ = true;
  fn();
  if (!weak.Alive()) return;
  in_render_ = false;
  if (dirty_ && timer_id_ == 0) {
    const auto delay = min_interval_.count() > 0
                           ? min_interval_
                           : pike::EventLoop::Milliseconds{1};
    const auto rearm_at = CurrentTime() + delay;
    if (weak.Alive()) ArmTimer(delay, rearm_at);
  }
}

void RenderScheduler::Schedule() {
  if (in_render_) {
    dirty_ = true;
    return;
  }
  const auto weak = lifetime_.Weak();
  const auto now = CurrentTime();
  if (!weak.Alive()) return;
  if (!last_render_at_ || min_interval_.count() <= 0 ||
      (now - *last_render_at_) >= min_interval_) {
    return ExecuteRender(false);
  }
  dirty_ = true;
  if (timer_id_ == 0) {
    const auto delay = RemainingWindow(now, *last_render_at_, min_interval_);
    ArmTimer(delay, now + delay);
  }
}

void RenderScheduler::ScheduleResize() {
  if (in_render_) {
    dirty_ = true;
    pending_resize_ = true;
    return;
  }
  const auto weak = lifetime_.Weak();
  const auto now = CurrentTime();
  if (!weak.Alive()) return;
  if (!last_resize_at_ || min_interval_.count() <= 0 ||
      (now - *last_resize_at_) >= min_interval_) {
    return ExecuteRender(true);
  }
  dirty_ = true;
  pending_resize_ = true;
  const auto delay = RemainingWindow(now, *last_resize_at_, min_interval_);
  const auto target = now + delay;
  if (timer_id_ == 0 || !timer_fire_at_ || target < *timer_fire_at_) {
    CancelPendingTimer();
    if (weak.Alive()) ArmTimer(delay, target);
  }
}

void RenderScheduler::FlushNow() {
  if (in_render_) {
    dirty_ = true;
    return;
  }
  ExecuteRender(pending_resize_);
}

void RenderScheduler::FlushIfDirty() {
  if (dirty_ && !in_render_) ExecuteRender(pending_resize_);
}

void RenderScheduler::Cancel() noexcept {
  dirty_ = false;
  pending_resize_ = false;
  CancelPendingTimer();
}

void RenderScheduler::Reset() noexcept {
  last_render_at_.reset();
  last_resize_at_.reset();
  Cancel();
}

}  // namespace pike::tui
