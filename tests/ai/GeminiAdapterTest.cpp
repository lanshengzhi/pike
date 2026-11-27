#include <doctest/doctest.h>

#include "pike/ai/GeminiAdapter.hpp"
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

using pike::ai::FinishReason;
using pike::ai::GeminiAdapter;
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
using pike::ai::TextSignature;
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
    "GeminiAdapter::EncodeRequestJson sanitizes schemas, preserves "
    "thoughtSignature, and maps functionResponse names") {
  InferenceRequest req;
  req.model = "gemini/gemini-2.5-pro";
  req.system = "Be concise.";
  req.thinking = ThinkingLevel::kHigh;
  req.sampling.max_tokens = 2048;
  req.tools = {
      ToolSchema{
          .name = "read",
          .description = "Read file",
          .parameters_json =
              R"({"$schema":"http://json-schema.org/draft-07/schema#","type":"object","additionalProperties":false,"properties":{"path":{"type":"string"}}})"},
  };
  req.messages = {
      ModelMessage{
          .role = MessageRole::kUser,
          .content_blocks = {TextBlock{.text = "read file"},
                             ImageBlock{.data = "CCCC",
                                        .mime_type = "image/png"}},
      },
      ModelMessage{
          .role = MessageRole::kAssistant,
          .blocks = {ThinkingBlock{.thinking = "reasoning text",
                                   .signature = "thought_sig_1"},
                     TextBlock{.text = "ok", .signature = "text_sig_1"},
                     ToolUseBlock{.id = "g_call_1",
                                  .name = "read",
                                  .input_json = R"({"path":"main.cpp"})"}},
      },
      ModelMessage{
          .role = MessageRole::kTool,
          .content = "int main() {}",
          .tool_call_id = "g_call_1",
      },
  };

  auto encoded = GeminiAdapter::EncodeRequestJson(req);
  REQUIRE(encoded.has_value());
  glz::generic doc = ParseJson(*encoded);

  CHECK(doc["systemInstruction"]["parts"].get_array()[0]["text"].get_string() ==
        "Be concise.");
  const auto& decl =
      doc["tools"].get_array()[0]["functionDeclarations"].get_array()[0];
  CHECK(decl["name"].get_string() == "read");
  CHECK(!decl["parameters"].get_object().contains("$schema"));
  CHECK(!decl["parameters"].get_object().contains("additionalProperties"));

  CHECK(doc["generationConfig"]["thinkingConfig"]["includeThoughts"]
            .get_boolean() == true);
  CHECK(
      doc["generationConfig"]["thinkingConfig"]["thinkingBudget"].get_number() >
      0);

  const auto& contents = doc["contents"].get_array();
  REQUIRE(contents.size() == 3);
  CHECK(contents[0]["role"].get_string() == "user");
  CHECK(contents[0]["parts"]
            .get_array()[1]["inlineData"]["mimeType"]
            .get_string() == "image/png");

  CHECK(contents[1]["role"].get_string() == "model");
  const auto& mparts = contents[1]["parts"].get_array();
  REQUIRE(mparts.size() == 3);
  CHECK(mparts[0]["thought"].get_boolean() == true);
  CHECK(mparts[0]["thoughtSignature"].get_string() == "thought_sig_1");
  CHECK(mparts[1]["thoughtSignature"].get_string() == "text_sig_1");
  CHECK(mparts[2]["functionCall"]["name"].get_string() == "read");

  CHECK(contents[2]["role"].get_string() == "user");
  const auto& fr = contents[2]["parts"].get_array()[0]["functionResponse"];
  CHECK(fr["name"].get_string() == "read");
}

TEST_CASE(
    "GeminiAdapter streams streamGenerateContent SSE chunks, signatures, "
    "usageMetadata, and errors") {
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

  GeminiAdapter adapter{*http, GeminiAdapter::Config{
                                   .base_url = server.BaseUrl(),
                                   .api_key = "goog-key-test",
                                   .pricing =
                                       ModelPricing{
                                           .input_per_million = 1.25,
                                           .output_per_million = 10.0,
                                           .cache_read_per_million = 0.31,
                                       },
                               }};

  InferenceRequest req;
  req.model = "gemini/gemini-2.5-pro";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};

  SUBCASE("decodes thought, thoughtSignature, text, functionCall, usage") {
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks =
            {"data: "
             "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":["
             "{\"text\":\"Thinking step\",\"thought\":true,"
             "\"thoughtSignature\":\"gsig_1\"},"
             "{\"text\":\"Hello Gemini\",\"thoughtSignature\":\"tsig_2\"}"
             "]}}]}\n\n",
             "data: "
             "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":["
             "{\"functionCall\":{\"name\":\"ls\",\"args\":{\"path\":\".\"}}}"
             "]},\"finishReason\":\"STOP\"}],"
             "\"usageMetadata\":{\"promptTokenCount\":500,"
             "\"cachedContentTokenCount\":300,\"candidatesTokenCount\":25,"
             "\"thoughtsTokenCount\":15}}\n\n"},
    };

    std::string text;
    std::string text_sig;
    std::string reasoning;
    std::string think_sig;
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
                         if (const auto* tsg = std::get_if<TextSignature>(&ev))
                           text_sig += tsg->signature;
                         if (const auto* rd = std::get_if<ReasoningDelta>(&ev))
                           reasoning += rd->text;
                         if (const auto* ths =
                                 std::get_if<ThinkingSignature>(&ev))
                           think_sig += ths->signature;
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
    CHECK(last_req.find(
              "POST "
              "/v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse ") !=
          std::string::npos);
    CHECK(last_req.find("x-goog-api-key: goog-key-test") != std::string::npos);
    CHECK(reasoning == "Thinking step");
    CHECK(think_sig == "gsig_1");
    CHECK(text == "Hello Gemini");
    CHECK(text_sig == "tsig_2");
    REQUIRE(calls.size() == 1);
    CHECK(calls[0].name == "ls");
    CHECK(calls[0].arguments == R"({"path":"."})");
    REQUIRE(usage.has_value());
    CHECK(usage->input == 200);
    CHECK(usage->cache_read == 300);
    CHECK(usage->reasoning == 15);
    CHECK(usage->output == 40);
    CHECK(finish == FinishReason::kToolCalls);
  }

  SUBCASE("classifies RESOURCE_EXHAUSTED as kRateLimited") {
    next_script = pike::testing::HttpResponseScript{
        .status = 429,
        .status_text = "Too Many Requests",
        .chunks =
            {R"([{"error":{"code":429,"message":"Quota exceeded","status":"RESOURCE_EXHAUSTED"}}])"},
    };
    pike::Status st = pike::Ok();
    auto op = pike::StartTask(loop, adapter.Stream(req, {}),
                              [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(!st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kRateLimited);
  }
}

TEST_CASE(
    "GeminiAdapter enforces require_api_key by default and omits empty "
    "x-goog-api-key when require_api_key is false") {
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
                {"data: {\"candidates\":[{\"content\":{\"role\":\"model\","
                 "\"parts\":[{\"text\":\"ok\"}]},\"finishReason\":\"STOP\"}]}"
                 "\n\n"},
        };
      }};
  REQUIRE(server.ok());

  InferenceRequest req;
  req.model = "gemini-local";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "ping"}};

  // Default require_api_key=true fails closed on empty api_key.
  GeminiAdapter auth_required{
      *http, GeminiAdapter::Config{.base_url = server.BaseUrl()}};
  pike::Status missing_st = pike::Ok();
  auto missing_op = pike::StartTask(
      loop, auth_required.Stream(req, {}),
      [&missing_st](pike::Status res) { missing_st = std::move(res); });
  REQUIRE(loop.RunUntil(missing_op.op,
                        pike::EventLoop::Now() + std::chrono::seconds{2})
              .has_value());
  REQUIRE(!missing_st.has_value());
  CHECK(missing_st.error().code == pike::ErrorCode::kAuthError);

  // require_api_key=false allows empty api_key, omits x-goog-api-key, and
  // forwards extra_headers.
  GeminiAdapter unauth{
      *http, GeminiAdapter::Config{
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
  CHECK(last_req.find("x-goog-api-key:") == std::string::npos);
  CHECK(last_req.find("authorization: Bearer gw-token") != std::string::npos);
}
