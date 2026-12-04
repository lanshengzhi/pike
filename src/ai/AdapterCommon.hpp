#pragma once

#include "InternalProviderAdapter.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/SseParser.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::ai::detail {

enum class AuthHeaderStyle : std::uint8_t {
  kRaw = 0,
  kBearer,
};

// Single source of truth for per-protocol wire defaults shared by all four
// native Provider Adapters and CatalogParser.
struct ProtocolSpec {
  ProviderProtocol protocol{ProviderProtocol::kOpenAiChatCompletions};
  std::string_view display_name{};
  std::string_view default_base_url{};
  std::string_view version_prefix{};
  std::string_view stream_path{};
  std::string_view models_path{};
  std::string_view auth_header_name{};
  AuthHeaderStyle auth_style{AuthHeaderStyle::kBearer};
  std::string_view default_api_version_header{};
  std::string_view default_api_version_value{};
  std::string_view missing_key_error{};
};

inline constexpr std::array<ProtocolSpec, 4> kProtocolSpecs = {{
    {
        .protocol = ProviderProtocol::kAnthropicMessages,
        .display_name = "Anthropic",
        .default_base_url = "https://api.anthropic.com",
        .version_prefix = "/v1",
        .stream_path = "/messages",
        .models_path = "/models",
        .auth_header_name = "x-api-key",
        .auth_style = AuthHeaderStyle::kRaw,
        .default_api_version_header = "anthropic-version",
        .default_api_version_value = "2023-06-01",
        .missing_key_error =
            "Missing Anthropic API key: set ANTHROPIC_API_KEY or configure "
            "providers.anthropic.api_key_env in config.json",
    },
    {
        .protocol = ProviderProtocol::kOpenAiResponses,
        .display_name = "OpenAI",
        .default_base_url = "https://api.openai.com",
        .version_prefix = "/v1",
        .stream_path = "/responses",
        .models_path = "/models",
        .auth_header_name = "authorization",
        .auth_style = AuthHeaderStyle::kBearer,
        .missing_key_error =
            "Missing OpenAI API key: set OPENAI_API_KEY or configure "
            "providers.openai.api_key_env in config.json",
    },
    {
        .protocol = ProviderProtocol::kGeminiGenerateContent,
        .display_name = "Gemini",
        .default_base_url = "https://generativelanguage.googleapis.com",
        .version_prefix = "/v1beta",
        .stream_path = "",
        .models_path = "/models",
        .auth_header_name = "x-goog-api-key",
        .auth_style = AuthHeaderStyle::kRaw,
        .missing_key_error =
            "Missing Gemini API key: set GEMINI_API_KEY or GOOGLE_API_KEY, or "
            "configure providers.gemini.api_key_env in config.json",
    },
    {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .display_name = "",
        .default_base_url = "https://openrouter.ai/api/v1",
        .version_prefix = "/v1",
        .stream_path = "/chat/completions",
        .models_path = "/models",
        .auth_header_name = "authorization",
        .auth_style = AuthHeaderStyle::kBearer,
        .missing_key_error = "",
    },
}};

[[nodiscard]] inline constexpr const ProtocolSpec& ProtocolSpecFor(
    ProviderProtocol protocol) noexcept {
  for (const ProtocolSpec& spec : kProtocolSpecs) {
    if (spec.protocol == protocol) {
      return spec;
    }
  }
  return kProtocolSpecs.back();
}

[[nodiscard]] inline std::string FormatProtocolAuthValue(
    const ProtocolSpec& spec, std::string_view api_key) {
  if (api_key.empty()) {
    return {};
  }
  return spec.auth_style == AuthHeaderStyle::kBearer
             ? ("Bearer " + std::string{api_key})
             : std::string{api_key};
}

[[nodiscard]] std::string StripTrailingSlashes(std::string_view url);

// Builds `{base}{version_prefix}{endpoint_path}`, avoiding duplicate
// `version_prefix` when `base_url` already ends with `version_prefix` (e.g.
// both `https://api.openai.com` and `https://api.openai.com/v1` resolve to
// `.../v1/responses`).
[[nodiscard]] std::string BuildEndpointUrl(std::string_view base_url,
                                           std::string_view default_base,
                                           std::string_view version_prefix,
                                           std::string_view endpoint_path);

// Strips a leading `<provider>/` prefix when `model` is qualified, leaving
// nested slashes intact for aggregator routes when `provider_prefix` doesn't
// match.
[[nodiscard]] std::string StripProviderPrefix(std::string_view model,
                                              std::string_view provider_prefix);

// Extracts Retry-After / retry-after-ms header duration in milliseconds.
[[nodiscard]] std::uint64_t ParseRetryAfterMs(
    std::span<const pike::HttpHeader> headers) noexcept;

// Classifies an HTTP non-2xx or JSON error envelope into Pike's typed
// ErrorCode taxonomy (kAuthError, kRateLimited, kContextLengthExceeded,
// kUpstreamServerError, kInvalidArgument).
[[nodiscard]] pike::Error ClassifyProviderError(long http_status,
                                                std::string_view body,
                                                std::uint64_t retry_after_ms,
                                                std::string_view provider_name);

// Classifies a streaming JSON error object (`type` / `code` / `message`).
[[nodiscard]] pike::Error ClassifyStreamErrorFields(
    std::string_view type_or_code, std::string_view message,
    std::string_view provider_name);

// Populates cost fields on `usage` from `pricing` when `usage.total_cost` was
// not supplied directly by the upstream endpoint.
void ApplyPricingFallback(TokenUsage& usage,
                          const std::optional<ModelPricing>& pricing) noexcept;

// Shared HTTP SSE stream lifecycle tracker for native provider adapters:
// manages active OpId tracking, response status/error body buffering,
// Retry-After extraction, SseParser feeding, partial_output_emitted tagging,
// and clean destructor/explicit cancellation.
class ActiveHttpStreams {
 public:
  explicit ActiveHttpStreams(pike::HttpClient& http) noexcept : http_(http) {}
  ~ActiveHttpStreams() {
    lifetime_.Invalidate();
    (void)CancelAll();
  }

  ActiveHttpStreams(const ActiveHttpStreams&) = delete;
  ActiveHttpStreams& operator=(const ActiveHttpStreams&) = delete;
  ActiveHttpStreams(ActiveHttpStreams&&) = delete;
  ActiveHttpStreams& operator=(ActiveHttpStreams&&) = delete;

  using FeedEventFn =
      std::move_only_function<pike::Status(const pike::SseParser::Event&)>;
  using FinalizeFn = std::move_only_function<pike::Status()>;

  [[nodiscard]] pike::Result<pike::OpId> StartSseStream(
      pike::HttpRequest request, std::string provider_name,
      FeedEventFn feed_sse_event, FinalizeFn on_eof,
      StreamCompletionCallback on_complete,
      std::size_t max_sse_buffer_bytes =
          pike::SseParser::kDefaultMaxBufferBytes);

  bool Cancel(pike::OpId op) noexcept;
  bool CancelAll() noexcept;

 private:
  pike::HttpClient& http_;
  pike::LifetimeOwner<ActiveHttpStreams> lifetime_{this};
  std::unordered_set<pike::OpId> active_ops_{};
};

}  // namespace pike::ai::detail
