#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/CompactionConfig.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ExecutionPolicy.hpp"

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
class OffloadPool;

}  // namespace pike

namespace pike::tools {

class ToolPipeline;

}  // namespace pike::tools

namespace pike::session {

class SessionCoordinator;

// Frontend-described intent for which session a coordinator should open.
// Frontends pass this
// instead of naming JsonlSessionStore or ConversationHistory: directory
// resolution, session opening, forking, and `--no-session` handling all live
// inside pike_session.
struct SessionOpenSpec {
  enum class Mode : std::uint8_t {
    kNew = 0,    // Fresh session (lazy persistence on first commit).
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
  // `PIKE_SESSION_DIR` then `<data_dir>/sessions/--<encoded-cwd>--`.
  std::string session_dir{};
  // Optional parent session path/id recorded in the session header.
  std::string parent_session_id{};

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
                                            std::string session_dir = {}) {
    SessionOpenSpec spec;
    spec.mode = Mode::kOpen;
    spec.session_arg = std::move(path_or_id);
    spec.session_dir = std::move(session_dir);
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

// RAII handle to one live Read Model subscription. Destroying or resetting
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

 private:
  friend class SessionCoordinator;
  ReadModelSubscription(pike::WeakHandle<SessionCoordinator> owner,
                        std::uint64_t id) noexcept
      : owner_(std::move(owner)), id_(id) {}

  pike::WeakHandle<SessionCoordinator> owner_{};
  std::uint64_t id_{0};
};

// Structured recovery budgets and reactor backoff policy for one Prompt Run.
// Decisions inspect only ErrorCode and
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

// Optional runtime port wired by SessionChannel (or a lightweight fake in
// unit tests) so SessionCoordinator can project `/mcp` state, render the
// `<mcp_servers>` system-prompt section, and execute cancellable MCP reloads
// and management commands without owning McpHost or HttpClient directly.
class McpRuntimePort {
 public:
  using ReloadCallback =
      std::move_only_function<void(pike::Result<std::size_t>)>;
  using ManageCallback =
      std::move_only_function<void(pike::Result<std::string>)>;
  using ReconcileCallback = std::move_only_function<void(
      pike::Result<pike::tools::McpReconcileResult>)>;
  using ReadinessCallback = std::move_only_function<void(pike::Status)>;

  virtual ~McpRuntimePort() = default;

  [[nodiscard]] virtual std::vector<pike::tools::McpServerSnapshot>
  SnapshotServers() const = 0;
  [[nodiscard]] virtual std::string RenderServersSection() const = 0;
  [[nodiscard]] virtual bool HasTools() const noexcept = 0;

  // Awaits any in-flight initial MCP startup before Session Genesis freezes.
  // Invokes `done` synchronously and returns an empty AsyncOp when startup has
  // already settled. Cancelling the returned AsyncOp cancels only this waiter.
  [[nodiscard]] virtual pike::AsyncOp StartWaitReady(
      ReadinessCallback done) = 0;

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

  // Starts server-keyed incremental MCP reconciliation (`Upsert` / `Remove` /
  // `Reconnect`). Returns a cancellation handle when running asynchronously,
  // or empty when `done` ran synchronously.
  [[nodiscard]] virtual std::move_only_function<void()> StartReconcile(
      const ReconcileMcpServers& command, ReconcileCallback done) = 0;
};

// Session-lifetime owner of command admission, active branch selection,
// activity serialization, and coordinated history commits. All frontend
// interaction goes through Submit()
// and the single versioned Read Model stream.
class SessionCoordinator {
 public:
  struct ModelCycleResult {
    pike::ai::ModelInfo model{};
    pike::ai::ThinkingLevel thinking_level{pike::ai::ThinkingLevel::kOff};
    bool is_scoped{false};
  };

  struct InjectHistoryResult {
    std::string record_id{};
    bool deduplicated{false};
    std::string active_cursor{};
  };

