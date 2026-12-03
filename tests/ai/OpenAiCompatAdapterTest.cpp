#include "ProviderTestHelpers.hpp"

#include <doctest/doctest.h>

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/OpenAiCompatAdapter.hpp"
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

using pike::ai::FinishReason;
using pike::ai::ImageBlock;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::ModelMessage;
using pike::ai::OpenAiCompatAdapter;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextBlock;
using pike::ai::TextDelta;
using pike::ai::ThinkingLevel;
using pike::ai::TokenUsage;
using pike::ai::ToolCall;
using pike::ai::ToolCallDelta;
using pike::ai::ToolSchema;
using pike::ai::ToolUseBlock;

}  // namespace

TEST_CASE(
    "OpenAiCompatAdapter encodes Chat Completions and streams loopback SSE "
    "with optional unauthenticated mode") {
  InferenceRequest req;
  req.model = "openrouter/anthropic/claude-sonnet-4-5";
  req.system = "System prompt";
  req.session_id = "compat-sess-1";
  req.thinking = ThinkingLevel::kMedium;
  req.tools = {
      ToolSchema{.name = "ls",
                 .description = "List dir",
                 .parameters_json = R"({"type":"object"})"},
  };
  req.messages = {
      ModelMessage{
          .role = MessageRole::kUser,
          .content_blocks = {TextBlock{.text = "inspect"},
                             ImageBlock{.data = "DDDD",
                                        .mime_type = "image/webp"}},
      },
      ModelMessage{
          .role = MessageRole::kAssistant,
          .blocks = {ToolUseBlock{
              .id = "tc_1", .name = "ls", .input_json = "{}"}},
      },
      ModelMessage{
          .role = MessageRole::kTool,
          .content = "README.md",
          .tool_call_id = "tc_1",
      },
  };

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::string last_req;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view r) -> pike::testing::HttpResponseScript {
        last_req = std::string{r};
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: "
                 "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"local "
                 "vllm ok\"},\"finish_reason\":null}]}\n\n"
                 "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                 "\"finish_reason\":\"stop\"}],"
                 "\"usage\":{\"prompt_tokens\":50,\"completion_tokens\":10,"
                 "\"total_tokens\":60}}\n\n"
                 "data: [DONE]\n\n"},
        };
      }};
  REQUIRE(server.ok());

  // Require API key fails cleanly when missing.
  OpenAiCompatAdapter auth_required{*http,
                                    {.provider_name = "openrouter",
                                     .base_url = server.BaseUrl() + "/v1",
                                     .api_key = "",
                                     .require_api_key = true}};
  CheckMissingApiKey(loop, auth_required, req);

  OpenAiCompatAdapter openrouter_adapter{*http,
                                         {.provider_name = "openrouter",
                                          .base_url = server.BaseUrl() + "/v1",
                                          .api_key = "test-key"}};
  REQUIRE(PumpStream(loop, openrouter_adapter.Stream(req, {})).has_value());
  const auto doc =
      ParseJson(pike::testing::ParseRecordedRequest(last_req).body);
  CHECK(doc["model"].get_string() == "anthropic/claude-sonnet-4-5");
  CHECK(doc["stream"].get_boolean() == true);
  CHECK(doc["stream_options"]["include_usage"].get_boolean() == true);
  CHECK(doc["reasoning_effort"].get_string() == "medium");
  CHECK(doc["prompt_cache_key"].get_string() == "compat-sess-1");
  REQUIRE(doc["messages"].get_array().size() == 4);

  // Local unauthenticated endpoint (`require_api_key = false`) omits
  // Authorization header and streams cleanly.
  OpenAiCompatAdapter local_adapter{*http,
                                    {.provider_name = "vllm",
                                     .base_url = server.BaseUrl() + "/v1",
                                     .api_key = "",
                                     .require_api_key = false}};
  StreamCollector stream;
  auto ok_st = PumpStream(loop, local_adapter.Stream(req, stream.Callback()));
  REQUIRE(ok_st.has_value());
  CHECK(last_req.find("POST /v1/chat/completions ") != std::string::npos);
  CHECK(last_req.find("authorization:") == std::string::npos);
  CHECK(stream.text == "local vllm ok");
  REQUIRE(stream.usage.has_value());
  CHECK(stream.usage->input == 50);
  CHECK(stream.usage->output == 10);
}

