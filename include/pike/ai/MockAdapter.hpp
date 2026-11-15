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
struct MockTurn {
  std::string sse_replay{};           // Recorded SSE bytes (takes precedence).
  std::vector<StreamEvent> events{};  // Scripted events when sse_replay is empty.
  std::optional<pike::Error> terminal_error{};
  // Decoder used for sse_replay. Defaults to kOpenAi for compatibility with
  // recordings made before Anthropic replay existed.
  MockStreamFormat format{MockStreamFormat::kOpenAi};
};

struct MockScript {
  std::string sse_replay{};           // Recorded SSE bytes (takes precedence).
  std::vector<StreamEvent> events{};  // Scripted events when sse_replay is empty.
  std::optional<pike::Error> terminal_error{};
  MockStreamFormat format{MockStreamFormat::kOpenAi};
  // When non-empty, each Stream() call consumes the next turn in order and
  // the flat fields above are ignored (single-turn scripts leave this empty).
  std::vector<MockTurn> turns{};
};

// Builds a MockScript from the environment:
//   PIKE_MOCK_SSE=<path>           replay a recorded .sse fixture
//   PIKE_MOCK_SSE_DIR=<dir>        replay dir/turn-0.sse, dir/turn-1.sse, ...
//                                  as one turn per Stream() call (conflicts
//                                  with PIKE_MOCK_SSE)
//   PIKE_MOCK_FORMAT=<format>      replay decoder: "openai" (default) | "anthropic"
//   PIKE_MOCK_ERROR=<Code[:msg]>   terminal structured error (Code = ErrorCodeName);
//                                  with a turn directory it fails the last turn
//   PIKE_MOCK_CAPTURE_DIR=<dir>    write request-<n>.json for every Stream()
//                                  call (test/diagnostic seam)
//   (neither set)                   canned deterministic greeting
[[nodiscard]] pike::Result<MockScript> MockScriptFromEnv();

class MockAdapter final : public ProviderAdapter {
 public:
  explicit MockAdapter(MockScript script);

  [[nodiscard]] pike::Result<void> Stream(const InferenceRequest& request,
                                          EventCallback on_event) override;

  // Every request received so far, in call order. Lets tests verify the
  // Tool Pipeline feedback (tool messages appended between turns).
  [[nodiscard]] const std::vector<InferenceRequest>& Requests() const noexcept;

  bool CancelActive() override;

 private:
  [[nodiscard]] pike::Result<void> StreamOne(const MockTurn& turn,
                                             EventCallback& on_event);

  MockScript script_;
  std::size_t next_turn_{0};
  std::vector<InferenceRequest> requests_;
  std::string capture_dir_{};  // PIKE_MOCK_CAPTURE_DIR at construction.
  bool cancel_requested_{false};
};

}  // namespace pike::ai
