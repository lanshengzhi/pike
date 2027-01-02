#include "GatewayErrors.hpp"

#include "pike/support/EventLoop.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <string>
#include <system_error>
#include <utility>

namespace pike::ai::proto_detail {
namespace {

struct KnownError {
  std::string_view name;
  ErrorCode category;
};

// Only these literals can cross the diagnostic boundary. In particular, an
// identifier-shaped string or a substring match is not proof of a safe code.
KnownError Recognize(json::View error, ErrorCode fallback) {
  constexpr KnownError known[] = {
      {"context_length_exceeded", ErrorCode::kContextLengthExceeded},
      {"invalid_api_key", ErrorCode::kAuthError},
      {"authentication_error", ErrorCode::kAuthError},
      {"permission_error", ErrorCode::kAuthError},
      {"permission_denied", ErrorCode::kAuthError},
      {"unauthenticated", ErrorCode::kAuthError},
      {"rate_limit_exceeded", ErrorCode::kRateLimited},
      {"rate_limit_error", ErrorCode::kRateLimited},
      {"slow_down", ErrorCode::kRateLimited},
      {"overloaded_error", ErrorCode::kRateLimited},
      {"resource_exhausted", ErrorCode::kRateLimited},
      {"too_many_requests", ErrorCode::kRateLimited},
      {"insufficient_quota", ErrorCode::kUpstreamBadRequest},
      {"credit_balance_exhausted", ErrorCode::kUpstreamBadRequest},
      {"invalid_request_error", ErrorCode::kInvalidArgument},
      {"model_not_found", ErrorCode::kNotFound},
      {"unsupported_parameter", ErrorCode::kInvalidArgument},
      {"unsupported_value", ErrorCode::kInvalidArgument},
      {"invalid_argument", ErrorCode::kInvalidArgument},
      {"bad_request", ErrorCode::kInvalidArgument},
      {"server_error", ErrorCode::kUpstreamServerError},
      {"api_error", ErrorCode::kUpstreamServerError},
  };
  for (const auto key : {"code", "type", "status"}) {
    const auto value = error.GetString(key);
    if (!value) continue;
    for (const auto& entry : known) {
      if (EqualsIgnoreCaseAscii(*value, entry.name)) return entry;
    }
  }
  return {{}, fallback};
}

// Generate's existing HTTP 400 fallback needs a choice of input to retry.
// Keep the provider's prose local and never put it in the diagnostic.
Error::RejectedInput RejectedInput(json::View error) {
  constexpr std::string_view media[] = {"image",
                                        "vision",
                                        "pdf",
                                        "document",
                                        "input_file",
                                        "file_data",
                                        "multimodal",
                                        "media_type",
                                        "inline_data",
                                        "inlinedata",
                                        "unsupported content"};
  constexpr std::string_view schema[] = {
      "response_format",  "output_config",         "responsejsonschema",
      "responsemimetype", "text.format",           "structured output",
      "schema",           "unsupported parameter", "unknown field"};
  const auto message = ToLowerAscii(error.GetString("message").value_or(""));
  const auto matches = [&](std::string_view hint) {
    return message.contains(hint);
  };
  if (std::ranges::any_of(media, matches)) return Error::RejectedInput::kMedia;
  if (std::ranges::any_of(schema, matches))
    return Error::RejectedInput::kSchema;
  return Error::RejectedInput::kUnknown;
}

Error Describe(std::string_view stage, KnownError known, long status,
               std::uint64_t retry_after_ms) {
  std::string message = "Gateway ";
  message += stage;
  if (status != 0) message += " HTTP " + std::to_string(status);
  message += " ";
  message += ErrorCodeName(known.category);
  if (!known.name.empty()) message += " (" + std::string{known.name} + ")";
  if (retry_after_ms > 0) {
    message += " retry after " + std::to_string(retry_after_ms) + " ms";
  }
  return MakeError(known.category, std::move(message))
      .WithSysOrHttpCode(status)
      .WithRetryAfterMs(retry_after_ms);
}

json::View ErrorObject(json::View root) {
  if (root.IsArray() && root.Size() > 0) root = root.At(0);
  if (!root.IsObject()) return {};
  const auto nested = root.Find("error");
  return nested.IsObject() ? nested : root;
}

}  // namespace

std::uint64_t ParseRetryAfterMs(std::span<const HttpHeader> headers) noexcept {
  const auto max_ms = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          EventLoop::Deadline::max() - EventLoop::Now())
          .count());
  if (const auto header = FindHttpHeader(headers, "retry-after-ms")) {
    const auto text = TrimAscii(*header);
    std::uint64_t ms = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.end(), ms);
    if (ec == std::errc{} && end == text.end() && ms <= max_ms) return ms;
  }
  if (const auto header = FindHttpHeader(headers, "retry-after")) {
    const auto text = TrimAscii(*header);
    double seconds = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.end(), seconds,
                                           std::chars_format::fixed);
    const double ms = std::ceil(seconds * 1000.0);
    if (ec == std::errc{} && end == text.end() && ms > 0 &&
        ms < static_cast<double>(max_ms)) {
      return static_cast<std::uint64_t>(ms);
    }
  }
  return 0;
}

Error GatewayHttpError(std::string_view stage, long status,
                       std::string_view body, std::uint64_t retry_after_ms) {
  const auto doc = json::ParseDoc(body);
  const auto error = doc ? ErrorObject(doc->Root()) : json::View{};
  auto known = Recognize(error, ErrorCode::kInvalidArgument);
  if (status == 401 || status == 403) {
    known.category = ErrorCode::kAuthError;
  } else if (status == 429 || status == 529) {
    known.category = ErrorCode::kRateLimited;
  } else if (status == 413) {
    known.category = ErrorCode::kContextLengthExceeded;
  } else if (status >= 500) {
    known.category = ErrorCode::kUpstreamServerError;
  } else if (stage == "inference" && known.name == "invalid_request_error" &&
             error.GetString("message").value_or("").starts_with(
                 "prompt is too long:")) {
    // Legacy Anthropic requests use this form for context overflow.
    known.category = ErrorCode::kContextLengthExceeded;
  }
  auto result = Describe(stage, known, status, retry_after_ms);
  if (stage == "inference" && status == 400)
    result.rejected_input = RejectedInput(error);
  return result;
}

Error GatewayStreamError(json::View error, ErrorCode fallback) {
  auto result = Describe("stream", Recognize(error, fallback), 0, 0);
  if (result.code == ErrorCode::kUpstreamBadRequest) {
    result.rejected_input = RejectedInput(error);
  }
  return result;
}

}  // namespace pike::ai::proto_detail
