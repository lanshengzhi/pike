#include "HttpTestRequest.hpp"
#include "JsonTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"
#include "ProviderTestHelpers.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelRouter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::DeclaredModelEntry;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::MetadataProvenance;
using pike::ai::ModelMessage;
using pike::ai::ModelRouter;
using pike::ai::ProviderAuthSource;
using pike::ai::ProviderProtocol;
using pike::ai::ProviderRouteConfig;
using pike::ai::StreamEvent;
using pike::ai::TextDelta;
using pike::ai::ThinkingLevel;
using pike::test::PumpStream;
using pike::test::ScopedEnv;
using pike::test::StreamCollector;
using pike::test::TempDir;

struct RouterFixture {
  ScopedEnv anthropic_key{"ANTHROPIC_API_KEY"};
  ScopedEnv openai_key{"OPENAI_API_KEY"};
  ScopedEnv gemini_key{"GEMINI_API_KEY"};
  ScopedEnv google_key{"GOOGLE_API_KEY"};
  ScopedEnv openrouter_key{"OPENROUTER_API_KEY"};
  ScopedEnv test_key{"PIKE_TEST_PREC_KEY"};
  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
};

pike::testing::HttpResponseScript GeminiCatalog(std::string_view raw) {
  const auto request = pike::testing::ParseRecordedRequest(raw);
  CHECK(request.method == "GET");
  CHECK(request.target == "/gem/v1beta/models");
  return {
      .status = 200,
      .headers = {{"Content-Type", "application/json"}},
      .chunks = {
          R"({"models":[{"name":"models/gemini-2.5-pro-exp","displayName":"Gemini 2.5 Pro Exp","inputTokenLimit":2097152,"outputTokenLimit":65536,"thinking":true,"supportedGenerationMethods":["generateContent"]},{"name":"models/text-embedding-004","supportedGenerationMethods":["embedContent"]}]})"}};
}

pike::testing::HttpResponseScript OpenRouterCatalog(std::string_view raw) {
  const auto request = pike::testing::ParseRecordedRequest(raw);
  CHECK(request.method == "GET");
  CHECK(request.target == "/or/v1/models");
  return {
      .status = 200,
      .headers = {{"Content-Type", "application/json"}},
      .chunks = {
          R"({"data":[{"id":"deepseek/deepseek-r1","name":"DeepSeek R1","context_length":163840,"top_provider":{"max_completion_tokens":32768},"architecture":{"input_modalities":["text","image"]},"supported_parameters":["reasoning"],"pricing":{"prompt":"0.00000055","completion":"0.00000219","input_cache_read":"0.00000014"}}]})"}};
}

pike::testing::HttpResponseScript UnavailableCatalog(std::string_view raw) {
  const auto request = pike::testing::ParseRecordedRequest(raw);
  CHECK(request.method == "GET");
  CHECK(request.target == "/broken/v1/models");
  return {.status = 503,
          .headers = {{"Content-Type", "application/json"}},
          .chunks = {R"({"error":{"message":"unavailable"}})"}};
}

pike::testing::HttpResponseScript AnthropicStream(std::string_view raw) {
  const auto request = pike::testing::ParseRecordedRequest(raw);
  CHECK(request.method == "POST");
  CHECK(request.target == "/v1/messages");
  return {.status = 200,
          .headers = {{"Content-Type", "text/event-stream"}},
          .chunks = {"event: content_block_delta\ndata: "
                     "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{"
                     "\"type\":\"text_delta\",\"text\":\"ant-ok\"}}\n\nevent: "
                     "message_stop\ndata: {\"type\":\"message_stop\"}\n\n"}};
}

pike::testing::HttpResponseScript ResponsesStream(std::string_view raw) {
  const auto request = pike::testing::ParseRecordedRequest(raw);
  CHECK(request.method == "POST");
  CHECK(request.target == "/v1/responses");
  return {
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {
          "data: "
          "{\"type\":\"response.output_text.delta\",\"delta\":\"oai-ok\"}"
          "\n\ndata: {\"type\":\"response.completed\",\"response\":{}}\n\n"}};
}

