#pragma once

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/support/HttpClient.hpp"

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace pike::ai {

// Native Anthropic Messages API (`/v1/messages`) streaming adapter with
// explicit `CachePlan` breakpoint injection (`cache_control`), extended
// thinking + cryptographic signature round-tripping, multimodal base64 images,
// and parallel `tool_use` / `tool_result` blocks (ADR-0001).
class AnthropicAdapter final : public ProviderAdapter {
 public:
  struct Config {
    std::string base_url{"https://api.anthropic.com"};
    std::string api_key{};
    bool require_api_key{true};
    std::string anthropic_version{"2023-06-01"};
    std::map<std::string, std::string> extra_headers{};
    std::optional<ModelPricing> pricing{};
    std::chrono::milliseconds connect_timeout{10'000};
    std::chrono::milliseconds total_timeout{300'000};
    std::chrono::milliseconds idle_timeout{120'000};
    std::size_t max_sse_buffer_bytes{SseParser::kDefaultMaxBufferBytes};
  };

  AnthropicAdapter(pike::HttpClient& http, Config config);
  ~AnthropicAdapter() override;

  AnthropicAdapter(const AnthropicAdapter&) = delete;
  AnthropicAdapter& operator=(const AnthropicAdapter&) = delete;
  AnthropicAdapter(AnthropicAdapter&&) noexcept;
  AnthropicAdapter& operator=(AnthropicAdapter&&) noexcept;

  // Deterministic wire-encoding seam exposed for unit tests.
  [[nodiscard]] static pike::Result<std::string> EncodeRequestJson(
      const InferenceRequest& request);

  [[nodiscard]] pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) override;

  bool Cancel(pike::OpId op) override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