  struct Config {
    std::string system_prompt{};
    // Optional structured system prompt sections built from pike_config.
    // PromptRun freezes them in SessionGenesisRecord and appends mid-session
    // changes as RuntimeContextDeltaRecord entries. Per-run cwd is delivered
    // separately as an uncached system suffix, outside this cacheable prefix.
    std::vector<pike::config::SystemPromptSection> system_prompt_sections{};
    // Layer 1 static host instructions frozen into Session Genesis under
    // `<host_instructions>`.
    std::string host_instructions{};
    // Layer 2 session-static uncached suffix appended after `<cwd>` in
    // `InferenceRequest::system_suffix` (excluded from Cache Routing Key).
    std::string host_system_suffix{};
    std::string model{};
    std::string provider{};
    // Unified thinking level for Prompt Run requests. ModelRuntime clamps it
    // to the active model's capability before dispatch.
    pike::ai::ThinkingLevel thinking{pike::ai::ThinkingLevel::kOff};
    // Queue drain policy for Steering and Follow-Up messages.
    pike::config::QueueDeliveryMode steering_mode{
        pike::config::QueueDeliveryMode::kOneAtATime};
    pike::config::QueueDeliveryMode follow_up_mode{
        pike::config::QueueDeliveryMode::kOneAtATime};
    bool auto_retry_enabled{true};
    std::chrono::milliseconds user_bash_timeout{30000};
    std::string user_bash_working_directory{};
    RecoveryConfig recovery{};
    CompactionConfig compaction{};
    // Upper bound on queued Steering/Follow-Up messages, so a runaway frontend
    // cannot grow the queue without limit. Reaching it rejects further
    // submissions with kInvalidArgument.
    std::size_t max_queued_prompts{64};
    // Optional resource loader configuration enabling `/reload`, `/trust`,
    // `/skill:<name>`, and prompt template expansion inside the coordinator.
    std::optional<pike::config::ResourceLoaderOptions> resources{};
    // Optional pre-loaded initial resource snapshot (avoids duplicate startup
    // disk reads when SessionChannel resolves resources before Open()).
    std::optional<pike::config::ResourceSnapshot> initial_resources{};
    // Optional non-owning MCP runtime port wired by SessionChannel (or a fake
    // in session unit tests). Must outlive the SessionCoordinator.
    McpRuntimePort* mcp_runtime{nullptr};
    // Optional explicit retry budget override from PIKE_RECOVERY_MAX_RETRIES
    // (takes precedence over config.json retry.max_retries on reload).
    std::optional<std::uint32_t> env_recovery_max_retries{};
    // Optional worker pool used for pure-value background filesystem work
    // (`/reload` / `/trust` resource scanning).
    pike::OffloadPool* offload_pool{nullptr};
    // Optional session-level prompt-cache retention override (`short` | `long`
    // | `none`). When nullopt, inherits `config.json` `cache_retention` or
    // defaults to `short`.
    std::optional<pike::ai::CacheRetention> cache_retention{};
    // Optional session-level prompt-cache routing scope override (`prefix` |
    // `session` | `off`). When nullopt, inherits the active provider route /
    // `config.json` default.
    std::optional<pike::ai::PromptCacheScope> prompt_cache_scope{};
    // Initial declarative Execution Policy applied to ToolPipeline on Open().
    // Defaults to FullAccess; hot-switchable anytime via SetExecutionPolicy.
    pike::tools::ExecutionPolicy execution_policy{
        pike::tools::ExecutionPolicy::FullAccess()};
    // Initial session-scoped Plan Mode state (ADR-0006). Orthogonal to
    // Execution Policy; toggled live via SetPlanMode or `/plan`.
    bool plan_mode{false};
    // When true (interactive frontends / External Host), SessionCoordinator
    // wires its FIFO pending_interactions approval handler into ToolPipeline.
    // When false (batch CLI `-p`, `--mode json`), no interaction handler is
    // attached so any `ask` rule fails closed immediately instead of hanging.
    bool allow_interactions{true};
  };

  ~SessionCoordinator();
  SessionCoordinator(const SessionCoordinator&) = delete;
  SessionCoordinator& operator=(const SessionCoordinator&) = delete;
  SessionCoordinator(SessionCoordinator&&) = delete;
  SessionCoordinator& operator=(SessionCoordinator&&) = delete;

  // Opens the durable or in-memory session described by `spec` and returns a
  // coordinator that owns the session store handle and conversation history.
  // Session lifecycle entrypoint used by SessionChannel and tests.
  [[nodiscard]] static pike::Result<std::unique_ptr<SessionCoordinator>> Open(
      pike::EventLoop& loop, pike::ai::ModelRuntime& models,
      pike::tools::ToolPipeline& pipeline, Config config, SessionOpenSpec spec);

