#include <doctest/doctest.h>

#include "LoopbackHttpServer.hpp"
#include "pike/ai/ModelCatalog.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

class TempDir {
 public:
  explicit TempDir(std::string_view prefix) {
    static std::uint64_t counter = 0;
    std::error_code ec;
    path_ = std::filesystem::temp_directory_path(ec) /
            (std::string{prefix} + "-" + std::to_string(::getpid()) + "-" +
             std::to_string(++counter));
    std::filesystem::remove_all(path_, ec);
    std::filesystem::create_directories(path_, ec);
  }

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const noexcept {
    return path_;
  }

 private:
  std::filesystem::path path_{};
};

void WriteTextFile(const std::filesystem::path& path, std::string_view text) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  REQUIRE(ofs.good());
  ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
  REQUIRE(ofs.good());
}

class ScopedEnvVar {
 public:
  ScopedEnvVar(std::string name, std::optional<std::string> value)
      : name_(std::move(name)) {
    if (const char* prev = std::getenv(name_.c_str()); prev != nullptr) {
      had_prev_ = true;
      prev_ = prev;
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

  ~ScopedEnvVar() {
    if (had_prev_) {
      ::setenv(name_.c_str(), prev_.c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

 private:
  std::string name_{};
  bool had_prev_{false};
  std::string prev_{};
};

}  // namespace

TEST_CASE("ModelCatalog: MetadataProvenance names and parsing round-trip") {
  using pike::ai::MetadataProvenance;
  using pike::ai::MetadataProvenanceName;
  using pike::ai::ParseMetadataProvenance;

  CHECK(MetadataProvenanceName(MetadataProvenance::kUnknown) == "unknown");
  CHECK(MetadataProvenanceName(MetadataProvenance::kDeclared) == "declared");
  CHECK(MetadataProvenanceName(MetadataProvenance::kDiscovered) ==
        "discovered");
  CHECK(MetadataProvenanceName(MetadataProvenance::kCached) == "cached");
  CHECK(MetadataProvenanceName(MetadataProvenance::kHeuristic) == "heuristic");

  CHECK(ParseMetadataProvenance("unknown") == MetadataProvenance::kUnknown);
  CHECK(ParseMetadataProvenance("declared") == MetadataProvenance::kDeclared);
  CHECK(ParseMetadataProvenance("DISCOVERED") ==
        MetadataProvenance::kDiscovered);
  CHECK(ParseMetadataProvenance("cached") == MetadataProvenance::kCached);
  CHECK(ParseMetadataProvenance("heuristic") == MetadataProvenance::kHeuristic);
  CHECK(!ParseMetadataProvenance("bogus").has_value());
}

TEST_CASE("ModelCatalog: ProviderPreset table and readiness reporting") {
  ScopedEnvVar clear_anth{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnvVar clear_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnvVar clear_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnvVar clear_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnvVar clear_or{"OPENROUTER_API_KEY", std::nullopt};

  const auto presets = pike::ai::ProviderPresets();
  REQUIRE(presets.size() == 4);

  const auto* anth = pike::ai::FindProviderPreset("anthropic");
  REQUIRE(anth != nullptr);
  CHECK(anth->protocol == pike::ai::ProviderProtocol::kAnthropicMessages);
  CHECK(anth->default_base_url == "https://api.anthropic.com");
  CHECK(anth->primary_api_key_env == "ANTHROPIC_API_KEY");
  CHECK(anth->fallback_api_key_env.empty());

  const auto* oai = pike::ai::FindProviderPreset("openai");
  REQUIRE(oai != nullptr);
  CHECK(oai->protocol == pike::ai::ProviderProtocol::kOpenAiResponses);
  CHECK(oai->default_base_url == "https://api.openai.com");
  CHECK(oai->primary_api_key_env == "OPENAI_API_KEY");

  const auto* gem = pike::ai::FindProviderPreset("gemini");
  REQUIRE(gem != nullptr);
  CHECK(gem->protocol == pike::ai::ProviderProtocol::kGeminiGenerateContent);
  CHECK(gem->default_base_url == "https://generativelanguage.googleapis.com");
  CHECK(gem->primary_api_key_env == "GEMINI_API_KEY");
  CHECK(gem->fallback_api_key_env == "GOOGLE_API_KEY");

  const auto* openrouter = pike::ai::FindProviderPreset("openrouter");
  REQUIRE(openrouter != nullptr);
  CHECK(openrouter->protocol ==
        pike::ai::ProviderProtocol::kOpenAiChatCompletions);
  CHECK(openrouter->default_base_url == "https://openrouter.ai/api/v1");
  CHECK(openrouter->primary_api_key_env == "OPENROUTER_API_KEY");

  CHECK(pike::ai::FindProviderPreset("unknown") == nullptr);

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);

  SUBCASE("zero credentials yields empty ReadyModels and 4 inactive presets") {
    pike::ai::ModelCatalog catalog(http);
    CHECK(catalog.ReadyModels().empty());

    const auto statuses = catalog.ProviderStatuses();
    REQUIRE(statuses.size() == 4);
    for (const auto& st : statuses) {
      CHECK(st.is_preset);
      CHECK(!st.configured);
      CHECK(!st.ready);
      CHECK(st.auth_source == pike::ai::ProviderAuthSource::kMissing);
      CHECK(!st.missing_reason.empty());
      CHECK(st.model_count == 0);
      CHECK(!st.endpoint_url.empty());
    }
  }

  SUBCASE("ready routes via env, stored key, loopback, and unready custom") {
    ScopedEnvVar set_oai{"OPENAI_API_KEY", std::string{"sk-env-openai"}};
    ScopedEnvVar unset_remote{"REMOTE_GW_KEY", std::nullopt};

    pike::ai::ModelCatalog::Config cfg{};
    cfg.stored_api_keys["anthropic"] = "sk-stored-anthropic";
    cfg.providers["local_gw"] = pike::ai::ProviderRouteConfig{
        .protocol = pike::ai::ProviderProtocol::kAnthropicMessages,
        .base_url = "http://127.0.0.1:4000",
    };
    cfg.providers["remote_unready"] = pike::ai::ProviderRouteConfig{
        .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
        .base_url = "https://gw.example.com/v1",
        .api_key_env = "REMOTE_GW_KEY",
    };

    pike::ai::ModelCatalog catalog(http, std::move(cfg));

    const auto st_anth = catalog.FindProviderStatus("anthropic");
    REQUIRE(st_anth.has_value());
    CHECK(st_anth->is_preset);
    CHECK(st_anth->ready);
    CHECK(st_anth->auth_source == pike::ai::ProviderAuthSource::kStored);
    CHECK(st_anth->missing_reason.empty());
    CHECK(st_anth->endpoint_url == "https://api.anthropic.com/v1/models");

    const auto st_oai = catalog.FindProviderStatus("openai");
    REQUIRE(st_oai.has_value());
    CHECK(st_oai->is_preset);
    CHECK(st_oai->ready);
    CHECK(st_oai->auth_source == pike::ai::ProviderAuthSource::kEnv);
    CHECK(st_oai->endpoint_url == "https://api.openai.com/v1/models");

    const auto st_gem = catalog.FindProviderStatus("gemini");
    REQUIRE(st_gem.has_value());
    CHECK(st_gem->is_preset);
    CHECK(!st_gem->ready);
    CHECK(st_gem->auth_source == pike::ai::ProviderAuthSource::kMissing);
    CHECK(st_gem->missing_reason.find("GEMINI_API_KEY") != std::string::npos);

    const auto st_local = catalog.FindProviderStatus("local_gw");
    REQUIRE(st_local.has_value());
    CHECK(!st_local->is_preset);
    CHECK(st_local->configured);
    CHECK(st_local->ready);
    CHECK(st_local->auth_source == pike::ai::ProviderAuthSource::kLoopback);
    CHECK(st_local->endpoint_url == "http://127.0.0.1:4000/v1/models");

    const auto st_remote = catalog.FindProviderStatus("remote_unready");
    REQUIRE(st_remote.has_value());
    CHECK(!st_remote->is_preset);
    CHECK(st_remote->configured);
    CHECK(!st_remote->ready);
    CHECK(st_remote->auth_source == pike::ai::ProviderAuthSource::kMissing);
    CHECK(st_remote->missing_reason.find("REMOTE_GW_KEY") != std::string::npos);
  }
}

TEST_CASE("ModelCatalog: family heuristics and four-tier declared precedence") {
  using pike::ai::DeclaredModelEntry;
  using pike::ai::InputModality;
  using pike::ai::MetadataProvenance;
  using pike::ai::ModelPricing;
  using pike::ai::ThinkingLevel;

  SUBCASE(
      "InferFamilyHeuristics covers known families and leaves unknown empty") {
    const auto claude = pike::ai::InferFamilyHeuristics("claude-sonnet-4-5");
    CHECK(claude.context_window == 200'000);
    CHECK(claude.max_output_tokens == 64'000);
    REQUIRE(claude.reasoning_levels.has_value());
    CHECK(claude.reasoning_levels->back() == ThinkingLevel::kMax);

    const auto agg_claude =
        pike::ai::InferFamilyHeuristics("anthropic/claude-opus-4-6");
    CHECK(agg_claude.context_window == 200'000);
    REQUIRE(agg_claude.reasoning_levels.has_value());
    CHECK(agg_claude.reasoning_levels->back() == ThinkingLevel::kMax);

    const auto gpt5 = pike::ai::InferFamilyHeuristics("gpt-5.2-codex");
    CHECK(gpt5.context_window == 400'000);
    CHECK(gpt5.max_output_tokens == 128'000);
    REQUIRE(gpt5.reasoning_levels.has_value());
    CHECK(gpt5.reasoning_levels->back() == ThinkingLevel::kHigh);

    const auto o3 = pike::ai::InferFamilyHeuristics("o3-mini");
    CHECK(o3.context_window == 200'000);
    REQUIRE(o3.reasoning_levels.has_value());
    CHECK(o3.reasoning_levels->back() == ThinkingLevel::kHigh);

    const auto gem = pike::ai::InferFamilyHeuristics("google/gemini-2.5-pro");
    CHECK(gem.context_window == 1'048'576);
    CHECK(gem.max_output_tokens == 65'536);
    REQUIRE(gem.reasoning_levels.has_value());
    CHECK(gem.reasoning_levels->back() == ThinkingLevel::kMax);

    const auto unknown = pike::ai::InferFamilyHeuristics("custom-local-7b");
    CHECK(unknown.Empty());
    CHECK(unknown.context_window == 0);
    CHECK(unknown.max_output_tokens == 0);
    CHECK(!unknown.reasoning_levels.has_value());

    // Prefix guard: o100-custom must not match o1 family.
    CHECK(pike::ai::InferFamilyHeuristics("o100-custom").Empty());
  }

  SUBCASE(
      "declared entries, heuristic gap-fill, free vs unknown pricing, and "
      "visibility") {
    ScopedEnvVar clear_anth{"ANTHROPIC_API_KEY", std::nullopt};
    ScopedEnvVar clear_oai{"OPENAI_API_KEY", std::nullopt};
    ScopedEnvVar clear_gem{"GEMINI_API_KEY", std::nullopt};
    ScopedEnvVar clear_goog{"GOOGLE_API_KEY", std::nullopt};
    ScopedEnvVar clear_or{"OPENROUTER_API_KEY", std::nullopt};
    ScopedEnvVar clear_unready{"UNREADY_GW_KEY", std::nullopt};

    pike::EventLoop loop;
    pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);

    pike::ai::ModelCatalog::Config cfg{};
    cfg.providers["local_gw"] = pike::ai::ProviderRouteConfig{
        .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
        .base_url = "http://127.0.0.1:4100/v1",
    };
    cfg.providers["unready_gw"] = pike::ai::ProviderRouteConfig{
        .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
        .base_url = "https://remote.example.com/v1",
        .api_key_env = "UNREADY_GW_KEY",
    };

    // 1. Declared known-family model with partial overrides (omits pricing &
    // reasoning -> reasoning falls back to heuristic, pricing stays unknown).
    cfg.declared_models["local_gw"].push_back(DeclaredModelEntry{
        .id = "claude-sonnet-4-5",
        .name = "Custom Claude",
        .context_window = 1'000'000,
    });
    // 2. Declared custom model with explicit free pricing and explicit empty
    // reasoning (must NOT be overridden by heuristics).
    cfg.declared_models["local_gw"].push_back(DeclaredModelEntry{
        .id = "gpt-5-no-think",
        .input_modalities = {InputModality::kText, InputModality::kImage},
        .reasoning_levels = std::vector<ThinkingLevel>{},
        .pricing = ModelPricing{0.0, 0.0, 0.0, 0.0},
    });
    // 3. Declared unknown-family model with no limits and no pricing.
    cfg.declared_models["local_gw"].push_back(DeclaredModelEntry{
        .id = "my-local-model",
    });
    // 4. Declared model on an unready provider must stay hidden from
    // ReadyModels.
    cfg.declared_models["unready_gw"].push_back(DeclaredModelEntry{
        .id = "hidden-model",
        .context_window = 64'000,
    });

    pike::ai::ModelCatalog catalog(http, std::move(cfg));

    const auto ready = catalog.ReadyModels();
    REQUIRE(ready.size() == 3);

    const auto claude = catalog.ResolveModel("local_gw", "claude-sonnet-4-5");
    REQUIRE(claude.has_value());
    CHECK(claude->name == "Custom Claude");
    CHECK(claude->provenance == MetadataProvenance::kDeclared);
    CHECK(claude->context_window == 1'000'000);
    CHECK(claude->context_window_provenance == MetadataProvenance::kDeclared);
    CHECK(claude->max_output_tokens == 64'000);  // heuristic gap-fill
    CHECK(claude->reasoning_provenance == MetadataProvenance::kHeuristic);
    CHECK(claude->MaxThinkingLevel() == ThinkingLevel::kMax);
    CHECK(!claude->pricing.has_value());
    CHECK(claude->pricing_provenance == MetadataProvenance::kUnknown);

    const auto free_m = catalog.ResolveModel("local_gw", "gpt-5-no-think");
    REQUIRE(free_m.has_value());
    CHECK(free_m->provenance == MetadataProvenance::kDeclared);
    CHECK(free_m->SupportsImageInput());
    CHECK(free_m->reasoning_levels.empty());
    CHECK(free_m->reasoning_provenance == MetadataProvenance::kDeclared);
    CHECK(free_m->context_window == 400'000);  // heuristic gap-fill
    CHECK(free_m->context_window_provenance == MetadataProvenance::kHeuristic);
    REQUIRE(free_m->pricing.has_value());
    CHECK(free_m->pricing->IsFree());
    CHECK(free_m->pricing_provenance == MetadataProvenance::kDeclared);

    const auto bare = catalog.ResolveModel("local_gw", "my-local-model");
    REQUIRE(bare.has_value());
    CHECK(bare->provenance == MetadataProvenance::kDeclared);
    CHECK(bare->context_window == 0);
    CHECK(bare->context_window_provenance == MetadataProvenance::kUnknown);
    CHECK(bare->reasoning_levels.empty());
    CHECK(bare->reasoning_provenance == MetadataProvenance::kUnknown);
    CHECK(!bare->pricing.has_value());
    CHECK(bare->pricing_provenance == MetadataProvenance::kUnknown);

    // Unready provider model excluded from ReadyModels & default
    // ModelsForProvider.
    CHECK(catalog.ModelsForProvider("unready_gw").empty());
    CHECK(catalog.ModelsForProvider("unready_gw", /*include_unready=*/true)
              .size() == 1);

    const auto st_local = catalog.FindProviderStatus("local_gw");
    REQUIRE(st_local.has_value());
    CHECK(st_local->model_count == 3);

    // Passthrough ResolveModelWithHeuristics: known family vs unknown family.
    const auto synth_known =
        catalog.ResolveModelWithHeuristics("local_gw", "gemini-2.5-flash");
    CHECK(synth_known.provenance == MetadataProvenance::kHeuristic);
    CHECK(synth_known.context_window == 1'048'576);
    CHECK(synth_known.context_window_provenance ==
          MetadataProvenance::kHeuristic);
    CHECK(synth_known.reasoning_provenance == MetadataProvenance::kHeuristic);
    CHECK(!synth_known.pricing.has_value());
    CHECK(synth_known.pricing_provenance == MetadataProvenance::kUnknown);

    const auto synth_unknown =
        catalog.ResolveModelWithHeuristics("local_gw", "totally-custom-1b");
    CHECK(synth_unknown.provenance == MetadataProvenance::kUnknown);
    CHECK(synth_unknown.context_window == 0);
    CHECK(synth_unknown.context_window_provenance ==
          MetadataProvenance::kUnknown);
    CHECK(synth_unknown.reasoning_levels.empty());
    CHECK(synth_unknown.reasoning_provenance == MetadataProvenance::kUnknown);
    CHECK(!synth_unknown.pricing.has_value());
    CHECK(synth_unknown.pricing_provenance == MetadataProvenance::kUnknown);
  }
}

TEST_CASE("ModelCatalog: disk cache load, TTL staleness, and tolerance") {
  using pike::ai::DeclaredModelEntry;
  using pike::ai::MetadataProvenance;
  using pike::ai::ThinkingLevel;

  ScopedEnvVar clear_anth{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnvVar clear_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnvVar clear_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnvVar clear_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnvVar clear_or{"OPENROUTER_API_KEY", std::nullopt};

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
  TempDir tmp{"pike-model-catalog-cache"};
  const auto cache_file = tmp.path() / "state" / "model-catalog-cache.json";

  SUBCASE("missing and corrupted cache files degrade gracefully") {
    pike::ai::ModelCatalog::Config cfg{};
    cfg.cache_path = cache_file.string();
    cfg.providers["local_gw"] = pike::ai::ProviderRouteConfig{
        .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
        .base_url = "http://127.0.0.1:4200/v1",
    };

    pike::ai::ModelCatalog catalog(http, cfg);
    const auto missing_report = catalog.LoadCache();
    CHECK(!missing_report.loaded);
    CHECK(missing_report.missing);
    CHECK(!missing_report.corrupted);
    CHECK(!catalog.HasProviderCache("local_gw"));
    CHECK(catalog.IsProviderCacheStale("local_gw"));

    WriteTextFile(cache_file, "{not valid json!!!");
    const auto corrupt_report = catalog.LoadCache();
    CHECK(!corrupt_report.loaded);
    CHECK(!corrupt_report.missing);
    CHECK(corrupt_report.corrupted);
    CHECK(!corrupt_report.warning.empty());
    CHECK(!catalog.HasProviderCache("local_gw"));
    CHECK(catalog.ReadyModels().empty());

    WriteTextFile(cache_file, R"({"version": 999, "providers": {}})");
    const auto bad_ver_report = catalog.LoadCache();
    CHECK(!bad_ver_report.loaded);
    CHECK(bad_ver_report.corrupted);
    CHECK(!bad_ver_report.warning.empty());
  }

  SUBCASE(
      "valid cache loads cached provenance, respects TTL and declared merge") {
    WriteTextFile(cache_file,
                  R"({
  "version": 1,
  "providers": {
    "local_gw": {
      "endpoint_url": "http://127.0.0.1:4200/v1/models",
      "fetched_at_unix_sec": 10000,
      "etag": "\"v1\"",
      "models": [
        {
          "id": "claude-sonnet-4-5",
          "name": "Cached Sonnet",
          "kind": "chat",
          "input_modalities": ["text", "image"],
          "has_explicit_modalities": true,
          "reasoning_levels": [],
          "has_explicit_reasoning": false,
          "context_window": 200000,
          "max_output_tokens": 64000,
          "pricing": {
            "input_per_million": 3.0,
            "output_per_million": 15.0,
            "cache_read_per_million": 0.3,
            "cache_write_per_million": 3.75
          }
        },
        {
          "id": "gpt-5-plain",
          "name": "GPT-5 Plain",
          "kind": "chat",
          "input_modalities": ["text"],
          "has_explicit_modalities": true,
          "reasoning_levels": [],
          "has_explicit_reasoning": true,
          "context_window": 0,
          "max_output_tokens": 0
        }
      ]
    }
  }
})");

    std::int64_t now_sec = 10000 + 3599;
    pike::ai::ModelCatalog::Config cfg{};
    cfg.cache_path = cache_file.string();
    cfg.cache_ttl = std::chrono::seconds{3600};
    cfg.clock = [&now_sec]() { return now_sec; };
    cfg.providers["local_gw"] = pike::ai::ProviderRouteConfig{
        .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
        .base_url = "http://127.0.0.1:4200/v1",
    };
    // Operator overrides only context_window on claude-sonnet-4-5 -> cached
    // pricing & modalities must be preserved!
    cfg.declared_models["local_gw"].push_back(DeclaredModelEntry{
        .id = "claude-sonnet-4-5",
        .context_window = 1'000'000,
    });

    pike::ai::ModelCatalog catalog(http, cfg);
    const auto loaded = catalog.LoadCache();
    CHECK(loaded.loaded);
    CHECK(!loaded.corrupted);
    CHECK(loaded.provider_count == 1);

    CHECK(catalog.HasProviderCache("local_gw"));
    CHECK(!catalog.IsProviderCacheStale("local_gw"));

    // Advance clock to exact TTL boundary -> becomes stale.
    now_sec = 10000 + 3600;
    CHECK(catalog.IsProviderCacheStale("local_gw"));

    const auto claude = catalog.ResolveModel("local_gw", "claude-sonnet-4-5");
    REQUIRE(claude.has_value());
    CHECK(claude->provenance == MetadataProvenance::kDeclared);
    CHECK(claude->name == "Cached Sonnet");
    CHECK(claude->SupportsImageInput());
    CHECK(claude->context_window == 1'000'000);
    CHECK(claude->context_window_provenance == MetadataProvenance::kDeclared);
    CHECK(claude->reasoning_provenance == MetadataProvenance::kHeuristic);
    CHECK(claude->MaxThinkingLevel() == ThinkingLevel::kMax);
    REQUIRE(claude->pricing.has_value());
    CHECK(claude->pricing->input_per_million == doctest::Approx(3.0));
    CHECK(claude->pricing_provenance == MetadataProvenance::kCached);

    // Explicit empty reasoning from cache stays empty (kCached), not heuristic.
    const auto plain = catalog.ResolveModel("local_gw", "gpt-5-plain");
    REQUIRE(plain.has_value());
    CHECK(plain->provenance == MetadataProvenance::kCached);
    CHECK(plain->reasoning_levels.empty());
    CHECK(plain->reasoning_provenance == MetadataProvenance::kCached);
    CHECK(plain->context_window == 400'000);
    CHECK(plain->context_window_provenance == MetadataProvenance::kHeuristic);
    CHECK(!plain->pricing.has_value());
    CHECK(plain->pricing_provenance == MetadataProvenance::kUnknown);

    // SaveCache writes atomically and leaves no temp files behind.
    REQUIRE(catalog.SaveCache().has_value());
    std::size_t file_count = 0;
    std::error_code ec;
    for (const auto& entry :
         std::filesystem::directory_iterator(cache_file.parent_path(), ec)) {
      (void)entry;
      ++file_count;
    }
    CHECK(file_count == 1);

    // Changing endpoint_url invalidates the old cache entry for local_gw.
    cfg.providers["local_gw"].base_url = "http://127.0.0.1:4300/v1";
    catalog.UpdateConfig(cfg);
    CHECK(!catalog.HasProviderCache("local_gw"));
    CHECK(catalog.IsProviderCacheStale("local_gw"));
    // Declared model remains available; cached-only model disappears.
    CHECK(catalog.ResolveModel("local_gw", "claude-sonnet-4-5").has_value());
    CHECK(!catalog.ResolveModel("local_gw", "gpt-5-plain").has_value());
  }
}

TEST_CASE(
    "ModelCatalog: conditional HTTP refresh, ETag 304, replacement, and "
    "timeout") {
  using pike::ai::CatalogRefreshOptions;
  using pike::ai::CatalogRefreshReport;
  using pike::ai::DeclaredModelEntry;
  using pike::ai::MetadataProvenance;
  using pike::ai::ProviderRefreshOutcome;
  using pike::ai::ThinkingLevel;
  using pike::testing::HttpResponseScript;
  using pike::testing::LoopbackHttpServer;

  ScopedEnvVar clear_anth{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnvVar clear_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnvVar clear_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnvVar clear_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnvVar clear_or{"OPENROUTER_API_KEY", std::nullopt};

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
  TempDir tmp{"pike-model-catalog-http"};
  const auto cache_file = tmp.path() / "model-catalog-cache.json";

  std::vector<std::string> seen_requests;
  int mode =
      0;  // 0: v1 200 OK, 1: 304, 2: v2 200 OK (replace), 3: 500, 4: hang

  LoopbackHttpServer server(
      loop, [&](std::string_view req) -> HttpResponseScript {
        seen_requests.emplace_back(req);
        if (mode == 0) {
          return HttpResponseScript{
              .status = 200,
              .status_text = "OK",
              .headers = {{"Content-Type", "application/json"},
                          {"ETag", "\"etag-v1\""}},
              .chunks = {R"({
                "data": [
                  {
                    "id": "model-alpha",
                    "name": "Model Alpha",
                    "context_window": 128000,
                    "max_output_tokens": 16384,
                    "modalities": {"input": ["text", "image"]},
                    "reasoning_levels": ["low", "high", "xhigh"],
                    "pricing": {"input_per_million": 0, "output_per_million": 0}
                  },
                  {
                    "id": "claude-sonnet-4-5"
                  },
                  {
                    "id": "model-removed-later",
                    "context_window": 32000
                  }
                ]
              })"},
          };
        }
        if (mode == 1) {
          return HttpResponseScript{
              .status = 304,
              .status_text = "Not Modified",
              .headers = {{"ETag", "\"etag-v1\""}},
          };
        }
        if (mode == 2) {
          return HttpResponseScript{
              .status = 200,
              .status_text = "OK",
              .headers = {{"Content-Type", "application/json"},
                          {"ETag", "\"etag-v2\""}},
              .chunks = {R"({
                "data": [
                  {
                    "id": "model-alpha",
                    "name": "Model Alpha v2",
                    "context_window": 256000
                  },
                  {
                    "id": "model-new",
                    "context_window": 64000,
                    "pricing": {"input_per_million": 2.5, "output_per_million": 10.0}
                  }
                ]
              })"},
          };
        }
        if (mode == 3) {
          return HttpResponseScript{
              .status = 500,
              .status_text = "Internal Server Error",
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({"error":"upstream down"})"},
          };
        }
        return HttpResponseScript{.hang = true};
      });
  REQUIRE(server.ok());

  std::int64_t now_sec = 20'000;
  auto make_cfg = [&]() {
    pike::ai::ModelCatalog::Config cfg{};
    cfg.cache_path = cache_file.string();
    cfg.cache_ttl = std::chrono::seconds{3600};
    cfg.clock = [&now_sec]() { return now_sec; };
    cfg.providers["gw"] = pike::ai::ProviderRouteConfig{
        .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
        .base_url = server.BaseUrl() + "/v1",
    };
    cfg.declared_models["gw"].push_back(DeclaredModelEntry{
        .id = "model-alpha",
        .context_window = 500'000,
    });
    return cfg;
  };

  auto run_refresh =
      [&](pike::ai::ModelCatalog& cat, CatalogRefreshOptions opts = {},
          std::optional<std::string_view> single =
              std::nullopt) -> pike::Result<CatalogRefreshReport> {
    std::optional<pike::Result<CatalogRefreshReport>> out;
    pike::AsyncOp op = single.has_value()
                           ? cat.StartRefreshProvider(
                                 *single,
                                 [&out](pike::Result<CatalogRefreshReport> r) {
                                   out = std::move(r);
                                 },
                                 opts)
                           : cat.StartRefreshAll(
                                 [&out](pike::Result<CatalogRefreshReport> r) {
                                   out = std::move(r);
                                 },
                                 opts);
    if (op.op != 0) {
      REQUIRE(
          loop.RunUntil(op.op, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
    }
    REQUIRE(out.has_value());
    return std::move(*out);
  };

  // 1. Cold 200 OK discovery persists cache and sets discovered provenance.
  {
    pike::ai::ModelCatalog catalog(http, make_cfg());
    const auto rep = run_refresh(catalog);
    REQUIRE(rep.has_value());
    CHECK(rep->cache_save_error.empty());
    REQUIRE(seen_requests.size() == 1);
    CHECK(seen_requests.back().find("If-None-Match") == std::string::npos);
    CHECK(seen_requests.back().find("if-none-match") == std::string::npos);

    REQUIRE(rep->providers.size() == 1);
    CHECK(rep->providers[0].provider == "gw");
    CHECK(rep->providers[0].outcome == ProviderRefreshOutcome::kUpdated);
    CHECK(rep->providers[0].http_status == 200);
    CHECK(rep->providers[0].model_count == 3);

    const auto alpha = catalog.ResolveModel("gw", "model-alpha");
    REQUIRE(alpha.has_value());
    CHECK(alpha->provenance == MetadataProvenance::kDeclared);
    CHECK(alpha->context_window == 500'000);
    CHECK(alpha->context_window_provenance == MetadataProvenance::kDeclared);
    CHECK(alpha->SupportsImageInput());
    CHECK(alpha->reasoning_provenance == MetadataProvenance::kDiscovered);
    CHECK(alpha->MaxThinkingLevel() == ThinkingLevel::kXHigh);
    REQUIRE(alpha->pricing.has_value());
    CHECK(alpha->pricing->IsFree());
    CHECK(alpha->pricing_provenance == MetadataProvenance::kDiscovered);

    const auto claude = catalog.ResolveModel("gw", "claude-sonnet-4-5");
    REQUIRE(claude.has_value());
    CHECK(claude->provenance == MetadataProvenance::kDiscovered);
    CHECK(claude->context_window == 200'000);
    CHECK(claude->context_window_provenance == MetadataProvenance::kHeuristic);
    CHECK(claude->reasoning_provenance == MetadataProvenance::kHeuristic);
    CHECK(!claude->pricing.has_value());
    CHECK(claude->pricing_provenance == MetadataProvenance::kUnknown);

    CHECK(catalog.ResolveModel("gw", "model-removed-later").has_value());

    // 2. Second refresh within TTL skips HTTP completely.
    const auto skipped = run_refresh(catalog);
    REQUIRE(skipped.has_value());
    CHECK(seen_requests.size() == 1);
    REQUIRE(skipped->providers.size() == 1);
    CHECK(skipped->providers[0].outcome ==
          ProviderRefreshOutcome::kSkippedFresh);
  }

  // 3. Cold reload into new instance -> TTL expires -> sends If-None-Match ->
  // 304 Not Modified preserves cached models and refreshes timestamp.
  {
    now_sec = 20'000 + 3600;
    mode = 1;
    pike::ai::ModelCatalog catalog(http, make_cfg());
    REQUIRE(catalog.LoadCache().loaded);
    CHECK(catalog.HasProviderCache("gw"));
    CHECK(catalog.IsProviderCacheStale("gw"));

    const auto before = catalog.ResolveModel("gw", "claude-sonnet-4-5");
    REQUIRE(before.has_value());
    CHECK(before->provenance == MetadataProvenance::kCached);

    const auto rep = run_refresh(catalog);
    REQUIRE(rep.has_value());
    REQUIRE(seen_requests.size() == 2);
    const std::string& req_304 = seen_requests.back();
    CHECK((req_304.find("if-none-match: \"etag-v1\"") != std::string::npos ||
           req_304.find("If-None-Match: \"etag-v1\"") != std::string::npos));
    REQUIRE(rep->providers.size() == 1);
    CHECK(rep->providers[0].outcome == ProviderRefreshOutcome::kNotModified);
    CHECK(rep->providers[0].http_status == 304);

    // Cache timestamp refreshed -> no longer stale, models preserved!
    CHECK(!catalog.IsProviderCacheStale("gw"));
    const auto st = catalog.FindProviderStatus("gw");
    REQUIRE(st.has_value());
    CHECK(st->cache_fetched_at_unix_sec == now_sec);
    CHECK(catalog.ResolveModel("gw", "model-removed-later").has_value());

    // 4. force_refresh bypasses TTL and 200 OK replaces provider entries
    // (models removed upstream disappear cleanly!).
    now_sec += 10;
    mode = 2;
    const auto rep2 =
        run_refresh(catalog, CatalogRefreshOptions{.force_refresh = true});
    REQUIRE(rep2.has_value());
    REQUIRE(seen_requests.size() == 3);
    REQUIRE(rep2->providers.size() == 1);
    CHECK(rep2->providers[0].outcome == ProviderRefreshOutcome::kUpdated);
    CHECK(rep2->providers[0].http_status == 200);

    CHECK(!catalog.ResolveModel("gw", "model-removed-later").has_value());
    CHECK(!catalog.ResolveModel("gw", "claude-sonnet-4-5").has_value());
    const auto added = catalog.ResolveModel("gw", "model-new");
    REQUIRE(added.has_value());
    CHECK(added->provenance == MetadataProvenance::kDiscovered);
    CHECK(added->context_window == 64'000);
    CHECK(added->context_window_provenance == MetadataProvenance::kDiscovered);
    REQUIRE(added->pricing.has_value());
    CHECK(added->pricing->input_per_million == doctest::Approx(2.5));
    CHECK(added->pricing_provenance == MetadataProvenance::kDiscovered);

    // Declared override on model-alpha still overrides discovered 256K -> 500K.
    const auto alpha_v2 = catalog.ResolveModel("gw", "model-alpha");
    REQUIRE(alpha_v2.has_value());
    CHECK(alpha_v2->name == "Model Alpha v2");
    CHECK(alpha_v2->context_window == 500'000);
    CHECK(alpha_v2->context_window_provenance == MetadataProvenance::kDeclared);

    // 5. HTTP 500 preserves previously cached models.
    mode = 3;
    const auto rep_err =
        run_refresh(catalog, CatalogRefreshOptions{.force_refresh = true});
    REQUIRE(rep_err.has_value());
    REQUIRE(rep_err->providers.size() == 1);
    CHECK(rep_err->providers[0].outcome == ProviderRefreshOutcome::kFailed);
    CHECK(rep_err->providers[0].http_status == 500);
    CHECK(catalog.ResolveModel("gw", "model-new").has_value());

    // 6. Targeted StartRefreshProvider with short timeout degrades gracefully
    // on a hanging server without losing cached models.
    mode = 4;
    const auto rep_timeout =
        run_refresh(catalog,
                    CatalogRefreshOptions{
                        .force_refresh = true,
                        .total_timeout = std::chrono::milliseconds{150},
                    },
                    std::string_view{"gw"});
    REQUIRE(rep_timeout.has_value());
    REQUIRE(rep_timeout->providers.size() == 1);
    CHECK(rep_timeout->providers[0].outcome == ProviderRefreshOutcome::kFailed);
    CHECK(catalog.ResolveModel("gw", "model-new").has_value());

    // 7. StartRefreshProvider on unready preset skips without HTTP I/O.
    const std::size_t reqs_before = seen_requests.size();
    const auto rep_unready =
        run_refresh(catalog, CatalogRefreshOptions{.force_refresh = true},
                    std::string_view{"anthropic"});
    REQUIRE(rep_unready.has_value());
    CHECK(seen_requests.size() == reqs_before);
    REQUIRE(rep_unready->providers.size() == 1);
    CHECK(rep_unready->providers[0].outcome ==
          ProviderRefreshOutcome::kSkippedNotReady);

    // 8. Explicit cancellation of an in-flight hanging refresh delivers
    // kCancelled cleanly.
    mode = 4;
    std::optional<pike::Result<CatalogRefreshReport>> cancel_out;
    pike::AsyncOp cancel_op = catalog.StartRefreshProvider(
        "gw",
        [&cancel_out](pike::Result<CatalogRefreshReport> r) {
          cancel_out = std::move(r);
        },
        CatalogRefreshOptions{
            .force_refresh = true,
            .total_timeout = std::chrono::milliseconds{5'000},
        });
    REQUIRE(cancel_op.op != 0);
    REQUIRE(cancel_op.cancel != nullptr);
    cancel_op.cancel();
    REQUIRE(cancel_out.has_value());
    CHECK(!cancel_out->has_value());
    CHECK(cancel_out->error().code == pike::ErrorCode::kCancelled);
  }
}

TEST_CASE(
    "ModelCatalog: concurrent multi-provider refresh and cache isolation") {
  using pike::ai::CatalogRefreshOptions;
  using pike::ai::CatalogRefreshReport;
  using pike::ai::ProviderRefreshOutcome;
  using pike::testing::HttpResponseScript;
  using pike::testing::LoopbackHttpServer;

  ScopedEnvVar clear_anth{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnvVar clear_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnvVar clear_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnvVar clear_goog{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnvVar clear_or{"OPENROUTER_API_KEY", std::nullopt};

  pike::EventLoop loop;
  pike::HttpClient http = pike::HttpClient::CreateUntraced(loop);
  TempDir tmp{"pike-model-catalog-multi"};
  const auto cache_file = tmp.path() / "model-catalog-cache.json";

  int hits_a = 0;
  int hits_b = 0;

  LoopbackHttpServer server_a(
      loop, [&](std::string_view) -> HttpResponseScript {
        ++hits_a;
        return HttpResponseScript{
            .status = 200,
            .status_text = "OK",
            .headers = {{"Content-Type", "application/json"},
                        {"ETag", "\"a-v1\""}},
            .chunks =
                {R"({"data":[{"id":"alpha-1","context_window":100000}]})"},
        };
      });
  LoopbackHttpServer server_b(
      loop, [&](std::string_view) -> HttpResponseScript {
        ++hits_b;
        return HttpResponseScript{
            .status = 200,
            .status_text = "OK",
            .headers = {{"Content-Type", "application/json"},
                        {"ETag", "\"b-v1\""}},
            .chunks = {R"({"data":[{"id":"beta-1","context_window":200000}]})"},
        };
      });
  REQUIRE(server_a.ok());
  REQUIRE(server_b.ok());

  std::int64_t now_sec = 50'000;
  pike::ai::ModelCatalog::Config cfg{};
  cfg.cache_path = cache_file.string();
  cfg.cache_ttl = std::chrono::seconds{3600};
  cfg.clock = [&now_sec]() { return now_sec; };
  cfg.providers["gw_a"] = pike::ai::ProviderRouteConfig{
      .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server_a.BaseUrl() + "/v1",
  };
  cfg.providers["gw_b"] = pike::ai::ProviderRouteConfig{
      .protocol = pike::ai::ProviderProtocol::kOpenAiResponses,
      .base_url = server_b.BaseUrl() + "/v1",
  };

  pike::ai::ModelCatalog catalog(http, cfg);

  // Concurrent refresh hits both ready providers (and zero inactive presets).
  std::optional<pike::Result<CatalogRefreshReport>> rep_all;
  auto op1 =
      catalog.StartRefreshAll([&rep_all](pike::Result<CatalogRefreshReport> r) {
        rep_all = std::move(r);
      });
  REQUIRE(op1.op != 0);
  REQUIRE(
      loop.RunUntil(op1.op, pike::EventLoop::Now() + std::chrono::seconds{5})
          .has_value());
  REQUIRE(rep_all.has_value());
  REQUIRE(rep_all->has_value());
  CHECK(hits_a == 1);
  CHECK(hits_b == 1);
  CHECK(rep_all->value().models.size() == 2);

  // Targeted refresh of gw_a only hits server_a while preserving gw_b cache on
  // disk.
  now_sec += 4000;
  std::optional<pike::Result<CatalogRefreshReport>> rep_a;
  auto op2 = catalog.StartRefreshProvider(
      "gw_a",
      [&rep_a](pike::Result<CatalogRefreshReport> r) { rep_a = std::move(r); },
      CatalogRefreshOptions{.force_refresh = true});
  REQUIRE(op2.op != 0);
  REQUIRE(
      loop.RunUntil(op2.op, pike::EventLoop::Now() + std::chrono::seconds{5})
          .has_value());
  REQUIRE(rep_a.has_value());
  REQUIRE(rep_a->has_value());
  CHECK(hits_a == 2);
  CHECK(hits_b == 1);

  // Reloading cache into a fresh instance still has both gw_a and gw_b.
  pike::ai::ModelCatalog reloaded(http, cfg);
  const auto load_rep = reloaded.LoadCache();
  CHECK(load_rep.loaded);
  CHECK(load_rep.provider_count == 2);
  CHECK(reloaded.ResolveModel("gw_a", "alpha-1").has_value());
  CHECK(reloaded.ResolveModel("gw_b", "beta-1").has_value());
  CHECK(!reloaded.IsProviderCacheStale("gw_a"));
  CHECK(reloaded.IsProviderCacheStale("gw_b"));
}
