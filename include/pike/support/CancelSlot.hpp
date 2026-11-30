#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/Task.hpp"

#include <cstdint>
#include <functional>
#include <utility>

namespace pike {

// Re-entrancy-safe slot owning a single in-flight async operation (coroutine
// `AsyncOp`, `CancelSource`, and/or custom cancel hook) keyed by a monotonic
// generation counter.
struct CancelSlot {
  bool active{false};
  std::uint64_t generation{0U};
  CancelSource cancel{};
  AsyncOp op{};
  std::move_only_function<void()> on_cancel{};

  [[nodiscard]] std::uint64_t Begin() {
    Cancel();
    ++generation;
    active = true;
    cancel = CancelSource{};
    op = {};
    on_cancel = {};
    return generation;
  }

  [[nodiscard]] bool IsCurrent(std::uint64_t gen) const noexcept {
    return active && generation == gen;
  }

  void AttachOp(std::uint64_t gen, AsyncOp pending) noexcept {
    if (IsCurrent(gen)) {
      op = std::move(pending);
    }
  }

  void AttachCancel(std::uint64_t gen,
                    std::move_only_function<void()> hook) noexcept {
    if (IsCurrent(gen)) {
      on_cancel = std::move(hook);
    }
  }

  void Clear(std::uint64_t gen) noexcept {
    if (generation == gen) {
      active = false;
      op = {};
      on_cancel = {};
    }
  }

  void Cancel() {
    if (!active) {
      return;
    }
    // Detach all member state onto the stack BEFORE signalling cancellation so
    // synchronous cancellation callbacks may safely destroy the owner or start
    // a replacement operation re-entrantly.
    active = false;
    ++generation;
    auto local_cancel = std::move(cancel);
    auto local_op = std::move(op);
    auto local_hook = std::move(on_cancel);
    cancel = CancelSource{};
    op = {};
    on_cancel = {};
    local_cancel.Cancel();
    local_op.Cancel();
    if (local_hook) {
      local_hook();
    }
  }
};

}  // namespace pike
