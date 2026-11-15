#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <string_view>

#include "pike/ai/HttpTransport.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

namespace pike::ai {

// Conservative mapping from the unified level to the Chat Completions
// `reasoning_effort` enum. kOff yields an empty view (omit the field);
// xhigh/max lower to "high" because Chat Completions has no higher value.
[[nodiscard]] std::string_view OpenAiReasoningEffort(
    ThinkingLevel level) noexcept;

// Provider Adapter for OpenAI-compatible Chat Completions endpoints: direct
// (api.openai.com, vLLM, OpenRouter, ...) or a Local LLM Router such as
// Magpie. Streams POST {base_url}/chat/completions with "stream": true and
// normalizes the SSE chunk flow through the real SseParser +
// OpenAiStreamDecoder (text, reasoning, and reassembled tool calls).
//
// Session Affinity: when the endpoint is a router and `session_affinity` is
// non-empty, every request carries the stable correlation header
// `X-Magpie-Session: <session_affinity>` so upstream caches and stateful
// routes recognize turns of the same session. Direct endpoints never attach
// it.
//
// Failure mapping is fully typed (no downstream regex): canonical
// {"error": {...}} bodies classify by error.code; remaining HTTP statuses
// map 401/403 -> kAuthError, 429 -> kRateLimited (with Retry-After parsed
// into retry_after_ms), 400 -> kUpstreamBadRequest (bodies refine it to
// kContextLengthExceeded), 5xx -> kUpstreamServerError. Every terminal
// failure carries sys_or_http_code and partial_output_emitted.
//
// All transfers run on the reactor thread via HttpTransport (which activates
// PIKE_TRACE automatically); Stream() is synchronous and pumps the reactor
// with EventLoop::RunUntil, so it may be called from host code or nested
// inside reactor callbacks.
class OpenAiCompatAdapter final : public ProviderAdapter {
 public:
  struct Config {
    // e.g. "http://127.0.0.1:3425/v1"; a trailing slash is tolerated.
    std::string base_url{};
    std::string api_key{};  // empty -> no Authorization header
    bool router{false};
    std::string session_affinity{};
    std::chrono::milliseconds total_timeout{60'000};
    // SSE stall guard: abort when fewer than 1 byte/s flow for this long.
    std::chrono::milliseconds idle_timeout{30'000};
  };

  [[nodiscard]] static pike::Result<OpenAiCompatAdapter> Create(
      pike::EventLoop& loop, Config config);

  // Creates an adapter that shares a caller-owned transport. The transport
  // must outlive the adapter. The Model Runtime uses this overload so all
  // live endpoints (and MCP HTTP clients) share one PIKE_TRACE stream.
  [[nodiscard]] static pike::Result<OpenAiCompatAdapter> Create(
      pike::EventLoop& loop, HttpTransport& transport, Config config);

  ~OpenAiCompatAdapter() override;
  OpenAiCompatAdapter(const OpenAiCompatAdapter&) = delete;
  OpenAiCompatAdapter& operator=(const OpenAiCompatAdapter&) = delete;
  OpenAiCompatAdapter(OpenAiCompatAdapter&& other) noexcept;
  OpenAiCompatAdapter& operator=(OpenAiCompatAdapter&& other) noexcept;

  [[nodiscard]] pike::Result<void> Stream(
      const InferenceRequest& request, EventCallback on_event) override;

  bool CancelActive() override;
  void SetSessionAffinity(std::string_view session_id) override;

  // True exactly when PIKE_TRACE was set and writable at Create() time.
  [[nodiscard]] bool Tracing() const noexcept;

 private:
  OpenAiCompatAdapter() = default;

  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
