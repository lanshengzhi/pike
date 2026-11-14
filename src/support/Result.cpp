#include "pike/support/Result.hpp"

#include <format>
#include <utility>

namespace pike {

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

Error& Error::PushFrame(std::source_location loc, std::string ctx) & {
  frames.push_back(ErrorFrame{
      .file = loc.file_name(),
      .line = loc.line(),
      .function = loc.function_name(),
      .context = std::move(ctx),
  });
  return *this;
}

Error&& Error::PushFrame(std::source_location loc, std::string ctx) && {
  PushFrame(loc, std::move(ctx));
  return std::move(*this);
}

std::string Error::Format() const {
  std::string out =
      std::format("Error[{}] (sys_or_http={}", ErrorCodeName(code), sys_or_http_code);
  if (retry_after_ms > 0) {
    out += std::format(", retry_after_ms={}", retry_after_ms);
  }
  if (partial_output_emitted) {
    out += ", partial_output=true";
  }
  out += "): ";
  out += message;

  for (std::size_t i = 0; i < frames.size(); ++i) {
    const auto& f = frames[i];
    out += std::format("\n  #{} {}:{} ({})", i, f.file, f.line, f.function);
    if (!f.context.empty()) {
      out += ": ";
      out += f.context;
    }
  }
  return out;
}

Error MakeError(ErrorCode code, std::string message, std::source_location loc) {
  Error err;
  err.code = code;
  err.message = std::move(message);
  err.PushFrame(loc);
  return err;
}

ErrorBuilder Fail(ErrorCode code, std::string message, std::source_location loc) {
  return ErrorBuilder(MakeError(code, std::move(message), loc));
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
    case ErrorCode::kSandboxMemoryLimit:
      return "SandboxMemoryLimit";
    case ErrorCode::kSandboxTimeout:
      return "SandboxTimeout";
    case ErrorCode::kDatabaseError:
      return "DatabaseError";
    case ErrorCode::kRecursionLimitExceeded:
      return "RecursionLimitExceeded";
  }
  return "Unknown";
}

std::string FormatError(const Error& err) { return err.Format(); }

}  // namespace pike
