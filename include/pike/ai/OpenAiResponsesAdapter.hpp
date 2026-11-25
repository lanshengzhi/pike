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

// Native OpenAI Responses API (`/v1/responses`) stateless streaming adapter
// (`store: false`, `include: ["reasoning.encrypted_content"]`,
// `prompt_cache_key` routing, `encrypted_content` signature replay, multimodal
// `input_image`, and structured `function_call` / `function_call_output` items)
// (ADR-0001).
class OpenAiResponsesAdapter final : public ProviderAdapter {
 public:
  struct Config {
    std::string base_url{"https://api.openai.com"};
    std::string api_key{};
    std::map<std::string, std::string> extra_headers{};
    std::optional<ModelPricing> pricing{};
    std::chrono::milliseconds connect_timeout{10'000};
    std::chrono::milliseconds total_timeout{300'000};
    std::chrono::milliseconds idle_timeout{120'000};
    std::size_t max_sse_buffer_bytes{SseParser::kDefaultMaxBufferBytes};
  };

  OpenAiResponsesAdapter(pike::HttpClient& http, Config config);
  ~OpenAiResponsesAdapter() override;

  OpenAiResponsesAdapter(const OpenAiResponsesAdapter&) = delete;
  OpenAiResponsesAdapter& operator=(const OpenAiResponsesAdapter&) = delete;
  OpenAiResponsesAdapter(OpenAiResponsesAdapter&&) noexcept;
  OpenAiResponsesAdapter& operator=(OpenAiResponsesAdapter&&) noexcept;

  // Deterministic wire-encoding seam exposed for unit tests.
  [[nodiscard]] static pike::Result<std::string> EncodeRequestJson(
      const InferenceRequest& request);

  [[nodiscard]] pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) override;

  bool Cancel(pike::OpId op) override;
  bool CancelActive() override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::ai
