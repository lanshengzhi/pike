#include "pike/ai/StreamEvent.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/support/Result.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace {

// The full corpus of (finish_reason, outcome) pairs, enumerated without a
// magic count: the production switches in RunOutcome.cpp carry no default
// arm, so adding an enum value fails that translation unit under
// -Werror=switch before this corpus can silently go stale.
constexpr std::array<pike::ai::FinishReason, 4> kFinishReasons{
    pike::ai::FinishReason::kStop,
    pike::ai::FinishReason::kLength,
    pike::ai::FinishReason::kToolCalls,
    pike::ai::FinishReason::kContentFilter,
};
constexpr std::array<pike::session::RunOutcome, 3> kOutcomes{
    pike::session::RunOutcome::kCompleted,
    pike::session::RunOutcome::kAborted,
    pike::session::RunOutcome::kError,
};

// The frozen pi stopReason corpus, byte-for-byte (pi packages/ai/src/types.ts:
// 497). Rows are indexed by RunOutcome, columns by FinishReason. Any change
// to PiStopReason's behavior must be a conscious edit of this literal, in
// the same commit, mirroring the Tool Schema byte-freeze pattern (51c7bb1).
constexpr std::string_view kFrozenPiStopReason[3][4] = {
    // completed: the final turn's own stop reason; a content-filter stop is
    // an error-class ending in pi (openai-completions.ts:1577).
    {"stop", "length", "toolUse", "error"},
    // aborted: cancellation wins over every finish reason
    // (anthropic-messages.ts:1169).
    {"aborted", "aborted", "aborted", "aborted"},
    // error: the outcome outranks the finish reason.
    {"error", "error", "error", "error"},
};

}  // namespace

TEST_CASE(
    "RunOutcome: the (finish_reason, outcome) -> pi stopReason mapping is "
    "total and byte-frozen") {
  // Totality over the full corpus: every pair resolves to a determined value.
  for (const pike::session::RunOutcome outcome : kOutcomes) {
    for (const pike::ai::FinishReason reason : kFinishReasons) {
      const std::string label =
          std::string{pike::session::RunOutcomeName(outcome)} + "/" +
          std::string{pike::session::FinishReasonName(reason)};
      CAPTURE(label);
      CHECK(pike::session::PiStopReason(reason, outcome) ==
            kFrozenPiStopReason[static_cast<std::size_t>(outcome)]
                               [static_cast<std::size_t>(reason)]);
    }
  }
  // The mapping never produces pi's non-terminal or unimplemented values.
  for (const pike::session::RunOutcome outcome : kOutcomes) {
    for (const pike::ai::FinishReason reason : kFinishReasons) {
      const std::string_view mapped =
          pike::session::PiStopReason(reason, outcome);
      CHECK(mapped != "pending");
      CHECK(mapped != "deferred");
    }
  }
}

TEST_CASE("RunOutcome: names round-trip the pi vocabulary exactly") {
  CHECK(pike::session::RunOutcomeName(pike::session::RunOutcome::kCompleted) ==
        "completed");
  CHECK(pike::session::RunOutcomeName(pike::session::RunOutcome::kAborted) ==
        "aborted");
  CHECK(pike::session::RunOutcomeName(pike::session::RunOutcome::kError) ==
        "error");

  CHECK(pike::session::RunOutcomeFromName("completed") ==
        pike::session::RunOutcome::kCompleted);
  CHECK(pike::session::RunOutcomeFromName("aborted") ==
        pike::session::RunOutcome::kAborted);
  CHECK(pike::session::RunOutcomeFromName("error") ==
        pike::session::RunOutcome::kError);
  CHECK_FALSE(pike::session::RunOutcomeFromName("cancelled").has_value());
  CHECK_FALSE(pike::session::RunOutcomeFromName("failed").has_value());
  CHECK_FALSE(pike::session::RunOutcomeFromName("").has_value());

  for (const pike::session::RunOutcome outcome : kOutcomes) {
    const auto round = pike::session::RunOutcomeFromName(
        pike::session::RunOutcomeName(outcome));
    REQUIRE(round.has_value());
    CHECK(*round == outcome);
  }
}

TEST_CASE("RunOutcome: finish reason names cover the wire vocabulary") {
  CHECK(pike::session::FinishReasonName(pike::ai::FinishReason::kStop) ==
        "stop");
  CHECK(pike::session::FinishReasonName(pike::ai::FinishReason::kLength) ==
        "length");
  CHECK(pike::session::FinishReasonName(pike::ai::FinishReason::kToolCalls) ==
        "tool_calls");
  CHECK(pike::session::FinishReasonName(
            pike::ai::FinishReason::kContentFilter) == "content_filter");
}

TEST_CASE("RunOutcome: cancellation wins over an in-flight real error") {
  using pike::ErrorCode;
  using pike::session::ClassifyRunOutcome;
  using pike::session::RunOutcome;

  // The reserved layer-0 code is the cancellation encoding, aborted even
  // when no interrupt flag was observed.
  CHECK(ClassifyRunOutcome(
            pike::MakeError(ErrorCode::kCancelled, "transfer cancelled"),
            /*interrupt_requested=*/false) == RunOutcome::kAborted);

  // An interrupt reclassified a real provider failure: cancellation wins and
  // the caller keeps this error as the aborted outcome's detail
  // (pi anthropic-messages.ts:1168-1169).
  CHECK(ClassifyRunOutcome(
            pike::MakeError(ErrorCode::kUpstreamServerError, "upstream 500"),
            /*interrupt_requested=*/true) == RunOutcome::kAborted);

  // Without an interrupt, a real error stays a failure.
  CHECK(ClassifyRunOutcome(
            pike::MakeError(ErrorCode::kUpstreamServerError, "upstream 500"),
            /*interrupt_requested=*/false) == RunOutcome::kError);
  CHECK(ClassifyRunOutcome(pike::MakeError(ErrorCode::kRateLimited, "slow"),
                           /*interrupt_requested=*/false) ==
        RunOutcome::kError);
}
