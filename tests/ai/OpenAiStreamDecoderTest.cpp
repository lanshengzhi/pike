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
using pike::ai::TextSignature;
using pike::ai::ThinkingSignature;
using pike::ai::TokenCost;
using pike::ai::TokenUsage;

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
      TokenUsage{.input = 10, .output = 5, .total_tokens = 15},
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
      TokenUsage{.input = 10, .output = 5, .total_tokens = 15},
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

TEST_CASE(
    "OpenAiStreamDecoder: decodes thinking signatures, text signatures, and "
    "reasoning_details losslessly") {
  SUBCASE("direct reasoning_signature and text_signature deltas") {
    std::vector<StreamEvent> events;
    OpenAiStreamDecoder decoder{
        [&events](const StreamEvent& ev) { events.push_back(ev); }};

    const std::vector<std::string> payloads{
        R"({"choices":[{"index":0,"delta":{"reasoning_content":"plan","reasoning_signature":"sig-think-1"},"finish_reason":null}]})",
        R"({"choices":[{"index":0,"delta":{"content":"answer","text_signature":"sig-text-1"},"finish_reason":null}]})",
        R"({"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]})",
    };
    for (const auto& payload : payloads) {
      REQUIRE(decoder.FeedSseEvent(DataEvent(payload)).has_value());
    }

    const std::vector<StreamEvent> expected{
        ReasoningDelta{.text = "plan"},
        ThinkingSignature{.signature = "sig-think-1"},
        TextDelta{.text = "answer"},
        TextSignature{.signature = "sig-text-1"},
        StreamFinished{.reason = FinishReason::kStop},
    };
    CHECK(events == expected);
  }

  SUBCASE("reasoning_details deltas merge and flush before TextDelta") {
    std::vector<StreamEvent> events;
    OpenAiStreamDecoder decoder{
        [&events](const StreamEvent& ev) { events.push_back(ev); }};

    const std::vector<std::string> payloads{
        R"({"choices":[{"index":0,"delta":{"reasoning":"step 1 ","reasoning_details":[{"type":"reasoning.text","text":"step 1 ","format":"anthropic-claude-v1","index":0}]},"finish_reason":null}]})",
        R"({"choices":[{"index":0,"delta":{"reasoning":"step 2","reasoning_details":[{"type":"reasoning.text","text":"step 2","signature":"EqA-"}]},"finish_reason":null}]})",
        R"({"choices":[{"index":0,"delta":{"reasoning_details":[{"type":"reasoning.text","signature":"sig"}]},"finish_reason":null}]})",
        R"({"choices":[{"index":0,"delta":{"reasoning_details":[{"type":"reasoning.encrypted","id":"enc-1","data":"YWJj"}]},"finish_reason":null}]})",
        R"({"choices":[{"index":0,"delta":{"content":"done"},"finish_reason":null}]})",
        R"({"choices":[{"index":0,"delta":{},"finish_reason":"stop"}]})",
    };
    for (const auto& payload : payloads) {
      REQUIRE(decoder.FeedSseEvent(DataEvent(payload)).has_value());
    }

    REQUIRE(events.size() == 5);
    CHECK(std::get<ReasoningDelta>(events[0]).text == "step 1 ");
    CHECK(std::get<ReasoningDelta>(events[1]).text == "step 2");
    const auto* sig = std::get_if<ThinkingSignature>(&events[2]);
    REQUIRE(sig != nullptr);
    CHECK(sig->signature.find("step 1 step 2") != std::string::npos);
    CHECK(sig->signature.find("EqA-sig") != std::string::npos);
    CHECK(sig->signature.find("reasoning.encrypted") != std::string::npos);
    CHECK(sig->signature.find("YWJj") != std::string::npos);
    CHECK(std::get<TextDelta>(events[3]).text == "done");
    CHECK(std::get<StreamFinished>(events[4]).reason == FinishReason::kStop);
  }
}

