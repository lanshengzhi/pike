#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/PromptQueue.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace pike::session {

struct SubmitPrompt {
  std::string prompt{};
  std::vector<pike::ai::ImageBlock> images{};
  PromptDelivery delivery{PromptDelivery::kSteer};
  bool queue_only{false};
};

struct ClearQueuedPrompts {};

struct InterruptRun {};

struct SwitchBranch {
  std::string record_id{};
  std::string summary{};
  bool generate_summary{false};
  std::string summary_instructions{};
  bool restore_workspace{false};
};

struct ResolveApproval {
  std::string approval_id{};
  ApprovalDecision decision{ApprovalDecision::kApproveOnce};
};

struct UndoLastTurn {
  bool restore_workspace{true};
};

struct RunUserBash {
  std::string command{};
  std::optional<std::int32_t> timeout_ms{};
  bool exclude_from_context{false};
  std::optional<std::string> request_id{};
};

struct SwitchModel {
  std::string model{};
};

struct CompactSession {
  std::string instructions{};
};

struct AppendBranchSummary {
  std::string summary{};
  std::string source_branch_id{};
  std::string source_record_id{};
};

struct NewSession {
  std::string session_id{};
  std::string parent_session{};
  std::string name{};
};

struct ResumeSession {
  std::string session_path_or_id{};
};

struct SetSessionName {
  std::string name{};
};

struct SetEntryLabel {
  std::string target_id{};
  std::optional<std::string> label{};
};

struct ForkSession {
  std::string entry_id{};
  bool at_entry{false};
};

struct CloneSession {};

struct ImportSession {
  std::string input_path{};
};

enum class SessionExportFormat : std::uint8_t {
  kAuto = 0,
  kJsonl,
};

// Exports the active session to `pike_session_v1` JSONL (`/export`). Idle-only.
// Publishes SessionExported on the Read Model stream with the written path.
struct ExportSession {
  std::string output_path{};
  SessionExportFormat format{SessionExportFormat::kJsonl};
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
  ProjectTrustAction action{ProjectTrustAction::kTrust};
};

struct ReloadResources {};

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
  std::string status_message{};
};

struct AbortUserBash {};

struct SetThinkingLevel {
  pike::ai::ThinkingLevel level{pike::ai::ThinkingLevel::kOff};
};

struct SetAutoCompaction {
  bool enabled{true};
};

struct SetQueueMode {
  std::optional<pike::config::QueueDeliveryMode> steering_mode{};
  std::optional<pike::config::QueueDeliveryMode> follow_up_mode{};
};

struct SetAutoRetry {
  bool enabled{true};
};

struct AbortRetry {};

struct UpdateUserSettings {
  pike::config::UserSettingsPatch patch{};
};

struct CloseSession {};

using SessionCommand =
    std::variant<SubmitPrompt, InterruptRun, SwitchBranch, ResolveApproval,
                 UndoLastTurn, RunUserBash, AbortUserBash, SwitchModel,
                 SetThinkingLevel, CompactSession, SetAutoCompaction,
                 SetQueueMode, SetAutoRetry, AbortRetry, AppendBranchSummary,
                 ClearQueuedPrompts, NewSession, ResumeSession, SetSessionName,
                 SetEntryLabel, ForkSession, CloneSession, ImportSession,
                 ExportSession, SetProjectTrust, ReloadResources, ManageMcp,
                 UpdateUserSettings, CloseSession>;

}  // namespace pike::session