pike::testing::HttpResponseScript GeminiStream(std::string_view raw) {
  const auto request = pike::testing::ParseRecordedRequest(raw);
  CHECK(request.method == "POST");
  CHECK(request.target.find(":streamGenerateContent") != std::string::npos);
  return {.status = 200,
          .headers = {{"Content-Type", "text/event-stream"}},
          .chunks = {
              "data: "
              "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{"
              "\"text\":\"gem-ok\"}]},\"finishReason\":\"STOP\"}]}\n\n"}};
}

pike::testing::HttpResponseScript ChatStream(std::string_view) {
  return {
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {"data: "
                 "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"compat-"
                 "ok\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n"}};
}

pike::Status StreamOnce(pike::EventLoop& loop, ModelRouter& router,
                        std::string model, std::string& out,
                        ThinkingLevel thinking = ThinkingLevel::kOff) {
  out.clear();
  InferenceRequest req;
  req.model = std::move(model);
  req.thinking = thinking;
  req.messages = {ModelMessage{.role = MessageRole::kUser, .content = "hi"}};
  return PumpStream(loop, router.Stream(req, [&](const StreamEvent& ev) {
    if (const auto* td = std::get_if<TextDelta>(&ev)) {
      out += td->text;
    }
  }));
}

}  // namespace

TEST_CASE("IsLoopbackUrl strictly parses host and delimiter boundaries") {
  for (std::string_view ok : {
           "http://localhost",
           "http://localhost:8080/v1",
           "https://LOCALHOST:8443/v1",
           "http://localhost?foo=bar",
           "http://127.0.0.1",
           "http://127.0.0.1:11434/v1",
           "https://127.0.0.1:8443",
           "http://[::1]",
           "http://[::1]:8080/v1",
           "https://[::1]:8443/v1",
       }) {
    CHECK(pike::ai::IsLoopbackUrl(ok));
  }
  for (std::string_view bad : {
           "",
           "http://localhost.evil.com/v1",
           "https://localhost.evil.com:8080/v1",
           "http://127.0.0.1.evil.com/v1",
           "http://127.0.0.10:8080/v1",
           "http://localhost@evil.com/v1",
           "http://[::1].evil.com/v1",
           "http://[::1]evil/v1",
           "http://192.168.1.5:8080/v1",
           "https://api.openai.com/v1",
           "ftp://localhost:8080/v1",
       }) {
    CHECK_FALSE(pike::ai::IsLoopbackUrl(bad));
  }
}

TEST_CASE(
    "ModelRouter validates models before requiring streaming credentials") {
  RouterFixture fixture;
  auto& loop = fixture.loop;
  auto& http = fixture.http;
  pike::testing::LoopbackHttpServer server{loop, ChatStream};
  REQUIRE(server.ok());
  ModelRouter::Config cfg;
  cfg.providers["anthropic"] = {
      .protocol = ProviderProtocol::kAnthropicMessages,
      .base_url = server.BaseUrl(),
      .api_key_env = "ANTHROPIC_API_KEY"};
  cfg.providers["openai"] = {.protocol = ProviderProtocol::kOpenAiResponses,
                             .base_url = server.BaseUrl(),
                             .api_key_env = "OPENAI_API_KEY"};
  cfg.providers["gemini"] = {
      .protocol = ProviderProtocol::kGeminiGenerateContent,
      .base_url = server.BaseUrl(),
      .api_key_env = "GEMINI_API_KEY"};
  cfg.providers["vllm"] = {.protocol = ProviderProtocol::kOpenAiChatCompletions,
                           .base_url = server.BaseUrl() + "/v1"};
  ModelRouter router{http, std::move(cfg)};

  CHECK(router.ValidateModel("anthropic/claude-sonnet-4-5").has_value());
  CHECK(router.ValidateModel("vllm/qwen").has_value());
  CHECK_FALSE(router.ValidateModel("unknown/m").has_value());
  const auto resolved = router.ResolveModel("openai/gpt-5.2-codex");
  REQUIRE(resolved.has_value());
  CHECK(resolved->ClampThinking(ThinkingLevel::kMax) == ThinkingLevel::kHigh);

  // Missing key fails lazily with env var name; loopback streams without key.
  std::string out;
  auto st = StreamOnce(loop, router, "openai/gpt-5.2-codex", out,
                       ThinkingLevel::kMax);
  REQUIRE_FALSE(st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kAuthError);
  CHECK(st.error().message.find("OPENAI_API_KEY") != std::string::npos);

  REQUIRE(StreamOnce(loop, router, "vllm/qwen", out).has_value());
  CHECK(out == "compat-ok");
}

