#pragma once

#include "pike/support/EventLoop.hpp"

#include <cstdint>
#include <optional>

namespace pike::tui::detail {

// A question acquires the keyboard once, after its first complete frame and
// 500 ms without a key. Redrawing the same question leaves focus alone.
class QuestionFocus {
 public:
  using Time = EventLoop::Deadline;

  void Follow(bool open, bool replaced = false) noexcept {
    if (open == open_ && !replaced) return;
    open_ = open;
    ++generation_;
    ready_at_.reset();
  }

  [[nodiscard]] std::uint64_t Generation() const noexcept {
    return generation_;
  }

  void Drawn(std::uint64_t generation, Time now) noexcept {
    if (open_ && generation == generation_ && !ready_at_) {
      ready_at_ = now + kQuiet;
    }
  }

  // Use the arrival time for the whole read, even when dispatching a key
  // draws a question or takes long enough for the quiet period to expire.
  [[nodiscard]] bool TakesKey(Time arrived, Time now) noexcept {
    if (!open_ || !ready_at_) return false;
    if (arrived >= *ready_at_) return true;
    ready_at_ = now + kQuiet;
    return false;
  }

 private:
  static constexpr EventLoop::Milliseconds kQuiet{500};
  bool open_{false};
  std::uint64_t generation_{0};
  std::optional<Time> ready_at_{};
};

}  // namespace pike::tui::detail
