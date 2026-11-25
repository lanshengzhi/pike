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

// Generic OpenAI Chat Completions (`/v1/chat/completions`) streaming adapter
// reusing `SseParser` + `OpenAiStreamDecoder` for OpenRouter, vLLM, llama.cpp,
// LiteLLM, and custom OpenAI-compatible endpoints (ADR-0001).
class OpenAiCompatAdapter final : public ProviderAdapter {
 public:
  struct Config {
    std::string provider_name{"openai_compat"};
    std::string base_url{"https://openrouter.ai/api/v1"};
    std::string api_key{};
    bool require_api_key{false};
    std::map<std::string, std::string> extra_headers{};
    std::optional<ModelPricing> pricing{};
    std::chrono::milliseconds connect_timeout{10'000};
    std::chrono::milliseconds total_timeout{300'000};
    std::chrono::milliseconds idle_timeout{120'000};
    std::size_t max_sse_buffer_bytes{SseParser::kDefaultMaxBufferBytes};
  };

  OpenAiCompatAdapter(pike::HttpClient& http, Config config);
  ~OpenAiCompatAdapter() override;

  OpenAiCompatAdapter(const OpenAiCompatAdapter&) = delete;
  OpenAiCompatAdapter& operator=(const OpenAiCompatAdapter&) = delete;
  OpenAiCompatAdapter(OpenAiCompatAdapter&&) noexcept;
  OpenAiCompatAdapter& operator=(OpenAiCompatAdapter&&) noexcept;

  // Deterministic wire-encoding seam exposed for unit tests.
  [[nodiscard]] static pike::Result<std::string> EncodeRequestJson(
      const InferenceRequest& request, std::string_view provider_prefix = {});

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
