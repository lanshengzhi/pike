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

  auto encoded = OpenAiCompatAdapter::EncodeRequestJson(req, "openrouter");
  REQUIRE(encoded.has_value());
  glz::generic doc{};
  REQUIRE(!glz::read_json(doc, *encoded));
  CHECK(doc["model"].get_string() == "anthropic/claude-sonnet-4-5");
  CHECK(doc["stream"].get_boolean() == true);
  CHECK(doc["stream_options"]["include_usage"].get_boolean() == true);
  CHECK(doc["reasoning_effort"].get_string() == "medium");
  CHECK(doc["prompt_cache_key"].get_string() == "compat-sess-1");
  REQUIRE(doc["messages"].get_array().size() == 4);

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
  pike::Status missing_st = pike::Ok();
  auto missing_op = pike::StartTask(
      loop, auth_required.Stream(req, {}),
      [&missing_st](pike::Status res) { missing_st = std::move(res); });
  REQUIRE(loop.RunUntil(missing_op.op,
                        pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
  REQUIRE(!missing_st.has_value());
  CHECK(missing_st.error().code == pike::ErrorCode::kAuthError);

  // Local unauthenticated endpoint (`require_api_key = false`) omits
  // Authorization header and streams cleanly.
  OpenAiCompatAdapter local_adapter{*http,
                                    {.provider_name = "vllm",
                                     .base_url = server.BaseUrl() + "/v1",
                                     .api_key = "",
                                     .require_api_key = false}};
  std::string text;
  std::optional<TokenUsage> usage;
  pike::Status ok_st = pike::Ok();
  auto ok_op = pike::StartTask(
      loop,
      local_adapter.Stream(req,
                           [&](const StreamEvent& ev) {
                             if (const auto* td = std::get_if<TextDelta>(&ev))
                               text += td->text;
                             if (const auto* tu = std::get_if<TokenUsage>(&ev))
                               usage = *tu;
                           }),
      [&ok_st](pike::Status res) { ok_st = std::move(res); });
  REQUIRE(
      loop.RunUntil(ok_op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
          .has_value());
  REQUIRE(ok_st.has_value());
  CHECK(last_req.find("POST /v1/chat/completions ") != std::string::npos);
  CHECK(last_req.find("authorization:") == std::string::npos);
  CHECK(text == "local vllm ok");
  REQUIRE(usage.has_value());
  CHECK(usage->input == 50);
  CHECK(usage->output == 10);
}
