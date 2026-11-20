#include <doctest/doctest.h>

#include "pike/support/Result.hpp"

#include <memory>
#include <string>

namespace {

pike::Result<int> LeafFailure(std::uint_least32_t* captured_line) {
  *captured_line = std::source_location::current().line() + 1;
  return pike::Fail(pike::ErrorCode::kRateLimited,
                    "upstream rate limit exceeded")
      .WithSysOrHttpCode(429)
      .WithRetryAfterMs(1500)
      .WithPartialOutputEmitted(true);
}

pike::Result<int> MiddleCaller(std::uint_least32_t* leaf_line,
                               std::uint_least32_t* middle_line) {
  *middle_line = std::source_location::current().line() + 1;
  PIKE_ASSIGN_OR_RETURN(int val, LeafFailure(leaf_line));
  return val + 1;
}

pike::Status OuterCaller(std::uint_least32_t* leaf_line,
                         std::uint_least32_t* middle_line,
                         std::uint_least32_t* outer_line) {
  *outer_line = std::source_location::current().line() + 1;
  PIKE_TRY(MiddleCaller(leaf_line, middle_line));
  return pike::Ok();
}

pike::Result<std::unique_ptr<int>> MoveOnlySuccess() {
  return std::make_unique<int>(42);
}

pike::Result<int> UseMoveOnlySuccess() {
  PIKE_ASSIGN_OR_RETURN(auto ptr, MoveOnlySuccess());
  return *ptr;
}

}  // namespace

TEST_CASE("Result and Status diagnostic spine") {
  SUBCASE(
      "captures originating and intermediate frames in order and formats "
      "deterministically") {
    std::uint_least32_t leaf_line = 0;
    std::uint_least32_t middle_line = 0;
    std::uint_least32_t outer_line = 0;

    pike::Status st = OuterCaller(&leaf_line, &middle_line, &outer_line);
    REQUIRE(!st.has_value());
    if (st.has_value()) {
      return;
    }

    const pike::Error& err = st.error();
    CHECK(err.code == pike::ErrorCode::kRateLimited);
    CHECK(err.sys_or_http_code == 429);
    CHECK(err.retry_after_ms == 1500);
    CHECK(err.partial_output_emitted == true);
    CHECK(err.message == "upstream rate limit exceeded");

    REQUIRE(err.frames.size() == 3);
    if (err.frames.size() == 3) {
      CHECK(err.frames[0].line == leaf_line);
      CHECK(err.frames[1].line == middle_line);
      CHECK(err.frames[2].line == outer_line);
    }

    const std::string formatted = err.Format();
    const std::string expected_header =
        "Error[RateLimited] (sys_or_http=429, retry_after_ms=1500, "
        "partial_output=true): "
        "upstream rate limit exceeded";
    CHECK(formatted.find(expected_header) == 0);

    const auto pos0 = formatted.find("#0 ");
    const auto pos1 = formatted.find("#1 ");
    const auto pos2 = formatted.find("#2 ");
    REQUIRE(pos0 != std::string::npos);
    REQUIRE(pos1 != std::string::npos);
    REQUIRE(pos2 != std::string::npos);
    CHECK(pos0 < pos1);
    CHECK(pos1 < pos2);
    CHECK(formatted.find(":" + std::to_string(leaf_line)) != std::string::npos);
    CHECK(formatted.find(":" + std::to_string(middle_line)) !=
          std::string::npos);
    CHECK(formatted.find(":" + std::to_string(outer_line)) !=
          std::string::npos);

    // Formatting must be 100% deterministic across calls.
    CHECK(err.Format() == formatted);
  }

  SUBCASE("happy path supports move-only types and Ok status") {
    auto res = UseMoveOnlySuccess();
    REQUIRE(res.has_value());
    CHECK(*res == 42);
    CHECK(pike::Ok().has_value());
  }

  SUBCASE("supports more than 4 frames and per-frame context") {
    auto err = pike::MakeError(pike::ErrorCode::kIoError, "read failed")
                   .WithSysOrHttpCode(5);
    for (int i = 0; i < 6; ++i) {
      err.PushFrame(std::source_location::current(),
                    "step " + std::to_string(i));
    }
    CHECK(err.frames.size() == 7);
    const std::string text = pike::FormatError(err);
    CHECK(text.find("Error[IoError] (sys_or_http=5): read failed") == 0);
    CHECK(text.find("#0 ") != std::string::npos);
    CHECK(text.find("#6 ") != std::string::npos);
    CHECK(text.find(": step 5") != std::string::npos);
  }
}
