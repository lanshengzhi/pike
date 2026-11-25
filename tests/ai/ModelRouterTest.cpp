#include <doctest/doctest.h>

#include "pike/ai/ModelRouter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Task.hpp"

#include "LoopbackHttpServer.hpp"

#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace {

using pike::ai::BuiltinCatalog;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::ModelMessage;
using pike::ai::ModelRouter;
using pike::ai::ProviderProtocol;
using pike::ai::ProviderRouteConfig;
using pike::ai::StreamEvent;
using pike::ai::TextDelta;
using pike::ai::ThinkingLevel;

class ScopedEnv {
 public:
  ScopedEnv(std::string name, std::optional<std::string> value)
      : name_(std::move(name)) {
    if (const char* prev = std::getenv(name_.c_str()); prev != nullptr) {
      prev_ = prev;
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ~ScopedEnv() {
    if (prev_.has_value()) {
      ::setenv(name_.c_str(), prev_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

 private:
  std::string name_;
  std::optional<std::string> prev_;
};

}  // namespace

TEST_CASE(
    "ModelRouter routes <provider>/<model>, clamps thinking, resolves lazy API "
    "keys, and streams multi-protocol loopback") {
  const auto& builtin = BuiltinCatalog();
  CHECK(!builtin.empty());

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::string last_path;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        const auto nl = req.find("\r\n");
        last_path = std::string{req.substr(0, nl)};
        if (last_path.find("/v1/messages") != std::string::npos) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks = {"event: content_block_delta\n"
                         "data: {\"type\":\"content_block_delta\",\"index\":0,"
                         "\"delta\":{\"type\":\"text_delta\",\"text\":\"from-"
                         "anthropic\"}}\n\n"
                         "event: message_stop\ndata: "
                         "{\"type\":\"message_stop\"}\n\n"},
          };
        }
        if (last_path.find("/v1/responses") != std::string::npos) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks =
                  {"data: {\"type\":\"response.output_text.delta\","
                   "\"delta\":\"from-openai\"}\n\n"
                   "data: "
                   "{\"type\":\"response.completed\",\"response\":{}}\n\n"},
          };
        }
        if (last_path.find(":streamGenerateContent") != std::string::npos) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks =
                  {"data: {\"candidates\":[{\"content\":{\"role\":\"model\","
                   "\"parts\":[{\"text\":\"from-gemini\"}]},\"finishReason\":"
                   "\"STOP\"}]}\n\n"},
          };
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                 "\"from-local-vllm\"},\"finish_reason\":\"stop\"}]}\n\n"
                 "data: [DONE]\n\n"},
        };
      }};
  REQUIRE(server.ok());

  ScopedEnv env_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv env_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv env_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv env_goog{"GOOGLE_API_KEY", std::nullopt};

  ModelRouter::Config cfg;
  cfg.providers["anthropic"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kAnthropicMessages,
      .base_url = server.BaseUrl(),
      .api_key_env = "ANTHROPIC_API_KEY",
  };
  cfg.providers["openai"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiResponses,
      .base_url = server.BaseUrl(),
      .api_key_env = "OPENAI_API_KEY",
  };
  cfg.providers["gemini"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kGeminiGenerateContent,
      .base_url = server.BaseUrl(),
      .api_key_env = "GEMINI_API_KEY",
  };
  cfg.providers["vllm"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/v1",
  };
  ModelRouter router{*http, std::move(cfg)};

  // ResolveModel & ValidateModel work completely offline with zero API keys!
  CHECK(router.ValidateModel("anthropic/claude-sonnet-4-5").has_value());
  CHECK(router.ValidateModel("openai/gpt-5.2-codex").has_value());
  CHECK(router.ValidateModel("gemini/gemini-2.5-pro").has_value());
  CHECK(router.ValidateModel("vllm/qwen-coder").has_value());
  CHECK_FALSE(router.ValidateModel("unknown_prov/model").has_value());

  const auto codex_info = router.ResolveModel("openai/gpt-5.2-codex");
  REQUIRE(codex_info.has_value());
  CHECK(codex_info->provider == "openai");
  CHECK(codex_info->ClampThinking(ThinkingLevel::kMax) == ThinkingLevel::kHigh);

  auto run_turn = [&](std::string model_id, std::string& out_text) {
    out_text.clear();
    InferenceRequest req;
    req.model = std::move(model_id);
    req.thinking = ThinkingLevel::kMax;
    req.messages = {
        ModelMessage{.role = MessageRole::kUser, .content = "ping"}};
    pike::Status st = pike::Ok();
    auto op = pike::StartTask(
        loop,
        router.Stream(req,
                      [&out_text](const StreamEvent& ev) {
                        if (const auto* td = std::get_if<TextDelta>(&ev))
                          out_text += td->text;
                      }),
        [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    return st;
  };

  // Missing API key fails lazily at stream time and names the exact env var!
  std::string out;
  pike::Status st = run_turn("openai/gpt-5.2-codex", out);
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kAuthError);
  CHECK(st.error().message.find("OPENAI_API_KEY") != std::string::npos);

  // Unauthenticated loopback custom route ("vllm/...") streams without any key!
  REQUIRE(run_turn("vllm/qwen-coder", out).has_value());
  CHECK(out == "from-local-vllm");

  // Setting env keys enables Anthropic, OpenAI, and Gemini (including
  // GOOGLE_API_KEY fallback!).
  ScopedEnv set_ant{"ANTHROPIC_API_KEY", std::string{"ant-k"}};
  ScopedEnv set_oai{"OPENAI_API_KEY", std::string{"oai-k"}};
  ScopedEnv set_goog{"GOOGLE_API_KEY", std::string{"goog-fallback-k"}};

  REQUIRE(run_turn("anthropic/claude-sonnet-4-5", out).has_value());
  CHECK(out == "from-anthropic");
  REQUIRE(run_turn("openai/gpt-5.2-codex", out).has_value());
  CHECK(out == "from-openai");
  REQUIRE(run_turn("gemini/gemini-2.5-pro", out).has_value());
  CHECK(out == "from-gemini");
}

