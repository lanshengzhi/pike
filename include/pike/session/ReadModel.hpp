#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/Diagnostics.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/Interaction.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/BackgroundJob.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/McpHost.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pike::session {

// Lifecycle of the session as observed through the Read Model. kIdle means no
// Prompt Run is active; it does not imply the session is settled, because
// queued messages can still be pending (see ReadModelBase::settled()).
enum class SessionStatus : std::uint8_t {
  kIdle = 0,
  kRunning,
  kClosed,
};

// One durable Conversation Record projected for observers. `id` and
// `parent_id` are the journal/history identity of the record. `record` is
// shared immutably with ConversationHistory so projections avoid deep copies.
struct ReadRecord {
  std::string id{};
  std::string parent_id{};
  std::shared_ptr<const ConversationRecord> record{};
  std::string timestamp{};
  std::optional<std::string> turn_id{};

  [[nodiscard]] bool operator==(const ReadRecord& other) const {
    return id == other.id && parent_id == other.parent_id &&
           timestamp == other.timestamp && turn_id == other.turn_id &&
           (record == other.record ||
            (record && other.record && *record == *other.record));
  }
};

// Resolved user bookmark label on a record (`label` entries).
struct ReadLabel {
  std::string target_id{};
  std::string label{};
  std::string timestamp{};
  bool operator==(const ReadLabel&) const = default;
};

// Projected configuration, Project Trust, and resource metadata owned by
// SessionCoordinator and published atomically via ReadModelBase and
// ResourcesReloaded.
struct ReadResources {
  std::string config_dir{};
  bool project_trusted{true};
  std::string project_trust_state{"undecided"};
  bool has_trust_requiring_resources{false};
  std::vector<std::string> detected_local_resources{};
  bool enable_skill_commands{true};
  std::uint64_t reload_generation{0};
  std::vector<pike::config::ContextFile> context_files{};
  std::vector<pike::config::Skill> skills{};
  std::vector<pike::config::PromptTemplate> prompt_templates{};
  std::vector<pike::config::ThemeResource> themes{};
  pike::config::KeybindingsResource keybindings{};
  pike::config::Settings settings{};
  std::vector<pike::config::ResourceDiagnostic> diagnostics{};
  bool operator==(const ReadResources&) const = default;
};

// Live state of one in-flight assistant tool-call declaration streaming from
// the active Provider Adapter before the AssistantTurnRecord commits.
struct StreamingToolCall {
  std::size_t index{0};
  std::string id{};
  std::string name{};
  std::string arguments_json{};
  bool operator==(const StreamingToolCall&) const = default;
};

// Live state of one in-flight tool execution. Output tails are byte-bounded
// previews (see kToolTailBytes), not the full captured output.
struct ActiveToolExecution {
  std::string tool_call_id{};
  std::string tool_name{};
  std::string arguments_json{};
  bool running{true};
  std::string stdout_tail{};
  std::string stderr_tail{};
  std::string progress_json{};
  std::optional<std::string> awaiting_interaction_id{};
  bool operator==(const ActiveToolExecution&) const = default;
};

// Projected state of one session-scoped detached Background Job.
using ActiveBackgroundJob = pike::tools::BackgroundJobSnapshot;

enum class ReadToolStream : std::uint8_t {
  kStdout = 0,
  kStderr,
};

// Recovery state of the active/most recent Prompt Run. `retry_remaining_ms`
// is the projected countdown of the reactor-backed backoff timer; it is
// refreshed by RecoveryRetryCountdown patches while the run waits.
enum class RecoveryPhase : std::uint8_t {
  kIdle = 0,
  kRetryScheduled,
  kCompacting,
};

struct ReadRecoveryState {
  RecoveryPhase phase{RecoveryPhase::kIdle};
  std::uint32_t retry_attempt{0};
  std::uint32_t retry_budget{0};
  std::uint64_t retry_delay_ms{0};
  std::uint64_t retry_remaining_ms{0};
  std::uint64_t compaction_count{0};
  std::string error_code{};
  bool operator==(const ReadRecoveryState&) const = default;
};

// Maximum retained bytes of each live tool output preview.
inline constexpr std::size_t kToolTailBytes = 4096;

