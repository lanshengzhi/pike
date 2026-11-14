#pragma once

#include "pike/ai/SseParser.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <functional>

namespace pike::ai {

// Translates OpenAI chat.completion.chunk SSE payloads into normalized
// StreamEvents. Unknown JSON fields are ignored; malformed payloads yield
// kParseError; canonical {"error": {...}} bodies yield classified Errors.
class OpenAiStreamDecoder {
 public:
  using EventCallback = std::function<void(const StreamEvent&)>;

  explicit OpenAiStreamDecoder(EventCallback on_event);

  [[nodiscard]] pike::Result<void> FeedSseEvent(const SseParser::Event& event);

 private:
  EventCallback on_event_;
};

}  // namespace pike::ai
