#include <doctest/doctest.h>

#include "JsonTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/Json.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

enum class LoopProtocol {
  kChatCompletions,
  kResponses,
  kAnthropicMessages,
  kGeminiGenerateContent,
};

constexpr LoopProtocol kProtocols[] = {LoopProtocol::kChatCompletions,
                                       LoopProtocol::kResponses};

std::string_view ProtocolConfigName(LoopProtocol p) {
  switch (p) {
    case LoopProtocol::kChatCompletions:
      return "openai_chat_completions";
    case LoopProtocol::kResponses:
      return "openai_responses";
    case LoopProtocol::kAnthropicMessages:
      return "anthropic_messages";
    case LoopProtocol::kGeminiGenerateContent:
      return "gemini_generate_content";
  }
  return "";
}

std::string_view ProtocolLabel(LoopProtocol p) {
  switch (p) {
    case LoopProtocol::kChatCompletions:
      return "chat_completions";
    case LoopProtocol::kResponses:
      return "responses";
    case LoopProtocol::kAnthropicMessages:
      return "anthropic_messages";
    case LoopProtocol::kGeminiGenerateContent:
      return "gemini_generate_content";
  }
  return "";
}

constexpr std::string_view kObjectSchema =
    R"({"type":"object","properties":{"branch":{"type":"string"}},"required":["branch"]})";

HttpResponseScript SseScript(std::vector<std::string> chunks) {
  return HttpResponseScript{
      .status = 200,
      .status_text = "OK",
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = std::move(chunks),
  };
}

std::string ChatChunk(std::string_view content, bool has_content,
                      std::optional<std::string_view> finish_reason) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("model", "gen-1");
  w.BeginArray("choices");
  w.BeginObject();
  w.BeginObject("delta");
  if (has_content) w.Field("content", content);
  w.EndObject();
  if (finish_reason.has_value()) {
    w.Field("finish_reason", *finish_reason);
  } else {
    w.NullField("finish_reason");
  }
  w.EndObject();
  w.EndArray();
  w.BeginObject("usage");
  w.Field("prompt_tokens", 10);
  w.Field("completion_tokens", 5);
  w.Field("total_tokens", 15);
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

std::string ChatToolCallsChunk() {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("model", "gen-1");
  w.BeginArray("choices");
  w.BeginObject();
  w.BeginObject("delta");
  w.BeginArray("tool_calls");
  w.BeginObject();
  w.Field("index", 0);
  w.Field("id", "call_1");
  w.Field("type", "function");
  w.BeginObject("function");
  w.Field("name", "read");
  w.Field("arguments", R"({"path":"README.md"})");
  w.EndObject();
  w.EndObject();
  w.EndArray();
  w.EndObject();
  w.Field("finish_reason", "tool_calls");
  w.EndObject();
  w.EndArray();
  w.EndObject();
  return w.Finish();
}

HttpResponseScript ChatReplyScript(
    std::string_view content,
    pike::ai::FinishReason reason = pike::ai::FinishReason::kStop) {
  const std::string_view finish = pike::ai::FinishReasonName(reason);
  const std::string body = "data: " + ChatChunk(content, true, std::nullopt) +
                           "\n\ndata: " + ChatChunk({}, false, finish) +
                           "\n\ndata: [DONE]\n\n";
  return SseScript({body});
}

HttpResponseScript ChatSplitReplyScript(
    const std::vector<std::string>& pieces) {
  std::vector<std::string> frames;
  for (const auto& piece : pieces) {
    frames.push_back("data: " + ChatChunk(piece, true, std::nullopt) + "\n\n");
  }
  frames.push_back("data: " + ChatChunk({}, false, "stop") + "\n\n");
  frames.push_back("data: [DONE]\n\n");
  return SseScript(std::move(frames));
}

HttpResponseScript ChatMissingFinishScript(std::string_view content) {
  const std::string body = "data: " + ChatChunk(content, true, std::nullopt) +
                           "\n\ndata: [DONE]\n\n";
  return SseScript({body});
}

HttpResponseScript ChatToolOnlyScript() {
  const std::string body =
      "data: " + ChatToolCallsChunk() + "\n\ndata: [DONE]\n\n";
  return SseScript({body});
}

std::string SseEvent(std::string_view type, std::string_view json) {
  return "event: " + std::string{type} + "\ndata: " + std::string{json} +
         "\n\n";
}

std::string ResponsesDeltaJson(std::string_view content) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "response.output_text.delta");
  w.Field("item_id", "msg_1");
  w.Field("output_index", 0);
  w.Field("content_index", 0);
  w.Field("delta", content);
  w.EndObject();
  return w.Finish();
}

std::string ResponsesTerminalJson(std::string_view type,
                                  std::string_view status,
                                  std::string_view incomplete_reason = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", type);
  w.BeginObject("response");
  w.Field("id", "resp_1");
  w.Field("model", "gen-1");
  w.Field("status", status);
  w.BeginArray("output");
  w.EndArray();
  if (!incomplete_reason.empty()) {
    w.BeginObject("incomplete_details");
    w.Field("reason", incomplete_reason);
    w.EndObject();
  }
  w.BeginObject("usage");
  w.Field("input_tokens", 10);
  w.Field("output_tokens", 5);
  w.Field("total_tokens", 15);
  w.EndObject();
  w.EndObject();
  w.EndObject();
  return w.Finish();
}

std::string ResponsesCreatedSse() {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "response.created");
  w.BeginObject("response");
  w.Field("id", "resp_1");
  w.Field("model", "gen-1");
  w.Field("status", "in_progress");
  w.EndObject();
  w.EndObject();
  return SseEvent("response.created", w.Finish());
}

