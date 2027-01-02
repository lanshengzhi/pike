#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/Skills.hpp"
#include "pike/support/MediaBlobStore.hpp"
#include "pike/support/Result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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
  std::string item_id{};
  bool operator==(const ToolCallRecord&) const = default;
};

// Frozen prefix snapshot committed once on a branch before its first inference
// request so subsequent turns never mutate the cached prefix.
struct SessionGenesisRecord {
  static constexpr std::string_view kKind = "session_genesis";
  // Ordered structured system prompt sections; mutually exclusive with
  // `content`.
  std::vector<pike::config::SystemPromptSection> sections{};
  // Opaque custom system prompt (populated only when `sections` is empty).
  std::string content{};
  std::vector<pike::ai::ToolSchema> frozen_tools{};
  std::int64_t timestamp_ms{0};
  // Omitted for the usual case where activation equals declaration.
  std::vector<std::string> active_tools{};
  std::vector<std::string> promoted_tools{};
  // Normalized (trimmed, deduplicated, sorted) skill names excluded at
  // Session Genesis.
  std::vector<std::string> disabled_skills{};
  // Names of the skills listed in the `<skills>` section.
  std::vector<std::string> listed_skills{};
  bool operator==(const SessionGenesisRecord&) const = default;
};

// Only changed schemas are persisted. Active names retain order and include
// tools whose direct declarations are suppressed by codemode-only mode.
struct ToolSelectionDelta {
  std::vector<pike::ai::ToolSchema> added{};
  std::vector<std::string> removed{};
  std::vector<std::string> active{};
  std::vector<std::string> promoted{};
  bool operator==(const ToolSelectionDelta&) const = default;
};

// Append-only context changes. Pure tool-selection deltas emit no text
// reminder; `kind` is purely informational/diagnostic.
struct RuntimeContextDeltaRecord {
  static constexpr std::string_view kKind = "runtime_context_delta";
  std::string kind{};
  std::string content{};
  std::int64_t timestamp_ms{0};
  // Optional strictly body-free structured JSON metadata (e.g. BashDetailsWire
  // for background job completions).
  std::string details_json{};
  // Structured system prompt section patches (`value == std::nullopt` removes
  // the named section).
  std::vector<pike::config::SystemPromptSectionDelta> sections{};
  // Present only when the effective disabled-skill set changed; carries the
  // full normalized disabled-skill list.
  std::optional<std::vector<std::string>> disabled_skills{};
  // With a `skills` section patch: names of the skills it lists.
  std::vector<std::string> listed_skills{};
  // Re-enabled skills whose current entry the model has not seen; rendered
  // after `content`.
  std::vector<pike::config::SkillEntry> introduced_skills{};
  std::optional<ToolSelectionDelta> tool_selection{};
  bool operator==(const RuntimeContextDeltaRecord&) const = default;
};

// The model-visible text of a delta: its note, then its section patches.
[[nodiscard]] std::string FormatContextDelta(
    const RuntimeContextDeltaRecord& delta);

struct UserPromptRecord {
  static constexpr std::string_view kKind = "user";
  std::string text{};
  // Immutable expanded prompt text (with `<skill ...>` blocks, template
  // substitution, or downgraded-media notes baked in at submission time) used
  // for deterministic KV-cache replay. Empty when identical to `text`.
  std::string expanded_text{};
  std::vector<std::string> invoked_skills{};
  std::optional<std::string> template_name{};
  // Lightweight content-addressed media metadata (zero inline Base64).
  std::vector<pike::MediaRef> attachments{};
  // Legacy inline content blocks (preserved for decoding pre-ADR-0009 JSONL
  // sessions; new user prompts persist media solely via `attachments`).
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::int64_t timestamp_ms{0};
  bool operator==(const UserPromptRecord&) const = default;
};

struct AssistantTurnRecord {
  static constexpr std::string_view kKind = "assistant";
  std::string text{};
  std::string text_signature{};
  std::string reasoning{};
  std::string reasoning_signature{};
  std::vector<ToolCallRecord> tool_calls{};
  std::string provider{};
  std::string model{};
  std::string thinking_level{};
  std::optional<pike::ai::TokenUsage> usage{};
  std::string stop_reason{"stop"};
  std::string error_message{};
  std::int64_t timestamp_ms{0};
  std::vector<pike::ai::AssistantBlock> blocks{};
  bool operator==(const AssistantTurnRecord&) const = default;
};

struct ToolExecutionRecord {
  static constexpr std::string_view kKind = "tool_result";
  std::string tool_call_id{};
  std::string tool_name{};
  std::string arguments_json{};
  bool success{true};
  pike::ai::ToolEffect effect{pike::ai::ToolEffect::kUnknown};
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
  static constexpr std::string_view kKind = "bash_execution";
  std::string command{};
  std::string output{};
  std::optional<std::int32_t> exit_code{};
  bool success{true};
  bool cancelled{false};
  bool truncated{false};
  std::string full_output_path{};
  bool exclude_from_context{false};
  std::int64_t timestamp_ms{0};
  std::optional<std::int32_t> signal{};
  std::optional<bool> incomplete_output{};
  // For outcomes without a numeric exit code or signal, such as a lost status.
  std::optional<std::string> execution_stop{};
  bool operator==(const UserBashRecord&) const = default;
};

