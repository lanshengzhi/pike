#include "HttpTestRequest.hpp"
#include "JsonContractChecks.hpp"
#include "LoopbackHttpServer.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelCatalog.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"

#include <chrono>
#include <deque>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::ai::CatalogRefreshOptions;
using pike::ai::CatalogRefreshReport;
using pike::ai::DeclaredModelEntry;
using pike::ai::InputModality;
using pike::ai::MetadataProvenance;
using pike::ai::ModelCatalog;
using pike::ai::ModelPricing;
using pike::ai::ProviderAuthSource;
using pike::ai::ProviderProtocol;
using pike::ai::ProviderRefreshOutcome;
using pike::ai::ProviderRouteConfig;
using pike::ai::ThinkingLevel;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::WriteFileWithParents;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

struct PresetCredentialsUnset {
  ScopedEnv c1{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv c2{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv c3{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv c4{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv c5{"OPENROUTER_API_KEY", std::nullopt};
};

pike::Result<CatalogRefreshReport> Refresh(
    pike::EventLoop& loop, ModelCatalog& catalog,
    CatalogRefreshOptions options = {},
    std::optional<std::string_view> provider = std::nullopt) {
  std::optional<pike::Result<CatalogRefreshReport>> result;
  auto complete = [&](auto report) { result = std::move(report); };
  auto op = provider
                ? catalog.StartRefreshProvider(*provider, complete, options)
                : catalog.StartRefreshAll(complete, options);
  if (op.op != 0) {
    const auto status =
        loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5});
    if (!status) {
      op.Cancel();
      return std::unexpected(status.error());
    }
  }
  REQUIRE(result.has_value());
  return std::move(*result);
}

}  // namespace

TEST_CASE("ModelCatalog round-trips metadata provenance names") {
  for (const auto& [p, name] :
       std::vector<std::pair<MetadataProvenance, std::string_view>>{
           {MetadataProvenance::kUnknown, "unknown"},
           {MetadataProvenance::kDeclared, "declared"},
           {MetadataProvenance::kDiscovered, "discovered"},
           {MetadataProvenance::kCached, "cached"},
           {MetadataProvenance::kHeuristic, "heuristic"},
       }) {
    CHECK(pike::ai::MetadataProvenanceName(p) == name);
    CHECK(pike::ai::ParseMetadataProvenance(
              p == MetadataProvenance::kDiscovered ? "DISCOVERED" : name) == p);
  }
  CHECK_FALSE(pike::ai::ParseMetadataProvenance("bogus").has_value());
}

TEST_CASE("ModelCatalog exposes provider presets and readiness") {
  const PresetCredentialsUnset credentials;
  REQUIRE(pike::ai::ProviderPresets().size() == 4);
  CHECK(pike::ai::FindProviderPreset("anthropic")->protocol ==
        ProviderProtocol::kAnthropicMessages);
  CHECK(pike::ai::FindProviderPreset("openai")->protocol ==
        ProviderProtocol::kOpenAiResponses);
  CHECK(pike::ai::FindProviderPreset("gemini")->fallback_api_key_env ==
        "GOOGLE_API_KEY");
  CHECK(pike::ai::FindProviderPreset("openrouter")->protocol ==
        ProviderProtocol::kOpenAiChatCompletions);
  CHECK(pike::ai::FindProviderPreset("unknown") == nullptr);

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
  {
    ModelCatalog empty_cat(http);
    CHECK(empty_cat.ReadyModels().empty());
    CHECK(empty_cat.ProviderStatuses().size() == 4);
  }
  {
    ScopedEnv set_oai{"OPENAI_API_KEY", std::string{"sk-env"}};
    ScopedEnv unset_rem{"REMOTE_GW_KEY", std::nullopt};
    ModelCatalog::Config cfg{};
    cfg.stored_api_keys["anthropic"] = "sk-stored";
    cfg.providers["local_gw"] = {
        .protocol = ProviderProtocol::kAnthropicMessages,
        .base_url = "http://127.0.0.1:4000"};
    cfg.providers["remote"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = "https://gw.example/v1",
        .api_key_env = "REMOTE_GW_KEY"};
    ModelCatalog cat(http, std::move(cfg));
    CHECK(cat.FindProviderStatus("anthropic")->auth_source ==
          ProviderAuthSource::kStored);
    CHECK(cat.FindProviderStatus("openai")->auth_source ==
          ProviderAuthSource::kEnv);
    CHECK_FALSE(cat.FindProviderStatus("gemini")->ready);
    CHECK(cat.FindProviderStatus("local_gw")->auth_source ==
          ProviderAuthSource::kLoopback);
    CHECK_FALSE(cat.FindProviderStatus("remote")->ready);
  }
}

TEST_CASE("ModelCatalog infers limits for recognizable model families") {
  const PresetCredentialsUnset credentials;
  pike::EventLoop loop;
  auto http = pike::HttpClient::CreateUntraced(loop);
  ModelCatalog catalog{http, {}};
  for (const auto& [id, ctx, max_out, max_lvl] :
       std::vector<std::tuple<std::string_view, std::int64_t, std::int64_t,
                              ThinkingLevel>>{
           {"claude-sonnet-4-5", 200'000, 64'000, ThinkingLevel::kMax},
           {"anthropic/claude-opus-4-6", 200'000, 64'000, ThinkingLevel::kMax},
           {"gpt-5.2-codex", 400'000, 128'000, ThinkingLevel::kHigh},
           {"o3-mini", 200'000, 100'000, ThinkingLevel::kHigh},
           {"google/gemini-2.5-pro", 1'048'576, 65'536, ThinkingLevel::kMax},
       }) {
    CAPTURE(id);
    const auto model = catalog.ResolveModelWithHeuristics("local_gw", id);
    CHECK(model.context_window == ctx);
    CHECK(model.max_output_tokens == max_out);
    REQUIRE_FALSE(model.reasoning_levels.empty());
    CHECK(model.reasoning_levels.back() == max_lvl);
    CHECK(model.provenance == MetadataProvenance::kHeuristic);
    CHECK_FALSE(model.pricing.has_value());
  }
  for (std::string_view id : {"custom-local-7b", "o100-custom"}) {
    CAPTURE(id);
    const auto model = catalog.ResolveModelWithHeuristics("local_gw", id);
    CHECK(model.context_window == 0);
    CHECK(model.max_output_tokens == 0);
    CHECK(model.reasoning_levels.empty());
    CHECK(model.provenance == MetadataProvenance::kUnknown);
  }
}

TEST_CASE(
    "ModelCatalog handles missing, malformed and unsupported cache files") {
  const PresetCredentialsUnset credentials;
  pike::EventLoop loop;
  auto http = pike::HttpClient::CreateUntraced(loop);
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());
  const auto cache_file = std::filesystem::path{tmp.Path()} / "cache.json";
  ModelCatalog cat(http, {.cache_path = cache_file.string()});
  SUBCASE("missing cache") { CHECK(cat.LoadCache().missing); }
  SUBCASE("malformed cache") {
    WriteFileWithParents(cache_file, "{bad json");
    CHECK(cat.LoadCache().corrupted);
  }
  SUBCASE("unsupported version") {
    WriteFileWithParents(cache_file, R"({"version":999,"providers":{}})");
    CHECK(cat.LoadCache().corrupted);
  }
}

TEST_CASE("ModelCatalog merges declared, cached and inferred metadata") {
  const PresetCredentialsUnset credentials;
  ScopedEnv c6{"UNREADY_GW_KEY", std::nullopt};

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
  TempDir tmp;
  const auto cache_file =
      std::filesystem::path{tmp.Path()} / "state" / "cache.json";

  std::int64_t now_sec = 10'000;
  LoopbackHttpServer gateway(loop, [](std::string_view) -> HttpResponseScript {
    return {
        .headers = {{"Content-Type", "application/json"}, {"ETag", "\"v1\""}},
        .chunks = {R"({"data":[
             {"id":"claude-sonnet-4-5","name":"Cached Sonnet","input_modalities":["text","image"],"context_window":200000,"max_output_tokens":64000,"pricing":{"input_per_million":3.0,"output_per_million":15.0}},
             {"id":"gpt-5-plain","input_modalities":["text"],"reasoning_levels":[]}
            ]})"}};
  });
  REQUIRE(gateway.ok());
  ModelCatalog::Config cfg{};
  cfg.cache_path = cache_file.string();
  cfg.cache_ttl = std::chrono::seconds{3600};
  cfg.clock = [&]() { return now_sec; };
  cfg.providers["local_gw"] = {
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = gateway.BaseUrl() + "/v1"};
  cfg.providers["unready_gw"] = {
      .protocol = ProviderProtocol::kOpenAiChatCompletions,
      .base_url = "https://remote.example/v1",
      .api_key_env = "UNREADY_GW_KEY"};
  cfg.declared_models["local_gw"] = {
      {.id = "claude-sonnet-4-5", .context_window = 1'000'000},
      {.id = "gpt-5-no-think",
       .input_modalities = {InputModality::kText, InputModality::kImage},
       .reasoning_levels = std::vector<ThinkingLevel>{},
       .pricing = ModelPricing{0.0, 0.0, 0.0, 0.0}},
      {.id = "my-local"},
  };
  cfg.declared_models["unready_gw"] = {
      {.id = "hidden", .context_window = 64'000}};

  {
    ModelCatalog fresh(http, cfg);
    REQUIRE(Refresh(loop, fresh, {}, "local_gw").has_value());
    REQUIRE(fresh.HasProviderCache("local_gw"));
    REQUIRE(fresh.SaveCache().has_value());
  }
  now_sec += 3599;
  ModelCatalog cat(http, cfg);
  REQUIRE(cat.LoadCache().loaded);
  CHECK(cat.HasProviderCache("local_gw"));
  CHECK_FALSE(cat.IsProviderCacheStale("local_gw"));
  now_sec = 10000 + 3600;
  CHECK(cat.IsProviderCacheStale("local_gw"));

  SUBCASE("declared values override cache and heuristics fill metadata gaps") {
    const auto claude = cat.ResolveModel("local_gw", "claude-sonnet-4-5");
    REQUIRE(claude.has_value());
    CHECK(claude->context_window == 1'000'000);
    CHECK(claude->context_window_provenance == MetadataProvenance::kDeclared);
    CHECK(claude->pricing_provenance == MetadataProvenance::kCached);
    CHECK(claude->reasoning_provenance == MetadataProvenance::kHeuristic);

    const auto no_think = cat.ResolveModel("local_gw", "gpt-5-no-think");
    CHECK(no_think->reasoning_levels.empty());
    CHECK(no_think->reasoning_provenance == MetadataProvenance::kDeclared);
    CHECK(no_think->pricing->IsFree());

    const auto plain = cat.ResolveModel("local_gw", "gpt-5-plain");
    CHECK(plain->provenance == MetadataProvenance::kCached);
    CHECK(plain->reasoning_levels.empty());
    CHECK(plain->context_window == 400'000);

    const auto bare = cat.ResolveModel("local_gw", "my-local");
    CHECK(bare->context_window_provenance == MetadataProvenance::kUnknown);
    CHECK_FALSE(bare->pricing.has_value());

    CHECK(cat.ModelsForProvider("unready_gw").empty());
    CHECK(cat.ModelsForProvider("unready_gw", true).size() == 1);
    CHECK(cat.ResolveModelWithHeuristics("local_gw", "gemini-2.5-flash")
              .provenance == MetadataProvenance::kHeuristic);
    CHECK(cat.ResolveModelWithHeuristics("local_gw", "custom-1b").provenance ==
          MetadataProvenance::kUnknown);
  }

  SUBCASE("saving cache leaves only the published file") {
    REQUIRE(cat.SaveCache().has_value());
    std::size_t files = 0;
    for (const auto& _ :
         std::filesystem::directory_iterator(cache_file.parent_path())) {
      (void)_;
      ++files;
    }
    CHECK(files == 1);
  }

  SUBCASE("changing a provider endpoint invalidates its cache") {
    cfg.providers["local_gw"].base_url = "http://127.0.0.1:4300/v1";
    cat.UpdateConfig(cfg);
    CHECK_FALSE(cat.HasProviderCache("local_gw"));
    CHECK(cat.ResolveModel("local_gw", "claude-sonnet-4-5").has_value());
    CHECK_FALSE(cat.ResolveModel("local_gw", "gpt-5-plain").has_value());
  }
}

TEST_CASE("ModelCatalog refreshes provider caches independently") {
  const PresetCredentialsUnset credentials;

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
  TempDir tmp;
  const auto cache_file = std::filesystem::path{tmp.Path()} / "cache.json";

  std::vector<std::string> seen;
  std::deque<HttpResponseScript> replies{
      {.status = 200,
       .headers = {{"Content-Type", "application/json"}, {"ETag", "\"e1\""}},
       .chunks = {
           R"({"data":[{"id":"alpha","context_window":128000},{"id":"removed"}]})"}}};
  LoopbackHttpServer srv_a(loop,
                           [&](std::string_view req) -> HttpResponseScript {
                             seen.emplace_back(req);
                             REQUIRE_FALSE(replies.empty());
                             auto reply = std::move(replies.front());
                             replies.pop_front();
                             return reply;
                           });
  int hits_b = 0;
  LoopbackHttpServer srv_b(loop, [&](std::string_view) -> HttpResponseScript {
    ++hits_b;
    return {
        .status = 200,
        .headers = {{"Content-Type", "application/json"}, {"ETag", "\"b1\""}},
        .chunks = {R"({"data":[{"id":"beta","context_window":200000}]})"}};
  });
  REQUIRE(srv_a.ok());
  REQUIRE(srv_b.ok());

  std::int64_t now_sec = 20'000;
  ModelCatalog::Config cfg{};
  cfg.cache_path = cache_file.string();
  cfg.cache_ttl = std::chrono::seconds{3600};
  cfg.clock = [&]() { return now_sec; };
  cfg.providers["gw_a"] = {.protocol = ProviderProtocol::kOpenAiChatCompletions,
                           .base_url = srv_a.BaseUrl() + "/v1"};
  cfg.providers["gw_b"] = {.protocol = ProviderProtocol::kOpenAiResponses,
                           .base_url = srv_b.BaseUrl() + "/v1"};
  cfg.declared_models["gw_a"] = {{.id = "alpha", .context_window = 500'000}};

  ModelCatalog cat(http, cfg);
  // 1. Concurrent cold refresh hits both gw_a and gw_b, skips unready presets.
  auto r1 = Refresh(loop, cat);
  REQUIRE(r1.has_value());
  CHECK(seen.size() == 1);
  CHECK(hits_b == 1);
  CHECK(cat.ResolveModel("gw_a", "alpha")->context_window == 500'000);
  CHECK(cat.ResolveModel("gw_b", "beta")->context_window == 200'000);

  SUBCASE("fresh cache skips another request") {
    auto r_fresh = Refresh(loop, cat);
    CHECK(seen.size() == 1);
    CHECK(r_fresh->providers[0].outcome ==
          ProviderRefreshOutcome::kSkippedFresh);
  }

  SUBCASE("expired cache revalidates its ETag and retains models on 304") {
    now_sec += 3600;
    replies.push_back({.status = 304,
                       .status_text = "Not Modified",
                       .headers = {{"ETag", "\"e1\""}}});
    auto r304 = Refresh(loop, cat, {}, std::string_view{"gw_a"});
    CHECK(r304->providers[0].outcome == ProviderRefreshOutcome::kNotModified);
    CHECK(pike::testing::ParseRecordedRequest(seen.back())
              .Header("If-None-Match") == "\"e1\"");
    CHECK_FALSE(cat.IsProviderCacheStale("gw_a"));
    CHECK(cat.ResolveModel("gw_a", "removed").has_value());
  }

  SUBCASE("forced refresh replaces one provider and persists both caches") {
    replies.push_back(
        {.status = 200,
         .headers = {{"Content-Type", "application/json"}, {"ETag", "\"e2\""}},
         .chunks = {
             R"({"data":[{"id":"alpha","name":"Alpha v2","context_window":256000},{"id":"added","context_window":64000}]})"}});
    auto r2 =
        Refresh(loop, cat, {.force_refresh = true}, std::string_view{"gw_a"});
    CHECK(r2->providers[0].outcome == ProviderRefreshOutcome::kUpdated);
    CHECK(hits_b == 1);
    CHECK_FALSE(cat.ResolveModel("gw_a", "removed").has_value());
    CHECK(cat.ResolveModel("gw_a", "added").has_value());

    // Fresh instance reloads both gw_a and gw_b from disk cache.
    ModelCatalog reloaded(http, cfg);
    REQUIRE(reloaded.LoadCache().provider_count == 2);
    CHECK(reloaded.ResolveModel("gw_a", "added").has_value());
    CHECK(reloaded.ResolveModel("gw_b", "beta").has_value());
  }

  SUBCASE("HTTP failure retains cached models") {
    replies.push_back({.status = 500,
                       .headers = {{"Content-Type", "application/json"}},
                       .chunks = {"{}"}});
    CHECK(Refresh(loop, cat, {.force_refresh = true}, std::string_view{"gw_a"})
              ->providers[0]
              .outcome == ProviderRefreshOutcome::kFailed);
    CHECK(cat.ResolveModel("gw_a", "removed").has_value());
  }

  SUBCASE("timeout retains cached models") {
    replies.push_back({.hang = true});
    CHECK(Refresh(loop, cat,
                  {.force_refresh = true,
                   .total_timeout = std::chrono::milliseconds{100}},
                  std::string_view{"gw_a"})
              ->providers[0]
              .outcome == ProviderRefreshOutcome::kFailed);

    CHECK(cat.ResolveModel("gw_a", "removed").has_value());
  }

  SUBCASE("an unready provider skips refresh") {
    CHECK(Refresh(loop, cat, {.force_refresh = true},
                  std::string_view{"anthropic"})
              ->providers[0]
              .outcome == ProviderRefreshOutcome::kSkippedNotReady);
  }

  SUBCASE("cancelling a refresh delivers a cancellation outcome") {
    replies.push_back({.hang = true});
    std::optional<pike::Result<CatalogRefreshReport>> cancel_out;
    auto cancel_op = cat.StartRefreshProvider(
        "gw_a", [&](auto r) { cancel_out = std::move(r); },
        {.force_refresh = true, .total_timeout = std::chrono::seconds{5}});
    REQUIRE(static_cast<bool>(cancel_op.cancel));
    cancel_op.Cancel();
    REQUIRE(cancel_out.has_value());
    REQUIRE_FALSE(cancel_out->has_value());
    CHECK(cancel_out->error().code == pike::ErrorCode::kCancelled);
  }
}

TEST_CASE("ModelCatalog round-trips the snake_case cache contract") {
  TempDir tmp;
  REQUIRE_FALSE(tmp.Path().empty());
  const auto cache_path =
      std::filesystem::path{tmp.Path()} / "model-catalog-cache.json";
  constexpr std::string_view kSeed = R"({
      "version": 1,
      "providers": {
        "local_gateway": {
          "endpoint_url": "http://127.0.0.1:4000/v1/models",
          "fetched_at_unix_sec": 1700000000,
          "etag": "\"v1\"",
          "models": [
            {
              "id": "gw-pro",
              "name": "Gateway Pro",
              "kind": "chat",
              "input_modalities": ["text", "image"],
              "has_explicit_modalities": true,
              "reasoning_levels": ["low", "high", "xhigh"],
              "has_explicit_reasoning": true,
              "context_window": 200000,
              "max_output_tokens": 16384,
              "pricing": {
                "input_per_million": 3.0,
                "output_per_million": 15.0,
                "cache_read_per_million": 0.3,
                "cache_write_per_million": 3.75,
                "cache_write_1h_per_million": 6.0
              },
              "prompt_cache": {
                "short_ttl_seconds": 300,
                "long_ttl_seconds": 3600
              }
            }
          ]
        }
      }
    })";
  pike::test::WriteFile(cache_path, kSeed);

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
  pike::ai::ModelCatalog::Config cfg{};
  cfg.cache_path = cache_path.string();
  cfg.providers["local_gateway"].base_url = "http://127.0.0.1:4000/v1";
  pike::ai::ModelCatalog catalog(http, std::move(cfg));
  const auto report = catalog.LoadCache();
  REQUIRE(report.loaded);
  REQUIRE(report.provider_count == 1);
  const auto model = catalog.ResolveModel("local_gateway", "gw-pro");
  REQUIRE(model.has_value());
  CHECK(model->id == "gw-pro");
  CHECK(model->name == "Gateway Pro");
  CHECK(model->kind == pike::ai::ModelKind::kChat);
  CHECK(model->context_window == 200000);
  CHECK(model->max_output_tokens == 16384);
  CHECK(model->provenance == pike::ai::MetadataProvenance::kCached);
  CHECK(model->input_modalities ==
        std::vector<pike::ai::InputModality>{pike::ai::InputModality::kText,
                                             pike::ai::InputModality::kImage});
  CHECK(model->reasoning_levels ==
        std::vector<pike::ai::ThinkingLevel>{pike::ai::ThinkingLevel::kLow,
                                             pike::ai::ThinkingLevel::kHigh,
                                             pike::ai::ThinkingLevel::kXHigh});
  const pike::ai::ModelPricing pricing{.input_per_million = 3.0,
                                       .output_per_million = 15.0,
                                       .cache_read_per_million = 0.3,
                                       .cache_write_per_million = 3.75,
                                       .cache_write_1h_per_million = 6.0};
  CHECK(model->pricing == pricing);
  const pike::ai::PromptCacheMetadata prompt_cache{.short_ttl_seconds = 300,
                                                   .long_ttl_seconds = 3600};
  CHECK(model->prompt_cache == prompt_cache);
  std::error_code ec;
  REQUIRE(std::filesystem::remove(cache_path, ec));
  REQUIRE_FALSE(ec);
  REQUIRE(catalog.SaveCache().has_value());

  const auto saved = pike::test::ReadFile(cache_path.string());
  pike::test::CheckPersistedJson(saved, kSeed);
  pike::test::AssertJsonSnakeCase("model-catalog-cache.json", saved);
}
