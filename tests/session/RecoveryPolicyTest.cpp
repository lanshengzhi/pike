#include <doctest/doctest.h>

#include <pike/session/RecoveryPolicy.hpp>
#include <pike/support/Result.hpp>

#include <chrono>
#include <cstdint>
#include <string>

namespace {

using pike::Error;
using pike::ErrorCode;
using pike::session::RecoveryPolicy;

RecoveryPolicy::Config TestConfig() {
  RecoveryPolicy::Config config;
  config.max_retries = 3;
  config.max_compactions = 2;
  config.base_retry_delay = std::chrono::milliseconds{100};
  config.max_retry_delay = std::chrono::milliseconds{400};
  config.countdown_tick = std::chrono::milliseconds{50};
  return config;
}

Error Structured(ErrorCode code, std::string message) {
  return pike::MakeError(code, std::move(message));
}

}  // namespace

TEST_CASE(
    "RecoveryPolicy: transient and rate-limited codes retry with exponential "
    "backoff") {
  const RecoveryPolicy policy{TestConfig()};
  RecoveryPolicy::State state;

  const Error rate_limited = Structured(ErrorCode::kRateLimited, "slow down");
  RecoveryPolicy::Decision decision = policy.Decide(rate_limited, state);
  CHECK(decision.action == RecoveryPolicy::Action::kRetry);
  CHECK(decision.attempt == 1);
  CHECK(decision.retry_budget == 3);
  CHECK(decision.delay == std::chrono::milliseconds{100});

  state.retries_used = 1;
  decision = policy.Decide(rate_limited, state);
  CHECK(decision.action == RecoveryPolicy::Action::kRetry);
  CHECK(decision.attempt == 2);
  CHECK(decision.delay == std::chrono::milliseconds{200});

  state.retries_used = 2;
  decision = policy.Decide(rate_limited, state);
  CHECK(decision.action == RecoveryPolicy::Action::kRetry);
  CHECK(decision.attempt == 3);
  CHECK(decision.delay == std::chrono::milliseconds{400});

  // Exhausted budget is terminal; the structured error is preserved by the
  // caller, so an empty Decision means "fail".
  state.retries_used = 3;
  decision = policy.Decide(rate_limited, state);
  CHECK(decision.action == RecoveryPolicy::Action::kFail);
}

TEST_CASE("RecoveryPolicy: retry_after_ms overrides exponential backoff") {
  const RecoveryPolicy policy{TestConfig()};
  RecoveryPolicy::State state;
  Error error = Structured(ErrorCode::kRateLimited, "quota");
  error.retry_after_ms = 1234;

  const RecoveryPolicy::Decision decision = policy.Decide(error, state);
  CHECK(decision.action == RecoveryPolicy::Action::kRetry);
  CHECK(decision.delay == std::chrono::milliseconds{1234});
}

TEST_CASE(
    "RecoveryPolicy: transport and upstream server failures are transient") {
  const RecoveryPolicy policy{TestConfig()};
  const RecoveryPolicy::State state;

  for (const ErrorCode code :
       {ErrorCode::kNetworkError, ErrorCode::kTimeout,
        ErrorCode::kUpstreamServerError, ErrorCode::kRateLimited}) {
    CHECK(RecoveryPolicy::IsTransient(code));
    const RecoveryPolicy::Decision decision =
        policy.Decide(Structured(code, "boom"), state);
    CHECK(decision.action == RecoveryPolicy::Action::kRetry);
  }

  for (const ErrorCode code :
       {ErrorCode::kAuthError, ErrorCode::kUpstreamBadRequest,
        ErrorCode::kCancelled, ErrorCode::kProtocolError}) {
    CHECK(!RecoveryPolicy::IsTransient(code));
    const RecoveryPolicy::Decision decision =
        policy.Decide(Structured(code, "boom"), state);
    CHECK(decision.action == RecoveryPolicy::Action::kFail);
  }
}

