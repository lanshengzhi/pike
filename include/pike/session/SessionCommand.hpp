#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/PromptQueue.hpp"

#include <cstdint>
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
  std::vector<pike::ai::ImageBlock> images{};
  PromptDelivery delivery{PromptDelivery::kSteer};
  bool queue_only{false};
  // Nonzero only when rebuilding an existing queue entry: preserve its stable
  // QueuedPrompt::id so other subscribers can reconcile the same RunFinished.
  std::uint64_t restore_queued_id{0};
};

struct ClearQueuedPrompts {
  static constexpr std::string_view kKind = "clear_queued_prompts";
};

struct InterruptRun {
  static constexpr std::string_view kKind = "interrupt_run";
};

struct SwitchBranch {
  static constexpr std::string_view kKind = "switch_branch";
  std::string record_id{};
  std::string summary{};
  bool generate_summary{false};
  std::string summary_instructions{};
  bool restore_workspace{false};
};

struct ResolveApproval {
  static constexpr std::string_view kKind = "resolve_approval";
  std::string approval_id{};
  ApprovalDecision decision{ApprovalDecision::kApproveOnce};
};

struct UndoLastTurn {
  static constexpr std::string_view kKind = "undo_last_turn";
  bool restore_workspace{true};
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

// Exports the active session to `pike_session_v1` JSONL (`/export`). Idle-only.
// Publishes SessionExported on the Read Model stream with the written path.
struct ExportSession {
  static constexpr std::string_view kKind = "export_session";
  std::string output_path{};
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
};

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
  static constexpr std::string_view kKind = "manage_mcp";
  McpAction action{McpAction::kStatus};
  std::string server{};
  std::string exposure{};
  std::string status_message{};
};

struct AbortUserBash {
  static constexpr std::string_view kKind = "abort_user_bash";
};

struct SetThinkingLevel {
  static constexpr std::string_view kKind = "set_thinking_level";
  pike::ai::ThinkingLevel level{pike::ai::ThinkingLevel::kOff};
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

struct CloseSession {
  static constexpr std::string_view kKind = "close_session";
};

using SessionCommand =
    std::variant<SubmitPrompt, InterruptRun, SwitchBranch, ResolveApproval,
                 UndoLastTurn, RunUserBash, AbortUserBash, SwitchModel,
                 SetThinkingLevel, CompactSession, SetAutoCompaction,
                 SetQueueMode, SetAutoRetry, AbortRetry, AppendBranchSummary,
                 ClearQueuedPrompts, NewSession, ResumeSession, SetSessionName,
                 SetEntryLabel, ForkSession, CloneSession, ImportSession,
                 ExportSession, SetProjectTrust, ReloadResources, ManageMcp,
                 UpdateUserSettings, CloseSession>;

inline constexpr auto kSessionCommandKinds =
    variant_detail::MakeVariantKinds<SessionCommand>(
        std::make_index_sequence<std::variant_size_v<SessionCommand>>{});
static_assert(
    variant_detail::HasUniqueNonEmptyKinds(kSessionCommandKinds),
    "Every SessionCommand alternative must declare a unique non-empty kKind");

}  // namespace pike::session
