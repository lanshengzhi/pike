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

pike::testing::HttpResponseScript MultiProtocolHandler(
    std::string_view req, std::string* last_req_out = nullptr,
    std::vector<std::string>* lines_out = nullptr) {
  if (last_req_out != nullptr) {
    *last_req_out = std::string{req};
  }
  const std::string line{req.substr(0, req.find("\r\n"))};
  if (lines_out != nullptr) {
    lines_out->push_back(line);
  }
  if (line.starts_with("GET ")) {
    if (line.find("/v1beta/models") != std::string::npos) {
      return {
          .status = 200,
          .headers = {{"Content-Type", "application/json"}},
          .chunks = {
              R"({"models":[{"name":"models/gemini-2.5-pro-exp","displayName":"Gemini 2.5 Pro Exp","inputTokenLimit":2097152,"outputTokenLimit":65536,"thinking":true,"supportedGenerationMethods":["generateContent"]},{"name":"models/text-embedding-004","supportedGenerationMethods":["embedContent"]}]})"}};
    }
    if (line.find("/or/v1/models") != std::string::npos) {
      return {
          .status = 200,
          .headers = {{"Content-Type", "application/json"}},
          .chunks = {
              R"({"data":[{"id":"deepseek/deepseek-r1","name":"DeepSeek R1","context_length":163840,"top_provider":{"max_completion_tokens":32768},"architecture":{"input_modalities":["text","image"]},"supported_parameters":["reasoning"],"pricing":{"prompt":"0.00000055","completion":"0.00000219","input_cache_read":"0.00000014"}}]})"}};
    }
    if (line.find("/broken/") != std::string::npos) {
      return {.status = 503,
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({"error":{"message":"unavailable"}})"}};
    }
    return {
        .status = 200,
        .headers = {{"Content-Type", "application/json"}},
        .chunks = {
            R"({"data":[{"id":"discovered-local","context_window":131072}]})"}};
  }
  if (line.find("/v1/messages") != std::string::npos) {
    return {
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {"event: content_block_delta\ndata: "
                   "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{"
                   "\"type\":\"text_delta\",\"text\":\"ant-ok\"}}\n\nevent: "
                   "message_stop\ndata: {\"type\":\"message_stop\"}\n\n"}};
  }
  if (line.find("/v1/responses") != std::string::npos) {
    return {
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {
            "data: "
            "{\"type\":\"response.output_text.delta\",\"delta\":\"oai-ok\"}"
            "\n\ndata: {\"type\":\"response.completed\",\"response\":{}}\n\n"}};
  }
  if (line.find(":streamGenerateContent") != std::string::npos) {
    return {.status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = {
                "data: "
                "{\"candidates\":[{\"content\":{\"role\":\"model\",\"parts\":[{"
                "\"text\":\"gem-ok\"}]},\"finishReason\":\"STOP\"}]}\n\n"}};
  }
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
    "ModelRouter: multi-protocol routing, credential precedence, fail-closed, "
    "and session isolation") {
  ScopedEnv c1{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv c2{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv c3{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv c4{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv c5{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv c6{"PIKE_TEST_PREC_KEY", std::nullopt};

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());
  std::string last_req;
  pike::testing::LoopbackHttpServer server{loop, [&](std::string_view req) {
                                             return MultiProtocolHandler(
                                                 req, &last_req);
                                           }};
  REQUIRE(server.ok());

  SUBCASE(
      "offline validate, lazy key error, unauthenticated loopback, and "
      "env/stored/header precedence") {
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
    cfg.providers["vllm"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = server.BaseUrl() + "/v1"};
    ModelRouter router{*http, std::move(cfg)};

    CHECK(router.ValidateModel("anthropic/claude-sonnet-4-5").has_value());
    CHECK(router.ValidateModel("vllm/qwen").has_value());
    CHECK_FALSE(router.ValidateModel("unknown/m").has_value());
    CHECK(router.ResolveModel("openai/gpt-5.2-codex")
              ->ClampThinking(ThinkingLevel::kMax) == ThinkingLevel::kHigh);

    // Missing key fails lazily with env var name; loopback streams without key.
    std::string out;
    auto st = StreamOnce(loop, router, "openai/gpt-5.2-codex", out,
                         ThinkingLevel::kMax);
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == pike::ErrorCode::kAuthError);
    CHECK(st.error().message.find("OPENAI_API_KEY") != std::string::npos);

    REQUIRE(StreamOnce(loop, router, "vllm/qwen", out).has_value());
    CHECK(out == "compat-ok");

    // Env keys (including GOOGLE_API_KEY fallback for gemini) work across
    // protocols.
    ScopedEnv sa{"ANTHROPIC_API_KEY", std::string{"ant-k"}};
    ScopedEnv so{"OPENAI_API_KEY", std::string{"oai-k"}};
    ScopedEnv sg{"GOOGLE_API_KEY", std::string{"goog-k"}};
    REQUIRE(StreamOnce(loop, router, "anthropic/claude-sonnet-4-5", out)
                .has_value());
    CHECK(out == "ant-ok");
    REQUIRE(StreamOnce(loop, router, "openai/gpt-5.2-codex", out).has_value());
    CHECK(out == "oai-ok");
    REQUIRE(StreamOnce(loop, router, "gemini/gemini-2.5-pro", out).has_value());
    CHECK(out == "gem-ok");

    // Precedence across all 4 protocols: env > stored > extra_headers >
    // loopback; non-loopback without credentials fails closed.
    struct Spec {
      const char* name;
      ProviderProtocol proto;
      const char* hdr_prefix;
    };
    for (const Spec& s : std::vector<Spec>{
             {"p_ant", ProviderProtocol::kAnthropicMessages, "x-api-key: "},
             {"p_oai", ProviderProtocol::kOpenAiResponses,
              "authorization: Bearer "},
             {"p_gem", ProviderProtocol::kGeminiGenerateContent,
              "x-goog-api-key: "},
             {"p_compat", ProviderProtocol::kOpenAiChatCompletions,
              "authorization: Bearer "},
         }) {
      // Non-loopback fail-closed (including spoofed localhost.evil.com).
      ModelRouter::Config bad_cfg;
      bad_cfg.providers[s.name] = {.protocol = s.proto,
                                   .base_url = "http://localhost.evil.com",
                                   .extra_headers = {{"Authorization", "   "}}};
      ModelRouter bad_r{*http, std::move(bad_cfg)};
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
        CHECK(
            pike::ai::ResolveProviderAuth(s.name, c.providers[s.name]).source ==
            ProviderAuthSource::kEnv);
        ModelRouter r{*http, std::move(c)};
        REQUIRE(
            StreamOnce(loop, r, std::string{s.name} + "/m", out).has_value());
        CHECK(last_req.find(std::string{s.hdr_prefix} + "env-k") !=
              std::string::npos);
      }
      // Stored beats extra_headers & loopback.
      {
        ModelRouter::Config c;
        c.providers[s.name] = {.protocol = s.proto,
                               .base_url = server.BaseUrl(),
                               .api_key_env = "PIKE_TEST_PREC_KEY",
                               .stored_api_key = "stored-k",
                               .extra_headers = {{"X-Api-Key", "hdr-k"}}};
        CHECK(
            pike::ai::ResolveProviderAuth(s.name, c.providers[s.name]).source ==
            ProviderAuthSource::kStored);
        ModelRouter r{*http, std::move(c)};
        REQUIRE(
            StreamOnce(loop, r, std::string{s.name} + "/m", out).has_value());
        CHECK(last_req.find(std::string{s.hdr_prefix} + "stored-k") !=
              std::string::npos);
      }
    }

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
    ModelRouter hr{*http, std::move(hcfg)};
    REQUIRE(StreamOnce(loop, hr, "hdr_ant/m1", out).has_value());
    CHECK(last_req.find("x-api-key:") == std::string::npos);
    CHECK(last_req.find("Authorization: Bearer gw-tok") != std::string::npos);
  }

  SUBCASE(
      "concurrent sessions stay isolated and correlate prompt_cache_key per "
      "request") {
    ScopedEnv or_key{"OPENROUTER_API_KEY", std::string{"or-k"}};
    std::vector<std::string> reqs;
    pike::testing::LoopbackHttpServer srv{
        loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
          reqs.emplace_back(req);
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
    ModelRouter router{*http, std::move(cfg)};
    REQUIRE(router.SelectModel("openrouter/anthropic/claude-sonnet-4-5")
                .has_value());

    InferenceRequest ra{
        .model = "local_a/alpha",
        .messages = {{.role = MessageRole::kUser, .content = "hi"}},
        .session_id = "sess-a"};
    InferenceRequest rb{
        .model = "",
        .messages = {{.role = MessageRole::kUser, .content = "yo"}}};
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
    REQUIRE(
        loop.RunUntil(done, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    CHECK(oa == "p1-p2");
    CHECK(ob == "p1-p2");
    REQUIRE(reqs.size() == 2);
    bool saw_a = false, saw_or = false;
    for (const auto& r : reqs) {
      if (r.find("POST /a/v1/chat/completions") != std::string::npos) {
        saw_a = true;
        CHECK(r.find("\"prompt_cache_key\":\"sess-a\"") != std::string::npos);
      } else if (r.find("POST /or/v1/chat/completions") != std::string::npos) {
        saw_or = true;
        CHECK(r.find("prompt_cache_key") == std::string::npos);
      }
    }
    CHECK(saw_a);
    CHECK(saw_or);
  }
}

TEST_CASE(
    "ModelRouter: live /models discovery, xhigh/max fidelity, pricing, and "
    "ReloadConfig") {
  ScopedEnv c1{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv c2{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv c3{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv c4{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv c5{"OPENROUTER_API_KEY", std::nullopt};

  pike::EventLoop loop;
  auto http = pike::HttpClient::Create(loop);
  REQUIRE(http.has_value());

  SUBCASE(
      "StartRefreshCatalog parses OpenRouter/Gemini, retains declared on 503, "
      "and filters embeddings") {
    ScopedEnv sg{"GEMINI_API_KEY", std::string{"gem-k"}};
    ScopedEnv so{"OPENROUTER_API_KEY", std::string{"or-k"}};
    std::vector<std::string> lines;
    pike::testing::LoopbackHttpServer srv{loop, [&](std::string_view req) {
                                            return MultiProtocolHandler(
                                                req, nullptr, &lines);
                                          }};
    REQUIRE(srv.ok());

    ModelRouter::Config cfg;
    cfg.providers["openrouter"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/or/v1",
        .api_key_env = "OPENROUTER_API_KEY"};
    cfg.providers["gemini"] = {
        .protocol = ProviderProtocol::kGeminiGenerateContent,
        .base_url = srv.BaseUrl() + "/gem",
        .api_key_env = "GEMINI_API_KEY"};
    cfg.providers["broken"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/broken/v1"};
    cfg.declared_models["broken"] = {
        {.id = "fallback", .context_window = 32768}};
    ModelRouter router{*http, std::move(cfg)};

    std::optional<pike::Result<std::vector<pike::ai::ModelInfo>>> refreshed;
    auto op = router.StartRefreshCatalog(
        [&](pike::Result<std::vector<pike::ai::ModelInfo>> r) {
          refreshed = std::move(r);
        });
    REQUIRE(op.op != 0);
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
    REQUIRE(refreshed.has_value());
    REQUIRE(refreshed->has_value());
    CHECK(lines.size() == 3);

    const auto r1 = router.ResolveModel("openrouter/deepseek/deepseek-r1");
    REQUIRE(r1.has_value());
    CHECK(r1->context_window == 163840);
    CHECK(r1->SupportsImageInput());
    CHECK(r1->SupportsReasoning());
    CHECK(r1->pricing->input_per_million == doctest::Approx(0.55));

    CHECK(router.ResolveModel("gemini/gemini-2.5-pro-exp")->context_window ==
          2097152);
    for (const auto& m : **refreshed) {
      CHECK(m.id != "text-embedding-004");
    }
    CHECK(router.ResolveModel("broken/fallback")->context_window == 32768);
  }

  SUBCASE(
      "discovery fidelity (xhigh/max, free vs unknown pricing), zero-provider, "
      "and ReloadConfig") {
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

    // Zero ready providers -> empty catalog & onboarding hint.
    ModelRouter router{*http, ModelRouter::Config{}};
    CHECK(router.AvailableModels().empty());
    InferenceRequest empty_req{
        .messages = {{.role = MessageRole::kUser, .content = "hi"}}};
    auto err = router.StartStream(empty_req, {}, {});
    REQUIRE_FALSE(err.has_value());
    CHECK(err.error().message.find("pike provider add") != std::string::npos);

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
    REQUIRE(
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
            .has_value());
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
             {ThinkingLevel::kXHigh, "\"reasoning_effort\":\"xhigh\""},
             {ThinkingLevel::kMax, "\"reasoning_effort\":\"max\""},
         }) {
      std::string out;
      REQUIRE(
          StreamOnce(loop, router, "gw/vision-xhigh", out, lvl).has_value());
      CHECK(last_chat.find(wire) != std::string::npos);
    }
  }
}
