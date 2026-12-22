#include "HookAsyncPool.hpp"

#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Task.hpp"

#include <deque>
#include <unordered_map>
#include <utility>

namespace pike::tools {

struct AsyncHookPool::PoolState : std::enable_shared_from_this<PoolState> {
  explicit PoolState(pike::EventLoop& lp) : loop(lp), lifetime(this) {}
  PoolState(const PoolState&) = delete;
  PoolState& operator=(const PoolState&) = delete;
  PoolState(PoolState&&) = delete;
  PoolState& operator=(PoolState&&) = delete;
  ~PoolState() { Shutdown(); }

  pike::EventLoop& loop;
  bool stopped{false};
  bool pumping{false};
  std::size_t running{0};
  std::uint64_t next_slot_id{0};
  std::deque<pike::Task<void>> queue{};
  std::unordered_map<std::uint64_t, pike::AsyncOp> active_ops{};
  pike::LifetimeOwner<PoolState> lifetime{this};

  void Submit(pike::Task<void> task) {
    auto keep_alive = shared_from_this();
    if (stopped || !task.Valid()) return;
    if (running < kMaxConcurrentAsyncHooks) {
      StartOne(std::move(task));
    } else {
      queue.push_back(std::move(task));
    }
  }

  void Shutdown() noexcept {
    stopped = true;
    lifetime.Invalidate();
    pumping = false;
    queue.clear();
    std::unordered_map<std::uint64_t, pike::AsyncOp> to_cancel{};
    to_cancel.swap(active_ops);
    running = 0;
    for (auto& entry : to_cancel) {
      entry.second.Cancel();
    }
  }

  void StartOne(pike::Task<void> task) {
    auto keep_alive = shared_from_this();
    const std::uint64_t slot_id = ++next_slot_id;
    active_ops.emplace(slot_id, pike::AsyncOp{});
    ++running;
    pike::AsyncOp op = pike::StartTask(
        loop, std::move(task), [weak = lifetime.Weak(), slot_id]() mutable {
          if (PoolState* self = weak.Get(); self != nullptr) {
            self->OnSlotDone(slot_id);
          }
        });
    const auto it = active_ops.find(slot_id);
    if (it != active_ops.end()) {
      it->second = std::move(op);
    } else {
      op.Cancel();
    }
  }

  void OnSlotDone(std::uint64_t slot_id) {
    auto keep_alive = shared_from_this();
    const auto it = active_ops.find(slot_id);
    if (it == active_ops.end()) return;
    pike::AsyncOp finished = std::move(it->second);
    active_ops.erase(it);
    if (running > 0) --running;
    if (stopped) return;
    Pump();
  }

  void Pump() {
    auto keep_alive = shared_from_this();
    if (pumping || stopped) return;
    pumping = true;
    while (!stopped && running < kMaxConcurrentAsyncHooks && !queue.empty()) {
      pike::Task<void> next = std::move(queue.front());
      queue.pop_front();
      if (!next.Valid()) continue;
      StartOne(std::move(next));
    }
    pumping = false;
  }
};

AsyncHookPool::AsyncHookPool(pike::EventLoop& loop) noexcept
    : state_(std::make_shared<PoolState>(loop)) {}

AsyncHookPool::~AsyncHookPool() { Shutdown(); }

void AsyncHookPool::Submit(pike::Task<void> task) {
  auto keep_alive = state_;
  if (keep_alive) keep_alive->Submit(std::move(task));
}

void AsyncHookPool::Shutdown() noexcept {
  auto keep_alive = state_;
  if (keep_alive) keep_alive->Shutdown();
}

}  // namespace pike::tools