HttpResponseScript ResponsesReplyScript(
    std::string_view content,
    std::string_view terminal_type = "response.completed",
    std::string_view status = "completed",
    std::string_view incomplete_reason = {}) {
  std::string body = ResponsesCreatedSse();
  if (!content.empty()) {
    body += SseEvent("response.output_text.delta", ResponsesDeltaJson(content));
  }
  body += SseEvent(terminal_type, ResponsesTerminalJson(terminal_type, status,
                                                        incomplete_reason));
  return SseScript({body});
}

HttpResponseScript ResponsesSplitReplyScript(
    const std::vector<std::string>& pieces) {
  std::vector<std::string> frames;
  frames.push_back(ResponsesCreatedSse());
  for (const auto& piece : pieces) {
    frames.push_back(
        SseEvent("response.output_text.delta", ResponsesDeltaJson(piece)));
  }
  frames.push_back(
      SseEvent("response.completed",
               ResponsesTerminalJson("response.completed", "completed")));
  return SseScript(std::move(frames));
}

HttpResponseScript ResponsesToolOnlyScript() {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "response.output_item.done");
  w.Field("output_index", 0);
  w.BeginObject("item");
  w.Field("type", "function_call");
  w.Field("id", "fc_1");
  w.Field("call_id", "call_1");
  w.Field("name", "read");
  w.Field("arguments", R"({"path":"README.md"})");
  w.EndObject();
  w.EndObject();
  std::string body = ResponsesCreatedSse();
  body += SseEvent("response.output_item.done", w.Finish());
  body += SseEvent("response.completed",
                   ResponsesTerminalJson("response.completed", "completed"));
  return SseScript({body});
}

HttpResponseScript ResponsesUnterminatedEofScript(std::string_view content) {
  std::string body = ResponsesCreatedSse();
  body += SseEvent("response.output_text.delta", ResponsesDeltaJson(content));
  return SseScript({body});
}

HttpResponseScript ResponsesIncompleteReasonScript(
    std::optional<std::string_view> reason) {
  return ResponsesReplyScript(R"({"branch":"x"})", "response.incomplete",
                              "incomplete", reason.value_or(""));
}

HttpResponseScript ResponsesCompletedStatusScript(
    std::string_view nested_status) {
  return ResponsesReplyScript(R"({"branch":"x"})", "response.completed",
                              nested_status);
}

HttpResponseScript AnthropicReplyScript(std::string_view content,
                                        bool terminate = true) {
  pike::json::Writer delta;
  delta.BeginObject();
  delta.Field("type", "content_block_delta");
  delta.Field("index", 0);
  delta.BeginObject("delta");
  delta.Field("type", "text_delta");
  delta.Field("text", content);
  delta.EndObject();
  delta.EndObject();
  std::string body = SseEvent(
      "message_start",
      R"({"type":"message_start","message":{"model":"gen-1","usage":{"input_tokens":10,"output_tokens":1}}})");
  body += SseEvent("content_block_delta", delta.Finish());
  body += SseEvent(
      "message_delta",
      R"({"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"output_tokens":5}})");
  if (terminate) {
    body += SseEvent("message_stop", R"({"type":"message_stop"})");
  }
  return SseScript({body});
}

HttpResponseScript GeminiReplyScript(std::string_view content,
                                     bool terminate = true) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("modelVersion", "gen-1");
  w.BeginArray("candidates");
  w.BeginObject();
  w.BeginObject("content");
  w.BeginArray("parts");
  w.BeginObject();
  w.Field("text", content);
  w.EndObject();
  w.EndArray();
  w.EndObject();
  if (terminate) w.Field("finishReason", "STOP");
  w.EndObject();
  w.EndArray();
  w.BeginObject("usageMetadata");
  w.Field("promptTokenCount", 10);
  w.Field("candidatesTokenCount", 5);
  w.Field("totalTokenCount", 15);
  w.EndObject();
  w.EndObject();
  return SseScript({"data: " + w.Finish() + "\n\n"});
}

HttpResponseScript ToolOnlyScript(LoopProtocol p) {
  return p == LoopProtocol::kChatCompletions ? ChatToolOnlyScript()
                                             : ResponsesToolOnlyScript();
}

HttpResponseScript ReplyScript(
    LoopProtocol p, std::string_view content,
    pike::ai::FinishReason reason = pike::ai::FinishReason::kStop) {
  if (p == LoopProtocol::kChatCompletions) {
    return ChatReplyScript(content, reason);
  }
  if (reason == pike::ai::FinishReason::kLength) {
    return ResponsesReplyScript(content, "response.incomplete", "incomplete",
                                "max_output_tokens");
  }
  if (reason == pike::ai::FinishReason::kContentFilter) {
    return ResponsesReplyScript(content, "response.incomplete", "incomplete",
                                "content_filter");
  }
  return ResponsesReplyScript(content);
}

std::string BuildRequest(std::string_view prompt,
                         std::optional<std::string_view> schema_json,
                         std::string_view schema_name = "branch_name",
                         std::optional<bool> strict = true,
                         std::string_view investigate_cwd = {}) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("prompt", prompt);
  w.Field("system_prompt", "Be concise.");
  w.Field("timeout_ms", std::uint64_t{5000});
  if (!investigate_cwd.empty()) {
    w.BeginObject("investigate");
    w.Field("cwd", investigate_cwd);
    w.Field("max_turns", 4);
    w.Field("timeout_ms", std::uint64_t{10000});
    w.EndObject();
  }
  if (schema_json.has_value()) {
    w.BeginObject("output_schema");
    if (!schema_name.empty()) w.Field("name", schema_name);
    w.RawField("json_schema", *schema_json);
    if (strict.has_value()) w.Field("strict", *strict);
    w.EndObject();
  }
  w.EndObject();
  return w.Finish();
}

