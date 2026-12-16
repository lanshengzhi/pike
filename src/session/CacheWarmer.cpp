#include "pike/session/CacheWarmer.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace pike::session {
namespace {

constexpr double kDefaultCacheReadPricePerM = 0.30;
constexpr double kDefaultReadToWriteRatio = 10.0;
constexpr double kContinuationDecayRate = 3.0;
constexpr double kTokensPerMillion = 1'000'000.0;

[[nodiscard]] bool IsPositiveFinite(double value) noexcept {
  return std::isfinite(value) && value > 0.0;
}

struct EffectiveRates {
  double read_per_m{kDefaultCacheReadPricePerM};
  double miss_per_m{kDefaultCacheReadPricePerM * kDefaultReadToWriteRatio};
};

[[nodiscard]] EffectiveRates ResolveEffectiveRates(
    const CacheWarmingInput& input) noexcept {
  const bool has_read = IsPositiveFinite(input.cache_read_price_per_m);
  const bool has_write = IsPositiveFinite(input.cache_write_price_per_m);
  const bool has_uncached = IsPositiveFinite(input.uncached_input_price_per_m);

  EffectiveRates rates;
  if (has_read && (has_write || has_uncached)) {
    rates.read_per_m = input.cache_read_price_per_m;
    rates.miss_per_m = has_write ? input.cache_write_price_per_m
                                 : input.uncached_input_price_per_m;
  } else if (has_read) {
    rates.read_per_m = input.cache_read_price_per_m;
    rates.miss_per_m = rates.read_per_m * kDefaultReadToWriteRatio;
  } else if (has_write || has_uncached) {
    rates.miss_per_m = has_write ? input.cache_write_price_per_m
                                 : input.uncached_input_price_per_m;
    rates.read_per_m = rates.miss_per_m / kDefaultReadToWriteRatio;
  }
  return rates;
}

}  // namespace

CacheWarmingDecision EvaluateCacheWarming(
    const CacheWarmingInput& input, const CacheWarmingConfig& config) noexcept {
  const EffectiveRates rates = ResolveEffectiveRates(input);
  const double tokens_m =
      static_cast<double>(input.prompt_tokens) / kTokensPerMillion;

  CacheWarmingDecision decision;
  decision.warm_cost = tokens_m * rates.read_per_m;
  decision.miss_cost =
      tokens_m * std::max(0.0, rates.miss_per_m - rates.read_per_m);

  if (config.max_idle_age > std::chrono::milliseconds{0}) {
    const double elapsed_ms = static_cast<double>(
        std::max(std::chrono::milliseconds{0}, input.idle_elapsed_ms).count());
    const double max_ms = static_cast<double>(config.max_idle_age.count());
    const double ratio = std::clamp(elapsed_ms / max_ms, 0.0, 1.0);
    decision.continuation_probability =
        std::exp(-kContinuationDecayRate * ratio);
  }

  decision.expected_net_savings =
      decision.miss_cost * decision.continuation_probability -
      decision.warm_cost;

  if (!config.enabled) {
    decision.action = CacheWarmingAction::kStop;
    decision.reason = "disabled";
    return decision;
  }
  if (input.prompt_tokens < config.min_prompt_tokens) {
    decision.action = CacheWarmingAction::kStop;
    decision.reason = "prompt_below_min_tokens";
    return decision;
  }
  if (config.max_idle_age <= std::chrono::milliseconds{0} ||
      input.idle_elapsed_ms >= config.max_idle_age) {
    decision.action = CacheWarmingAction::kStop;
    decision.reason = "idle_age_exceeded";
    return decision;
  }
  if (input.refreshes_already_sent >= config.max_refreshes_per_idle) {
    decision.action = CacheWarmingAction::kStop;
    decision.reason = "max_refreshes_reached";
    return decision;
  }

  const double min_ratio =
      std::isfinite(config.min_expected_savings_ratio)
          ? std::max(0.0, config.min_expected_savings_ratio)
          : 0.0;
  if (decision.expected_net_savings > decision.warm_cost * min_ratio) {
    decision.action = CacheWarmingAction::kWarm;
    decision.reason = "positive_net_savings";
  } else {
    decision.action = CacheWarmingAction::kSkip;
    decision.reason = "insufficient_expected_savings";
  }
  return decision;
}

CacheWarmerController::CacheWarmerController(
    CacheWarmingConfig config, CacheWarmingPricing pricing) noexcept
    : config_(std::move(config)), pricing_(pricing) {}

