#include "pike/tui/RenderScheduler.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace {

using pike::EventLoop;
using pike::OpId;
using pike::tui::RenderScheduler;
using Ms = EventLoop::Milliseconds;

struct FakeSchedulerEnv {
  EventLoop::Deadline now{Ms{1000}};
  OpId next_timer_id{1};
  struct TimerEntry {
    EventLoop::Deadline fire_at{};
    EventLoop::TimerCallback cb{};
  };
  std::map<OpId, TimerEntry> timers{};
  std::vector<OpId> cancelled_ids{};
  int render_count{0};
  std::function<void()> on_render_hook{};

  RenderScheduler::Callbacks MakeCallbacks() {
    return {
        .now = [this]() { return now; },
        .schedule_timer =
            [this](Ms delay, EventLoop::TimerCallback cb) {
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
              if (on_render_hook) on_render_hook();
            },
    };
  }

  void AdvanceBy(Ms delta) {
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
      if (due_id == 0) break;
      auto it = timers.find(due_id);
      auto cb = std::move(it->second.cb);
      timers.erase(it);
      if (cb) cb();
    }
  }
};

}  // namespace

TEST_CASE(
    "RenderScheduler: leading-edge renders immediately and coalesces burst "
    "updates onto a single trailing 16 ms timer") {
  FakeSchedulerEnv env;
  RenderScheduler s{env.MakeCallbacks(), Ms{16}};

  s.Schedule();
  CHECK(env.render_count == 1);
  CHECK(env.timers.empty());

  env.AdvanceBy(Ms{5});
  for (int i = 0; i < 20; ++i) s.Schedule();
  CHECK(env.render_count == 1);
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at == EventLoop::Deadline{Ms{1016}});

  env.AdvanceBy(Ms{10});
  CHECK(env.render_count == 1);
  CHECK(env.timers.size() == 1);

  env.AdvanceBy(Ms{1});
  CHECK(env.render_count == 2);
  CHECK(env.timers.empty());

  env.AdvanceBy(Ms{20});
  s.Schedule();
  CHECK(env.render_count == 3);
  CHECK(env.timers.empty());
}

TEST_CASE(
    "RenderScheduler: FlushNow bypasses coalescing, cancels pending timer, "
    "and resets the 16 ms pacing window") {
  FakeSchedulerEnv env;
  RenderScheduler s{env.MakeCallbacks(), Ms{16}};

  s.Schedule();
  REQUIRE(env.render_count == 1);

  env.AdvanceBy(Ms{4});
  s.Schedule();
  REQUIRE(env.timers.size() == 1);

  env.AdvanceBy(Ms{2});
  s.FlushNow();
  CHECK(env.render_count == 2);
  CHECK(env.timers.empty());
  CHECK(env.cancelled_ids.size() == 1);

  env.AdvanceBy(Ms{5});
  s.Schedule();
  CHECK(env.render_count == 2);
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at == EventLoop::Deadline{Ms{1022}});
}

TEST_CASE(
    "RenderScheduler: ScheduleResize renders first resize immediately even "
    "right after a non-resize frame, while coalescing rapid resize bursts") {
  FakeSchedulerEnv env;
  RenderScheduler s{env.MakeCallbacks(), Ms{16}};

  s.FlushNow();
  REQUIRE(env.render_count == 1);

  env.AdvanceBy(Ms{2});
  s.ScheduleResize();
  CHECK(env.render_count == 2);
  CHECK(env.timers.empty());

  env.AdvanceBy(Ms{4});
  s.ScheduleResize();
  s.ScheduleResize();
  CHECK(env.render_count == 2);
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at == EventLoop::Deadline{Ms{1018}});

  env.AdvanceBy(Ms{12});
  CHECK(env.render_count == 3);
  CHECK(env.timers.empty());

  env.AdvanceBy(Ms{20});
  s.FlushNow();
  env.AdvanceBy(Ms{3});
  s.Schedule();
  REQUIRE(env.timers.size() == 1);
  s.ScheduleResize();
  CHECK(env.render_count == 5);
  CHECK(env.timers.empty());

  const EventLoop::Deadline resize_at = env.now;
  env.AdvanceBy(Ms{10});
  s.FlushNow();
  env.AdvanceBy(Ms{1});
  s.Schedule();
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at == resize_at + Ms{26});

  s.ScheduleResize();
  REQUIRE(env.timers.size() == 1);
  CHECK(env.timers.begin()->second.fire_at == resize_at + Ms{16});
}

