#include "pike/tools/internal/McpRequestClock.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace pike::tools {

class McpRequestClock::Watcher {
 public:
  explicit Watcher(PauseObserver observer) : observer_(std::move(observer)) {}
  ~Watcher() { Tell(false); }
  Watcher(const Watcher&) = delete;
  Watcher& operator=(const Watcher&) = delete;
  Watcher(Watcher&&) = delete;
  Watcher& operator=(Watcher&&) = delete;

  void Tell(bool paused) {
    if (std::exchange(paused_, paused) != paused) observer_(paused);
  }

 private:
  PauseObserver observer_;
  bool paused_{false};
};

std::uint64_t McpRequestClock::Start(
    std::chrono::milliseconds timeout,
    std::move_only_function<void()> on_timeout) {
  const std::uint64_t key = next_key_++;
  Request& request = requests_[key];
  request.timeout = timeout;
  request.on_timeout = std::move(on_timeout);
  if (!paused_) Arm(key, request);
  return key;
}

void McpRequestClock::SetPaused(bool paused) {
  if (std::exchange(paused_, paused) == paused) return;
  for (auto& [key, request] : requests_) {
    if (paused) {
      request.timer.Cancel();
    } else {
      Arm(key, request);
    }
  }
  const auto self = lifetime_.Weak();
  const auto watchers = watchers_;
  for (const auto& weak : watchers) {
    const auto watcher = weak.lock();
    if (watcher == nullptr) continue;
    watcher->Tell(paused);
    // If the watcher changed the state again, the others know that already.
    if (!self.Alive() || paused_ != paused) return;
  }
}

std::shared_ptr<void> McpRequestClock::Watch(PauseObserver observer) {
  std::erase_if(watchers_, [](const auto& weak) { return weak.expired(); });
  auto watcher = std::make_shared<Watcher>(std::move(observer));
  watchers_.push_back(watcher);
  watcher->Tell(paused_);
  return watcher;
}

void McpRequestClock::Arm(std::uint64_t key, Request& request) {
  request.timer.ScheduleAfter(loop_, request.timeout, [this, key]() {
    const auto it = requests_.find(key);
    if (it == requests_.end()) return;
    auto on_timeout = std::move(it->second.on_timeout);
    requests_.erase(it);
    on_timeout();  // May destroy the clock.
  });
}

}  // namespace pike::tools
