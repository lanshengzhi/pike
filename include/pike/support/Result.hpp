#pragma once

#include <absl/container/inlined_vector.h>

#include <cstdint>
#include <expected>
#include <source_location>
#include <string>
#include <string_view>

namespace pike {

enum class ErrorCode : std::uint32_t {
  kUnknown = 0,
  kInvalidArgument,
  kNotFound,
  kAlreadyExists,
  kPermissionDenied,
  kIoError,
  kTimeout,
  kCancelled,
  kParseError,
  kInternal,
  kNetworkError,
  kRateLimited,
  kContextLengthExceeded,
  kAuthError,
  kUpstreamServerError,
  kUpstreamBadRequest,
  kProtocolError,
  kSubprocessFailed,
  kToolExecutionFailed,
  kToolValidationFailed,
  kSandboxMemoryLimit,
  kSandboxTimeout,
  kDatabaseError,
  kRecursionLimitExceeded,
  kBusy,
};

struct ErrorFrame {
  std::string_view file{};
  std::uint_least32_t line{0};
  std::string_view function{};
  std::string context{};
};

struct Error {
  ErrorCode code{ErrorCode::kUnknown};
  std::int64_t sys_or_http_code{0};
  std::uint64_t retry_after_ms{0};
  bool partial_output_emitted{false};
  std::string message{};
  absl::InlinedVector<ErrorFrame, 4> frames{};

  Error& WithSysOrHttpCode(std::int64_t code_val) & noexcept;
  Error&& WithSysOrHttpCode(std::int64_t code_val) && noexcept;

  Error& WithRetryAfterMs(std::uint64_t ms) & noexcept;
  Error&& WithRetryAfterMs(std::uint64_t ms) && noexcept;

  Error& WithPartialOutputEmitted(bool emitted = true) & noexcept;
  Error&& WithPartialOutputEmitted(bool emitted = true) && noexcept;

  Error& PushFrame(std::source_location loc = std::source_location::current(),
                   std::string ctx = {}) &;
  Error&& PushFrame(std::source_location loc = std::source_location::current(),
                    std::string ctx = {}) &&;

  [[nodiscard]] std::string Format() const;
};

using Status = std::expected<void, Error>;

template <typename T>
using Result = std::expected<T, Error>;

[[nodiscard]] inline Status Ok() noexcept { return {}; }

class ErrorBuilder {
 public:
  explicit ErrorBuilder(Error err) : err_(std::move(err)) {}

  ErrorBuilder& WithSysOrHttpCode(std::int64_t code_val) & noexcept {
    err_.sys_or_http_code = code_val;
    return *this;
  }
  ErrorBuilder&& WithSysOrHttpCode(std::int64_t code_val) && noexcept {
    err_.sys_or_http_code = code_val;
    return std::move(*this);
  }

  ErrorBuilder& WithRetryAfterMs(std::uint64_t ms) & noexcept {
    err_.retry_after_ms = ms;
    return *this;
  }
  ErrorBuilder&& WithRetryAfterMs(std::uint64_t ms) && noexcept {
    err_.retry_after_ms = ms;
    return std::move(*this);
  }

  ErrorBuilder& WithPartialOutputEmitted(bool emitted = true) & noexcept {
    err_.partial_output_emitted = emitted;
    return *this;
  }
  ErrorBuilder&& WithPartialOutputEmitted(bool emitted = true) && noexcept {
    err_.partial_output_emitted = emitted;
    return std::move(*this);
  }

  template <typename T>
  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  operator Result<T>() && {
    return std::unexpected<Error>(std::move(err_));
  }

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  operator std::unexpected<Error>() && {
    return std::unexpected<Error>(std::move(err_));
  }

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  operator Error() && { return std::move(err_); }

 private:
  Error err_;
};

[[nodiscard]] Error MakeError(
    ErrorCode code, std::string message,
    std::source_location loc = std::source_location::current());

[[nodiscard]] ErrorBuilder Fail(
    ErrorCode code, std::string message,
    std::source_location loc = std::source_location::current());

[[nodiscard]] std::string_view ErrorCodeName(ErrorCode code) noexcept;
[[nodiscard]] ErrorCode ErrorCodeFromName(std::string_view name) noexcept;
[[nodiscard]] std::string FormatError(const Error& err);

}  // namespace pike

#define PIKE_CONCAT_IMPL(a, b) a##b
#define PIKE_CONCAT(a, b) PIKE_CONCAT_IMPL(a, b)

#define PIKE_TRY(expr)                                              \
  do {                                                              \
    auto PIKE_CONCAT(_pike_try_res_, __LINE__) = (expr);            \
    if (!PIKE_CONCAT(_pike_try_res_, __LINE__).has_value()) {       \
      auto PIKE_CONCAT(_pike_try_err_, __LINE__) =                  \
          std::move(PIKE_CONCAT(_pike_try_res_, __LINE__)).error(); \
      PIKE_CONCAT(_pike_try_err_, __LINE__)                         \
          .PushFrame(std::source_location::current());              \
      return std::unexpected(                                       \
          std::move(PIKE_CONCAT(_pike_try_err_, __LINE__)));        \
    }                                                               \
  } while (false)

#define PIKE_ASSIGN_OR_RETURN(lhs, ...)                              \
  auto PIKE_CONCAT(_pike_assign_res_, __LINE__) = (__VA_ARGS__);     \
  if (!PIKE_CONCAT(_pike_assign_res_, __LINE__).has_value()) {       \
    auto PIKE_CONCAT(_pike_assign_err_, __LINE__) =                  \
        std::move(PIKE_CONCAT(_pike_assign_res_, __LINE__)).error(); \
    PIKE_CONCAT(_pike_assign_err_, __LINE__)                         \
        .PushFrame(std::source_location::current());                 \
    return std::unexpected(                                          \
        std::move(PIKE_CONCAT(_pike_assign_err_, __LINE__)));        \
  }                                                                  \
  lhs = std::move(PIKE_CONCAT(_pike_assign_res_, __LINE__)).value()

#define PIKE_CO_TRY(expr)                                             \
  do {                                                                \
    auto PIKE_CONCAT(_pike_cotry_res_, __LINE__) = (expr);            \
    if (!PIKE_CONCAT(_pike_cotry_res_, __LINE__).has_value()) {       \
      auto PIKE_CONCAT(_pike_cotry_err_, __LINE__) =                  \
          std::move(PIKE_CONCAT(_pike_cotry_res_, __LINE__)).error(); \
      PIKE_CONCAT(_pike_cotry_err_, __LINE__)                         \
          .PushFrame(std::source_location::current());                \
      co_return std::unexpected(                                      \
          std::move(PIKE_CONCAT(_pike_cotry_err_, __LINE__)));        \
    }                                                                 \
  } while (false)

#define PIKE_CO_ASSIGN_OR_RETURN(lhs, ...)                             \
  auto PIKE_CONCAT(_pike_coassign_res_, __LINE__) = (__VA_ARGS__);     \
  if (!PIKE_CONCAT(_pike_coassign_res_, __LINE__).has_value()) {       \
    auto PIKE_CONCAT(_pike_coassign_err_, __LINE__) =                  \
        std::move(PIKE_CONCAT(_pike_coassign_res_, __LINE__)).error(); \
    PIKE_CONCAT(_pike_coassign_err_, __LINE__)                         \
        .PushFrame(std::source_location::current());                   \
    co_return std::unexpected(                                         \
        std::move(PIKE_CONCAT(_pike_coassign_err_, __LINE__)));        \
  }                                                                    \
  lhs = std::move(PIKE_CONCAT(_pike_coassign_res_, __LINE__)).value()
