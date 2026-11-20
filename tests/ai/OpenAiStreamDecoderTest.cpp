#include <doctest/doctest.h>

#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/ai/StreamEvent.hpp"

#include <string>
#include <variant>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::OpenAiStreamDecoder;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::Usage;

pike::ai::SseParser::Event DataEvent(std::string data) {
  return pike::ai::SseParser::Event{.name = "message", .data = std::move(data)};
}

}  // namespace

TEST_CASE(
    "OpenAiStreamDecoder: canonical chunk sequence normalizes to "
    "StreamEvents") {
  std::vector<StreamEvent> events;
  OpenAiStreamDecoder decoder{
      [&events](const StreamEvent& ev) { events.push_back(ev); }};

  const std::vector<std::string> payloads{
      // Role announcement carries no content.
      R"({"id":"chatcmpl-1","object":"chat.completion.chunk","created":1737000000,"model":"gpt-4.1","choices":[{"index":0,"delta":{"role":"assistant","content":null},"finish_reason":null}]})",
      // Reasoning delta (OpenAI-compat flavor).
      R"({"id":"chatcmpl-1","choices":[{"index":0,"delta":{"reasoning_content":"think "},"finish_reason":null}]})",
      // Reasoning delta (OpenRouter flavor).
      R"({"id":"chatcmpl-1","choices":[{"index":0,"delta":{"reasoning":"more"},"finish_reason":null}]})",
      R"({"id":"chatcmpl-1","choices":[{"index":0,"delta":{"content":"Hello"},"finish_reason":null}]})",
      R"({"id":"chatcmpl-1","choices":[{"index":0,"delta":{"content":" world"},"finish_reason":null}]})",
      "[DONE]",
      R"({"id":"chatcmpl-1","choices":[{"index":0,"delta":{},"finish_reason":"stop"}]})",
      R"({"id":"chatcmpl-1","choices":[],"usage":{"prompt_tokens":10,"completion_tokens":5,"total_tokens":15}})",
  };
  for (const auto& payload : payloads) {
    const auto st = decoder.FeedSseEvent(DataEvent(payload));
    REQUIRE(st.has_value());
  }

  const std::vector<StreamEvent> expected{
      ReasoningDelta{.text = "think "},
      ReasoningDelta{.text = "more"},
      TextDelta{.text = "Hello"},
      TextDelta{.text = " world"},
      StreamFinished{.reason = FinishReason::kStop},
      Usage{.prompt_tokens = 10, .completion_tokens = 5, .total_tokens = 15},
  };
  REQUIRE(events.size() == expected.size());
  for (std::size_t i = 0; i < events.size(); ++i) {
    CAPTURE(i);
    CHECK(events[i] == expected[i]);
  }
}

TEST_CASE("OpenAiStreamDecoder: finish reasons and tool-call terminal") {
  std::vector<StreamEvent> events;
  OpenAiStreamDecoder decoder{
      [&events](const StreamEvent& ev) { events.push_back(ev); }};

  for (const char* reason : {"length", "tool_calls", "content_filter"}) {
    const std::string payload =
        std::string{
            "{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\""} +
        reason + "\"}]}";
    const auto st = decoder.FeedSseEvent(DataEvent(payload));
    REQUIRE(st.has_value());
  }

  REQUIRE(events.size() == 3);
  CHECK(std::get<StreamFinished>(events[0]).reason == FinishReason::kLength);
  CHECK(std::get<StreamFinished>(events[1]).reason == FinishReason::kToolCalls);
  CHECK(std::get<StreamFinished>(events[2]).reason ==
        FinishReason::kContentFilter);
}

TEST_CASE(
    "OpenAiStreamDecoder: canonical error bodies classify to structured "
    "Errors") {
  struct Case {
    const char* payload;
    pike::ErrorCode code;
  };
  const std::vector<Case> cases{
      {R"({"error":{"message":"prompt too long","type":"invalid_request_error","param":"messages","code":"context_length_exceeded"}})",
       pike::ErrorCode::kContextLengthExceeded},
      {R"({"error":{"message":"bad key","type":"invalid_request_error","param":null,"code":"invalid_api_key"}})",
       pike::ErrorCode::kAuthError},
      {R"({"error":{"message":"slow down","type":"requests","param":null,"code":"rate_limit_exceeded"}})",
       pike::ErrorCode::kRateLimited},
      {R"({"error":{"message":"no credits","type":"requests","param":null,"code":"insufficient_quota"}})",
       pike::ErrorCode::kUpstreamBadRequest},
  };

  for (const auto& c : cases) {
    CAPTURE(c.payload);
    OpenAiStreamDecoder decoder{[](const StreamEvent&) {}};
    const auto st = decoder.FeedSseEvent(DataEvent(c.payload));
    REQUIRE(!st.has_value());
    CHECK(st.error().code == c.code);
    CHECK(!st.error().message.empty());
  }
}

