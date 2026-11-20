#pragma once

#include "pike/support/Result.hpp"

#include <chrono>
#include <cstdint>
#include <functional>

namespace pike::session {

// Structured decision rule in a Prompt Run that maps typed inference failures
// to backoff retries, automatic context compaction, or terminal errors (see
// GLOSSARY.md "Recovery Policy"). Decisions inspect only ErrorCode and the
// structured Error fields; the human-readable message is diagnostics only.
//
// Budget semantics:
//  - max_retries is the number of retries after the first attempt for one
//    model request. Exhausting it returns the last structured error unchanged
//    (terminal).
//  - max_compactions is the number of compaction boundaries one Prompt Run may
//    commit. Exhausting it makes a further context overflow terminal.
//  - retry_after_ms wins over exponential backoff when the provider supplied
//    it; otherwise delay = base * 2^(attempt-1), capped by max_retry_delay.
//  - Failure after partial output was emitted is terminal: replaying a stream
//    that may already have produced text or tool-call fragments would repeat
//    observable side effects.
class RecoveryPolicy {
 public:
  enum class Action : std::uint8_t {
    kFail = 0,
    kRetry,
    kCompact,
  };

  struct Config {
    std::uint32_t max_retries{4};
    std::uint32_t max_compactions{2};
    std::chrono::milliseconds base_retry_delay{250};
    std::chrono::milliseconds max_retry_delay{8000};
    // How often the retry countdown is projected into the Read Model while the
    // reactor waits for the backoff timer.
    std::chrono::milliseconds countdown_tick{100};
  };

  // Recovery progress for one Prompt Run. The Turn Engine owns this state and
  // resets retries_used for each new model request.
  struct State {
    std::uint32_t retries_used{0};
    std::uint32_t compactions_used{0};
  };

  struct Decision {
    Action action{Action::kFail};
    std::chrono::milliseconds delay{};
    // 1-based retry attempt and the configured budget, valid when retrying.
    std::uint32_t attempt{0};
    std::uint32_t retry_budget{0};
  };

  RecoveryPolicy() = default;
  explicit RecoveryPolicy(Config config);

  [[nodiscard]] Decision Decide(const pike::Error& error,
                                const State& state) const;

  [[nodiscard]] static bool IsTransient(pike::ErrorCode code) noexcept;
  [[nodiscard]] static bool IsContextOverflow(pike::ErrorCode code) noexcept;

  [[nodiscard]] const Config& config() const noexcept { return config_; }

 private:
  [[nodiscard]] std::chrono::milliseconds DelayFor(const pike::Error& error,
                                                   std::uint32_t attempt) const;

  Config config_{};
};

// Structured recovery progress published by the Turn Engine while a Prompt
// Run is executing. The Session Coordinator projects these into Read Model
// Patches so observers see the retry countdown/attempt and compaction phase.
struct RecoveryEvent {
  enum class Kind : std::uint8_t {
    kRetryScheduled = 0,
    kRetryCountdown,
    kRetryStarted,
    kCompactionStarted,
  };

  Kind kind{Kind::kRetryScheduled};
  pike::ErrorCode error_code{pike::ErrorCode::kUnknown};
  std::uint32_t attempt{0};
  std::uint32_t retry_budget{0};
  std::uint64_t delay_ms{0};
  std::uint64_t remaining_ms{0};
  std::uint32_t compactions_used{0};
};

using RecoveryObserver = std::function<void(const RecoveryEvent&)>;

}  // namespace pike::session
