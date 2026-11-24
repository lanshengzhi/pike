#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/StreamEvent.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pike::session {

// Stable identity of one Conversation Record within a session.
using RecordId = std::string;

// One model-requested tool invocation retained in conversation history so a
// resumed assistant turn can be replayed with its exact tool-call ids.
struct ToolCallRecord {
  std::string id{};
  std::string name{};
  std::string arguments{};
  std::string thought_signature{};
  std::string tool_namespace{};
  bool operator==(const ToolCallRecord&) const = default;
};

// Frozen prefix snapshot committed once on a branch before its first inference
// request so subsequent turns never mutate the cached prefix (ADR-0014).
struct SessionGenesisRecord {
  std::string frozen_system_prompt{};
  std::vector<pike::ai::ToolSchema> frozen_tools{};
  std::int64_t timestamp_ms{0};
  bool operator==(const SessionGenesisRecord&) const = default;
};

// Append-only mid-session context or tool-set delta (e.g., `tool_search`
// activating deferred MCP tools or `/reload` injecting a `<system_reminder>`)
// that preserves strict prefix monotonicity (ADR-0014).
struct RuntimeContextDeltaRecord {
  std::string kind{};
  std::string content{};
  std::vector<pike::ai::ToolSchema> added_tools{};
  std::int64_t timestamp_ms{0};
  bool operator==(const RuntimeContextDeltaRecord&) const = default;
};

struct UserPromptRecord {
  std::string text{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::int64_t timestamp_ms{0};
  bool operator==(const UserPromptRecord&) const = default;
};

struct AssistantTurnRecord {
  std::string text{};
  std::string text_signature{};
  std::string reasoning{};
  std::string reasoning_signature{};
  std::vector<ToolCallRecord> tool_calls{};
  std::string provider{};
  std::string model{};
  std::string thinking_level{};
  std::optional<pike::ai::TokenUsage> usage{};
  // Derived via PiStopReason(finish_reason, outcome): "stop", "length",
  // "toolUse", "error", or "aborted" (ADR-0007).
  std::string stop_reason{"stop"};
  std::string error_message{};
  std::int64_t timestamp_ms{0};
  bool operator==(const AssistantTurnRecord&) const = default;
};

struct ToolExecutionRecord {
  std::string tool_call_id{};
  std::string tool_name{};
  std::string arguments_json{};
  bool success{true};
  std::string content{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::string error_code{};
  std::string error_message{};
  std::string details_json{};
  std::string spilled_output_path{};
  std::size_t raw_byte_size{0};
  std::int64_t timestamp_ms{0};
  bool operator==(const ToolExecutionRecord&) const = default;
};

struct UserBashRecord {
  std::string command{};
  std::string output{};
  std::int32_t exit_code{0};
  bool success{true};
  bool cancelled{false};
  bool truncated{false};
  std::string full_output_path{};
  bool exclude_from_context{false};
  std::int64_t timestamp_ms{0};
  bool operator==(const UserBashRecord&) const = default;
};

struct ModelChangeRecord {
  std::string provider{};
  std::string model_id{};
  bool operator==(const ModelChangeRecord&) const = default;
};

struct ThinkingLevelChangeRecord {
  std::string thinking_level{};
  bool operator==(const ThinkingLevelChangeRecord&) const = default;
};

struct UsageRecord {
  std::string kind{};
  std::string provider{};
  std::string model{};
  pike::ai::TokenUsage usage{};
  std::string note{};
  bool operator==(const UsageRecord&) const = default;
};

struct BranchSummaryRecord {
  std::string summary{};
  std::string source_branch_id{};
  std::string source_record_id{};
  std::string details_json{};
  std::optional<pike::ai::TokenUsage> usage{};
  bool from_hook{false};
  bool operator==(const BranchSummaryRecord&) const = default;
};

struct CompactionBoundaryRecord {
  std::string summary{};
  std::size_t compacted_record_count{0};
  std::string first_kept_record_id{};
  std::size_t kept_record_count{0};
  std::int64_t tokens_before{0};
  std::optional<pike::ai::TokenUsage> usage{};
  std::string details_json{};
  bool from_hook{false};
  bool operator==(const CompactionBoundaryRecord&) const = default;
};

struct LabelRecord {
  std::string target_id{};
  std::optional<std::string> label{};
  bool operator==(const LabelRecord&) const = default;
};

struct SessionInfoRecord {
  std::optional<std::string> name{};
  bool operator==(const SessionInfoRecord&) const = default;
};

// Workspace git shadow-tree snapshot marker (Phase 2 hook, ADR-0014).
struct CheckpointRecord {
  std::string git_tree_sha{};
  std::string label{};
  std::int64_t timestamp_ms{0};
  bool operator==(const CheckpointRecord&) const = default;
};

// Child sub-agent execution summary linked into parent history (Phase 3 hook,
// ADR-0014).
struct SubagentExecutionRecord {
  std::string child_session_id{};
  std::string agent_role{};
  std::string task_summary{};
  std::string result_summary{};
  bool success{true};
  std::int64_t timestamp_ms{0};
  bool operator==(const SubagentExecutionRecord&) const = default;
};

using ConversationRecord =
    std::variant<SessionGenesisRecord, RuntimeContextDeltaRecord,
                 UserPromptRecord, AssistantTurnRecord, ToolExecutionRecord,
                 UserBashRecord, ModelChangeRecord, ThinkingLevelChangeRecord,
                 UsageRecord, BranchSummaryRecord, CompactionBoundaryRecord,
                 LabelRecord, SessionInfoRecord, CheckpointRecord,
                 SubagentExecutionRecord>;

// Stable discriminator for a Conversation Record variant.
[[nodiscard]] std::string_view ConversationRecordKind(
    const ConversationRecord& record) noexcept;

}  // namespace pike::session
