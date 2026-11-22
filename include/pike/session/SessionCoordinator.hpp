#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ResourceLoader.hpp"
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
#include <string_view>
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

// Frontend-described intent for which session a coordinator should open
// (GLOSSARY.md "Session Command" boundary, ADR-0004, ADR-0009). Frontends
// pass this instead of naming JournalWriter or ConversationHistory: directory
// resolution, `.jsonl` opening, forking, and `--no-session` handling all live
// inside pike_session.
struct SessionOpenSpec {
  enum class Mode : std::uint8_t {
    kNew = 0,    // Fresh session (lazy `.jsonl` creation on first commit).
    kContinue,   // Continue most recent session for cwd, or create new.
    kOpen,       // Open by file path or full/partial ID (`--session`).
    kFork,       // Fork source path or ID into cwd (`--fork`).
    kSessionId,  // Open exact ID in cwd if present, else create with that ID.
    kInMemory,   // Ephemeral `--no-session` operation (never writes disk).
  };

  Mode mode{Mode::kNew};
  // Target path or full/partial ID for kOpen / kFork.
  std::string session_arg{};
  // Explicit session ID for kSessionId, kFork (optional), or kInMemory.
  std::string session_id{};
  // Explicit session display name (`-n`/`--name`), recorded as `session_info`.
  std::string name{};
  // Optional working directory; empty uses process cwd.
  std::string cwd{};
  // Optional base session directory override (`--session-dir`); empty resolves
  // `PIKE_SESSION_DIR` then `<agent-dir>/sessions/--<encoded-cwd>--`.
  std::string session_dir{};
  // Optional record id to branch from after opening (used by tests /
  // programmatic hosts).
  std::string fork_record_id{};

  [[nodiscard]] static SessionOpenSpec New(std::string name = {},
                                           std::string session_dir = {}) {
    SessionOpenSpec spec;
    spec.mode = Mode::kNew;
    spec.name = std::move(name);
    spec.session_dir = std::move(session_dir);
    return spec;
  }

  [[nodiscard]] static SessionOpenSpec InMemory(std::string session_id = {},
                                                std::string name = {}) {
    SessionOpenSpec spec;
    spec.mode = Mode::kInMemory;
    spec.session_id = std::move(session_id);
    spec.name = std::move(name);
    return spec;
  }

  [[nodiscard]] static SessionOpenSpec Continue(std::string session_dir = {}) {
    SessionOpenSpec spec;
    spec.mode = Mode::kContinue;
    spec.session_dir = std::move(session_dir);
    return spec;
  }

  [[nodiscard]] static SessionOpenSpec Open(std::string path_or_id,
                                            std::string session_dir = {},
                                            std::string fork_record_id = {}) {
    SessionOpenSpec spec;
    spec.mode = Mode::kOpen;
    spec.session_arg = std::move(path_or_id);
    spec.session_dir = std::move(session_dir);
    spec.fork_record_id = std::move(fork_record_id);
    return spec;
  }

  [[nodiscard]] static SessionOpenSpec Fork(std::string path_or_id,
                                            std::string session_dir = {},
                                            std::string session_id = {}) {
    SessionOpenSpec spec;
    spec.mode = Mode::kFork;
    spec.session_arg = std::move(path_or_id);
    spec.session_dir = std::move(session_dir);
    spec.session_id = std::move(session_id);
    return spec;
  }

  [[nodiscard]] static SessionOpenSpec WithSessionId(
      std::string session_id, std::string session_dir = {}) {
    SessionOpenSpec spec;
    spec.mode = Mode::kSessionId;
    spec.session_id = std::move(session_id);
    spec.session_dir = std::move(session_dir);
    return spec;
  }
};

// Handle to one Read Model subscription. Drain() returns the initial Base
// snapshot followed by ordered Patches. When the bounded queue overflows,
// overflowed() becomes true and Drain() returns one fresh Base snapshot
// instead, so a recovering observer always converges. Destroying or resetting
// the handle unsubscribes immediately (safe even if the coordinator has already
// been destroyed).
class ReadModelSubscription {
 public:
  ReadModelSubscription() = default;
  ~ReadModelSubscription();

  ReadModelSubscription(const ReadModelSubscription&) = delete;
  ReadModelSubscription& operator=(const ReadModelSubscription&) = delete;
  ReadModelSubscription(ReadModelSubscription&& other) noexcept;
  ReadModelSubscription& operator=(ReadModelSubscription&& other) noexcept;

