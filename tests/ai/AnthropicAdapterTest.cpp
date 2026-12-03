#include "ProviderTestHelpers.hpp"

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
#include "TestUtils.hpp"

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

}  // namespace

TEST_CASE(
    "Anthropic Messages sends cache controls, thinking, "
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

  pike::EventLoop loop;
  auto http = pike::HttpClient::CreateUntraced(loop);
  std::string body;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view raw) {
        body = pike::testing::ParseRecordedRequest(raw).body;
        return pike::testing::HttpResponseScript{
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n"},
        };
      }};
  REQUIRE(server.ok());
  AnthropicAdapter adapter{
      http, {.base_url = server.BaseUrl(), .api_key = "test-key"}};
  REQUIRE(PumpStream(loop, adapter.Stream(req, {})).has_value());
  const glz::generic doc = ParseJson(body);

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

    StreamCollector stream;
    auto st = PumpStream(loop, adapter.Stream(req, stream.Callback()));
    REQUIRE(st.has_value());
    CHECK(last_req.find("POST /v1/messages ") != std::string::npos);
    CHECK(last_req.find("x-api-key: sk-ant-test") != std::string::npos);
    CHECK(last_req.find("anthropic-version: 2023-06-01") != std::string::npos);
    CHECK(last_req.find("anthropic-beta: interleaved-thinking-2025-05-14") !=
          std::string::npos);

    CHECK(stream.reasoning == "Plan. ");
    CHECK(stream.thinking_signature == "sig_99");
    CHECK(stream.text == "Hi world");
    REQUIRE(stream.calls.size() == 1);
    CHECK(stream.calls[0].id == "toolu_1");
    CHECK(stream.calls[0].name == "ls");
    CHECK(stream.calls[0].arguments == R"({"path":"."})");
    REQUIRE(stream.usage.has_value());
    CHECK(stream.usage->input == 100);
    CHECK(stream.usage->cache_read == 500);
    CHECK(stream.usage->cache_write == 200);
    CHECK(stream.usage->output == 40);
    REQUIRE(stream.usage->cost.has_value());
    // 100 input, 40 output, 500 cached reads, and 200 cached writes.
    CHECK(stream.usage->cost->total == doctest::Approx(0.0018));
    CHECK(stream.finish == FinishReason::kToolCalls);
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
    StreamCollector stream;
    auto st =
        PumpStream(loop, no_pricing_adapter.Stream(req, stream.Callback()));
    REQUIRE(st.has_value());
    REQUIRE(stream.usage.has_value());
    CHECK(!stream.usage->cost.has_value());
  }

  SUBCASE("classifies HTTP 429 Retry-After, 400 overflow, and SSE error") {
    next_script = pike::testing::HttpResponseScript{
        .status = 429,
        .status_text = "Too Many Requests",
        .headers = {{"Retry-After", "2"}},
        .chunks =
            {R"({"type":"error","error":{"type":"rate_limit_error","message":"slow down"}})"},
    };
    auto st = PumpStream(loop, adapter.Stream(req, {}));
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kRateLimited);
    CHECK(st.error().retry_after_ms == 2000);

    next_script = pike::testing::HttpResponseScript{
        .status = 400,
        .status_text = "Bad Request",
        .chunks =
            {R"({"type":"error","error":{"type":"invalid_request_error","message":"prompt is too long: 210000 tokens > 200000 maximum"}})"},
    };
    st = PumpStream(loop, adapter.Stream(req, {}));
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
    st = PumpStream(loop, adapter.Stream(req, [](const StreamEvent&) {}));
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kRateLimited);
    CHECK(st.error().partial_output_emitted);
  }

  SUBCASE("a stalled stream can be cancelled") {
    next_script =
        pike::testing::HttpResponseScript{.status = 200, .hang = true};
    pike::CancelSource cancel_src;
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{30},
                                  [&]() { cancel_src.Cancel(); });
    const pike::Status st =
        PumpStream(loop, adapter.Stream(req, {}, cancel_src.Token()),
                   std::chrono::seconds{2});
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kCancelled);
    CHECK(http->InFlightCount() == 0);
    CHECK(pike::test::PumpUntil(loop,
                                [&] { return server.ConnectionCount() == 0; }));
  }
}

