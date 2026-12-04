#include "pike/tui/RenderScheduler.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace {

using pike::EventLoop;
using pike::OpId;
using pike::tui::RenderScheduler;

struct FakeSchedulerEnv {
  EventLoop::Deadline now{EventLoop::Deadline{EventLoop::Milliseconds{1000}}};
  OpId next_timer_id{1};

  struct TimerEntry {
    EventLoop::Deadline fire_at{};
    EventLoop::TimerCallback cb{};
  };

  std::map<OpId, TimerEntry> timers{};
  std::vector<OpId> cancelled_ids{};
  int render_count{0};
  std::vector<EventLoop::Deadline> render_times{};
  std::function<void()> on_render_hook{};

  RenderScheduler::Callbacks MakeCallbacks() {
    return RenderScheduler::Callbacks{
        .now = [this]() { return now; },
        .schedule_timer =
            [this](EventLoop::Milliseconds delay, EventLoop::TimerCallback cb) {
              const OpId id = next_timer_id++;
              timers.emplace(
                  id, TimerEntry{.fire_at = now + delay, .cb = std::move(cb)});
              return id;
            },
        .cancel_timer =
            [this](OpId id) {
              cancelled_ids.push_back(id);
              timers.erase(id);
            },
        .on_render =
            [this]() {
              ++render_count;
              render_times.push_back(now);
              if (on_render_hook) {
                on_render_hook();
              }
            },
    };
  }

  void AdvanceBy(EventLoop::Milliseconds delta) {
    now += delta;
    while (true) {
      OpId due_id = 0;
      EventLoop::Deadline earliest = now;
      for (const auto& [id, entry] : timers) {
        if (entry.fire_at <= now && (due_id == 0 || entry.fire_at < earliest)) {
          due_id = id;
          earliest = entry.fire_at;
        }
      }
      if (due_id == 0) {
        break;
      }
      auto it = timers.find(due_id);
      auto cb = std::move(it->second.cb);
      timers.erase(it);
      if (cb) {
        cb();
      }
    }
  }
};

}  // namespace

TEST_CASE(
    "RenderScheduler: leading-edge renders immediately and coalesces burst "
    "updates onto a single trailing 16 ms timer") {
  FakeSchedulerEnv env;
  RenderScheduler scheduler{env.MakeCallbacks(), EventLoop::Milliseconds{16}};

  // Leading edge: first Schedule() renders immediately with 0 ms delay.
  scheduler.Schedule();
  CHECK(env.render_count == 1);
  CHECK(env.timers.empty());

  // Burst of 20 updates within the 16 ms window coalesces onto one timer.
  env.AdvanceBy(EventLoop::Milliseconds{5});
  for (int i = 0; i < 20; ++i) {
    scheduler.Schedule();
  }
  CHECK(env.render_count == 1);
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at ==
        EventLoop::Deadline{EventLoop::Milliseconds{1016}});

  // Still inside window at +15 ms: no extra render yet.
  env.AdvanceBy(EventLoop::Milliseconds{10});
  CHECK(env.render_count == 1);
  CHECK(env.timers.size() == 1);

  // At +16 ms: trailing frame flushes cleanly.
  env.AdvanceBy(EventLoop::Milliseconds{1});
  CHECK(env.render_count == 2);
  CHECK(env.timers.empty());

  // After being idle >= 16 ms, the next Schedule() renders immediately again.
  env.AdvanceBy(EventLoop::Milliseconds{20});
  scheduler.Schedule();
  CHECK(env.render_count == 3);
  CHECK(env.timers.empty());
}

