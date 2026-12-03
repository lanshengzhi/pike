#pragma once

#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/SseParser.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace pike::ai {

// Translates OpenAI chat.completion.chunk SSE payloads into normalized
// StreamEvents. Unknown JSON fields are ignored; malformed payloads yield
// kParseError; canonical {"error": {...}} bodies yield classified Errors.
// Indexed tool-call argument fragments are reassembled per index and emitted
// as complete ToolCall events before the finish event. Opaque thinking/text
// signatures, OpenRouter-style reasoning_details, and granular cache/cost
// usage fields are decoded losslessly.
class OpenAiStreamDecoder {
 public:
  using EventCallback = std::function<void(const StreamEvent&)>;

  explicit OpenAiStreamDecoder(
      EventCallback on_event,
      std::size_t max_buffer_bytes = pike::SseParser::kDefaultMaxBufferBytes);

  [[nodiscard]] pike::Result<void> FeedSseEvent(
      const pike::SseParser::Event& event);

 private:
  struct PendingToolCall {
    std::string id{};
    std::string name{};
    std::string arguments{};
  };

  struct PendingReasoningDetail {
    std::optional<std::string> type{};
    std::optional<std::string> id{};
    std::optional<std::string> format{};
    std::optional<std::int64_t> index{};
    std::optional<std::string> text{};
    std::optional<std::string> summary{};
    std::optional<std::string> data{};
    std::optional<std::string> signature{};
  };

  void Emit(const StreamEvent& event);
  void FlushPendingReasoningDetails();

  EventCallback on_event_;
  std::size_t max_buffer_bytes_{pike::SseParser::kDefaultMaxBufferBytes};
  std::size_t buffered_tool_bytes_{0};
  std::size_t buffered_reasoning_bytes_{0};
  bool emitted_any_{false};
  bool emitted_direct_thinking_signature_{false};
  std::map<std::size_t, PendingToolCall> pending_tool_calls_{};
  std::vector<PendingReasoningDetail> pending_reasoning_details_{};
};

}  // namespace pike::ai