// Latest-call context occupancy snapshot derived from the most recent
// non-error, non-aborted AssistantTurnRecord (active branch post-compaction or
// a specific `turn_id`). Kept strictly separate from summed billed turn totals.
struct ContextOccupancy {
  std::int64_t used_tokens{0};
  std::optional<std::int64_t> max_tokens{};
  std::optional<std::int64_t> auto_compact_threshold{};
  std::int64_t input_tokens{0};
  std::int64_t output_tokens{0};
  std::int64_t cache_read_tokens{0};
  std::int64_t cache_write_tokens{0};
  std::optional<std::int64_t> cache_write_1h_tokens{};
  std::optional<std::int64_t> reasoning_tokens{};
  // Populated whenever cache_read_tokens > 0 or cache_write_tokens > 0.
  std::optional<std::int64_t> prompt_cache_ttl_ms{};
  std::optional<std::string> prompt_cache_expires_at{};
  std::string updated_at{};

  bool operator==(const ContextOccupancy&) const = default;
};

// Summed billed token and cost totals across all AssistantTurnRecord,
// UsageRecord, CompactionBoundaryRecord, and BranchSummaryRecord records
// sharing one `turn_id`.
struct TurnBilledUsage {
  std::string turn_id{};
  std::int64_t input_tokens{0};
  std::int64_t output_tokens{0};
  std::int64_t cache_read_tokens{0};
  std::int64_t cache_write_tokens{0};
  std::optional<std::int64_t> cache_write_1h_tokens{};
  std::optional<std::int64_t> reasoning_tokens{};
  std::int64_t total_tokens{0};
  double total_cost_usd{0.0};
  bool has_known_cost{false};
  pike::ai::CostSource cost_source{pike::ai::CostSource::kUnknown};
  std::optional<double> list_cost_usd{};

  bool operator==(const TurnBilledUsage&) const = default;
};

// Dual-scope per-`turn_id` telemetry separating latest-call context occupancy
// from summed per-`turn_id` billed usage totals.
struct TurnTelemetry {
  std::string turn_id{};
  std::optional<ContextOccupancy> context_occupancy{};
  TurnBilledUsage billed_usage{};

  bool operator==(const TurnTelemetry&) const = default;
};

// Projected state of one Task Checklist item from `update_todo`.
struct TodoListItem {
  std::optional<std::string> id{};
  std::string text{};
  std::string status{};  // "pending" | "in_progress" | "completed"
  bool operator==(const TodoListItem&) const = default;
};

// Projected branch-scoped Task Checklist snapshot from `update_todo`.
struct TodoListState {
  std::optional<std::string> explanation{};
  std::vector<TodoListItem> items{};
  bool operator==(const TodoListState&) const = default;
};

// Projected branch-scoped Proposed Plan state from `propose_plan`.
struct ProposedPlanState {
  std::string plan_id{};
  std::optional<std::string> title{};
  std::string plan_markdown{};
  bool streaming{false};
  bool operator==(const ProposedPlanState&) const = default;
};

