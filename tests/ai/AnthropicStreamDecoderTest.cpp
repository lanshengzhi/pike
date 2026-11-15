#include <doctest/doctest.h>

#include "pike/ai/AnthropicStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/ai/StreamEvent.hpp"

#include <cstdio>
#include <string>
#include <variant>
#include <vector>

namespace {

using pike::ai::AnthropicStreamDecoder;
using pike::ai::FinishReason;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ThinkingSignature;
using pike::ai::ToolCallDelta;
using pike::ai::ToolCall;
using pike::ai::Usage;

pike::ai::SseParser::Event NamedEvent(std::string name, std::string data) {
  return pike::ai::SseParser::Event{.name = std::move(name), .data = std::move(data)};
}

pike::Result<std::string> ReadFixture(const std::string& name) {
  const std::string path = std::string{PIKE_TEST_FIXTURE_DIR} + "/" + name;
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    return pike::Fail(pike::ErrorCode::kIoError, "open failed: " + path);
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    content.append(buf, n);
  }
  const bool read_error = std::ferror(f) != 0;
  std::fclose(f);
  if (read_error) {
    return pike::Fail(pike::ErrorCode::kIoError, "read failed: " + path);
  }
  return content;
}

// Feeds recorded SSE bytes through the real SseParser in fixed-size chunks
// and returns the normalized events.
std::vector<StreamEvent> ReplayAtChunkSize(const std::string& bytes,
                                           const std::size_t chunk_size) {
  std::vector<StreamEvent> events;
  AnthropicStreamDecoder decoder{[&events](const StreamEvent& ev) { events.push_back(ev); }};
  pike::ai::SseParser parser{[&decoder](const pike::ai::SseParser::Event& ev) {
    REQUIRE(decoder.FeedSseEvent(ev).has_value());
  }};
  for (std::size_t offset = 0; offset < bytes.size(); offset += chunk_size) {
    parser.Feed(std::string_view{bytes}.substr(offset, chunk_size));
  }
  parser.Complete();
  return events;
}

}  // namespace

TEST_CASE("AnthropicStreamDecoder: canonical stream normalizes to StreamEvents") {
  std::vector<StreamEvent> events;
  AnthropicStreamDecoder decoder{[&events](const StreamEvent& ev) { events.push_back(ev); }};

  const std::vector<pike::ai::SseParser::Event> wire{
      NamedEvent("message_start",
                 R"({"type":"message_start","message":{"id":"msg_1","type":"message","role":"assistant","model":"claude-mock-1","content":[],"stop_reason":null,"stop_sequence":null,"usage":{"input_tokens":25,"output_tokens":1}}})"),
      NamedEvent("content_block_start",
                 R"({"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":"","signature":""}})"),
      NamedEvent("content_block_delta",
                 R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Let me "}})"),
      NamedEvent("content_block_delta",
                 R"({"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"check the weather."}})"),
      NamedEvent("content_block_delta",
                 R"({"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"SigMock123"}})"),
      NamedEvent("content_block_stop", R"({"type":"content_block_stop","index":0})"),
      NamedEvent("content_block_start",
                 R"({"type":"content_block_start","index":1,"content_block":{"type":"text","text":""}})"),
      NamedEvent("content_block_delta",
                 R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"I'll check "}})"),
      NamedEvent("content_block_delta",
                 R"({"type":"content_block_delta","index":1,"delta":{"type":"text_delta","text":"the weather."}})"),
      NamedEvent("content_block_stop", R"({"type":"content_block_stop","index":1})"),
      NamedEvent("content_block_start",
                 R"({"type":"content_block_start","index":2,"content_block":{"type":"tool_use","id":"toolu_01Mock","name":"get_weather","input":{}}})"),
      NamedEvent("content_block_delta",
                 R"({"type":"content_block_delta","index":2,"delta":{"type":"input_json_delta","partial_json":"{\"city\":"}})"),
      NamedEvent("content_block_delta",
                 R"({"type":"content_block_delta","index":2,"delta":{"type":"input_json_delta","partial_json":"\"Paris\"}"}})"),
      NamedEvent("content_block_stop", R"({"type":"content_block_stop","index":2})"),
      NamedEvent("content_block_start",
                 R"({"type":"content_block_start","index":3,"content_block":{"type":"tool_use","id":"toolu_02Mock","name":"get_time","input":{}}})"),
      NamedEvent("content_block_delta",
                 R"({"type":"content_block_delta","index":3,"delta":{"type":"input_json_delta","partial_json":"{\"tz\":\"UTC\"}"}})"),
      NamedEvent("content_block_stop", R"({"type":"content_block_stop","index":3})"),
      NamedEvent("message_delta",
                 R"({"type":"message_delta","delta":{"stop_reason":"tool_use","stop_sequence":null},"usage":{"output_tokens":89}})"),
      NamedEvent("message_stop", R"({"type":"message_stop"})"),
  };
  for (const auto& event : wire) {
    const auto st = decoder.FeedSseEvent(event);
    REQUIRE(st.has_value());
  }

  const std::vector<StreamEvent> expected{
      Usage{.prompt_tokens = 25, .completion_tokens = 1, .total_tokens = 26},
      ReasoningDelta{.text = "Let me "},
      ReasoningDelta{.text = "check the weather."},
      ThinkingSignature{.signature = "SigMock123"},
      TextDelta{.text = "I'll check "},
      TextDelta{.text = "the weather."},
      ToolCallDelta{.index = 2, .id = "toolu_01Mock", .name = "get_weather"},
      ToolCallDelta{.index = 2, .arguments_fragment = "{\"city\":"},
      ToolCallDelta{.index = 2, .arguments_fragment = "\"Paris\"}"},
      ToolCallDelta{.index = 3, .id = "toolu_02Mock", .name = "get_time"},
      ToolCallDelta{.index = 3, .arguments_fragment = "{\"tz\":\"UTC\"}"},
      ToolCall{.index = 2, .id = "toolu_01Mock", .name = "get_weather", .arguments = "{\"city\":\"Paris\"}"},
      ToolCall{.index = 3, .id = "toolu_02Mock", .name = "get_time", .arguments = "{\"tz\":\"UTC\"}"},
      StreamFinished{.reason = FinishReason::kToolCalls},
      Usage{.prompt_tokens = 25, .completion_tokens = 89, .total_tokens = 114},
  };
  REQUIRE(events.size() == expected.size());
  for (std::size_t i = 0; i < events.size(); ++i) {
    CAPTURE(i);
    CHECK(events[i] == expected[i]);
  }
}

