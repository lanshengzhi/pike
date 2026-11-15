#include <doctest/doctest.h>

#include <pike/ai/ModelInfo.hpp>
#include <pike/ai/ModelRuntime.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/ai/Thinking.hpp>
#include <pike/support/EventLoop.hpp>

#include <glaze/glaze.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "LoopbackHttpServer.hpp"

namespace {

using pike::ai::FinishReason;
using pike::ai::ModelApi;
using pike::ai::ModelInfo;
using pike::ai::ModelRouteConfig;
using pike::ai::ModelRuntime;
using pike::ai::ModelRuntimeConfig;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ThinkingCapability;
using pike::ai::ThinkingLevel;
using pike::ai::ThinkingWireFormat;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

constexpr std::string_view kOpenAiReply =
    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"openai-reply\"},"
    "\"finish_reason\":null}]}\n\n"
    "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}"
    "\n\n";

constexpr std::string_view kAnthropicReply =
    "event: message_start\n"
    "data: {\"type\":\"message_start\",\"message\":{\"id\":\"msg_01\",\"type\":"
    "\"message\",\"role\":\"assistant\",\"model\":\"claude-test\",\"content\":"
    "[],\"stop_reason\":null,\"stop_sequence\":null,\"usage\":{\"input_tokens\":"
    "12,\"output_tokens\":1}}}\n\n"
    "event: content_block_start\n"
    "data: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{"
    "\"type\":\"text\",\"text\":\"\"}}\n\n"
    "event: content_block_delta\n"
    "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":"
    "\"text_delta\",\"text\":\"anthropic-reply\"}}\n\n"
    "event: content_block_stop\n"
    "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
    "event: message_delta\n"
    "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\","
    "\"stop_sequence\":null},\"usage\":{\"output_tokens\":7}}\n\n"
    "event: message_stop\n"
    "data: {\"type\":\"message_stop\"}\n\n";

HttpResponseScript OpenAiScript() {
  return HttpResponseScript{
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {std::string{kOpenAiReply}},
  };
}

HttpResponseScript AnthropicScript() {
  return HttpResponseScript{
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {std::string{kAnthropicReply}},
  };
}

std::string BodyOf(std::string_view request) {
  const std::size_t at = request.find("\r\n\r\n");
  return at == std::string_view::npos ? std::string{}
                                      : std::string{request.substr(at + 4)};
}

glz::generic ParseBody(std::string_view raw) {
  glz::generic parsed;
  constexpr auto kOpts = glz::opts{.error_on_unknown_keys = false};
  const std::string body = BodyOf(raw);
  const auto ec = glz::read<kOpts>(parsed, body);
  REQUIRE(!ec);
  return parsed;
}

std::string CollectText(ModelRuntime& runtime,
                        const pike::ai::InferenceRequest& request,
                        pike::Error* terminal = nullptr) {
  std::string text;
  const auto status =
      runtime.Stream(request, [&text](const StreamEvent& event) {
        if (const auto* delta = std::get_if<TextDelta>(&event)) {
          text += delta->text;
        }
      });
  if (!status.has_value() && terminal != nullptr) {
    *terminal = status.error();
  }
  return text;
}

pike::ai::InferenceRequest UserRequest(std::string model) {
  pike::ai::InferenceRequest request;
  request.model = std::move(model);
  request.messages.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content = "hi",
  });
  return request;
}

}  // namespace

