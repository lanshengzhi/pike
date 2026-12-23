#include "pike/tui/internal/WheelScroll.hpp"

#include <doctest/doctest.h>

#include <cstdint>
#include <initializer_list>
#include <vector>

namespace {

using pike::tui::WheelScrollAccelerator;

std::vector<int> FeedTicks(WheelScrollAccelerator& accel,
                           std::initializer_list<std::int64_t> times_ms,
                           int direction = 1) {
  std::vector<int> steps;
  steps.reserve(times_ms.size());
  for (const std::int64_t t : times_ms) {
    steps.push_back(accel.Next(direction, t));
  }
  return steps;
}

}  // namespace

TEST_CASE("WheelScrollAccelerator: fixed lines, velocity ramp, bursts, gaps") {
  SUBCASE("honors fixed positive line counts regardless of timing") {
    WheelScrollAccelerator accel{3};
    CHECK(FeedTicks(accel, {0, 10, 20, 1000}) == std::vector<int>{3, 3, 3, 3});
    accel.SetLines(7);
    CHECK(FeedTicks(accel, {2000, 2005, 2010}, -1) ==
          std::vector<int>{7, 7, 7});
    accel.SetLines(0);
    CHECK(accel.Next(1, 3000) == 1);
  }

  SUBCASE("scales auto mode from 1 line on slow ticks up to 6 on rapid spins") {
    WheelScrollAccelerator accel{0};
    // Slow ticks (>= 100ms apart) stay at 1 line.
    CHECK(FeedTicks(accel, {0, 150, 300, 450}) == std::vector<int>{1, 1, 1, 1});
    // Medium spin (50ms apart) accelerates to 2 lines after gesture gap reset.
    CHECK(FeedTicks(accel, {1000, 1050, 1100, 1150}) ==
          std::vector<int>{1, 2, 2, 2});
    // Fast spin (20ms apart) accelerates to 5 lines.
    CHECK(FeedTicks(accel, {2000, 2020, 2040, 2060}) ==
          std::vector<int>{1, 5, 5, 5});
    // Very fast spin (10ms apart) caps at 6 lines.
    CHECK(FeedTicks(accel, {3000, 3010, 3020, 3030}) ==
          std::vector<int>{1, 6, 6, 6});
  }

  SUBCASE("ramps smoothly when spin accelerates from slow to fast") {
    WheelScrollAccelerator accel{0};
    // Gaps: 100, 60, 30, 15, 10, 10, 10ms -> smoothed average ramps to cap 6.
    const auto steps = FeedTicks(accel, {0, 100, 160, 190, 205, 215, 225, 235});
    REQUIRE(steps.size() == 8);
    CHECK(steps.front() == 1);
    CHECK(steps.back() == 6);
    for (std::size_t i = 1; i < steps.size(); ++i) {
      CHECK(steps[i] >= steps[i - 1]);
      CHECK(steps[i] <= 6);
    }
  }

  SUBCASE("does not accelerate sub-5ms bursts belonging to a single notch") {
    WheelScrollAccelerator accel{0};
    CHECK(FeedTicks(accel, {0, 3, 6, 9}) == std::vector<int>{1, 1, 1, 1});
  }

  SUBCASE("resets acceleration on direction reversal, gesture gap, and Reset") {
    WheelScrollAccelerator accel{0};
    CHECK(FeedTicks(accel, {0, 20, 40}, 1) == std::vector<int>{1, 5, 5});
    // Direction change resets immediately to 1 line.
    CHECK(accel.Next(-1, 60) == 1);
    // Pause > 200ms resets gesture.
    CHECK(FeedTicks(accel, {500, 520}, -1) == std::vector<int>{1, 5});
    // Explicit Reset clears velocity state.
    accel.Reset();
    CHECK(accel.Next(-1, 540) == 1);
  }

  SUBCASE("carries fractional lines across consecutive ticks") {
    WheelScrollAccelerator accel{0};
    // 40ms gap -> 100/40 = 2.5 lines/tick -> alternating 2 and 3.
    CHECK(FeedTicks(accel, {0, 40, 80, 120, 160}) ==
          std::vector<int>{1, 2, 3, 2, 3});
  }
}
