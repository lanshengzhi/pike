#include <doctest/doctest.h>

#include "pike/ai/AnthropicAdapter.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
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

using pike::ai::AnthropicAdapter;
using pike::ai::CachePlan;
using pike::ai::CacheRetention;
using pike::ai::FinishReason;
using pike::ai::ImageBlock;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::ModelMessage;
using pike::ai::ModelPricing;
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

glz::generic ParseJson(std::string_view raw) {
  glz::generic doc{};
  REQUIRE(!glz::read_json(doc, raw));
  return doc;
}

}  // namespace

TEST_CASE(
    "AnthropicAdapter::EncodeRequestJson encodes CachePlan, thinking, "
    "redacted_thinking, images, and coalesced tool_result blocks") {
  InferenceRequest req;
  req.model = "anthropic/claude-sonnet-4-5";
  req.system = "Frozen system prompt.";
  req.thinking = ThinkingLevel::kMedium;
  req.sampling.max_tokens = 2048;
  req.sampling.temperature = 0.7;
  req.cache = CachePlan{
      .retention = CacheRetention::kLong,
      .cache_system = true,
      .cache_tools = true,
      .message_breakpoints = {0, 3},
  };
  req.tools = {
      ToolSchema{
          .name = "read",
          .description = "Read file",
          .parameters_json =
              R"({"type":"object","properties":{"path":{"type":"string"}}})"},
      ToolSchema{
          .name = "bash",
          .description = "Run command",
          .parameters_json =
              R"({"type":"object","properties":{"command":{"type":"string"}}})"},
  };
  req.messages = {
      ModelMessage{
          .role = MessageRole::kUser,
          .content = "Inspect screenshot",
          .content_blocks = {TextBlock{.text = "Inspect screenshot"},
                             ImageBlock{.data = "iVBORw0KGgo=",
                                        .mime_type = "image/png"}},
      },
      ModelMessage{
          .role = MessageRole::kAssistant,
          .blocks = {ThinkingBlock{.thinking = "Checking image...",
                                   .signature = "sig_abc"},
                     ThinkingBlock{
                         .thinking = "",
                         .signature = "redacted_thinking:enc_redacted_payload"},
                     TextBlock{.text = "Running read + bash."},
                     ToolUseBlock{.id = "tu_1",
                                  .name = "read",
                                  .input_json = R"({"path":"a.txt"})"},
                     ToolUseBlock{.id = "tu_2",
                                  .name = "bash",
                                  .input_json = R"({"command":"ls"})"}},
      },
      ModelMessage{
          .role = MessageRole::kTool,
          .content = "alpha",
          .tool_call_id = "tu_1",
      },
      ModelMessage{
          .role = MessageRole::kTool,
          .content = "shot",
          .tool_call_id = "tu_2",
          .content_blocks = {TextBlock{.text = "shot"},
                             ImageBlock{.data = "AAAA",
                                        .mime_type = "image/jpeg"}},
      },
  };

  auto encoded = AnthropicAdapter::EncodeRequestJson(req);
  REQUIRE(encoded.has_value());
  glz::generic doc = ParseJson(*encoded);

  CHECK(doc["model"].get_string() == "claude-sonnet-4-5");
  CHECK(doc["stream"].get_boolean() == true);
  // Thinking enabled bumps max_tokens above budget_tokens (8192 + 4096 = 12288)
  // and omits non-1.0 temperature per Anthropic API contract.
  CHECK(static_cast<int>(doc["max_tokens"].get_number()) == 12288);
  CHECK(doc["thinking"]["type"].get_string() == "enabled");
  CHECK(static_cast<int>(doc["thinking"]["budget_tokens"].get_number()) ==
        8192);
  CHECK(!doc.get_object().contains("temperature"));

  // System block carries 1h ephemeral cache_control.
  const auto& sys_arr = doc["system"].get_array();
  REQUIRE(sys_arr.size() == 1);
  CHECK(sys_arr[0]["text"].get_string() == "Frozen system prompt.");
  CHECK(sys_arr[0]["cache_control"]["type"].get_string() == "ephemeral");
  CHECK(sys_arr[0]["cache_control"]["ttl"].get_string() == "1h");

  // Only the final tool carries cache_control.
  const auto& tools_arr = doc["tools"].get_array();
  REQUIRE(tools_arr.size() == 2);
  CHECK(!tools_arr[0].get_object().contains("cache_control"));
  CHECK(tools_arr[1]["cache_control"]["type"].get_string() == "ephemeral");
  CHECK(tools_arr[1]["cache_control"]["ttl"].get_string() == "1h");

  // Consecutive kTool messages coalesced into a single user message -> 3 total
  // wire messages: user (breakpoint 0), assistant, user/tool_results
  // (breakpoint 3 mapped to wire msg 2).
  const auto& msgs = doc["messages"].get_array();
  REQUIRE(msgs.size() == 3);
  const auto& u0_blocks = msgs[0]["content"].get_array();
  REQUIRE(u0_blocks.size() == 2);
  CHECK(u0_blocks[1]["type"].get_string() == "image");
  CHECK(u0_blocks[1]["source"]["media_type"].get_string() == "image/png");
  CHECK(u0_blocks[1]["cache_control"]["type"].get_string() == "ephemeral");

  const auto& a1_blocks = msgs[1]["content"].get_array();
  REQUIRE(a1_blocks.size() == 5);
  CHECK(a1_blocks[0]["type"].get_string() == "thinking");
  CHECK(a1_blocks[0]["signature"].get_string() == "sig_abc");
  CHECK(a1_blocks[1]["type"].get_string() == "redacted_thinking");
  CHECK(a1_blocks[1]["data"].get_string() == "enc_redacted_payload");
  CHECK(a1_blocks[3]["type"].get_string() == "tool_use");

  const auto& tr_blocks = msgs[2]["content"].get_array();
  REQUIRE(tr_blocks.size() == 2);
  CHECK(tr_blocks[0]["type"].get_string() == "tool_result");
  CHECK(tr_blocks[0]["tool_use_id"].get_string() == "tu_1");
  CHECK(tr_blocks[1]["tool_use_id"].get_string() == "tu_2");
  CHECK(tr_blocks[1]["cache_control"]["ttl"].get_string() == "1h");
}