TEST_CASE("ModelRuntime: routes one process across OpenAI endpoints and Anthropic") {
  pike::EventLoop loop;
  std::vector<std::string> openai_requests;
  std::vector<std::string> anthropic_requests;
  LoopbackHttpServer openai_server{loop, [&](std::string_view request) {
                                    openai_requests.emplace_back(request);
                                    return OpenAiScript();
                                  }};
  LoopbackHttpServer anthropic_server{loop, [&](std::string_view request) {
                                       anthropic_requests.emplace_back(request);
                                       return AnthropicScript();
                                     }};
  REQUIRE(openai_server.ok());
  REQUIRE(anthropic_server.ok());

  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());

  ModelRuntimeConfig config;
  config.default_model = "oa-a";
  config.routes = {
      ModelRouteConfig{
          .model =
              ModelInfo{
                  .id = "oa-a",
                  .api = ModelApi::kOpenAiCompat,
                  .endpoint = openai_server.BaseUrl() + "/v1",
                  .auth_ref = "TEST_OPENAI_KEY",
                  .context_window = 128000,
                  .max_output = 16384,
                  .thinking = ThinkingCapability{.max_level = ThinkingLevel::kHigh,
                                                 .wire_format =
                                                     ThinkingWireFormat::
                                                         kOpenAiEffort},
                  .router = true,
              },
          .api_key = "sk-openai",
      },
      ModelRouteConfig{
          .model =
              ModelInfo{
                  .id = "oa-a-secondary",
                  .api = ModelApi::kOpenAiCompat,
                  .endpoint = openai_server.BaseUrl() + "/v1",
                  .auth_ref = "TEST_OPENAI_KEY",
                  .context_window = 128000,
                  .max_output = 16384,
                  .thinking = ThinkingCapability{.max_level = ThinkingLevel::kHigh,
                                                 .wire_format =
                                                     ThinkingWireFormat::
                                                         kOpenAiEffort},
                  .router = true,
              },
          .api_key = "sk-openai",
      },
      ModelRouteConfig{
          .model =
              ModelInfo{
                  .id = "anth-b",
                  .api = ModelApi::kAnthropic,
                  .endpoint = anthropic_server.BaseUrl(),
                  .auth_ref = "TEST_ANTHROPIC_KEY",
                  .context_window = 200000,
                  .max_output = 64000,
                  .thinking = ThinkingCapability{.max_level = ThinkingLevel::kHigh,
                                                 .wire_format =
                                                     ThinkingWireFormat::
                                                         kAnthropicBudget},
              },
          .api_key = "sk-ant",
      },
  };

  auto runtime = ModelRuntime::Create(loop, *transport, config);
  REQUIRE(runtime.has_value());
  CHECK(runtime->AdapterCount() == 2);  // The two OpenAI ids share one adapter.
  CHECK(runtime->ActiveModel() == "oa-a");
  REQUIRE(runtime->Models().size() == 3);
  CHECK(runtime->Models()[0].context_window == 128000);
  CHECK(runtime->Models()[2].max_output == 64000);
  runtime->SetSessionAffinity("session-runtime-1");

  pike::ai::InferenceRequest openai_request = UserRequest("oa-a");
  openai_request.thinking = ThinkingLevel::kHigh;
  CHECK(CollectText(*runtime, openai_request) == "openai-reply");
  REQUIRE(openai_requests.size() == 1);
  CHECK(openai_requests[0].starts_with("POST /v1/chat/completions HTTP/1.1"));
  CHECK(openai_requests[0].find("Authorization: Bearer sk-openai") !=
        std::string::npos);
  CHECK(openai_requests[0].find("X-Magpie-Session: session-runtime-1") !=
        std::string::npos);
  const glz::generic openai_body = ParseBody(openai_requests[0]);
  CHECK(openai_body["model"].get_string() == "oa-a");
  CHECK(openai_body["reasoning_effort"].get_string() == "high");

  pike::ai::InferenceRequest anthropic_request = UserRequest("anth-b");
  anthropic_request.thinking = ThinkingLevel::kLow;
  CHECK(CollectText(*runtime, anthropic_request) == "anthropic-reply");
  REQUIRE(anthropic_requests.size() == 1);
  CHECK(anthropic_requests[0].starts_with("POST /v1/messages HTTP/1.1"));
  CHECK(anthropic_requests[0].find("x-api-key: sk-ant") != std::string::npos);
  const glz::generic anthropic_body = ParseBody(anthropic_requests[0]);
  CHECK(anthropic_body["model"].get_string() == "anth-b");
  CHECK(anthropic_body["thinking"]["type"].get_string() == "enabled");
  CHECK(anthropic_body["thinking"]["budget_tokens"].get_number() == 2048.0);

  // Selecting a model changes both metadata and the next routed request.
  REQUIRE(runtime->SelectModel("oa-a-secondary").has_value());
  CHECK(runtime->ActiveModel() == "oa-a-secondary");
  const auto info = runtime->ResolveModel("oa-a-secondary");
  REQUIRE(info.has_value());
  CHECK(info->endpoint == openai_server.BaseUrl() + "/v1");
  CHECK(info->auth_ref == "TEST_OPENAI_KEY");
  CHECK(CollectText(*runtime, UserRequest({})) == "openai-reply");
  REQUIRE(openai_requests.size() == 2);
  CHECK(ParseBody(openai_requests[1])["model"].get_string() ==
        "oa-a-secondary");
}

