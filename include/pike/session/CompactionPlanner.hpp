#pragma once

#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pike::ai {

class ProviderAdapter;

}  // namespace pike::ai

namespace pike::session {

// The stateless result of planning one context compaction: how many records
// the boundary supersedes plus a bounded transcript digest for the summarizer
// and a deterministic fallback summary.
struct CompactionPlan {
  std::size_t compacted_record_count{0};
  std::string transcript_digest{};
  std::string fallback_summary{};
  bool operator==(const CompactionPlan&) const = default;
};

// Stateless compaction policy (see GLOSSARY.md "Recovery Policy" and
// "Context Compiler"). It does not mutate history or call a model: it renders
// the current model-visible records into a bounded digest, newest first, so a
// summarizer can produce a replacement context that is strictly smaller.
class CompactionPlanner {
 public:
  struct Config {
    // Per-record cap inside the digest.
    std::size_t max_record_bytes{4096};
    // Total digest cap; older records fall out first.
    std::size_t max_digest_bytes{32768};
    // Ceiling applied to the final summary committed as a boundary record.
    std::size_t max_summary_bytes{8192};
  };

  CompactionPlanner() = default;
  explicit CompactionPlanner(Config config);

  [[nodiscard]] Result<CompactionPlan> Plan(
      std::span<const ConversationRecord> records) const;

  [[nodiscard]] const Config& config() const noexcept { return config_; }

 private:
  Config config_{};
};

// Produces the replacement context summary for one plan. Returning an empty
// string lets the Turn Engine use CompactionPlan::fallback_summary.
using CompactionSummarizer =
    std::function<pike::Result<std::string>(const CompactionPlan&)>;

// Default summarizer: sends the bounded plan digest through the same Provider
// Adapter used by the Prompt Run, with no tools and a dedicated system
// instruction. Structured adapter failures propagate unchanged.
[[nodiscard]] Result<std::string> SummarizeWithProvider(
    pike::ai::ProviderAdapter& adapter, const CompactionPlan& plan,
    std::string_view model);

// Truncates to at most max_bytes without splitting a UTF-8 code point.
[[nodiscard]] std::string TruncateUtf8(std::string_view text,
                                       std::size_t max_bytes);

}  // namespace pike::session
