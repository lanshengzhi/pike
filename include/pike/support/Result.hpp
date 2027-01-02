#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <source_location>
#include <string>
#include <string_view>
#include <type_traits>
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
  // Generate uses this optional input kind to choose its existing fallback
  // after a rejected request. Unknown means no specific input was identified.
  // The value is internal to retry decisions and is never rendered as text.
  enum class RejectedInput { kUnknown, kMedia, kSchema };

  ErrorCode code{ErrorCode::kUnknown};
  RejectedInput rejected_input{RejectedInput::kUnknown};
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

namespace detail {

struct BoxedError {
  Error* ptr{nullptr};
};

[[gnu::cold, gnu::noinline]] Error* BoxNewError(Error&& err);
[[gnu::cold, gnu::noinline]] Error* BoxCopyError(const Error& err);
[[gnu::cold, gnu::noinline]] Error* BoxCloneError(const Error* err);
[[gnu::cold, gnu::noinline]] void BoxDeleteError(Error* err) noexcept;
[[gnu::cold, gnu::noinline]] BoxedError PropagateBoxedError(Error* err,
                                                            SourceLoc loc);

}  // namespace detail

template <typename T>
class Result;

class ErrorBuilder {
 public:
  explicit ErrorBuilder(Error err);
  explicit ErrorBuilder(detail::BoxedError boxed) noexcept;
  ~ErrorBuilder();
  ErrorBuilder(const ErrorBuilder&) = delete;
  ErrorBuilder& operator=(const ErrorBuilder&) = delete;
  ErrorBuilder(ErrorBuilder&& other) noexcept;
  ErrorBuilder& operator=(ErrorBuilder&& other) noexcept;

  ErrorBuilder& WithSysOrHttpCode(std::int64_t code_val) & noexcept;
  ErrorBuilder&& WithSysOrHttpCode(std::int64_t code_val) && noexcept;

  ErrorBuilder& WithRetryAfterMs(std::uint64_t ms) & noexcept;
  ErrorBuilder&& WithRetryAfterMs(std::uint64_t ms) && noexcept;

  ErrorBuilder& WithPartialOutputEmitted(bool emitted = true) & noexcept;
  ErrorBuilder&& WithPartialOutputEmitted(bool emitted = true) && noexcept;

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  operator detail::BoxedError() && noexcept;

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  operator std::unexpected<Error>() && noexcept;

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  operator Error() && noexcept;

 private:
  Error* err_{nullptr};
};

// Compact result container that boxes Error on the heap so Status is 8 bytes
// (single register) and Result<T> avoids embedding an 88-byte Error inline on
// every happy-path return and coroutine frame.
template <typename T>
class Result {
 public:
  // NOLINTNEXTLINE(readability-identifier-naming)
  using value_type = T;
  // NOLINTNEXTLINE(readability-identifier-naming)
  using error_type = Error;

  Result()
    requires std::default_initializable<T>
      : val_(), has_val_(true) {}

  ~Result() { Destroy(); }

  Result(const Result& other)
    requires std::copy_constructible<T>
      : has_val_(other.has_val_) {
    if (has_val_) {
      std::construct_at(&val_, other.val_);
    } else {
      err_ = detail::BoxCloneError(other.err_);
    }
  }

  Result(Result&& other) noexcept(std::is_nothrow_move_constructible_v<T>)
    requires std::move_constructible<T>
      : has_val_(other.has_val_) {
    if (has_val_) {
      std::construct_at(&val_, std::move(other.val_));
    } else {
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
      err_ = std::exchange(other.err_, nullptr);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    }
  }

  Result& operator=(const Result& other)
    requires(std::copy_constructible<T> && std::is_copy_assignable_v<T>)
  {
    if (this == &other) {
      return *this;
    }
    if (has_val_ && other.has_val_) {
      val_ = other.val_;
    } else {
      Destroy();
      has_val_ = other.has_val_;
      if (has_val_) {
        std::construct_at(&val_, other.val_);
      } else {
        err_ = detail::BoxCloneError(other.err_);
      }
    }
    return *this;
  }

  Result& operator=(Result&& other) noexcept(
      std::is_nothrow_move_constructible_v<T> &&
      std::is_nothrow_move_assignable_v<T>)
    requires(std::move_constructible<T> && std::is_move_assignable_v<T>)
  {
    if (this == &other) {
      return *this;
    }
    if (has_val_ && other.has_val_) {
      val_ = std::move(other.val_);
    } else {
      Destroy();
      has_val_ = other.has_val_;
      if (has_val_) {
        std::construct_at(&val_, std::move(other.val_));
      } else {
        err_ = std::exchange(other.err_, nullptr);
      }
    }
    return *this;
  }

  template <typename U>
    requires(!std::same_as<U, T> && !std::is_void_v<U> &&
             std::constructible_from<T, U&&>)
  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(Result<U>&& other) noexcept(std::is_nothrow_constructible_v<T, U&&>)
      : has_val_(other.has_value()) {
    if (has_val_) {
      std::construct_at(&val_, std::move(other).value());
    } else {
      err_ = other.ReleaseErrorPtr();
    }
  }