TEST_CASE("ModelRuntime: Anthropic thinking budget, max_tokens, and temperature stay exact") {
  pike::EventLoop loop;
  std::vector<std::string> requests;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              requests.emplace_back(request);
                              return AnthropicScript();
                            }};
  REQUIRE(server.ok());
  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());

  ModelRuntimeConfig config;
  config.default_model = "claude-exact";
  config.routes = {ModelRouteConfig{
      .model =
          ModelInfo{
              .id = "claude-exact",
              .api = ModelApi::kAnthropic,
              .endpoint = server.BaseUrl(),
              .context_window = 200000,
              .max_output = 64000,
              .thinking = ThinkingCapability{
                  .max_level = ThinkingLevel::kMax,
                  .wire_format = ThinkingWireFormat::kAnthropicBudget,
              },
          },
      .api_key = "sk-ant",
  }};
  auto runtime = ModelRuntime::Create(loop, *transport, config);
  REQUIRE(runtime.has_value());

  const auto send = [&](ThinkingLevel level,
                        std::optional<double> temperature,
                        std::optional<std::int32_t> max_tokens) {
    pike::ai::InferenceRequest request = UserRequest("claude-exact");
    request.thinking = level;
    request.sampling.temperature = temperature;
    request.sampling.max_tokens = max_tokens;
    CHECK(CollectText(*runtime, request) == "anthropic-reply");
    REQUIRE(requests.size() == 1);
    const glz::generic body = ParseBody(requests[0]);
    requests.clear();
    return body;
  };

  SUBCASE("minimal uses the minimum budget under the default max_tokens") {
    const glz::generic body = send(ThinkingLevel::kMinimal, 0.4, std::nullopt);
    CHECK(body["thinking"]["type"].get_string() == "enabled");
    CHECK(body["thinking"]["budget_tokens"].get_number() == 1024.0);
    CHECK(body["max_tokens"].get_number() == 4096.0);
    CHECK(!body.contains("temperature"));
  }

  SUBCASE("low keeps the default max_tokens above its budget") {
    const glz::generic body = send(ThinkingLevel::kLow, 0.4, std::nullopt);
    CHECK(body["thinking"]["budget_tokens"].get_number() == 2048.0);
    CHECK(body["max_tokens"].get_number() == 4096.0);
    CHECK(!body.contains("temperature"));
  }

  SUBCASE("medium raises the default max_tokens to budget plus the minimum") {
    const glz::generic body = send(ThinkingLevel::kMedium, std::nullopt,
                                   std::nullopt);
    CHECK(body["thinking"]["budget_tokens"].get_number() == 4096.0);
    CHECK(body["max_tokens"].get_number() == 5120.0);
    CHECK(!body.contains("temperature"));
  }

  SUBCASE("an explicit max_tokens is preserved and shrinks the budget") {
    const glz::generic body = send(ThinkingLevel::kHigh, 0.6, 4096);
    CHECK(body["thinking"]["budget_tokens"].get_number() == 4095.0);
    CHECK(body["max_tokens"].get_number() == 4096.0);
    CHECK(!body.contains("temperature"));
  }

  SUBCASE("max clamps its budget below an explicit max_tokens") {
    const glz::generic body = send(ThinkingLevel::kMax, std::nullopt, 20000);
    CHECK(body["thinking"]["budget_tokens"].get_number() == 19999.0);
    CHECK(body["max_tokens"].get_number() == 20000.0);
    CHECK(!body.contains("temperature"));
  }

  SUBCASE("a max_tokens too small drops thinking and preserves sampling") {
    const glz::generic body = send(ThinkingLevel::kHigh, 0.3, 1024);
    CHECK(!body.contains("thinking"));
    CHECK(body["max_tokens"].get_number() == 1024.0);
    CHECK(body["temperature"].get_number() == 0.3);
  }

  SUBCASE("off preserves temperature and max_tokens exactly") {
    const glz::generic body = send(ThinkingLevel::kOff, 0.25, 1234);
    CHECK(!body.contains("thinking"));
    CHECK(body["max_tokens"].get_number() == 1234.0);
    CHECK(body["temperature"].get_number() == 0.25);
  }
}

