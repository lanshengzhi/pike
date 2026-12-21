#include "pike/support/Result.hpp"

#include <array>
#include <cstddef>
#include <utility>

namespace pike {
namespace {

struct ErrorCodeEntry {
  ErrorCode code;
  std::string_view name;
};

constexpr std::array<ErrorCodeEntry, 24> kErrorCodeTable{{
    {ErrorCode::kUnknown, "Unknown"},
    {ErrorCode::kInvalidArgument, "InvalidArgument"},
    {ErrorCode::kNotFound, "NotFound"},
    {ErrorCode::kAlreadyExists, "AlreadyExists"},
    {ErrorCode::kPermissionDenied, "PermissionDenied"},
    {ErrorCode::kIoError, "IoError"},
    {ErrorCode::kTimeout, "Timeout"},
    {ErrorCode::kCancelled, "Cancelled"},
    {ErrorCode::kParseError, "ParseError"},
    {ErrorCode::kInternal, "Internal"},
    {ErrorCode::kNetworkError, "NetworkError"},
    {ErrorCode::kRateLimited, "RateLimited"},
    {ErrorCode::kContextLengthExceeded, "ContextLengthExceeded"},
    {ErrorCode::kAuthError, "AuthError"},
    {ErrorCode::kUpstreamServerError, "UpstreamServerError"},
    {ErrorCode::kUpstreamBadRequest, "UpstreamBadRequest"},
    {ErrorCode::kProtocolError, "ProtocolError"},
    {ErrorCode::kSubprocessFailed, "SubprocessFailed"},
    {ErrorCode::kToolExecutionFailed, "ToolExecutionFailed"},
    {ErrorCode::kToolValidationFailed, "ToolValidationFailed"},
    {ErrorCode::kDatabaseError, "DatabaseError"},
    {ErrorCode::kRecursionLimitExceeded, "RecursionLimitExceeded"},
    {ErrorCode::kBusy, "Busy"},
    {ErrorCode::kValidationError, "ValidationError"},
}};

static_assert(
    [] {
      for (std::size_t i = 0; i < kErrorCodeTable.size(); ++i) {
        if (static_cast<std::size_t>(kErrorCodeTable[i].code) != i) {
          return false;
        }
      }
      return kErrorCodeTable.back().code == ErrorCode::kValidationError;
    }(),
    "kErrorCodeTable must stay aligned with ErrorCode enum values");

}  // namespace

Error::Error() noexcept = default;
Error::~Error() = default;
Error::Error(const Error&) = default;
Error& Error::operator=(const Error&) = default;
Error::Error(Error&&) noexcept = default;
Error& Error::operator=(Error&&) noexcept = default;

Error& Error::WithSysOrHttpCode(std::int64_t code_val) & noexcept {
  sys_or_http_code = code_val;
  return *this;
}
Error&& Error::WithSysOrHttpCode(std::int64_t code_val) && noexcept {
  sys_or_http_code = code_val;
  return std::move(*this);
}

Error& Error::WithRetryAfterMs(std::uint64_t ms) & noexcept {
  retry_after_ms = ms;
  return *this;
}
Error&& Error::WithRetryAfterMs(std::uint64_t ms) && noexcept {
  retry_after_ms = ms;
  return std::move(*this);
}

Error& Error::WithPartialOutputEmitted(bool emitted) & noexcept {
  partial_output_emitted = emitted;
  return *this;
}
Error&& Error::WithPartialOutputEmitted(bool emitted) && noexcept {
  partial_output_emitted = emitted;
  return std::move(*this);
}

Error& Error::PushFrame(SourceLoc loc) & { return PushFrame(loc, {}); }

Error&& Error::PushFrame(SourceLoc loc) && {
  PushFrame(loc, {});
  return std::move(*this);
}

Error& Error::PushFrame(SourceLoc loc, std::string ctx) & {
  frames.push_back(ErrorFrame{
      .file = loc.file != nullptr ? loc.file : "",
      .line = loc.line,
      .function = loc.FunctionName(),
      .context = std::move(ctx),
  });
  return *this;
}

Error&& Error::PushFrame(SourceLoc loc, std::string ctx) && {
  PushFrame(loc, std::move(ctx));
  return std::move(*this);
}

std::string Error::Format() const {
  std::string out = "Error[";
  out += ErrorCodeName(code);
  out += "] (sys_or_http=";
  out += std::to_string(sys_or_http_code);
  if (retry_after_ms > 0) {
    out += ", retry_after_ms=";
    out += std::to_string(retry_after_ms);
  }
  if (partial_output_emitted) {
    out += ", partial_output=true";
  }
  out += "): ";
  out += message;

  for (std::size_t i = 0; i < frames.size(); ++i) {
    const auto& f = frames[i];
    out += "\n  #";
    out += std::to_string(i);
    out += ' ';
    out += f.file;
    out += ':';
    out += std::to_string(f.line);
    if (!f.function.empty()) {
      out += " (";
      out += f.function;
      out += ')';
    }
    if (!f.context.empty()) {
      out += ": ";
      out += f.context;
    }
  }
  return out;
}

namespace detail {

Error* BoxNewError(Error&& err) {
  return std::make_unique<Error>(std::move(err)).release();
}

Error* BoxCopyError(const Error& err) {
  return std::make_unique<Error>(err).release();
}

Error* BoxCloneError(const Error* err) {
  return err != nullptr ? std::make_unique<Error>(*err).release() : nullptr;
}

void BoxDeleteError(Error* err) noexcept {
  std::unique_ptr<Error> owner{err};
  owner.reset();
}

BoxedError PropagateBoxedError(Error* err, SourceLoc loc) {
  if (err != nullptr) {
    err->PushFrame(loc);
  }
  return BoxedError{err};
}

}  // namespace detail

ErrorBuilder::ErrorBuilder(Error err)
    : err_(detail::BoxNewError(std::move(err))) {}
ErrorBuilder::ErrorBuilder(detail::BoxedError boxed) noexcept
    : err_(boxed.ptr) {}
ErrorBuilder::~ErrorBuilder() {
  if (err_ != nullptr) {
    detail::BoxDeleteError(err_);
  }
}
ErrorBuilder::ErrorBuilder(ErrorBuilder&& other) noexcept
    : err_(std::exchange(other.err_, nullptr)) {}
ErrorBuilder& ErrorBuilder::operator=(ErrorBuilder&& other) noexcept {
  if (this != &other) {
    if (err_ != nullptr) {
      detail::BoxDeleteError(err_);
    }
    err_ = std::exchange(other.err_, nullptr);
  }
  return *this;
}

ErrorBuilder& ErrorBuilder::WithSysOrHttpCode(
    std::int64_t code_val) & noexcept {
  if (err_ != nullptr) {
    err_->sys_or_http_code = code_val;
  }
  return *this;
}
ErrorBuilder&& ErrorBuilder::WithSysOrHttpCode(
    std::int64_t code_val) && noexcept {
  if (err_ != nullptr) {
    err_->sys_or_http_code = code_val;
  }
  return std::move(*this);
}

ErrorBuilder& ErrorBuilder::WithRetryAfterMs(std::uint64_t ms) & noexcept {
  if (err_ != nullptr) {
    err_->retry_after_ms = ms;
  }
  return *this;
}
ErrorBuilder&& ErrorBuilder::WithRetryAfterMs(std::uint64_t ms) && noexcept {
  if (err_ != nullptr) {
    err_->retry_after_ms = ms;
  }
  return std::move(*this);
}

ErrorBuilder& ErrorBuilder::WithPartialOutputEmitted(bool emitted) & noexcept {
  if (err_ != nullptr) {
    err_->partial_output_emitted = emitted;
  }
  return *this;
}
ErrorBuilder&& ErrorBuilder::WithPartialOutputEmitted(
    bool emitted) && noexcept {
  if (err_ != nullptr) {
    err_->partial_output_emitted = emitted;
  }
  return std::move(*this);
}

ErrorBuilder::operator detail::BoxedError() && noexcept {
  return detail::BoxedError{std::exchange(err_, nullptr)};
}

ErrorBuilder::operator std::unexpected<Error>() && noexcept {
  return std::unexpected<Error>(std::move(*this).operator Error());
}

ErrorBuilder::operator Error() && noexcept {
  Error out;
  if (err_ != nullptr) {
    out = std::move(*err_);
    detail::BoxDeleteError(std::exchange(err_, nullptr));
  }
  return out;
}

Error MakeError(ErrorCode code, std::string message, SourceLoc loc) {
  Error err;
  err.code = code;
  err.message = std::move(message);
  err.PushFrame(loc);
  return err;
}

Error MakeError(ErrorCode code, const char* message, SourceLoc loc) {
  return MakeError(code, std::string(message != nullptr ? message : ""), loc);
}

ErrorBuilder Fail(ErrorCode code, std::string message, SourceLoc loc) {
  auto err = std::make_unique<Error>();
  err->code = code;
  err->message = std::move(message);
  err->PushFrame(loc);
  return ErrorBuilder(detail::BoxedError{err.release()});
}

ErrorBuilder Fail(ErrorCode code, const char* message, SourceLoc loc) {
  return Fail(code, std::string(message != nullptr ? message : ""), loc);
}

std::string_view ErrorCodeName(ErrorCode code) noexcept {
  const auto index = static_cast<std::size_t>(code);
  return index < kErrorCodeTable.size() ? kErrorCodeTable[index].name
                                        : "Unknown";
}

ErrorCode ErrorCodeFromName(std::string_view name) noexcept {
  for (const ErrorCodeEntry& entry : kErrorCodeTable) {
    if (entry.name == name) {
      return entry.code;
    }
  }
  return ErrorCode::kUnknown;
}

std::string FormatError(const Error& err) { return err.Format(); }

}  // namespace pike