struct CliCall {
  pike::test::RunResult proc{};
  std::size_t requests{0};
  std::size_t posts{0};
  std::string last_body{};
};

class LoopbackGatewayFixture {
 public:
  LoopbackGatewayFixture(LoopProtocol protocol, const std::string& cwd)
      : protocol_(protocol),
        cwd_(cwd),
        server_(loop_,
                [this](std::string_view raw) { return OnRequest(raw); }) {
    REQUIRE(server_.ok());
    pike::json::Writer cfg;
    cfg.BeginObject();
    cfg.Field("default_provider", "gw");
    cfg.Field("default_model", "gw/gen-1");
    cfg.BeginObject("providers");
    cfg.BeginObject("gw");
    cfg.Field("protocol", ProtocolConfigName(protocol_));
    const bool versioned_base =
        protocol_ != LoopProtocol::kAnthropicMessages &&
        protocol_ != LoopProtocol::kGeminiGenerateContent;
    cfg.Field("base_url", server_.BaseUrl() + (versioned_base ? "/v1" : ""));
    cfg.BeginArray("models");
    cfg.BeginObject();
    cfg.Field("id", "gen-1");
    cfg.BeginArray("input_modalities");
    cfg.Elem("text");
    cfg.EndArray();
    cfg.EndObject();
    cfg.EndArray();
    cfg.EndObject();
    cfg.EndObject();
    cfg.EndObject();
    cli_.WriteConfig(cfg.Finish());
  }

  CliCall RunJson(std::string_view request_json, HttpResponseScript script) {
    const std::size_t before_req = request_count_;
    const std::size_t before_posts = post_count_;
    const std::size_t before_bodies = bodies_.size();
    scripts_.push_back(std::move(script));
    auto proc = pike::test::RunPikeOnLoop(
        loop_, {"generate", "--json", "--offline"}, Env(), cwd_, request_json);
    return Collect(proc, before_req, before_posts, before_bodies);
  }

  CliCall RunArgs(const std::vector<std::string>& args,
                  std::string_view stdin_text, HttpResponseScript script) {
    const std::size_t before_req = request_count_;
    const std::size_t before_posts = post_count_;
    const std::size_t before_bodies = bodies_.size();
    scripts_.push_back(std::move(script));
    auto proc = pike::test::RunPikeOnLoop(loop_, args, Env(), cwd_, stdin_text);
    return Collect(proc, before_req, before_posts, before_bodies);
  }

 private:
  std::vector<std::string> Env() const {
    return cli_.Env({"PATH=/usr/bin:/bin", "OPENAI_API_KEY=test-gateway-key",
                     "NO_PROXY=127.0.0.1"});
  }

  HttpResponseScript OnRequest(std::string_view raw) {
    ++request_count_;
    if (raw.starts_with("POST ")) ++post_count_;
    const std::size_t sep = raw.find("\r\n\r\n");
    bodies_.push_back(sep == std::string_view::npos
                          ? std::string{}
                          : std::string{raw.substr(sep + 4U)});
    if (scripts_.empty()) {
      return HttpResponseScript{.status = 500,
                                .status_text = "Unexpected extra request",
                                .chunks = {R"({"error":"extra"})"}};
    }
    HttpResponseScript script = std::move(scripts_.front());
    scripts_.erase(scripts_.begin());
    return script;
  }

  CliCall Collect(pike::test::RunResult proc, std::size_t before_req,
                  std::size_t before_posts, std::size_t before_bodies) const {
    return CliCall{.proc = std::move(proc),
                   .requests = request_count_ - before_req,
                   .posts = post_count_ - before_posts,
                   .last_body = bodies_.size() > before_bodies ? bodies_.back()
                                                               : std::string{}};
  }

  LoopProtocol protocol_;
  std::string cwd_;
  pike::test::IsolatedCliEnv cli_{};
  pike::EventLoop loop_;
  LoopbackHttpServer server_;
  std::size_t request_count_{0};
  std::size_t post_count_{0};
  std::vector<std::string> bodies_;
  std::vector<HttpResponseScript> scripts_;
};

void CheckSinglePostBoundary(const CliCall& call) {
  CHECK(call.requests == 1U);
  CHECK(call.posts == 1U);
}

void CheckNativeSchemaWire(LoopProtocol p, const std::string& body,
                           std::string_view expected_name,
                           const pike::json::Value& expected_schema,
                           bool expected_strict) {
  const auto req = pike::test::ParseJson(body);
  if (p == LoopProtocol::kChatCompletions) {
    const auto& rf = pike::test::RequireField(req, "response_format");
    CHECK(rf.GetString("type").value_or("") == "json_schema");
    const auto& js = pike::test::RequireField(rf, "json_schema");
    CHECK(js.GetString("name").value_or("") == expected_name);
    CHECK(pike::test::RequireField(js, "schema") == expected_schema);
    CHECK(js.GetBool("strict") == expected_strict);
    const auto& msgs = pike::test::RequireArray(req, "messages");
    REQUIRE(msgs.size() == 2U);
    CHECK(msgs[0].GetString("content").value_or("") == "Be concise.");
  } else {
    const auto& format = pike::test::JsonPath(req, "text", "format");
    CHECK(format.GetString("type").value_or("") == "json_schema");
    CHECK(format.GetString("name").value_or("") == expected_name);
    CHECK(pike::test::RequireField(format, "schema") == expected_schema);
    CHECK(format.GetBool("strict") == expected_strict);
    CHECK(req.GetString("instructions").value_or("") == "Be concise.");
  }
}