TEST_CASE(
    "OpenAiStreamDecoder: decodes granular cache usage, reasoning tokens, and "
    "provider cost") {
  SUBCASE("OpenAI/OpenRouter prompt_tokens_details and structured cost") {
    std::vector<StreamEvent> events;
    OpenAiStreamDecoder decoder{
        [&events](const StreamEvent& ev) { events.push_back(ev); }};

    const std::string payload =
        R"({"choices":[],"usage":{"prompt_tokens":1000,"completion_tokens":200,"total_tokens":1200,"prompt_tokens_details":{"cached_tokens":600,"cache_write_tokens":150,"cache_write_1h_tokens":50},"completion_tokens_details":{"reasoning_tokens":80},"cost":{"input":0.00075,"output":0.003,"cacheRead":0.00018,"cacheWrite":0.00056,"total":0.00449,"totalFromProvider":true}}})";
    REQUIRE(decoder.FeedSseEvent(DataEvent(payload)).has_value());
    REQUIRE(events.size() == 1);
    const auto& usage = std::get<TokenUsage>(events[0]);
    CHECK(usage.input == 250);
    CHECK(usage.output == 200);
    CHECK(usage.cache_read == 600);
    CHECK(usage.cache_write == 150);
    REQUIRE(usage.cache_write_1h.has_value());
    CHECK(*usage.cache_write_1h == 50);
    REQUIRE(usage.reasoning.has_value());
    CHECK(*usage.reasoning == 80);
    CHECK(usage.total_tokens == 1200);
    REQUIRE(usage.cost.has_value());
    CHECK(usage.cost->input == doctest::Approx(0.00075));
    CHECK(usage.cost->output == doctest::Approx(0.003));
    CHECK(usage.cost->cache_read == doctest::Approx(0.00018));
    CHECK(usage.cost->cache_write == doctest::Approx(0.00056));
    CHECK(usage.cost->total == doctest::Approx(0.00449));
    CHECK(usage.cost->total_from_provider);
  }

  SUBCASE("scalar provider cost with cost_details and Anthropic cache split") {
    std::vector<StreamEvent> events;
    OpenAiStreamDecoder decoder{
        [&events](const StreamEvent& ev) { events.push_back(ev); }};

    const std::string payload =
        R"({"choices":[],"usage":{"prompt_tokens":120,"completion_tokens":40,"cache_read_input_tokens":500,"cache_creation_input_tokens":100,"cache_creation":{"ephemeral_1h_input_tokens":40},"cost":0.012,"cost_details":{"upstream_inference_prompt_cost":0.004,"upstream_inference_completions_cost":0.008}}})";
    REQUIRE(decoder.FeedSseEvent(DataEvent(payload)).has_value());
    REQUIRE(events.size() == 1);
    const auto& usage = std::get<TokenUsage>(events[0]);
    // prompt_tokens (120) < cache_read+cache_write (600): Anthropic-style
    // non-cached prompt_tokens stays 120.
    CHECK(usage.input == 120);
    CHECK(usage.output == 40);
    CHECK(usage.cache_read == 500);
    CHECK(usage.cache_write == 100);
    REQUIRE(usage.cache_write_1h.has_value());
    CHECK(*usage.cache_write_1h == 40);
    CHECK(usage.total_tokens == 760);
    REQUIRE(usage.cost.has_value());
    CHECK(usage.cost->input == doctest::Approx(0.004));
    CHECK(usage.cost->output == doctest::Approx(0.008));
    CHECK(usage.cost->total == doctest::Approx(0.012));
    CHECK(usage.cost->total_from_provider);
  }

  SUBCASE(
      "total_tokens disambiguates non-cached prompt_tokens when prompt >= "
      "cache sum") {
    std::vector<StreamEvent> events;
    OpenAiStreamDecoder decoder{
        [&events](const StreamEvent& ev) { events.push_back(ev); }};

    const std::string payload =
        R"({"choices":[],"usage":{"prompt_tokens":800,"completion_tokens":50,"total_tokens":1150,"cache_read_input_tokens":200,"cache_creation_input_tokens":100}})";
    REQUIRE(decoder.FeedSseEvent(DataEvent(payload)).has_value());
    REQUIRE(events.size() == 1);
    const auto& usage = std::get<TokenUsage>(events[0]);
    CHECK(usage.input == 800);
    CHECK(usage.output == 50);
    CHECK(usage.cache_read == 200);
    CHECK(usage.cache_write == 100);
    CHECK(usage.total_tokens == 1150);
  }

  SUBCASE("choice-level usage fallback and DeepSeek prompt_cache_hit_tokens") {
    std::vector<StreamEvent> events;
    OpenAiStreamDecoder decoder{
        [&events](const StreamEvent& ev) { events.push_back(ev); }};

    const std::string payload =
        R"({"choices":[{"index":0,"delta":{},"finish_reason":null,"usage":{"prompt_tokens":300,"completion_tokens":50,"prompt_cache_hit_tokens":200,"reasoning_tokens":15}}]})";
    REQUIRE(decoder.FeedSseEvent(DataEvent(payload)).has_value());
    REQUIRE(events.size() == 1);
    const auto& usage = std::get<TokenUsage>(events[0]);
    CHECK(usage.input == 100);
    CHECK(usage.output == 50);
    CHECK(usage.cache_read == 200);
    CHECK(usage.cache_write == 0);
    CHECK_FALSE(usage.cache_write_1h.has_value());
    REQUIRE(usage.reasoning.has_value());
    CHECK(*usage.reasoning == 15);
    CHECK(usage.total_tokens == 350);
    CHECK_FALSE(usage.cost.has_value());
  }
}
