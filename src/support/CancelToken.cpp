#include "pike/support/CancelToken.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace pike {

CancelToken::Registration::Registration(
    std::shared_ptr<detail::CancelState> state, std::uint64_t id) noexcept
    : state_(std::move(state)), id_(id) {}

CancelToken::Registration::~Registration() { Reset(); }

CancelToken::Registration::Registration(Registration&& other) noexcept
    : state_(std::move(other.state_)), id_(std::exchange(other.id_, 0)) {}

CancelToken::Registration& CancelToken::Registration::operator=(
    Registration&& other) noexcept {
  if (this != &other) {
    Reset();
    state_ = std::move(other.state_);
    id_ = std::exchange(other.id_, 0);
  }
  return *this;
}

void CancelToken::Registration::Reset() noexcept {
  if (!state_ || id_ == 0) {
    state_.reset();
    id_ = 0;
    return;
  }
  const std::uint64_t target = id_;
  auto& list = state_->callbacks;
  list.erase(std::remove_if(list.begin(), list.end(),
                            [target](const detail::CancelCallbackEntry& entry) {
                              return entry.id == target;
                            }),
             list.end());
  state_.reset();
  id_ = 0;
}

CancelToken::Registration CancelToken::OnCancel(
    std::move_only_function<void()> callback) const {
  if (!callback || !state_) {
    return {};
  }
  if (state_->cancelled.load(std::memory_order_acquire)) {
    callback();
    return {};
  }
  const std::uint64_t id = state_->next_id++;
  state_->callbacks.push_back(detail::CancelCallbackEntry{
      .id = id,
      .callback = std::move(callback),
  });
  return Registration{state_, id};
}

CancelSource::CancelSource()
    : state_(std::make_shared<detail::CancelState>()) {}

void CancelSource::Cancel() {
  if (!state_) {
    return;
  }
  if (state_->cancelled.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  std::vector<detail::CancelCallbackEntry> to_run =
      std::move(state_->callbacks);
  state_->callbacks.clear();
  for (detail::CancelCallbackEntry& entry : to_run) {
    if (entry.callback) {
      entry.callback();
    }
  }
}

}  // namespace pike
