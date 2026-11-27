#include <doctest/doctest.h>

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelRouter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Task.hpp"

#include "LoopbackHttpServer.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <variant>

namespace {

using pike::ai::DeclaredModelEntry;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::MetadataProvenance;
using pike::ai::ModelCatalog;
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

  // Uncredentialed presets are NOT seeded into
  // CatalogModels()/AvailableModels(), while broken_vllm's extra_models
  // survived intact!
  for (const auto& m : router.CatalogModels()) {
    CHECK(m.provider != "anthropic");
    CHECK(m.provider != "openai");
  }
  const auto fb = router.ResolveModel("broken_vllm/fallback-coder");
  REQUIRE(fb.has_value());
  CHECK(fb->context_window == 32768);
}

TEST_CASE(
    "IsLoopbackUrl strictly parses host and delimiter boundaries without "
    "accepting spoofed hosts") {
  CHECK(pike::ai::IsLoopbackUrl("http://localhost"));
  CHECK(pike::ai::IsLoopbackUrl("http://localhost:8080/v1"));
  CHECK(pike::ai::IsLoopbackUrl("https://LOCALHOST:8443/v1"));
  CHECK(pike::ai::IsLoopbackUrl("http://localhost?foo=bar"));
  CHECK(pike::ai::IsLoopbackUrl("http://127.0.0.1"));
  CHECK(pike::ai::IsLoopbackUrl("http://127.0.0.1:11434/v1"));
  CHECK(pike::ai::IsLoopbackUrl("https://127.0.0.1:8443"));
  CHECK(pike::ai::IsLoopbackUrl("http://[::1]"));
  CHECK(pike::ai::IsLoopbackUrl("http://[::1]:8080/v1"));
  CHECK(pike::ai::IsLoopbackUrl("https://[::1]:8443/v1"));

  CHECK_FALSE(pike::ai::IsLoopbackUrl(""));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("http://localhost.evil.com/v1"));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("https://localhost.evil.com:8080/v1"));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("http://127.0.0.1.evil.com/v1"));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("http://127.0.0.10:8080/v1"));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("http://localhost@evil.com/v1"));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("http://[::1].evil.com/v1"));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("http://[::1]evil/v1"));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("http://192.168.1.5:8080/v1"));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("https://api.openai.com/v1"));
  CHECK_FALSE(pike::ai::IsLoopbackUrl("ftp://localhost:8080/v1"));
}