TEST_CASE("ModelRouter streams through the configured provider protocol") {
  RouterFixture fixture;
  auto& loop = fixture.loop;
  auto& http = fixture.http;
  ScopedEnv anthropic{"ANTHROPIC_API_KEY", "ant-k"};
  ScopedEnv openai{"OPENAI_API_KEY", "oai-k"};
  ScopedEnv google{"GOOGLE_API_KEY", "goog-k"};
  const struct Route {
    const char* provider;
    ProviderProtocol protocol;
    const char* key_env;
    const char* model;
    const char* expected_text;
    pike::testing::HttpResponseScript (*respond)(std::string_view);
  } routes[] = {
      {"anthropic", ProviderProtocol::kAnthropicMessages, "ANTHROPIC_API_KEY",
       "claude-sonnet-4-5", "ant-ok", AnthropicStream},
      {"openai", ProviderProtocol::kOpenAiResponses, "OPENAI_API_KEY",
       "gpt-5.2-codex", "oai-ok", ResponsesStream},
      {"gemini", ProviderProtocol::kGeminiGenerateContent, "GEMINI_API_KEY",
       "gemini-2.5-pro", "gem-ok", GeminiStream},
  };
  for (const auto& route : routes) {
    CAPTURE(route.provider);
    pike::testing::LoopbackHttpServer server{loop, route.respond};
    REQUIRE(server.ok());
    ModelRouter::Config cfg;
    cfg.providers[route.provider] = {.protocol = route.protocol,
                                     .base_url = server.BaseUrl(),
                                     .api_key_env = route.key_env};
    ModelRouter router{http, std::move(cfg)};
    std::string out;
    REQUIRE(StreamOnce(loop, router,
                       std::string{route.provider} + "/" + route.model, out)
                .has_value());
    CHECK(out == route.expected_text);
  }
}

TEST_CASE(
    "ModelRouter prefers environment keys, then stored keys, and requires "
    "remote authentication") {
  RouterFixture fixture;
  auto& loop = fixture.loop;
  auto& http = fixture.http;
  std::string out;
  // Precedence across all 4 protocols: env > stored > extra_headers >
  // loopback; non-loopback without credentials fails closed.
  struct Spec {
    const char* name;
    ProviderProtocol proto;
    const char* header;
    const char* value_prefix;
    pike::testing::HttpResponseScript (*respond)(std::string_view);
  };
  for (const Spec& s : std::vector<Spec>{
           {"p_ant", ProviderProtocol::kAnthropicMessages, "x-api-key", "",
            AnthropicStream},
           {"p_oai", ProviderProtocol::kOpenAiResponses, "authorization",
            "Bearer ", ResponsesStream},
           {"p_gem", ProviderProtocol::kGeminiGenerateContent, "x-goog-api-key",
            "", GeminiStream},
           {"p_compat", ProviderProtocol::kOpenAiChatCompletions,
            "authorization", "Bearer ", ChatStream},
       }) {
    CAPTURE(s.name);
    pike::testing::RecordedHttpRequest last_req;
    pike::testing::LoopbackHttpServer server{
        loop, [&](std::string_view request) {
          last_req = pike::testing::ParseRecordedRequest(request);
          return s.respond(request);
        }};
    REQUIRE(server.ok());
    // Non-loopback fail-closed (including spoofed localhost.evil.com).
    ModelRouter::Config bad_cfg;
    bad_cfg.providers[s.name] = {.protocol = s.proto,
                                 .base_url = "http://localhost.evil.com",
                                 .extra_headers = {{"Authorization", "   "}}};
    ModelRouter bad_r{http, std::move(bad_cfg)};
    auto fail = StreamOnce(loop, bad_r, std::string{s.name} + "/m", out);
    REQUIRE_FALSE(fail.has_value());
    CHECK(fail.error().code == pike::ErrorCode::kAuthError);

    // Env beats stored.
    {
      ScopedEnv env_k{"PIKE_TEST_PREC_KEY", std::string{"env-k"}};
      ModelRouter::Config c;
      c.providers[s.name] = {.protocol = s.proto,
                             .base_url = server.BaseUrl(),
                             .api_key_env = "PIKE_TEST_PREC_KEY",
                             .stored_api_key = "stored-k"};
      CHECK(pike::ai::ResolveProviderAuth(s.name, c.providers[s.name]).source ==
            ProviderAuthSource::kEnv);
      ModelRouter r{http, std::move(c)};
      REQUIRE(StreamOnce(loop, r, std::string{s.name} + "/m", out).has_value());
      CHECK(last_req.Header(s.header) == std::string{s.value_prefix} + "env-k");
    }
    // Stored beats extra_headers & loopback.
    {
      ModelRouter::Config c;
      c.providers[s.name] = {.protocol = s.proto,
                             .base_url = server.BaseUrl(),
                             .api_key_env = "PIKE_TEST_PREC_KEY",
                             .stored_api_key = "stored-k",
                             .extra_headers = {{"X-Api-Key", "hdr-k"}}};
      CHECK(pike::ai::ResolveProviderAuth(s.name, c.providers[s.name]).source ==
            ProviderAuthSource::kStored);
      ModelRouter r{http, std::move(c)};
      REQUIRE(StreamOnce(loop, r, std::string{s.name} + "/m", out).has_value());
      CHECK(last_req.Header(s.header) ==
            std::string{s.value_prefix} + "stored-k");
    }
  }
}

