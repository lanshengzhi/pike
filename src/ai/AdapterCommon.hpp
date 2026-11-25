#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"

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

// Looks up pricing for `model` in the built-in catalog when available.
[[nodiscard]] std::optional<ModelPricing> LookupBuiltinPricing(
    std::string_view provider, std::string_view model_id);

// Shared HTTP SSE stream lifecycle tracker for native provider adapters:
// manages active OpId tracking, response status/error body buffering,
// Retry-After extraction, SseParser feeding, partial_output_emitted tagging,
// and clean destructor/explicit cancellation.
class ActiveHttpStreams {
 public:
  explicit ActiveHttpStreams(pike::HttpClient& http) noexcept : http_(http) {}
  ~ActiveHttpStreams() { (void)CancelAll(); }

  ActiveHttpStreams(const ActiveHttpStreams&) = delete;
  ActiveHttpStreams& operator=(const ActiveHttpStreams&) = delete;
  ActiveHttpStreams(ActiveHttpStreams&&) = delete;
  ActiveHttpStreams& operator=(ActiveHttpStreams&&) = delete;

  using FeedEventFn =
      std::move_only_function<pike::Status(const SseParser::Event&)>;
  using FinalizeFn = std::move_only_function<pike::Status()>;

  [[nodiscard]] pike::Result<pike::OpId> StartSseStream(
      pike::HttpRequest request, std::string provider_name,
      ProviderAdapter::EventCallback on_event, FeedEventFn feed_sse_event,
      FinalizeFn on_eof, ProviderAdapter::CompletionCallback on_complete,
      std::size_t max_sse_buffer_bytes = SseParser::kDefaultMaxBufferBytes);

  bool Cancel(pike::OpId op) noexcept;
  bool CancelAll() noexcept;

 private:
  pike::HttpClient& http_;
  std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
  std::unordered_set<pike::OpId> active_ops_{};
};

}  // namespace pike::ai::detail
