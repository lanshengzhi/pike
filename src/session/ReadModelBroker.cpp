#include "ReadModelBroker.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace pike::session {

ReadModelBroker::ReadModelBroker(ReadModelBase initial_state,
                                 std::size_t default_capacity)
    : state_(std::move(initial_state)),
      default_capacity_(default_capacity == 0 ? 1 : default_capacity) {}

void ReadModelBroker::Publish(ReadModelPatchPayload payload) {
  ReadModelPatch patch{.revision = state_.revision + 1,
                       .payload = std::move(payload)};
  ApplyReadModelPatchInPlace(state_, patch);
  outbox_.push_back(std::move(patch));
  if (notifying_) {
    return;
  }
  notifying_ = true;
  while (!outbox_.empty()) {
    ReadModelPatch next = std::move(outbox_.front());
    outbox_.pop_front();
    Notify(next);
  }
  notifying_ = false;
  std::erase_if(subscribers_, [](const std::unique_ptr<Subscriber>& sub) {
    return sub->unsubscribed;
  });
}

void ReadModelBroker::Notify(const ReadModelPatch& patch) {
  for (std::size_t i = 0; i < subscribers_.size(); ++i) {
    Subscriber* subscriber = subscribers_[i].get();
    if (subscriber->unsubscribed ||
        patch.revision <= subscriber->notified_revision) {
      continue;
    }
    subscriber->notified_revision = patch.revision;
    if (subscriber->live) {
      subscriber->live(ReadModelEvent{patch});
      if (subscriber->unsubscribed) {
        continue;
      }
    }
    if (subscriber->overflowed) {
      continue;
    }
    if (subscriber->pending.size() >= subscriber->capacity) {
      subscriber->pending.clear();
      subscriber->overflowed = true;
      continue;
    }
    subscriber->pending.push_back(ReadModelEvent{patch});
  }
}

std::uint64_t ReadModelBroker::Subscribe(
    std::size_t capacity, std::function<void(const ReadModelEvent&)> live) {
  auto subscriber = std::make_unique<Subscriber>();
  subscriber->id = next_subscription_id_++;
  subscriber->capacity = capacity == 0 ? default_capacity_ : capacity;
  if (subscriber->capacity == 0) {
    subscriber->capacity = 1;
  }
  subscriber->live = std::move(live);
  subscriber->notified_revision = state_.revision;
  const ReadModelEvent initial = ReadModelEvent{state_};
  const std::uint64_t id = subscriber->id;
  subscribers_.push_back(std::move(subscriber));
  Subscriber& registered = *subscribers_.back();
  registered.pending.push_back(initial);
  if (registered.live) {
    registered.live(initial);
  }
  return id;
}

void ReadModelBroker::Unsubscribe(std::uint64_t id) noexcept {
  for (auto it = subscribers_.begin(); it != subscribers_.end(); ++it) {
    if ((*it)->id != id) {
      continue;
    }
    (*it)->unsubscribed = true;
    (*it)->live = {};
    (*it)->pending.clear();
    if (!notifying_) {
      subscribers_.erase(it);
    }
    return;
  }
}

std::vector<ReadModelEvent> ReadModelBroker::Drain(std::uint64_t id) {
  for (std::size_t i = 0; i < subscribers_.size(); ++i) {
    Subscriber& subscriber = *subscribers_[i];
    if (subscriber.id != id) {
      continue;
    }
    if (subscriber.overflowed) {
      subscriber.overflowed = false;
      subscriber.pending.clear();
      subscriber.notified_revision = state_.revision;
      return {ReadModelEvent{state_}};
    }
    std::vector<ReadModelEvent> drained = std::move(subscriber.pending);
    subscriber.pending.clear();
    return drained;
  }
  return {};
}

bool ReadModelBroker::Overflowed(std::uint64_t id) const {
  for (const auto& subscriber : subscribers_) {
    if (subscriber->id == id) {
      return subscriber->overflowed;
    }
  }
  return false;
}

}  // namespace pike::session
