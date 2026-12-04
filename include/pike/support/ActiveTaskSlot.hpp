#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Task.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <type_traits>
#include <utility>

namespace pike {

namespace detail {

template <typename>
struct TaskValueType;

template <typename T>
struct TaskValueType<Task<T>> {
  using Type = T;
};

}  // namespace detail

// Re-entrancy-safe, RAII single-slot lifecycle guard for an in-flight async
// task, `AsyncOp`, `CancelSource`, and/or custom cancel hook on the
// single-threaded `EventLoop` (ADR-0001).
//
// Invariants:
// - Replacing the slot (`Begin()`, `Start()`, `Replace()`, `ReplaceCancel()`)
//   cancels any prior in-flight operation first and advances the monotonic
//   generation counter so stale completions are ignored.
// - `Cancel()` detaches all member state onto the stack before invoking
//   cancellation callbacks so synchronous hooks may safely destroy the owner
//   or start a replacement operation re-entrantly.
// - Destroying an `ActiveTaskSlot` cancels any active operation automatically.
class ActiveTaskSlot {
 public:
  ActiveTaskSlot() = default;
  ~ActiveTaskSlot();

  ActiveTaskSlot(const ActiveTaskSlot&) = delete;
  ActiveTaskSlot& operator=(const ActiveTaskSlot&) = delete;
  ActiveTaskSlot(ActiveTaskSlot&&) = delete;
  ActiveTaskSlot& operator=(ActiveTaskSlot&&) = delete;

  [[nodiscard]] bool Active() const noexcept { return active_; }
  [[nodiscard]] explicit operator bool() const noexcept { return active_; }
  [[nodiscard]] std::uint64_t Generation() const noexcept {
    return generation_;
  }
  [[nodiscard]] bool IsCurrent(std::uint64_t gen) const noexcept {
    return active_ && generation_ == gen;
  }

  // Returns the active generation's `CancelToken`, or an inert non-cancellable
  // token when the slot is inactive.
  [[nodiscard]] CancelToken Token() const noexcept;

  // Cancels any active operation, advances the generation counter, marks the
  // slot active with a fresh `CancelSource`, and returns the new generation.
  [[nodiscard]] std::uint64_t Begin();

  void AttachOp(std::uint64_t gen, AsyncOp pending) noexcept;
  void AttachCancel(std::uint64_t gen,
                    std::move_only_function<void()> hook) noexcept;

  // Disarms the slot without invoking cancellation callbacks. `Clear(gen)` is
  // a no-op if `gen` is no longer the current generation.
  void Clear(std::uint64_t gen) noexcept;
  void Clear() noexcept;

  // Cancels any active operation and clears the slot. Safe under re-entrant
  // owner destruction or replacement from synchronous cancel callbacks.
  void Cancel();

  // Replaces any active operation with `pending`. Passing an empty `AsyncOp`
  // cancels the current slot and leaves it inactive.
  void Replace(AsyncOp pending);

  // Replaces any active operation with a custom cancel hook. Passing an empty
  // callable cancels the current slot and leaves it inactive.
  void ReplaceCancel(std::move_only_function<void()> hook);

  // Replaces any active operation by starting the `Task<T>` produced by
  // `make_task(CancelToken)` on `loop`. Clears the slot before invoking
  // `on_complete` so `on_complete` may safely inspect `!Active()`, chain a
  // replacement task, or destroy the owner.
  template <typename MakeTaskFn, typename OnCompleteFn = std::nullptr_t>
  std::uint64_t Start(EventLoop& loop, MakeTaskFn&& make_task,
                      OnCompleteFn&& on_complete = nullptr) {
    const WeakHandle<ActiveTaskSlot> weak = lifetime_.Weak();
    const std::uint64_t gen = Begin();
    if (!weak.Alive() || !IsCurrent(gen)) {
      return gen;
    }

    auto task = std::forward<MakeTaskFn>(make_task)(Token());
    if (!weak.Alive() || !IsCurrent(gen)) {
      return gen;
    }

    using ValueT =
        typename detail::TaskValueType<std::decay_t<decltype(task)>>::Type;
    AsyncOp op{};
    if constexpr (std::is_void_v<ValueT>) {
      op = StartTask(
          loop, std::move(task),
          [weak, gen, cb = std::forward<OnCompleteFn>(on_complete)]() mutable {
            ActiveTaskSlot* self = weak.Get();
            if (self == nullptr || !self->IsCurrent(gen)) {
              return;
            }
            self->Clear(gen);
            if constexpr (!std::is_same_v<std::decay_t<OnCompleteFn>,
                                          std::nullptr_t>) {
              auto local_cb = std::move(cb);
              if constexpr (requires { static_cast<bool>(local_cb); }) {
                if (!local_cb) {
                  return;
                }
              }
              local_cb();
            }
          });
    } else {
      op = StartTask(
          loop, std::move(task),
          [weak, gen,
           cb = std::forward<OnCompleteFn>(on_complete)](ValueT value) mutable {
            ActiveTaskSlot* self = weak.Get();
            if (self == nullptr || !self->IsCurrent(gen)) {
              return;
            }
            self->Clear(gen);
            if constexpr (!std::is_same_v<std::decay_t<OnCompleteFn>,
                                          std::nullptr_t>) {
              auto local_cb = std::move(cb);
              if constexpr (requires { static_cast<bool>(local_cb); }) {
                if (!local_cb) {
                  return;
                }
              }
              local_cb(std::move(value));
            }
          });
    }

    if (ActiveTaskSlot* self = weak.Get();
        self != nullptr && self->IsCurrent(gen)) {
      self->AttachOp(gen, std::move(op));
    } else {
      op.Cancel();
    }
    return gen;
  }

 private:
  bool active_{false};
  std::uint64_t generation_{0U};
  CancelSource cancel_{};
  AsyncOp op_{};
  std::move_only_function<void()> on_cancel_{};
  LifetimeOwner<ActiveTaskSlot> lifetime_{this};
};

}  // namespace pike