TEST_CASE(
    "AnthropicAdapter cancels an in-flight stream on coroutine RAII teardown") {
  pike::EventLoop loop;
  {
    auto http = pike::HttpClient::Create(loop);
    REQUIRE(http.has_value());

    pike::testing::LoopbackHttpServer server{
        loop, [](std::string_view) -> pike::testing::HttpResponseScript {
          return {.status = 200, .hang = true};
        }};
    REQUIRE(server.ok());

    AnthropicAdapter adapter{*http, AnthropicAdapter::Config{
                                        .base_url = server.BaseUrl(),
                                        .api_key = "sk-ant-test",
                                    }};
    InferenceRequest req;
    req.model = "claude-sonnet-4-5";
    req.messages = {
        ModelMessage{.role = MessageRole::kUser, .content = "hang"}};

    const std::string idle_baseline = loop.DescribePending();

    bool completed = false;
    auto op_raii = pike::StartTask(loop, adapter.Stream(req, {}),
                                   [&](pike::Status) { completed = true; });
    const pike::OpId raii_op = op_raii.op;
    REQUIRE(raii_op != 0);

    REQUIRE(pike::test::PumpUntil(loop, [&] {
      return http->InFlightCount() == 1 && server.ConnectionCount() == 1;
    }));

    bool cancel_fired = false;
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{10}, [&]() {
      op_raii.Cancel();
      cancel_fired = true;
    });
    REQUIRE(
        loop.RunUntil(raii_op, pike::EventLoop::Now() + std::chrono::seconds{2})
            .has_value());
    CHECK(cancel_fired);
    CHECK_FALSE(completed);
    CHECK(http->InFlightCount() == 0);
    CHECK(pike::test::PumpUntil(loop,
                                [&] { return server.ConnectionCount() == 0; }));
    CHECK(loop.DescribePending() == idle_baseline);
  }
  CHECK(pike::test::IsEventLoopIdle(loop));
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
  CheckMissingApiKey(loop, auth_required, req);

  // require_api_key=false allows empty api_key, omits x-api-key, and forwards
  // extra_headers.
  AnthropicAdapter unauth{
      *http, AnthropicAdapter::Config{
                 .base_url = server.BaseUrl(),
                 .api_key = "",
                 .require_api_key = false,
                 .extra_headers = {{"authorization", "Bearer gw-token"}},
             }};
  StreamCollector stream;
  auto ok_st = PumpStream(loop, unauth.Stream(req, stream.Callback()));
  REQUIRE(ok_st.has_value());
  CHECK(stream.text == "ok");
  CHECK(last_req.find("x-api-key:") == std::string::npos);
  CHECK(last_req.find("authorization: Bearer gw-token") != std::string::npos);
}

TEST_CASE("AnthropicAdapter propagates SSE and tool-argument buffer overflow") {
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
  req.model = "claude-sonnet-4-5";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};

  SUBCASE("oversized SSE line fails with protocol error") {
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {"data: {\"p\":\"" + std::string(512, 'A') + "\"}\n\n"},
    };
    AnthropicAdapter bounded{*http,
                             {.base_url = server.BaseUrl(),
                              .api_key = "sk-ant-test",
                              .max_sse_buffer_bytes = 256}};
    const auto st = PumpStream(loop, bounded.Stream(req, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kProtocolError);
    CHECK_FALSE(st.error().partial_output_emitted);
  }

  SUBCASE(
      "cumulative tool arguments exceeding buffer cap fail with protocol error "
      "and partial_output_emitted") {
    const std::string delta_event =
        "event: content_block_delta\ndata: "
        "{\"type\":\"content_block_delta\",\"index\":0,"
        "\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"" +
        std::string(80, 'x') + "\"}}\n\n";
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks =
            {
                "event: content_block_start\ndata: "
                "{\"type\":\"content_block_start\",\"index\":0,"
                "\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_1\","
                "\"name\":\"write\",\"input\":{}}}\n\n",
                delta_event,
                delta_event,
                delta_event,
                delta_event,
            },
    };
    AnthropicAdapter bounded{*http,
                             {.base_url = server.BaseUrl(),
                              .api_key = "sk-ant-test",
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
