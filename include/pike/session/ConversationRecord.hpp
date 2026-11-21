#pragma once

#include <cstdint>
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
  bool operator==(const ToolCallRecord&) const = default;
};

// Session-side domain records (see GLOSSARY.md "Conversation Record").
// The variant seam keeps product session semantics out of pike_ai (ADR-0004).
struct UserPromptRecord {
  std::string text{};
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
  bool operator==(const AssistantTurnRecord&) const = default;
};

struct ToolExecutionRecord {
  std::string tool_call_id{};
  std::string tool_name{};
  std::string arguments_json{};
  bool success{true};
  // Normalized model-facing result text (identical to the transcript content
  // fed back by the Turn Engine).
  std::string content{};
  std::string error_code{};
  std::string error_message{};
  bool operator==(const ToolExecutionRecord&) const = default;
};

struct UserBashRecord {
  std::string command{};
  std::string output{};
  std::int32_t exit_code{0};
  bool success{true};
  bool operator==(const UserBashRecord&) const = default;
};

struct BranchSummaryRecord {
  std::string summary{};
  std::string source_branch_id{};
  std::string source_record_id{};
  bool operator==(const BranchSummaryRecord&) const = default;
};

struct CompactionBoundaryRecord {
  std::string summary{};
  // Records whose model-visible context this boundary replaces.
  std::size_t compacted_record_count{0};
  // Stable identity of the first record retained verbatim after the cut.
  // Empty only for detached in-memory contexts or legacy boundaries.
  std::string first_kept_record_id{};
  // Number of records directly before the boundary that stay model-visible.
  // Durable fallback when first_kept_record_id is unavailable (in-memory
  // histories, or a fork that removed the identified record).
  std::size_t kept_record_count{0};
  bool operator==(const CompactionBoundaryRecord&) const = default;
};

// Terminal marker of one Prompt Run, committed when the run ends so the
// journal distinguishes an aborted ending from a failure (ADR-0007). The
// dual field mirrors RunFinished: `finish_reason` stays alongside the new
// `outcome` instead of collapsing into pi's single stopReason shape. Values
// use the RunOutcomeName / FinishReasonName wire vocabulary; the pair
// derives pi's stop reason through the total PiStopReason mapping.
struct RunOutcomeRecord {
  // "completed" | "aborted" | "error" (RunOutcomeName).
  std::string outcome{};
  // Structured stop reason of the run's final assistant turn
  // (FinishReasonName).
  std::string finish_reason{};
  // Outcome detail: the terminal error identity for "error"; the preserved
  // in-flight error, or the layer-0 cancellation site, for "aborted"; empty
  // for "completed".
  std::string error_code{};
  std::string error_message{};
  bool operator==(const RunOutcomeRecord&) const = default;
};

using ConversationRecord =
    std::variant<UserPromptRecord, AssistantTurnRecord, ToolExecutionRecord,
                 UserBashRecord, BranchSummaryRecord, CompactionBoundaryRecord,
                 RunOutcomeRecord>;

// Stable journal payload discriminator for a record variant.
[[nodiscard]] std::string_view ConversationRecordKind(
    const ConversationRecord& record) noexcept;

}  // namespace pike::session
