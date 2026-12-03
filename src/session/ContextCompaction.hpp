#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/CompactionConfig.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pike::ai {

class ProviderAdapter;

}  // namespace pike::ai

namespace pike::session {

class ConversationHistory;

// Per-invocation parameters for one context compaction pass.
struct CompactionRequest {
  std::string model{};
  std::string system_prompt{};
  std::vector<pike::ai::ToolSchema> fallback_tools{};
  // Manual `/compact [instructions]` focus; empty for automatic compaction.
  std::string custom_instructions{};
  // Overflow recovery forces progress even when the active window fits the
  // keep-recent budget.
  bool force{false};
  // Optional summarizer override; empty summarizes through the ProviderAdapter.
  CompactionSummarizer summarizer{};
};

// Per-invocation parameters for summarizing an abandoned branch during
// `SwitchBranch`.
struct BranchSummaryRequest {
  std::string model{};
  std::string old_leaf_id{};
  std::string target_id{};
  std::string custom_instructions{};
  std::size_t reserve_tokens{16384};
  // Optional summarizer override; empty summarizes through the ProviderAdapter.
  CompactionSummarizer summarizer{};
};

struct BranchSummaryResult {
  std::string summary{};
  std::optional<pike::ai::TokenUsage> usage{};
};

// Deep context compaction and branch summarization module (GLOSSARY.md
// "Context Compaction"). Owns proactive threshold evaluation, request token
// estimation, active-window resolution, cut-point selection, bounded digest
// building, coroutine-native provider/custom summarization, deterministic
// fallback, UTF-8-safe truncation, and boundary/branch summary construction.
class ContextCompaction {
 public:
  ContextCompaction() = default;
  explicit ContextCompaction(CompactionConfig config);

  // Plans and summarizes one compaction boundary against the active branch of
  // `history` asynchronously via `co_await adapter.Stream(...)` (ADR-0001).
  // Returns std::nullopt when the active window already fits the keep-recent
  // budget (or has no new visible content since the latest boundary),
  // kInvalidArgument on an empty active lineage, and propagates structured
  // adapter, cancellation, or summarizer errors unchanged.
  [[nodiscard]] pike::Task<Result<std::optional<CompactionBoundaryRecord>>>
  Compact(const ConversationHistory& history,
          pike::ai::ProviderAdapter& adapter, CompactionRequest request = {},
          pike::CancelToken token = {}) const;

  // Summarizes records on the abandoned branch between `request.old_leaf_id`
  // and its lowest common ancestor with `request.target_id`. Returns
  // std::nullopt when there are no visible abandoned records to summarize.
  [[nodiscard]] pike::Task<Result<std::optional<BranchSummaryResult>>>
  SummarizeBranch(const ConversationHistory& history,
                  pike::ai::ProviderAdapter& adapter,
                  BranchSummaryRequest request = {},
                  pike::CancelToken token = {}) const;

  // Conservative request token estimate: system prompt, tool schemas, message
  // text/thinking/tool calls, and tool results.
  [[nodiscard]] std::size_t EstimateRequestTokens(
      const pike::ai::InferenceRequest& request) const;

  // Anchors context token estimation on the latest post-compaction valid
  // assistant turn's provider-measured `TokenUsage` plus byte/estimator counts
  // for trailing visible records (including `trailing_records`). Falls back to
  // `EstimateRequestTokens(fallback_request)` when no post-compaction measured
  // usage is available.
  [[nodiscard]] std::size_t EstimateContextTokens(
      const ConversationHistory& history,
      std::span<const ConversationRecord> trailing_records,
      const pike::ai::InferenceRequest& fallback_request) const;

  // True only when a context window is known, compaction is enabled, and the
  // window leaves a positive reserve. Unknown windows never trigger.
  [[nodiscard]] bool ProactiveEnabled() const noexcept;

  // Estimated token count above which proactive compaction triggers; 0 when
  // proactive compaction is disabled.
  [[nodiscard]] std::size_t ContextTokenLimit() const noexcept;

  [[nodiscard]] bool ShouldCompact(std::size_t estimated_tokens) const noexcept;
  [[nodiscard]] bool ShouldCompact(
      const ConversationHistory& history,
      std::span<const ConversationRecord> trailing_records,
      const pike::ai::InferenceRequest& fallback_request) const;

  [[nodiscard]] const CompactionConfig& config() const noexcept {
    return config_;
  }

 private:
  CompactionConfig config_{};
};

}  // namespace pike::session