TEST_CASE(
    "RenderScheduler: FlushNow bypasses coalescing, cancels pending timer, "
    "and resets the 16 ms pacing window") {
  FakeSchedulerEnv env;
  RenderScheduler scheduler{env.MakeCallbacks(), EventLoop::Milliseconds{16}};

  scheduler.Schedule();
  REQUIRE(env.render_count == 1);

  env.AdvanceBy(EventLoop::Milliseconds{4});
  scheduler.Schedule();
  REQUIRE(env.timers.size() == 1);

  // Interactive keystroke arrives 2 ms later: bypasses timer and renders now.
  env.AdvanceBy(EventLoop::Milliseconds{2});
  scheduler.FlushNow();
  CHECK(env.render_count == 2);
  CHECK(env.timers.empty());
  CHECK(env.cancelled_ids.size() == 1);

  // Another streaming delta 5 ms after FlushNow() coalesces to FlushNow + 16ms.
  env.AdvanceBy(EventLoop::Milliseconds{5});
  scheduler.Schedule();
  CHECK(env.render_count == 2);
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at ==
        EventLoop::Deadline{EventLoop::Milliseconds{1022}});
}

TEST_CASE(
    "RenderScheduler: ScheduleResize renders first resize immediately even "
    "right after a non-resize frame, while coalescing rapid resize bursts") {
  FakeSchedulerEnv env;
  RenderScheduler scheduler{env.MakeCallbacks(), EventLoop::Milliseconds{16}};

  // Initial startup/typing frame at t=1000.
  scheduler.FlushNow();
  REQUIRE(env.render_count == 1);

  // First resize 2 ms later renders immediately (independent resize pacing).
  env.AdvanceBy(EventLoop::Milliseconds{2});
  scheduler.ScheduleResize();
  CHECK(env.render_count == 2);
  CHECK(env.timers.empty());

  // Rapid drag burst 4 ms later coalesces to t = 1002 + 16 = 1018.
  env.AdvanceBy(EventLoop::Milliseconds{4});
  scheduler.ScheduleResize();
  scheduler.ScheduleResize();
  CHECK(env.render_count == 2);
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at ==
        EventLoop::Deadline{EventLoop::Milliseconds{1018}});

  env.AdvanceBy(EventLoop::Milliseconds{12});
  CHECK(env.render_count == 3);
  CHECK(env.timers.empty());

  // A pending streaming timer is also bypassed when a fresh resize arrives.
  env.AdvanceBy(EventLoop::Milliseconds{20});
  scheduler.FlushNow();
  env.AdvanceBy(EventLoop::Milliseconds{3});
  scheduler.Schedule();
  REQUIRE(env.timers.size() == 1);
  scheduler.ScheduleResize();
  CHECK(env.render_count == 5);
  CHECK(env.timers.empty());

  // When a non-resize FlushNow() + Schedule() arms a timer beyond
  // last_resize_at + 16 ms, a resize burst shortens the timer to honor its
  // own 16 ms deadline.
  const EventLoop::Deadline resize_at = env.now;
  env.AdvanceBy(EventLoop::Milliseconds{10});
  scheduler.FlushNow();  // t = resize_at + 10
  env.AdvanceBy(EventLoop::Milliseconds{1});
  scheduler.Schedule();  // arms timer for resize_at + 26
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at ==
        resize_at + EventLoop::Milliseconds{26});

  scheduler.ScheduleResize();  // must shorten to resize_at + 16
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at ==
        resize_at + EventLoop::Milliseconds{16});
}

