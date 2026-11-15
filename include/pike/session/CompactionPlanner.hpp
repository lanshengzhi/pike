#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

class ProviderAdapter;
struct InferenceRequest;

}  // namespace pike::ai

namespace pike::session {

// One model-visible Conversation Record plus its stable journal identity.
// `record_id` is empty for detached in-memory contexts that were never
// persisted; the planner then falls back to the durable kept-record count.
struct CompactionEntry {
  std::string_view record_id{};
  const ConversationRecord* record{nullptr};
};

// The stateless result of planning one context compaction.
//
// `compacted_record_count` is the number of visible records whose model
// context is replaced by the summary. `kept_record_count` records directly
// before the boundary stay model-visible verbatim, and
// `first_kept_record_id` is their stable journal identity (when known) so a
// resumed or repeated compaction starts from the same place.
struct CompactionPlan {
  std::size_t compacted_record_count{0};
  std::size_t kept_record_count{0};
  std::string first_kept_record_id{};
  // Bounded, newest-first transcript digest handed to the summarizer.
  std::string transcript_digest{};
  // Deterministic replacement used when a summarizer returns an empty string.
  std::string fallback_summary{};
  // Previous compaction summary this plan updates, empty on first compaction.
  std::string previous_summary{};
  // Manual `/compact [instructions]` focus; empty for automatic compaction.
  std::string custom_instructions{};
  // Generation cap for the summarizer (derived from the planner's bounded
  // summary size).
  std::size_t max_summary_tokens{2048};
  // True when the cut point lands inside one user-message span (an oversized
  // turn): the digest then also carries the early part of that turn.
  bool is_split_turn{false};

  // True when there is at least one record to replace. A false plan means the
  // visible context already fits the keep budget and nothing must be dropped.
  [[nodiscard]] bool has_candidates() const noexcept {
    return compacted_record_count > 0;
  }

  bool operator==(const CompactionPlan&) const = default;
};

// Controls one planning pass. The default matches manual and proactive
// compaction; overflow recovery forces progress even when the heuristic says
// every visible record is recent.
struct CompactionPlanOptions {
  bool force{false};
};

// Deterministic default token estimate: one token per four UTF-8 bytes,
// rounded up (pi's conservative chars/4 heuristic).
[[nodiscard]] std::size_t DefaultTokenEstimate(std::string_view text) noexcept;

// Stateless compaction policy (see GLOSSARY.md "Recovery Policy" and
// "Context Compiler"). It does not mutate history or call a model: it selects
// the old prefix to replace, retains recent records, renders the prefix into a
// bounded digest, and exposes the proactive context-window threshold.
class CompactionPlanner {
 public:
  // Injectable token estimator; empty uses DefaultTokenEstimate.
  using TokenEstimator = std::function<std::size_t(std::string_view)>;

  struct Config {
    // Automatic compaction (threshold and ContextLengthExceeded recovery).
    // Manual `/compact` is unaffected.
    bool enabled{true};
    // 0 means "unknown": proactive compaction stays disabled and only the
    // reactive ContextLengthExceeded recovery runs (safe with any provider).
    std::size_t context_window_tokens{0};
    std::size_t reserve_tokens{16384};
    // Estimated tokens of the recent suffix kept verbatim.
    std::size_t keep_recent_tokens{20000};
    // Proactive compactions one Prompt Run may commit before it relies on
    // reactive recovery alone.
    std::uint32_t max_proactive_compactions{2};

    // Per-record cap inside the digest.
    std::size_t max_record_bytes{4096};
    // Total digest cap; older records fall out first.
    std::size_t max_digest_bytes{32768};
    // Ceiling applied to the final summary committed as a boundary record.
    std::size_t max_summary_bytes{8192};

    // Model-runtime hook (e.g. a real tokenizer); empty uses the chars/4
    // default.
    TokenEstimator token_estimator{};
  };

  CompactionPlanner() = default;
  explicit CompactionPlanner(Config config);

  [[nodiscard]] Result<CompactionPlan> Plan(
      std::span<const ConversationRecord> records,
      CompactionPlanOptions options = {}) const;

  // Identity-aware overload used by the Session Coordinator and Turn Engine so
  // `first_kept_record_id` survives resume.
  [[nodiscard]] Result<CompactionPlan> Plan(
      std::span<const CompactionEntry> entries,
      CompactionPlanOptions options = {}) const;

  // Conservative chars/4 request estimate: system prompt, tool schemas,
  // message text/thinking/tool calls, and tool results.
  [[nodiscard]] std::size_t EstimateRequestTokens(
      const pike::ai::InferenceRequest& request) const;

  [[nodiscard]] std::size_t EstimateTextTokens(
      std::string_view text) const;

  [[nodiscard]] std::size_t EstimateRecordTokens(
      const ConversationRecord& record) const;

  // True only when a context window is known, compaction is enabled, and the
  // window leaves a positive reserve. Unknown windows never trigger.
  [[nodiscard]] bool ProactiveEnabled() const noexcept;

  // Number of estimated tokens at which proactive compaction starts; 0 when
  // proactive compaction is disabled.
  [[nodiscard]] std::size_t ContextTokenLimit() const noexcept;

  [[nodiscard]] bool ShouldCompact(std::size_t estimated_tokens) const noexcept;

  [[nodiscard]] const Config& config() const noexcept { return config_; }

 private:
  Config config_{};
};

// Produces the replacement context summary for one plan. Returning an empty
// string lets the Turn Engine use CompactionPlan::fallback_summary.
using CompactionSummarizer =
    std::function<pike::Result<std::string>(const CompactionPlan&)>;

// Default summarizer: sends the bounded plan digest through the same Provider
// Adapter used by the Prompt Run, with no tools and a dedicated structured
// summarization instruction. A previous summary turns the request into an
// update. Structured adapter failures propagate unchanged.
[[nodiscard]] Result<std::string> SummarizeWithProvider(
    pike::ai::ProviderAdapter& adapter, const CompactionPlan& plan,
    std::string_view model);

// Truncates to at most max_bytes without splitting a UTF-8 code point.
[[nodiscard]] std::string TruncateUtf8(std::string_view text,
                                       std::size_t max_bytes);

}  // namespace pike::session