// Complete, self-sufficient projection of session state. A Base snapshot is
// always enough for a newly attached observer; Patches then transform it into
// every later Base.
struct ReadModelBase {
  std::uint64_t revision{0};
  std::string session_id{};
  std::string session_timestamp{};
  std::string session_locator{};
  std::string session_dir{};
  std::string cwd{};
  std::string parent_session{};
  std::string session_name{};
  std::string provider{};
  std::string model{};
  std::string thinking_level{"off"};
  std::string cache_retention{"short"};
  std::string prompt_cache_scope{"prefix"};
  std::string steering_mode{"one_at_a_time"};
  std::string follow_up_mode{"one_at_a_time"};
  bool auto_compaction_enabled{true};
  bool auto_retry_enabled{true};
  bool persisted{true};
  SessionStatus status{SessionStatus::kIdle};
  std::string active_cursor{};
  std::vector<std::string> lineage{};
  std::vector<ReadRecord> records{};
  // Valid persisted entries whose types are not modelled by this runtime.
  // They are omitted from history with parent remapping, never silently.
  std::size_t unsupported_record_count{0};
  bool has_deferred_prefix{false};
  // True once a SessionGenesisRecord is committed on the active lineage,
  // locking frozen system instructions and declared Tool Schemas for KV-cache
  // monotonicity.
  bool has_committed_genesis{false};
  std::vector<ReadLabel> labels{};
  // Prompt admitted for the active/most recent Prompt Run.
  std::string prompt{};
  // Authoritative turn_id of the currently running Prompt Run (empty when
  // idle/closed).
  std::string active_turn_id{};
  // Authoritative turn_id of the most recently finished Prompt Run.
  std::string last_turn_id{};
  // True when the most recently finished Prompt Run ended before its
  // UserPromptRecord committed.
  bool last_prompt_dropped{false};
  // In-flight assistant text/reasoning/tool-call declarations of the active
  // turn.
  std::string streaming_text{};
  std::string streaming_reasoning{};
  std::vector<StreamingToolCall> streaming_tool_calls{};
  std::vector<ActiveToolExecution> active_tools{};
  std::vector<ActiveBackgroundJob> active_background_jobs{};
  // Active declarative Execution Policy governing Tool Pipeline calls.
  // Strictly orthogonal to Project Trust (`resources.project_trusted`).
  pike::tools::ExecutionPolicy execution_policy{};
  // Active session-scoped Plan Mode state (read-only planning ceiling above
  // Execution Policy, ADR-0006).
  bool plan_mode{false};
  // Open Interaction Requests awaiting operator / External Host resolution
  // (FIFO-serialized for Tool Approvals).
  std::vector<PendingInteraction> pending_interactions{};
  ReadRecoveryState recovery{};
  // Steering/Follow-Up messages accepted but not yet injected into the active
  // (or next) Prompt Run, in submission order. This is the authoritative queue
  // projection: it survives an aborted or failed run so a frontend can render
  // and retrieve pending messages later.
  std::vector<QueuedPrompt> queued_prompts{};
  std::uint64_t prompt_runs{0};
  bool interrupt_requested{false};
  // Terminal outcome of the most recently finished Prompt Run (completed for
  // a session with no finished runs). An aborted run is not a failure, so
  // it never projects into last_error_code/last_error_message; frontends
  // read this field to render the aborted ending distinctly.
  RunOutcome last_outcome{RunOutcome::kCompleted};
  std::string last_error_code{};
  std::string last_error_message{};
  // Output path of the most recent ExportSession command, if any.
  std::string last_export_path{};
  // User prompt text selected for editor prefill after `/fork`.
  std::string forked_editor_text{};
  // Resolved configuration, Project Trust, and resource metadata.
  ReadResources resources{};
  // Connected/configured MCP server statuses projected for `/mcp`.
  std::vector<pike::tools::McpServerSnapshot> mcp_servers{};
  std::string last_mcp_status{};
  // Latest-call context occupancy on the active branch (post-compaction).
  std::optional<ContextOccupancy> context_occupancy{};
  // Dual-scope telemetry for the active or most recent Prompt Run (`turn_id`).
  std::optional<TurnTelemetry> turn_telemetry{};
  // Latest branch-scoped Task Checklist snapshot (`update_todo`).
  std::optional<TodoListState> todo_list{};
  // Latest branch-scoped Proposed Plan (`propose_plan`, streaming or
  // committed).
  std::optional<ProposedPlanState> proposed_plan{};

  // True when no Prompt Run is active and no queued message remains. A run
  // that merely stopped (interrupt, provider failure) can leave queued work
  // behind; that state is idle but NOT turn-settled, and the next run delivers
  // it. Interactive input stays unlocked whenever turn_settled() is true, even
  // while detached Background Jobs are running.
  [[nodiscard]] bool turn_settled() const noexcept {
    return status != SessionStatus::kRunning && queued_prompts.empty();
  }

  // True whenever one or more session-scoped Background Jobs are running.
  [[nodiscard]] bool has_active_background_jobs() const noexcept {
    return !active_background_jobs.empty();
  }

  // True when the session is both turn-settled and has no running Background
  // Jobs.
  [[nodiscard]] bool quiescent() const noexcept {
    return turn_settled() && !has_active_background_jobs();
  }

  // Alias preserving existing Settled (turn-settled) semantics.
  [[nodiscard]] bool settled() const noexcept { return turn_settled(); }

  bool operator==(const ReadModelBase&) const = default;
};

struct PromptAdmitted {
  static constexpr std::string_view kKind = "prompt_admitted";
  std::string prompt{};
  bool synthetic{false};
  std::string turn_id{};
  bool operator==(const PromptAdmitted&) const = default;
};

// The queued-message set changed: a message was admitted during a run,
// injected into the running turn loop, or cleared. The patch carries the whole
// queue, so applying it is a plain assignment and a replayed stream can never
// drift from the live projection.
struct QueuedPromptsChanged {
  static constexpr std::string_view kKind = "queued_prompts_changed";
  std::vector<QueuedPrompt> prompts{};
  bool operator==(const QueuedPromptsChanged&) const = default;
};

