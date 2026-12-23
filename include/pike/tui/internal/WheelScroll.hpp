#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace pike::tui {

// Converts mouse-wheel events into positive line counts.
//
// When `lines > 0`, returns the configured fixed line count verbatim.
// When `lines == 0` ("auto"), scales velocity between 1 and 6 lines per wheel
// event using an exponentially smoothed inter-event gap:
// - isolated notches and direction changes move 1 line and reset state
// - events closer than `kBurstGapMs` belong to a single notch/high-res burst
//   and move 1 line without accelerating
// - pauses longer than `kGestureGapMs` end the current scroll gesture
// - fractional lines carry over across consecutive ticks within a gesture
class WheelScrollAccelerator {
 public:
  static constexpr std::int64_t kBurstGapMs = 5;
  static constexpr std::int64_t kGestureGapMs = 200;
  static constexpr double kReferenceGapMs = 100.0;
  static constexpr double kMaxAutoLines = 6.0;

  explicit WheelScrollAccelerator(int lines = 0) noexcept
      : lines_(lines > 0 ? lines : 0) {}

  void SetLines(int lines) noexcept {
    lines_ = lines > 0 ? lines : 0;
    Reset();
  }

  void Reset() noexcept {
    last_time_ms_.reset();
    last_direction_ = 0;
    average_gap_ms_.reset();
    carry_ = 0.0;
  }

  // Returns the positive line count for a wheel event in `direction` (<0 up,
  // >0 down) at monotonic timestamp `now_ms` (milliseconds).
  [[nodiscard]] int Next(int direction, std::int64_t now_ms) noexcept {
    if (lines_ > 0) return lines_;
    const int dir = direction < 0 ? -1 : (direction > 0 ? 1 : 0);
    if (dir == 0) return 1;

    const bool has_prev = last_time_ms_.has_value();
    const std::int64_t gap = has_prev ? (now_ms - *last_time_ms_) : 0;
    const bool same_gesture =
        has_prev && dir == last_direction_ && gap >= 0 && gap <= kGestureGapMs;
    last_time_ms_ = now_ms;
    last_direction_ = dir;
    if (!same_gesture) {
      average_gap_ms_.reset();
      carry_ = 0.0;
      return 1;
    }
    if (gap < kBurstGapMs) return 1;

    const double gap_d = static_cast<double>(gap);
    average_gap_ms_ =
        average_gap_ms_.has_value() ? (*average_gap_ms_ + gap_d) * 0.5 : gap_d;
    const double lines =
        std::min(kMaxAutoLines,
                 std::max(1.0, kReferenceGapMs / *average_gap_ms_)) +
        carry_;
    const int whole = static_cast<int>(std::floor(lines));
    carry_ = lines - static_cast<double>(whole);
    return whole;
  }

 private:
  int lines_{0};
  std::optional<std::int64_t> last_time_ms_{};
  int last_direction_{0};
  std::optional<double> average_gap_ms_{};
  double carry_{0.0};
};

}  // namespace pike::tui