TEST_CASE("ModelRuntime: OpenAI reasoning_effort stays exact across levels") {
  pike::EventLoop loop;
  std::vector<std::string> requests;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              requests.emplace_back(request);
                              return OpenAiScript();
                            }};
  REQUIRE(server.ok());
  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());

  ModelRuntimeConfig config;
  config.default_model = "reasoner";
  config.routes = {ModelRouteConfig{
      .model =
          ModelInfo{
              .id = "reasoner",
              .endpoint = server.BaseUrl() + "/v1",
              .context_window = 128000,
              .max_output = 16384,
              .thinking = ThinkingCapability{
                  .max_level = ThinkingLevel::kMax,
                  .wire_format = ThinkingWireFormat::kOpenAiEffort,
              },
          },
      .api_key = "sk-openai",
  }};
  auto runtime = ModelRuntime::Create(loop, *transport, config);
  REQUIRE(runtime.has_value());

  struct Case {
    ThinkingLevel level;
    std::string_view effort;
  };
  const Case cases[] = {
      {ThinkingLevel::kMinimal, "minimal"},
      {ThinkingLevel::kLow, "low"},
      {ThinkingLevel::kMedium, "medium"},
      {ThinkingLevel::kHigh, "high"},
      {ThinkingLevel::kXHigh, "high"},
      {ThinkingLevel::kMax, "high"},
  };
  for (const Case& c : cases) {
    CAPTURE(static_cast<int>(c.level));
    pike::ai::InferenceRequest request = UserRequest("reasoner");
    request.thinking = c.level;
    request.sampling.temperature = 0.7;
    request.sampling.max_tokens = 321;
    CHECK(CollectText(*runtime, request) == "openai-reply");
    REQUIRE(requests.size() == 1);
    const glz::generic body = ParseBody(requests[0]);
    CHECK(body["reasoning_effort"].get_string() == c.effort);
    CHECK(body["temperature"].get_number() == 0.7);
    CHECK(body["max_tokens"].get_number() == 321.0);
    CHECK(!body.contains("thinking"));
    requests.clear();
  }

  pike::ai::InferenceRequest off = UserRequest("reasoner");
  off.thinking = ThinkingLevel::kOff;
  off.sampling.temperature = 0.7;
  off.sampling.max_tokens = 321;
  CHECK(CollectText(*runtime, off) == "openai-reply");
  REQUIRE(requests.size() == 1);
  const glz::generic body = ParseBody(requests[0]);
  CHECK(!body.contains("reasoning_effort"));
  CHECK(body["temperature"].get_number() == 0.7);
  CHECK(body["max_tokens"].get_number() == 321.0);
}

