#include "ProviderTestHelpers.hpp"

#include <doctest/doctest.h>

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/OpenAiResponsesAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Task.hpp"

#include "LoopbackHttpServer.hpp"

#include <glaze/glaze.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using pike::test::CheckMissingApiKey;
using pike::test::ParseJson;
using pike::test::PumpStream;
using pike::test::StreamCollector;

using pike::ai::CachePlan;
using pike::ai::CacheRetention;
using pike::ai::FinishReason;
using pike::ai::ImageBlock;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::ModelMessage;
using pike::ai::ModelPricing;
using pike::ai::OpenAiResponsesAdapter;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextBlock;
using pike::ai::TextDelta;
using pike::ai::ThinkingBlock;
using pike::ai::ThinkingLevel;
using pike::ai::ThinkingSignature;
using pike::ai::TokenUsage;
using pike::ai::ToolCall;
using pike::ai::ToolCallDelta;
using pike::ai::ToolSchema;
using pike::ai::ToolUseBlock;

}  // namespace

TEST_CASE(
    "OpenAI Responses requests carry stateless multi-turn "
    "items, encrypted_content, images, and prompt_cache_key") {
  InferenceRequest req;
  req.model = "openai/gpt-5.2-codex";
  req.system = "System instructions";
  req.session_id = "sess-openai-42";
  req.thinking = ThinkingLevel::kHigh;
  req.sampling.max_tokens = 4096;
  req.cache.retention = CacheRetention::kShort;
  req.tools = {
      ToolSchema{.name = "read",
                 .description = "Read file",
                 .parameters_json = R"({"type":"object"})"},
  };
  req.messages = {
      ModelMessage{
          .role = MessageRole::kUser,
          .content_blocks = {TextBlock{.text = "check img"},
                             ImageBlock{.data = "BBBB",
                                        .mime_type = "image/png"}},
      },
      ModelMessage{
          .role = MessageRole::kAssistant,
          .blocks = {ThinkingBlock{.thinking = "summary",
                                   .signature = "gAAAA_encrypted"},
                     TextBlock{.text = "calling read"},
                     ToolUseBlock{.id = "call_1",
                                  .name = "read",
                                  .input_json = R"({"path":"x"})"}},
      },
      ModelMessage{
          .role = MessageRole::kTool,
          .content = "file data",
          .tool_call_id = "call_1",
      },
  };

  pike::EventLoop loop;
  auto http = pike::HttpClient::CreateUntraced(loop);
  std::string body;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view raw) {
        body = pike::testing::ParseRecordedRequest(raw).body;
        return pike::testing::HttpResponseScript{
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"type\":\"response.completed\",\"response\":{}}\n\n"},
        };
      }};
  REQUIRE(server.ok());
  OpenAiResponsesAdapter adapter{
      http, {.base_url = server.BaseUrl(), .api_key = "test-key"}};
  REQUIRE(PumpStream(loop, adapter.Stream(req, {})).has_value());
  const glz::generic doc = ParseJson(body);

  CHECK(doc["model"].get_string() == "gpt-5.2-codex");
  CHECK(doc["store"].get_boolean() == false);
  CHECK(doc["stream"].get_boolean() == true);
  CHECK(doc["instructions"].get_string() == "System instructions");
  CHECK(doc["prompt_cache_key"].get_string() == "sess-openai-42");
  CHECK(doc["reasoning"]["effort"].get_string() == "high");
  REQUIRE(doc["include"].get_array().size() == 1);
  CHECK(doc["include"].get_array()[0].get_string() ==
        "reasoning.encrypted_content");

  const auto& input = doc["input"].get_array();
  REQUIRE(input.size() == 5);
  CHECK(input[0]["type"].get_string() == "message");
  CHECK(input[0]["role"].get_string() == "user");
  CHECK(input[0]["content"].get_array()[1]["type"].get_string() ==
        "input_image");
  CHECK(input[0]["content"].get_array()[1]["image_url"].get_string() ==
        "data:image/png;base64,BBBB");

  CHECK(input[1]["type"].get_string() == "reasoning");
  CHECK(input[1]["encrypted_content"].get_string() == "gAAAA_encrypted");
  CHECK(input[2]["type"].get_string() == "message");
  CHECK(input[2]["role"].get_string() == "assistant");
  CHECK(input[3]["type"].get_string() == "function_call");
  CHECK(input[3]["call_id"].get_string() == "call_1");
  CHECK(input[4]["type"].get_string() == "function_call_output");
  CHECK(input[4]["call_id"].get_string() == "call_1");
  CHECK(input[4]["output"].get_string() == "file data");
}

