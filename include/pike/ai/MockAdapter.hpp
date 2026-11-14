#pragma once

#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pike::ai {

// Wire format of a recorded SSE replay stream. Traces are provider-neutral
// SSE bytes, so the decoder must match the provider that produced them.
enum class MockStreamFormat : std::uint8_t {
  kOpenAi = 0,  // OpenAI chat.completion.chunk events (default).
  kAnthropic,   // Anthropic Messages events (message_start ... message_stop).
};

// Deterministic Provider Adapter that replays a recorded SSE stream through
// the real SseParser plus the format's stream decoder, or emits scripted
// events, then optionally fails with a structured terminal error.
struct MockScript {
  std::string sse_replay{};           // Recorded SSE bytes (takes precedence).
  std::vector<StreamEvent> events{};  // Scripted events when sse_replay is empty.
  std::optional<pike::Error> terminal_error{};
  // Decoder used for sse_replay. Defaults to kOpenAi for compatibility with
  // recordings made before Anthropic replay existed.
  MockStreamFormat format{MockStreamFormat::kOpenAi};
};

// Builds a MockScript from the environment:
//   PIKE_MOCK_SSE=<path>           replay a recorded .sse fixture
//   PIKE_MOCK_ERROR=<Code[:msg]>   terminal structured error (Code = ErrorCodeName)
//   PIKE_MOCK_FORMAT=<format>      replay decoder: "openai" (default) | "anthropic"
//   (neither set)                   canned deterministic greeting
[[nodiscard]] pike::Result<MockScript> MockScriptFromEnv();

class MockAdapter final : public ProviderAdapter {
 public:
  explicit MockAdapter(MockScript script);

  [[nodiscard]] pike::Result<void> Stream(const InferenceRequest& request,
                                          EventCallback on_event) override;

 private:
  MockScript script_;
};

}  // namespace pike::ai
