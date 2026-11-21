#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/session/CompactionPlanner.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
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

// Frontend-described intent for which durable session a coordinator should
// open (GLOSSARY.md "Session Command" boundary). Frontends pass this
// instead of naming JournalWriter or ConversationHistory: journal-path
// resolution, journal opening, and history create/load/fork all happen
// inside pike_session (ADR-0004).
struct SessionOpenSpec {
  // New-session journal title; ignored when resuming.
  std::string title{};
  // Empty opens a fresh session; non-empty loads that persisted session.
  std::string resume_session_id{};
  // Optional with resume_session_id: re-point the active cursor at this
  // earlier record before the coordinator starts, so the next append
  // branches from there (equivalent to submitting SwitchBranch first).
  std::string fork_record_id{};
  // Empty resolves DefaultSessionDatabasePath() (PIKE_SESSION_DB, then XDG,
  // then HOME); non-empty overrides it (tests, dedicated journal files).
  std::string journal_path{};

  [[nodiscard]] static SessionOpenSpec New(std::string title) {
    SessionOpenSpec spec;
    spec.title = std::move(title);
    return spec;
  }

  [[nodiscard]] static SessionOpenSpec Resume(std::string session_id,
                                              std::string fork_record_id = {}) {
    SessionOpenSpec spec;
    spec.resume_session_id = std::move(session_id);
    spec.fork_record_id = std::move(fork_record_id);
    return spec;
  }
};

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

// Structured recovery budgets and reactor backoff policy for one Prompt Run
// (see GLOSSARY.md "Recovery Policy"). Decisions inspect only ErrorCode and
// structured Error fields, never human-readable message text.
struct RecoveryConfig {
  std::uint32_t max_retries{4};
  std::uint32_t max_compactions{2};
  std::chrono::milliseconds base_retry_delay{250};
  std::chrono::milliseconds max_retry_delay{8000};
  // How often the retry countdown is projected into the Read Model while the
  // reactor waits for the backoff timer.
  std::chrono::milliseconds countdown_tick{100};
};

// Session-lifetime owner of command admission, active branch selection,
// activity serialization, and coordinated history commits (GLOSSARY.md
// "Session Coordinator"). All frontend interaction goes through Submit()
// and the single versioned Read Model stream.
//
// Prompt admission (GLOSSARY.md "Prompt Queue"): at idle a SubmitPrompt starts
// a Prompt Run immediately; while a run is active the message is queued as a
// Steering or Follow-Up message and injected by the active Prompt Run at its
// next injection boundary. The queue is part of the Read Model, survives an
// aborted/failed run, and is dropped only by ClearQueuedPrompts.
class SessionCoordinator {
 public:
  struct Config {
    std::string system_prompt{};
    std::string model{};
    // Unified thinking level for Prompt Run requests. The routing adapter
    // clamps it to the active model's capability before dispatch.
    pike::ai::ThinkingLevel thinking{pike::ai::ThinkingLevel::kOff};
    // Optional safety bound on model requests per Prompt Run. Empty (the
    // default) sets no bound, so long tool chains and queued-message
    // continuations are not artificially cut short; interrupt remains the user
    // escape hatch.
    std::optional<std::size_t> max_turns{};
    std::chrono::milliseconds user_bash_timeout{30000};
    std::string user_bash_working_directory{};
    std::size_t subscription_capacity{64};
    RecoveryConfig recovery{};
    CompactionPlanner::Config compaction{};
    // Optional summarizer override; empty uses the active Provider Adapter.
    CompactionSummarizer summarizer{};
    // Upper bound on queued Steering/Follow-Up messages, so a runaway frontend
    // cannot grow the queue without limit. Reaching it rejects further
    // submissions with kInvalidArgument.
    std::size_t max_queued_prompts{64};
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

  // Opens the durable session described by `spec` and returns a coordinator
  // that owns the journal writer and conversation history. The optional fork
  // is applied before the first Base snapshot, so a resumed+forked session
  // observes the forked cursor exactly as if SwitchBranch had been the first
  // command. This is the only session-lifecycle entrypoint frontends use
  // (ADR-0004); the borrowing constructor below remains the seam for tests
  // and other in-memory history hosts.
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionCoordinator>> Open(
      pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
      pike::tools::ToolPipeline& pipeline, Config config, SessionOpenSpec spec);

  // Admits one explicit intent. Prompt runs are synchronous on the reactor
  // thread and publish every transition as it happens. A Prompt Run that
  // ends in failure or by interrupt still publishes RunFinished with its
  // three-valued outcome and returns the terminal error (an interrupted run
  // classifies as Aborted; ADR-0007). SubmitPrompt while a run is active
  // queues (never rejects) the message, so frontends may call Submit from
  // inside a reactor callback of the running run (a keystroke, a tool
  // observer, a scheduled timer).
  [[nodiscard]] pike::Result<void> Submit(const SessionCommand& command);

  // Current complete Base snapshot (the same value a new observer receives).
  [[nodiscard]] ReadModelBase Snapshot() const;

  // Metadata for the active model when the adapter is a routing runtime.
  // CompactionPlanner::Config::context_window_tokens is refreshed whenever
  // SwitchModel succeeds.
  [[nodiscard]] std::optional<pike::ai::ModelInfo> CurrentModelInfo() const;

  // Subscribes to the stream. `queue_capacity` bounds the queued patch
  // backlog (0 uses Config::subscription_capacity); `live` optionally
  // receives the Base and every Patch synchronously as they are published.
  [[nodiscard]] ReadModelSubscription Subscribe(
      std::size_t queue_capacity = 0,
      std::function<void(const ReadModelEvent&)> live = {});

 private:
  friend class ReadModelSubscription;

  struct Impl;
  // Wraps an already-opened Impl (used by Open()); takes over ownership
  // bookkeeping such as the subscription back-pointer.
  explicit SessionCoordinator(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session