TEST_CASE(
    "RenderScheduler: FlushIfDirty, Cancel, destructor, and re-entrant "
    "destruction stay safe without dangling timers") {
  FakeSchedulerEnv env;

  SUBCASE(
      "FlushIfDirty flushes pending dirty frame once and no-ops when clean") {
    RenderScheduler scheduler{env.MakeCallbacks(), EventLoop::Milliseconds{16}};
    scheduler.FlushIfDirty();
    CHECK(env.render_count == 0);

    scheduler.Schedule();
    REQUIRE(env.render_count == 1);
    scheduler.FlushIfDirty();
    CHECK(env.render_count == 1);

    env.AdvanceBy(EventLoop::Milliseconds{3});
    scheduler.Schedule();
    REQUIRE(env.timers.size() == 1);

    scheduler.FlushIfDirty();
    CHECK(env.render_count == 2);
    CHECK(env.timers.empty());

    scheduler.FlushIfDirty();
    CHECK(env.render_count == 2);
  }

  SUBCASE(
      "Cancel and Reset clear pending timer and pacing state without render") {
    RenderScheduler scheduler{env.MakeCallbacks(), EventLoop::Milliseconds{16}};
    scheduler.Schedule();
    REQUIRE(env.render_count == 1);

    env.AdvanceBy(EventLoop::Milliseconds{4});
    scheduler.Schedule();
    REQUIRE(env.timers.size() == 1);

    scheduler.Cancel();
    CHECK(env.timers.empty());
    CHECK(env.render_count == 1);
    // Cancelled frame is no longer dirty.
    scheduler.FlushIfDirty();
    CHECK(env.render_count == 1);

    // Cancel preserves pacing window; Reset clears it so Schedule renders now.
    scheduler.Schedule();
    CHECK(env.render_count == 1);
    REQUIRE(env.timers.size() == 1);

    scheduler.Reset();
    CHECK(env.timers.empty());
    scheduler.Schedule();
    CHECK(env.render_count == 2);
  }

  SUBCASE("destructor cancels pending timer and tolerates re-entrant destroy") {
    auto scheduler = std::make_unique<RenderScheduler>(
        env.MakeCallbacks(), EventLoop::Milliseconds{16});
    scheduler->Schedule();
    env.AdvanceBy(EventLoop::Milliseconds{2});
    scheduler->Schedule();
    REQUIRE(env.timers.size() == 1);

    scheduler.reset();
    CHECK(env.timers.empty());
    CHECK(env.cancelled_ids.size() == 1);

    // Re-entrant destruction inside on_render must not touch freed state.
    auto reentrant = std::make_unique<RenderScheduler>(
        env.MakeCallbacks(), EventLoop::Milliseconds{16});
    env.on_render_hook = [&reentrant]() { reentrant.reset(); };
    reentrant->FlushNow();
    CHECK(reentrant == nullptr);
    CHECK(env.render_count == 2);
    env.on_render_hook = {};

    // Re-entrant destruction inside now() must not touch freed state.
    std::unique_ptr<RenderScheduler> destroy_in_now;
    destroy_in_now = std::make_unique<RenderScheduler>(
        RenderScheduler::Callbacks{
            .now =
                [&]() {
                  destroy_in_now.reset();
                  return env.now;
                },
            .schedule_timer = env.MakeCallbacks().schedule_timer,
            .cancel_timer = env.MakeCallbacks().cancel_timer,
            .on_render = env.MakeCallbacks().on_render,
        },
        EventLoop::Milliseconds{16});
    destroy_in_now->Schedule();
    CHECK(destroy_in_now == nullptr);
    CHECK(env.render_count == 2);

    // Re-entrant destruction inside cancel_timer() must not touch freed state.
    std::unique_ptr<RenderScheduler> destroy_in_cancel;
    destroy_in_cancel = std::make_unique<RenderScheduler>(
        RenderScheduler::Callbacks{
            .now = env.MakeCallbacks().now,
            .schedule_timer = env.MakeCallbacks().schedule_timer,
            .cancel_timer =
                [&](OpId id) {
                  env.cancelled_ids.push_back(id);
                  env.timers.erase(id);
                  destroy_in_cancel.reset();
                },
            .on_render = env.MakeCallbacks().on_render,
        },
        EventLoop::Milliseconds{16});
    destroy_in_cancel->ScheduleResize();
    env.AdvanceBy(EventLoop::Milliseconds{10});
    destroy_in_cancel->FlushNow();
    env.AdvanceBy(EventLoop::Milliseconds{1});
    destroy_in_cancel->Schedule();
    REQUIRE(env.timers.size() == 1);
    destroy_in_cancel->ScheduleResize();
    CHECK(destroy_in_cancel == nullptr);
    CHECK(env.timers.empty());
  }
}
