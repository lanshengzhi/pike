#pragma once

#include "pike/session/ReadModel.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

namespace pike::session {

// Sole owner of the live ReadModelBase and its ordered subscriber queues.
//
// After construction, every state transition passes through Publish(), which
// applies the patch via ApplyReadModelPatchInPlace() and delivers it in
// revision order to all subscribers. Because State() returns a const
// reference, no caller inside pike_session can bypass the patch stream and
// break ADR-0004's `Apply(Base, Patches...) == Snapshot()` invariant.
class ReadModelBroker {
 public:
  ReadModelBroker(ReadModelBase initial_state, std::size_t default_capacity);

  [[nodiscard]] const ReadModelBase& State() const noexcept { return state_; }

  void Publish(ReadModelPatchPayload payload);

  [[nodiscard]] std::uint64_t Subscribe(
      std::size_t capacity, std::function<void(const ReadModelEvent&)> live);
  void Unsubscribe(std::uint64_t id) noexcept;
  [[nodiscard]] std::vector<ReadModelEvent> Drain(std::uint64_t id);
  [[nodiscard]] bool Overflowed(std::uint64_t id) const;

 private:
  struct Subscriber {
    std::uint64_t id{0};
    std::size_t capacity{64};
    std::uint64_t notified_revision{0};
    std::vector<ReadModelEvent> pending{};
    bool overflowed{false};
    bool unsubscribed{false};
    std::function<void(const ReadModelEvent&)> live{};
  };

  void Notify(const ReadModelPatch& patch);

  ReadModelBase state_{};
  std::size_t default_capacity_{64};
  std::deque<ReadModelPatch> outbox_{};
  bool notifying_{false};
  std::vector<std::unique_ptr<Subscriber>> subscribers_{};
  std::uint64_t next_subscription_id_{1};
};

}  // namespace pike::session
