#pragma once

#include "pike/ai/SseParser.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Result.hpp"

#include <functional>
#include <map>
#include <string_view>

namespace pike::ai {

// Classifies an Anthropic error envelope (error.type + error.message) into
// the canonical structured failure kinds:
//   authentication_error                    -> kAuthError
//   rate_limit_error                        -> kRateLimited
//   overloaded_error / api_error /
//   timeout_error                           -> kUpstreamServerError (retryable)
//   invalid_request_error                   -> kContextLengthExceeded when the
//     message reports an over-length prompt ("prompt is too long"), else
//     kUpstreamBadRequest
//   permission_error                        -> kPermissionDenied
//   not_found_error                         -> kNotFound
//   anything else                           -> kUpstreamBadRequest
// The returned Error carries `partial_output_emitted` as given.
[[nodiscard]] pike::Error ClassifyAnthropicError(std::string_view type,
                                                 std::string_view message,
                                                 bool partial_output_emitted);

// Translates Anthropic Messages SSE payloads (message_start,
// content_block_start/delta/stop, message_delta, message_stop, ping, error)
// into normalized StreamEvents. Dispatch keys on the data envelope's "type"
// field (the SSE event: name is advisory), so replays without event: lines
// decode identically. Unknown event/delta types are ignored; malformed
// payloads yield kParseError; {"type":"error",...} envelopes yield classified
// Errors with partial_output_emitted set exactly when output preceded.
//
// Usage is emitted twice when the wire carries it: once from message_start
// (input/output snapshot) and once from message_delta (cumulative output);
// the latest Usage event is authoritative.
//
// Tool use is emitted twice per call: ToolCallDelta fragments as the block
// streams, then a fully reassembled ToolCall (empty input normalized to
// "{}") immediately before StreamFinished. ToolCallStart/ToolCallInputDelta
// mirror the raw content-block projection.
class AnthropicStreamDecoder {
 public:
  using EventCallback = std::function<void(const StreamEvent&)>;

  explicit AnthropicStreamDecoder(EventCallback on_event);

  [[nodiscard]] pike::Result<void> FeedSseEvent(const SseParser::Event& event);

 private:
  void Emit(const StreamEvent& event);

  EventCallback on_event_;
  std::int64_t input_tokens_{0};
  std::size_t emitted_{0};
  std::map<std::size_t, ToolCall> tool_calls_{};
};

}  // namespace pike::ai
