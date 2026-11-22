#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace pike::session {

// Configuration for automatic and manual context compaction (see GLOSSARY.md
// "Context Compaction").
struct CompactionConfig {
  // Injectable token estimator; empty uses the conservative chars/4 default.
  using TokenEstimator = std::function<std::size_t(std::string_view)>;

  // Automatic compaction (threshold and ContextLengthExceeded recovery).
  // Manual `/compact` is unaffected.
  bool enabled{true};
  // 0 means "unknown": proactive compaction stays disabled and only reactive
  // ContextLengthExceeded recovery runs (safe with any provider).
  std::size_t context_window_tokens{0};
  std::size_t reserve_tokens{16384};
  // Estimated tokens of the recent suffix kept verbatim.
  std::size_t keep_recent_tokens{20000};
  // Proactive compactions one Prompt Run may commit before relying on reactive
  // recovery alone.
  std::uint32_t max_proactive_compactions{2};

  // Per-record cap inside the digest handed to the summarizer.
  std::size_t max_record_bytes{4096};
  // Total digest cap; older records fall out first.
  std::size_t max_digest_bytes{32768};
  // Ceiling applied to the final summary committed as a boundary record.
  std::size_t max_summary_bytes{8192};

  // Model-runtime hook (e.g. a real tokenizer); empty uses chars/4.
  TokenEstimator token_estimator{};
};

// Read-only description of one planned compaction passed to a custom
// CompactionSummarizer hook.
struct CompactionPlan {
  std::size_t compacted_record_count{0};
  std::size_t kept_record_count{0};
  std::string first_kept_record_id{};
  std::int64_t tokens_before{0};
  std::optional<SystemMessageRecord> system_message{};
  // Bounded, newest-first transcript digest handed to the summarizer.
  std::string transcript_digest{};
  // Deterministic replacement used when a summarizer returns an empty string.
  std::string fallback_summary{};
  // Previous compaction summary this plan updates, empty on first compaction.
  std::string previous_summary{};
  // Manual `/compact [instructions]` focus; empty for automatic compaction.
  std::string custom_instructions{};
  // Generation cap for the summarizer.
  std::size_t max_summary_tokens{2048};
  // True when the cut point lands inside one user-message span (an oversized
  // turn): the digest then also carries the early part of that turn.
  bool is_split_turn{false};

  bool operator==(const CompactionPlan&) const = default;
};

// Produces the replacement context summary for one plan. Returning an empty
// string lets Context Compaction fall back to CompactionPlan::fallback_summary.
using CompactionSummarizer =
    std::function<pike::Result<std::string>(const CompactionPlan&)>;

}  // namespace pike::session