TEST_CASE(
    "ModelRouter forwards gateway credentials without an empty provider "
    "header") {
  RouterFixture fixture;
  auto& loop = fixture.loop;
  auto& http = fixture.http;
  std::string out;
  pike::testing::RecordedHttpRequest last_req;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        last_req = pike::testing::ParseRecordedRequest(request);
        return AnthropicStream(request);
      }};
  REQUIRE(server.ok());
  // All 4 header names accepted case-insensitively & streamed without empty
  // default header.
  for (const char* h :
       {"Authorization", "x-api-key", "X-Goog-Api-Key", "API-Key"}) {
    ProviderRouteConfig r{.protocol = ProviderProtocol::kAnthropicMessages,
                          .base_url = "https://gw.example",
                          .extra_headers = {{h, "tok"}}};
    CHECK(pike::ai::ResolveProviderAuth("h", r).source ==
          ProviderAuthSource::kHeader);
  }
  ModelRouter::Config hcfg;
  hcfg.providers["hdr_ant"] = {
      .protocol = ProviderProtocol::kAnthropicMessages,
      .base_url = server.BaseUrl(),
      .api_key_env = "PIKE_TEST_PREC_KEY",
      .extra_headers = {{"Authorization", "Bearer gw-tok"}}};
  ModelRouter hr{http, std::move(hcfg)};
  REQUIRE(StreamOnce(loop, hr, "hdr_ant/m1", out).has_value());
  CHECK_FALSE(last_req.HasHeader("x-api-key"));
  CHECK(last_req.Header("Authorization") == "Bearer gw-tok");
}