TEST_CASE("ModelRuntime: distinct endpoints and credentials route without cross-talk") {
  pike::EventLoop loop;
  std::vector<std::string> requests_a;
  std::vector<std::string> requests_b;
  LoopbackHttpServer server_a{loop, [&](std::string_view request) {
                                requests_a.emplace_back(request);
                                return OpenAiScript();
                              }};
  LoopbackHttpServer server_b{loop, [&](std::string_view request) {
                                requests_b.emplace_back(request);
                                return OpenAiScript();
                              }};
  REQUIRE(server_a.ok());
  REQUIRE(server_b.ok());
  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());

  ModelRuntimeConfig config;
  config.default_model = "a-main";
  config.routes = {
      ModelRouteConfig{
          .model = ModelInfo{.id = "a-main",
                             .endpoint = server_a.BaseUrl() + "/v1",
                             .context_window = 1000},
          .api_key = "sk-a",
      },
      ModelRouteConfig{
          .model = ModelInfo{.id = "a-alias",
                             .endpoint = server_a.BaseUrl() + "/v1",
                             .context_window = 1000},
          .api_key = "sk-a",
      },
      ModelRouteConfig{
          .model = ModelInfo{.id = "a-other-key",
                             .endpoint = server_a.BaseUrl() + "/v1",
                             .context_window = 1000},
          .api_key = "sk-other",
      },
      ModelRouteConfig{
          .model = ModelInfo{.id = "b-main",
                             .endpoint = server_b.BaseUrl() + "/v1",
                             .context_window = 2000},
          .api_key = "sk-b",
      },
  };
  auto runtime = ModelRuntime::Create(loop, *transport, config);
  REQUIRE(runtime.has_value());
  // Same endpoint+credential share an adapter; a distinct credential or
  // endpoint gets its own adapter.
  CHECK(runtime->AdapterCount() == 3);

  CHECK(CollectText(*runtime, UserRequest("a-main")) == "openai-reply");
  REQUIRE(requests_a.size() == 1);
  CHECK(requests_b.empty());
  CHECK(requests_a[0].find("Authorization: Bearer sk-a") != std::string::npos);
  CHECK(ParseBody(requests_a[0])["model"].get_string() == "a-main");

  CHECK(CollectText(*runtime, UserRequest("b-main")) == "openai-reply");
  REQUIRE(requests_b.size() == 1);
  CHECK(requests_a.size() == 1);
  CHECK(requests_b[0].find("Authorization: Bearer sk-b") != std::string::npos);
  CHECK(ParseBody(requests_b[0])["model"].get_string() == "b-main");

  CHECK(CollectText(*runtime, UserRequest("a-alias")) == "openai-reply");
  REQUIRE(requests_a.size() == 2);
  CHECK(requests_b.size() == 1);
  CHECK(requests_a[1].find("Authorization: Bearer sk-a") != std::string::npos);
  CHECK(ParseBody(requests_a[1])["model"].get_string() == "a-alias");

  CHECK(CollectText(*runtime, UserRequest("a-other-key")) == "openai-reply");
  REQUIRE(requests_a.size() == 3);
  CHECK(requests_a[2].find("Authorization: Bearer sk-other") !=
        std::string::npos);
  CHECK(ParseBody(requests_a[2])["model"].get_string() == "a-other-key");

  // An empty request follows the selected route, and a rejected selection
  // leaves that route and its metadata untouched.
  REQUIRE(runtime->SelectModel("b-main").has_value());
  CHECK(CollectText(*runtime, UserRequest({})) == "openai-reply");
  REQUIRE(requests_b.size() == 2);
  CHECK(ParseBody(requests_b[1])["model"].get_string() == "b-main");
  CHECK(!runtime->SelectModel("missing").has_value());
  CHECK(runtime->ActiveModel() == "b-main");
  CHECK(runtime->Models().size() == 4);
  const auto b_info = runtime->ResolveModel("b-main");
  REQUIRE(b_info.has_value());
  CHECK(b_info->endpoint == server_b.BaseUrl() + "/v1");
  CHECK(b_info->context_window == 2000);
  CHECK(CollectText(*runtime, UserRequest({})) == "openai-reply");
  REQUIRE(requests_b.size() == 3);
  REQUIRE(requests_a.size() == 3);
  CHECK(ParseBody(requests_b[2])["model"].get_string() == "b-main");
}