void CheckRejectedStructured(LoopProtocol p, const CliCall& call) {
  CAPTURE(ProtocolLabel(p));
  CHECK(call.proc.exit_code == 1);
  CheckSinglePostBoundary(call);
  const auto parsed = pike::json::Parse(call.proc.stdout_text);
  CHECK_MESSAGE(
      parsed.has_value(),
      "expected JSON error envelope on stdout, got: " << call.proc.stdout_text);
  if (parsed.has_value()) {
    CHECK(parsed->Contains("error"));
    CHECK_FALSE(parsed->Contains("json"));
  }
}

}  // namespace

TEST_CASE("Generate reports Gateway failures without echoed request data") {
  pike::test::TempDir cwd;
  for (const auto protocol : kProtocols) {
    CAPTURE(ProtocolLabel(protocol));
    LoopbackGatewayFixture gateway{protocol, cwd.Path()};
    constexpr std::string_view echo =
        "DIAGNOSTIC-FIXTURE test-gateway-key PROMPT-FIXTURE";
    const std::string json =
        R"({"error":{"code":"unknown-FIXTURE","message":")" +
        std::string{echo} + "\"}}";
    const auto check = [&](HttpResponseScript reply, std::string_view code,
                           std::string_view fact) {
      const auto call = gateway.RunJson(
          BuildRequest("PROMPT-FIXTURE", std::nullopt), std::move(reply));
      CheckRejectedStructured(protocol, call);
      CHECK(call.last_body.contains("PROMPT-FIXTURE"));
      const auto error = pike::test::JsonPath(
          pike::test::ParseJson(call.proc.stdout_text), "error");
      CHECK(error.GetString("code") == code);
      CHECK(error.GetString("message").value_or("").contains(fact));
      if (code == "auth_error") {
        CHECK(error.GetInt64("http_status") == 401);
        CHECK_FALSE(call.proc.stdout_text.contains("retry after"));
      }
      if (code == "rate_limited") {
        CHECK(error.GetInt64("http_status") == 429);
        CHECK(call.proc.stdout_text.contains("retry after 1250 ms"));
      }
      for (const auto marker : {"DIAGNOSTIC-FIXTURE", "test-gateway-key",
                                "PROMPT-FIXTURE", "unknown-FIXTURE"}) {
        CHECK_FALSE(call.proc.stdout_text.contains(marker));
        CHECK_FALSE(call.proc.stderr_text.contains(marker));
      }
    };
    SUBCASE("HTTP errors") {
      check({.status = 400, .chunks = {json}}, "invalid_argument", "HTTP 400");
      check({.status = 400, .chunks = {std::string{echo}}}, "invalid_argument",
            "HTTP 400");
      check({.status = 413, .chunks = {json}}, "upstream_bad_request",
            "HTTP 413");
      check(
          {.status = 413,
           .chunks =
               {R"({"error":{"code":"context_length_exceeded","message":"DIAGNOSTIC-FIXTURE"}})"}},
          "context_length_exceeded", "HTTP 413");
      check({.status = 413, .chunks = {std::string{echo}}},
            "upstream_bad_request", "HTTP 413");
    }
    SUBCASE("Stream errors") {
      check(SseScript({"data: {\"type\":\"error\"," + json.substr(1) + "\n\n"}),
            protocol == LoopProtocol::kChatCompletions
                ? "upstream_bad_request"
                : "upstream_server_error",
            "Gateway stream");
      if (protocol == LoopProtocol::kResponses) {
        check(SseScript({"data: {\"type\":\"response.failed\",\"response\":" +
                         json + "}\n\n"}),
              "upstream_server_error", "Gateway stream");
      }
    }
    SUBCASE("Retry delay") {
      check(
          {.status = 429,
           .headers = {{"Retry-After", "1.25"}},
           .chunks =
               {R"({"error":{"code":"rate_limit_exceeded","message":"DIAGNOSTIC-FIXTURE"}})"}},
          "rate_limited", "rate_limit_exceeded");
      check(
          {.status = 401,
           .headers = {{"Retry-After", "1e100"}},
           .chunks =
               {R"({"error":{"type":"invalid_api_key","message":"test-gateway-key"}})"}},
          "auth_error", "invalid_api_key");
    }
    SUBCASE("Unknown termination") {
      check(
          SseScript(
              {protocol == LoopProtocol::kChatCompletions
                   ? R"(data: {"choices":[{"finish_reason":"DIAGNOSTIC-FIXTURE"}]})"
                     "\n\n"
                   : R"(data: {"type":"response.completed","response":{"status":"DIAGNOSTIC-FIXTURE"}})"
                     "\n\n"}),
          "protocol_error",
          protocol == LoopProtocol::kChatCompletions ? "finish_reason"
                                                     : "unexpected status");
    }
  }
}

TEST_CASE("Generate keeps Gateway transport and protocol facts safe") {
  pike::test::TempDir cwd;
  for (const auto protocol : kProtocols) {
    CAPTURE(ProtocolLabel(protocol));
    LoopbackGatewayFixture gateway{protocol, cwd.Path()};
    const auto request = BuildRequest("Generate", std::nullopt);
    SUBCASE("Truncated HTTP error retains header facts") {
      const auto call = gateway.RunJson(
          request,
          {.status = 429,
           .headers = {{"Content-Length", "1000"}, {"Retry-After", "3"}},
           .chunks = {R"({"error":{"message":"test-gateway-key"}})"}});
      CheckRejectedStructured(protocol, call);
      CHECK(call.proc.stdout_text.contains("HTTP 429"));
      CHECK(call.proc.stdout_text.contains("retry after 3000 ms"));
      CHECK_FALSE(call.proc.stdout_text.contains("test-gateway-key"));
      CHECK_FALSE(call.proc.stderr_text.contains("test-gateway-key"));
    }
    SUBCASE("Null error on a normal delta") {
      auto script = protocol == LoopProtocol::kChatCompletions
                        ? ChatReplyScript("answer")
                        : ResponsesReplyScript("answer");
      auto& data = script.chunks.front();
      data.insert(data.find('{') + 1, R"("error":null,)");
      const auto call = gateway.RunJson(request, std::move(script));
      CHECK(call.proc.exit_code == 0);
      CHECK(call.proc.stdout_text.contains("answer"));
    }
    SUBCASE("Quota rejection does not retry with a different schema") {
      const auto call = gateway.RunJson(
          BuildRequest("Generate", kObjectSchema),
          {.status = 402,
           .chunks = {
               R"({"error":{"code":"insufficient_quota","message":"test-gateway-key"}})"}});
      CheckRejectedStructured(protocol, call);
      CHECK(call.proc.stdout_text.contains("insufficient_quota"));
      CHECK_FALSE(call.proc.stdout_text.contains("test-gateway-key"));
    }
  }
}

