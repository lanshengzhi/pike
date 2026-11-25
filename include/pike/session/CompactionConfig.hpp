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

// Fixed conservative vision budget per inline image block across context
// compilation and compaction (avoids both ignoring images as 0 tokens and
// overcounting multi-megabyte base64 payloads by raw byte length).
inline constexpr std::size_t kEstimatedTokensPerImage = 1'200;

// Default quantization step for observation masking so the masked historical
// prefix advances in discrete jumps rather than invalidating the KV cache on
// every turn.
inline constexpr std::size_t kDefaultObservationMaskStepTokens = 10'000;

struct CompactionConfig {
  using TokenEstimator = std::function<std::size_t(std::string_view)>;

  bool enabled{true};
  std::size_t context_window_tokens{0};
  std::size_t reserve_tokens{16384};
  std::size_t keep_recent_tokens{20000};
  // 0 auto-derives the step from `keep_recent_tokens` (10,000 when
  // keep_recent_tokens >= 20,000; keep_recent_tokens / 2 when >= 512; 1 below
  // 512).
  std::size_t observation_mask_step_tokens{0};
  std::uint32_t max_proactive_compactions{2};

  std::size_t max_record_bytes{4096};
  std::size_t max_digest_bytes{32768};
  std::size_t max_summary_bytes{8192};

  TokenEstimator token_estimator{};
};

struct CompactionPlan {
  std::size_t compacted_record_count{0};
  std::size_t kept_record_count{0};
  std::string first_kept_record_id{};
  std::int64_t tokens_before{0};
  std::string transcript_digest{};
  std::string fallback_summary{};
  std::string previous_summary{};
  std::string custom_instructions{};
  std::size_t max_summary_tokens{2048};
  bool is_split_turn{false};

  bool operator==(const CompactionPlan&) const = default;
};

using CompactionSummarizer =
    std::function<pike::Result<std::string>(const CompactionPlan&)>;

}  // namespace pike::session
