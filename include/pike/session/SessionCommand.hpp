#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/PromptQueue.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace pike::session {

// Explicit frontend intent submitted to the Session Coordinator. Frontends
// never mutate session state directly (GLOSSARY.md "Session Command").
//
// Admission depends on session state, not on the caller: an idle session
// starts a Prompt Run immediately (unless `queue_only` is true), while a
// running session queues the message for injection instead of rejecting it.
struct SubmitPrompt {
  std::string prompt{};
  // Optional inline image attachments carried on the user message.
  std::vector<pike::ai::ImageBlock> images{};
  // Only meaningful while a Prompt Run is active (GLOSSARY.md "Steering
  // Message" / "Follow-Up Message"). The default matches the interactive
  // case: text typed while the agent works steers the run in progress.
  PromptDelivery delivery{PromptDelivery::kSteer};
  // When true (RPC `steer` / `follow_up`), always enqueue without starting a
  // new Prompt Run if the session is currently idle.
  bool queue_only{false};
};

// Drops every queued Steering/Follow-Up message without starting work. The
// queued messages are frontend-owned pending intents, so clearing them is
// admissible in any session status; observers see the new queue through the
// Read Model.
struct ClearQueuedPrompts {};

// Requests cancellation of the active Prompt Run and its provider transfer /
// in-flight tool work. The pending run ends with the Aborted outcome and a
// RunFinished patch carrying the three-valued terminal state; in-flight tool
// calls record aborted results first. Queued Steering/Follow-Up messages
// are not discarded: an aborted run leaves them in the Read Model queue for
// the next run or for the frontend to clear (ADR-0007).
struct InterruptRun {};

// Re-points the active cursor at an earlier record (or empty to reset to root
// for `/tree` navigation); the next append branches from there. When `summary`
// is non-empty, commits a BranchSummaryRecord from the abandoned leaf. When
// `generate_summary` is true and `summary` is empty, summarizes the abandoned
// branch through the active summarizer / Provider Adapter before switching.
struct SwitchBranch {
  std::string record_id{};
  std::string summary{};
  bool generate_summary{false};
  std::string summary_instructions{};
};

// Executes a user shell command and records it as a UserBashRecord.
struct RunUserBash {
  std::string command{};
  std::optional<std::int32_t> timeout_ms{};
  // When true (`!!` prefix), recorded with `excludeFromContext: true`.
  bool exclude_from_context{false};
  std::optional<std::string> request_id{};
};

// Replaces the model id used for subsequent Prompt Runs. Idle-only; frontend
// model selectors dispatch this instead of mutating session configuration.
struct SwitchModel {
  std::string model{};
};

// Summarizes the active branch through the Provider summarizer and appends a
// CompactionBoundaryRecord, so later context compilation sees the summary plus
// the retained recent records. `instructions` optionally focuses the summary
// (pi's `/compact [instructions]`). Idle-only; automatic PromptRun compaction
// is driven by the threshold and recovery policies.
struct CompactSession {
  std::string instructions{};
};

// Appends a BranchSummaryRecord. Empty source ids default to the active
// session/cursor, which is the summary of the branch being left behind.
struct AppendBranchSummary {
  std::string summary{};
  std::string source_branch_id{};
  std::string source_record_id{};
};

// Starts a fresh session in the current session directory (`/new`). Idle-only.
struct NewSession {
  std::string session_id{};
  std::string parent_session{};
  std::string name{};
};

// Loads and switches to another persisted session by file path or full/partial
// ID (`/resume`). Idle-only.
struct ResumeSession {
  std::string session_path_or_id{};
};

// Sets or clears the session display name via a `session_info` entry (`/name`).
// Allowed while a Prompt Run is active, matching pi.
struct SetSessionName {
  std::string name{};
};

// Sets or clears a user-defined bookmark label on `target_id` via a `label`
// entry (`/tree` label action). Idle-only.
struct SetEntryLabel {
  std::string target_id{};
  std::optional<std::string> label{};
};

// Forks the current session into a new session file containing the branch up to
// `entry_id` (`/fork`). Matches pi's fork semantics:
// - `at_entry == false` (default): `entry_id` names a user message; forks at
//   `entry.parent_id` and projects that user message text into
//   `ReadModelBase::forked_editor_text`.
// - `at_entry == true` (or empty `entry_id`): forks inclusively at `entry_id`
//   (or the active cursor when empty).
struct ForkSession {
  std::string entry_id{};
  bool at_entry{false};
};

// Clones the entire current session into a new session with a fresh ID and
// `parentSession` pointing to the current session file (`/clone`). Idle-only.
struct CloneSession {};