TEST_CASE("Generate omits malformed Gateway tool names and arguments") {
  pike::test::TempDir cwd;
  LoopbackGatewayFixture gateway{LoopProtocol::kChatCompletions, cwd.Path()};
  const auto call = gateway.RunArgs(
      {"generate", "--offline", "--prompt", "hello"}, "",
      SseScript(
          {R"(data: {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"a","function":{"name":"NAME-FIXTURE","arguments":"ARGUMENT-FIXTURE"}}]},"finish_reason":"tool_calls"}]})"
           "\n\n"}));
  CheckSinglePostBoundary(call);
  CHECK(call.proc.exit_code == 1);
  CHECK(call.proc.stderr_text.contains("arguments"));
  for (const auto* marker : {"NAME-FIXTURE", "ARGUMENT-FIXTURE"}) {
    CHECK_FALSE(call.proc.stderr_text.contains(marker));
    CHECK_FALSE(call.proc.stdout_text.contains(marker));
  }
}

TEST_CASE("Discovery reports Gateway status without the error body") {
  pike::test::TempDir cwd;
  for (const auto protocol : kProtocols) {
    CAPTURE(ProtocolLabel(protocol));
    LoopbackGatewayFixture gateway{protocol, cwd.Path()};
    SUBCASE("Error envelope with successful HTTP status") {
      const auto call = gateway.RunArgs(
          {"--list-models", "--refresh"}, "",
          {.chunks = {
               R"({"data":[{"id":"unexpected-model"}],"error":{"code":"invalid_api_key","message":"test-gateway-key"}})"}});
      CHECK(call.requests == 1U);
      CHECK(call.proc.stderr_text.contains("HTTP 200"));
      CHECK(call.proc.stderr_text.contains("invalid_api_key"));
      CHECK_FALSE(call.proc.stdout_text.contains("unexpected-model"));
      CHECK_FALSE(call.proc.stderr_text.contains("test-gateway-key"));
    }
    SUBCASE("HTTP failure") {
      const auto call = gateway.RunArgs(
          {"--list-models", "--refresh"}, "",
          {.status = 429,
           .headers = {{"Retry-After-Ms", "750"}},
           .chunks = {
               R"({"error":{"code":"rate_limit_exceeded","message":"test-gateway-key"}})"}});
      CHECK(call.requests == 1U);
      CHECK(call.posts == 0U);
      CHECK(call.proc.exit_code == 0);
      CHECK(call.proc.stdout_text.contains("gen-1"));
      CHECK_FALSE(call.proc.stdout_text.contains("test-gateway-key"));
      CHECK_FALSE(call.proc.stderr_text.contains("test-gateway-key"));
      CHECK(call.proc.stderr_text.contains("Gateway Model Discovery"));
      CHECK(call.proc.stderr_text.contains("HTTP 429"));
      CHECK(call.proc.stderr_text.contains("rate_limit_exceeded"));
      CHECK(call.proc.stderr_text.contains("retry after 750 ms"));
    }
  }
}

TEST_CASE(
    "Generate structured result accepts one complete JSON value of any JSON "
    "type") {
  struct Case {
    std::string_view label;
    std::string_view reply;
    std::string_view expected_json;
  };
  const std::vector<Case> cases = {
      {"object", R"({"branch":"feat/strict-json"})",
       R"({"branch":"feat/strict-json"})"},
      {"nested object with reordered keys", R"({"b":[1,2],"a":"x"})",
       R"({"a":"x","b":[1,2]})"},
      {"array", R"([1,"two",false,null])", R"([1,"two",false,null])"},
      {"string", R"("hello \"json\" world")", R"("hello \"json\" world")"},
      {"fractional number", "-12.5", "-12.5"},
      {"64-bit integer", "9007199254740993", "9007199254740993"},
      {"boolean true", "true", "true"},
      {"boolean false", "false", "false"},
      {"null", "null", "null"},
      {"JSON whitespace around object",
       " \t\r\n{\"branch\":\"feat/strict-json\"}\r\n\t ",
       R"({"branch":"feat/strict-json"})"},
      {"JSON whitespace around primitive", "\n\t 42 \r\n ", "42"},
  };

  for (const LoopProtocol p : kProtocols) {
    pike::test::TempDir cwd;
    LoopbackGatewayFixture gw{p, cwd.Path()};
    CAPTURE(ProtocolLabel(p));
    for (const auto& tc : cases) {
      CAPTURE(tc.label);
      const auto call =
          gw.RunJson(BuildRequest("Generate structured result", kObjectSchema),
                     ReplyScript(p, tc.reply));
      CHECK(call.proc.exit_code == 0);
      CheckSinglePostBoundary(call);
      if (call.proc.exit_code != 0) continue;
      const auto env = pike::test::ParseJson(call.proc.stdout_text);
      CHECK(env.GetString("text").value_or("") == tc.reply);
      const auto& j = pike::test::RequireField(env, "json");
      CHECK(j == pike::test::ParseJson(tc.expected_json));
      CheckNativeSchemaWire(p, call.last_body, "branch_name",
                            pike::test::ParseJson(kObjectSchema), true);
    }

    SUBCASE("value assembled from multiple text deltas across TCP chunks") {
      const std::vector<std::string> pieces = {"{\"br", "anch\":\"feat/",
                                               "split\"}"};
      const auto call =
          gw.RunJson(BuildRequest("Generate structured result", kObjectSchema),
                     p == LoopProtocol::kChatCompletions
                         ? ChatSplitReplyScript(pieces)
                         : ResponsesSplitReplyScript(pieces));
      CHECK(call.proc.exit_code == 0);
      CheckSinglePostBoundary(call);
      if (call.proc.exit_code == 0) {
        const auto env = pike::test::ParseJson(call.proc.stdout_text);
        CHECK(pike::test::RequireField(env, "json") ==
              pike::test::ParseJson(R"({"branch":"feat/split"})"));
      }
    }
  }
}