// Extension-injected message preserved from Pi session files. It participates
// in model context as a user message without inventing extension semantics.
struct CustomMessageRecord {
  static constexpr std::string_view kKind = "custom_message";
  std::string custom_type{};
  std::string text{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  bool display{false};
  std::string details_json{};
  std::int64_t timestamp_ms{0};
  bool operator==(const CustomMessageRecord&) const = default;
};

struct ModelChangeRecord {
  static constexpr std::string_view kKind = "model_change";
  std::string provider{};
  std::string model_id{};
  bool operator==(const ModelChangeRecord&) const = default;
};

struct ThinkingLevelChangeRecord {
  static constexpr std::string_view kKind = "thinking_level_change";
  // Level in effect, already clamped to the active model.
  std::string thinking_level{};
  // Level the user chose, when the active model or its own setting made
  // `thinking_level` differ. Restored by the next model that supports it.
  std::string requested_level{};
  bool operator==(const ThinkingLevelChangeRecord&) const = default;
};

struct UsageRecord {
  static constexpr std::string_view kKind = "usage";
  std::string kind{};
  std::string provider{};
  std::string model{};
  pike::ai::TokenUsage usage{};
  std::string note{};
  bool operator==(const UsageRecord&) const = default;
};

struct BranchSummaryRecord {
  static constexpr std::string_view kKind = "branch_summary";
  std::string summary{};
  std::string source_branch_id{};
  std::string source_record_id{};
  std::string details_json{};
  std::optional<pike::ai::TokenUsage> usage{};
  std::string provider{};
  std::string model{};
  bool operator==(const BranchSummaryRecord&) const = default;
};

struct BranchHeadRecord {
  static constexpr std::string_view kKind = "branch_head";
  std::optional<std::string> target_id{};
  bool operator==(const BranchHeadRecord&) const = default;
};

struct CompactionBoundaryRecord {
  static constexpr std::string_view kKind = "compaction";
  std::string summary{};
  std::size_t compacted_record_count{0};
  // Empty when the boundary kept nothing.
  std::string first_kept_record_id{};
  std::int64_t tokens_before{0};
  std::optional<pike::ai::TokenUsage> usage{};
  std::string details_json{};
  std::string provider{};
  std::string model{};
  bool operator==(const CompactionBoundaryRecord&) const = default;
};

struct LabelRecord {
  static constexpr std::string_view kKind = "label";
  std::string target_id{};
  std::optional<std::string> label{};
  bool operator==(const LabelRecord&) const = default;
};

struct SessionInfoRecord {
  static constexpr std::string_view kKind = "session_info";
  std::optional<std::string> name{};
  bool operator==(const SessionInfoRecord&) const = default;
};

struct CodemodeStoreRecord {
  static constexpr std::string_view kKind = "codemode_store";
  // Delta of Script Store keys written (`value.has_value()`, raw JSON text)
  // or deleted via `store(key, undefined)` (`!value.has_value()`).
  std::map<std::string, std::optional<std::string>> writes{};
  bool operator==(const CodemodeStoreRecord&) const = default;
};

struct ContextHandoffMessage {
  std::string role{};
  std::string text{};
  bool operator==(const ContextHandoffMessage&) const = default;
};

// Atomic cross-session or cross-runtime Context Handoff injected by an
// External Host (ADR-0007). Expanded by ContextCompiler into ordered
// user/assistant messages after frozen Session Genesis without polluting the
// operator's first UserPromptRecord.
struct ContextHandoffRecord {
  static constexpr std::string_view kKind = "context_handoff";
  std::optional<std::string> handoff_id{};
  std::string context{};
  std::vector<ContextHandoffMessage> messages{};
  std::int64_t timestamp_ms{0};
  bool operator==(const ContextHandoffRecord&) const = default;
};

using ConversationRecord =
    std::variant<SessionGenesisRecord, RuntimeContextDeltaRecord,
                 UserPromptRecord, AssistantTurnRecord, ToolExecutionRecord,
                 UserBashRecord, CustomMessageRecord, ModelChangeRecord,
                 ThinkingLevelChangeRecord, UsageRecord, BranchSummaryRecord,
                 BranchHeadRecord, CompactionBoundaryRecord, LabelRecord,
                 SessionInfoRecord, CodemodeStoreRecord, ContextHandoffRecord>;

namespace variant_detail {

template <typename Variant, std::size_t... Is>
consteval auto MakeVariantKinds(std::index_sequence<Is...>) {
  return std::array<std::string_view, sizeof...(Is)>{
      std::variant_alternative_t<Is, Variant>::kKind...};
}

template <std::size_t N>
consteval bool HasUniqueNonEmptyKinds(
    const std::array<std::string_view, N>& kinds) {
  for (std::size_t i = 0; i < N; ++i) {
    if (kinds[i].empty()) {
      return false;
    }
    for (std::size_t j = i + 1; j < N; ++j) {
      if (kinds[i] == kinds[j]) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace variant_detail

inline constexpr auto kConversationRecordKinds =
    variant_detail::MakeVariantKinds<ConversationRecord>(
        std::make_index_sequence<std::variant_size_v<ConversationRecord>>{});
static_assert(variant_detail::HasUniqueNonEmptyKinds(kConversationRecordKinds),
              "Every ConversationRecord alternative must declare a unique "
              "non-empty kKind");

// Stable discriminator for a Conversation Record variant.
[[nodiscard]] std::string_view ConversationRecordKind(
    const ConversationRecord& record) noexcept;

}  // namespace pike::session
