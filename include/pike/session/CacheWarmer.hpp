#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace pike::session {

// Policy parameters for cost-aware prompt-cache keepalive warming.
// Disabled by default so existing sessions never emit background requests
// unless explicitly opted in.
struct CacheWarmingConfig {
  bool enabled{false};
  std::chrono::milliseconds cache_ttl{std::chrono::minutes{5}};
  std::chrono::milliseconds lead_time{std::chrono::seconds{30}};
  std::chrono::milliseconds max_idle_age{std::chrono::minutes{15}};
  std::uint32_t max_refreshes_per_idle{3};
  double min_expected_savings_ratio{0.15};
  std::size_t min_prompt_tokens{4096};

  bool operator==(const CacheWarmingConfig&) const = default;
};

enum class CacheWarmingAction : std::uint8_t {
  kWarm = 0,
  kSkip,
  kStop,
};

// Optional per-million-token USD rates for the active model. Non-positive
// rates are treated as unknown and inferred using a 10x read-vs-write ratio.
struct CacheWarmingPricing {
  double cache_read_price_per_m{0.0};
  double cache_write_price_per_m{0.0};
  double uncached_input_price_per_m{0.0};

  bool operator==(const CacheWarmingPricing&) const = default;
};

// Snapshot of the current idle window evaluated by `EvaluateCacheWarming`.
struct CacheWarmingInput {
  std::size_t prompt_tokens{0};
  std::chrono::milliseconds idle_elapsed_ms{0};
  std::uint32_t refreshes_already_sent{0};
  double cache_read_price_per_m{0.0};
  double cache_write_price_per_m{0.0};
  double uncached_input_price_per_m{0.0};

  bool operator==(const CacheWarmingInput&) const = default;
};

// Output of evaluating whether to warm, skip, or stop keeping a prompt cache
// alive at the current idle point.
struct CacheWarmingDecision {
  CacheWarmingAction action{CacheWarmingAction::kStop};
  // Estimated USD cost of sending one cache-warming read refresh.
  double warm_cost{0.0};
  // Avoided incremental USD penalty if the cache expires before the next turn:
  // `(effective_miss_price_per_m - effective_cache_read_price_per_m) *
  //  prompt_tokens / 1e6`.
  double miss_cost{0.0};
  // Smooth exponentially decaying estimate in [0.0, 1.0] that the session will
  // continue on a subsequent turn.
  double continuation_probability{0.0};
  // `miss_cost * continuation_probability - warm_cost`.
  double expected_net_savings{0.0};
  std::string_view reason{};

  bool operator==(const CacheWarmingDecision&) const = default;
};

// Pure cost-benefit evaluator for prompt-cache warming.
//
// Returns `kStop` when disabled, `prompt_tokens < min_prompt_tokens`,
// `idle_elapsed_ms >= max_idle_age` (or `max_idle_age <= 0`), or
// `refreshes_already_sent >= max_refreshes_per_idle`.
// Otherwise computes an exponentially decaying continuation probability over
// `idle_elapsed_ms / max_idle_age` and returns `kWarm` when
// `expected_net_savings > warm_cost * min_expected_savings_ratio` (and `kSkip`
// otherwise).
[[nodiscard]] CacheWarmingDecision EvaluateCacheWarming(
    const CacheWarmingInput& input,
    const CacheWarmingConfig& config = {}) noexcept;

// Telemetry counters for one `CacheWarmerController` instance.
struct CacheWarmerStats {
  std::uint64_t refreshes_completed{0};
  std::uint64_t refreshes_skipped{0};
  std::uint64_t stops{0};

  bool operator==(const CacheWarmerStats&) const = default;
};

// Pure state machine tracking prompt-cache warming schedules and idle-window
// telemetry using monotonic `std::chrono::steady_clock` timestamps. Performs no
// thread creation or network I/O.
class CacheWarmerController {
 public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;

  enum class State : std::uint8_t {
    kInactive = 0,
    kScheduled,
    kRefreshing,
  };

  explicit CacheWarmerController(CacheWarmingConfig config = {},
                                 CacheWarmingPricing pricing = {}) noexcept;

  // Starts or resets an idle warming window after a real user-driven turn
  // finishes with `prompt_tokens`. Schedules a warm check at
  // `now + max(0ms, cache_ttl - lead_time)` when eligible.
  void RecordRealTurnCompleted(
      TimePoint now, std::size_t prompt_tokens,
      std::optional<CacheWarmingPricing> pricing = std::nullopt) noexcept;

  // Immediately cancels any scheduled or in-flight refresh when new user
  // activity begins.
  void CancelOnUserActivity() noexcept;

  // Next scheduled warm evaluation timestamp while in `kScheduled`, or
  // `std::nullopt` when inactive or actively refreshing.
  [[nodiscard]] std::optional<TimePoint> NextWarmAt() const noexcept;

  // Evaluates whether a scheduled refresh should fire at `now`.
  // Transitions `kScheduled` -> `kRefreshing` on `kWarm`, stays `kScheduled`
  // (advancing `NextWarmAt()`) on `kSkip`, and transitions to `kInactive` on
  // `kStop`.
  [[nodiscard]] CacheWarmingDecision PollDecision(TimePoint now) noexcept;

  // Finalizes an in-flight refresh started by `PollDecision()` returning
  // `kWarm`. Ignored if the controller was cancelled or restarted while
  // refreshing.
  void CompleteRefresh(TimePoint now, bool succeeded = true) noexcept;

  [[nodiscard]] State state() const noexcept { return state_; }
  [[nodiscard]] const CacheWarmerStats& stats() const noexcept {
    return stats_;
  }
  [[nodiscard]] std::uint32_t refreshes_in_idle() const noexcept {
    return refreshes_in_idle_;
  }

 private:
  [[nodiscard]] std::chrono::milliseconds RefreshInterval() const noexcept;
  void ScheduleNextFrom(TimePoint anchor) noexcept;

  CacheWarmingConfig config_{};
  CacheWarmingPricing pricing_{};
  State state_{State::kInactive};
  std::optional<TimePoint> last_real_turn_at_{};
  std::optional<TimePoint> next_warm_at_{};
  std::size_t prompt_tokens_{0};
  std::uint32_t refreshes_in_idle_{0};
  CacheWarmerStats stats_{};
};

}  // namespace pike::session
