#include "pike/support/Result.hpp"

#include <utility>

namespace pike {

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

Error& Error::PushFrame(SourceLoc loc) & {
  frames.push_back(ErrorFrame{
      .file = loc.file != nullptr ? loc.file : "",
      .line = loc.line,
      .function = loc.FunctionName(),
      .context = {},
  });
  return *this;
}

Error&& Error::PushFrame(SourceLoc loc) && {
  PushFrame(loc);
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

ErrorBuilder::ErrorBuilder(Error err) noexcept : err_(std::move(err)) {}
ErrorBuilder::~ErrorBuilder() = default;
ErrorBuilder::ErrorBuilder(ErrorBuilder&&) noexcept = default;
ErrorBuilder& ErrorBuilder::operator=(ErrorBuilder&&) noexcept = default;

ErrorBuilder& ErrorBuilder::WithSysOrHttpCode(
    std::int64_t code_val) & noexcept {
  err_.sys_or_http_code = code_val;
  return *this;
}
ErrorBuilder&& ErrorBuilder::WithSysOrHttpCode(
    std::int64_t code_val) && noexcept {
  err_.sys_or_http_code = code_val;
  return std::move(*this);
}

ErrorBuilder& ErrorBuilder::WithRetryAfterMs(std::uint64_t ms) & noexcept {
  err_.retry_after_ms = ms;
  return *this;
}
ErrorBuilder&& ErrorBuilder::WithRetryAfterMs(std::uint64_t ms) && noexcept {
  err_.retry_after_ms = ms;
  return std::move(*this);
}

ErrorBuilder& ErrorBuilder::WithPartialOutputEmitted(bool emitted) & noexcept {
  err_.partial_output_emitted = emitted;
  return *this;
}
ErrorBuilder&& ErrorBuilder::WithPartialOutputEmitted(
    bool emitted) && noexcept {
  err_.partial_output_emitted = emitted;
  return std::move(*this);
}

ErrorBuilder::operator std::unexpected<Error>() && noexcept {
  return std::unexpected<Error>(std::move(err_));
}

ErrorBuilder::operator Error() && noexcept { return std::move(err_); }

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
  return ErrorBuilder(MakeError(code, std::move(message), loc));
}

ErrorBuilder Fail(ErrorCode code, const char* message, SourceLoc loc) {
  return ErrorBuilder(MakeError(code, message, loc));
}

std::string_view ErrorCodeName(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::kUnknown:
      return "Unknown";
    case ErrorCode::kInvalidArgument:
      return "InvalidArgument";
    case ErrorCode::kNotFound:
      return "NotFound";
    case ErrorCode::kAlreadyExists:
      return "AlreadyExists";
    case ErrorCode::kPermissionDenied:
      return "PermissionDenied";
    case ErrorCode::kIoError:
      return "IoError";
    case ErrorCode::kTimeout:
      return "Timeout";
    case ErrorCode::kCancelled:
      return "Cancelled";
    case ErrorCode::kParseError:
      return "ParseError";
    case ErrorCode::kInternal:
      return "Internal";
    case ErrorCode::kNetworkError:
      return "NetworkError";
    case ErrorCode::kRateLimited:
      return "RateLimited";
    case ErrorCode::kContextLengthExceeded:
      return "ContextLengthExceeded";
    case ErrorCode::kAuthError:
      return "AuthError";
    case ErrorCode::kUpstreamServerError:
      return "UpstreamServerError";
    case ErrorCode::kUpstreamBadRequest:
      return "UpstreamBadRequest";
    case ErrorCode::kProtocolError:
      return "ProtocolError";
    case ErrorCode::kSubprocessFailed:
      return "SubprocessFailed";
    case ErrorCode::kToolExecutionFailed:
      return "ToolExecutionFailed";
    case ErrorCode::kToolValidationFailed:
      return "ToolValidationFailed";
    case ErrorCode::kDatabaseError:
      return "DatabaseError";
    case ErrorCode::kRecursionLimitExceeded:
      return "RecursionLimitExceeded";
    case ErrorCode::kBusy:
      return "Busy";
  }
  return "Unknown";
}

ErrorCode ErrorCodeFromName(std::string_view name) noexcept {
  if (name == "Unknown") {
    return ErrorCode::kUnknown;
  }
  if (name == "InvalidArgument") {
    return ErrorCode::kInvalidArgument;
  }
  if (name == "NotFound") {
    return ErrorCode::kNotFound;
  }
  if (name == "AlreadyExists") {
    return ErrorCode::kAlreadyExists;
  }
  if (name == "PermissionDenied") {
    return ErrorCode::kPermissionDenied;
  }
  if (name == "IoError") {
    return ErrorCode::kIoError;
  }
  if (name == "Timeout") {
    return ErrorCode::kTimeout;
  }
  if (name == "Cancelled") {
    return ErrorCode::kCancelled;
  }
  if (name == "ParseError") {
    return ErrorCode::kParseError;
  }
  if (name == "Internal") {
    return ErrorCode::kInternal;
  }
  if (name == "NetworkError") {
    return ErrorCode::kNetworkError;
  }
  if (name == "RateLimited") {
    return ErrorCode::kRateLimited;
  }
  if (name == "ContextLengthExceeded") {
    return ErrorCode::kContextLengthExceeded;
  }
  if (name == "AuthError") {
    return ErrorCode::kAuthError;
  }
  if (name == "UpstreamServerError") {
    return ErrorCode::kUpstreamServerError;
  }
  if (name == "UpstreamBadRequest") {
    return ErrorCode::kUpstreamBadRequest;
  }
  if (name == "ProtocolError") {
    return ErrorCode::kProtocolError;
  }
  if (name == "SubprocessFailed") {
    return ErrorCode::kSubprocessFailed;
  }
  if (name == "ToolExecutionFailed") {
    return ErrorCode::kToolExecutionFailed;
  }
  if (name == "ToolValidationFailed") {
    return ErrorCode::kToolValidationFailed;
  }
  if (name == "DatabaseError") {
    return ErrorCode::kDatabaseError;
  }
  if (name == "RecursionLimitExceeded") {
    return ErrorCode::kRecursionLimitExceeded;
  }
  if (name == "Busy") {
    return ErrorCode::kBusy;
  }
  return ErrorCode::kUnknown;
}

std::string FormatError(const Error& err) { return err.Format(); }

}  // namespace pike