TEST_CASE(
    "RecoveryPolicy: the reserved cancellation code is explicitly terminal") {
  // kCancelled is the layer-0 cancellation encoding: an interrupt ends the
  // run aborted and is never retried or compacted away, by an explicit case
  // rather than the default fall-through (ADR-0007).
  CHECK(!RecoveryPolicy::IsTransient(ErrorCode::kCancelled));
  CHECK(!RecoveryPolicy::IsContextOverflow(ErrorCode::kCancelled));

  const RecoveryPolicy policy{TestConfig()};
  const RecoveryPolicy::Decision decision =
      policy.Decide(Structured(ErrorCode::kCancelled, "prompt run interrupted"),
                    RecoveryPolicy::State{});
  CHECK(decision.action == RecoveryPolicy::Action::kFail);
}

TEST_CASE(
    "RecoveryPolicy: context overflow compacts within its budget then fails") {
  const RecoveryPolicy policy{TestConfig()};
  RecoveryPolicy::State state;
  const Error overflow =
      Structured(ErrorCode::kContextLengthExceeded, "too long");

  RecoveryPolicy::Decision decision = policy.Decide(overflow, state);
  CHECK(decision.action == RecoveryPolicy::Action::kCompact);

  state.compactions_used = 1;
  decision = policy.Decide(overflow, state);
  CHECK(decision.action == RecoveryPolicy::Action::kCompact);

  state.compactions_used = 2;
  decision = policy.Decide(overflow, state);
  CHECK(decision.action == RecoveryPolicy::Action::kFail);
}

TEST_CASE(
    "RecoveryPolicy: decisions never inspect human-readable message text") {
  const RecoveryPolicy policy{TestConfig()};
  const RecoveryPolicy::State state;

  const Error first = Structured(
      ErrorCode::kRateLimited,
      "FreeUsageLimitError: monthly usage limit reached, retry after a while");
  const Error second = Structured(
      ErrorCode::kRateLimited,
      "provider says: please retry later (this sentence has no keywords)");

  const RecoveryPolicy::Decision a = policy.Decide(first, state);
  const RecoveryPolicy::Decision b = policy.Decide(second, state);
  CHECK(a.action == b.action);
  CHECK(a.attempt == b.attempt);
  CHECK(a.retry_budget == b.retry_budget);
  CHECK(a.delay == b.delay);

  // Rewording a context-overflow error likewise changes nothing.
  const RecoveryPolicy::Decision c = policy.Decide(
      Structured(ErrorCode::kContextLengthExceeded, "maximum context length"),
      state);
  const RecoveryPolicy::Decision d =
      policy.Decide(Structured(ErrorCode::kContextLengthExceeded,
                               "totally different provider wording"),
                    state);
  CHECK(c.action == RecoveryPolicy::Action::kCompact);
  CHECK(c.action == d.action);
}

TEST_CASE("RecoveryPolicy: output that already started is never replayed") {
  const RecoveryPolicy policy{TestConfig()};
  const RecoveryPolicy::State state;

  for (const ErrorCode code :
       {ErrorCode::kRateLimited, ErrorCode::kUpstreamServerError,
        ErrorCode::kContextLengthExceeded}) {
    Error error = Structured(code, "failed mid-stream");
    error.partial_output_emitted = true;
    const RecoveryPolicy::Decision decision = policy.Decide(error, state);
    CHECK(decision.action == RecoveryPolicy::Action::kFail);
  }
}

TEST_CASE("RecoveryPolicy: zero budgets disable recovery and stay terminal") {
  RecoveryPolicy::Config config;
  config.max_retries = 0;
  config.max_compactions = 0;
  const RecoveryPolicy policy{config};
  const RecoveryPolicy::State state;

  CHECK(policy.Decide(Structured(ErrorCode::kRateLimited, "x"), state).action ==
        RecoveryPolicy::Action::kFail);
  CHECK(policy.Decide(Structured(ErrorCode::kContextLengthExceeded, "x"), state)
            .action == RecoveryPolicy::Action::kFail);
}