TEST_CASE("ModelRouter keeps cache keys isolated across concurrent sessions") {
  RouterFixture fixture;
  auto& loop = fixture.loop;
  auto& http = fixture.http;

  ScopedEnv or_key{"OPENROUTER_API_KEY", std::string{"or-k"}};
  std::vector<pike::testing::RecordedHttpRequest> reqs;
  pike::testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        reqs.push_back(pike::testing::ParseRecordedRequest(req));
        return {
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: "
                 "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"p1-\"},"
                 "\"finish_reason\":null}]}\n\n",
                 "data: "
                 "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"p2\"},"
                 "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n"},
            .chunk_delays_ms = {0, 15}};
      }};
  REQUIRE(srv.ok());

  ModelRouter::Config cfg;
  cfg.providers["local_a"] = {
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = srv.BaseUrl() + "/a/v1"};
  cfg.providers["openrouter"] = {
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = srv.BaseUrl() + "/or/v1",
      .api_key_env = "OPENROUTER_API_KEY"};
  ModelRouter router{http, std::move(cfg)};
  REQUIRE(
      router.SelectModel("openrouter/anthropic/claude-sonnet-4-5").has_value());

  InferenceRequest ra{
      .model = "local_a/alpha",
      .messages = {{.role = MessageRole::kUser, .content = "hi"}},
      .session_id = "sess-a"};
  InferenceRequest rb{
      .model = "", .messages = {{.role = MessageRole::kUser, .content = "yo"}}};
  const pike::OpId done = loop.CreateOp();
  int rem = 2;
  std::string oa, ob;
  auto sa = router.StartStream(
      ra,
      [&](const StreamEvent& e) {
        if (const auto* t = std::get_if<TextDelta>(&e)) oa += t->text;
      },
      [&](pike::Status st) {
        CHECK(st.has_value());
        if (--rem == 0) loop.Complete(done);
      });
  auto sb = router.StartStream(
      rb,
      [&](const StreamEvent& e) {
        if (const auto* t = std::get_if<TextDelta>(&e)) ob += t->text;
      },
      [&](pike::Status st) {
        CHECK(st.has_value());
        if (--rem == 0) loop.Complete(done);
      });
  REQUIRE(sa.has_value());
  REQUIRE(sb.has_value());
  REQUIRE(loop.RunUntil(done, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  CHECK(oa == "p1-p2");
  CHECK(ob == "p1-p2");
  REQUIRE(reqs.size() == 2);
  bool saw_a = false, saw_or = false;
  for (const auto& r : reqs) {
    CHECK(r.method == "POST");
    const auto body = pike::test::ParseJson(r.body);
    if (r.target == "/a/v1/chat/completions") {
      saw_a = true;
      CHECK(body["prompt_cache_key"].get_string() == "sess-a");
    } else if (r.target == "/or/v1/chat/completions") {
      saw_or = true;
      CHECK_FALSE(body.get_object().contains("prompt_cache_key"));
    }
  }
  CHECK(saw_a);
  CHECK(saw_or);
}

TEST_CASE(
    "ModelRouter discovers provider models and retains declared fallback on "
    "failure") {
  RouterFixture fixture;
  auto& loop = fixture.loop;
  auto& http = fixture.http;
  ScopedEnv sg{"GEMINI_API_KEY", std::string{"gem-k"}};
  ScopedEnv so{"OPENROUTER_API_KEY", std::string{"or-k"}};
  int catalog_requests = 0;
  pike::testing::LoopbackHttpServer openrouter{loop, [&](std::string_view req) {
                                                 ++catalog_requests;
                                                 return OpenRouterCatalog(req);
                                               }};
  pike::testing::LoopbackHttpServer gemini{loop, [&](std::string_view req) {
                                             ++catalog_requests;
                                             return GeminiCatalog(req);
                                           }};
  pike::testing::LoopbackHttpServer broken{loop, [&](std::string_view req) {
                                             ++catalog_requests;
                                             return UnavailableCatalog(req);
                                           }};
  REQUIRE(openrouter.ok());
  REQUIRE(gemini.ok());
  REQUIRE(broken.ok());

  ModelRouter::Config cfg;
  cfg.providers["openrouter"] = {
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = openrouter.BaseUrl() + "/or/v1",
      .api_key_env = "OPENROUTER_API_KEY"};
  cfg.providers["gemini"] = {
      .protocol = ProviderProtocol::kGeminiGenerateContent,
      .base_url = gemini.BaseUrl() + "/gem",
      .api_key_env = "GEMINI_API_KEY"};
  cfg.providers["broken"] = {
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = broken.BaseUrl() + "/broken/v1"};
  cfg.declared_models["broken"] = {{.id = "fallback", .context_window = 32768}};
  ModelRouter router{http, std::move(cfg)};

  std::optional<pike::Result<std::vector<pike::ai::ModelInfo>>> refreshed;
  auto op = router.StartRefreshCatalog(
      [&](pike::Result<std::vector<pike::ai::ModelInfo>> r) {
        refreshed = std::move(r);
      });
  REQUIRE(op.op != 0);
  REQUIRE(loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  REQUIRE(refreshed.has_value());
  REQUIRE(refreshed->has_value());
  CHECK(catalog_requests == 3);

  const auto r1 = router.ResolveModel("openrouter/deepseek/deepseek-r1");
  REQUIRE(r1.has_value());
  CHECK(r1->context_window == 163840);
  CHECK(r1->SupportsImageInput());
  CHECK(r1->SupportsReasoning());
  REQUIRE(r1->pricing.has_value());
  CHECK(r1->pricing->input_per_million == doctest::Approx(0.55));

  CHECK(router.ResolveModel("gemini/gemini-2.5-pro-exp")->context_window ==
        2097152);
  for (const auto& m : **refreshed) {
    CHECK(m.id != "text-embedding-004");
  }
  CHECK(router.ResolveModel("broken/fallback")->context_window == 32768);
}

TEST_CASE(
    "ModelRouter reports an authentication failure with no ready provider") {
  RouterFixture fixture;
  auto& http = fixture.http;
  ModelRouter router{http, ModelRouter::Config{}};
  CHECK(router.AvailableModels().empty());
  InferenceRequest empty_req{
      .messages = {{.role = MessageRole::kUser, .content = "hi"}}};
  auto err = router.StartStream(empty_req, {}, {});
  REQUIRE_FALSE(err.has_value());
  CHECK(err.error().code == pike::ErrorCode::kAuthError);
}

TEST_CASE(
    "ModelRouter refreshes model metadata after reloading configuration") {
  RouterFixture fixture;
  auto& loop = fixture.loop;
  auto& http = fixture.http;
  TempDir tmp;
  std::string last_chat;
  pike::testing::LoopbackHttpServer srv{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        if (req.starts_with("GET ")) {
          return {.status = 200,
                  .headers = {{"Content-Type", "application/json"},
                              {"ETag", "\"v1\""}},
                  .chunks = {R"({"data":[
                      {"id":"vision-xhigh","context_window":262144,"modalities":{"input":["text","image"]},"reasoning_levels":["minimal","low","medium","high","xhigh","max"],"pricing":{"input_per_million":2.5,"output_per_million":10.0,"cache_write_1h_per_million":6.0}},
                      {"id":"free-only","reasoning":true,"reasoning_levels":[],"pricing":{"prompt":"0","completion":"0"}},
                      {"id":"unknown-price","pricing":{"input_per_million":-1,"output_per_million":-1}}
                    ]})"}};
        }
        last_chat = std::string{req};
        return {
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = {
                "data: "
                "{\"choices\":[{\"index\":0,\"delta\":{\"content\":\"done\"},"
                "\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n"}};
      }};
  REQUIRE(srv.ok());

  ModelRouter router{http, {}};
  // ReloadConfig in place wires cache & clock; targeted refresh populates
  // discovered models.
  std::int64_t now_sec = 1'700'000'000;
  ModelRouter::Config cfg;
  cfg.providers["gw"] = {.protocol = ProviderProtocol::kOpenAiChatCompletions,
                         .base_url = srv.BaseUrl() + "/v1"};
  cfg.declared_models["gw"] = {{.id = "decl-only", .context_window = 65536}};
  cfg.cache_path = tmp.Path() + "/cache.json";
  cfg.cache_ttl = std::chrono::seconds{600};
  cfg.clock = [&]() { return now_sec; };
  router.ReloadConfig(std::move(cfg));
  CHECK(router.AvailableModels()[0].provenance ==
        MetadataProvenance::kDeclared);

  std::optional<pike::Result<pike::ai::CatalogRefreshReport>> rep;
  auto op = router.StartRefreshProvider(
      "gw", [&](auto r) { rep = std::move(r); }, {.force_refresh = true});
  REQUIRE(loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  REQUIRE(rep.has_value());
  REQUIRE(rep->has_value());
  CHECK(router.HasProviderCache("gw"));
  CHECK_FALSE(router.IsProviderCacheStale("gw"));
  now_sec += 601;
  CHECK(router.IsProviderCacheStale("gw"));

  const auto v = router.ResolveModel("gw/vision-xhigh");
  REQUIRE(v.has_value());
  CHECK(v->SupportsImageInput());
  CHECK(v->pricing->cache_write_1h_per_million == doctest::Approx(6.0));
  CHECK(router.ResolveModel("gw/free-only")->pricing->IsFree());
  CHECK(router.ResolveModel("gw/free-only")->reasoning_levels.empty());
  CHECK_FALSE(router.ResolveModel("gw/unknown-price")->pricing.has_value());

  for (const auto& [lvl, wire] :
       std::vector<std::pair<ThinkingLevel, std::string_view>>{
           {ThinkingLevel::kXHigh, "xhigh"},
           {ThinkingLevel::kMax, "max"},
       }) {
    std::string out;
    REQUIRE(StreamOnce(loop, router, "gw/vision-xhigh", out, lvl).has_value());
    const auto body = pike::test::ParseJson(
        pike::testing::ParseRecordedRequest(last_chat).body);
    CHECK(body["reasoning_effort"].get_string() == wire);
  }
}
