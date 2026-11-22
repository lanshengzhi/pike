#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <functional>
#include <optional>
#include <string_view>

namespace pike::ai {

class ProviderAdapter;
struct InferenceRequest;

}  // namespace pike::ai

namespace pike::session {

class ConversationHistory;

// Per-invocation parameters for one context compaction pass.
struct CompactionRequest {
  std::string_view model{};
  // Manual `/compact [instructions]` focus; empty for automatic compaction.
  std::string_view custom_instructions{};
  // Overflow recovery forces progress even when the active window fits the
  // keep-recent budget.
  bool force{false};
  // Optional summarizer override; empty summarizes through the ProviderAdapter.
  CompactionSummarizer summarizer{};
};

// Handle for one asynchronous compaction pass.
struct CompactionOp {
  pike::OpId op{0};
  std::move_only_function<void()> cancel{};
};

// Deep context compaction module (GLOSSARY.md "Context Compaction").
// Owns proactive threshold evaluation, request token estimation, and the full
// compaction pipeline: active-window resolution, cut-point selection, bounded
// digest building, provider/custom summarization, deterministic fallback,
// UTF-8-safe truncation, and CompactionBoundaryRecord construction.
class ContextCompaction {
 public:
  using CompactionCallback = std::move_only_function<void(
      Result<std::optional<CompactionBoundaryRecord>>)>;

  ContextCompaction() = default;
  explicit ContextCompaction(CompactionConfig config);

  // Plans and summarizes one compaction boundary against the active branch of
  // `history` asynchronously on the EventLoop without pumping RunUntil
  // (ADR-0012). Delivers std::nullopt when the active window already fits the
  // keep-recent budget (or has no new visible content since the latest
  // boundary), kInvalidArgument on an empty active lineage, and propagates
  // structured adapter or summarizer errors unchanged.
  [[nodiscard]] CompactionOp StartCompact(
      const ConversationHistory& history, pike::ai::ProviderAdapter& adapter,
      CompactionCallback on_complete,
      const CompactionRequest& request = {}) const;

  // Conservative request token estimate: system prompt, tool schemas, message
  // text/thinking/tool calls, and tool results.
  [[nodiscard]] std::size_t EstimateRequestTokens(
      const pike::ai::InferenceRequest& request) const;

  // True only when a context window is known, compaction is enabled, and the
  // window leaves a positive reserve. Unknown windows never trigger.
  [[nodiscard]] bool ProactiveEnabled() const noexcept;

  // Estimated token count above which proactive compaction triggers; 0 when
  // proactive compaction is disabled.
  [[nodiscard]] std::size_t ContextTokenLimit() const noexcept;

  [[nodiscard]] bool ShouldCompact(std::size_t estimated_tokens) const noexcept;
  [[nodiscard]] bool ShouldCompact(
      const pike::ai::InferenceRequest& request) const;

  [[nodiscard]] const CompactionConfig& config() const noexcept {
    return config_;
  }

 private:
  CompactionConfig config_{};
};

}  // namespace pike::session
