#pragma once

#include <algorithm>
#include <cmath>

namespace pike::tui {

struct ScrollbarThumb {
  int top{0};
  int height{0};
};

// The thumb of a scrollbar over `visible` of `total` rows, on a track that is
// `visible` rows high.
[[nodiscard]] inline ScrollbarThumb ComputeScrollbarThumb(
    int visible, int total, int scroll_top) noexcept {
  if (total <= visible || visible <= 0) return {0, std::max(0, visible)};
  int height = std::max(
      1, static_cast<int>(
             std::lround((static_cast<double>(visible) * visible) / total)));
  if (visible > 1) height = std::min(height, visible - 1);
  const int range = std::max(1, visible - height);
  const int max_top = total - visible;
  const int top = static_cast<int>(std::lround(
      (static_cast<double>(std::clamp(scroll_top, 0, max_top)) / max_top) *
      range));
  return {top, height};
}

// The scroll position with the thumb at `thumb_top` rows down the track.
[[nodiscard]] inline int ScrollTopForThumb(int visible, int total,
                                           int thumb_top) noexcept {
  const int range = visible - ComputeScrollbarThumb(visible, total, 0).height;
  if (range <= 0) return 0;
  return static_cast<int>(std::lround(
      (static_cast<double>(std::clamp(thumb_top, 0, range)) / range) *
      (total - visible)));
}

}  // namespace pike::tui