TEST_CASE(
    "ModelRouter enforces uniform credential precedence, extra_headers auth, "
    "and unauthenticated loopback across all four wire protocols") {
  ScopedEnv clear_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv clear_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv clear_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv clear_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv clear_or{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv clear_custom{"PIKE_TEST_PREC_KEY", std::nullopt};

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::string last_req;
  pike::testing::LoopbackHttpServer server{loop,
                                           [&](std::
                                                   string_view req) -> pike::testing::
                                                                        HttpResponseScript {
                                                                          last_req =
                                                                              std::string{
                                                                                  req};
                                                                          const auto nl =
                                                                              req.find(
                                                                                  "\r\n");
                                                                          const std::string first_line{
                                                                              req.substr(
                                                                                  0,
                                                                                  nl)};
                                                                          if (first_line
                                                                                  .starts_with(
                                                                                      "GET ")) {
                                                                            if (first_line
                                                                                    .find(
                                                                                        "/v1beta/models") !=
                                                                                std::string::
                                                                                    npos) {
                                                                              return pike::testing::HttpResponseScript{
                                                                                  .status =
                                                                                      200,
                                                                                  .headers =
                                                                                      {{"Content-Type",
                                                                                        "application/json"}},
                                                                                  .chunks =
                                                                                      {R"({"models":[{"name":"models/gem-local","supportedGenerationMethods":["generateContent"]}]})"},
                                                                              };
                                                                            }
                                                                            return pike::testing::HttpResponseScript{
                                                                                .status =
                                                                                    200,
                                                                                .headers =
                                                                                    {{"Content-Type",
                                                                                      "application/json"}},
                                                                                .chunks =
                                                                                    {R"({"data":[{"id":"discovered-local"}]})"},
                                                                            };
                                                                          }
                                                                          if (first_line
                                                                                  .find(
                                                                                      "/v1/messages") !=
                                                                              std::string::
                                                                                  npos) {
                                                                            return pike::testing::HttpResponseScript{
                                                                                .status =
                                                                                    200,
                                                                                .headers =
                                                                                    {{"Content-Type",
                                                                                      "text/event-stream"}},
                                                                                .chunks =
                                                                                    {"event: content_block_delta\n"
                                                                                     "data: {\"type\":\"content_block_delta\",\"index\":0,"
                                                                                     "\"delta\":{\"type\":\"text_delta\",\"text\":\"ant-ok\"}}"
                                                                                     "\n\n"
                                                                                     "event: message_stop\ndata: {\"type\":\"message_stop\"}"
                                                                                     "\n\n"},
                                                                            };
                                                                          }
                                                                          if (first_line
                                                                                  .find(
                                                                                      "/v1/responses") !=
                                                                              std::string::
                                                                                  npos) {
                                                                            return pike::testing::HttpResponseScript{
                                                                                .status =
                                                                                    200,
                                                                                .headers =
                                                                                    {{"Content-Type",
                                                                                      "text/event-stream"}},
                                                                                .chunks =
                                                                                    {"data: {\"type\":\"response.output_text.delta\","
                                                                                     "\"delta\":\"oai-ok\"}\n\n"
                                                                                     "data: {\"type\":\"response.completed\",\"response\":{}}"
                                                                                     "\n\n"},
                                                                            };
                                                                          }
                                                                          if (first_line
                                                                                  .find(
                                                                                      ":streamGenerateContent") !=
                                                                              std::string::
                                                                                  npos) {
                                                                            return pike::testing::HttpResponseScript{
                                                                                .status =
                                                                                    200,
                                                                                .headers =
                                                                                    {{"Content-Type",
                                                                                      "text/event-stream"}},
                                                                                .chunks =
                                                                                    {"data: {\"candidates\":[{\"content\":{\"role\":\"model\","
                                                                                     "\"parts\":[{\"text\":\"gem-ok\"}]},\"finishReason\":"
                                                                                     "\"STOP\"}]}\n\n"},
                                                                            };
                                                                          }
                                                                          return pike::testing::HttpResponseScript{
                                                                              .status =
                                                                                  200,
                                                                              .headers =
                                                                                  {{"Content-Type",
                                                                                    "text/event-stream"}},
                                                                              .chunks =
                                                                                  {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                                                                                   "\"compat-ok\"},\"finish_reason\":\"stop\"}]}\n\n"
                                                                                   "data: [DONE]\n\n"},
                                                                          };
                                                                        }};
  REQUIRE(server.ok());

  auto stream_once = [&](ModelRouter& router, std::string model,
                         std::string& out_text) {
    out_text.clear();
    InferenceRequest req;
    req.model = std::move(model);
    req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};
    pike::Status st = pike::Ok();
    auto op = pike::StartTask(
        loop,
        router.Stream(req,
                      [&out_text](const StreamEvent& ev) {
                        if (const auto* td = std::get_if<TextDelta>(&ev)) {
                          out_text += td->text;
                        }
                      }),
        [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    return st;
  };

  SUBCASE("unauthenticated loopback succeeds across all four wire protocols") {
    ModelRouter::Config cfg;
    cfg.providers["local_ant"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kAnthropicMessages,
        .base_url = server.BaseUrl(),
    };
    cfg.providers["local_oai"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kOpenAiResponses,
        .base_url = server.BaseUrl(),
    };
    cfg.providers["local_gem"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kGeminiGenerateContent,
        .base_url = server.BaseUrl(),
    };
    cfg.providers["local_compat"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = server.BaseUrl() + "/v1",
    };
    ModelRouter router{*http, std::move(cfg)};

    std::string out;
    REQUIRE(stream_once(router, "local_ant/m1", out).has_value());
    CHECK(out == "ant-ok");
    CHECK(last_req.find("x-api-key:") == std::string::npos);

    REQUIRE(stream_once(router, "local_oai/m2", out).has_value());
    CHECK(out == "oai-ok");
    CHECK(last_req.find("authorization:") == std::string::npos);

    REQUIRE(stream_once(router, "local_gem/m3", out).has_value());
    CHECK(out == "gem-ok");
    CHECK(last_req.find("x-goog-api-key:") == std::string::npos);

    REQUIRE(stream_once(router, "local_compat/m4", out).has_value());
    CHECK(out == "compat-ok");
    CHECK(last_req.find("authorization:") == std::string::npos);

    // /models catalog refresh also queries all 4 unauthenticated loopback
    // protocols without sending empty auth headers.
    std::optional<pike::Result<std::vector<pike::ai::ModelInfo>>> refreshed;
    auto refresh_op = router.StartRefreshCatalog(
        [&](pike::Result<std::vector<pike::ai::ModelInfo>> res) {
          refreshed = std::move(res);
        });
    REQUIRE(refresh_op.op != 0);
    REQUIRE(loop.RunUntil(refresh_op.op,
                          pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
    REQUIRE(refreshed.has_value());
    REQUIRE(refreshed->has_value());
    CHECK(router.ResolveModel("local_ant/discovered-local").has_value());
    CHECK(router.ResolveModel("local_oai/discovered-local").has_value());
    CHECK(router.ResolveModel("local_gem/gem-local").has_value());
    CHECK(router.ResolveModel("local_compat/discovered-local").has_value());
  }

  SUBCASE(
      "non-loopback routes without credentials fail closed across all four "
      "protocols, including spoofed localhost.evil.com") {
    ModelRouter::Config cfg;
    cfg.providers["rem_ant"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kAnthropicMessages,
        .base_url = "http://localhost.evil.com",
    };
    cfg.providers["rem_oai"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kOpenAiResponses,
        .base_url = "https://gateway.example.com",
    };
    cfg.providers["rem_gem"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kGeminiGenerateContent,
        .base_url = "https://gateway.example.com",
    };
    cfg.providers["rem_compat"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = "http://127.0.0.1.evil.com/v1",
        .extra_headers = {{"Authorization", "   "}},  // empty value rejected
    };
    ModelRouter router{*http, std::move(cfg)};

    std::string out;
    for (const char* model :
         {"rem_ant/m1", "rem_oai/m2", "rem_gem/m3", "rem_compat/m4"}) {
      pike::Status st = stream_once(router, model, out);
      REQUIRE(!st.has_value());
      CHECK(st.error().code == pike::ErrorCode::kAuthError);
    }
  }

  SUBCASE(
      "explicit env var beats stored_api_key, stored_api_key beats "
      "extra_headers and loopback, and extra_headers satisfies non-loopback "
      "auth across all four protocols") {
    struct ProtoSpec {
      const char* name;
      ProviderProtocol protocol;
      const char* expected_header_prefix;
    };
    const ProtoSpec protos[] = {
        {"p_ant", ProviderProtocol::kAnthropicMessages, "x-api-key: "},
        {"p_oai", ProviderProtocol::kOpenAiResponses, "authorization: Bearer "},
        {"p_gem", ProviderProtocol::kGeminiGenerateContent, "x-goog-api-key: "},
        {"p_compat", ProviderProtocol::kOpenAiChatCompletions,
         "authorization: Bearer "},
    };

    for (const ProtoSpec& ps : protos) {
      // 1. Env var beats stored_api_key.
      {
        ScopedEnv set_env{"PIKE_TEST_PREC_KEY", std::string{"env-wins-key"}};
        ModelRouter::Config cfg;
        cfg.providers[ps.name] = ProviderRouteConfig{
            .protocol = ps.protocol,
            .base_url = server.BaseUrl(),
            .api_key_env = "PIKE_TEST_PREC_KEY",
            .stored_api_key = "stored-fallback-key",
        };
        const auto resolved =
            pike::ai::ResolveProviderAuth(ps.name, cfg.providers[ps.name]);
        CHECK(resolved.source == pike::ai::ProviderAuthSource::kEnv);
        CHECK(resolved.api_key == "env-wins-key");

        ModelRouter router{*http, std::move(cfg)};
        std::string out;
        REQUIRE(
            stream_once(router, std::string{ps.name} + "/m", out).has_value());
        CHECK(last_req.find(std::string{ps.expected_header_prefix} +
                            "env-wins-key") != std::string::npos);
      }

      // 2. When env var is unset, stored_api_key is used over extra_headers &
      // loopback.
      {
        ModelRouter::Config cfg;
        cfg.providers[ps.name] = ProviderRouteConfig{
            .protocol = ps.protocol,
            .base_url = server.BaseUrl(),
            .api_key_env = "PIKE_TEST_PREC_KEY",
            .stored_api_key = "stored-fallback-key",
            .extra_headers = {{"X-Api-Key", "header-lower-priority"}},
        };
        const auto resolved =
            pike::ai::ResolveProviderAuth(ps.name, cfg.providers[ps.name]);
        CHECK(resolved.source == pike::ai::ProviderAuthSource::kStored);
        CHECK(resolved.api_key == "stored-fallback-key");

        ModelRouter router{*http, std::move(cfg)};
        std::string out;
        REQUIRE(
            stream_once(router, std::string{ps.name} + "/m", out).has_value());
        CHECK(last_req.find(std::string{ps.expected_header_prefix} +
                            "stored-fallback-key") != std::string::npos);
      }

      // 3. Explicit auth header in extra_headers satisfies non-loopback auth
      // and streams without an empty default auth header.
      {
        const ProviderRouteConfig remote_with_hdr{
            .protocol = ps.protocol,
            .base_url = "https://gateway.example.com",
            .extra_headers = {{"X-API-Key", "hdr-only-key"}},
        };
        const auto resolved =
            pike::ai::ResolveProviderAuth(ps.name, remote_with_hdr);
        CHECK(resolved.source == pike::ai::ProviderAuthSource::kHeader);
        CHECK(resolved.IsReady());
        CHECK(!resolved.required);
        CHECK(resolved.api_key.empty());
      }
    }

    // Verify all four recognized auth header names case-insensitively.
    for (const char* hdr_name :
         {"Authorization", "x-api-key", "X-Goog-Api-Key", "API-Key"}) {
      const ProviderRouteConfig route{
          .protocol = ProviderProtocol::kAnthropicMessages,
          .base_url = "https://gateway.example.com",
          .extra_headers = {{hdr_name, "token-123"}},
      };
      const auto resolved = pike::ai::ResolveProviderAuth("custom_hdr", route);
      CHECK(resolved.source == pike::ai::ProviderAuthSource::kHeader);
      CHECK(resolved.IsReady());
    }

    // Verify extra_headers auth works end-to-end over wire even when
    // api_key_env is set (and unset in env) with no empty default header.
    ModelRouter::Config cfg;
    cfg.providers["hdr_ant"] = ProviderRouteConfig{
        .protocol = ProviderProtocol::kAnthropicMessages,
        .base_url = server.BaseUrl(),
        .api_key_env = "PIKE_TEST_PREC_KEY",
        .extra_headers = {{"Authorization", "Bearer gw-hdr-token"}},
    };
    ModelRouter router{*http, std::move(cfg)};
    std::string out;
    REQUIRE(stream_once(router, "hdr_ant/m1", out).has_value());
    CHECK(out == "ant-ok");
    CHECK(last_req.find("x-api-key:") == std::string::npos);
    CHECK(last_req.find("Authorization: Bearer gw-hdr-token") !=
          std::string::npos);
  }
}

TEST_CASE(
    "ModelRouter remote /models discovery parses modalities.input, explicit "
    "reasoning_levels with full xhigh/max fidelity, and unknown vs free "
    "pricing") {
  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  std::string last_chat_req;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        const auto nl = req.find("\r\n");
        const std::string first_line{req.substr(0, nl)};
        if (first_line.starts_with("GET /gw/v1/models")) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({
                "data": [
                  {
                    "id": "vision-xhigh",
                    "name": "Vision XHigh",
                    "context_window": 262144,
                    "max_output_tokens": 32768,
                    "modalities": {"input": ["text", "image"], "output": ["text"]},
                    "reasoning": true,
                    "reasoning_levels": ["max", "minimal", "high", "xhigh", "low", "medium", "high"],
                    "pricing": {
                      "input_per_million": 2.5,
                      "output_per_million": 10.0,
                      "cache_read_per_million": 0.25,
                      "cache_write_per_million": 3.0,
                      "cache_write_1h_per_million": 6.0
                    }
                  },
                  {
                    "id": "supported-xhigh-free",
                    "modalities": {"input": ["text"], "output": ["text"]},
                    "thinking": true,
                    "supported_reasoning_levels": ["off", "low", "medium", "high", "xhigh"],
                    "pricing": {
                      "input_per_million": 0,
                      "output_per_million": 0
                    }
                  },
                  {
                    "id": "openrouter-free",
                    "reasoning": true,
                    "reasoning_levels": [],
                    "pricing": {
                      "prompt": "0",
                      "completion": "0"
                    }
                  },
                  {
                    "id": "unknown-price-absent"
                  },
                  {
                    "id": "unknown-price-empty",
                    "pricing": {}
                  },
                  {
                    "id": "unknown-price-negative",
                    "pricing": {
                      "input_per_million": -1,
                      "output_per_million": -1
                    }
                  }
                ]
              })"},
          };
        }
        last_chat_req = std::string{req};
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                 "\"done\"},\"finish_reason\":\"stop\"}]}\n\n"
                 "data: [DONE]\n\n"},
        };
      }};
  REQUIRE(server.ok());

  ScopedEnv clear_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv clear_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv clear_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv clear_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv clear_or{"OPENROUTER_API_KEY", std::nullopt};

  ModelRouter::Config cfg;
  cfg.providers["gw"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/gw/v1",
  };
  ModelRouter router{*http, std::move(cfg)};

  std::optional<pike::Result<std::vector<pike::ai::ModelInfo>>> refreshed;
  auto refresh_op = router.StartRefreshCatalog(
      [&](pike::Result<std::vector<pike::ai::ModelInfo>> res) {
        refreshed = std::move(res);
      });
  REQUIRE(refresh_op.op != 0);
  REQUIRE(loop.RunUntil(refresh_op.op,
                        pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  REQUIRE(refreshed.has_value());
  REQUIRE(refreshed->has_value());

  // 1. modalities.input + full reasoning_levels + paid pricing w/ 1h cache
  const auto vision = router.ResolveModel("gw/vision-xhigh");
  REQUIRE(vision.has_value());
  CHECK(vision->SupportsImageInput());
  CHECK(vision->SupportsModality(pike::ai::InputModality::kText));
  const std::vector<ThinkingLevel> expected_all = {
      ThinkingLevel::kMinimal, ThinkingLevel::kLow,   ThinkingLevel::kMedium,
      ThinkingLevel::kHigh,    ThinkingLevel::kXHigh, ThinkingLevel::kMax,
  };
  CHECK(vision->reasoning_levels == expected_all);
  REQUIRE(vision->pricing.has_value());
  CHECK(!vision->pricing->IsFree());
  CHECK(vision->pricing->input_per_million == doctest::Approx(2.5));
  CHECK(vision->pricing->output_per_million == doctest::Approx(10.0));
  CHECK(vision->pricing->cache_read_per_million == doctest::Approx(0.25));
  CHECK(vision->pricing->cache_write_per_million == doctest::Approx(3.0));
  REQUIRE(vision->pricing->cache_write_1h_per_million.has_value());
  CHECK(*vision->pricing->cache_write_1h_per_million == doctest::Approx(6.0));

  // Streaming xhigh and max through ModelRouter transmits them faithfully on
  // the wire without downgrading to high.
  for (const auto& [level, wire_str] :
       std::vector<std::pair<ThinkingLevel, std::string>>{
           {ThinkingLevel::kXHigh, "\"reasoning_effort\":\"xhigh\""},
           {ThinkingLevel::kMax, "\"reasoning_effort\":\"max\""},
       }) {
    InferenceRequest req;
    req.model = "gw/vision-xhigh";
    req.thinking = level;
    req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "go"}};
    pike::Status st = pike::Ok();
    auto op = pike::StartTask(loop, router.Stream(req, {}),
                              [&st](pike::Status res) { st = std::move(res); });
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(st.has_value());
    CHECK(last_chat_req.find(wire_str) != std::string::npos);
  }

  // 2. supported_reasoning_levels + text-only modalities.input + explicit free
  const auto sup = router.ResolveModel("gw/supported-xhigh-free");
  REQUIRE(sup.has_value());
  CHECK(!sup->SupportsImageInput());
  CHECK(sup->SupportsModality(pike::ai::InputModality::kText));
  const std::vector<ThinkingLevel> expected_sup = {
      ThinkingLevel::kLow,
      ThinkingLevel::kMedium,
      ThinkingLevel::kHigh,
      ThinkingLevel::kXHigh,
  };
  CHECK(sup->reasoning_levels == expected_sup);
  CHECK(sup->ClampThinking(ThinkingLevel::kMax) == ThinkingLevel::kXHigh);
  REQUIRE(sup->pricing.has_value());
  CHECK(sup->pricing->IsFree());

  // 3. Explicit empty reasoning_levels overrides boolean reasoning:true, and
  // OpenRouter zero per-token strings yield explicit free pricing.
  const auto or_free = router.ResolveModel("gw/openrouter-free");
  REQUIRE(or_free.has_value());
  CHECK(!or_free->SupportsReasoning());
  CHECK(or_free->reasoning_levels.empty());
  REQUIRE(or_free->pricing.has_value());
  CHECK(or_free->pricing->IsFree());

  // 4. Absent, empty, or negative pricing yields unknown (std::nullopt).
  for (const char* id : {"gw/unknown-price-absent", "gw/unknown-price-empty",
                         "gw/unknown-price-negative"}) {
    const auto m = router.ResolveModel(id);
    REQUIRE(m.has_value());
    CHECK(!m->pricing.has_value());
  }
}

