#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/session/ConversationRecord.hpp"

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
// 3. Keeps the active post-compaction window strictly append-only (never
//    mutating historical tool results mid-trajectory) so KV-cache prefixes stay
//    unbroken across turns.
// 4. Coalesces consecutive `kUser` messages separated by elided aborted/error
//    assistant turns and computes `InferenceRequest::cache` (`CachePlan`) with
//    a single trailing message breakpoint (`[last_idx]`).
class ContextCompiler {
 public:
  struct Options {
    std::vector<pike::ai::ToolSchema> fallback_tools{};
    std::string session_id{};
    pike::ai::CacheRetention cache_retention{pike::ai::CacheRetention::kShort};
    pike::ai::PromptCacheScope cache_scope{pike::ai::PromptCacheScope::kPrefix};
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
};

}  // namespace pike::session
