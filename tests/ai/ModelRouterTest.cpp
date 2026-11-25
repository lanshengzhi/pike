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
  router.SetSessionAffinity("router-session-7");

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
