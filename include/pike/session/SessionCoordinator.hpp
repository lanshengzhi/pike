#pragma once

#include "pike/session/CompactionPlanner.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RecoveryPolicy.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pike {

class EventLoop;

}  // namespace pike

namespace pike::ai {

class ProviderAdapter;

}  // namespace pike::ai

namespace pike::tools {

class ToolPipeline;

}  // namespace pike::tools

namespace pike::session {

class ConversationHistory;
class SessionCoordinator;

// Handle to one Read Model subscription. Drain() returns the initial Base
// snapshot followed by ordered Patches. When the bounded queue overflows,
// overflowed() becomes true and Drain() returns one fresh Base snapshot
// instead, so a recovering observer always converges. The coordinator must
// outlive its subscriptions.
class ReadModelSubscription {
 public:
  ReadModelSubscription() = default;

  [[nodiscard]] std::vector<ReadModelEvent> Drain();
  [[nodiscard]] bool overflowed() const;

 private:
  friend class SessionCoordinator;
  ReadModelSubscription(SessionCoordinator* owner, std::uint64_t id)
      : owner_(owner), id_(id) {}

  SessionCoordinator* owner_{nullptr};
  std::uint64_t id_{0};
};

// Session-lifetime owner of command admission, active branch selection,
// activity serialization, and coordinated history commits (GLOSSARY.md
// "Session Coordinator"). All frontend interaction goes through Submit()
// and the single versioned Read Model stream.
class SessionCoordinator {
 public:
  struct Config {
    std::string system_prompt{};
    std::string model{};
    std::size_t max_turns{16};
    std::chrono::milliseconds user_bash_timeout{30000};
    std::string user_bash_working_directory{};
    std::size_t subscription_capacity{64};
    RecoveryPolicy::Config recovery{};
    CompactionPlanner::Config compaction{};
    // Optional summarizer override; empty uses the active Provider Adapter.
    CompactionSummarizer summarizer{};
  };

  // `history` is mutated in place and must outlive the coordinator. The
  // pipeline's live execution/output observers are attached here, and the
  // adapter's Session Affinity is set from the active session identity.
  SessionCoordinator(pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
                     pike::tools::ToolPipeline& pipeline,
                     ConversationHistory& history, Config config);
  ~SessionCoordinator();
  SessionCoordinator(const SessionCoordinator&) = delete;
  SessionCoordinator& operator=(const SessionCoordinator&) = delete;
  SessionCoordinator(SessionCoordinator&&) = delete;
  SessionCoordinator& operator=(SessionCoordinator&&) = delete;

  // Admits one explicit intent. Prompt runs are synchronous on the reactor
  // thread and publish every transition as it happens. A failed Prompt Run
  // still publishes RunFinished{failure} and returns the terminal error.
  [[nodiscard]] pike::Result<void> Submit(const SessionCommand& command);

  // Current complete Base snapshot (the same value a new observer receives).
  [[nodiscard]] ReadModelBase Snapshot() const;

  // Subscribes to the stream. `queue_capacity` bounds the queued patch
  // backlog (0 uses Config::subscription_capacity); `live` optionally
  // receives the Base and every Patch synchronously as they are published.
  [[nodiscard]] ReadModelSubscription Subscribe(
      std::size_t queue_capacity = 0,
      std::function<void(const ReadModelEvent&)> live = {});

 private:
  friend class ReadModelSubscription;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session
