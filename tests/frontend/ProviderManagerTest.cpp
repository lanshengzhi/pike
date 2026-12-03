#include "LoopbackHttpServer.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/frontend/ProviderManager.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/EventLoop.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::ai::ProviderAuthSource;
using pike::ai::ProviderProtocol;
using pike::frontend::AddProviderRequest;
using pike::frontend::ProviderAuthMode;
using pike::frontend::ProviderManager;
using pike::frontend::ProviderManagerPaths;
using pike::frontend::ProviderProbeRequest;
using pike::frontend::SessionChannel;
using pike::test::ReadFileOrEmpty;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;

ProviderManagerPaths MakePaths(const TempDir& dir) {
  return {.cwd = dir.Path(),
          .config_dir = dir.Path() + "/config",
          .data_dir = dir.Path() + "/data",
          .state_dir = dir.Path() + "/state"};
}

std::string ExtractAuthHeader(std::string_view req) {
  std::string lower{req};
  std::transform(
      lower.begin(), lower.end(), lower.begin(),
      [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  const auto pos = lower.find("authorization:");
  if (pos == std::string::npos) {
    return {};
  }
  const auto end = req.find("\r\n", pos);
  return std::string{req.substr(pos + 14, end - (pos + 14))};
}

const pike::ai::ProviderStatus* FindStatus(
    const std::vector<pike::ai::ProviderStatus>& list, std::string_view name) {
  for (const auto& s : list) {
    if (s.name == name) {
      return &s;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE(
    "ProviderManager: URL validation, loopback guard, and protocol inference") {
  struct UrlCase {
    std::string_view input;
    bool allow_insecure;
    bool ok;
    std::string_view expected_url;
    bool loopback;
    bool insecure;
  };
  for (const UrlCase& tc : std::vector<UrlCase>{
           {"  HTTPS://gateway.example.com/v1///  ", false, true,
            "https://gateway.example.com/v1", false, false},
           {"http://localhost:4000/v1/", false, true,
            "http://localhost:4000/v1", true, false},
           {"http://127.0.0.1:8080/v1", false, true, "http://127.0.0.1:8080/v1",
            true, false},
           {"http://[::1]:11434/v1/", false, true, "http://[::1]:11434/v1",
            true, false},
           {"http://192.168.1.50:4000/v1", false, false, "", false, false},
           {"http://localhost.evil.test/v1", false, false, "", false, false},
           {"http://192.168.1.50:4000/v1/", true, true,
            "http://192.168.1.50:4000/v1", false, true},
           {"ftp://example.com/v1", false, false, "", false, false},
           {"https://", false, false, "", false, false},
           {"not-a-url", false, false, "", false, false},
       }) {
    auto res =
        ProviderManager::ValidateAndNormalizeUrl(tc.input, tc.allow_insecure);
    INFO("url=" << tc.input);
    CHECK(res.has_value() == tc.ok);
    if (tc.ok && res.has_value()) {
      CHECK(res->normalized_url == tc.expected_url);
      CHECK(res->is_loopback == tc.loopback);
      CHECK(res->is_insecure_http == tc.insecure);
    }
  }

  for (const auto& [name, url, proto] : std::vector<
           std::tuple<std::string_view, std::string_view, ProviderProtocol>>{
           {"anthropic", "https://api.anthropic.com",
            ProviderProtocol::kAnthropicMessages},
           {"openai", "https://api.openai.com",
            ProviderProtocol::kOpenAiResponses},
           {"gemini", "https://generativelanguage.googleapis.com",
            ProviderProtocol::kGeminiGenerateContent},
           {"openrouter", "https://openrouter.ai/api/v1",
            ProviderProtocol::kOpenAiChatCompletions},
           {"local_gw", "http://127.0.0.1:4000/v1",
            ProviderProtocol::kOpenAiChatCompletions},
           {"custom", "https://llm.internal.example",
            ProviderProtocol::kOpenAiChatCompletions},
       }) {
    CHECK(ProviderManager::InferDefaultProtocol(name, url) == proto);
  }
}

TEST_CASE("ProviderManager manages provider configuration and credentials") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  ScopedEnv c1{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv c2{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv c3{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv c4{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv c5{"OPENROUTER_API_KEY", std::nullopt};

  const auto paths = MakePaths(dir);
  ProviderManager mgr{paths};

  SUBCASE("presets remain inactive until configured") {
    // Presets start unready.
    auto init = mgr.ListProviders();
    REQUIRE(init.has_value());
    REQUIRE(init->providers.size() == 4);
    for (const auto& st : init->providers) {
      CHECK(st.is_preset);
      CHECK_FALSE(st.ready);
      CHECK(st.auth_source == ProviderAuthSource::kMissing);
    }
  }

  SUBCASE(
      "keeps gateway secrets in a private store and removes them with the "
      "gateway") {
    // Add custom HTTPS gateway -> observable via ListProviders(), config
    // secret-free, credential store mode 0600.
    const std::string secret = "sk-super-secret-gw-999";
    auto added = mgr.AddProvider({.name = "my_gw",
                                  .base_url = "https://gw.example.test/v1/",
                                  .auth_mode = ProviderAuthMode::kStoredKey,
                                  .api_key = secret,
                                  .default_model = "coder-xl"});
    REQUIRE(added.has_value());
    CHECK(added->base_url == "https://gw.example.test/v1");
    CHECK(added->default_model == std::optional<std::string>{"my_gw/coder-xl"});

    auto listed = mgr.ListProviders();
    REQUIRE(listed.has_value());
    CHECK(listed->default_model ==
          std::optional<std::string>{"my_gw/coder-xl"});
    const auto* gw = FindStatus(listed->providers, "my_gw");
    REQUIRE(gw != nullptr);
    CHECK(gw->configured);
    CHECK(gw->ready);
    CHECK(gw->base_url == "https://gw.example.test/v1");
    CHECK(gw->auth_source == ProviderAuthSource::kStored);

    // ADR-0008 on-disk security invariants: secret-free config and 0600 store.
    const std::string cfg = ReadFileOrEmpty(paths.config_dir + "/config.json");
    CHECK(cfg.find(secret) == std::string::npos);

    const std::string creds_path =
        pike::config::ProviderCredentialsPath(paths.data_dir);
    struct stat st{};
    REQUIRE(::stat(creds_path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);

    auto removed = mgr.RemoveProvider("my_gw");
    REQUIRE(removed.has_value());
    CHECK(removed->removed_config);
    CHECK(removed->removed_credential);

    auto after_remove = mgr.ListProviders();
    REQUIRE(after_remove.has_value());
    CHECK(FindStatus(after_remove->providers, "my_gw") == nullptr);
    CHECK_FALSE(after_remove->default_model.has_value());
    CHECK_FALSE(mgr.LogoutProvider("my_gw").value_or(true));
  }

  SUBCASE("logging in and out changes whether a preset is ready") {
    // Signing in activates the preset until logout.
    REQUIRE(mgr.LoginProvider("openai", "sk-oai-123").has_value());
    auto after_login = mgr.ListProviders();
    REQUIRE(after_login.has_value());
    const auto* oai = FindStatus(after_login->providers, "openai");
    REQUIRE(oai != nullptr);
    CHECK(oai->ready);
    CHECK(oai->auth_source == ProviderAuthSource::kStored);
    CHECK(mgr.LogoutProvider("openai").value_or(false));
    CHECK_FALSE(mgr.LogoutProvider("openai").value_or(true));
    const auto after_logout = mgr.ListProviders();
    REQUIRE(after_logout.has_value());
    const auto* preset = FindStatus(after_logout->providers, "openai");
    REQUIRE(preset != nullptr);
    CHECK_FALSE(preset->ready);
  }

  SUBCASE("changing authentication removes the stored key") {
    // Re-adding with kNoAuth or kEnvVar removes stale stored credential.
    ScopedEnv clear_local_gw{"LOCAL_GW_KEY", std::nullopt};
    REQUIRE(mgr.AddProvider({.name = "local_gw",
                             .base_url = "http://127.0.0.1:4000/v1",
                             .auth_mode = ProviderAuthMode::kStoredKey,
                             .api_key = "sk-old"})
                .has_value());
    auto listed = mgr.ListProviders();
    REQUIRE(listed.has_value());
    const auto* stored_gw = FindStatus(listed->providers, "local_gw");
    REQUIRE(stored_gw != nullptr);
    CHECK(stored_gw->ready);
    CHECK(stored_gw->auth_source == ProviderAuthSource::kStored);

    REQUIRE(mgr.AddProvider({.name = "local_gw",
                             .base_url = "http://127.0.0.1:4000/v1",
                             .auth_mode = ProviderAuthMode::kNoAuth})
                .has_value());
    listed = mgr.ListProviders();
    REQUIRE(listed.has_value());
    const auto* loopback_gw = FindStatus(listed->providers, "local_gw");
    REQUIRE(loopback_gw != nullptr);
    CHECK(loopback_gw->ready);
    CHECK(loopback_gw->auth_source == ProviderAuthSource::kLoopback);
    CHECK_FALSE(mgr.LogoutProvider("local_gw").value_or(true));

    REQUIRE(mgr.AddProvider({.name = "local_gw",
                             .base_url = "http://127.0.0.1:4000/v1",
                             .auth_mode = ProviderAuthMode::kStoredKey,
                             .api_key = "sk-2"})
                .has_value());
    REQUIRE(mgr.AddProvider({.name = "local_gw",
                             .base_url = "http://127.0.0.1:4000/v1",
                             .auth_mode = ProviderAuthMode::kEnvVar,
                             .api_key_env = "LOCAL_GW_KEY"})
                .has_value());
    listed = mgr.ListProviders();
    REQUIRE(listed.has_value());
    const auto* env_gw = FindStatus(listed->providers, "local_gw");
    REQUIRE(env_gw != nullptr);
    CHECK_FALSE(env_gw->ready);
    CHECK(env_gw->auth_source == ProviderAuthSource::kMissing);
    CHECK_FALSE(mgr.LogoutProvider("local_gw").value_or(true));
  }

  SUBCASE("requires Project Trust for workspace provider routes") {
    // ProjectTrust gates .pike/config.json routes.
    REQUIRE(TryWriteFileWithParents(
        dir.Path() + "/.pike/config.json",
        R"({"providers":{"proj_gw":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4001/v1"}}})"));
    CHECK(FindStatus(mgr.ListProviders()->providers, "proj_gw") == nullptr);
    CHECK_FALSE(mgr.LoginProvider("proj_gw", "sk-p").has_value());
    REQUIRE(pike::config::ProjectTrustStore{paths.config_dir}
                .Set(paths.cwd, pike::config::TrustDecision::kTrusted)
                .has_value());
    CHECK(FindStatus(mgr.ListProviders()->providers, "proj_gw") != nullptr);
    CHECK(mgr.LoginProvider("proj_gw", "sk-p").has_value());
  }
}

TEST_CASE(
    "ProviderManager: live /models probe, 401 handling, and SessionChannel "
    "hot-reload") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const auto paths = MakePaths(dir);
  ScopedEnv e1{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv e2{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv e3{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv e4{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv e5{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv e6{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv e7{"PIKE_CONFIG_DIR", paths.config_dir};
  ScopedEnv e8{"PIKE_DATA_DIR", paths.data_dir};
  ScopedEnv e9{"PIKE_STATE_DIR", paths.state_dir};

  SessionChannel::Options rt_opts{};
  rt_opts.session.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  rt_opts.session.cwd = dir.Path();
  rt_opts.resources.cwd = dir.Path();
  rt_opts.resources.config_dir = paths.config_dir;
  rt_opts.tools.no_mcp = true;
  auto ch_res = SessionChannel::Open(std::move(rt_opts));
  REQUIRE(ch_res.has_value());
  auto ch = std::move(*ch_res);
  pike::EventLoop& loop = ch->Loop();

  std::string last_auth;
  bool return_401 = false;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        last_auth = ExtractAuthHeader(req);
        if (return_401) {
          return {.status = 401,
                  .status_text = "Unauthorized",
                  .headers = {{"Content-Type", "application/json"}},
                  .chunks = {R"({"error":{"message":"invalid key"}})"}};
        }
        return {
            .status = 200,
            .headers = {{"Content-Type", "application/json"},
                        {"ETag", "\"v1\""}},
            .chunks = {
                R"({"data":[{"id":"m1","context_window":131072},{"id":"m2"},{"id":"m3"},{"id":"m4"},{"id":"m5"},{"id":"m6"}]})"}};
      }};
  REQUIRE(server.ok());

  ProviderManager mgr{paths};
  SUBCASE(
      "probes the gateway with the supplied key and makes discovered models "
      "available offline") {
    auto probe =
        mgr.ProbeProvider({.name = "local_gw",
                           .protocol = ProviderProtocol::kOpenAiChatCompletions,
                           .base_url = server.BaseUrl() + "/v1",
                           .api_key = "sk-probe",
                           .save_cache = true},
                          &loop);
    REQUIRE(probe.has_value());
    CHECK(probe->ok);
    CHECK(probe->model_count == 6);
    CHECK(probe->sample_model_ids.size() == 5);
    CHECK(last_auth.find("Bearer sk-probe") != std::string::npos);
    REQUIRE(mgr.AddProvider({.name = "local_gw",
                             .base_url = server.BaseUrl() + "/v1",
                             .auth_mode = ProviderAuthMode::kNoAuth})
                .has_value());
    const auto offline = mgr.DiscoverCatalog({.offline = true});
    REQUIRE(offline.has_value());
    CHECK(std::ranges::any_of(offline->models, [](const auto& model) {
      return model.provider == "local_gw" && model.id == "m1" &&
             model.context_window == 131072;
    }));
  }

  SUBCASE("rejects non-loopback HTTP before probing") {
    // Non-loopback insecure http rejected before network call.
    CHECK_FALSE(mgr.ProbeProvider({.name = "bad",
                                   .base_url = "http://10.20.30.40:4000/v1",
                                   .api_key = "sk",
                                   .allow_insecure_http = false},
                                  &loop)
                    .has_value());
  }

  auto add_saved_gateway = [&]() {
    REQUIRE(
        mgr.AddProvider({.name = "local_gw",
                         .base_url = server.BaseUrl() + "/v1",
                         .protocol = ProviderProtocol::kOpenAiChatCompletions,
                         .auth_mode = ProviderAuthMode::kStoredKey,
                         .api_key = "sk-saved"})
            .has_value());
  };

  SUBCASE("uses the stored key and reports authorization failure") {
    add_saved_gateway();
    CHECK(mgr.TestProvider("local_gw", &loop)->ok);
    CHECK(last_auth.find("Bearer sk-saved") != std::string::npos);
    return_401 = true;
    auto failed = mgr.TestProvider("local_gw", &loop);
    REQUIRE(failed.has_value());
    CHECK_FALSE(failed->ok);
    CHECK(failed->http_status == 401);
    return_401 = false;
  }

  SUBCASE("adds and removes models in the open session after reload") {
    add_saved_gateway();
    // Hot-reload add & remove through SessionChannel.
    int cat_notifs = 0;
    auto cat_sub = ch->SubscribeCatalogUpdated([&]() { ++cat_notifs; });
    auto reload = [&](bool refresh) {
      std::optional<pike::Result<SessionChannel::ProviderReloadResult>> res;
      auto op =
          ch->ReloadProviders([&](auto r) { res = std::move(r); }, refresh);
      if (!res.has_value() && op.op != 0) {
        REQUIRE(loop.RunUntil(op.op,
                              pike::EventLoop::Now() + std::chrono::seconds{5})
                    .has_value());
      }
      REQUIRE(res.has_value());
      REQUIRE(res->has_value());
    };

    reload(true);
    CHECK(ch->AvailableModels().size() == 6);
    CHECK(cat_notifs >= 1);

    REQUIRE(mgr.RemoveProvider("local_gw").has_value());
    reload(false);
    CHECK(ch->AvailableModels().empty());
    cat_sub.Reset();
  }
}
