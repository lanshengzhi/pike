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
  // Optional provider-specific thought signature (pi
  // ToolCall.thoughtSignature).
  std::string thought_signature{};
  // Optional provider namespace (pi ToolCall.namespace).
  std::string tool_namespace{};
  bool operator==(const ToolCallRecord&) const = default;
};

// Named prompt section delta inside a pi JSONL v3 system message: a string
// value sets/replaces the section, while std::nullopt removes it (JSON null).
struct SystemSectionDelta {
  std::string name{};
  std::optional<std::string> value{};
  bool operator==(const SystemSectionDelta&) const = default;
};

// Session-side domain records (see GLOSSARY.md "Conversation Record",
// ADR-0009). The variant seam keeps product session semantics out of pike_ai
// (ADR-0004).

// Incremental system prompt and tool declaration state (pi role: "system").
struct SystemMessageRecord {
  std::string content{};
  std::vector<SystemSectionDelta> sections{};
  std::vector<pike::ai::ToolSchema> tools_added{};
  std::vector<std::string> tools_removed{};
  std::int64_t timestamp_ms{0};
  bool operator==(const SystemMessageRecord&) const = default;
};

struct UserPromptRecord {
  std::string text{};
  // Optional multimodal content blocks (text + image). When empty, `text` is
  // the sole prompt content.
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::int64_t timestamp_ms{0};
  bool operator==(const UserPromptRecord&) const = default;
};

struct AssistantTurnRecord {
  std::string text{};
  // Opaque text signature preserved across multi-turn replay (ADR-0011).
  std::string text_signature{};
  // Extended-thinking text/signature must survive resume for replay.
  std::string reasoning{};
  std::string reasoning_signature{};
  std::vector<ToolCallRecord> tool_calls{};
  // pi JSONL v3 assistant metadata and stop reason (ADR-0009).
  std::string api{};
  std::string provider{};
  std::string model{};
  std::optional<pike::ai::TokenUsage> usage{};
  // Derived via PiStopReason(finish_reason, outcome): "stop", "length",
  // "toolUse", "error", "aborted" (or preserved verbatim when loaded from pi).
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
  // Normalized model-facing result text (identical to the transcript content
  // fed back by the Prompt Run).
  std::string content{};
  // Optional multimodal content blocks (text + image) for pi toolResult parity.
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::string error_code{};
  std::string error_message{};
  // Optional raw JSON payload preserved from pi toolResult.details.
  std::string details_json{};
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
  // When true (pi `!!` prefix), excluded from LLM context compilation.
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
  // Maps to pi JSONL v3 `fromId`.
  std::string source_record_id{};
  std::string details_json{};
  std::optional<pike::ai::TokenUsage> usage{};
  bool from_hook{false};
  bool operator==(const BranchSummaryRecord&) const = default;
};

struct CompactionBoundaryRecord {
  std::string summary{};
  // Records whose model-visible context this boundary replaces.
  std::size_t compacted_record_count{0};
  // Stable identity of the first record retained verbatim after the cut
  // (maps to pi JSONL v3 `firstKeptEntryId`).
  std::string first_kept_record_id{};
  // Number of records directly before the boundary that stay model-visible.
  // Durable fallback when first_kept_record_id is unavailable (in-memory
  // histories, or a fork that removed the identified record).
  std::size_t kept_record_count{0};
  // Token count before compaction (pi JSONL v3 `tokensBefore`).
  std::int64_t tokens_before{0};
  // Complete replayed system prompt and tool state at this compaction boundary.
  std::optional<SystemMessageRecord> system_message{};
  std::optional<pike::ai::TokenUsage> usage{};
  std::string details_json{};
  bool from_hook{false};
  bool operator==(const CompactionBoundaryRecord&) const = default;
};

// Append-only edit to an earlier model-visible entry's context contribution
// (pi JSONL v3 `type: "context_edit"`).
struct ContextEditRecord {
  std::string target_id{};
  // When true (`replacement: null`), the target entry is omitted from context.
  bool omit{false};
  // Replacement text (for string replacement) or joined text preview.
  std::string replacement_text{};
  // Replacement structured content blocks (when content is a block array).
  std::vector<pike::ai::ContentBlock> replacement_blocks{};
  // Optional structured assistant blocks (`thinking`/`text`/`toolCall`) when
  // editing an assistant turn.
  std::vector<pike::ai::AssistantBlock> replacement_assistant_blocks{};
  std::vector<ToolCallRecord> replacement_tool_calls{};
  bool replacement_is_array{false};
  // Raw JSON value of `replacement.content` for lossless preservation of
  // assistant/toolCall/thinking block replacements.
  std::string replacement_raw_json{};
  bool operator==(const ContextEditRecord&) const = default;
};

// User-defined bookmark/marker on an entry (pi JSONL v3 `type: "label"`).
struct LabelRecord {
  std::string target_id{};
  // Empty / std::nullopt clears the label on target_id.
  std::optional<std::string> label{};
  bool operator==(const LabelRecord&) const = default;
};

// Session metadata entry such as display name (pi JSONL v3 `type:
// "session_info"`).
struct SessionInfoRecord {
  std::optional<std::string> name{};
  bool operator==(const SessionInfoRecord&) const = default;
};

// Extension / branch-scoped state entry that does NOT participate in LLM
// context (pi JSONL v3 `type: "custom"`, e.g. `codemode-store`).
struct CustomEntryRecord {
  std::string custom_type{};
  // Raw JSON representation of `data`, empty when omitted.
  std::string data_json{};
  bool operator==(const CustomEntryRecord&) const = default;
};

// Extension-injected message that DOES participate in LLM context as a user
// message (pi JSONL v3 `type: "custom_message"`).
struct CustomMessageRecord {
  std::string custom_type{};
  std::string content_text{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  bool content_is_array{false};
  bool display{true};
  std::string details_json{};
  bool operator==(const CustomMessageRecord&) const = default;
};

// Lossless pass-through for unknown/future pi entry types (or unknown message
// roles) so sessions remain bidirectionally interchangeable (ADR-0009).
struct UnknownEntryRecord {
  std::string entry_type{};
  // Verbatim JSON object of the original entry line.
  std::string raw_json{};
  bool operator==(const UnknownEntryRecord&) const = default;
};

using ConversationRecord =
    std::variant<SystemMessageRecord, UserPromptRecord, AssistantTurnRecord,
                 ToolExecutionRecord, UserBashRecord, ModelChangeRecord,
                 ThinkingLevelChangeRecord, UsageRecord, BranchSummaryRecord,
                 CompactionBoundaryRecord, ContextEditRecord, LabelRecord,
                 SessionInfoRecord, CustomEntryRecord, CustomMessageRecord,
                 UnknownEntryRecord>;

// Stable discriminator for a Conversation Record variant.
[[nodiscard]] std::string_view ConversationRecordKind(
    const ConversationRecord& record) noexcept;

}  // namespace pike::session
