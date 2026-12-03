#include "ProviderTestHelpers.hpp"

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

using pike::test::CheckMissingApiKey;
using pike::test::ParseJson;
using pike::test::PumpStream;
using pike::test::StreamCollector;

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
using pike::ai::ToolCallDelta;
using pike::ai::ToolSchema;
using pike::ai::ToolUseBlock;

}  // namespace

TEST_CASE(
    "Gemini requests sanitize schemas, preserve "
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

  pike::EventLoop loop;
  auto http = pike::HttpClient::CreateUntraced(loop);
  std::string body;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view raw) {
        body = pike::testing::ParseRecordedRequest(raw).body;
        return pike::testing::HttpResponseScript{
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"candidates\":[{\"finishReason\":\"STOP\"}]}\n\n"},
        };
      }};
  REQUIRE(server.ok());
  GeminiAdapter adapter{http,
                        {.base_url = server.BaseUrl(), .api_key = "test-key"}};
  REQUIRE(PumpStream(loop, adapter.Stream(req, {})).has_value());
  const glz::generic doc = ParseJson(body);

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

    StreamCollector stream;
    auto st = PumpStream(loop, adapter.Stream(req, stream.Callback()));
    REQUIRE(st.has_value());
    CHECK(last_req.find(
              "POST "
              "/v1beta/models/gemini-2.5-pro:streamGenerateContent?alt=sse ") !=
          std::string::npos);
    CHECK(last_req.find("x-goog-api-key: goog-key-test") != std::string::npos);
    CHECK(stream.reasoning == "Thinking step");
    CHECK(stream.thinking_signature == "gsig_1");
    CHECK(stream.text == "Hello Gemini");
    CHECK(stream.text_signature == "tsig_2");
    REQUIRE(stream.calls.size() == 1);
    CHECK(stream.calls[0].name == "ls");
    CHECK(stream.calls[0].arguments == R"({"path":"."})");
    REQUIRE(stream.usage.has_value());
    CHECK(stream.usage->input == 200);
    CHECK(stream.usage->cache_read == 300);
    CHECK(stream.usage->reasoning == 15);
    CHECK(stream.usage->output == 40);
    CHECK(stream.finish == FinishReason::kToolCalls);
  }

  SUBCASE("classifies RESOURCE_EXHAUSTED as kRateLimited") {
    next_script = pike::testing::HttpResponseScript{
        .status = 429,
        .status_text = "Too Many Requests",
        .chunks =
            {R"([{"error":{"code":429,"message":"Quota exceeded","status":"RESOURCE_EXHAUSTED"}}])"},
    };
    auto st = PumpStream(loop, adapter.Stream(req, {}));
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
  CheckMissingApiKey(loop, auth_required, req);

  // require_api_key=false allows empty api_key, omits x-goog-api-key, and
  // forwards extra_headers.
  GeminiAdapter unauth{
      *http, GeminiAdapter::Config{
                 .base_url = server.BaseUrl(),
                 .api_key = "",
                 .require_api_key = false,
                 .extra_headers = {{"authorization", "Bearer gw-token"}},
             }};
  StreamCollector stream;
  auto ok_st = PumpStream(loop, unauth.Stream(req, stream.Callback()));
  REQUIRE(ok_st.has_value());
  CHECK(stream.text == "ok");
  CHECK(last_req.find("x-goog-api-key:") == std::string::npos);
  CHECK(last_req.find("authorization: Bearer gw-token") != std::string::npos);
}

TEST_CASE("GeminiAdapter propagates SSE and tool-argument buffer overflow") {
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
  req.model = "gemini/gemini-2.5-pro";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};

  SUBCASE("oversized SSE line fails with protocol error") {
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {"data: {\"p\":\"" + std::string(512, 'A') + "\"}\n\n"},
    };
    GeminiAdapter bounded{*http,
                          {.base_url = server.BaseUrl(),
                           .api_key = "goog-key-test",
                           .max_sse_buffer_bytes = 256}};
    const auto st = PumpStream(loop, bounded.Stream(req, {}));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kProtocolError);
    CHECK_FALSE(st.error().partial_output_emitted);
  }

  SUBCASE(
      "cumulative functionCall arguments exceeding buffer cap fail with "
      "protocol error and partial_output_emitted") {
    const std::string call_event =
        "data: {\"candidates\":[{\"content\":{\"parts\":[{"
        "\"functionCall\":{\"name\":\"write\",\"args\":{\"a\":\"" +
        std::string(70, 'x') + "\"}}}]}}]}\n\n";
    next_script = pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {call_event, call_event, call_event, call_event},
    };
    GeminiAdapter bounded{*http,
                          {.base_url = server.BaseUrl(),
                           .api_key = "goog-key-test",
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
