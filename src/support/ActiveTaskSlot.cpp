#include "pike/support/ActiveTaskSlot.hpp"

#include <utility>

namespace pike {

ActiveTaskSlot::~ActiveTaskSlot() {
  lifetime_.Invalidate();
  Cancel();
}

CancelToken ActiveTaskSlot::Token() const noexcept {
  return active_ ? cancel_.Token() : CancelToken{};
}

std::uint64_t ActiveTaskSlot::Begin() {
  const WeakHandle<ActiveTaskSlot> weak = lifetime_.Weak();
  Cancel();
  if (!weak.Alive()) {
    return 0U;
  }
  ++generation_;
  active_ = true;
  cancel_ = CancelSource{};
  op_ = {};
  on_cancel_ = {};
  return generation_;
}

void ActiveTaskSlot::AttachOp(std::uint64_t gen, AsyncOp pending) noexcept {
  if (IsCurrent(gen)) {
    op_ = std::move(pending);
  }
}

void ActiveTaskSlot::AttachCancel(
    std::uint64_t gen, std::move_only_function<void()> hook) noexcept {
  if (IsCurrent(gen)) {
    on_cancel_ = std::move(hook);
  }
}

void ActiveTaskSlot::Clear(std::uint64_t gen) noexcept {
  if (generation_ == gen) {
    active_ = false;
    op_ = {};
    on_cancel_ = {};
  }
}

void ActiveTaskSlot::Clear() noexcept {
  active_ = false;
  op_ = {};
  on_cancel_ = {};
}

void ActiveTaskSlot::Cancel() {
  if (!active_) {
    return;
  }
  // Detach all member state onto the stack before invoking synchronous
  // cancellation callbacks so hooks may destroy or replace `*this` safely.
  active_ = false;
  ++generation_;
  CancelSource local_cancel = std::move(cancel_);
  AsyncOp local_op = std::move(op_);
  std::move_only_function<void()> local_hook = std::move(on_cancel_);
  cancel_ = CancelSource{};
  op_ = {};
  on_cancel_ = {};
  local_cancel.Cancel();
  local_op.Cancel();
  if (local_hook) {
    local_hook();
  }
}

void ActiveTaskSlot::Replace(AsyncOp pending) {
  const WeakHandle<ActiveTaskSlot> weak = lifetime_.Weak();
  Cancel();
  if (!weak.Alive()) {
    pending.Cancel();
    return;
  }
  if (pending.op == 0U && !pending.cancel) {
    return;
  }
  const std::uint64_t gen = Begin();
  if (!weak.Alive()) {
    pending.Cancel();
    return;
  }
  AttachOp(gen, std::move(pending));
}

void ActiveTaskSlot::ReplaceCancel(std::move_only_function<void()> hook) {
  const WeakHandle<ActiveTaskSlot> weak = lifetime_.Weak();
  Cancel();
  if (!weak.Alive() || !hook) {
    return;
  }
  const std::uint64_t gen = Begin();
  if (!weak.Alive()) {
    return;
  }
  AttachCancel(gen, std::move(hook));
}

}  // namespace pike
