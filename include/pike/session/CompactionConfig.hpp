#pragma once

#include "pike/config/Settings.hpp"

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
  std::size_t reserve_tokens{16384};
  std::size_t keep_recent_tokens{20000};
  std::map<std::string, pike::config::CompactionModelOverride>
      model_overrides{};
  std::uint32_t max_proactive_compactions{2};

  std::size_t max_record_bytes{4096};
  std::size_t max_digest_bytes{32768};
  std::size_t max_summary_bytes{8192};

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