// Validates and imports an external `.jsonl` session file into the current
// session directory and switches to it (`/import`). Idle-only.
struct ImportSession {
  std::string input_path{};
};

enum class SessionExportFormat : std::uint8_t {
  kAuto = 0,  // `.jsonl` suffix -> JSONL, otherwise HTML.
  kHtml,
  kJsonl,
};

// Theme-resolved CSS background colors passed from the frontend on `/export`
// without leaking UI theme types into `pike_session`.
struct HtmlExportColors {
  std::string page_bg{};
  std::string card_bg{};
  std::string info_bg{};
  bool operator==(const HtmlExportColors&) const = default;
};

// Exports the active session to HTML or JSONL (`/export`). Idle-only.
// Publishes SessionExported on the Read Model stream with the written path.
struct ExportSession {
  std::string output_path{};
  SessionExportFormat format{SessionExportFormat::kAuto};
  std::optional<HtmlExportColors> theme_colors{};
};

// Explicit operator Project Trust update (`/trust`, ADR-0008). Idle-only.
// Persists `<agent-dir>/trust.json` for durable choices (or updates session
// trust state for session-only choices) and immediately reloads resources.
enum class ProjectTrustAction : std::uint8_t {
  kTrust = 0,
  kTrustParent,
  kTrustSessionOnly,
  kUntrust,
  kUntrustSessionOnly,
  kClear,
};

struct SetProjectTrust {
  ProjectTrustAction action{ProjectTrustAction::kTrust};
};

// Atomically re-resolves settings, Project Trust, Context Files, Skills,
// Prompt Templates, MCP servers, keybindings, and themes, publishing refreshed
// metadata and diagnostics via ReadModel (`/reload`, ADR-0008). Idle-only.
struct ReloadResources {};

// Runtime MCP server management (`/mcp`, ADR-0008). Idle-only except `kSync`
// (which projects async MCP startup completion and refreshes system-prompt
// sections without rejecting an active Prompt Run).
enum class McpAction : std::uint8_t {
  kStatus = 0,
  kReconnect,
  kEnable,
  kDisable,
  kSetExposure,
  kLogout,
  kSync,
};

struct ManageMcp {
  McpAction action{McpAction::kStatus};
  std::string server{};
  std::string exposure{};
  // Optional status/diagnostic message carried by `kSync`.
  std::string status_message{};
};

// Cancels an active user shell command (`!`/`!!` / RPC `abort_bash`) without
// interrupting an unrelated Prompt Run.
struct AbortUserBash {};

// Updates the active thinking/reasoning level for subsequent turns, clamping
// to the active model's supported capability.
struct SetThinkingLevel {
  pike::ai::ThinkingLevel level{pike::ai::ThinkingLevel::kOff};
};

// Enables or disables automatic compaction (threshold and context-overflow
// recovery). Manual `CompactSession` is unaffected.
struct SetAutoCompaction {
  bool enabled{true};
};

// Updates steering and/or follow-up queue drain mode (`all` vs
// `one-at-a-time`).
struct SetQueueMode {
  std::optional<pike::config::QueueDeliveryMode> steering_mode{};
  std::optional<pike::config::QueueDeliveryMode> follow_up_mode{};
};

// Enables or disables automatic retry backoff on transient provider errors.
struct SetAutoRetry {
  bool enabled{true};
};

// Aborts an active retry backoff timer without cancelling unrelated work.
struct AbortRetry {};

// Persists a partial user settings patch into `<agent-dir>/settings.json`,
// refreshes the merged settings in the Read Model and runtime coordinator
// configuration (queue delivery, auto-compaction, auto-retry, codemode), and
// publishes a lightweight SessionSettingsChanged patch without restarting MCP
// servers or rescanning skills/context files (matching pi's /settings and
// /scoped-models behavior, ADR-0004, ADR-0008). Allowed while a Prompt Run is
// active.
struct UpdateUserSettings {
  pike::config::UserSettingsPatch patch{};
};

struct CloseSession {};

using SessionCommand =
    std::variant<SubmitPrompt, InterruptRun, SwitchBranch, RunUserBash,
                 AbortUserBash, SwitchModel, SetThinkingLevel, CompactSession,
                 SetAutoCompaction, SetQueueMode, SetAutoRetry, AbortRetry,
                 AppendBranchSummary, ClearQueuedPrompts, NewSession,
                 ResumeSession, SetSessionName, SetEntryLabel, ForkSession,
                 CloneSession, ImportSession, ExportSession, SetProjectTrust,
                 ReloadResources, ManageMcp, UpdateUserSettings, CloseSession>;

}  // namespace pike::session