TEST_CASE(
    "OpenAiStreamDecoder: malformed payloads are parse errors with context") {
  std::vector<StreamEvent> events;
  OpenAiStreamDecoder decoder{
      [&events](const StreamEvent&) { events.push_back(TextDelta{}); }};

  const auto st = decoder.FeedSseEvent(DataEvent("{\"choices\": [truncated"));
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kParseError);
  CHECK(st.error().frames.size() >= 1);
  CHECK(events.empty());
}

TEST_CASE("OpenAiStreamDecoder: indexed multi-fragment tool calls reassemble") {
  using pike::ai::ToolCall;
  using pike::ai::ToolCallDelta;

  std::vector<StreamEvent> events;
  OpenAiStreamDecoder decoder{
      [&events](const StreamEvent& ev) { events.push_back(ev); }};

  const std::vector<std::string> payloads{
      // First fragment for index 0 carries id + name; arguments start empty.
      R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call_abc","type":"function","function":{"name":"read","arguments":""}}]},"finish_reason":null}]})",
      // First fragment for index 1 interleaves before index 0 continues.
      R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":1,"id":"call_def","type":"function","function":{"name":"bash","arguments":"{\"cmd\":"}}]},"finish_reason":null}]})",
      R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"function":{"arguments":"{\"path\":\"a\"}"}}]},"finish_reason":null}]})",
      R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":1,"function":{"arguments":"\"ls\"}"}}]},"finish_reason":null}]})",
      R"({"choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]})",
      R"({"choices":[],"usage":{"prompt_tokens":10,"completion_tokens":5,"total_tokens":15}})",
  };
  for (const auto& payload : payloads) {
    const auto st = decoder.FeedSseEvent(DataEvent(payload));
    REQUIRE(st.has_value());
  }

  // Incremental fragments stream in arrival order...
  const std::vector<StreamEvent> expected{
      ToolCallDelta{.index = 0,
                    .id = "call_abc",
                    .name = "read",
                    .arguments_fragment = ""},
      ToolCallDelta{.index = 1,
                    .id = "call_def",
                    .name = "bash",
                    .arguments_fragment = "{\"cmd\":"},
      ToolCallDelta{.index = 0, .arguments_fragment = "{\"path\":\"a\"}"},
      ToolCallDelta{.index = 1, .arguments_fragment = "\"ls\"}"},
      // ...then fully reassembled tool calls (ascending index) precede the
      // finish event, so downstream consumers never join JSON fragments.
      ToolCall{.index = 0,
               .id = "call_abc",
               .name = "read",
               .arguments = "{\"path\":\"a\"}"},
      ToolCall{.index = 1,
               .id = "call_def",
               .name = "bash",
               .arguments = "{\"cmd\":\"ls\"}"},
      StreamFinished{.reason = FinishReason::kToolCalls},
      Usage{.prompt_tokens = 10, .completion_tokens = 5, .total_tokens = 15},
  };
  REQUIRE(events.size() == expected.size());
  for (std::size_t i = 0; i < events.size(); ++i) {
    CAPTURE(i);
    CHECK(events[i] == expected[i]);
  }
}

TEST_CASE(
    "OpenAiStreamDecoder: text, reasoning, and tool deltas combine in one "
    "stream") {
  std::vector<StreamEvent> events;
  OpenAiStreamDecoder decoder{
      [&events](const StreamEvent& ev) { events.push_back(ev); }};

  const std::vector<std::string> payloads{
      R"({"choices":[{"index":0,"delta":{"reasoning_content":"think"},"finish_reason":null}]})",
      R"({"choices":[{"index":0,"delta":{"content":"I'll read that.","tool_calls":[{"index":0,"id":"call_x","type":"function","function":{"name":"read","arguments":"{}"}}]},"finish_reason":null}]})",
      R"({"choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]})",
  };
  for (const auto& payload : payloads) {
    REQUIRE(decoder.FeedSseEvent(DataEvent(payload)).has_value());
  }

  REQUIRE(events.size() == 5);
  CHECK(std::get<ReasoningDelta>(events[0]).text == "think");
  CHECK(std::get<TextDelta>(events[1]).text == "I'll read that.");
  const auto& delta = std::get<pike::ai::ToolCallDelta>(events[2]);
  CHECK(delta.id == "call_x");
  CHECK(delta.name == "read");
  CHECK(std::get<pike::ai::ToolCall>(events[3]).arguments == "{}");
  CHECK(std::get<StreamFinished>(events[4]).reason == FinishReason::kToolCalls);
}

TEST_CASE(
    "OpenAiStreamDecoder: malformed reassembled tool-call arguments fail") {
  OpenAiStreamDecoder decoder{[](const StreamEvent&) {}};
  const std::vector<std::string> payloads{
      R"({"choices":[{"index":0,"delta":{"tool_calls":[{"index":0,"id":"call_bad","type":"function","function":{"name":"read","arguments":"{\"path\":"}}]},"finish_reason":null}]})",
      R"({"choices":[{"index":0,"delta":{},"finish_reason":"tool_calls"}]})",
  };
  REQUIRE(decoder.FeedSseEvent(DataEvent(payloads[0])).has_value());
  const auto st = decoder.FeedSseEvent(DataEvent(payloads[1]));
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kParseError);
  CHECK(st.error().partial_output_emitted);
}