TEST_CASE(
    "OpenAiResponsesAdapter streams SSE events, encrypted_content, cached "
    "usage, errors, and cancellation") {
  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::string last_req;
  pike::testing::HttpResponseScript next_script;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        last_req = std::string{req};
        return next_script;
      }};
  REQUIRE(server.ok());

  OpenAiResponsesAdapter adapter{*http,
                                 OpenAiResponsesAdapter::Config{
                                     .base_url = server.BaseUrl(),
                                     .api_key = "sk-openai-test",
                                     .pricing =
                                         ModelPricing{
                                             .input_per_million = 1.75,
                                             .output_per_million = 14.0,
                                             .cache_read_per_million = 0.175,
                                         },
                                 }};

  InferenceRequest req;
  req.model = "gpt-5.2-codex";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hello"}};

  SUBCASE("decodes reasoning, encrypted_content, text, function_call, usage") {
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks =
            {"data: {\"type\":\"response.reasoning_summary_text.delta\","
             "\"delta\":\"Thinking...\"}\n\n"
             "data: {\"type\":\"response.output_item.done\",\"output_index\":0,"
             "\"item\":{\"type\":\"reasoning\","
             "\"encrypted_content\":\"enc_sig_777\"}}\n\n"
             "data: {\"type\":\"response.output_text.delta\","
             "\"delta\":\"Answer!\"}\n\n"
             "data: "
             "{\"type\":\"response.output_item.added\",\"output_index\":1,"
             "\"item\":{\"type\":\"function_call\",\"call_id\":\"fc_1\","
             "\"name\":\"bash\"}}\n\n"
             "data: {\"type\":\"response.function_call_arguments.delta\","
             "\"output_index\":1,\"delta\":\"{\\\"command\\\":\\\"pwd\\\"}\"}"
             "\n\n"
             "data: {\"type\":\"response.output_item.done\",\"output_index\":1,"
             "\"item\":{\"type\":\"function_call\",\"call_id\":\"fc_1\","
             "\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"pwd\\\"}"
             "\"}}\n\n"
             "data: {\"type\":\"response.completed\",\"response\":{\"usage\":"
             "{\"input_tokens\":1000,\"input_tokens_details\":{\"cached_"
             "tokens\":800},"
             "\"output_tokens\":120,\"output_tokens_details\":{\"reasoning_"
             "tokens\":50}}}}\n\n"},
    };

    StreamCollector stream;
    auto st = PumpStream(loop, adapter.Stream(req, stream.Callback()));
    REQUIRE(st.has_value());
    CHECK(last_req.find("POST /v1/responses ") != std::string::npos);
    CHECK(last_req.find("authorization: Bearer sk-openai-test") !=
          std::string::npos);
    CHECK(stream.reasoning == "Thinking...");
    CHECK(stream.thinking_signature == "enc_sig_777");
    CHECK(stream.text == "Answer!");
    REQUIRE(stream.calls.size() == 1);
    CHECK(stream.calls[0].id == "fc_1");
    CHECK(stream.calls[0].name == "bash");
    CHECK(stream.calls[0].arguments == R"({"command":"pwd"})");
    REQUIRE(stream.usage.has_value());
    CHECK(stream.usage->input == 200);
    CHECK(stream.usage->cache_read == 800);
    CHECK(stream.usage->output == 120);
    CHECK(stream.usage->reasoning == 50);
    REQUIRE(stream.usage->cost.has_value());
    // 200 uncached input, 800 cached input, and 120 output tokens.
    CHECK(stream.usage->cost->total == doctest::Approx(0.00217));
    CHECK(stream.finish == FinishReason::kToolCalls);
  }

  SUBCASE("classifies response.failed context_length_exceeded and HTTP 429") {
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks =
            {"data: {\"type\":\"response.failed\",\"response\":{\"error\":"
             "{\"code\":\"context_length_exceeded\","
             "\"message\":\"Input exceeds context window\"}}}\n\n"},
    };
    auto st = PumpStream(loop, adapter.Stream(req, {}));
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kContextLengthExceeded);

    next_script = pike::testing::HttpResponseScript{
        .status = 429,
        .status_text = "Too Many Requests",
        .headers = {{"Retry-After-Ms", "750"}},
        .chunks =
            {R"({"error":{"code":"rate_limit_exceeded","message":"wait"}})"},
    };
    st = PumpStream(loop, adapter.Stream(req, {}));
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kRateLimited);
    CHECK(st.error().retry_after_ms == 750);
  }

  SUBCASE("a stalled stream can be cancelled") {
    next_script = pike::testing::HttpResponseScript{.hang = true};
    pike::CancelSource cancellation;
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{30},
                                  [&] { cancellation.Cancel(); });
    const auto result =
        PumpStream(loop, adapter.Stream(req, {}, cancellation.Token()),
                   std::chrono::seconds{2});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == pike::ErrorCode::kCancelled);
    CHECK_FALSE(last_req.empty());
  }
}

