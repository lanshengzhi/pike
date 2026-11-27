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

// Native Google Gemini API
// (`/v1beta/models/{model}:streamGenerateContent?alt=sse`) streaming adapter
// supporting `systemInstruction`, `functionDeclarations` / `functionCall` /
// `functionResponse`, `thinkingConfig`, `thoughtSignature` preservation across
// thought/text/tool parts, multimodal `inlineData`, and cached/thought token
// usage accounting (ADR-0001).
class GeminiAdapter final : public ProviderAdapter {
 public:
  struct Config {
    std::string base_url{"https://generativelanguage.googleapis.com"};
    std::string api_key{};
    bool require_api_key{true};
    std::map<std::string, std::string> extra_headers{};
    std::optional<ModelPricing> pricing{};
    std::chrono::milliseconds connect_timeout{10'000};
    std::chrono::milliseconds total_timeout{300'000};
    std::chrono::milliseconds idle_timeout{120'000};
    std::size_t max_sse_buffer_bytes{SseParser::kDefaultMaxBufferBytes};
  };

  GeminiAdapter(pike::HttpClient& http, Config config);
  ~GeminiAdapter() override;

  GeminiAdapter(const GeminiAdapter&) = delete;
  GeminiAdapter& operator=(const GeminiAdapter&) = delete;
  GeminiAdapter(GeminiAdapter&&) noexcept;
  GeminiAdapter& operator=(GeminiAdapter&&) noexcept;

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