  template <typename U>
    requires(!std::same_as<U, T> && !std::is_void_v<U> &&
             std::constructible_from<T, const U&>)
  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(const Result<U>& other) : has_val_(other.has_value()) {
    if (has_val_) {
      std::construct_at(&val_, other.value());
    } else {
      err_ = detail::BoxCopyError(other.error());
    }
  }

  template <typename U = T>
    requires(!std::same_as<std::remove_cvref_t<U>, Result> &&
             !std::same_as<std::remove_cvref_t<U>, std::in_place_t> &&
             !std::same_as<std::remove_cvref_t<U>, std::unexpect_t> &&
             !std::same_as<std::remove_cvref_t<U>, std::unexpected<Error>> &&
             !std::same_as<std::remove_cvref_t<U>, ErrorBuilder> &&
             !std::same_as<std::remove_cvref_t<U>, detail::BoxedError> &&
             std::constructible_from<T, U>)
  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(U&& v) noexcept(std::is_nothrow_constructible_v<T, U>)
      : val_(std::forward<U>(v)), has_val_(true) {}

  template <typename... Args>
    requires std::constructible_from<T, Args...>
  explicit Result(std::in_place_t, Args&&... args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>)
      : val_(std::forward<Args>(args)...), has_val_(true) {}

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(detail::BoxedError boxed) noexcept
      : err_(boxed.ptr), has_val_(false) {}

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(ErrorBuilder&& builder) noexcept
      : err_(static_cast<detail::BoxedError>(std::move(builder)).ptr),
        has_val_(false) {}

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(std::unexpected<Error>&& unexp)
      : err_(detail::BoxNewError(std::move(unexp).error())), has_val_(false) {}

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(const std::unexpected<Error>& unexp)
      : err_(detail::BoxCopyError(unexp.error())), has_val_(false) {}

  template <typename... Args>
    requires std::constructible_from<Error, Args...>
  explicit Result(std::unexpect_t, Args&&... args)
      : err_(detail::BoxNewError(Error(std::forward<Args>(args)...))),
        has_val_(false) {}

  [[nodiscard]] bool has_value() const noexcept { return has_val_; }
  [[nodiscard]] explicit operator bool() const noexcept { return has_val_; }

  [[nodiscard]] T& value() & noexcept { return val_; }
  [[nodiscard]] const T& value() const& noexcept { return val_; }
  [[nodiscard]] T&& value() && noexcept { return std::move(val_); }
  [[nodiscard]] const T&& value() const&& noexcept { return std::move(val_); }

  [[nodiscard]] T& operator*() & noexcept { return val_; }
  [[nodiscard]] const T& operator*() const& noexcept { return val_; }
  [[nodiscard]] T&& operator*() && noexcept { return std::move(val_); }
  [[nodiscard]] const T&& operator*() const&& noexcept {
    return std::move(val_);
  }

  [[nodiscard]] T* operator->() noexcept { return &val_; }
  [[nodiscard]] const T* operator->() const noexcept { return &val_; }

  template <typename U>
  [[nodiscard]] T value_or(U&& fallback) const& {
    return has_val_ ? val_ : static_cast<T>(std::forward<U>(fallback));
  }

  template <typename U>
  [[nodiscard]] T value_or(U&& fallback) && {
    return has_val_ ? std::move(val_)
                    : static_cast<T>(std::forward<U>(fallback));
  }

  [[nodiscard]] Error& error() & noexcept { return *err_; }
  [[nodiscard]] const Error& error() const& noexcept { return *err_; }
  [[nodiscard]] Error&& error() && noexcept { return std::move(*err_); }
  [[nodiscard]] const Error&& error() const&& noexcept {
    return std::move(*err_);
  }

  template <typename... Args>
  T& emplace(Args&&... args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>) {
    Destroy();
    std::construct_at(&val_, std::forward<Args>(args)...);
    has_val_ = true;
    return val_;
  }

  [[nodiscard]] Error* ReleaseErrorPtr() noexcept {
    return std::exchange(err_, nullptr);
  }

  template <typename U, std::same_as<T> V>
    requires(!std::same_as<U, Result<V>> &&
             requires(const T& a, const U& b) {
               { a == b } -> std::convertible_to<bool>;
             })
  friend bool operator==(const Result<V>& lhs, const U& rhs) {
    return lhs.has_val_ && static_cast<bool>(lhs.val_ == rhs);
  }

 private:
  void Destroy() noexcept {
    if (has_val_) {
      std::destroy_at(&val_);
    } else if (err_ != nullptr) [[unlikely]] {
      detail::BoxDeleteError(err_);
      err_ = nullptr;
    }
  }

  union {
    T val_;
    Error* err_;
  };
  bool has_val_{false};
};

template <>
class Result<void> {
 public:
  // NOLINTNEXTLINE(readability-identifier-naming)
  using value_type = void;
  // NOLINTNEXTLINE(readability-identifier-naming)
  using error_type = Error;

