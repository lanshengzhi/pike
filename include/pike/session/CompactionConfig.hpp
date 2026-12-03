#pragma once

#include "pike/config/Settings.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace pike::session {

// Fixed conservative vision budget per inline image block across context
// compaction (avoids both ignoring images as 0 tokens and overcounting
// multi-megabyte base64 payloads by raw byte length).
inline constexpr std::size_t kEstimatedTokensPerImage = 1'200;

struct CompactionConfig {
  using TokenEstimator = std::function<std::size_t(std::string_view)>;

  bool enabled{true};
  std::size_t context_window_tokens{0};
  std::size_t reserve_tokens{16384};
  std::size_t keep_recent_tokens{20000};
  std::map<std::string, pike::config::CompactionModelOverride>
      model_overrides{};
  std::uint32_t max_proactive_compactions{2};

  std::size_t max_record_bytes{4096};
  std::size_t max_digest_bytes{32768};
  std::size_t max_summary_bytes{8192};

  TokenEstimator token_estimator{};

  // Resolves effective per-model token budgets (`provider/modelId` exact key),
  // falling back independently per field to the ordinary settings without
  // mutating the base configuration.
  [[nodiscard]] CompactionConfig ResolvedForModel(
      std::string_view provider, std::string_view model_id) const {
    CompactionConfig resolved = *this;
    if (model_overrides.empty() || model_id.empty()) {
      return resolved;
    }
    const std::string key =
        provider.empty()
            ? std::string{model_id}
            : (std::string{provider} + "/" + std::string{model_id});
    if (const auto it = model_overrides.find(key);
        it != model_overrides.end()) {
      if (it->second.reserve_tokens.has_value()) {
        resolved.reserve_tokens = *it->second.reserve_tokens;
      }
      if (it->second.keep_recent_tokens.has_value()) {
        resolved.keep_recent_tokens = *it->second.keep_recent_tokens;
      }
    }
    return resolved;
  }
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