TEST_CASE(
    "Generate structured result rejects replies that are not exactly one JSON "
    "value") {
  const auto check_rejected = [](const std::vector<std::string_view>& replies) {
    for (const LoopProtocol p : kProtocols) {
      pike::test::TempDir cwd;
      LoopbackGatewayFixture gw{p, cwd.Path()};
      CAPTURE(ProtocolLabel(p));
      for (const auto reply : replies) {
        CAPTURE(reply);
        const auto call = gw.RunJson(
            BuildRequest("Generate structured result", kObjectSchema),
            ReplyScript(p, reply));
        CheckRejectedStructured(p, call);
      }
    }
  };

  SUBCASE("markdown fences") {
    check_rejected(
        {"```json\n{\"branch\":\"x\"}\n```", "```\n{\"branch\":\"x\"}\n```"});
  }

  SUBCASE("prose before or after a value") {
    check_rejected({"Here is the JSON: {\"branch\":\"x\"}",
                    "{\"branch\":\"x\"}\nDone.",
                    "Result: {\"branch\":\"x\"} ({note})"});
  }

  SUBCASE("multiple JSON values") {
    check_rejected({"{\"branch\":\"one\"} {\"branch\":\"two\"}",
                    "{\"a\":1}\n[1,2]", "true false", "1 2"});
  }

  SUBCASE("non-JSON whitespace") {
    check_rejected({"\v{\"branch\":\"x\"}", "{\"branch\":\"x\"}\f",
                    "\xC2\xA0{\"branch\":\"x\"}",
                    "\xEF\xBB\xBF{\"branch\":\"x\"}"});
  }

  SUBCASE("malformed or truncated JSON") {
    check_rejected({"{\"branch\":}", "{branch:\"x\"}", "{'branch':'x'}",
                    "[1, 2,]", "01", "NaN", "Infinity", "hello world",
                    "{\"branch\":\"unterminated", "{\"branch\":", "tru"});
  }

  SUBCASE("empty or whitespace-only reply") { check_rejected({"", " \n\t "}); }
}

TEST_CASE(
    "Generate rejects incomplete or abnormal completion even with parseable "
    "text") {
  for (const LoopProtocol p : kProtocols) {
    pike::test::TempDir cwd;
    LoopbackGatewayFixture gw{p, cwd.Path()};
    CAPTURE(ProtocolLabel(p));

    SUBCASE(
        "length truncation with parseable text fails with and without schema") {
      for (const std::string_view text :
           {std::string_view{R"({"branch":"ok"})"}, std::string_view{"42"}}) {
        CAPTURE(text);
        const auto with_schema =
            gw.RunJson(BuildRequest("Generate", kObjectSchema),
                       ReplyScript(p, text, pike::ai::FinishReason::kLength));
        CheckRejectedStructured(p, with_schema);

        const auto plain =
            gw.RunJson(BuildRequest("Generate", std::nullopt),
                       ReplyScript(p, text, pike::ai::FinishReason::kLength));
        CHECK(plain.proc.exit_code == 1);
        CheckSinglePostBoundary(plain);
      }
    }

    SUBCASE("refusal or content filtering with parseable text fails") {
      const std::string_view text = R"({"branch":"blocked"})";
      const auto with_schema = gw.RunJson(
          BuildRequest("Generate", kObjectSchema),
          ReplyScript(p, text, pike::ai::FinishReason::kContentFilter));
      CheckRejectedStructured(p, with_schema);

      const auto plain = gw.RunJson(
          BuildRequest("Generate", std::nullopt),
          ReplyScript(p, text, pike::ai::FinishReason::kContentFilter));
      CHECK(plain.proc.exit_code == 1);
      CheckSinglePostBoundary(plain);
    }

    SUBCASE("tool-only reply fails with and without schema") {
      const auto with_schema = gw.RunJson(
          BuildRequest("Generate", kObjectSchema), ToolOnlyScript(p));
      CheckRejectedStructured(p, with_schema);

      const auto plain =
          gw.RunJson(BuildRequest("Generate", std::nullopt), ToolOnlyScript(p));
      CHECK(plain.proc.exit_code == 1);
      CheckSinglePostBoundary(plain);
    }

    SUBCASE("empty reply fails with and without schema") {
      const auto with_schema = gw.RunJson(
          BuildRequest("Generate", kObjectSchema), ReplyScript(p, ""));
      CheckRejectedStructured(p, with_schema);

      const auto plain = gw.RunJson(BuildRequest("Generate", std::nullopt),
                                    ReplyScript(p, ""));
      CHECK(plain.proc.exit_code == 1);
      CheckSinglePostBoundary(plain);
    }
  }
}

