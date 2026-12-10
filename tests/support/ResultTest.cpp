#include "JsonTestHelpers.hpp"

#include <doctest/doctest.h>

#include "pike/support/Result.hpp"

#include <array>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace {

using namespace pike;
using namespace pike::test;

Result<int> LeafFail(std::uint_least32_t* line) {
  *line = std::source_location::current().line() + 1;
  return Fail(ErrorCode::kRateLimited, "upstream rate limit exceeded")
      .WithSysOrHttpCode(429)
      .WithRetryAfterMs(1500)
      .WithPartialOutputEmitted(true);
}
Result<int> MidCall(std::uint_least32_t* l, std::uint_least32_t* m) {
  *m = std::source_location::current().line() + 1;
  PIKE_ASSIGN_OR_RETURN(int v, LeafFail(l));
  return v + 1;
}
Status OutCall(std::uint_least32_t* l, std::uint_least32_t* m,
               std::uint_least32_t* o) {
  *o = std::source_location::current().line() + 1;
  PIKE_TRY(MidCall(l, m));
  return Ok();
}
Result<int> MoveOnlyOk() {
  PIKE_ASSIGN_OR_RETURN(
      auto p, Result<std::unique_ptr<int>>{std::make_unique<int>(42)});
  return *p;
}

}  // namespace

TEST_CASE("Result/Status diagnostic spine and ErrorCodeName round-trip") {
  SUBCASE("captures frames, formats deterministically, and handles move-only") {
    std::uint_least32_t l = 0, m = 0, o = 0;
    Status st = OutCall(&l, &m, &o);
    REQUIRE(!st.has_value());
    const Error& err = st.error();
    CHECK(err.code == ErrorCode::kRateLimited);
    CHECK(err.sys_or_http_code == 429);
    CHECK(err.retry_after_ms == 1500);
    CHECK(err.partial_output_emitted == true);
    CHECK(err.message == "upstream rate limit exceeded");
    REQUIRE(err.frames.size() == 3);
    CHECK(err.frames[0].line == l);
    CHECK(err.frames[1].line == m);
    CHECK(err.frames[2].line == o);

    const std::string fmt = err.Format();
    CHECK(fmt.starts_with(
        "Error[RateLimited] (sys_or_http=429, retry_after_ms=1500, "
        "partial_output=true): upstream rate limit exceeded"));
    const auto p0 = fmt.find("#0 "), p1 = fmt.find("#1 "), p2 = fmt.find("#2 ");
    REQUIRE(p0 != std::string::npos);
    REQUIRE(p1 != std::string::npos);
    REQUIRE(p2 != std::string::npos);
    CHECK(p0 < p1);
    CHECK(p1 < p2);
    CheckHas(fmt, ":" + std::to_string(l));
    CheckHas(fmt, ":" + std::to_string(m));
    CheckHas(fmt, ":" + std::to_string(o));
    CHECK(err.Format() == fmt);

    auto mo = MoveOnlyOk();
    REQUIRE(mo.has_value());
    CHECK(*mo == 42);
    CHECK(Ok().has_value());

    auto e = MakeError(ErrorCode::kIoError, "read failed").WithSysOrHttpCode(5);
    for (int i = 0; i < 6; ++i)
      e.PushFrame(std::source_location::current(), "step " + std::to_string(i));
    CHECK(e.frames.size() == 7);
    const std::string t = FormatError(e);
    CHECK(t.starts_with("Error[IoError] (sys_or_http=5): read failed"));
    CheckHas(t, "#0 ");
    CheckHas(t, "#6 ");
    CheckHas(t, ": step 5");
  }

  SUBCASE("every ErrorCode round-trips and unknown names map to kUnknown") {
    constexpr auto kAll = std::to_array<ErrorCode>({
        ErrorCode::kUnknown,
        ErrorCode::kInvalidArgument,
        ErrorCode::kNotFound,
        ErrorCode::kAlreadyExists,
        ErrorCode::kPermissionDenied,
        ErrorCode::kIoError,
        ErrorCode::kTimeout,
        ErrorCode::kCancelled,
        ErrorCode::kParseError,
        ErrorCode::kInternal,
        ErrorCode::kNetworkError,
        ErrorCode::kRateLimited,
        ErrorCode::kContextLengthExceeded,
        ErrorCode::kAuthError,
        ErrorCode::kUpstreamServerError,
        ErrorCode::kUpstreamBadRequest,
        ErrorCode::kProtocolError,
        ErrorCode::kSubprocessFailed,
        ErrorCode::kToolExecutionFailed,
        ErrorCode::kToolValidationFailed,
        ErrorCode::kDatabaseError,
        ErrorCode::kRecursionLimitExceeded,
        ErrorCode::kBusy,
        ErrorCode::kValidationError,
    });
    std::set<std::string_view> seen;
    for (const ErrorCode c : kAll) {
      const auto n = ErrorCodeName(c);
      CAPTURE(n);
      CHECK_FALSE(n.empty());
      CHECK(seen.insert(n).second);
      CHECK(ErrorCodeFromName(n) == c);
    }
    CHECK(ErrorCodeName(ErrorCode::kUnknown) == "Unknown");
    CHECK(ErrorCodeName(ErrorCode::kIoError) == "IoError");
    CHECK(ErrorCodeName(ErrorCode::kBusy) == "Busy");
    CHECK(ErrorCodeName(ErrorCode::kRecursionLimitExceeded) ==
          "RecursionLimitExceeded");
    CHECK(ErrorCodeFromName("RecursionLimitExceeded") ==
          ErrorCode::kRecursionLimitExceeded);
    for (std::string_view bad : {"", "NotARealErrorCode", "unknown", "kIoError",
                                 "RecursionLimitExceeded ", " RateLimited"}) {
      CAPTURE(bad);
      CHECK(ErrorCodeFromName(bad) == ErrorCode::kUnknown);
    }
  }
}
