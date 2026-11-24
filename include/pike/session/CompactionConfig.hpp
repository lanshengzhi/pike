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

struct CompactionConfig {
  using TokenEstimator = std::function<std::size_t(std::string_view)>;

  bool enabled{true};
  std::size_t context_window_tokens{0};
  std::size_t reserve_tokens{16384};
  std::size_t keep_recent_tokens{20000};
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
