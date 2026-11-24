#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/session/CompactionConfig.hpp"
#include "pike/session/ConversationRecord.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::session {

class ConversationHistory;

// Cache-monotonic stateless Context Compiler (ADR-0004, ADR-0014):
// 1. Freezes `request.system` and initial `request.tools` from the branch's
//    `SessionGenesisRecord` (falling back to caller inputs before commit).
// 2. Appends `RuntimeContextDeltaRecord::added_tools` strictly at the end in
//    chronological first-seen order without reordering existing tools, and
//    emits non-empty `RuntimeContextDeltaRecord::content` as
//    `<system_reminder>` user messages at their exact chronological position.
// 3. Deterministically masks stale `ToolExecutionRecord` outputs (`> 2048`
//    bytes) older than `keep_recent_tokens` (`MaskStaleToolOutputs`) while
//    leaving SQLite records untouched.
// 4. Computes `InferenceRequest::cache` (`CachePlan`) with up to 2 message
//    breakpoints anchoring prefix stability across multi-turn coding loops.
class ContextCompiler {
 public:
  static constexpr std::size_t kDefaultKeepRecentTokens = 20'000;
  static constexpr std::size_t kDefaultStaleToolBytesThreshold = 2048;

  struct Options {
    std::vector<pike::ai::ToolSchema> fallback_tools{};
    std::string session_id{};
    pike::ai::CacheRetention cache_retention{pike::ai::CacheRetention::kShort};
    bool mask_stale_tool_outputs{true};
    std::size_t keep_recent_tokens{kDefaultKeepRecentTokens};
    std::size_t stale_tool_bytes_threshold{kDefaultStaleToolBytesThreshold};
    CompactionConfig::TokenEstimator token_estimator{};
  };

  [[nodiscard]] pike::ai::InferenceRequest Compile(
      std::string_view system_prompt,
      std::span<const ConversationRecord> records, std::string_view model,
      const Options& options) const;

  [[nodiscard]] pike::ai::InferenceRequest Compile(
      std::string_view system_prompt,
      std::span<const ConversationRecord> records,
      std::string_view model = {}) const;

  [[nodiscard]] pike::ai::InferenceRequest Compile(
      std::string_view system_prompt, const ConversationHistory& history,
      std::string_view model, const Options& options) const;

  [[nodiscard]] pike::ai::InferenceRequest Compile(
      std::string_view system_prompt, const ConversationHistory& history,
      std::string_view model = {}) const;

  // Deterministic Observation Masking helper exposed for direct testing.
  [[nodiscard]] static std::string FormatMaskedToolSummary(
      const ToolExecutionRecord& rec);
};

}  // namespace pike::session