struct AssistantTextDelta {
  static constexpr std::string_view kKind = "assistant_text_delta";
  std::string text{};
  bool operator==(const AssistantTextDelta&) const = default;
};

struct AssistantReasoningDelta {
  static constexpr std::string_view kKind = "assistant_reasoning_delta";
  std::string text{};
  bool operator==(const AssistantReasoningDelta&) const = default;
};

struct AssistantToolCallDelta {
  static constexpr std::string_view kKind = "assistant_tool_call_delta";
  std::size_t index{0};
  std::string id{};
  std::string name{};
  std::string arguments_delta{};
  bool operator==(const AssistantToolCallDelta&) const = default;
};

struct RecordAppended {
  static constexpr std::string_view kKind = "record_appended";
  std::string record_id{};
  std::string parent_id{};
  ConversationRecord record{};
  std::string timestamp{};
  std::optional<std::string> turn_id{};
  bool operator==(const RecordAppended&) const = default;
};

struct ToolStarted {
  static constexpr std::string_view kKind = "tool_started";
  ActiveToolExecution tool{};
  bool operator==(const ToolStarted&) const = default;
};

struct ToolOutputDelta {
  static constexpr std::string_view kKind = "tool_output_delta";
  std::string tool_call_id{};
  ReadToolStream stream{ReadToolStream::kStdout};
  std::string text{};
  bool operator==(const ToolOutputDelta&) const = default;
};

struct ToolProgressUpdated {
  static constexpr std::string_view kKind = "tool_progress_updated";
  std::string tool_call_id{};
  std::string progress_json{};
  bool operator==(const ToolProgressUpdated&) const = default;
};

struct ToolPhaseChanged {
  static constexpr std::string_view kKind = "tool_phase_changed";
  std::string tool_call_id{};
  bool running{true};
  bool operator==(const ToolPhaseChanged&) const = default;
};

struct ToolCompleted {
  static constexpr std::string_view kKind = "tool_completed";
  std::string tool_call_id{};
  std::string record_id{};
  std::string parent_id{};
  ConversationRecord record{};
  std::string timestamp{};
  std::optional<std::string> turn_id{};
  bool operator==(const ToolCompleted&) const = default;
};

struct BackgroundJobStarted {
  static constexpr std::string_view kKind = "background_job_started";
  ActiveBackgroundJob job{};
  bool operator==(const BackgroundJobStarted&) const = default;
};

struct BackgroundJobFinished {
  static constexpr std::string_view kKind = "background_job_finished";
  pike::tools::BackgroundJobSummary job{};
  bool operator==(const BackgroundJobFinished&) const = default;
};

// Incremental output chunk from an active RunUserBash command.
struct UserBashOutputDelta {
  static constexpr std::string_view kKind = "user_bash_output_delta";
  std::optional<std::string> request_id{};
  ReadToolStream stream{ReadToolStream::kStdout};
  std::string text{};
  bool operator==(const UserBashOutputDelta&) const = default;
};

// Terminal completion signal for RunUserBash, emitted even if durable record
// persistence fails so RPC/frontend callers never hang awaiting completion.
struct UserBashFinished {
  static constexpr std::string_view kKind = "user_bash_finished";
  std::optional<std::string> request_id{};
  UserBashRecord record{};
  std::string persist_error{};
  bool operator==(const UserBashFinished&) const = default;
};

struct BranchSwitched {
  static constexpr std::string_view kKind = "branch_switched";
  std::string active_cursor{};
  std::vector<std::string> lineage{};
  std::optional<std::string> session_name{};
  std::optional<std::string> provider{};
  std::optional<std::string> model{};
  std::optional<std::string> thinking_level{};
  std::optional<bool> plan_mode{};
  std::optional<TodoListState> todo_list{};
  std::optional<ProposedPlanState> proposed_plan{};
  bool has_planning_state{false};
  std::optional<std::uint64_t> compaction_count{};
  bool operator==(const BranchSwitched&) const = default;
};

struct InterruptRequested {
  static constexpr std::string_view kKind = "interrupt_requested";
  bool operator==(const InterruptRequested&) const = default;
};