TEST_CASE("Generate Responses rejects missing or anomalous terminal evidence") {
  const LoopProtocol p = LoopProtocol::kResponses;

  SUBCASE("EOF after text delta without response.completed or incomplete") {
    pike::test::TempDir cwd;
    LoopbackGatewayFixture gw{p, cwd.Path()};
    const auto with_schema =
        gw.RunJson(BuildRequest("Generate", kObjectSchema),
                   ResponsesUnterminatedEofScript(R"({"branch":"x"})"));
    CheckRejectedStructured(p, with_schema);

    const auto plain = gw.RunJson(BuildRequest("Generate", std::nullopt),
                                  ResponsesUnterminatedEofScript("plain text"));
    CHECK(plain.proc.exit_code == 1);
    CheckSinglePostBoundary(plain);
  }

  SUBCASE("response.incomplete with missing or unknown reason fails") {
    for (const std::optional<std::string_view> reason :
         {std::optional<std::string_view>{std::nullopt},
          std::optional<std::string_view>{std::string_view{"future_reason"}}}) {
      pike::test::TempDir cwd;
      LoopbackGatewayFixture gw{p, cwd.Path()};
      CAPTURE(reason.value_or("<missing>"));
      const auto call = gw.RunJson(BuildRequest("Generate", kObjectSchema),
                                   ResponsesIncompleteReasonScript(reason));
      CheckRejectedStructured(p, call);
    }
  }

  SUBCASE("response.completed with anomalous nested status fails") {
    for (const std::string_view st :
         {std::string_view{"failed"}, std::string_view{"cancelled"},
          std::string_view{"incomplete"}}) {
      pike::test::TempDir cwd;
      LoopbackGatewayFixture gw{p, cwd.Path()};
      CAPTURE(st);
      const auto call = gw.RunJson(BuildRequest("Generate", kObjectSchema),
                                   ResponsesCompletedStatusScript(st));
      CheckRejectedStructured(p, call);
    }
  }
}

TEST_CASE("Investigate rejects incomplete or empty final replies") {
  const auto check_rejected = [](std::string_view reply,
                                 pike::ai::FinishReason reason,
                                 std::optional<std::string_view> schema) {
    for (const LoopProtocol p : kProtocols) {
      pike::test::TempDir cwd;
      LoopbackGatewayFixture gw{p, cwd.Path()};
      CAPTURE(ProtocolLabel(p));
      const auto call =
          gw.RunJson(BuildRequest("Inspect and report", schema, "branch_name",
                                  true, cwd.Path()),
                     ReplyScript(p, reply, reason));
      CheckRejectedStructured(p, call);
    }
  };

  SUBCASE("length-truncated final reply with parseable text") {
    check_rejected(R"({"branch":"ok"})", pike::ai::FinishReason::kLength,
                   kObjectSchema);
  }

  SUBCASE("content-filtered final reply with parseable text") {
    check_rejected(R"({"branch":"ok"})", pike::ai::FinishReason::kContentFilter,
                   kObjectSchema);
  }

  SUBCASE("empty final reply with output_schema fails without synthesis") {
    for (const std::string_view reply :
         {std::string_view{""}, std::string_view{" \n\t "}}) {
      CAPTURE(reply);
      check_rejected(reply, pike::ai::FinishReason::kStop, kObjectSchema);
    }
  }

  SUBCASE("empty final reply without output_schema fails") {
    for (const std::string_view reply :
         {std::string_view{""}, std::string_view{" \n\t "}}) {
      CAPTURE(reply);
      check_rejected(reply, pike::ai::FinishReason::kStop, std::nullopt);
    }
  }
}

TEST_CASE(
    "Generate rejects Anthropic and Gemini streams without terminal evidence") {
  const auto check_unterminated = [](LoopProtocol p) {
    pike::test::TempDir cwd;
    LoopbackGatewayFixture gw{p, cwd.Path()};
    CAPTURE(ProtocolLabel(p));
    const auto reply = [p](std::string_view content) {
      return p == LoopProtocol::kAnthropicMessages
                 ? AnthropicReplyScript(content, /*terminate=*/false)
                 : GeminiReplyScript(content, /*terminate=*/false);
    };

    const auto with_schema = gw.RunJson(BuildRequest("Generate", kObjectSchema),
                                        reply(R"({"branch":"x"})"));
    CheckRejectedStructured(p, with_schema);

    const auto plain =
        gw.RunJson(BuildRequest("Generate", std::nullopt), reply("plain text"));
    CHECK(plain.proc.exit_code == 1);
    CheckSinglePostBoundary(plain);
  };

  SUBCASE("Anthropic stream ends without message_stop") {
    check_unterminated(LoopProtocol::kAnthropicMessages);
  }

  SUBCASE("Gemini stream ends without finishReason") {
    check_unterminated(LoopProtocol::kGeminiGenerateContent);
  }
}

TEST_CASE(
    "Generate accepts terminated Anthropic and Gemini structured replies") {
  const auto check_terminated = [](LoopProtocol p) {
    pike::test::TempDir cwd;
    LoopbackGatewayFixture gw{p, cwd.Path()};
    CAPTURE(ProtocolLabel(p));
    const auto script = p == LoopProtocol::kAnthropicMessages
                            ? AnthropicReplyScript(R"({"branch":"ok"})")
                            : GeminiReplyScript(R"({"branch":"ok"})");
    const auto call = gw.RunJson(
        BuildRequest("Generate structured result", kObjectSchema), script);
    REQUIRE(call.proc.exit_code == 0);
    CheckSinglePostBoundary(call);
    const auto env = pike::test::ParseJson(call.proc.stdout_text);
    CHECK(pike::test::RequireField(env, "json") ==
          pike::test::ParseJson(R"({"branch":"ok"})"));
  };

  SUBCASE("Anthropic message_stop") {
    check_terminated(LoopProtocol::kAnthropicMessages);
  }

  SUBCASE("Gemini finishReason") {
    check_terminated(LoopProtocol::kGeminiGenerateContent);
  }
}