TEST_CASE(
    "ModelRouter isolates concurrent sessions from SelectModel clobbering and "
    "correlates session_id per InferenceRequest") {
  ScopedEnv env_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv env_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv env_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv env_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv env_or{"OPENROUTER_API_KEY", std::string{"or-test-key"}};

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::vector<std::string> captured_requests;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        captured_requests.emplace_back(req);
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                 "\"part-1-\"},\"finish_reason\":null}]}\n\n",
                 "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                 "\"part-2\"},\"finish_reason\":\"stop\"}]}\n\n"
                 "data: [DONE]\n\n"},
            .chunk_delays_ms = {0, 25},
        };
      }};
  REQUIRE(server.ok());

  ModelRouter::Config cfg;
  cfg.default_provider = "local_a";
  cfg.default_model = "local_a/model-alpha";
  cfg.providers["local_a"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/a/v1",
  };
  cfg.providers["openrouter"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/or/v1",
      .api_key_env = "OPENROUTER_API_KEY",
  };
  ModelRouter router{*http, std::move(cfg)};

  // Mutating singleton SelectModel to openrouter in Session A must NOT cause
  // Session B's explicit unknown provider or bare model to route via
  // openrouter, and InferenceRequest::session_id stays isolated per request.
  REQUIRE(
      router.SelectModel("openrouter/anthropic/claude-sonnet-4-5").has_value());
  CHECK_FALSE(router.ValidateModel("unconfigured_prov/foo").has_value());

  InferenceRequest req_a;
  req_a.model = "local_a/model-alpha";
  req_a.session_id = "session-alpha";
  req_a.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};

  InferenceRequest req_b;
  req_b.model = "";  // Empty model falls back to ActiveModel (openrouter).
  req_b.session_id = "";
  req_b.messages = {ModelMessage{.role = MessageRole::kUser, .content = "yo"}};

  std::string out_a;
  std::string out_b;
  pike::Status st_a = pike::Ok();
  pike::Status st_b = pike::Ok();
  const pike::OpId both_done = loop.CreateOp();
  int remaining = 2;

  auto stream_a = router.StartStream(
      req_a,
      [&out_a](const StreamEvent& ev) {
        if (const auto* td = std::get_if<TextDelta>(&ev)) {
          out_a += td->text;
        }
      },
      [&](pike::Status st) {
        st_a = std::move(st);
        if (--remaining == 0) {
          loop.Complete(both_done);
        }
      });
  REQUIRE(stream_a.has_value());

  auto stream_b = router.StartStream(
      req_b,
      [&out_b](const StreamEvent& ev) {
        if (const auto* td = std::get_if<TextDelta>(&ev)) {
          out_b += td->text;
        }
      },
      [&](pike::Status st) {
        st_b = std::move(st);
        if (--remaining == 0) {
          loop.Complete(both_done);
        }
      });
  REQUIRE(stream_b.has_value());

  REQUIRE(
      loop.RunUntil(both_done, pike::EventLoop::Now() + std::chrono::seconds{5})
          .has_value());
  REQUIRE(st_a.has_value());
  REQUIRE(st_b.has_value());
  CHECK(out_a == "part-1-part-2");
  CHECK(out_b == "part-1-part-2");
  REQUIRE(captured_requests.size() == 2);

  bool saw_alpha_route = false;
  bool saw_or_route = false;
  for (const std::string& raw : captured_requests) {
    CHECK(raw.find("subagent-session-clobber") == std::string::npos);
    if (raw.find("POST /a/v1/chat/completions") != std::string::npos) {
      saw_alpha_route = true;
      CHECK(raw.find("\"prompt_cache_key\":\"session-alpha\"") !=
            std::string::npos);
    }
    if (raw.find("POST /or/v1/chat/completions") != std::string::npos) {
      saw_or_route = true;
      CHECK(raw.find("prompt_cache_key") == std::string::npos);
    }
  }
  CHECK(saw_alpha_route);
  CHECK(saw_or_route);
}

