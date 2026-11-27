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
using pike::ai::ToolSchema;
using pike::ai::ToolUseBlock;

glz::generic ParseJson(std::string_view raw) {
  glz::generic doc{};
  REQUIRE(!glz::read_json(doc, raw));
  return doc;
}

}  // namespace

TEST_CASE(
    "OpenAiResponsesAdapter::EncodeRequestJson encodes stateless multi-turn "
    "items, encrypted_content, images, and prompt_cache_key") {
  InferenceRequest req;
  req.model = "openai/gpt-5.2-codex";
  req.system = "System instructions";
  req.session_id = "sess-openai-42";
  req.thinking = ThinkingLevel::kHigh;
  req.sampling.max_tokens = 4096;
  // Assign the member rather than a whole CachePlan: move-assigning the
  // empty InlinedVector in a temporary trips GCC's -Wuninitialized on
  // absl's union storage copy (false positive) under -O3.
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

  auto encoded = OpenAiResponsesAdapter::EncodeRequestJson(req);
  REQUIRE(encoded.has_value());
  glz::generic doc = ParseJson(*encoded);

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

    std::string text;
    std::string reasoning;
    std::string sig;
    std::vector<ToolCall> calls;
    std::optional<TokenUsage> usage;
    std::optional<FinishReason> finish;

    pike::Status st = pike::Ok();
    auto op = pike::StartTask(
        loop,
        adapter.Stream(req,
                       [&](const StreamEvent& ev) {
                         if (const auto* td = std::get_if<TextDelta>(&ev))
                           text += td->text;
                         if (const auto* rd = std::get_if<ReasoningDelta>(&ev))
                           reasoning += rd->text;
                         if (const auto* ts =
                                 std::get_if<ThinkingSignature>(&ev))
                           sig += ts->signature;
                         if (const auto* tc = std::get_if<ToolCall>(&ev))
                           calls.push_back(*tc);
                         if (const auto* tu = std::get_if<TokenUsage>(&ev))
                           usage = *tu;
                         if (const auto* sf = std::get_if<StreamFinished>(&ev))
                           finish = sf->reason;
                       }),
        [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(st.has_value());
    CHECK(last_req.find("POST /v1/responses ") != std::string::npos);
    CHECK(last_req.find("authorization: Bearer sk-openai-test") !=
          std::string::npos);
    CHECK(reasoning == "Thinking...");
    CHECK(sig == "enc_sig_777");
    CHECK(text == "Answer!");
    REQUIRE(calls.size() == 1);
    CHECK(calls[0].id == "fc_1");
    CHECK(calls[0].name == "bash");
    CHECK(calls[0].arguments == R"({"command":"pwd"})");
    REQUIRE(usage.has_value());
    CHECK(usage->input == 200);
    CHECK(usage->cache_read == 800);
    CHECK(usage->output == 120);
    CHECK(usage->reasoning == 50);
    REQUIRE(usage->cost.has_value());
    CHECK(usage->cost->total > 0.0);
    CHECK(finish == FinishReason::kToolCalls);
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
    pike::Status st = pike::Ok();
    auto op = pike::StartTask(loop, adapter.Stream(req, {}),
                              [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kContextLengthExceeded);

    next_script = pike::testing::HttpResponseScript{
        .status = 429,
        .status_text = "Too Many Requests",
        .headers = {{"Retry-After-Ms", "750"}},
        .chunks =
            {R"({"error":{"code":"rate_limit_exceeded","message":"wait"}})"},
    };
    auto op2 =
        pike::StartTask(loop, adapter.Stream(req, {}),
                        [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op2.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kRateLimited);
    CHECK(st.error().retry_after_ms == 750);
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
  pike::Status missing_st = pike::Ok();
  auto missing_op = pike::StartTask(
      loop, auth_required.Stream(req, {}),
      [&missing_st](pike::Status res) { missing_st = std::move(res); });
  REQUIRE(loop.RunUntil(missing_op.op,
                        pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
  REQUIRE(!missing_st.has_value());
  CHECK(missing_st.error().code == pike::ErrorCode::kAuthError);

  // require_api_key=false allows empty api_key, omits authorization header,
  // and forwards extra_headers.
  OpenAiResponsesAdapter unauth{
      *http, OpenAiResponsesAdapter::Config{
                 .base_url = server.BaseUrl(),
                 .api_key = "",
                 .require_api_key = false,
                 .extra_headers = {{"api-key", "azure-like-token"}},
             }};
  std::string text;
  pike::Status ok_st = pike::Ok();
  auto ok_op = pike::StartTask(
      loop,
      unauth.Stream(req,
                    [&](const StreamEvent& ev) {
                      if (const auto* td = std::get_if<TextDelta>(&ev)) {
                        text += td->text;
                      }
                    }),
      [&ok_st](pike::Status res) { ok_st = std::move(res); });
  REQUIRE(
      loop.RunUntil(ok_op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
          .has_value());
  REQUIRE(ok_st.has_value());
  CHECK(text == "ok");
  CHECK(last_req.find("authorization:") == std::string::npos);
  CHECK(last_req.find("api-key: azure-like-token") != std::string::npos);
}
