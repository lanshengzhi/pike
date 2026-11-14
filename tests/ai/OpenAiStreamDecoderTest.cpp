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

TEST_CASE("OpenAiStreamDecoder: canonical chunk sequence normalizes to StreamEvents") {
  std::vector<StreamEvent> events;
  OpenAiStreamDecoder decoder{[&events](const StreamEvent& ev) { events.push_back(ev); }};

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
  OpenAiStreamDecoder decoder{[&events](const StreamEvent& ev) { events.push_back(ev); }};

  for (const char* reason : {"length", "tool_calls", "content_filter"}) {
    const std::string payload =
        std::string{"{\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\""} + reason +
                    "\"}]}";
    const auto st = decoder.FeedSseEvent(DataEvent(payload));
    REQUIRE(st.has_value());
  }

  REQUIRE(events.size() == 3);
  CHECK(std::get<StreamFinished>(events[0]).reason == FinishReason::kLength);
  CHECK(std::get<StreamFinished>(events[1]).reason == FinishReason::kToolCalls);
  CHECK(std::get<StreamFinished>(events[2]).reason == FinishReason::kContentFilter);
}

TEST_CASE("OpenAiStreamDecoder: canonical error bodies classify to structured Errors") {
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

TEST_CASE("OpenAiStreamDecoder: malformed payloads are parse errors with context") {
  std::vector<StreamEvent> events;
  OpenAiStreamDecoder decoder{[&events](const StreamEvent&) { events.push_back(TextDelta{}); }};

  const auto st = decoder.FeedSseEvent(DataEvent("{\"choices\": [truncated"));
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kParseError);
  CHECK(st.error().frames.size() >= 1);
  CHECK(events.empty());
}
