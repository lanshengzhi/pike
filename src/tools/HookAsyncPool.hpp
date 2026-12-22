#pragma once

#include <cstddef>
#include <memory>

namespace pike {

template <typename T>
class Task;

class EventLoop;

}  // namespace pike

namespace pike::tools {

// Maximum number of concurrently executing fire-and-forget Lifecycle Hook
// tasks per `HookRunner` (per session). Excess tasks are queued FIFO on the
// single-threaded `EventLoop` (never on OS threads).
inline constexpr std::size_t kMaxConcurrentAsyncHooks = 8;

// Reactor-confined bounded task pool for fire-and-forget Lifecycle Hooks.
// Runs at most `kMaxConcurrentAsyncHooks` tasks at once, queues excess tasks
// in FIFO order, and on `Shutdown()` drops queued unstarted tasks immediately
// and cancels all running task handles. All methods (and the destructor) must
// be called on `loop`.
class AsyncHookPool {
 public:
  explicit AsyncHookPool(pike::EventLoop& loop) noexcept;
  ~AsyncHookPool();
  AsyncHookPool(const AsyncHookPool&) = delete;
  AsyncHookPool& operator=(const AsyncHookPool&) = delete;
  AsyncHookPool(AsyncHookPool&&) = delete;
  AsyncHookPool& operator=(AsyncHookPool&&) = delete;

  void Submit(pike::Task<void> task);
  void Shutdown() noexcept;

 private:
  struct PoolState;
  std::shared_ptr<PoolState> state_;
};

}  // namespace pike::tools