TEST_CASE("AnthropicStreamDecoder: byte-split replay of a recorded stream "
          "reconstructs text, thinking, tool calls, and usage at any chunk size") {
  const auto fixture = ReadFixture("mock_anthropic_tools.sse");
  REQUIRE(fixture.has_value());

  const std::vector<StreamEvent> whole = ReplayAtChunkSize(*fixture, fixture->size());
  const std::vector<StreamEvent> seven = ReplayAtChunkSize(*fixture, 7);
  const std::vector<StreamEvent> one = ReplayAtChunkSize(*fixture, 1);

  REQUIRE(whole.size() == seven.size());
  REQUIRE(whole.size() == one.size());
  for (std::size_t i = 0; i < whole.size(); ++i) {
    CAPTURE(i);
    CHECK(whole[i] == seven[i]);
    CHECK(whole[i] == one[i]);
  }

  // The reconstruction is accurate, not merely self-consistent.
  const std::vector<StreamEvent> expected{
      Usage{.prompt_tokens = 25, .completion_tokens = 1, .total_tokens = 26},
      ReasoningDelta{.text = "Let me "},
      ReasoningDelta{.text = "check the weather."},
      ThinkingSignature{.signature = "SigMock123"},
      TextDelta{.text = "I'll check "},
      TextDelta{.text = "the weather."},
      ToolCallDelta{.index = 2, .id = "toolu_01Mock", .name = "get_weather"},
      ToolCallDelta{.index = 2, .arguments_fragment = "{\"city\":"},
      ToolCallDelta{.index = 2, .arguments_fragment = "\"Paris\"}"},
      ToolCallDelta{.index = 3, .id = "toolu_02Mock", .name = "get_time"},
      ToolCallDelta{.index = 3, .arguments_fragment = "{\"tz\":"},
      ToolCallDelta{.index = 3, .arguments_fragment = "\"UTC\"}"},
      ToolCall{.index = 2, .id = "toolu_01Mock", .name = "get_weather", .arguments = "{\"city\":\"Paris\"}"},
      ToolCall{.index = 3, .id = "toolu_02Mock", .name = "get_time", .arguments = "{\"tz\":\"UTC\"}"},
      StreamFinished{.reason = FinishReason::kToolCalls},
      Usage{.prompt_tokens = 25, .completion_tokens = 89, .total_tokens = 114},
  };
  REQUIRE(whole == expected);
}

