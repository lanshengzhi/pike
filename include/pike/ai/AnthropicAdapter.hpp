#pragma once

#include "pike/ai/HttpTransport.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ProviderAdapter.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

namespace pike::ai {

// Serializes an Inference Request into an Anthropic Messages API request
// payload (POST /v1/messages with "stream": true):
//   - InferenceRequest::system plus any kSystem messages fold into the
//     top-level "system" string (joined with blank lines).
//   - kUser serializes as a string-content message; kAssistant serializes
//     as ordered content blocks when ModelMessage::blocks is non-empty,
//     else as a string; kTool serializes as a user message carrying one
//     tool_result block (ModelMessage::tool_use_id is required).
//   - Thinking blocks are replayed only when they carry a provider
//     signature. Signature-less thinking (e.g. from a proxied stream) is
//     dropped so the next turn cannot fail with HTTP 400; a message left
//     with no replayable content at all fails with kInvalidArgument.
//   - "max_tokens" is required by Anthropic: SamplingParameters::max_tokens
//     when set, else kDefaultMaxTokens. Extended thinking is enabled only when
//     a non-off ThinkingLevel is present and max_tokens can exceed a valid
//     budget; a positive budget is used as-is, and when no explicit
//     max_tokens was supplied the default is raised to keep
//     budget < max_tokens. Anthropic requires temperature=1 with thinking, so
//     a configured temperature is omitted whenever thinking is emitted.
// ToolUseBlock::input_json is validated as a JSON object and embedded
// verbatim; structurally invalid requests fail with kInvalidArgument.
inline constexpr std::int32_t kDefaultMaxTokens = 4096;
inline constexpr std::int32_t kMinThinkingBudgetTokens = 1024;

// Conservative token budget for one unified level. Anthropic only exposes an
// enabled/disabled switch plus budget_tokens, so higher levels map to larger
// budgets. kOff returns 0.
[[nodiscard]] std::int32_t AnthropicThinkingBudget(
    ThinkingLevel level) noexcept;

[[nodiscard]] pike::Result<std::string> SerializeAnthropicRequest(
    const InferenceRequest& request);

// Live Anthropic Messages Provider Adapter. One Stream() call serializes the
// request, POSTs it through the shared HttpTransport (so PIKE_TRACE records
// the transfer when set), and pumps the reactor until the terminal outcome:
//   - HTTP 2xx: the body is parsed as SSE through SseParser +
//     AnthropicStreamDecoder; normalized events flow to on_event.
//   - HTTP non-2xx: the JSON error envelope classifies via
//     ClassifyAnthropicError with sys_or_http_code and any Retry-After
//     (delta-seconds or retry-after-ms header) attached.
//   - Mid-stream decoder failures propagate with partial_output_emitted
//     already set by the decoder.
// Consecutive kTool messages become consecutive user messages; the Anthropic
// API combines same-role neighbors, so payloads stay valid without merging.
class AnthropicAdapter final : public ProviderAdapter {
 public:
  struct Config {
    std::string api_key{};       // x-api-key header (required).
    std::string base_url{"https://api.anthropic.com"};  // Trailing '/' trimmed.
    std::string anthropic_version{"2023-06-01"};
    std::chrono::milliseconds total_timeout{std::chrono::milliseconds{300'000}};
    std::chrono::milliseconds idle_timeout{std::chrono::milliseconds{60'000}};
  };

  AnthropicAdapter(pike::EventLoop& loop, HttpTransport& transport,
                   Config config);

  [[nodiscard]] pike::Result<void> Stream(const InferenceRequest& request,
                                          EventCallback on_event) override;

  bool CancelActive() override;

 private:
  pike::EventLoop& loop_;
  HttpTransport& transport_;
  Config config_;
  std::optional<pike::OpId> active_op_{};
};

}  // namespace pike::ai
