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
  constexpr std::array<KnownError, 21> kKnown{{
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
  }};
  if (error.GetString("code") == "context_length_exceeded") {
    for (const auto key : {"type", "status"}) {
      const auto category = error.GetString(key).value_or("");
      if (!category.empty() && category != "context_length_exceeded" &&
          category != "invalid_request_error" &&
          category != "invalid_request" && category != "bad_request" &&
          category != "INVALID_ARGUMENT") {
        return {{}, fallback};
      }
    }
    return {"context_length_exceeded", ErrorCode::kContextLengthExceeded};
  }
  for (const auto key : {"code", "type", "status"}) {
    const auto value = error.GetString(key);
    if (!value) continue;
    for (const auto& entry : kKnown) {
      if (EqualsIgnoreCaseAscii(*value, entry.name)) return entry;
    }
  }
  return {{}, fallback};
}

// Generate's existing HTTP 400 fallback needs a choice of input to retry.
// Keep the provider's prose local and never put it in the diagnostic.
Error::RejectedInput InferRejectedInput(json::View error) {
  constexpr std::array<std::string_view, 11> kMedia = {"image",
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
  constexpr std::array<std::string_view, 9> kSchema = {
      "response_format",  "output_config",         "responsejsonschema",
      "responsemimetype", "text.format",           "structured output",
      "schema",           "unsupported parameter", "unknown field"};
  const auto message = ToLowerAscii(error.GetString("message").value_or(""));
  const auto matches = [&](std::string_view hint) {
    return message.contains(hint);
  };
  if (std::ranges::any_of(kMedia, matches)) return Error::RejectedInput::kMedia;
  if (std::ranges::any_of(kSchema, matches))
    return Error::RejectedInput::kSchema;
  return Error::RejectedInput::kUnknown;
}

Error Describe(std::string_view stage, KnownError known) {
  std::string message = "Gateway ";
  message += stage;
  message += " ";
  message += ErrorCodeName(known.category);
  if (!known.name.empty()) message += " (" + std::string{known.name} + ")";
  return MakeError(known.category, std::move(message));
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
    const auto [end, ec] =
        std::from_chars(text.data(), text.data() + text.size(), ms);
    if (ec == std::errc{} && end == text.end() && ms <= max_ms) return ms;
  }
  if (const auto header = FindHttpHeader(headers, "retry-after")) {
    const auto text = TrimAscii(*header);
    double seconds = 0;
    const auto [end, ec] =
        std::from_chars(text.data(), text.data() + text.size(), seconds,
                        std::chars_format::fixed);
    const double ms = std::ceil(seconds * 1000.0);
    if (ec == std::errc{} && end == text.end() && ms > 0 &&
        ms < static_cast<double>(max_ms)) {
      return static_cast<std::uint64_t>(ms);
    }
  }
  return 0;
}

void AddGatewayResponseFacts(Error& error, long status,
                             std::uint64_t retry_after_ms) {
  if (status >= 100 && status < 600) {
    error.message += " (HTTP " + std::to_string(status) + ")";
    if (status >= 400) error.sys_or_http_code = status;
  }
  if (retry_after_ms > 0 && error.retry_after_ms == 0) {
    error.retry_after_ms = retry_after_ms;
    error.message += " retry after " + std::to_string(retry_after_ms) + " ms";
  }
}

Error GatewayHttpError(GatewayStage stage, long status, json::View payload) {
  const auto error = ErrorObject(payload);
  auto known = Recognize(error, ErrorCode::kInvalidArgument);
  const bool inference = stage != GatewayStage::kDiscovery;
  if (status == 413 && known.category != ErrorCode::kContextLengthExceeded) {
    known.category = ErrorCode::kUpstreamBadRequest;
  } else if (status == 401 || status == 403 ||
             known.category == ErrorCode::kAuthError) {
    known.category = ErrorCode::kAuthError;
  } else if (status == 429 || status == 529 ||
             known.category == ErrorCode::kRateLimited) {
    known.category = ErrorCode::kRateLimited;
  } else if (status >= 500) {
    known.category = ErrorCode::kUpstreamServerError;
  } else if (status >= 400 &&
             known.category == ErrorCode::kUpstreamBadRequest) {
    // An HTTP quota failure must not enable Generate's stream fallback.
    known.category = ErrorCode::kInvalidArgument;
  }
  auto result = Describe(inference ? "inference" : "Model Discovery", known);
  if (inference && status == 400)
    result.rejected_input = InferRejectedInput(error);
  return result;
}

Error GatewayStreamError(json::View error, ErrorCode fallback) {
  auto known = Recognize(error, fallback);
  if (fallback == ErrorCode::kUpstreamBadRequest &&
      (known.category == ErrorCode::kInvalidArgument ||
       known.category == ErrorCode::kNotFound)) {
    known.category = fallback;
  }
  auto result = Describe("stream", known);
  if (result.code == ErrorCode::kUpstreamBadRequest) {
    result.rejected_input = InferRejectedInput(error);
  }
  return result;
}

}  // namespace pike::ai::proto_detail
