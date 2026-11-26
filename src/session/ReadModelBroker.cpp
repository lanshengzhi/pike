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

ReadModelBroker::~ReadModelBroker() { *alive_ = false; }

void ReadModelBroker::CaptureLazyInitialBasesBeforeMutate() {
  std::shared_ptr<const ReadModelBase> shared_base;
  for (const auto& sub : subscribers_) {
    if (sub->unsubscribed || !sub->queues_events || sub->overflowed ||
        !sub->needs_initial_base || sub->pending_base != nullptr) {
      continue;
    }
    if (!shared_base) {
      shared_base = std::make_shared<const ReadModelBase>(state_);
    }
    sub->pending_base = shared_base;
  }
}

void ReadModelBroker::Publish(ReadModelPatchPayload payload) {
  CaptureLazyInitialBasesBeforeMutate();
  ReadModelPatch patch{.revision = state_.revision + 1,
                       .payload = std::move(payload)};
  ApplyReadModelPatchInPlace(state_, patch);
  outbox_.push_back(std::move(patch));
  if (notifying_) {
    return;
  }
  const std::shared_ptr<bool> alive_ref = alive_;
  notifying_ = true;
  while (!outbox_.empty()) {
    ReadModelPatch next = std::move(outbox_.front());
    outbox_.pop_front();
    Notify(next);
    if (!*alive_ref) {
      return;
    }
  }
  notifying_ = false;
  std::erase_if(subscribers_, [](const std::unique_ptr<Subscriber>& sub) {
    return sub->unsubscribed;
  });
}

void ReadModelBroker::Notify(const ReadModelPatch& patch) {
  const std::shared_ptr<bool> alive_ref = alive_;
  for (std::size_t i = 0; i < subscribers_.size(); ++i) {
    Subscriber* subscriber = subscribers_[i].get();
    if (subscriber->unsubscribed ||
        patch.revision <= subscriber->notified_revision) {
      continue;
    }
    subscriber->notified_revision = patch.revision;
    if (subscriber->live) {
      auto live_cb = subscriber->live;
      live_cb(ReadModelEvent{patch});
      if (!*alive_ref) {
        return;
      }
      if (subscriber->unsubscribed) {
        continue;
      }
    }
    if (!subscriber->queues_events || subscriber->overflowed) {
      continue;
    }
    if (subscriber->QueuedCount() >= subscriber->capacity) {
      subscriber->needs_initial_base = false;
      subscriber->pending_base.reset();
      subscriber->pending_patches.clear();
      subscriber->overflowed = true;
      continue;
    }
    subscriber->pending_patches.push_back(patch);
  }
}

std::uint64_t ReadModelBroker::Subscribe(
    std::size_t capacity, std::function<void(const ReadModelEvent&)> live) {
  auto subscriber = std::make_unique<Subscriber>();
  subscriber->id = next_subscription_id_++;
  const bool live_only = static_cast<bool>(live) &&
                         (capacity == 0 || capacity == kLiveOnlySubscription);
  subscriber->queues_events = !live_only;
  if (live_only) {
    subscriber->capacity = 0;
  } else {
    subscriber->capacity = (capacity == 0 || capacity == kLiveOnlySubscription)
                               ? default_capacity_
                               : capacity;
    if (subscriber->capacity == 0) {
      subscriber->capacity = 1;
    }
    subscriber->needs_initial_base = true;
  }
  subscriber->live = std::move(live);
  subscriber->notified_revision = state_.revision;
  const std::uint64_t id = subscriber->id;
  subscribers_.push_back(std::move(subscriber));
  Subscriber& registered = *subscribers_.back();
  if (registered.live) {
    const std::shared_ptr<bool> alive_ref = alive_;
    auto live_cb = registered.live;
    const bool was_notifying = notifying_;
    notifying_ = true;
    const ReadModelEvent initial{state_};
    live_cb(initial);
    if (!*alive_ref) {
      return id;
    }
    notifying_ = was_notifying;
    if (!notifying_) {
      while (!outbox_.empty()) {
        ReadModelPatch next = std::move(outbox_.front());
        outbox_.pop_front();
        Notify(next);
        if (!*alive_ref) {
          return id;
        }
      }
      std::erase_if(subscribers_, [](const std::unique_ptr<Subscriber>& sub) {
        return sub->unsubscribed;
      });
    }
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
    (*it)->needs_initial_base = false;
    (*it)->pending_base.reset();
    (*it)->pending_patches.clear();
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
    if (!subscriber.queues_events) {
      return {};
    }
    if (subscriber.overflowed) {
      subscriber.overflowed = false;
      subscriber.needs_initial_base = false;
      subscriber.pending_base.reset();
      subscriber.pending_patches.clear();
      subscriber.notified_revision = state_.revision;
      return {ReadModelEvent{state_}};
    }
    std::vector<ReadModelEvent> drained;
    drained.reserve(subscriber.QueuedCount());
    if (subscriber.needs_initial_base) {
      drained.push_back(ReadModelEvent{subscriber.pending_base != nullptr
                                           ? *subscriber.pending_base
                                           : state_});
      subscriber.needs_initial_base = false;
      subscriber.pending_base.reset();
    }
    for (ReadModelPatch& patch : subscriber.pending_patches) {
      drained.push_back(ReadModelEvent{std::move(patch)});
    }
    subscriber.pending_patches.clear();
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

std::size_t ReadModelBroker::PendingEventCount(
    std::uint64_t id) const noexcept {
  for (const auto& subscriber : subscribers_) {
    if (subscriber->id == id) {
      return subscriber->QueuedCount();
    }
  }
  return 0;
}

}  // namespace pike::session