TEST_CASE(
    "RenderScheduler: FlushIfDirty, Cancel, destructor, and re-entrant "
    "destruction stay safe without dangling timers") {
  FakeSchedulerEnv env;

  SUBCASE(
      "FlushIfDirty flushes pending dirty frame once and no-ops when clean") {
    RenderScheduler s{env.MakeCallbacks(), Ms{16}};
    s.FlushIfDirty();
    CHECK(env.render_count == 0);

    s.Schedule();
    REQUIRE(env.render_count == 1);
    s.FlushIfDirty();
    CHECK(env.render_count == 1);

    env.AdvanceBy(Ms{3});
    s.Schedule();
    REQUIRE(env.timers.size() == 1);

    s.FlushIfDirty();
    CHECK(env.render_count == 2);
    CHECK(env.timers.empty());

    s.FlushIfDirty();
    CHECK(env.render_count == 2);
  }

  SUBCASE(
      "Cancel and Reset clear pending timer and pacing state without render") {
    RenderScheduler s{env.MakeCallbacks(), Ms{16}};
    s.Schedule();
    REQUIRE(env.render_count == 1);

    env.AdvanceBy(Ms{4});
    s.Schedule();
    REQUIRE(env.timers.size() == 1);

    s.Cancel();
    CHECK(env.timers.empty());
    CHECK(env.render_count == 1);
    s.FlushIfDirty();
    CHECK(env.render_count == 1);

    s.Schedule();
    CHECK(env.render_count == 1);
    REQUIRE(env.timers.size() == 1);

    s.Reset();
    CHECK(env.timers.empty());
    s.Schedule();
    CHECK(env.render_count == 2);
  }

  SUBCASE("destructor cancels pending timer and tolerates re-entrant destroy") {
    auto s = std::make_unique<RenderScheduler>(env.MakeCallbacks(), Ms{16});
    s->Schedule();
    env.AdvanceBy(Ms{2});
    s->Schedule();
    REQUIRE(env.timers.size() == 1);
    s.reset();
    CHECK(env.timers.empty());
    CHECK(env.cancelled_ids.size() == 1);

    // Re-entrant destruction inside on_render.
    auto reentrant =
        std::make_unique<RenderScheduler>(env.MakeCallbacks(), Ms{16});
    env.on_render_hook = [&reentrant]() { reentrant.reset(); };
    reentrant->FlushNow();
    CHECK(reentrant == nullptr);
    CHECK(env.render_count == 2);
    env.on_render_hook = {};

    // Re-entrant destruction inside now().
    std::unique_ptr<RenderScheduler> in_now;
    auto now_cbs = env.MakeCallbacks();
    now_cbs.now = [&]() {
      in_now.reset();
      return env.now;
    };
    in_now = std::make_unique<RenderScheduler>(std::move(now_cbs), Ms{16});
    in_now->Schedule();
    CHECK(in_now == nullptr);
    CHECK(env.render_count == 2);

    // Re-entrant destruction inside cancel_timer().
    std::unique_ptr<RenderScheduler> in_cancel;
    auto cancel_cbs = env.MakeCallbacks();
    cancel_cbs.cancel_timer = [&](OpId id) {
      env.cancelled_ids.push_back(id);
      env.timers.erase(id);
      in_cancel.reset();
    };
    in_cancel =
        std::make_unique<RenderScheduler>(std::move(cancel_cbs), Ms{16});
    in_cancel->ScheduleResize();
    env.AdvanceBy(Ms{10});
    in_cancel->FlushNow();
    env.AdvanceBy(Ms{1});
    in_cancel->Schedule();
    REQUIRE(env.timers.size() == 1);
    in_cancel->ScheduleResize();
    CHECK(in_cancel == nullptr);
    CHECK(env.timers.empty());
  }
}
