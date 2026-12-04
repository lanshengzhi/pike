#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/SseParser.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace pike::ai::detail {

using StreamEventCallback = std::function<void(const StreamEvent&)>;
using StreamCompletionCallback = std::move_only_function<void(pike::Status)>;

// Internal pure-streaming Provider Adapter seam inside `pike_ai`
// (GLOSSARY: Provider Adapter). Implemented by the four native wire-protocol
// translation units and the internal Mock Adapter; carries zero catalog,
// routing, or selection state.
class InternalProviderAdapter {
 public:
  virtual ~InternalProviderAdapter() = default;

  [[nodiscard]] virtual pike::Result<pike::OpId> StartStream(
      const InferenceRequest& request, StreamEventCallback on_event,
      StreamCompletionCallback on_complete) = 0;

  virtual bool Cancel(pike::OpId op) = 0;
};

struct ProtocolAdapterConfig {
  std::string provider_name{};
  std::string base_url{};
  std::string api_key{};
  bool require_api_key{true};
  std::string anthropic_version{"2023-06-01"};
  std::map<std::string, std::string> extra_headers{};
  std::optional<ModelPricing> pricing{};
  bool allow_prompt_cache_key{true};
  std::chrono::milliseconds connect_timeout{10'000};
  std::chrono::milliseconds total_timeout{300'000};
  std::chrono::milliseconds idle_timeout{120'000};
  std::size_t max_sse_buffer_bytes{pike::SseParser::kDefaultMaxBufferBytes};
};

[[nodiscard]] std::unique_ptr<InternalProviderAdapter>
CreateAnthropicProtocolAdapter(pike::HttpClient& http,
                               ProtocolAdapterConfig config);

[[nodiscard]] std::unique_ptr<InternalProviderAdapter>
CreateOpenAiResponsesProtocolAdapter(pike::HttpClient& http,
                                     ProtocolAdapterConfig config);

[[nodiscard]] std::unique_ptr<InternalProviderAdapter>
CreateGeminiProtocolAdapter(pike::HttpClient& http,
                            ProtocolAdapterConfig config);

[[nodiscard]] std::unique_ptr<InternalProviderAdapter>
CreateOpenAiChatProtocolAdapter(pike::HttpClient& http,
                                ProtocolAdapterConfig config);

// Internal Mock Adapter implementing the same pure-streaming Provider Adapter
// seam for `ModelRuntime::CreateMock(...)`, also exposing recorded requests.
class InternalMockAdapter : public InternalProviderAdapter {
 public:
  [[nodiscard]] virtual std::span<const InferenceRequest> RecordedRequests()
      const noexcept = 0;
  [[nodiscard]] virtual const std::vector<ModelInfo>& Models()
      const noexcept = 0;
};

[[nodiscard]] std::unique_ptr<InternalMockAdapter> CreateInternalMockAdapter(
    MockScript script);

}  // namespace pike::ai::detail
