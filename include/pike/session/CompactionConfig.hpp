#pragma once

#include "pike/config/Settings.hpp"
#include "pike/session/ObservationMasking.hpp"

#include <cstddef>
#include <cstdint>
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
  bool enabled{true};
  std::size_t context_window_tokens{0};
  std::size_t max_output_tokens{0};
  std::size_t reserve_tokens{16384};
  std::size_t keep_recent_tokens{20000};
  std::map<std::string, pike::config::CompactionModelOverride>
      model_overrides{};
  std::uint32_t max_proactive_compactions{2};

  // Maximum bytes kept per individual tool result in summarization transcripts
  // before truncating with a trailing marker.
  std::size_t max_tool_result_bytes{2000};
  // Optional explicit per-record byte cap (0 = no cap beyond tool results).
  std::size_t max_record_bytes{0};
  // Optional explicit digest byte cap (0 = auto-scale from context_window -
  // reserve_tokens).
  std::size_t max_digest_bytes{0};
  // Optional explicit summary byte cap (0 = uncapped, bounded only by model
  // output capacity).
  std::size_t max_summary_bytes{0};

  // Pre-compaction observation masking policy for stale oversized tool
  // outputs when context pressure approaches the window limit.
  ObservationMaskingConfig observation_masking{};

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
      // Bind locals before checking: clang-tidy-19's
      // bugprone-unchecked-optional-access cannot track optionals through
      // `it->second` map-accessor indirection and false-positives here.
      const std::optional<std::size_t> reserve = it->second.reserve_tokens;
      if (reserve.has_value()) {
        resolved.reserve_tokens = *reserve;
      }
      const std::optional<std::size_t> keep_recent =
          it->second.keep_recent_tokens;
      if (keep_recent.has_value()) {
        resolved.keep_recent_tokens = *keep_recent;
      }
    }
    return resolved;
  }
};

}  // namespace pike::session