TEST_CASE(
    "ModelRouter backed by ModelCatalog: zero-provider defaults, cache "
    "metadata, targeted refresh, and in-place ReloadConfig") {
  ScopedEnv clear_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv clear_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv clear_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv clear_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv clear_or{"OPENROUTER_API_KEY", std::nullopt};

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path tmp_dir =
      fs::temp_directory_path(ec) /
      ("pike-router-catalog-test-" + std::to_string(::getpid()));
  REQUIRE(!ec);
  fs::remove_all(tmp_dir, ec);
  fs::create_directories(tmp_dir, ec);
  REQUIRE(!ec);
  const std::string cache_path =
      (tmp_dir / "model-catalog-cache.json").string();

  std::string current_reply = "reply-v1";
  std::string current_models_json = R"({
    "data": [
      {"id": "gw-alpha", "context_window": 131072, "max_output_tokens": 16384}
    ]
  })";
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        const auto nl = req.find("\r\n");
        const std::string first_line{req.substr(0, nl)};
        if (first_line.starts_with("GET ")) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "application/json"},
                          {"ETag", "\"etag-v1\""}},
              .chunks = {current_models_json},
          };
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" +
                 current_reply +
                 "\"},\"finish_reason\":\"stop\"}]}\n\n"
                 "data: [DONE]\n\n"},
        };
      }};
  REQUIRE(server.ok());

  // 1. Zero ready providers: empty AvailableModels/ActiveModel, never
  // fabricates anthropic/claude-sonnet-4-5, and StartStream emits actionable
  // onboarding hint.
  ModelRouter router{*http, ModelRouter::Config{}};
  CHECK(router.AvailableModels().empty());
  CHECK(router.CatalogModels().empty());
  CHECK(router.ActiveModel().empty());
  CHECK(router.ActiveProvider().empty());
  const auto initial_statuses = router.ProviderStatuses();
  REQUIRE(initial_statuses.size() == 4);
  for (const auto& st : initial_statuses) {
    CHECK(st.is_preset);
    CHECK(!st.ready);
  }
  {
    InferenceRequest req;
    req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};
    auto started = router.StartStream(req, {}, {});
    REQUIRE(!started.has_value());
    CHECK(started.error().message.find("pike provider add") !=
          std::string::npos);
  }

  // 2. ReloadConfig in place (keeping the same ModelRouter& address!) wires
  // stored credentials, declared models, and disk cache cleanly.
  const ModelRouter* router_addr = &router;
  std::int64_t now_sec = 1'700'000'000;
  ModelRouter::Config reloaded_cfg;
  reloaded_cfg.providers["gw"] = ProviderRouteConfig{
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/v1",
  };
  reloaded_cfg.declared_models["gw"] = {
      DeclaredModelEntry{
          .id = "declared-only",
          .name = "Declared Only",
          .context_window = 65536,
          .max_output_tokens = 8192,
      },
  };
  reloaded_cfg.cache_path = cache_path;
  reloaded_cfg.cache_ttl = std::chrono::seconds{600};
  reloaded_cfg.clock = [&now_sec]() { return now_sec; };
  router.ReloadConfig(std::move(reloaded_cfg));
  CHECK(&router == router_addr);

  CHECK(!router.HasProviderCache("gw"));
  CHECK(router.IsProviderCacheStale("gw"));
  REQUIRE(router.AvailableModels().size() == 1);
  CHECK(router.AvailableModels()[0].id == "declared-only");
  CHECK(router.AvailableModels()[0].provenance ==
        MetadataProvenance::kDeclared);
  CHECK(router.ActiveProvider() == "gw");
  CHECK(router.ActiveModel() == "declared-only");

  // 3. Targeted single-provider refresh populates cache and makes it fresh.
  std::optional<pike::Result<pike::ai::CatalogRefreshReport>> refresh_report;
  auto op = router.StartRefreshProvider(
      "gw",
      [&](pike::Result<pike::ai::CatalogRefreshReport> r) {
        refresh_report = std::move(r);
      },
      pike::ai::CatalogRefreshOptions{.force_refresh = true});
  REQUIRE(op.op != 0);
  REQUIRE(loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  REQUIRE(refresh_report.has_value());
  REQUIRE(refresh_report->has_value());
  CHECK(router.HasProviderCache("gw"));
  CHECK(!router.IsProviderCacheStale("gw"));
  const auto alpha = router.ResolveModel("gw/gw-alpha");
  REQUIRE(alpha.has_value());
  CHECK(alpha->context_window == 131072);
  CHECK(alpha->provenance == MetadataProvenance::kDiscovered);

  // Advancing clock past TTL marks cache stale.
  now_sec += 601;
  CHECK(router.IsProviderCacheStale("gw"));

  // Streaming through the reloaded router works in place without recreating it.
  InferenceRequest req;
  req.model = "gw/gw-alpha";
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "ping"}};
  std::string streamed;
  pike::Status st = pike::Ok();
  auto stream_op = pike::StartTask(
      loop,
      router.Stream(req,
                    [&](const StreamEvent& ev) {
                      if (const auto* td = std::get_if<TextDelta>(&ev)) {
                        streamed += td->text;
                      }
                    }),
      [&](pike::Status res) { st = std::move(res); });
  REQUIRE(loop.RunUntil(stream_op.op,
                        pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  REQUIRE(st.has_value());
  CHECK(streamed == "reply-v1");

  fs::remove_all(tmp_dir, ec);
}