TEST_CASE(
    "ModelRouter::StartRefreshCatalog fetches live /models across protocols "
    "and falls back gracefully on errors or missing credentials") {
  ScopedEnv env_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv env_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv env_gem{"GEMINI_API_KEY", std::string{"gem-live-key"}};
  ScopedEnv env_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv env_or{"OPENROUTER_API_KEY", std::string{"or-live-key"}};

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::vector<std::string> request_lines;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        const auto nl = req.find("\r\n");
        const std::string first_line{req.substr(0, nl)};
        request_lines.push_back(first_line);

        if (first_line.find("GET /or/v1/models") != std::string::npos) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({
                "data": [
                  {
                    "id": "deepseek/deepseek-r1",
                    "name": "DeepSeek R1",
                    "context_length": 163840,
                    "top_provider": {"max_completion_tokens": 32768},
                    "architecture": {"input_modalities": ["text", "image"]},
                    "supported_parameters": ["reasoning", "temperature"],
                    "pricing": {
                      "prompt": "0.00000055",
                      "completion": "0.00000219",
                      "input_cache_read": "0.00000014"
                    }
                  }
                ]
              })"},
          };
        }
        if (first_line.find("GET /gem/v1beta/models") != std::string::npos) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({
                "models": [
                  {
                    "name": "models/gemini-2.5-pro-exp",
                    "displayName": "Gemini 2.5 Pro Exp",
                    "inputTokenLimit": 2097152,
                    "outputTokenLimit": 65536,
                    "thinking": true,
                    "supportedGenerationMethods": ["generateContent"]
                  },
                  {
                    "name": "models/text-embedding-004",
                    "supportedGenerationMethods": ["embedContent"]
                  }
                ]
              })"},
          };
        }
        // Broken local endpoint returns 503; refresh must still succeed and
        // retain extra_models + built-in catalog entries!
        return pike::testing::HttpResponseScript{
            .status = 503,
            .headers = {{"Content-Type", "application/json"}},
            .chunks = {R"({"error":{"message":"backend unavailable"}})"},
        };
      }};
  REQUIRE(server.ok());

  ModelRouter::Config cfg;
  cfg.providers["openrouter"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/or/v1",
      .api_key_env = "OPENROUTER_API_KEY",
  };
  cfg.providers["gemini"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kGeminiGenerateContent,
      .base_url = server.BaseUrl() + "/gem",
      .api_key_env = "GEMINI_API_KEY",
  };
  cfg.providers["broken_vllm"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/broken/v1",
      .extra_models = {pike::ai::ModelInfo{
          .id = "fallback-coder",
          .name = "Fallback Coder",
          .provider = "broken_vllm",
          .context_window = 32768,
      }},
  };

  ModelRouter router{*http, std::move(cfg)};

  std::optional<pike::Result<std::vector<pike::ai::ModelInfo>>> refreshed;
  pike::OpId observed_refresh_op = 0;
  bool callback_saw_incomplete = false;
  pike::AsyncOp refresh_op = router.StartRefreshCatalog(
      [&](pike::Result<std::vector<pike::ai::ModelInfo>> res) {
        callback_saw_incomplete =
            observed_refresh_op != 0 && !loop.IsComplete(observed_refresh_op);
        refreshed = std::move(res);
      });
  REQUIRE(refresh_op.op != 0);
  observed_refresh_op = refresh_op.op;

  // The returned op spans every provider transfer and completes only after
  // on_complete has observed the merged catalog.
  REQUIRE(loop.RunUntil(refresh_op.op,
                        pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  REQUIRE(refreshed.has_value());
  REQUIRE(refreshed->has_value());
  CHECK(callback_saw_incomplete);

  // Unauthenticated anthropic/openai were NOT queried over HTTP.
  CHECK(request_lines.size() == 3);

  // Newly discovered OpenRouter model has live context window, modalities,
  // reasoning, and per-million pricing converted from per-token strings.
  const auto r1 = router.ResolveModel("openrouter/deepseek/deepseek-r1");
  REQUIRE(r1.has_value());
  CHECK(r1->name == "DeepSeek R1");
  CHECK(r1->context_window == 163840);
  CHECK(r1->max_output_tokens == 32768);
  CHECK(r1->SupportsImageInput());
  CHECK(r1->SupportsReasoning());
  REQUIRE(r1->pricing.has_value());
  CHECK(r1->pricing->input_per_million == doctest::Approx(0.55));
  CHECK(r1->pricing->output_per_million == doctest::Approx(2.19));
  CHECK(r1->pricing->cache_read_per_million == doctest::Approx(0.14));

  // Gemini generative model was added with `models/` prefix stripped, while
  // embedding-only `text-embedding-004` was filtered out.
  const auto gem_exp = router.ResolveModel("gemini/gemini-2.5-pro-exp");
  REQUIRE(gem_exp.has_value());
  CHECK(gem_exp->name == "Gemini 2.5 Pro Exp");
  CHECK(gem_exp->context_window == 2097152);
  CHECK(gem_exp->SupportsReasoning());
  for (const auto& m : **refreshed) {
    CHECK(m.id != "text-embedding-004");
  }

  // Built-in anthropic catalog and broken_vllm's extra_models survived intact!
  CHECK(router.ResolveModel("anthropic/claude-sonnet-4-5").has_value());
  const auto fb = router.ResolveModel("broken_vllm/fallback-coder");
  REQUIRE(fb.has_value());
  CHECK(fb->context_window == 32768);
}