  constexpr Result() noexcept = default;
  ~Result() {
    if (err_ != nullptr) [[unlikely]] {
      detail::BoxDeleteError(err_);
    }
  }

  Result(const Result& other)
      : err_(other.err_ != nullptr ? detail::BoxCloneError(other.err_)
                                   : nullptr) {}

  Result(Result&& other) noexcept : err_(std::exchange(other.err_, nullptr)) {}

  Result& operator=(const Result& other) {
    if (this == &other) {
      return *this;
    }
    if (err_ != nullptr) [[unlikely]] {
      detail::BoxDeleteError(err_);
    }
    err_ = other.err_ != nullptr ? detail::BoxCloneError(other.err_) : nullptr;
    return *this;
  }

  Result& operator=(Result&& other) noexcept {
    if (this == &other) {
      return *this;
    }
    if (err_ != nullptr) [[unlikely]] {
      detail::BoxDeleteError(err_);
    }
    err_ = std::exchange(other.err_, nullptr);
    return *this;
  }

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  constexpr Result(std::in_place_t) noexcept : err_(nullptr) {}

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  constexpr Result(detail::BoxedError boxed) noexcept : err_(boxed.ptr) {}

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(ErrorBuilder&& builder) noexcept
      : err_(static_cast<detail::BoxedError>(std::move(builder)).ptr) {}

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(std::unexpected<Error>&& unexp)
      : err_(detail::BoxNewError(std::move(unexp).error())) {}

  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor)
  Result(const std::unexpected<Error>& unexp)
      : err_(detail::BoxCopyError(unexp.error())) {}

  template <typename... Args>
    requires std::constructible_from<Error, Args...>
  explicit Result(std::unexpect_t, Args&&... args)
      : err_(detail::BoxNewError(Error(std::forward<Args>(args)...))) {}

  [[nodiscard]] bool has_value() const noexcept { return err_ == nullptr; }
  [[nodiscard]] explicit operator bool() const noexcept {
    return err_ == nullptr;
  }

  void value() const noexcept {}
  void operator*() const noexcept {}

  [[nodiscard]] Error& error() & noexcept { return *err_; }
  [[nodiscard]] const Error& error() const& noexcept { return *err_; }
  [[nodiscard]] Error&& error() && noexcept { return std::move(*err_); }
  [[nodiscard]] const Error&& error() const&& noexcept {
    return std::move(*err_);
  }

  [[nodiscard]] Error* ReleaseErrorPtr() noexcept {
    return std::exchange(err_, nullptr);
  }

 private:
  Error* err_{nullptr};
};

using Status = Result<void>;

[[nodiscard]] inline Status Ok() noexcept { return {}; }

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

#define PIKE_TRY(expr)                                                     \
  do {                                                                     \
    auto PIKE_CONCAT(_pike_try_res_, __LINE__) = (expr);                   \
    if (!PIKE_CONCAT(_pike_try_res_, __LINE__).has_value()) [[unlikely]] { \
      return pike::detail::PropagateBoxedError(                            \
          PIKE_CONCAT(_pike_try_res_, __LINE__).ReleaseErrorPtr(),         \
          pike::SourceLoc::Current());                                     \
    }                                                                      \
  } while (false)

#define PIKE_ASSIGN_OR_RETURN(lhs, ...)                                     \
  auto PIKE_CONCAT(_pike_assign_res_, __LINE__) = (__VA_ARGS__);            \
  if (!PIKE_CONCAT(_pike_assign_res_, __LINE__).has_value()) [[unlikely]] { \
    return pike::detail::PropagateBoxedError(                               \
        PIKE_CONCAT(_pike_assign_res_, __LINE__).ReleaseErrorPtr(),         \
        pike::SourceLoc::Current());                                        \
  }                                                                         \
  lhs = std::move(PIKE_CONCAT(_pike_assign_res_, __LINE__)).value()

#define PIKE_CO_TRY(expr)                                                    \
  do {                                                                       \
    auto PIKE_CONCAT(_pike_cotry_res_, __LINE__) = (expr);                   \
    if (!PIKE_CONCAT(_pike_cotry_res_, __LINE__).has_value()) [[unlikely]] { \
      co_return pike::detail::PropagateBoxedError(                           \
          PIKE_CONCAT(_pike_cotry_res_, __LINE__).ReleaseErrorPtr(),         \
          pike::SourceLoc::Current());                                       \
    }                                                                        \
  } while (false)

#define PIKE_CO_ASSIGN_OR_RETURN(lhs, ...)                                    \
  auto PIKE_CONCAT(_pike_coassign_res_, __LINE__) = (__VA_ARGS__);            \
  if (!PIKE_CONCAT(_pike_coassign_res_, __LINE__).has_value()) [[unlikely]] { \
    co_return pike::detail::PropagateBoxedError(                              \
        PIKE_CONCAT(_pike_coassign_res_, __LINE__).ReleaseErrorPtr(),         \
        pike::SourceLoc::Current());                                          \
  }                                                                           \
  lhs = std::move(PIKE_CONCAT(_pike_coassign_res_, __LINE__)).value()