TEST_CASE("ModelRuntime: clamps and rejects thinking by model capability") {
  pike::EventLoop loop;
  std::vector<std::string> requests;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              requests.emplace_back(request);
                              return OpenAiScript();
                            }};
  REQUIRE(server.ok());
  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());

  ModelRuntimeConfig config;
  config.default_model = "limited";
  config.routes = {
      ModelRouteConfig{
          .model =
              ModelInfo{
                  .id = "limited",
                  .endpoint = server.BaseUrl() + "/v1",
                  .thinking = ThinkingCapability{
                      .max_level = ThinkingLevel::kMedium,
                      .wire_format = ThinkingWireFormat::kOpenAiEffort,
                  },
              },
          .api_key = "sk-shared",
      },
      ModelRouteConfig{
          .model =
              ModelInfo{
                  .id = "plain",
                  .endpoint = server.BaseUrl() + "/v1",
                  .thinking = ThinkingCapability{},
              },
          .api_key = "sk-shared",
      },
      ModelRouteConfig{
          .model =
              ModelInfo{
                  .id = "strict",
                  .endpoint = server.BaseUrl() + "/v1",
                  .thinking = ThinkingCapability{
                      .max_level = ThinkingLevel::kLow,
                      .wire_format = ThinkingWireFormat::kOpenAiEffort,
                      .allow_downgrade = false,
                  },
              },
          .api_key = "sk-shared",
      },
  };
  auto runtime = ModelRuntime::Create(loop, *transport, config);
  REQUIRE(runtime.has_value());
  CHECK(runtime->AdapterCount() == 1);

  SUBCASE("a level above the ceiling is clamped") {
    pike::ai::InferenceRequest request = UserRequest("limited");
    request.thinking = ThinkingLevel::kXHigh;
    CHECK(CollectText(*runtime, request) == "openai-reply");
    REQUIRE(requests.size() == 1);
    CHECK(ParseBody(requests[0])["reasoning_effort"].get_string() == "medium");
  }

  SUBCASE("a model with no reasoning capability explicitly downgrades to off") {
    pike::ai::InferenceRequest request = UserRequest("plain");
    request.thinking = ThinkingLevel::kHigh;
    CHECK(CollectText(*runtime, request) == "openai-reply");
    REQUIRE(requests.size() == 1);
    const glz::generic body = ParseBody(requests[0]);
    CHECK(!body.contains("reasoning_effort"));
  }

  SUBCASE("a downgrade-disabled model rejects the request before dispatch") {
    pike::ai::InferenceRequest request = UserRequest("strict");
    request.thinking = ThinkingLevel::kHigh;
    pike::Error terminal;
    CHECK(CollectText(*runtime, request, &terminal).empty());
    CHECK(terminal.code == pike::ErrorCode::kInvalidArgument);
    CHECK(terminal.message.find("does not support thinking level") !=
          std::string::npos);
    CHECK(requests.empty());
  }

  SUBCASE("off preserves temperature and max_tokens exactly") {
    pike::ai::InferenceRequest request = UserRequest("limited");
    request.thinking = ThinkingLevel::kOff;
    request.sampling.temperature = 0.25;
    request.sampling.max_tokens = 1234;
    CHECK(CollectText(*runtime, request) == "openai-reply");
    REQUIRE(requests.size() == 1);
    const glz::generic body = ParseBody(requests[0]);
    CHECK(!body.contains("reasoning_effort"));
    CHECK(body["temperature"].get_number() == 0.25);
    CHECK(body["max_tokens"].get_number() == 1234.0);
  }
}

