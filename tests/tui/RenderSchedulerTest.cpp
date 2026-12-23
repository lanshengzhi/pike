#include "pike/tui/internal/RenderScheduler.hpp"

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

struct FakeEnv {
  EventLoop::Deadline now{Ms{1000}};
  OpId next_id{1};
  struct Entry {
    EventLoop::Deadline at{};
    EventLoop::TimerCallback cb{};
  };
  std::map<OpId, Entry> timers{};
  std::vector<OpId> cancelled{};
  int renders{0};
  std::function<void()> on_render{};

  RenderScheduler::Callbacks Callbacks() {
    return {
        .now = [this] { return now; },
        .schedule_timer =
            [this](Ms d, EventLoop::TimerCallback cb) {
              const OpId id = next_id++;
              timers.emplace(id, Entry{now + d, std::move(cb)});
              return id;
            },
        .cancel_timer =
            [this](OpId id) {
              cancelled.push_back(id);
              timers.erase(id);
            },
        .on_render =
            [this] {
              ++renders;
              if (on_render) on_render();
            },
    };
  }

  void Advance(Ms delta) {
    now += delta;
    while (true) {
      OpId due = 0;
      EventLoop::Deadline earliest = now;
      for (const auto& [id, e] : timers)
        if (e.at <= now && (due == 0 || e.at < earliest)) {
          due = id;
          earliest = e.at;
        }
      if (due == 0) break;
      auto it = timers.find(due);
      auto cb = std::move(it->second.cb);
      timers.erase(it);
      if (cb) cb();
    }
  }
};

}  // namespace

