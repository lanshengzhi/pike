#pragma once

#include <cstdint>
#include <expected>
#include <source_location>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
  kDatabaseError,
  kRecursionLimitExceeded,
  kBusy,
  kValidationError,
};

struct SourceLoc {
  const char* file{""};
  std::uint_least32_t line{0};
#if !defined(NDEBUG)
  const char* function{""};
#endif

  constexpr SourceLoc() noexcept = default;
#if !defined(NDEBUG)
  constexpr SourceLoc(const char* f, std::uint_least32_t l,
                      const char* fn = "") noexcept
      : file(f), line(l), function(fn) {}
  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  constexpr SourceLoc(std::source_location loc) noexcept
      : file(loc.file_name()),
        line(loc.line()),
        function(loc.function_name()) {}
#else
  constexpr SourceLoc(const char* f, std::uint_least32_t l,
                      const char* /*fn*/ = "") noexcept
      : file(f), line(l) {}
  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  constexpr SourceLoc(std::source_location loc) noexcept
      : file(loc.file_name()), line(loc.line()) {}
#endif

  static constexpr SourceLoc Current(const char* file = __builtin_FILE(),
                                     std::uint_least32_t line = __builtin_LINE()
#if !defined(NDEBUG)
                                         ,
                                     const char* function = __builtin_FUNCTION()
#endif
                                         ) noexcept {
#if !defined(NDEBUG)
    return SourceLoc{file, line, function};
#else
    return SourceLoc{file, line};
#endif
  }

  [[nodiscard]] constexpr const char* FunctionName() const noexcept {
#if !defined(NDEBUG)
    return function;
#else
    return "";
#endif
  }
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
  std::vector<ErrorFrame> frames{};

  Error() noexcept;
  ~Error();
  Error(const Error&);
  Error& operator=(const Error&);
  Error(Error&&) noexcept;
  Error& operator=(Error&&) noexcept;

  Error& WithSysOrHttpCode(std::int64_t code_val) & noexcept;
  Error&& WithSysOrHttpCode(std::int64_t code_val) && noexcept;

  Error& WithRetryAfterMs(std::uint64_t ms) & noexcept;
  Error&& WithRetryAfterMs(std::uint64_t ms) && noexcept;

  Error& WithPartialOutputEmitted(bool emitted = true) & noexcept;
  Error&& WithPartialOutputEmitted(bool emitted = true) && noexcept;

  Error& PushFrame(SourceLoc loc = SourceLoc::Current()) &;
  Error&& PushFrame(SourceLoc loc = SourceLoc::Current()) &&;
  Error& PushFrame(SourceLoc loc, std::string ctx) &;
  Error&& PushFrame(SourceLoc loc, std::string ctx) &&;

  [[nodiscard]] std::string Format() const;
};

using Status = std::expected<void, Error>;

template <typename T>
using Result = std::expected<T, Error>;

[[nodiscard]] inline Status Ok() noexcept { return {}; }

class ErrorBuilder {
 public:
  explicit ErrorBuilder(Error err) noexcept;
  ~ErrorBuilder();
  ErrorBuilder(const ErrorBuilder&) = delete;
  ErrorBuilder& operator=(const ErrorBuilder&) = delete;
  ErrorBuilder(ErrorBuilder&&) noexcept;
  ErrorBuilder& operator=(ErrorBuilder&&) noexcept;

  ErrorBuilder& WithSysOrHttpCode(std::int64_t code_val) & noexcept;
  ErrorBuilder&& WithSysOrHttpCode(std::int64_t code_val) && noexcept;

  ErrorBuilder& WithRetryAfterMs(std::uint64_t ms) & noexcept;
  ErrorBuilder&& WithRetryAfterMs(std::uint64_t ms) && noexcept;

  ErrorBuilder& WithPartialOutputEmitted(bool emitted = true) & noexcept;
  ErrorBuilder&& WithPartialOutputEmitted(bool emitted = true) && noexcept;

  template <typename T>
  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  operator Result<T>() && noexcept {
    return std::move(*this).operator std::unexpected<Error>();
  }

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  operator std::unexpected<Error>() && noexcept;

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  operator Error() && noexcept;

 private:
  Error err_;
};

[[nodiscard]] Error MakeError(ErrorCode code, std::string message,
                              SourceLoc loc = SourceLoc::Current());
[[nodiscard]] Error MakeError(ErrorCode code, const char* message,
                              SourceLoc loc = SourceLoc::Current());

[[nodiscard]] ErrorBuilder Fail(ErrorCode code, std::string message,
                                SourceLoc loc = SourceLoc::Current());
[[nodiscard]] ErrorBuilder Fail(ErrorCode code, const char* message,
                                SourceLoc loc = SourceLoc::Current());

[[nodiscard]] std::string_view ErrorCodeName(ErrorCode code) noexcept;
[[nodiscard]] ErrorCode ErrorCodeFromName(std::string_view name) noexcept;
[[nodiscard]] std::string FormatError(const Error& err);

}  // namespace pike

#define PIKE_CONCAT_IMPL(a, b) a##b
#define PIKE_CONCAT(a, b) PIKE_CONCAT_IMPL(a, b)

#define PIKE_TRY(expr)                                                        \
  do {                                                                        \
    auto PIKE_CONCAT(_pike_try_res_, __LINE__) = (expr);                      \
    if (!PIKE_CONCAT(_pike_try_res_, __LINE__).has_value()) {                 \
      return std::unexpected(std::move(PIKE_CONCAT(_pike_try_res_, __LINE__)) \
                                 .error()                                     \
                                 .PushFrame(pike::SourceLoc::Current()));     \
    }                                                                         \
  } while (false)

#define PIKE_ASSIGN_OR_RETURN(lhs, ...)                                        \
  auto PIKE_CONCAT(_pike_assign_res_, __LINE__) = (__VA_ARGS__);               \
  if (!PIKE_CONCAT(_pike_assign_res_, __LINE__).has_value()) {                 \
    return std::unexpected(std::move(PIKE_CONCAT(_pike_assign_res_, __LINE__)) \
                               .error()                                        \
                               .PushFrame(pike::SourceLoc::Current()));        \
  }                                                                            \
  lhs = std::move(PIKE_CONCAT(_pike_assign_res_, __LINE__)).value()

#define PIKE_CO_TRY(expr)                                       \
  do {                                                          \
    auto PIKE_CONCAT(_pike_cotry_res_, __LINE__) = (expr);      \
    if (!PIKE_CONCAT(_pike_cotry_res_, __LINE__).has_value()) { \
      co_return std::unexpected(                                \
          std::move(PIKE_CONCAT(_pike_cotry_res_, __LINE__))    \
              .error()                                          \
              .PushFrame(pike::SourceLoc::Current()));          \
    }                                                           \
  } while (false)

#define PIKE_CO_ASSIGN_OR_RETURN(lhs, ...)                         \
  auto PIKE_CONCAT(_pike_coassign_res_, __LINE__) = (__VA_ARGS__); \
  if (!PIKE_CONCAT(_pike_coassign_res_, __LINE__).has_value()) {   \
    co_return std::unexpected(                                     \
        std::move(PIKE_CONCAT(_pike_coassign_res_, __LINE__))      \
            .error()                                               \
            .PushFrame(pike::SourceLoc::Current()));               \
  }                                                                \
  lhs = std::move(PIKE_CONCAT(_pike_coassign_res_, __LINE__)).value()