struct RecoveryRetryScheduled {
  static constexpr std::string_view kKind = "recovery_retry_scheduled";
  std::uint32_t attempt{0};
  std::uint32_t budget{0};
  std::uint64_t delay_ms{0};
  std::uint64_t remaining_ms{0};
  std::string error_code{};
  bool operator==(const RecoveryRetryScheduled&) const = default;
};

struct RecoveryRetryCountdown {
  static constexpr std::string_view kKind = "recovery_retry_countdown";
  std::uint32_t attempt{0};
  std::uint64_t remaining_ms{0};
  bool operator==(const RecoveryRetryCountdown&) const = default;
};

struct RecoveryRetryStarted {
  static constexpr std::string_view kKind = "recovery_retry_started";
  std::uint32_t attempt{0};
  bool operator==(const RecoveryRetryStarted&) const = default;
};

[[nodiscard]] constexpr std::string_view CompactionTriggerForReason(
    std::string_view reason) noexcept {
  if (reason == "manual") return "manual";
  if (reason == "threshold" || reason == "proactive") return "proactive";
  return "reactive";
}

struct CompactionStarted {
  static constexpr std::string_view kKind = "compaction_started";
  std::string reason{"overflow"};  // "manual" | "threshold" | "overflow"
  std::string error_code{};
  std::uint32_t compaction_attempt{0};
  std::string trigger{"reactive"};  // "manual" | "proactive" | "reactive"
  bool operator==(const CompactionStarted&) const = default;
};

struct CompactionCompleted {
  static constexpr std::string_view kKind = "compaction_completed";
  std::string status{"completed"};  // "completed" | "noop" | "failed"
  std::string trigger{"manual"};    // "manual" | "proactive" | "reactive"
  std::int64_t before_tokens{0};
  std::int64_t after_tokens{0};
  std::string summary{};
  std::size_t compacted_record_count{0};
  std::size_t kept_record_count{0};
  std::string first_kept_record_id{};
  bool aborted{false};
  std::string error{};
  bool operator==(const CompactionCompleted&) const = default;
};

struct CompactionFinished {
  static constexpr std::string_view kKind = "compaction_finished";
  std::string reason{"manual"};  // "manual" | "threshold" | "overflow"
  bool success{true};
  bool aborted{false};
  bool will_retry{false};
  std::string error_message{};
  std::string summary{};
  std::string first_kept_record_id{};
  std::int64_t tokens_before{0};
  std::optional<std::int64_t> estimated_tokens_after{};
  std::optional<pike::ai::TokenUsage> usage{};
  std::string details_json{};
  bool operator==(const CompactionFinished&) const = default;
};

// Published when session-scoped runtime settings mutate (`SwitchModel` on an
// empty session, `SetThinkingLevel`, `SetAutoCompaction`, `SetQueueMode`,
// `SetAutoRetry`).
struct SessionSettingsChanged {
  static constexpr std::string_view kKind = "session_settings_changed";
  std::optional<std::string> provider{};
  std::optional<std::string> model{};
  std::optional<std::string> thinking_level{};
  std::optional<std::string> cache_retention{};
  std::optional<std::string> prompt_cache_scope{};
  std::optional<std::string> steering_mode{};
  std::optional<std::string> follow_up_mode{};
  std::optional<bool> auto_compaction_enabled{};
  std::optional<bool> auto_retry_enabled{};
  std::optional<std::string> session_locator{};
  std::optional<pike::config::Settings> user_settings{};
  bool operator==(const SessionSettingsChanged&) const = default;
};

