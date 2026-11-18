#include "pike/session/RecoveryPolicy.hpp"

#include <algorithm>
#include <chrono>

namespace pike::session {

RecoveryPolicy::RecoveryPolicy(Config config) : config_(config) {
  constexpr auto kZero = std::chrono::milliseconds{0};
  constexpr auto kOne = std::chrono::milliseconds{1};
  if (config_.base_retry_delay < kZero) {
    config_.base_retry_delay = kZero;
  }
  if (config_.max_retry_delay < config_.base_retry_delay) {
    config_.max_retry_delay = config_.base_retry_delay;
  }
  if (config_.countdown_tick < kOne) {
    config_.countdown_tick = kOne;
  }
}

bool RecoveryPolicy::IsTransient(pike::ErrorCode code) noexcept {
  switch (code) {
    case pike::ErrorCode::kRateLimited:
    case pike::ErrorCode::kNetworkError:
    case pike::ErrorCode::kTimeout:
    case pike::ErrorCode::kUpstreamServerError:
      return true;
    // The reserved cancellation code is terminal by contract, stated
    // explicitly instead of falling through the default: an interrupt ends
    // the run aborted and is never retried or compacted away (ADR-0007).
    case pike::ErrorCode::kCancelled:
      return false;
    default:
      return false;
  }
}

bool RecoveryPolicy::IsContextOverflow(pike::ErrorCode code) noexcept {
  return code == pike::ErrorCode::kContextLengthExceeded;
}

RecoveryPolicy::Decision RecoveryPolicy::Decide(const pike::Error& error,
                                                const State& state) const {
  Decision decision;

  // Replay would duplicate provider output or tool-call fragments that were
  // already observed by the caller.
  if (error.partial_output_emitted) {
    return decision;
  }

  if (IsContextOverflow(error.code)) {
    if (state.compactions_used < config_.max_compactions) {
      decision.action = Action::kCompact;
    }
    return decision;
  }

  if (IsTransient(error.code) &&
      state.retries_used < config_.max_retries) {
    decision.action = Action::kRetry;
    decision.attempt = state.retries_used + 1;
    decision.retry_budget = config_.max_retries;
    decision.delay = DelayFor(error, decision.attempt);
  }
  return decision;
}

std::chrono::milliseconds RecoveryPolicy::DelayFor(
    const pike::Error& error, std::uint32_t attempt) const {
  if (error.retry_after_ms > 0) {
    constexpr auto kMaxMs = std::chrono::milliseconds::max().count();
    const auto capped = std::min<std::uint64_t>(
        error.retry_after_ms, static_cast<std::uint64_t>(kMaxMs));
    return std::chrono::milliseconds{static_cast<std::int64_t>(capped)};
  }

  std::chrono::milliseconds delay = config_.base_retry_delay;
  if (delay <= std::chrono::milliseconds{0}) {
    return delay;
  }
  for (std::uint32_t i = 1;
       i < attempt && delay < config_.max_retry_delay; ++i) {
    delay *= 2;
    if (delay > config_.max_retry_delay) {
      delay = config_.max_retry_delay;
    }
  }
  return delay;
}

}  // namespace pike::session
