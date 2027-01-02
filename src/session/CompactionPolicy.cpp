#include "SessionInternal.hpp"

#include <cstddef>

namespace pike::session {

bool ContextCompaction::ProactiveEnabled() const noexcept {
  return config_.enabled && config_.context_window_tokens > 0 &&
         config_.context_window_tokens > config_.reserve_tokens;
}

std::size_t ContextCompaction::ContextTokenLimit() const noexcept {
  return ProactiveEnabled()
             ? (config_.context_window_tokens - config_.reserve_tokens)
             : 0;
}

bool ContextCompaction::ShouldCompact(
    std::size_t estimated_tokens) const noexcept {
  const std::size_t limit = ContextTokenLimit();
  return limit > 0 && estimated_tokens > limit;
}

bool ContextCompaction::ShouldCompact(
    const ActiveWindow& window,
    const pike::ai::InferenceRequest& fallback_request) const {
  return ProactiveEnabled() &&
         ShouldCompact(EstimateContextTokens(window, fallback_request));
}

}  // namespace pike::session