void CacheWarmerController::RecordRealTurnCompleted(
    TimePoint now, std::size_t prompt_tokens,
    std::optional<CacheWarmingPricing> pricing) noexcept {
  if (pricing.has_value()) {
    pricing_ = *pricing;
  }
  last_real_turn_at_ = now;
  prompt_tokens_ = prompt_tokens;
  refreshes_in_idle_ = 0;
  next_warm_at_.reset();

  if (!config_.enabled || prompt_tokens_ < config_.min_prompt_tokens ||
      config_.max_refreshes_per_idle == 0 ||
      config_.max_idle_age <= std::chrono::milliseconds{0} ||
      config_.cache_ttl <= std::chrono::milliseconds{0}) {
    state_ = State::kInactive;
    return;
  }

  ScheduleNextFrom(now);
}

void CacheWarmerController::CancelOnUserActivity() noexcept {
  state_ = State::kInactive;
  next_warm_at_.reset();
}

std::optional<CacheWarmerController::TimePoint>
CacheWarmerController::NextWarmAt() const noexcept {
  if (state_ != State::kScheduled) {
    return std::nullopt;
  }
  return next_warm_at_;
}

CacheWarmingDecision CacheWarmerController::PollDecision(
    TimePoint now) noexcept {
  if (state_ == State::kInactive || !last_real_turn_at_.has_value()) {
    return CacheWarmingDecision{
        .action = CacheWarmingAction::kStop,
        .reason = config_.enabled ? "inactive" : "disabled",
    };
  }
  if (state_ == State::kRefreshing) {
    return CacheWarmingDecision{
        .action = CacheWarmingAction::kSkip,
        .reason = "refresh_in_progress",
    };
  }
  if (next_warm_at_.has_value() && now < *next_warm_at_) {
    return CacheWarmingDecision{
        .action = CacheWarmingAction::kSkip,
        .reason = "before_scheduled_time",
    };
  }

  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      now - *last_real_turn_at_);
  const CacheWarmingInput input{
      .prompt_tokens = prompt_tokens_,
      .idle_elapsed_ms = elapsed,
      .refreshes_already_sent = refreshes_in_idle_,
      .cache_read_price_per_m = pricing_.cache_read_price_per_m,
      .cache_write_price_per_m = pricing_.cache_write_price_per_m,
      .uncached_input_price_per_m = pricing_.uncached_input_price_per_m,
  };
  const CacheWarmingDecision decision = EvaluateCacheWarming(input, config_);

  switch (decision.action) {
    case CacheWarmingAction::kWarm:
      state_ = State::kRefreshing;
      next_warm_at_.reset();
      break;
    case CacheWarmingAction::kSkip:
      ++stats_.refreshes_skipped;
      ScheduleNextFrom(now);
      break;
    case CacheWarmingAction::kStop:
      ++stats_.stops;
      state_ = State::kInactive;
      next_warm_at_.reset();
      break;
  }
  return decision;
}

void CacheWarmerController::CompleteRefresh(TimePoint now,
                                            bool succeeded) noexcept {
  if (state_ != State::kRefreshing) {
    return;
  }
  if (!succeeded) {
    ++stats_.stops;
    state_ = State::kInactive;
    next_warm_at_.reset();
    return;
  }

  ++stats_.refreshes_completed;
  ++refreshes_in_idle_;

  const bool hit_refresh_cap =
      refreshes_in_idle_ >= config_.max_refreshes_per_idle;
  const bool hit_idle_cap =
      !last_real_turn_at_.has_value() ||
      config_.max_idle_age <= std::chrono::milliseconds{0} ||
      std::chrono::duration_cast<std::chrono::milliseconds>(
          now - *last_real_turn_at_) >= config_.max_idle_age;

  if (hit_refresh_cap || hit_idle_cap) {
    ++stats_.stops;
    state_ = State::kInactive;
    next_warm_at_.reset();
    return;
  }

  ScheduleNextFrom(now);
}

std::chrono::milliseconds CacheWarmerController::RefreshInterval()
    const noexcept {
  const auto clamped_lead =
      std::max(std::chrono::milliseconds{0}, config_.lead_time);
  if (config_.cache_ttl <= clamped_lead) {
    return std::chrono::milliseconds{0};
  }
  return config_.cache_ttl - clamped_lead;
}

void CacheWarmerController::ScheduleNextFrom(TimePoint anchor) noexcept {
  state_ = State::kScheduled;
  next_warm_at_ = anchor + RefreshInterval();
}

}  // namespace pike::session