  void Reset() noexcept;
  [[nodiscard]] std::vector<ReadModelEvent> Drain();
  [[nodiscard]] bool overflowed() const;

 private:
  friend class SessionCoordinator;
  ReadModelSubscription(SessionCoordinator* owner, std::weak_ptr<bool> alive,
                        std::uint64_t id) noexcept
      : owner_(owner), alive_(std::move(alive)), id_(id) {}

  SessionCoordinator* owner_{nullptr};
  std::weak_ptr<bool> alive_{};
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

// Configuration for automatic and manual context compaction (see GLOSSARY.md
// "Context Compaction").
struct CompactionConfig {
  // Injectable token estimator; empty uses the conservative chars/4 default.
  using TokenEstimator = std::function<std::size_t(std::string_view)>;

  // Automatic compaction (threshold and ContextLengthExceeded recovery).
  // Manual `/compact` is unaffected.
  bool enabled{true};
  // 0 means "unknown": proactive compaction stays disabled and only reactive
  // ContextLengthExceeded recovery runs (safe with any provider).
  std::size_t context_window_tokens{0};
  std::size_t reserve_tokens{16384};
  // Estimated tokens of the recent suffix kept verbatim.
  std::size_t keep_recent_tokens{20000};
  // Proactive compactions one Prompt Run may commit before relying on reactive
  // recovery alone.
  std::uint32_t max_proactive_compactions{2};

  // Per-record cap inside the digest handed to the summarizer.
  std::size_t max_record_bytes{4096};
  // Total digest cap; older records fall out first.
  std::size_t max_digest_bytes{32768};
  // Ceiling applied to the final summary committed as a boundary record.
  std::size_t max_summary_bytes{8192};

  // Model-runtime hook (e.g. a real tokenizer); empty uses chars/4.
  TokenEstimator token_estimator{};
};

// Read-only description of one planned compaction passed to a custom
// CompactionSummarizer hook.
struct CompactionPlan {
  std::size_t compacted_record_count{0};
  std::size_t kept_record_count{0};
  std::string first_kept_record_id{};
  std::int64_t tokens_before{0};
  std::optional<SystemMessageRecord> system_message{};
  // Bounded, newest-first transcript digest handed to the summarizer.
  std::string transcript_digest{};
  // Deterministic replacement used when a summarizer returns an empty string.
  std::string fallback_summary{};
  // Previous compaction summary this plan updates, empty on first compaction.
  std::string previous_summary{};
  // Manual `/compact [instructions]` focus; empty for automatic compaction.
  std::string custom_instructions{};
  // Generation cap for the summarizer.
  std::size_t max_summary_tokens{2048};
  // True when the cut point lands inside one user-message span (an oversized
  // turn): the digest then also carries the early part of that turn.
  bool is_split_turn{false};

  bool operator==(const CompactionPlan&) const = default;
};

// Produces the replacement context summary for one plan. Returning an empty
// string lets Context Compaction fall back to CompactionPlan::fallback_summary.
using CompactionSummarizer =
    std::function<pike::Result<std::string>(const CompactionPlan&)>;

// Optional runtime port wired by FrontendRuntime (or a lightweight fake in
// unit tests) so SessionCoordinator can project `/mcp` state, render the
// `<mcp_servers>` system-prompt section, and execute cancellable MCP reloads
// and management commands without owning McpHost or HttpClient directly
// (ADR-0004, ADR-0012).
class McpRuntimePort {
 public:
  using ReloadCallback =
      std::move_only_function<void(pike::Result<std::size_t>)>;
  using ManageCallback =
      std::move_only_function<void(pike::Result<std::string>)>;

  virtual ~McpRuntimePort() = default;

  [[nodiscard]] virtual std::vector<ReadMcpServer> SnapshotServers() const = 0;
  [[nodiscard]] virtual std::string RenderServersSection() const = 0;
  [[nodiscard]] virtual bool HasTools() const noexcept = 0;

  // Starts an async MCP reload for `project_trusted`. Returns a cancellation
  // handle when the reload completes asynchronously, or an empty function when
  // `done` already ran synchronously.
  [[nodiscard]] virtual std::move_only_function<void()> StartReload(
      bool project_trusted, ReloadCallback done) = 0;