TEST_CASE(
    "AnthropicAdapter streams SSE events, TokenUsage pricing, errors, and "
    "coroutine cancellation") {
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

  AnthropicAdapter adapter{
      *http, AnthropicAdapter::Config{
                 .base_url = server.BaseUrl(),
                 .api_key = "sk-ant-test",
                 .extra_headers = {{"anthropic-beta",
                                    "interleaved-thinking-2025-05-14"}},
                 .pricing =
                     ModelPricing{
                         .input_per_million = 3.0,
                         .output_per_million = 15.0,
                         .cache_read_per_million = 0.30,
                         .cache_write_per_million = 3.75,
                     },
             }};

  InferenceRequest req;
  req.model = "claude-sonnet-4-5";
  req.messages = {
      ModelMessage{.role = MessageRole::kUser, .content = "run ls"}};

  SUBCASE("decodes thinking, signature, text, tool_use, and usage") {
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks =
            {
                "event: message_start\n"
                "data: {\"type\":\"message_start\",\"message\":{\"usage\":"
                "{\"input_tokens\":100,\"cache_read_input_tokens\":500,"
                "\"cache_creation_input_tokens\":200,\"output_tokens\":0}}}\n\n"
                "event: ping\ndata: {\"type\":\"ping\"}\n\n"
                "event: content_block_start\n"
                "data: {\"type\":\"content_block_start\",\"index\":0,"
                "\"content_block\":{\"type\":\"thinking\",\"thinking\":\"\"}}"
                "\n\n"
                "event: content_block_delta\n"
                "data: {\"type\":\"content_block_delta\",\"index\":0,"
                "\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"Plan. "
                "\"}}\n\n"
                "event: content_block_delta\n"
                "data: {\"type\":\"content_block_delta\",\"index\":0,"
                "\"delta\":{\"type\":\"signature_delta\",\"signature\":\"sig_"
                "99\"}}\n\n"
                "event: content_block_stop\n"
                "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n",
                "event: content_block_start\n"
                "data: {\"type\":\"content_block_start\",\"index\":1,"
                "\"content_block\":{\"type\":\"text\",\"text\":\"Hi \"}}\n\n"
                "event: content_block_delta\n"
                "data: {\"type\":\"content_block_delta\",\"index\":1,"
                "\"delta\":{\"type\":\"text_delta\",\"text\":\"world\"}}\n\n"
                "event: content_block_stop\n"
                "data: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
                "event: content_block_start\n"
                "data: {\"type\":\"content_block_start\",\"index\":2,"
                "\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_1\","
                "\"name\":\"ls\"}}\n\n"
                "event: content_block_delta\n"
                "data: {\"type\":\"content_block_delta\",\"index\":2,"
                "\"delta\":{\"type\":\"input_json_delta\","
                "\"partial_json\":\"{\\\"path\\\":\\\".\\\"}\"}}\n\n"
                "event: content_block_stop\n"
                "data: {\"type\":\"content_block_stop\",\"index\":2}\n\n"
                "event: message_delta\n"
                "data: {\"type\":\"message_delta\","
                "\"delta\":{\"stop_reason\":\"tool_use\"},"
                "\"usage\":{\"output_tokens\":40}}\n\n"
                "event: message_stop\n"
                "data: {\"type\":\"message_stop\"}\n\n",
            },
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
    CHECK(last_req.find("POST /v1/messages ") != std::string::npos);
    CHECK(last_req.find("x-api-key: sk-ant-test") != std::string::npos);
    CHECK(last_req.find("anthropic-version: 2023-06-01") != std::string::npos);
    CHECK(last_req.find("anthropic-beta: interleaved-thinking-2025-05-14") !=
          std::string::npos);

    CHECK(reasoning == "Plan. ");
    CHECK(sig == "sig_99");
    CHECK(text == "Hi world");
    REQUIRE(calls.size() == 1);
    CHECK(calls[0].id == "toolu_1");
    CHECK(calls[0].name == "ls");
    CHECK(calls[0].arguments == R"({"path":"."})");
    REQUIRE(usage.has_value());
    CHECK(usage->input == 100);
    CHECK(usage->cache_read == 500);
    CHECK(usage->cache_write == 200);
    CHECK(usage->output == 40);
    REQUIRE(usage->cost.has_value());
    CHECK(usage->cost->total > 0.0);
    CHECK(finish == FinishReason::kToolCalls);
  }

  SUBCASE(
      "omits usage.cost when config.pricing is unknown instead of fabricating "
      "builtin rates") {
    AnthropicAdapter no_pricing_adapter{*http, AnthropicAdapter::Config{
                                                   .base_url = server.BaseUrl(),
                                                   .api_key = "sk-ant-test",
                                                   .pricing = std::nullopt,
                                               }};
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks =
            {"event: message_start\n"
             "data: {\"type\":\"message_start\",\"message\":{\"usage\":"
             "{\"input_tokens\":100,\"output_tokens\":0}}}\n\n"
             "event: message_delta\n"
             "data: {\"type\":\"message_delta\","
             "\"delta\":{\"stop_reason\":\"end_turn\"},"
             "\"usage\":{\"output_tokens\":20}}\n\n"
             "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n"},
    };
    std::optional<TokenUsage> usage;
    pike::Status st = pike::Ok();
    auto op = pike::StartTask(
        loop,
        no_pricing_adapter.Stream(req,
                                  [&](const StreamEvent& ev) {
                                    if (const auto* tu =
                                            std::get_if<TokenUsage>(&ev)) {
                                      usage = *tu;
                                    }
                                  }),
        [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(st.has_value());
    REQUIRE(usage.has_value());
    CHECK(!usage->cost.has_value());
  }

  SUBCASE("classifies HTTP 429 Retry-After, 400 overflow, and SSE error") {
    next_script = pike::testing::HttpResponseScript{
        .status = 429,
        .status_text = "Too Many Requests",
        .headers = {{"Retry-After", "2"}},
        .chunks =
            {R"({"type":"error","error":{"type":"rate_limit_error","message":"slow down"}})"},
    };
    pike::Status st = pike::Ok();
    auto op = pike::StartTask(loop, adapter.Stream(req, {}),
                              [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kRateLimited);
    CHECK(st.error().retry_after_ms == 2000);

    next_script = pike::testing::HttpResponseScript{
        .status = 400,
        .status_text = "Bad Request",
        .chunks =
            {R"({"type":"error","error":{"type":"invalid_request_error","message":"prompt is too long: 210000 tokens > 200000 maximum"}})"},
    };
    auto op2 =
        pike::StartTask(loop, adapter.Stream(req, {}),
                        [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op2.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kContextLengthExceeded);

    // Mid-stream SSE error after partial text sets partial_output_emitted.
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks =
            {"event: content_block_delta\n"
             "data: {\"type\":\"content_block_delta\",\"index\":0,"
             "\"delta\":{\"type\":\"text_delta\",\"text\":\"partial\"}}\n\n"
             "event: error\n"
             "data: "
             "{\"type\":\"error\",\"error\":{\"type\":\"overloaded_error\","
             "\"message\":\"Overloaded\"}}\n\n"},
    };
    auto op3 =
        pike::StartTask(loop, adapter.Stream(req, [](const StreamEvent&) {}),
                        [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op3.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kRateLimited);
    CHECK(st.error().partial_output_emitted);
  }

  SUBCASE(
      "Stream coroutine cancels hanging transfer via CancelToken and RAII") {
    next_script =
        pike::testing::HttpResponseScript{.status = 200, .hang = true};
    pike::CancelSource cancel_src;
    pike::Status st = pike::Ok();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{30},
                                  [&]() { cancel_src.Cancel(); });
    auto op = pike::StartTask(loop, adapter.Stream(req, {}, cancel_src.Token()),
                              [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kCancelled);

    // RAII cancellation when StartTask AsyncOp is cancelled mid-flight.
    auto op_raii = pike::StartTask(loop, adapter.Stream(req, {}));
    const pike::OpId settle = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{30}, [&]() {
      op_raii.Cancel();
      loop.Complete(settle);
    });
    REQUIRE(
        loop.RunUntil(settle, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
  }
}

TEST_CASE(
    "AnthropicAdapter enforces require_api_key by default and omits empty "
    "x-api-key when require_api_key is false") {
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
                {"event: content_block_delta\n"
                 "data: {\"type\":\"content_block_delta\",\"index\":0,"
                 "\"delta\":{\"type\":\"text_delta\",\"text\":\"ok\"}}\n\n"
                 "event: message_stop\n"
                 "data: {\"type\":\"message_stop\"}\n\n"},
        };
      }};
  REQUIRE(server.ok());

  InferenceRequest req;
  req.model = "claude-local";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "ping"}};

  // Default require_api_key=true fails closed on empty api_key.
  AnthropicAdapter auth_required{
      *http, AnthropicAdapter::Config{.base_url = server.BaseUrl()}};
  pike::Status missing_st = pike::Ok();
  auto missing_op = pike::StartTask(
      loop, auth_required.Stream(req, {}),
      [&missing_st](pike::Status res) { missing_st = std::move(res); });
  REQUIRE(loop.RunUntil(missing_op.op,
                        pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
  REQUIRE(!missing_st.has_value());
  CHECK(missing_st.error().code == pike::ErrorCode::kAuthError);

  // require_api_key=false allows empty api_key, omits x-api-key, and forwards
  // extra_headers.
  AnthropicAdapter unauth{
      *http, AnthropicAdapter::Config{
                 .base_url = server.BaseUrl(),
                 .api_key = "",
                 .require_api_key = false,
                 .extra_headers = {{"authorization", "Bearer gw-token"}},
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
  CHECK(last_req.find("x-api-key:") == std::string::npos);
  CHECK(last_req.find("authorization: Bearer gw-token") != std::string::npos);
}