struct RunFinished {
  static constexpr std::string_view kKind = "run_finished";
  RunOutcome outcome{RunOutcome::kCompleted};
  std::string error_code{};
  std::string error_message{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
  std::string turn_id{};
  bool prompt_dropped{false};
  bool operator==(const RunFinished&) const = default;
};

// Published when `/new`, `/resume`, `/fork`, `/clone`, or `/import` replaces
// the active session managed by SessionCoordinator.
struct SessionReplaced {
  static constexpr std::string_view kKind = "session_replaced";
  std::string reason{};  // "new" | "resume" | "fork" | "clone" | "import"
  std::string session_id{};
  std::string session_timestamp{};
  std::string session_locator{};
  std::string session_dir{};
  std::string cwd{};
  std::string parent_session{};
  std::string session_name{};
  std::string provider{};
  std::string model{};
  std::string thinking_level{"off"};
  bool plan_mode{false};
  bool persisted{true};
  std::string active_cursor{};
  std::vector<std::string> lineage{};
  std::vector<ReadRecord> records{};
  std::size_t unsupported_record_count{0};
  bool has_deferred_prefix{false};
  std::vector<ReadLabel> labels{};
  std::string forked_editor_text{};
  std::optional<ContextOccupancy> context_occupancy{};
  std::optional<TurnTelemetry> turn_telemetry{};
  std::optional<TodoListState> todo_list{};
  std::optional<ProposedPlanState> proposed_plan{};
  std::uint64_t compaction_count{0};
  bool operator==(const SessionReplaced&) const = default;
};

// Published when deferred pre-compaction history is hydrated on demand without
// disturbing live run, tool, queue, or UI interaction state.
struct SessionHistoryHydrated {
  static constexpr std::string_view kKind = "session_history_hydrated";
  std::string session_name{};
  std::string active_cursor{};
  std::vector<std::string> lineage{};
  std::vector<ReadRecord> records{};
  std::size_t unsupported_record_count{0};
  std::vector<ReadLabel> labels{};
  bool operator==(const SessionHistoryHydrated&) const = default;
};

// Published when ExportSession writes a session JSONL file.
struct SessionExported {
  static constexpr std::string_view kKind = "session_exported";
  std::string format{"jsonl"};
  std::string output_path{};
  bool operator==(const SessionExported&) const = default;
};

// Published when `/reload` or `/trust` refreshes settings, Project Trust,
// Context Files, Skills, Prompt Templates, MCP servers, keybindings, and
// themes.
struct ResourcesReloaded {
  static constexpr std::string_view kKind = "resources_reloaded";
  ReadResources resources{};
  // Set when reload updates the initial thinking level on an empty session.
  std::optional<std::string> thinking_level{};
  // Effective cache policy after reload.
  std::optional<std::string> cache_retention{};
  std::optional<std::string> prompt_cache_scope{};
  bool operator==(const ResourcesReloaded&) const = default;
};

// Published when `/mcp` queries or mutates runtime MCP server state.
struct McpStateUpdated {
  static constexpr std::string_view kKind = "mcp_state_updated";
  std::vector<pike::tools::McpServerSnapshot> servers{};
  std::string status_message{};
  bool operator==(const McpStateUpdated&) const = default;
};

// Published whenever latest-call context occupancy or per-`turn_id` billed
// usage changes (on usage record commit, compaction, branch switch, or
// model/compaction-threshold change).
struct TurnTelemetryUpdated {
  static constexpr std::string_view kKind = "turn_telemetry_updated";
  std::optional<ContextOccupancy> context_occupancy{};
  std::optional<TurnTelemetry> turn_telemetry{};
  bool operator==(const TurnTelemetryUpdated&) const = default;
};

// Published whenever Execution Policy is hot-switched via SetExecutionPolicy.
struct ExecutionPolicyChanged {
  static constexpr std::string_view kKind = "execution_policy_changed";
  pike::tools::ExecutionPolicy policy{};
  bool operator==(const ExecutionPolicyChanged&) const = default;
};

// Published whenever session-scoped Plan Mode transitions via SetPlanMode or
// `/plan`.
struct PlanModeChanged {
  static constexpr std::string_view kKind = "plan_mode_changed";
  bool plan_mode{false};
  bool operator==(const PlanModeChanged&) const = default;
};

// Published when an Interaction Request enters `pending_interactions` and
// awaits operator / External Host resolution.
struct InteractionOpened {
  static constexpr std::string_view kKind = "interaction_opened";
  PendingInteraction interaction{};
  bool operator==(const InteractionOpened&) const = default;
};

// Published when an open Interaction Request is resolved or cancelled.
struct InteractionResolved {
  static constexpr std::string_view kKind = "interaction_resolved";
  std::string interaction_id{};
  InteractionCloseReason reason{InteractionCloseReason::kResponded};
  std::optional<InteractionResolutionPayload> resolution{};
  bool operator==(const InteractionResolved&) const = default;
};

// Published when `update_todo` commits a replacement Task Checklist snapshot.
struct TodoListUpdated {
  static constexpr std::string_view kKind = "todo_list_updated";
  std::optional<std::string> explanation{};
  std::vector<TodoListItem> items{};
  bool operator==(const TodoListUpdated&) const = default;
};

// Published incrementally while `propose_plan` arguments stream via
// ToolCallDelta.
struct ProposedPlanDelta {
  static constexpr std::string_view kKind = "proposed_plan_delta";
  std::string plan_id{};
  std::optional<std::string> title{};
  std::string markdown_delta{};
  std::string plan_markdown{};
  bool streaming{true};
  bool operator==(const ProposedPlanDelta&) const = default;
};

// Published when `propose_plan` executes and commits its authoritative plan.
struct ProposedPlanCommitted {
  static constexpr std::string_view kKind = "proposed_plan_committed";
  std::string plan_id{};
  std::optional<std::string> title{};
  std::string plan_markdown{};
  bool streaming{false};
  bool operator==(const ProposedPlanCommitted&) const = default;
};

struct SessionClosed {
  static constexpr std::string_view kKind = "session_closed";
  bool operator==(const SessionClosed&) const = default;
};

using ReadModelPatchPayload = std::variant<
    PromptAdmitted, QueuedPromptsChanged, AssistantTextDelta,
    AssistantReasoningDelta, AssistantToolCallDelta, RecordAppended,
    ToolStarted, ToolOutputDelta, ToolProgressUpdated, ToolPhaseChanged,
    ToolCompleted, BackgroundJobStarted, BackgroundJobFinished,
    UserBashOutputDelta, UserBashFinished, BranchSwitched, InterruptRequested,
    RecoveryRetryScheduled, RecoveryRetryCountdown, RecoveryRetryStarted,
    CompactionStarted, CompactionFinished, CompactionCompleted,
    SessionSettingsChanged, RunFinished, SessionReplaced,
    SessionHistoryHydrated, SessionExported, ResourcesReloaded, McpStateUpdated,
    TurnTelemetryUpdated, ExecutionPolicyChanged, PlanModeChanged,
    InteractionOpened, InteractionResolved, TodoListUpdated, ProposedPlanDelta,
    ProposedPlanCommitted, SessionClosed>;

inline constexpr auto kReadModelPatchKinds =
    variant_detail::MakeVariantKinds<ReadModelPatchPayload>(
        std::make_index_sequence<std::variant_size_v<ReadModelPatchPayload>>{});
static_assert(variant_detail::HasUniqueNonEmptyKinds(kReadModelPatchKinds),
              "Every ReadModelPatchPayload alternative must declare a unique "
              "non-empty kKind");

// Ordered, versioned delta. `revision` is the Base revision produced by
// applying this patch (always previous revision + 1).
struct ReadModelPatch {
  std::uint64_t revision{0};
  ReadModelPatchPayload payload{};
};

// A subscription receives either a complete Base snapshot or one Patch.
using ReadModelEvent = std::variant<ReadModelBase, ReadModelPatch>;

// The single state-transition function for the projection. Every coordinator
// mutation goes through this function before being published, so
// Apply(Base, Patches...) is exactly the live Base at the final revision.
// High-frequency streaming paths use ApplyReadModelPatchInPlace to avoid
// deep-copying `records` on every token or tool-output delta.
void ApplyReadModelPatchInPlace(ReadModelBase& base,
                                const ReadModelPatch& patch);

[[nodiscard]] ReadModelBase ApplyReadModelPatch(const ReadModelBase& base,
                                                const ReadModelPatch& patch);

// Applies an ordered patch sequence. Fails with kInvalidArgument when a patch
// revision is not exactly the next revision, so a stale/gapped stream can
// never silently diverge.
[[nodiscard]] Result<ReadModelBase> ApplyReadModelPatches(
    ReadModelBase base, std::span<const ReadModelPatch> patches);

// Returns non-owning pointers to the records along `base.lineage`, in lineage
// order. Pointers remain valid while `base.records` is not mutated.
[[nodiscard]] std::vector<const ReadRecord*> ActiveLineageRecords(
    const ReadModelBase& base);

// Returns true when `turn_id` is stamped on at least one record along the
// active branch (`base.lineage`). Dropped turns (never committed) and turns
// committed only on inactive/rolled-back branches return false.
[[nodiscard]] bool ActiveBranchHasTurn(const ReadModelBase& base,
                                       std::string_view turn_id);

// Returns the active branch's effective model-context entries. With no
// Compaction Boundary this is the full active lineage. Otherwise it contains
// only the latest boundary, its retained non-genesis suffix, and later entries.
[[nodiscard]] std::vector<const ReadRecord*> ActiveContextRecords(
    const ReadModelBase& base);

// Cumulative session statistics aggregated over ALL records in `base.records`
// plus active branch context-window usage (stopping at
// CompactionBoundaryRecord).
struct SessionStats {
  std::int64_t user_messages{0};
  std::int64_t assistant_messages{0};
  std::int64_t tool_calls{0};
  std::int64_t tool_results{0};
  std::int64_t bash_commands{0};
  std::int64_t total_messages{0};
  std::int64_t input_tokens{0};
  std::int64_t output_tokens{0};
  std::int64_t cache_read_tokens{0};
  std::int64_t cache_write_tokens{0};
  std::int64_t total_tokens{0};
  double total_cost_usd{0.0};
  // True iff at least one usage record carried provider-reported cost or
  // matched known model pricing (distinguishing unknown pricing from $0.00
  // free pricing).
  bool has_known_cost{false};
  // Unknown until a priced turn is seen; estimated when any contributing turn
  // uses catalog pricing, even if other contributing turns are provider-priced.
  pike::ai::CostSource cost_source{pike::ai::CostSource::kUnknown};
  // Sum of per-turn list-price equivalents (TokenCost::list_total, else the
  // turn's total); set once any contributing turn carries a list price.
  std::optional<double> list_cost_usd{};
  // Active branch's latest post-compaction context tokens (nullopt when no
  // post-compaction assistant turn with valid usage exists).
  std::optional<std::int64_t> context_tokens{};
  std::int64_t context_window{0};
  bool operator==(const SessionStats&) const = default;
};

[[nodiscard]] SessionStats ComputeSessionStats(
    const ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& active_model = std::nullopt);

// Runtime metadata used to compute dual-scope context occupancy and per-turn
// billed usage from a ReadModelBase snapshot.
struct TurnTelemetryOptions {
  std::optional<pike::ai::ModelInfo> active_model{};
  std::optional<pike::ai::ProviderProtocol> protocol{};
  std::optional<pike::ai::CacheRetention> cache_retention{};
  std::size_t reserve_tokens{16384};
  bool auto_compaction_enabled{true};
};

// Computes latest-call context occupancy from the active branch's most recent
// post-compaction non-error, non-aborted AssistantTurnRecord.
[[nodiscard]] std::optional<ContextOccupancy> ComputeContextOccupancy(
    const ReadModelBase& base, const TurnTelemetryOptions& options = {});

// Computes dual-scope telemetry (latest-call context occupancy + summed billed
// usage totals) for a single `turn_id` across `base.records`.
[[nodiscard]] TurnTelemetry ComputeTurnTelemetry(
    const ReadModelBase& base, std::string_view turn_id,
    const TurnTelemetryOptions& options = {});

// Trimmed text of the last substantive assistant turn on the active branch.
[[nodiscard]] std::optional<std::string> ExtractLastAssistantText(
    const ReadModelBase& base);

// One user prompt entry eligible for `/fork`.
struct ForkableUserMessage {
  std::string entry_id{};
  std::string text{};
  bool operator==(const ForkableUserMessage&) const = default;
};

[[nodiscard]] std::vector<ForkableUserMessage> ListForkableUserMessages(
    const ReadModelBase& base);

enum class ResourceCommandSource : std::uint8_t {
  kPrompt = 0,
  kSkill,
  kBuiltin,
};

// One slash-invocable prompt template or skill command derived from
// ReadModelBase::resources.
struct ResourceCommand {
  std::string name{};
  std::string description{};
  std::string file_path{};
  ResourceCommandSource source{ResourceCommandSource::kPrompt};
  bool operator==(const ResourceCommand&) const = default;
};

[[nodiscard]] std::vector<ResourceCommand> ListResourceCommands(
    const ReadModelBase& base);

// Decodes persisted `ToolExecutionRecord.details_json` payloads for
// `update_todo` and `propose_plan`.
[[nodiscard]] std::optional<TodoListState> ParseTodoListDetailsJson(
    std::string_view details_json);
[[nodiscard]] std::optional<ProposedPlanState> ParseProposedPlanDetailsJson(
    std::string_view details_json);

// Reconstructs the latest branch-scoped Task Checklist and Proposed Plan
// purely by replaying active-lineage Conversation Records.
[[nodiscard]] std::optional<TodoListState> ReplayTodoList(
    const ReadModelBase& base);
[[nodiscard]] std::optional<ProposedPlanState> ReplayProposedPlan(
    const ReadModelBase& base);

}  // namespace pike::session