  // Starts a `/mcp` management action. Returns a cancellation handle when the
  // action runs asynchronously, or an empty function when `done` ran
  // synchronously.
  [[nodiscard]] virtual std::move_only_function<void()> StartManage(
      const ManageMcp& command, ManageCallback done) = 0;
};

// Session-lifetime owner of command admission, active branch selection,
// activity serialization, and coordinated history commits (GLOSSARY.md
// "Session Coordinator"). All frontend interaction goes through Submit()
// and the single versioned Read Model stream.
class SessionCoordinator {
 public:
  struct Config {
    std::string system_prompt{};
    // Optional structured system prompt sections built from pike_config. When
    // non-empty, PromptRun diffs these sections against the active branch's
    // replayed SystemMessageRecord and commits incremental JSONL v3 `system`
    // section deltas automatically (ADR-0008, ADR-0009).
    std::vector<pike::config::SystemPromptSection> system_prompt_sections{};
    std::string model{};
    std::string provider{};
    // Unified thinking level for Prompt Run requests. The routing adapter
    // clamps it to the active model's capability before dispatch.
    pike::ai::ThinkingLevel thinking{pike::ai::ThinkingLevel::kOff};
    // Queue drain policy for Steering and Follow-Up messages.
    pike::config::QueueDeliveryMode steering_mode{
        pike::config::QueueDeliveryMode::kOneAtATime};
    pike::config::QueueDeliveryMode follow_up_mode{
        pike::config::QueueDeliveryMode::kOneAtATime};
    bool auto_retry_enabled{true};
    // Optional safety bound on model requests per Prompt Run. Empty (the
    // default) sets no bound, so long tool chains and queued-message
    // continuations are not artificially cut short; interrupt remains the user
    // escape hatch.
    std::optional<std::size_t> max_turns{};
    std::chrono::milliseconds user_bash_timeout{30000};
    std::string user_bash_working_directory{};
    std::size_t subscription_capacity{64};
    RecoveryConfig recovery{};
    CompactionConfig compaction{};
    // Optional summarizer override; empty uses the active Provider Adapter.
    CompactionSummarizer summarizer{};
    // Upper bound on queued Steering/Follow-Up messages, so a runaway frontend
    // cannot grow the queue without limit. Reaching it rejects further
    // submissions with kInvalidArgument.
    std::size_t max_queued_prompts{64};
    // Optional resource loader configuration enabling `/reload`, `/trust`,
    // `/skill:<name>`, and prompt template expansion inside the coordinator.
    std::optional<pike::config::ResourceLoaderOptions> resources{};
    // Optional pre-loaded initial resource snapshot (avoids duplicate startup
    // disk reads when FrontendRuntime resolves resources before Open()).
    std::optional<pike::config::ResourceSnapshot> initial_resources{};
    // Optional non-owning MCP runtime port wired by FrontendRuntime (or a fake
    // in session unit tests). Must outlive the SessionCoordinator.
    McpRuntimePort* mcp_runtime{nullptr};
    // Optional explicit retry budget override from PIKE_RECOVERY_MAX_RETRIES
    // (takes precedence over settings.json retry.maxRetries on reload).
    std::optional<std::uint32_t> env_recovery_max_retries{};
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

  // Opens the durable or in-memory session described by `spec` and returns a
  // coordinator that owns the journal writer and conversation history. This is
  // the only session-lifecycle entrypoint frontends use (ADR-0004).
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionCoordinator>> Open(
      pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
      pike::tools::ToolPipeline& pipeline, Config config, SessionOpenSpec spec);

  // Admits one explicit intent without blocking inside EventLoop::RunUntil
  // (ADR-0012). SubmitPrompt, RunUserBash, and CompactSession admit work and
  // return immediately while publishing ReadModel patches asynchronously as
  // the reactor advances; terminal Prompt Run outcomes (completed/aborted/
  // error, ADR-0007) are published via RunFinished on the Read Model stream.
  // SubmitPrompt while a run is active queues (never rejects) the message.
  [[nodiscard]] pike::Result<void> Submit(const SessionCommand& command);

  // True while a Prompt Run, UserBash subprocess, or manual compaction is in
  // flight on the reactor.
  [[nodiscard]] bool HasActiveWork() const noexcept;

  // Structured error from the most recently finished Prompt Run, if it ended
  // with an error or aborted with a preserved in-flight error. Cleared when a
  // new Prompt Run is admitted.
  [[nodiscard]] std::optional<pike::Error> LastRunError() const;

  // Current complete Base snapshot (the same value a new observer receives).
  [[nodiscard]] ReadModelBase Snapshot() const;

  // Metadata for the active model when the adapter is a routing runtime.
  // CompactionConfig::context_window_tokens is refreshed whenever SwitchModel
  // succeeds.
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
  explicit SessionCoordinator(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session