TEST_CASE(
    "Generate missing finish reason before DONE is incomplete even with "
    "parseable text") {
  const LoopProtocol p = LoopProtocol::kChatCompletions;
  pike::test::TempDir cwd;
  LoopbackGatewayFixture gw{p, cwd.Path()};

  SUBCASE("with output_schema") {
    const auto with_schema =
        gw.RunJson(BuildRequest("Generate", kObjectSchema),
                   ChatMissingFinishScript(R"({"branch":"x"})"));
    CheckRejectedStructured(p, with_schema);
  }
  SUBCASE("without output_schema") {
    const auto plain = gw.RunJson(BuildRequest("Generate", std::nullopt),
                                  ChatMissingFinishScript("plain text"));
    CHECK(plain.proc.exit_code == 1);
    CheckSinglePostBoundary(plain);
  }
}

TEST_CASE("Generate structured result leaves schema conformance to caller") {
  for (const LoopProtocol p : kProtocols) {
    pike::test::TempDir cwd;
    LoopbackGatewayFixture gw{p, cwd.Path()};
    CAPTURE(ProtocolLabel(p));

    struct Mismatch {
      std::string_view reply;
      std::string_view expected;
    };
    const std::vector<Mismatch> mismatches = {
        {R"({})", R"({})"},
        {R"({"branch":42})", R"({"branch":42})"},
        {"null", "null"},
        {"42", "42"},
        {R"("not an object")", R"("not an object")"},
    };
    for (const auto& m : mismatches) {
      CAPTURE(m.reply);
      const auto call = gw.RunJson(BuildRequest("Generate", kObjectSchema),
                                   ReplyScript(p, m.reply));
      CHECK(call.proc.exit_code == 0);
      CheckSinglePostBoundary(call);
      if (call.proc.exit_code != 0) continue;
      const auto env = pike::test::ParseJson(call.proc.stdout_text);
      CHECK(env.Contains("json"));
      CHECK(env.GetString("text").value_or("") == m.reply);
      const auto& j = pike::test::RequireField(env, "json");
      // Explicit null vs absent: `null` yields a present JSON null `json`.
      CHECK(j.IsNull() == (m.expected == "null"));
      CHECK(j == pike::test::ParseJson(m.expected));
    }
  }
}

TEST_CASE("Generate structured result forwards native schema constraints") {
  for (const LoopProtocol p : kProtocols) {
    pike::test::TempDir cwd;
    LoopbackGatewayFixture gw{p, cwd.Path()};
    CAPTURE(ProtocolLabel(p));

    SUBCASE("strict false is forwarded as the requested wire constraint") {
      const auto call = gw.RunJson(
          BuildRequest("Generate", kObjectSchema, "custom_schema", false),
          ReplyScript(p, R"({"branch":"ok"})"));
      CHECK(call.proc.exit_code == 0);
      CheckSinglePostBoundary(call);
      if (call.proc.exit_code == 0) {
        CheckNativeSchemaWire(p, call.last_body, "custom_schema",
                              pike::test::ParseJson(kObjectSchema), false);
      }
    }

    SUBCASE("omitted name and strict use documented defaults on the wire") {
      const auto call =
          gw.RunJson(BuildRequest("Generate", kObjectSchema, "", std::nullopt),
                     ReplyScript(p, R"({"branch":"ok"})"));
      CHECK(call.proc.exit_code == 0);
      CheckSinglePostBoundary(call);
      if (call.proc.exit_code == 0) {
        CheckNativeSchemaWire(p, call.last_body, "response",
                              pike::test::ParseJson(kObjectSchema), true);
      }
    }
  }
}

TEST_CASE(
    "Generate structured result is separate from the JSON output envelope") {
  for (const LoopProtocol p : kProtocols) {
    pike::test::TempDir cwd;
    LoopbackGatewayFixture gw{p, cwd.Path()};
    CAPTURE(ProtocolLabel(p));
    constexpr std::string_view kProse = "Plain prose, definitely not JSON.";

    SUBCASE("pike generate --json without output_schema wraps ordinary text") {
      const auto call = gw.RunJson(BuildRequest("Say something", std::nullopt),
                                   ReplyScript(p, kProse));
      REQUIRE(call.proc.exit_code == 0);
      CheckSinglePostBoundary(call);
      const auto env = pike::test::ParseJson(call.proc.stdout_text);
      CHECK(env.GetString("text").value_or("") == kProse);
      CHECK_FALSE(env.Contains("json"));
      const auto body = pike::test::ParseJson(call.last_body);
      CHECK_FALSE(body.Contains("response_format"));
      if (p == LoopProtocol::kResponses) {
        CHECK_FALSE(body.Contains("text"));
      }
    }

    SUBCASE("pike generate --json --prompt without schema wraps text") {
      const auto call = gw.RunArgs(
          {"generate", "--json", "--prompt", "Say something", "--offline"}, "",
          ReplyScript(p, kProse));
      REQUIRE(call.proc.exit_code == 0);
      CheckSinglePostBoundary(call);
      const auto env = pike::test::ParseJson(call.proc.stdout_text);
      CHECK(env.GetString("text").value_or("") == kProse);
      CHECK_FALSE(env.Contains("json"));
    }

    SUBCASE("plain pike generate without --json emits ordinary text") {
      const auto call =
          gw.RunArgs({"generate", "--prompt", "Say something", "--offline"}, "",
                     ReplyScript(p, kProse));
      REQUIRE(call.proc.exit_code == 0);
      CheckSinglePostBoundary(call);
      CHECK(call.proc.stdout_text == std::string{kProse} + "\n");
    }
  }
}
