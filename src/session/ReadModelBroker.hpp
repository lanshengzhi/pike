#pragma once

#include "pike/session/ReadModel.hpp"
#include "pike/support/LifetimeGuard.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <vector>

namespace pike::session {

// Sentinel capacity requesting live-callback delivery without retaining any
// queued `ReadModelBase` snapshot or `ReadModelPatch` backlog for `Drain()`.
// Passing `capacity == 0` with a non-empty `live` callback also selects
// live-only mode.
inline constexpr std::size_t kLiveOnlySubscription =
    std::numeric_limits<std::size_t>::max();

// Sole owner of the live ReadModelBase and its ordered subscriber queues.
//
// After construction, every state transition passes through Publish(), which
// applies the patch via ApplyReadModelPatchInPlace() and delivers it in
// revision order to all subscribers. Because State() returns a const
// reference, no caller inside pike_session can bypass the patch stream and
// break ADR-0002's `Apply(Base, Patches...) == Snapshot()` invariant.
class ReadModelBroker {
 public:
  ReadModelBroker(ReadModelBase initial_state, std::size_t default_capacity);
  ~ReadModelBroker();

  ReadModelBroker(const ReadModelBroker&) = delete;
  ReadModelBroker& operator=(const ReadModelBroker&) = delete;
  ReadModelBroker(ReadModelBroker&&) = delete;
  ReadModelBroker& operator=(ReadModelBroker&&) = delete;

  [[nodiscard]] const ReadModelBase& State() const noexcept { return state_; }

  void Publish(ReadModelPatchPayload payload);

  [[nodiscard]] std::uint64_t Subscribe(
      std::size_t capacity, std::function<void(const ReadModelEvent&)> live);
  void Unsubscribe(std::uint64_t id) noexcept;
  [[nodiscard]] std::vector<ReadModelEvent> Drain(std::uint64_t id);
  [[nodiscard]] bool Overflowed(std::uint64_t id) const;
  [[nodiscard]] std::size_t PendingEventCount(std::uint64_t id) const noexcept;

 private:
  struct Subscriber {
    std::uint64_t id{0};
    std::size_t capacity{64};
    std::uint64_t notified_revision{0};
    bool queues_events{true};
    bool needs_initial_base{false};
    std::shared_ptr<const ReadModelBase> pending_base{};
    std::vector<ReadModelPatch> pending_patches{};
    bool overflowed{false};
    bool unsubscribed{false};
    std::function<void(const ReadModelEvent&)> live{};

    [[nodiscard]] std::size_t QueuedCount() const noexcept {
      return (needs_initial_base ? std::size_t{1} : std::size_t{0}) +
             pending_patches.size();
    }
  };

  void CaptureLazyInitialBasesBeforeMutate();
  void Notify(const ReadModelPatch& patch);

  ReadModelBase state_{};
  std::size_t default_capacity_{64};
  std::deque<ReadModelPatch> outbox_{};
  bool notifying_{false};
  std::vector<std::unique_ptr<Subscriber>> subscribers_{};
  std::uint64_t next_subscription_id_{1};
  pike::LifetimeOwner<ReadModelBroker> lifetime_{this};
};

}  // namespace pike::session