TEST_CASE(
    "OpenAiCompatAdapter serializes full reasoning_effort levels without "
    "collapsing minimal, xhigh, or max") {
  struct Case {
    ThinkingLevel level;
    std::optional<std::string_view> expected;
  };
  const Case cases[] = {
      {ThinkingLevel::kOff, std::nullopt},
      {ThinkingLevel::kMinimal, std::string_view{"minimal"}},
      {ThinkingLevel::kLow, std::string_view{"low"}},
      {ThinkingLevel::kMedium, std::string_view{"medium"}},
      {ThinkingLevel::kHigh, std::string_view{"high"}},
      {ThinkingLevel::kXHigh, std::string_view{"xhigh"}},
      {ThinkingLevel::kMax, std::string_view{"max"}},
  };

  pike::EventLoop loop;
  auto http = pike::HttpClient::CreateUntraced(loop);
  std::string body;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view raw) {
        body = pike::testing::ParseRecordedRequest(raw).body;
        return pike::testing::HttpResponseScript{
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = {"data: [DONE]\n\n"},
        };
      }};
  REQUIRE(server.ok());
  OpenAiCompatAdapter adapter{http,
                              {.provider_name = "custom",
                               .base_url = server.BaseUrl(),
                               .api_key = "test-key"}};

  for (const Case& c : cases) {
    InferenceRequest req;
    req.model = "custom/reasoning-model";
    req.thinking = c.level;
    req.messages = {
        ModelMessage{.role = MessageRole::kUser, .content = "solve"}};

    CAPTURE(c.level);
    body.clear();
    REQUIRE(PumpStream(loop, adapter.Stream(req, {})).has_value());
    const auto doc = ParseJson(body);
    if (!c.expected.has_value()) {
      CHECK(!doc.get_object().contains("reasoning_effort"));
    } else {
      REQUIRE(doc.get_object().contains("reasoning_effort"));
      CHECK(doc["reasoning_effort"].get_string() == *c.expected);
    }
  }
}

TEST_CASE(
    "OpenAiCompatAdapter distinguishes unknown pricing, free pricing, and "
    "explicit zero provider cost") {
  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::string next_usage_json;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view) -> pike::testing::HttpResponseScript {
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                 "\"ok\"},\"finish_reason\":\"stop\"}],\"usage\":" +
                     next_usage_json + "}\n\n",
                 "data: [DONE]\n\n"},
        };
      }};
  REQUIRE(server.ok());

  auto run_once = [&](OpenAiCompatAdapter& adapter, std::string usage_json) {
    next_usage_json = std::move(usage_json);
    InferenceRequest req;
    req.model = "local/custom-unlisted-model";
    req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};
    StreamCollector stream;
    auto st = PumpStream(loop, adapter.Stream(req, stream.Callback()));
    REQUIRE(st.has_value());
    REQUIRE(stream.usage.has_value());
    return *stream.usage;
  };

  // Unknown pricing (std::nullopt) keeps usage.cost absent (not $0.00).
  OpenAiCompatAdapter unknown_pricing{*http,
                                      {.provider_name = "local",
                                       .base_url = server.BaseUrl() + "/v1",
                                       .require_api_key = false,
                                       .pricing = std::nullopt}};
  const TokenUsage u_unknown = run_once(
      unknown_pricing,
      R"({"prompt_tokens":100,"completion_tokens":50,"total_tokens":150})");
  CHECK(!u_unknown.cost.has_value());

  // Explicit free pricing (all zero rates) computes a known $0.00 cost.
  OpenAiCompatAdapter free_pricing{
      *http,
      {.provider_name = "local",
       .base_url = server.BaseUrl() + "/v1",
       .require_api_key = false,
       .pricing = pike::ai::ModelPricing{0.0, 0.0, 0.0, 0.0}}};
  const TokenUsage u_free = run_once(
      free_pricing,
      R"({"prompt_tokens":100,"completion_tokens":50,"total_tokens":150})");
  REQUIRE(u_free.cost.has_value());
  CHECK(u_free.cost->total == doctest::Approx(0.0));
  CHECK(!u_free.cost->total_from_provider);

  // Explicit $0.00 cost reported by upstream is NOT overwritten by non-zero
  // catalog pricing fallback!
  OpenAiCompatAdapter paid_catalog{*http,
                                   {.provider_name = "local",
                                    .base_url = server.BaseUrl() + "/v1",
                                    .require_api_key = false,
                                    .pricing = pike::ai::ModelPricing{
                                        .input_per_million = 5.0,
                                        .output_per_million = 20.0,
                                    }}};
  const TokenUsage u_provider_zero = run_once(
      paid_catalog,
      R"({"prompt_tokens":1000,"completion_tokens":500,"total_tokens":1500,"cost":0})");
  REQUIRE(u_provider_zero.cost.has_value());
  CHECK(u_provider_zero.cost->total == doctest::Approx(0.0));
  CHECK(u_provider_zero.cost->total_from_provider);
}

