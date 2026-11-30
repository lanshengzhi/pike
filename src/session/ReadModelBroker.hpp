#pragma once

#include "pike/session/ReadModel.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

namespace pike::session {

// Sole owner of the live ReadModelBase and its synchronous live subscribers.
//
// After construction, every state transition passes through Publish(), which
// applies the patch via ApplyReadModelPatchInPlace() and delivers it in
// revision order to all subscribers. Because State() returns a const
// reference, no caller inside pike_session can bypass the patch stream and
// break ADR-0002's `Apply(Base, Patches...) == Snapshot()` invariant.
class ReadModelBroker {
 public:
  explicit ReadModelBroker(ReadModelBase initial_state);
  ~ReadModelBroker();

  ReadModelBroker(const ReadModelBroker&) = delete;
  ReadModelBroker& operator=(const ReadModelBroker&) = delete;
  ReadModelBroker(ReadModelBroker&&) = delete;
  ReadModelBroker& operator=(ReadModelBroker&&) = delete;

  [[nodiscard]] const ReadModelBase& State() const noexcept { return state_; }

  void Publish(ReadModelPatchPayload payload);

  [[nodiscard]] std::uint64_t Subscribe(
      std::function<void(const ReadModelEvent&)> live);
  void Unsubscribe(std::uint64_t id) noexcept;

 private:
  struct Subscriber {
    std::uint64_t id{0};
    std::uint64_t notified_revision{0};
    bool unsubscribed{false};
    std::function<void(const ReadModelEvent&)> live{};
  };

  void DrainOutbox();
  void Notify(const ReadModelPatch& patch);

  ReadModelBase state_{};
  std::deque<ReadModelPatch> outbox_{};
  bool notifying_{false};
  std::vector<std::unique_ptr<Subscriber>> subscribers_{};
  std::uint64_t next_subscription_id_{1};
  pike::LifetimeOwner<ReadModelBroker> lifetime_{this};
};

}  // namespace pike::session