TEST_CASE(
    "OpenAiResponsesAdapter enforces require_api_key by default and omits "
    "empty authorization header when require_api_key is false") {
  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::string last_req;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        last_req = std::string{req};
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"type\":\"response.output_text.delta\","
                 "\"delta\":\"ok\"}\n\n"
                 "data: {\"type\":\"response.completed\",\"response\":{}}\n\n"},
        };
      }};
  REQUIRE(server.ok());

  InferenceRequest req;
  req.model = "responses-local";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "ping"}};

  // Default require_api_key=true fails closed on empty api_key.
  OpenAiResponsesAdapter auth_required{
      *http, OpenAiResponsesAdapter::Config{.base_url = server.BaseUrl()}};
  CheckMissingApiKey(loop, auth_required, req);

  // require_api_key=false allows empty api_key, omits authorization header,
  // and forwards extra_headers.
  OpenAiResponsesAdapter unauth{
      *http, OpenAiResponsesAdapter::Config{
                 .base_url = server.BaseUrl(),
                 .api_key = "",
                 .require_api_key = false,
                 .extra_headers = {{"api-key", "azure-like-token"}},
             }};
  StreamCollector stream;
  auto ok_st = PumpStream(loop, unauth.Stream(req, stream.Callback()));
  REQUIRE(ok_st.has_value());
  CHECK(stream.text == "ok");
  CHECK(last_req.find("authorization:") == std::string::npos);
  CHECK(last_req.find("api-key: azure-like-token") != std::string::npos);
}

TEST_CASE(
    "OpenAiResponsesAdapter propagates SSE and tool-argument buffer overflow") {
  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  pike::testing::HttpResponseScript next_script;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view) -> pike::testing::HttpResponseScript {
        return next_script;
      }};
  REQUIRE(server.ok());

  InferenceRequest req;
  req.model = "gpt-5.2-codex";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};

  SUBCASE("oversized SSE line fails with protocol error") {
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {"data: {\"p\":\"" + std::string(512, 'A') + "\"}\n\n"},
    };
    OpenAiResponsesAdapter bounded{*http,
                                   {.base_url = server.BaseUrl(),
                                    .api_key = "sk-openai-test",
                                    .max_sse_buffer_bytes = 256}};
    const auto st = PumpStream(loop, bounded.Stream(req, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kProtocolError);
    CHECK_FALSE(st.error().partial_output_emitted);
  }

  SUBCASE(
      "cumulative function_call arguments exceeding buffer cap fail with "
      "protocol error and partial_output_emitted") {
    const std::string delta_event =
        "data: {\"type\":\"response.function_call_arguments.delta\","
        "\"output_index\":0,\"delta\":\"" +
        std::string(80, 'x') + "\"}\n\n";
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks =
            {
                "data: {\"type\":\"response.output_item.added\","
                "\"output_index\":0,\"item\":{\"type\":\"function_call\","
                "\"call_id\":\"fc_1\",\"name\":\"write\"}}\n\n",
                delta_event,
                delta_event,
                delta_event,
                delta_event,
            },
    };
    OpenAiResponsesAdapter bounded{*http,
                                   {.base_url = server.BaseUrl(),
                                    .api_key = "sk-openai-test",
                                    .max_sse_buffer_bytes = 256}};
    std::size_t arg_deltas = 0;
    const auto st =
        PumpStream(loop, bounded.Stream(req, [&](const StreamEvent& ev) {
          if (const auto* td = std::get_if<ToolCallDelta>(&ev);
              td != nullptr && !td->arguments_fragment.empty()) {
            ++arg_deltas;
          }
        }));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kProtocolError);
    CHECK(st.error().partial_output_emitted);
    CHECK(arg_deltas == 3);
  }
}