TEST_CASE(
    "RenderScheduler: coalescing, FlushNow, resize, lifecycle, re-entry") {
  SUBCASE(
      "leading-edge, 16ms trailing coalesce, FlushNow, and ScheduleResize") {
    FakeEnv env;
    RenderScheduler s{env.Callbacks(), Ms{16}};

    s.Schedule();
    CHECK(env.renders == 1);
    CHECK(env.timers.empty());
    env.Advance(Ms{5});
    for (int i = 0; i < 20; ++i) s.Schedule();
    CHECK(env.renders == 1);
    REQUIRE(env.timers.size() == 1);
    CHECK(env.timers.begin()->second.at == EventLoop::Deadline{Ms{1016}});
    env.Advance(Ms{10});
    CHECK(env.renders == 1);
    CHECK(env.timers.size() == 1);
    env.Advance(Ms{1});
    CHECK(env.renders == 2);
    CHECK(env.timers.empty());
    env.Advance(Ms{20});
    s.Schedule();
    CHECK(env.renders == 3);
    CHECK(env.timers.empty());

    // FlushNow bypasses coalescing, cancels pending timer, resets 16ms window.
    env.Advance(Ms{4});
    s.Schedule();
    REQUIRE(env.timers.size() == 1);
    env.Advance(Ms{2});
    s.FlushNow();
    CHECK(env.renders == 4);
    CHECK(env.timers.empty());
    CHECK(env.cancelled.size() == 1);
    const auto flushed_at = env.now;
    env.Advance(Ms{5});
    s.Schedule();
    CHECK(env.renders == 4);
    REQUIRE(env.timers.size() == 1);
    CHECK(env.timers.begin()->second.at == flushed_at + Ms{16});

    // ScheduleResize renders first immediately even right after non-resize.
    FakeEnv renv;
    RenderScheduler rs{renv.Callbacks(), Ms{16}};
    rs.FlushNow();
    REQUIRE(renv.renders == 1);
    renv.Advance(Ms{2});
    rs.ScheduleResize();
    CHECK(renv.renders == 2);
    CHECK(renv.timers.empty());
    renv.Advance(Ms{4});
    rs.ScheduleResize();
    rs.ScheduleResize();
    CHECK(renv.renders == 2);
    REQUIRE(renv.timers.size() == 1);
    CHECK(renv.timers.begin()->second.at == EventLoop::Deadline{Ms{1018}});
    renv.Advance(Ms{12});
    CHECK(renv.renders == 3);
    CHECK(renv.timers.empty());

    renv.Advance(Ms{20});
    rs.FlushNow();
    renv.Advance(Ms{3});
    rs.Schedule();
    REQUIRE(renv.timers.size() == 1);
    rs.ScheduleResize();
    CHECK(renv.renders == 5);
    CHECK(renv.timers.empty());

    const auto rat = renv.now;
    renv.Advance(Ms{10});
    rs.FlushNow();
    renv.Advance(Ms{1});
    rs.Schedule();
    REQUIRE(renv.timers.size() == 1);
    CHECK(renv.timers.begin()->second.at == rat + Ms{26});
    rs.ScheduleResize();
    REQUIRE(renv.timers.size() == 1);
    CHECK(renv.timers.begin()->second.at == rat + Ms{16});
  }

  SUBCASE("FlushIfDirty, Cancel/Reset, dtor, and re-entrant destruction") {
    FakeEnv env;
    RenderScheduler s{env.Callbacks(), Ms{16}};
    s.FlushIfDirty();
    CHECK(env.renders == 0);
    s.Schedule();
    REQUIRE(env.renders == 1);
    s.FlushIfDirty();
    CHECK(env.renders == 1);
    env.Advance(Ms{3});
    s.Schedule();
    REQUIRE(env.timers.size() == 1);
    s.FlushIfDirty();
    CHECK(env.renders == 2);
    CHECK(env.timers.empty());
    s.FlushIfDirty();
    CHECK(env.renders == 2);

    env.Advance(Ms{4});
    s.Schedule();
    REQUIRE(env.timers.size() == 1);
    s.Cancel();
    CHECK(env.timers.empty());
    CHECK(env.renders == 2);
    s.FlushIfDirty();
    CHECK(env.renders == 2);
    s.Schedule();
    CHECK(env.renders == 2);
    REQUIRE(env.timers.size() == 1);
    s.Reset();
    CHECK(env.timers.empty());
    s.Schedule();
    CHECK(env.renders == 3);

    // Destructor cancels pending timer; re-entrant destroy in on_render / now /
    // cancel_timer stays safe.
    FakeEnv e2;
    auto p = std::make_unique<RenderScheduler>(e2.Callbacks(), Ms{16});
    p->Schedule();
    e2.Advance(Ms{2});
    p->Schedule();
    REQUIRE(e2.timers.size() == 1);
    p.reset();
    CHECK(e2.timers.empty());
    CHECK(e2.cancelled.size() == 1);

    auto r1 = std::make_unique<RenderScheduler>(e2.Callbacks(), Ms{16});
    e2.on_render = [&r1] { r1.reset(); };
    r1->FlushNow();
    CHECK(r1 == nullptr);
    CHECK(e2.renders == 2);
    e2.on_render = {};

    std::unique_ptr<RenderScheduler> r2;
    auto c2 = e2.Callbacks();
    c2.now = [&] {
      r2.reset();
      return e2.now;
    };
    r2 = std::make_unique<RenderScheduler>(std::move(c2), Ms{16});
    r2->Schedule();
    CHECK(r2 == nullptr);
    CHECK(e2.renders == 2);

    std::unique_ptr<RenderScheduler> r3;
    auto c3 = e2.Callbacks();
    c3.cancel_timer = [&](OpId id) {
      e2.cancelled.push_back(id);
      e2.timers.erase(id);
      r3.reset();
    };
    r3 = std::make_unique<RenderScheduler>(std::move(c3), Ms{16});
    r3->ScheduleResize();
    e2.Advance(Ms{10});
    r3->FlushNow();
    e2.Advance(Ms{1});
    r3->Schedule();
    REQUIRE(e2.timers.size() == 1);
    r3->ScheduleResize();
    CHECK(r3 == nullptr);
    CHECK(e2.timers.empty());
  }
}
