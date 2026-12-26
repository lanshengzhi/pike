// Who watches the clock of an MCP server's requests, without a server.
#include "PropertyTest.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tools/internal/McpRequestClock.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <doctest/doctest.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::test;
using tools::McpRequestClock;

}  // namespace

TEST_CASE("Property: every watcher knows whether the MCP clock is paused") {
  // Two kinds of watchers respond at once when they hear of a pause: one ends
  // it, the other releases the handles of all watchers, its own included.
  enum class Op : std::uint8_t {
    kPause = 0,
    kResume,
    kWatch,
    kWatchToResume,
    kWatchToRelease,
    kRelease,  // The oldest watcher.
  };
  constexpr std::array<std::string_view, 6> kNames = {
      "pause",           "resume",           "watch",
      "watch to resume", "watch to release", "release"};
  EventLoop loop;
  property::Property<Op> property;
  property.print = [&](Op op) {
    return std::string{kNames[static_cast<std::size_t>(op)]};
  };
  property.run =
      [&loop](const std::vector<Op>& ops) -> std::optional<std::string> {
    struct Watcher {
      Op kind{Op::kWatch};
      std::shared_ptr<void> handle{};
      bool told_paused{false};
      bool watching{true};  // The model's view.
    };
    std::vector<std::unique_ptr<Watcher>> watchers;  // Outlive the clock.
    McpRequestClock clock{loop};
    bool paused = false;  // The model.

    const auto release_all = [&]() {
      for (auto& w : watchers) w->handle.reset();
    };
    const auto observe = [&](Watcher& watcher) {
      return [&, me = &watcher](bool now) {
        me->told_paused = now;
        if (!now) return;
        if (me->kind == Op::kWatchToResume) clock.SetPaused(false);
        if (me->kind == Op::kWatchToRelease) release_all();
      };
    };
    // What the model expects of a watcher that hears of a pause. True if there
    // is nobody left to tell.
    const auto hears_pause = [&](const Watcher& watcher) {
      if (watcher.kind == Op::kWatchToResume) paused = false;
      if (watcher.kind == Op::kWatchToRelease) {
        for (auto& w : watchers) w->watching = false;
      }
      return watcher.kind != Op::kWatch;
    };

    for (const Op op : ops) {
      if (op == Op::kPause && !paused) {
        clock.SetPaused(true);
        paused = true;
        for (const auto& w : watchers) {
          if (w->watching && hears_pause(*w)) break;
        }
      } else if (op == Op::kPause || op == Op::kResume) {
        clock.SetPaused(op == Op::kPause);
        paused = op == Op::kPause;
      } else if (op == Op::kRelease) {
        for (auto& w : watchers) {
          if (!w->watching) continue;
          w->watching = false;
          w->handle.reset();
          break;
        }
      } else {
        const bool was_paused = paused;
        Watcher& added = *watchers.emplace_back(std::make_unique<Watcher>(op));
        added.handle = clock.Watch(observe(added));
        if (was_paused) (void)hears_pause(added);
        added.watching = true;  // It has its handle only now.
      }
      for (std::size_t i = 0; i < watchers.size(); ++i) {
        const Watcher& w = *watchers[i];
        if (w.told_paused == (w.watching && paused)) continue;
        return "watcher " + std::to_string(i + 1) + " heard " +
               (w.told_paused ? "paused" : "running") + ", the clock is " +
               (paused ? "paused" : "running") +
               (w.watching ? "" : " and it no longer watches");
      }
    }
    return std::nullopt;
  };
  property::CheckExhaustive<Op>(
      property,
      {Op::kPause, Op::kResume, Op::kWatch, Op::kWatchToResume,
       Op::kWatchToRelease, Op::kRelease},
      {.depth = 6});
}

TEST_CASE("MCP request clock: a watcher may destroy the clock") {
  EventLoop loop;
  auto clock = std::make_unique<McpRequestClock>(loop);
  int told = 0;
  const auto first = clock->Watch([&](bool) {
    ++told;
    clock.reset();
  });
  const auto second = clock->Watch([&](bool) { ++told; });
  clock->SetPaused(true);
  CHECK(clock == nullptr);
  CHECK(told == 1);
}