  // Admits one explicit intent without blocking inside EventLoop::RunUntil.
  // SubmitPrompt, RunUserBash, and CompactSession admit work and
  // return immediately while publishing ReadModel patches asynchronously as
  // the reactor advances; terminal Prompt Run outcomes (completed/aborted/
  // error) are published via RunFinished on the Read Model stream.
  // SubmitPrompt while a run is active queues the message unless
  // `reject_if_busy` is set, in which case active work or pending queued
  // prompts fail with ErrorCode::kBusy.
  [[nodiscard]] pike::Result<void> Submit(const SessionCommand& command);

  // True while a Prompt Run, UserBash subprocess, or manual compaction is in
  // flight on the reactor. Detached Background Jobs do NOT make HasActiveWork()
  // true so interactive TUI input and session commands stay unlocked.
  [[nodiscard]] bool HasActiveWork() const noexcept;

  // Split session quiescence predicates:
  //  - turn_settled(): no active Prompt Run and no queued prompts.
  //  - has_active_background_jobs(): at least one detached Background Job runs.
  //  - quiescent(): turn_settled() && !has_active_background_jobs().
  [[nodiscard]] bool turn_settled() const noexcept;
  [[nodiscard]] bool has_active_background_jobs() const noexcept;
  [[nodiscard]] bool quiescent() const noexcept;

  // Structured error from the most recently finished Prompt Run, if it ended
  // with an error or aborted with a preserved in-flight error. Cleared when a
  // new Prompt Run is admitted.
  [[nodiscard]] std::optional<pike::Error> LastRunError() const;

  // Current complete Base snapshot (the same value a new observer receives).
  [[nodiscard]] const ReadModelBase& Snapshot() const noexcept;

  // Materializes any deferred pre-compaction history records from disk into
  // memory (no-op when already complete).
  [[nodiscard]] Result<void> EnsureFullHistoryLoaded();

  // Returns true when `turn_id` is present on at least one record along the
  // active branch, hydrating any deferred pre-compaction prefix if needed.
  [[nodiscard]] Result<bool> HasTurnOnActiveBranch(std::string_view turn_id);

  // Commits one atomic ContextHandoffRecord onto the active branch (idle-only),
  // returning `deduplicated = true` without appending when `handoff_id` already
  // exists on the active lineage.
  [[nodiscard]] Result<InjectHistoryResult> InjectHistory(
      const session::InjectHistory& command);

  // Snapshot-safe, non-mutating fork of the immutable committed prefix up to
  // the requested boundary (defaulting to the current active cursor). Safe to
  // invoke while a Prompt Run is streaming or blocked on an Interaction
  // Request: hydrates any deferred pre-compaction segments via read-only pread
  // without mutating or interrupting the live session.
  [[nodiscard]] Result<ForkSnapshotResult> ForkSnapshot(
      const ForkSnapshotRequest& request = {}) const;
  // Metadata for the active model resolved from `ModelRuntime::Catalog()`.
  // CompactionConfig::context_window_tokens stays synchronized automatically
  // on SwitchModel, CycleModel, and live `CatalogUpdated` hot-reloads.
  [[nodiscard]] std::optional<pike::ai::ModelInfo> CurrentModelInfo() const;

  // Cycles the active model forward or backward through
  // `ModelRuntime::Catalog()` (respecting scoped models and thinking-level
  // clamps). Idle-only.
  [[nodiscard]] pike::Result<std::optional<ModelCycleResult>> CycleModel(
      bool backward = false);

  // Cycles the active thinking level across the levels supported by the active
  // model in `ModelRuntime::Catalog()`.
  [[nodiscard]] pike::Result<std::optional<pike::ai::ThinkingLevel>>
  CycleThinkingLevel();

  // Subscribes to the live Read Model stream. `live` synchronously receives
  // the initial Base snapshot and every subsequent Patch as published.
  [[nodiscard]] ReadModelSubscription Subscribe(
      std::function<void(const ReadModelEvent&)> live);

 private:
  friend class ReadModelSubscription;
  friend class SessionMcpAttachment;

  struct Impl;
  struct PassKey {
    explicit PassKey() = default;
  };

 public:
  SessionCoordinator(PassKey, std::unique_ptr<Impl> impl);

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::session
