#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ScopedLoopTimer.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace pike::tools {

// The time limits of the requests sent to one MCP server. While the clock is
// paused no request times out; afterwards each has its full time again.
class McpRequestClock {
 public:
  using PauseObserver = std::function<void(bool paused)>;

  explicit McpRequestClock(pike::EventLoop& loop) : loop_(loop) {}

  // Returns the key for `Stop`. `on_timeout` runs at most once.
  [[nodiscard]] std::uint64_t Start(std::chrono::milliseconds timeout,
                                    std::move_only_function<void()> on_timeout);
  void Stop(std::uint64_t key) { requests_.erase(key); }

  // Tells every watcher, who may do anything in response, even destroy the
  // clock.
  void SetPaused(bool paused);
  // Tells `observer` when the clock is paused, at once if it is now, and when
  // it runs again. Ends when the returned handle is released; for the observer
  // the clock then runs, and it may outlive the clock.
  [[nodiscard]] std::shared_ptr<void> Watch(PauseObserver observer);

 private:
  class Watcher;
  struct Request {
    std::chrono::milliseconds timeout{0};
    std::move_only_function<void()> on_timeout{};
    pike::ScopedLoopTimer timer{};
  };
  void Arm(std::uint64_t key, Request& request);

  pike::EventLoop& loop_;
  bool paused_{false};
  std::uint64_t next_key_{1};
  std::unordered_map<std::uint64_t, Request> requests_{};
  std::vector<std::weak_ptr<Watcher>> watchers_{};
  pike::LifetimeOwner<McpRequestClock> lifetime_{this};
};

}  // namespace pike::tools
