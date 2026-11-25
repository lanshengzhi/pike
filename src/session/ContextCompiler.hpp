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

// Cache-monotonic stateless Context Compiler (ADR-0002):
// 1. Freezes `request.system` and initial `request.tools` from the branch's
//    `SessionGenesisRecord` (falling back to caller inputs before commit).
// 2. Applies `RuntimeContextDeltaRecord::removed_tools` (preserving stable
//    relative order) and appends `added_tools` strictly at the end in
//    chronological order, while emitting non-empty `content` as
//    `<system_reminder>` user messages at their exact chronological position.
// 3. Deterministically masks stale `ToolExecutionRecord` outputs (`> 2048`
//    bytes) outside a step-quantized `keep_recent_tokens` frontier so the
//    historical prefix stays byte-identical across turns within each step.
// 4. Coalesces consecutive `kUser` messages separated by elided aborted/error
//    assistant turns and computes `InferenceRequest::cache` (`CachePlan`).
class ContextCompiler {
 public:
  static constexpr std::size_t kDefaultKeepRecentTokens = 20'000;
  static constexpr std::size_t kDefaultObservationMaskStepTokens =
      pike::session::kDefaultObservationMaskStepTokens;
  static constexpr std::size_t kDefaultStaleToolBytesThreshold = 2048;

  struct Options {
    std::vector<pike::ai::ToolSchema> fallback_tools{};
    std::string session_id{};
    pike::ai::CacheRetention cache_retention{pike::ai::CacheRetention::kShort};
    bool mask_stale_tool_outputs{true};
    std::size_t keep_recent_tokens{kDefaultKeepRecentTokens};
    // 0 auto-derives a step from `keep_recent_tokens` (10,000 when >= 20,000;
    // keep_recent_tokens / 2 when >= 512; 1 below 512).
    std::size_t observation_mask_step_tokens{0};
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
