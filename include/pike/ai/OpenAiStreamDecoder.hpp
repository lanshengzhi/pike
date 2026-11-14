#pragma once

#include "pike/ai/SseParser.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <string>

namespace pike::ai {

// Translates OpenAI chat.completion.chunk SSE payloads into normalized
// StreamEvents. Unknown JSON fields are ignored; malformed payloads yield
// kParseError; canonical {"error": {...}} bodies yield classified Errors.
// Indexed tool-call argument fragments are reassembled per index and emitted
// as complete ToolCall events before the finish event.
class OpenAiStreamDecoder {
 public:
  using EventCallback = std::function<void(const StreamEvent&)>;

  explicit OpenAiStreamDecoder(EventCallback on_event);

  [[nodiscard]] pike::Result<void> FeedSseEvent(const SseParser::Event& event);

 private:
  struct PendingToolCall {
    std::string id{};
    std::string name{};
    std::string arguments{};
  };

  void Emit(const StreamEvent& event);

  EventCallback on_event_;
  bool emitted_any_{false};
  std::map<std::size_t, PendingToolCall> pending_tool_calls_{};
};

}  // namespace pike::ai
