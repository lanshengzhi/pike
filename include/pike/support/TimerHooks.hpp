#pragma once

#include "pike/support/EventLoop.hpp"

#include <functional>

namespace pike {

// Timer scheduling hooks used by ScopedTimer and HttpClient/AI clock seams.
// `schedule(delay, cb)` only enqueues `cb` to run asynchronously after at least
// `delay` (it must never invoke `cb` synchronously before returning) and
// returns a non-zero handle that `cancel(handle)` can cancel. When both
// `schedule` and `cancel` are empty, timers schedule on the EventLoop instead.
struct TimerHooks {
  std::function<OpId(EventLoop::Milliseconds, EventLoop::TimerCallback)>
      schedule{};
  std::function<void(OpId)> cancel{};

  [[nodiscard]] bool Enabled() const noexcept {
    return static_cast<bool>(schedule) && static_cast<bool>(cancel);
  }
};

}  // namespace pike