TEST_CASE("AnthropicStreamDecoder: error events classify to canonical failure kinds") {
  struct Case {
    const char* payload;
    pike::ErrorCode code;
  };
  const std::vector<Case> cases{
      {R"({"type":"error","error":{"type":"authentication_error","message":"invalid x-api-key"}})",
       pike::ErrorCode::kAuthError},
      {R"({"type":"error","error":{"type":"rate_limit_error","message":"rate limited"}})",
       pike::ErrorCode::kRateLimited},
      {R"({"type":"error","error":{"type":"invalid_request_error","message":"prompt is too long: 213717 tokens > 200000 maximum"}})",
       pike::ErrorCode::kContextLengthExceeded},
      {R"({"type":"error","error":{"type":"invalid_request_error","message":"messages: text content blocks must be non-empty"}})",
       pike::ErrorCode::kUpstreamBadRequest},
      {R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})",
       pike::ErrorCode::kUpstreamServerError},
      {R"({"type":"error","error":{"type":"api_error","message":"internal server error"}})",
       pike::ErrorCode::kUpstreamServerError},
      {R"({"type":"error","error":{"type":"timeout_error","message":"request timed out"}})",
       pike::ErrorCode::kUpstreamServerError},
  };

  for (const auto& c : cases) {
    CAPTURE(c.payload);
    AnthropicStreamDecoder decoder{[](const StreamEvent&) {}};
    const auto st = decoder.FeedSseEvent(NamedEvent("error", c.payload));
    REQUIRE(!st.has_value());
    CHECK(st.error().code == c.code);
    CHECK(!st.error().message.empty());
    CHECK(!st.error().partial_output_emitted);  // Nothing preceded the error.
  }
}

TEST_CASE("AnthropicStreamDecoder: mid-stream error sets partial_output_emitted") {
  AnthropicStreamDecoder decoder{[](const StreamEvent&) {}};
  REQUIRE(decoder
              .FeedSseEvent(NamedEvent(
                  "content_block_delta",
                  R"({"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"partial"}})"))
              .has_value());
  const auto st = decoder.FeedSseEvent(NamedEvent(
      "error",
      R"({"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}})"));
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kUpstreamServerError);
  CHECK(st.error().partial_output_emitted);
}

TEST_CASE("AnthropicStreamDecoder: malformed payloads are parse errors with context") {
  AnthropicStreamDecoder decoder{[](const StreamEvent&) {}};
  const auto st = decoder.FeedSseEvent(
      NamedEvent("message_start", R"({"type":"message_start","message": [truncated)"));
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kParseError);
  CHECK(st.error().frames.size() >= 1);
}

TEST_CASE("AnthropicStreamDecoder: unknown event and delta types are ignored") {
  std::vector<StreamEvent> events;
  AnthropicStreamDecoder decoder{[&events](const StreamEvent& ev) { events.push_back(ev); }};
  const std::vector<pike::ai::SseParser::Event> wire{
      NamedEvent("ping", R"({"type":"ping"})"),
      NamedEvent("content_block_start",
                 R"({"type":"content_block_start","index":0,"content_block":{"type":"redacted_thinking","data":"blob"}})"),
      NamedEvent("content_block_delta",
                 R"({"type":"content_block_delta","index":0,"delta":{"type":"citations_delta","citation":{"type":"web_search_result_location"}}})"),
      NamedEvent("future_event", R"({"type":"future_event","x":1})"),
      NamedEvent("message_stop", R"({"type":"message_stop"})"),
  };
  for (const auto& event : wire) {
    REQUIRE(decoder.FeedSseEvent(event).has_value());
  }
  CHECK(events.empty());
}

TEST_CASE("AnthropicStreamDecoder: stop reasons map to finish reasons") {
  struct Case {
    const char* stop_reason;
    FinishReason reason;
  };
  const std::vector<Case> cases{
      {"end_turn", FinishReason::kStop},
      {"stop_sequence", FinishReason::kStop},
      {"max_tokens", FinishReason::kLength},
      {"tool_use", FinishReason::kToolCalls},
  };
  for (const auto& c : cases) {
    CAPTURE(c.stop_reason);
    std::vector<StreamEvent> events;
    AnthropicStreamDecoder decoder{[&events](const StreamEvent& ev) { events.push_back(ev); }};
    const std::string payload =
        std::string{R"json({"type":"message_delta","delta":{"stop_reason":")json"} +
        c.stop_reason +
        R"json(","stop_sequence":null},"usage":{"output_tokens":9}})json";
    REQUIRE(decoder.FeedSseEvent(NamedEvent("message_delta", payload)).has_value());
    REQUIRE(events.size() == 2);
    CHECK(std::get<StreamFinished>(events[0]).reason == c.reason);
    CHECK(std::get<Usage>(events[1]).completion_tokens == 9);
  }
}