TEST_CASE("ModelRuntime: unknown, duplicate, and malformed routes are typed errors") {
  pike::EventLoop loop;
  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());

  SUBCASE("an empty runtime is rejected with an owned transport too") {
    const auto runtime = ModelRuntime::Create(loop, ModelRuntimeConfig{});
    REQUIRE(!runtime.has_value());
    CHECK(runtime.error().code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("duplicate ids are rejected") {
    ModelRuntimeConfig config;
    config.routes = {
        ModelRouteConfig{.model = ModelInfo{.id = "same",
                                            .endpoint = "http://127.0.0.1:1/v1"}},
        ModelRouteConfig{.model = ModelInfo{.id = "same",
                                            .endpoint = "http://127.0.0.1:2/v1"}},
    };
    const auto runtime = ModelRuntime::Create(loop, *transport, config);
    REQUIRE(!runtime.has_value());
    CHECK(runtime.error().code == pike::ErrorCode::kAlreadyExists);
  }

  SUBCASE("a thinking format that does not match the API is rejected") {
    ModelRuntimeConfig config;
    config.routes = {ModelRouteConfig{
        .model =
            ModelInfo{
                .id = "bad",
                .api = ModelApi::kAnthropic,
                .endpoint = "http://127.0.0.1:1",
                .thinking = ThinkingCapability{
                    .max_level = ThinkingLevel::kHigh,
                    .wire_format = ThinkingWireFormat::kOpenAiEffort,
                },
            },
        .api_key = "key",
    }};
    const auto runtime = ModelRuntime::Create(loop, *transport, config);
    REQUIRE(!runtime.has_value());
    CHECK(runtime.error().code == pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("unknown ids fail validation and streaming") {
    ModelRuntimeConfig config;
    config.routes = {ModelRouteConfig{
        .model = ModelInfo{.id = "known",
                           .endpoint = "http://127.0.0.1:1/v1"}}};
    auto runtime = ModelRuntime::Create(loop, *transport, config);
    REQUIRE(runtime.has_value());
    const std::vector<ModelInfo> models_before = runtime->Models();
    const auto known_before = runtime->ResolveModel("known");
    REQUIRE(known_before.has_value());
    CHECK(!runtime->ValidateModel("missing").has_value());
    CHECK(runtime->ValidateModel("missing").error().code ==
          pike::ErrorCode::kNotFound);
    CHECK(!runtime->SelectModel("missing").has_value());
    CHECK(runtime->ActiveModel() == "known");
    CHECK(!runtime->ResolveModel("missing").has_value());
    const auto status =
        runtime->Stream(UserRequest("missing"), [](const StreamEvent&) {});
    REQUIRE(!status.has_value());
    CHECK(status.error().code == pike::ErrorCode::kNotFound);
    CHECK(runtime->Models() == models_before);
    CHECK(runtime->ResolveModel("known") == known_before);
  }
}

TEST_CASE("ModelRuntime: CancelActive reaches the active routed adapter") {
  pike::EventLoop loop;
  LoopbackHttpServer server{
      loop, [](std::string_view) {
        return HttpResponseScript{.status = 200, .hang = true};
      }};
  REQUIRE(server.ok());
  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());

  ModelRuntimeConfig config;
  config.routes = {ModelRouteConfig{
      .model = ModelInfo{.id = "hang",
                         .endpoint = server.BaseUrl() + "/v1"}}};
  auto runtime = ModelRuntime::Create(loop, *transport, config);
  REQUIRE(runtime.has_value());

  bool cancelled = false;
  (void)loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{25}, [&] {
    cancelled = runtime->CancelActive();
  });

  pike::Error terminal;
  const std::string text = CollectText(*runtime, UserRequest("hang"), &terminal);
  CHECK(text.empty());
  CHECK(cancelled);
  CHECK(terminal.code == pike::ErrorCode::kCancelled);
}
