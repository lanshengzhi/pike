#include "ReadModelBroker.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace pike::session {

ReadModelBroker::ReadModelBroker(ReadModelBase initial_state)
    : state_(std::move(initial_state)) {}

ReadModelBroker::~ReadModelBroker() { lifetime_.Invalidate(); }

void ReadModelBroker::DrainOutbox() {
  const auto self = lifetime_.Weak();
  notifying_ = true;
  while (!outbox_.empty()) {
    ReadModelPatch next = std::move(outbox_.front());
    outbox_.pop_front();
    Notify(next);
    if (!self.Alive()) {
      return;
    }
  }
  notifying_ = false;
  std::erase_if(subscribers_, [](const std::unique_ptr<Subscriber>& sub) {
    return sub->unsubscribed;
  });
}

void ReadModelBroker::Publish(ReadModelPatchPayload payload) {
  ReadModelPatch patch{.revision = state_.revision + 1,
                       .payload = std::move(payload)};
  ApplyReadModelPatchInPlace(state_, patch);
  outbox_.push_back(std::move(patch));
  if (notifying_) {
    return;
  }
  DrainOutbox();
}

void ReadModelBroker::Notify(const ReadModelPatch& patch) {
  const auto self = lifetime_.Weak();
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
      if (!self.Alive()) {
        return;
      }
    }
  }
}

std::uint64_t ReadModelBroker::Subscribe(
    std::function<void(const ReadModelEvent&)> live) {
  auto subscriber = std::make_unique<Subscriber>();
  subscriber->id = next_subscription_id_++;
  subscriber->live = std::move(live);
  subscriber->notified_revision = state_.revision;
  const std::uint64_t id = subscriber->id;
  subscribers_.push_back(std::move(subscriber));
  Subscriber& registered = *subscribers_.back();
  if (registered.live) {
    const auto self = lifetime_.Weak();
    auto live_cb = registered.live;
    const bool was_notifying = notifying_;
    notifying_ = true;
    const ReadModelEvent initial{state_};
    live_cb(initial);
    if (!self.Alive()) {
      return id;
    }
    notifying_ = was_notifying;
    if (!notifying_) {
      DrainOutbox();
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
    if (!notifying_) {
      subscribers_.erase(it);
    }
    return;
  }
}

}  // namespace pike::session
