#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <cstdint>
#include <functional>
#include <optional>

namespace pike::tui {

// Leading + trailing frame-coalescing scheduler for interactive TUI rendering
// (ADR-0004). Coalesces high-frequency passive updates to `min_interval`
// (~16 ms / 60 Hz) while allowing immediate interactive/terminal bypasses via
// `FlushNow()`, independent resize-burst coalescing via `ScheduleResize()`,
// and teardown flushing via `FlushIfDirty()`.
class RenderScheduler {
 public:
  using Clock = std::function<pike::EventLoop::Deadline()>;
  using ScheduleTimer = std::function<pike::OpId(
      pike::EventLoop::Milliseconds, pike::EventLoop::TimerCallback)>;
  using CancelTimer = std::function<void(pike::OpId)>;
  using OnRender = std::function<void()>;

  static constexpr pike::EventLoop::Milliseconds kDefaultFrameInterval{16};

  struct Callbacks {
    Clock now{};
    ScheduleTimer schedule_timer{};
    CancelTimer cancel_timer{};
    OnRender on_render{};
  };

  explicit RenderScheduler(
      Callbacks callbacks,
      pike::EventLoop::Milliseconds min_interval = kDefaultFrameInterval);
  ~RenderScheduler();

  RenderScheduler(const RenderScheduler&) = delete;
  RenderScheduler& operator=(const RenderScheduler&) = delete;
  RenderScheduler(RenderScheduler&&) = delete;
  RenderScheduler& operator=(RenderScheduler&&) = delete;

  // Requests a frame on the leading+trailing cadence:
  // - Renders immediately if never rendered or `now - last_render_at >=
  //   min_interval`.
  // - Otherwise marks dirty and arms a single trailing timer for the remaining
  //   window.
  void Schedule();

  // Requests a resize frame with independent resize-burst pacing:
  // - Renders immediately if no resize has rendered within `min_interval`
  //   (even if a non-resize render just occurred).
  // - Consecutive resize bursts within `min_interval` coalesce onto the single
  //   trailing timer.
  void ScheduleResize();

  // Bypasses coalescing: cancels any pending timer, clears dirty state, and
  // invokes `on_render` synchronously.
  void FlushNow();

  // If a coalesced frame is pending, cancels the timer and renders
  // synchronously; otherwise a no-op.
  void FlushIfDirty();

  // Cancels any pending timer and clears dirty state without rendering.
  void Cancel() noexcept;

  // Cancels any pending timer and resets pacing timestamps (for session
  // restart).
  void Reset() noexcept;

 private:
  void ExecuteRender(bool is_resize);
  void ArmTimer(pike::EventLoop::Milliseconds delay,
                pike::EventLoop::Deadline fire_at);
  void CancelPendingTimer() noexcept;
  [[nodiscard]] pike::EventLoop::Deadline CurrentTime() const;

  Callbacks callbacks_{};
  pike::EventLoop::Milliseconds min_interval_{kDefaultFrameInterval};
  std::optional<pike::EventLoop::Deadline> last_render_at_{};
  std::optional<pike::EventLoop::Deadline> last_resize_at_{};
  std::optional<pike::EventLoop::Deadline> timer_fire_at_{};
  pike::OpId timer_id_{0};
  std::uint64_t timer_generation_{0};
  bool dirty_{false};
  bool pending_resize_{false};
  bool in_render_{false};
  pike::LifetimeOwner<RenderScheduler> lifetime_{this};
};

}  // namespace pike::tui
