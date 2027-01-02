#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/Interaction.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/tools/ExecutionPolicy.hpp"
#include "pike/tools/McpHost.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {

struct SubmitPrompt {
  static constexpr std::string_view kKind = "submit_prompt";
  std::string prompt{};
  std::vector<pike::AttachmentInput> attachments{};
  std::vector<std::string> invoked_skills{};
  PromptDelivery delivery{PromptDelivery::kSteer};
  // When true, fail with ErrorCode::kBusy if any work is active or any queued
  // prompt remains instead of enqueuing into Prompt Queue.
  bool reject_if_busy{false};
};

struct ClearQueuedPrompts {
  static constexpr std::string_view kKind = "clear_queued_prompts";
};

struct InterruptRun {
  static constexpr std::string_view kKind = "interrupt_run";
  // When true, discards uninjected user-submitted queued prompts (Steering and
  // Follow-Up).
  bool clear_user_queue{false};
};

// Resumes model generation from the active branch without appending an empty
// UserPromptRecord or mutating Session Genesis. Idle-only.
struct ResumeRun {
  static constexpr std::string_view kKind = "resume_run";
};

struct SwitchBranch {
  static constexpr std::string_view kKind = "switch_branch";
  std::string record_id{};
  std::string turn_id{};
  std::string summary{};
  bool generate_summary{false};
  std::string summary_instructions{};
};

struct RunUserBash {
  static constexpr std::string_view kKind = "run_user_bash";
  std::string command{};
  std::optional<std::int32_t> timeout_ms{};
  bool exclude_from_context{false};
  std::optional<std::string> request_id{};
};

struct SwitchModel {
  static constexpr std::string_view kKind = "switch_model";
  std::string model{};
};

struct CompactSession {
  static constexpr std::string_view kKind = "compact_session";
  std::string instructions{};
};

struct AppendBranchSummary {
  static constexpr std::string_view kKind = "append_branch_summary";
  std::string summary{};
  std::string source_branch_id{};
  std::string source_record_id{};
};

struct NewSession {
  static constexpr std::string_view kKind = "new_session";
  std::string session_id{};
  std::string parent_session{};
  std::string name{};
};

struct ResumeSession {
  static constexpr std::string_view kKind = "resume_session";
  std::string session_path_or_id{};
  // Set when the resume completes a launch (`pike --resume`): a model or
  // thinking level named at launch then outranks the session's history.
  bool keep_launch_choices{false};
};

struct SetSessionName {
  static constexpr std::string_view kKind = "set_session_name";
  std::string name{};
};

struct SetEntryLabel {
  static constexpr std::string_view kKind = "set_entry_label";
  std::string target_id{};
  std::optional<std::string> label{};
};

struct ForkSession {
  static constexpr std::string_view kKind = "fork_session";
  std::string entry_id{};
  bool at_entry{false};
};

struct CloneSession {
  static constexpr std::string_view kKind = "clone_session";
};

struct ImportSession {
  static constexpr std::string_view kKind = "import_session";
  std::string input_path{};
};

enum class ExportSessionFormat : std::uint8_t {
  // A `.jsonl` output path exports JSONL; an empty path or any other suffix
  // exports a self-contained HTML session viewer.
  kAuto = 0,
  kJsonl,
  kHtml,
};

// Optional resolved theme palette for HTML exports. Keys are theme token
// names ("userMessageBg", "toolSuccessBg", ...); values are CSS colors
// ("#rrggbb"). Unset tokens use a built-in dark palette, and page/card/info
// backgrounds derive from "userMessageBg" unless explicitly set.
struct ExportSessionTheme {
  std::map<std::string, std::string, std::less<>> colors{};
  std::optional<std::string> page_bg{};
  std::optional<std::string> card_bg{};
  std::optional<std::string> info_bg{};
  bool operator==(const ExportSessionTheme&) const = default;
};

// Exports the active session branch (`/export`). Idle-only. Publishes
// SessionExported on the Read Model stream with the format and written path.
struct ExportSession {
  static constexpr std::string_view kKind = "export_session";
  std::string output_path{};
  ExportSessionFormat format{ExportSessionFormat::kAuto};
  ExportSessionTheme theme{};
};

enum class ProjectTrustAction : std::uint8_t {
  kTrust = 0,
  kTrustParent,
  kTrustSessionOnly,
  kUntrust,
  kUntrustSessionOnly,
  kClear,
};

struct SetProjectTrust {
  static constexpr std::string_view kKind = "set_project_trust";
  ProjectTrustAction action{ProjectTrustAction::kTrust};
};

struct ReloadResources {
  static constexpr std::string_view kKind = "reload_resources";
  // Called once for an admitted reload after validation or cancellation.
  std::function<void(pike::Status)> on_validated{};
};

// Updates the active set of disabled skill names mid-session. Rejects disabled
// entries in future `SubmitPrompt.invoked_skills[]`; the model is told by a
// lightweight `RuntimeContextDeltaRecord` note on the next inference, without
// mutating frozen Session Genesis.
struct SetDisabledSkills {
  static constexpr std::string_view kKind = "set_disabled_skills";
  std::vector<std::string> disabled_skills{};
};