TEST_CASE(
    "OpenAiCompatAdapter reassembles multi-fragment tool calls, reasoning "
    "deltas, and granular cache usage across SSE chunks") {
  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::vector<std::string> next_chunks;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view) -> pike::testing::HttpResponseScript {
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = next_chunks,
        };
      }};
  REQUIRE(server.ok());

  OpenAiCompatAdapter adapter{*http,
                              {.provider_name = "local",
                               .base_url = server.BaseUrl() + "/v1",
                               .require_api_key = false}};
  InferenceRequest req;
  req.model = "local/m";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "run"}};

  SUBCASE("multi-fragment tool calls and reasoning stream cleanly") {
    next_chunks = {
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"reasoning_content\":"
        "\"plan\"},\"finish_reason\":null}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index"
        "\":0,\"id\":\"call_1\",\"type\":\"function\",\"function\":{\"name\":"
        "\"read\",\"arguments\":\"{\\\"path\\\":\"}}]},\"finish_reason\":null}"
        "]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index"
        "\":0,\"function\":{\"arguments\":\"\\\"a.txt\\\"}\"}}]},"
        "\"finish_reason\":null}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
        "\"tool_calls\"}],\"usage\":{\"prompt_tokens\":100,\"completion_tokens"
        "\":20,\"total_tokens\":120,\"prompt_tokens_details\":{\"cached_tokens"
        "\":40},\"completion_tokens_details\":{\"reasoning_tokens\":8}}}\n\n",
        "data: [DONE]\n\n",
    };

    StreamCollector stream;
    REQUIRE(
        PumpStream(loop, adapter.Stream(req, stream.Callback())).has_value());
    CHECK(stream.reasoning == "plan");
    REQUIRE(stream.calls.size() == 1);
    CHECK(stream.calls[0].id == "call_1");
    CHECK(stream.calls[0].name == "read");
    CHECK(stream.calls[0].arguments == R"({"path":"a.txt"})");
    CHECK(stream.finish == FinishReason::kToolCalls);
    REQUIRE(stream.usage.has_value());
    CHECK(stream.usage->cache_read == 40);
    CHECK(stream.usage->reasoning == 8);
  }

  SUBCASE("malformed SSE JSON payload fails with parse error") {
    next_chunks = {"data: {not-json\n\n"};
    StreamCollector stream;
    const auto st = PumpStream(loop, adapter.Stream(req, stream.Callback()));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kParseError);
  }
}

TEST_CASE(
    "OpenAiCompatAdapter propagates SSE and tool-argument buffer overflow") {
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
  req.model = "vllm/m";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};

  SUBCASE("oversized SSE line fails with protocol error") {
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {"data: {\"p\":\"" + std::string(512, 'A') + "\"}\n\n"},
    };
    OpenAiCompatAdapter bounded{*http,
                                {.provider_name = "vllm",
                                 .base_url = server.BaseUrl() + "/v1",
                                 .require_api_key = false,
                                 .max_sse_buffer_bytes = 256}};
    const auto st = PumpStream(loop, bounded.Stream(req, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kProtocolError);
    CHECK_FALSE(st.error().partial_output_emitted);
  }

  SUBCASE(
      "cumulative tool_calls arguments exceeding buffer cap fail with protocol "
      "error and partial_output_emitted") {
    const std::string delta_event =
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{"
        "\"index\":0,\"function\":{\"arguments\":\"" +
        std::string(80, 'x') + "\"}}]},\"finish_reason\":null}]}\n\n";
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks =
            {
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{"
                "\"index\":0,\"id\":\"c1\",\"type\":\"function\","
                "\"function\":{\"name\":\"write\",\"arguments\":\"\"}}]},"
                "\"finish_reason\":null}]}\n\n",
                delta_event,
                delta_event,
                delta_event,
                delta_event,
            },
    };
    OpenAiCompatAdapter bounded{*http,
                                {.provider_name = "vllm",
                                 .base_url = server.BaseUrl() + "/v1",
                                 .require_api_key = false,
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