enum class McpAction : std::uint8_t {
  kStatus = 0,
  kReconnect,
  kEnable,
  kDisable,
  kSetExposure,
  kLogout,
};

struct ManageMcp {
  static constexpr std::string_view kKind = "manage_mcp";
  McpAction action{McpAction::kStatus};
  std::string server{};
  std::string exposure{};
};

// Server-keyed incremental MCP reconciliation (`Upsert` / `Remove` /
// `Reconnect`) for memory-only host-injected servers. Updates only changed
// servers: pure credential/URL rotation reconnects in place with zero
// RuntimeContextDelta and zero KV-cache perturbation once it settles (an
// inference meanwhile sees directly declared tools removed); topology drift
// reaches the model in a RuntimeContextDelta on the next inference, without
// mutating frozen Session Genesis tools.
struct ReconcileMcpServers {
  static constexpr std::string_view kKind = "reconcile_mcp_servers";
  std::vector<pike::tools::McpReconcileOp> operations{};
};

struct AbortUserBash {
  static constexpr std::string_view kKind = "abort_user_bash";
};

struct SetThinkingLevel {
  static constexpr std::string_view kKind = "set_thinking_level";
  pike::ai::ThinkingLevel level{pike::ai::ThinkingLevel::kOff};
};

// Hot-switches prompt-cache retention (`short` | `long` | `none`) and/or
// session-level cache routing scope (`prefix` | `session` | `off`) without
// restarting the session or mutating Session Genesis. Applied immediately on
// the next inference call (including mid-run tool loops and retries).
struct SetCachePolicy {
  static constexpr std::string_view kKind = "set_cache_policy";
  std::optional<pike::ai::CacheRetention> cache_retention{};
  std::optional<pike::ai::PromptCacheScope> prompt_cache_scope{};
  // When true (and `prompt_cache_scope` is nullopt), clears any session-level
  // scope override so the session inherits the provider route / config default.
  bool clear_prompt_cache_scope{false};
};

struct SetAutoCompaction {
  static constexpr std::string_view kKind = "set_auto_compaction";
  bool enabled{true};
};

struct SetQueueMode {
  static constexpr std::string_view kKind = "set_queue_mode";
  std::optional<pike::config::QueueDeliveryMode> steering_mode{};
  std::optional<pike::config::QueueDeliveryMode> follow_up_mode{};
};

struct SetAutoRetry {
  static constexpr std::string_view kKind = "set_auto_retry";
  bool enabled{true};
};

struct AbortRetry {
  static constexpr std::string_view kKind = "abort_retry";
};

struct UpdateUserSettings {
  static constexpr std::string_view kKind = "update_user_settings";
  pike::config::UserSettingsPatch patch{};
};

// Hot-switches the declarative Execution Policy anytime (including mid-run)
// with zero Session Genesis or <system_reminder> KV-cache perturbation. Clears
// all ephemeral session grants and immediately re-evaluates pending approvals.
struct SetExecutionPolicy {
  static constexpr std::string_view kKind = "set_execution_policy";
  pike::tools::ExecutionPolicy policy{};
};

// Resolves one open Interaction Request (such as a Tool Approval) by
// `interaction_id`. Allowed anytime while the session is open.
struct ResolveInteraction {
  static constexpr std::string_view kKind = "resolve_interaction";
  std::string interaction_id{};
  InteractionResolutionPayload resolution{};
};

// Commits one atomic ContextHandoffRecord onto the active branch (idle-only).
// When `handoff_id` is non-empty and already present on the active lineage,
// succeeds as an idempotent no-op without appending a duplicate record.
struct InjectHistory {
  static constexpr std::string_view kKind = "inject_history";
  std::optional<std::string> handoff_id{};
  std::string context{};
  std::vector<ContextHandoffMessage> messages{};
};

struct CloseSession {
  static constexpr std::string_view kKind = "close_session";
};

using SessionCommand = std::variant<
    SubmitPrompt, InterruptRun, ResumeRun, SwitchBranch, RunUserBash,
    AbortUserBash, SwitchModel, SetThinkingLevel, SetCachePolicy,
    SetExecutionPolicy, ResolveInteraction, CompactSession, SetAutoCompaction,
    SetQueueMode, SetAutoRetry, AbortRetry, AppendBranchSummary,
    ClearQueuedPrompts, NewSession, ResumeSession, SetSessionName,
    SetEntryLabel, ForkSession, CloneSession, ImportSession, ExportSession,
    SetProjectTrust, ReloadResources, SetDisabledSkills, ManageMcp,
    ReconcileMcpServers, UpdateUserSettings, InjectHistory, CloseSession>;

inline constexpr auto kSessionCommandKinds =
    variant_detail::MakeVariantKinds<SessionCommand>(
        std::make_index_sequence<std::variant_size_v<SessionCommand>>{});
static_assert(
    variant_detail::HasUniqueNonEmptyKinds(kSessionCommandKinds),
    "Every SessionCommand alternative must declare a unique non-empty kKind");

}  // namespace pike::session
