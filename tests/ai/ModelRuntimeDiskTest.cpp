#include "LoopbackHttpServer.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/Task.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::CancelSource;
using pike::ErrorCode;
using pike::EventLoop;
using pike::HttpClient;
using pike::Status;
using pike::Task;
using pike::ai::AddProviderRequest;
using pike::ai::CandidateProviderTarget;
using pike::ai::ExecCatalogOptions;
using pike::ai::InferenceRequest;
using pike::ai::MetadataProvenance;
using pike::ai::ModelInfo;
using pike::ai::ModelMessage;
using pike::ai::ModelRuntime;
using pike::ai::OpenOptions;
using pike::ai::ProbeOptions;
using pike::ai::ProviderAuthMode;
using pike::ai::ProviderAuthSource;
using pike::ai::ProviderProtocol;
using pike::ai::ProviderStatus;
using pike::ai::ReloadOptions;
using pike::ai::SavedProviderTarget;
using pike::ai::StreamEvent;
using pike::ai::TextDelta;
using pike::ai::ThinkingLevel;
using pike::test::ReadFileOrEmpty;
using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;

struct IsolatedProviderEnv {
  ScopedEnv ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnv oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnv gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnv goo{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnv or_key{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnv prov{"PIKE_PROVIDER", std::nullopt};
  ScopedEnv offline{"PIKE_OFFLINE", std::nullopt};
};

OpenOptions MakeDiskOptions(const TempDir& dir) {
  return OpenOptions{
      .cwd = dir.Path(),
      .config_dir = dir.Path() + "/config",
      .data_dir = dir.Path() + "/data",
      .state_dir = dir.Path() + "/state",
  };
}

template <typename T>
T RunTaskSync(EventLoop& loop, Task<T> task,
              std::chrono::milliseconds timeout = std::chrono::seconds{5}) {
  std::optional<T> out;
  const pike::OpId op = loop.CreateOp();
  auto handle = pike::StartTask(loop, std::move(task), [&](T value) {
    out.emplace(std::move(value));
    loop.Complete(op);
  });
  if (!out.has_value()) {
    REQUIRE(loop.RunUntil(op, EventLoop::Now() + timeout).has_value());
  }
  handle.Cancel();
  REQUIRE(out.has_value());
  return std::move(*out);
}

}  // namespace

TEST_CASE(
    "ModelRuntime::Open: disk config, 0600 credentials, invalid protocol, "
    "overrides, and PIKE_PROVIDER=mock") {
  IsolatedProviderEnv env;
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);

  SUBCASE(
      "loads config.json, 0600 credentials, catalog cache, and marks invalid "
      "protocol nullopt/unready without disrupting valid routes") {
    pike::testing::LoopbackHttpServer server{
        loop, [](std::string_view req) -> pike::testing::HttpResponseScript {
          if (req.find("POST /v1/chat/completions") != std::string_view::npos) {
            return {
                .status = 200,
                .headers = {{"Content-Type", "text/event-stream"}},
                .chunks =
                    {
                        "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,"
                        "\"delta\":{\"content\":\"ok from valid\"},"
                        "\"finish_reason\":null}]}\n\n",
                        "data: {\"id\":\"c1\",\"choices\":[{\"index\":0,"
                        "\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n",
                        "data: [DONE]\n\n",
                    },
            };
          }
          return {.status = 404};
        }};
    REQUIRE(server.ok());

    const OpenOptions opts = MakeDiskOptions(dir);
    REQUIRE(TryWriteFileWithParents(opts.config_dir + "/config.json",
                                    R"({
          "http_idle_timeout_ms": 2500,
          "providers": {
            "broken_gw": {
              "protocol": "not_a_real_protocol",
              "base_url": "http://127.0.0.1:9999/v1"
            },
            "valid_gw": {
              "protocol": "openai_chat_completions",
              "base_url": ")" + server.BaseUrl() +
                                        R"(/v1",
              "models": [
                {"id": "coder-1", "context_window": 131072, "reasoning_levels": []}
              ]
            }
          }
        })"));

    const pike::config::ProviderCredentialStore cred_store{opts.data_dir};
    REQUIRE(cred_store.Set("anthropic", "sk-ant-disk").has_value());

    REQUIRE(TryWriteFileWithParents(
        pike::config::ModelCatalogCachePath(opts.state_dir),
        R"({
          "version": 1,
          "providers": {
            "valid_gw": {
              "endpoint_url": ")" +
            server.BaseUrl() + R"(/v1/models",
              "fetched_at_unix_sec": 4102444800,
              "models": [
                {"id": "cached-model", "context_window": 65536}
              ]
            }
          }
        })"));

    auto rt_res = ModelRuntime::Open(http, opts);
    REQUIRE(rt_res.has_value());
    ModelRuntime rt = std::move(*rt_res);

    // Invalid protocol route is never guessed: protocol == nullopt, raw string
    // preserved, ready == false, actionable missing_reason & diagnostic
    // emitted.
    const auto broken = rt.Catalog().FindProvider("broken_gw");
    REQUIRE(broken.has_value());
    CHECK_FALSE(broken->protocol.has_value());
    CHECK(broken->protocol_name == "not_a_real_protocol");
    CHECK_FALSE(broken->ready);
    CHECK(broken->missing_reason.find("not_a_real_protocol") !=
          std::string::npos);

    const auto diags = rt.Catalog().Diagnostics();
    CHECK(std::ranges::any_of(diags, [](const std::string& d) {
      return d.find("not_a_real_protocol") != std::string::npos &&
             d.find("broken_gw") != std::string::npos;
    }));

    // Stored credential activates anthropic preset automatically.
    const auto ant = rt.Catalog().FindProvider("anthropic");
    REQUIRE(ant.has_value());
    CHECK(ant->ready);
    CHECK(ant->auth_source == ProviderAuthSource::kStored);
    CHECK(ant->has_stored_key);

    // Valid route retains declared + cached models and streams normally.
    const auto valid = rt.Catalog().FindProvider("valid_gw");
    REQUIRE(valid.has_value());
    CHECK(valid->protocol == ProviderProtocol::kOpenAiChatCompletions);
    CHECK(valid->ready);

    const auto declared = rt.Catalog().ResolveModel("valid_gw/coder-1");
    REQUIRE(declared.has_value());
    CHECK(declared->provenance == MetadataProvenance::kDeclared);
    CHECK(declared->context_window == 131072);

    const auto cached = rt.Catalog().ResolveModel("valid_gw/cached-model");
    REQUIRE(cached.has_value());
    CHECK(cached->provenance == MetadataProvenance::kCached);
    CHECK(cached->context_window == 65536);

    std::string streamed;
    InferenceRequest req{};
    req.model = "valid_gw/coder-1";
    req.messages.push_back(ModelMessage{
        .role = pike::ai::MessageRole::kUser,
        .content = "hi",
    });
    const Status st = RunTaskSync(
        loop, rt.Inference().Stream(req, [&](const StreamEvent& ev) {
          if (const auto* d = std::get_if<TextDelta>(&ev)) {
            streamed += d->text;
          }
        }));
    REQUIRE(st.has_value());
    CHECK(streamed == "ok from valid");

    // Loose 0644 credential store fails closed with chmod 600 guidance.
    REQUIRE(::chmod(cred_store.path().c_str(), 0644) == 0);
    auto bad_perm = ModelRuntime::Open(http, opts);
    REQUIRE_FALSE(bad_perm.has_value());
    CHECK(bad_perm.error().code == ErrorCode::kPermissionDenied);
    CHECK(bad_perm.error().message.find("chmod 600") != std::string::npos);
    REQUIRE(::chmod(cred_store.path().c_str(), 0600) == 0);
  }

  SUBCASE(
      "honors --provider, --api-key, --models, --offline/PIKE_OFFLINE, "
      "http_idle_timeout_ms, Project Trust, and PIKE_PROVIDER=mock") {
    pike::testing::LoopbackHttpServer server{
        loop, [](std::string_view) -> pike::testing::HttpResponseScript {
          return {
              .status = 200,
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks = {"data: {\"id\":\"c1\",\"choices\":[{\"index\":0,"
                         "\"delta\":{\"content\":\"slow\"},"
                         "\"finish_reason\":null}]}\n\n"},
              .chunk_delays_ms = {300},
          };
        }};
    REQUIRE(server.ok());

    OpenOptions opts = MakeDiskOptions(dir);
    REQUIRE(TryWriteFileWithParents(opts.config_dir + "/config.json",
                                    R"({
          "http_idle_timeout_ms": 60,
          "providers": {
            "gw": {
              "protocol": "openai_chat_completions",
              "base_url": ")" + server.BaseUrl() +
                                        R"(/v1",
              "models": [
                {"id": "alpha"},
                {"id": "beta"}
              ]
            }
          }
        })"));

    // Project-local .pike/config.json is gated by saved Project Trust.
    REQUIRE(TryWriteFileWithParents(
        opts.cwd + "/.pike/config.json",
        R"({"providers":{"proj_gw":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4123/v1","prompt_cache_scope":"off"},"sess_gw":{"protocol":"openai_chat_completions","base_url":"http://127.0.0.1:4123/v1","prompt_cache_scope":"session"}}})"));

    {
      ScopedEnv offline_env{"PIKE_OFFLINE", "true"};
      OpenOptions custom = opts;
      custom.provider_override = "gw";
      custom.api_key_override = "sk-cli-override";
      custom.model_scope_patterns = {"gw/beta"};
      auto rt_res = ModelRuntime::Open(http, custom);
      REQUIRE(rt_res.has_value());
      CHECK(rt_res->Catalog().IsOffline());
      CHECK(rt_res->Catalog().PromptCacheScopeFor("gw/alpha") ==
            pike::ai::PromptCacheScope::kPrefix);
      CHECK(rt_res->Catalog().FindProvider("proj_gw") == std::nullopt);
      const auto gw = rt_res->Catalog().FindProvider("gw");
      REQUIRE(gw.has_value());
      CHECK(gw->ready);
      CHECK(gw->auth_source == ProviderAuthSource::kDirect);
      REQUIRE(rt_res->Catalog().ScopedModels().size() == 1);
      CHECK(rt_res->Catalog().ScopedModels().front().model.id == "beta");

      // http_idle_timeout_ms from config.json (60ms) fires on stalled stream.
      InferenceRequest req{};
      req.model = "gw/alpha";
      req.messages.push_back(ModelMessage{
          .role = pike::ai::MessageRole::kUser,
          .content = "ping",
      });
      const Status st = RunTaskSync(
          loop, rt_res->Inference().Stream(req, [](const auto&) {}));
      REQUIRE_FALSE(st.has_value());
      CHECK(st.error().code == ErrorCode::kTimeout);
    }

    // Trusting project activates .pike/config.json route.
    REQUIRE(pike::config::ProjectTrustStore{opts.config_dir}
                .Set(opts.cwd, pike::config::TrustDecision::kTrusted)
                .has_value());
    {
      auto trusted_rt = ModelRuntime::Open(http, opts);
      REQUIRE(trusted_rt.has_value());
      CHECK(trusted_rt->Catalog().FindProvider("proj_gw").has_value());
      CHECK(trusted_rt->Catalog().PromptCacheScopeFor("proj_gw/m") ==
            pike::ai::PromptCacheScope::kOff);
      CHECK(trusted_rt->Catalog().PromptCacheScopeFor("sess_gw/m") ==
            pike::ai::PromptCacheScope::kSession);
    }

    // PIKE_PROVIDER=mock opens mock runtime when allow_env_mock is true, and is
    // ignored when allow_env_mock is false.
    {
      ScopedEnv mock_env{"PIKE_PROVIDER", "mock"};
      OpenOptions mock_enabled = opts;
      mock_enabled.allow_env_mock = true;
      auto mock_rt = ModelRuntime::Open(http, mock_enabled);
      REQUIRE(mock_rt.has_value());
      CHECK(mock_rt->Inference().IsMock());

      OpenOptions mock_disabled = opts;
      mock_disabled.allow_env_mock = false;
      auto live_rt = ModelRuntime::Open(http, mock_disabled);
      REQUIRE(live_rt.has_value());
      CHECK_FALSE(live_rt->Inference().IsMock());
    }

    // --api-key target inference from model_pattern and ambiguous rejection.
    {
      OpenOptions inferred = opts;
      inferred.api_key_override = "sk-inferred-oai";
      inferred.model_pattern = "openai/gpt-5";
      auto rt = ModelRuntime::Open(http, inferred);
      REQUIRE(rt.has_value());
      const auto oai = rt->Catalog().FindProvider("openai");
      REQUIRE(oai.has_value());
      CHECK(oai->ready);
      CHECK(oai->auth_source == ProviderAuthSource::kDirect);

      // Ambiguous --api-key when multiple routes exist and no target hint.
      OpenOptions ambiguous = opts;
      ambiguous.api_key_override = "sk-ambiguous";
      auto amb_rt = ModelRuntime::Open(http, ambiguous);
      REQUIRE_FALSE(amb_rt.has_value());
      CHECK(amb_rt.error().code == ErrorCode::kInvalidArgument);
    }
  }
}

TEST_CASE(
    "ModelRuntime::Providers: Add/Login/Logout/Remove/Reload persist "
    "atomically, hot-reload, broadcast CatalogUpdated, and reject non-disk "
    "instances") {
  IsolatedProviderEnv env;
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  const OpenOptions opts = MakeDiskOptions(dir);

  SUBCASE(
      "Add, Login, Logout, and Remove persist atomically, keep config.json "
      "secret-free with 0600 store, hot-reload in place, and broadcast") {
    auto rt_res = ModelRuntime::Open(http, opts);
    REQUIRE(rt_res.has_value());
    ModelRuntime rt = std::move(*rt_res);

    int updates = 0;
    auto sub = rt.Catalog().SubscribeUpdated([&]() { ++updates; });

    // Refuses non-loopback plaintext http:// unless allow_insecure_http is set.
    auto bad_http = rt.Providers().Add(AddProviderRequest{
        .name = "bad_gw",
        .base_url = "http://192.168.1.50:4000/v1",
        .auth_mode = ProviderAuthMode::kStoredKey,
        .api_key = "sk-test",
        .allow_insecure_http = false,
    });
    REQUIRE_FALSE(bad_http.has_value());
    CHECK(bad_http.error().code == ErrorCode::kInvalidArgument);
    CHECK(updates == 0);

    // Refuses --no-auth on non-loopback endpoints.
    auto bad_no_auth = rt.Providers().Add(AddProviderRequest{
        .name = "remote_noauth",
        .base_url = "https://gw.example.test/v1",
        .auth_mode = ProviderAuthMode::kNoAuth,
    });
    REQUIRE_FALSE(bad_no_auth.has_value());
    CHECK(bad_no_auth.error().code == ErrorCode::kInvalidArgument);

    // Add HTTPS gateway with stored key + default model -> immediate hot-reload
    // + CatalogUpdated broadcast + secret-free config.json + 0600 store.
    const std::string secret = "sk-super-secret-gw-999";
    auto added = rt.Providers().Add(AddProviderRequest{
        .name = "my_gw",
        .base_url = "https://gw.example.test/v1///",
        .auth_mode = ProviderAuthMode::kStoredKey,
        .api_key = secret,
        .default_model = "coder-xl",
    });
    REQUIRE(added.has_value());
    CHECK(added->base_url == "https://gw.example.test/v1");
    CHECK(added->credential_saved);
    CHECK(added->default_model == std::optional<std::string>{"my_gw/coder-xl"});
    CHECK(updates == 1);

    const auto gw = rt.Catalog().FindProvider("my_gw");
    REQUIRE(gw.has_value());
    CHECK(gw->configured);
    CHECK(gw->ready);
    CHECK(gw->auth_source == ProviderAuthSource::kStored);
    CHECK(rt.Catalog().DefaultModel() == "my_gw/coder-xl");

    const std::string cfg_text =
        ReadFileOrEmpty(opts.config_dir + "/config.json");
    CHECK(cfg_text.find(secret) == std::string::npos);

    struct stat st{};
    REQUIRE(::stat(added->credentials_path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);

    // Switching auth mode from kStoredKey to kNoAuth (loopback) removes stale
    // stored key and updates readiness in place.
    auto loopback_added = rt.Providers().Add(AddProviderRequest{
        .name = "local_gw",
        .base_url = "http://127.0.0.1:4000/v1",
        .auth_mode = ProviderAuthMode::kStoredKey,
        .api_key = "sk-old",
    });
    REQUIRE(loopback_added.has_value());
    CHECK(rt.Catalog().FindProvider("local_gw")->auth_source ==
          ProviderAuthSource::kStored);

    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "local_gw",
                    .base_url = "http://127.0.0.1:4000/v1",
                    .auth_mode = ProviderAuthMode::kNoAuth,
                })
                .has_value());
    CHECK(rt.Catalog().FindProvider("local_gw")->auth_source ==
          ProviderAuthSource::kLoopback);
    CHECK_FALSE(rt.Providers().Logout("local_gw").value_or(true));

    // Switching auth mode from kStoredKey to kEnvVar also removes the stale
    // stored key and leaves the route unready until the env var is set.
    ScopedEnv clear_local_gw{"LOCAL_GW_KEY", std::nullopt};
    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "local_gw",
                    .base_url = "http://127.0.0.1:4000/v1",
                    .auth_mode = ProviderAuthMode::kStoredKey,
                    .api_key = "sk-2",
                })
                .has_value());
    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "local_gw",
                    .base_url = "http://127.0.0.1:4000/v1",
                    .auth_mode = ProviderAuthMode::kEnvVar,
                    .api_key_env = "LOCAL_GW_KEY",
                })
                .has_value());
    const auto env_gw = rt.Catalog().FindProvider("local_gw");
    REQUIRE(env_gw.has_value());
    CHECK_FALSE(env_gw->ready);
    CHECK(env_gw->auth_source == ProviderAuthSource::kMissing);
    CHECK_FALSE(rt.Providers().Logout("local_gw").value_or(true));

    // Login & Logout on built-in preset immediately hot-reloads + broadcasts.
    const int before_login = updates;
    auto logged_in = rt.Providers().Login("openai", "sk-oai-live-key");
    REQUIRE(logged_in.has_value());
    CHECK(logged_in->name == "openai");
    CHECK(logged_in->ready);
    CHECK(updates == before_login + 1);
    const auto oai = rt.Catalog().FindProvider("openai");
    REQUIRE(oai.has_value());
    CHECK(oai->ready);
    CHECK(oai->auth_source == ProviderAuthSource::kStored);

    const auto logged_out = rt.Providers().Logout("openai");
    REQUIRE(logged_out.has_value());
    CHECK(*logged_out);
    CHECK(updates == before_login + 2);
    CHECK_FALSE(rt.Catalog().FindProvider("openai")->ready);
    CHECK_FALSE(rt.Providers().Logout("openai").value_or(true));

    // Remove deletes config entry, credential, clears default_model, and
    // broadcasts.
    const int before_remove = updates;
    auto removed = rt.Providers().Remove("my_gw");
    REQUIRE(removed.has_value());
    CHECK(removed->removed_config);
    CHECK(removed->removed_credential);
    CHECK_FALSE(removed->is_preset);
    CHECK(updates == before_remove + 1);
    CHECK_FALSE(rt.Catalog().FindProvider("my_gw").has_value());
    CHECK(rt.Catalog().DefaultModel().empty());
  }

  SUBCASE("Reload picks up external disk changes and optional remote refresh") {
    pike::testing::LoopbackHttpServer server{
        loop, [](std::string_view) -> pike::testing::HttpResponseScript {
          return {
              .status = 200,
              .headers = {{"Content-Type", "application/json"},
                          {"ETag", "\"r1\""}},
              .chunks =
                  {R"({"data":[{"id":"reloaded-model","context_window":131072}]})"},
          };
        }};
    REQUIRE(server.ok());

    auto rt_res = ModelRuntime::Open(http, opts);
    REQUIRE(rt_res.has_value());
    ModelRuntime rt = std::move(*rt_res);
    CHECK(rt.Catalog().AvailableModels().empty());

    int updates = 0;
    auto sub = rt.Catalog().SubscribeUpdated([&]() { ++updates; });

    REQUIRE(TryWriteFileWithParents(
        opts.config_dir + "/config.json",
        R"({"providers":{"ext_gw":{"protocol":"openai_chat_completions","base_url":")" +
            server.BaseUrl() + R"(/v1"}}})"));

    auto reload_res = RunTaskSync(
        loop, rt.Providers().Reload(ReloadOptions{.refresh_catalog = true}));
    REQUIRE(reload_res.has_value());
    CHECK(updates >= 1);
    CHECK(reload_res->models.size() == 1);
    CHECK(reload_res->models.front().id == "reloaded-model");
    CHECK(rt.Catalog().ResolveModel("ext_gw/reloaded-model").has_value());
    REQUIRE(reload_res->refresh.has_value());

    // Clearing config.json and reloading without remote refresh drops the
    // route.
    REQUIRE(TryWriteFileWithParents(opts.config_dir + "/config.json", R"({})"));
    auto reload_empty = RunTaskSync(
        loop, rt.Providers().Reload(ReloadOptions{.refresh_catalog = false}));
    REQUIRE(reload_empty.has_value());
    CHECK(reload_empty->models.empty());
    CHECK(rt.Catalog().AvailableModels().empty());
  }

  SUBCASE(
      "disk mutation and reload calls fail explicitly with kInvalidArgument on "
      "FromConfig and CreateMock instances") {
    ModelRuntime from_cfg = ModelRuntime::FromConfig(http, {});
    ModelRuntime mock_rt = ModelRuntime::CreateMock({});

    for (ModelRuntime* rt : {&from_cfg, &mock_rt}) {
      auto add_res = rt->Providers().Add(AddProviderRequest{
          .name = "gw",
          .base_url = "http://127.0.0.1:4000/v1",
          .auth_mode = ProviderAuthMode::kNoAuth,
      });
      REQUIRE_FALSE(add_res.has_value());
      CHECK(add_res.error().code == ErrorCode::kInvalidArgument);

      auto login_res = rt->Providers().Login("openai", "sk-test");
      REQUIRE_FALSE(login_res.has_value());
      CHECK(login_res.error().code == ErrorCode::kInvalidArgument);

      auto logout_res = rt->Providers().Logout("openai");
      REQUIRE_FALSE(logout_res.has_value());
      CHECK(logout_res.error().code == ErrorCode::kInvalidArgument);

      auto remove_res = rt->Providers().Remove("openai");
      REQUIRE_FALSE(remove_res.has_value());
      CHECK(remove_res.error().code == ErrorCode::kInvalidArgument);

      auto reload_res = RunTaskSync(loop, rt->Providers().Reload());
      REQUIRE_FALSE(reload_res.has_value());
      CHECK(reload_res.error().code == ErrorCode::kInvalidArgument);
    }
  }

  SUBCASE(
      "rolls back overwritten stored credential when config.json persistence "
      "fails") {
    auto rt_res = ModelRuntime::Open(http, opts);
    REQUIRE(rt_res.has_value());
    ModelRuntime rt = std::move(*rt_res);

    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "my_gw",
                    .base_url = "https://gw.example.test/v1",
                    .protocol = ProviderProtocol::kOpenAiChatCompletions,
                    .auth_mode = ProviderAuthMode::kStoredKey,
                    .api_key = "sk-original-key",
                })
                .has_value());

    // Corrupt config.json so UpdateUserSettings fails during the update.
    REQUIRE(TryWriteFileWithParents(opts.config_dir + "/config.json",
                                    "{not-valid-json"));

    auto failed_update = rt.Providers().Add(AddProviderRequest{
        .name = "my_gw",
        .base_url = "https://gw2.example.test/v1",
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .auth_mode = ProviderAuthMode::kStoredKey,
        .api_key = "sk-overwritten-key",
    });
    REQUIRE_FALSE(failed_update.has_value());
    CHECK(failed_update.error().code == ErrorCode::kParseError);

    const pike::config::ProviderCredentialStore store{opts.data_dir};
    const auto restored = store.Get("my_gw");
    REQUIRE(restored.has_value());
    REQUIRE(restored->has_value());
    CHECK((*restored)->api_key == "sk-original-key");
  }

  SUBCASE(
      "Remove rolls back credential deletion when config.json write fails") {
    auto rt_res = ModelRuntime::Open(http, opts);
    REQUIRE(rt_res.has_value());
    ModelRuntime rt = std::move(*rt_res);

    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "my_gw",
                    .base_url = "https://gw.example.test/v1",
                    .protocol = ProviderProtocol::kOpenAiChatCompletions,
                    .auth_mode = ProviderAuthMode::kStoredKey,
                    .api_key = "sk-remove-rollback-key",
                })
                .has_value());

    // 1. Read-only config_dir forces UpdateUserSettings to fail AFTER
    // cred_store.Remove has executed; rollback must restore the credential.
    {
      struct RestorePerms {
        std::string path;
        ~RestorePerms() { (void)::chmod(path.c_str(), 0700); }
      } restore_guard{opts.config_dir};
      REQUIRE(::chmod(opts.config_dir.c_str(), 0500) == 0);

      const auto failed_io = rt.Providers().Remove("my_gw");
      REQUIRE_FALSE(failed_io.has_value());
      CHECK(failed_io.error().code == ErrorCode::kIoError);
    }

    const pike::config::ProviderCredentialStore store{opts.data_dir};
    {
      const auto restored = store.Get("my_gw");
      REQUIRE(restored.has_value());
      REQUIRE(restored->has_value());
      CHECK((*restored)->api_key == "sk-remove-rollback-key");
      CHECK(rt.Catalog().FindProvider("my_gw").has_value());
    }

    // 2. Malformed config.json fails closed before deleting credentials.
    REQUIRE(TryWriteFileWithParents(opts.config_dir + "/config.json",
                                    "{not-valid-json"));
    const auto failed_parse = rt.Providers().Remove("my_gw");
    REQUIRE_FALSE(failed_parse.has_value());
    CHECK(failed_parse.error().code == ErrorCode::kParseError);
    {
      const auto still_present = store.Get("my_gw");
      REQUIRE(still_present.has_value());
      REQUIRE(still_present->has_value());
      CHECK((*still_present)->api_key == "sk-remove-rollback-key");
    }
  }

  SUBCASE(
      "Add rejects authentication headers in extra_headers so config.json "
      "stays secret-free") {
    auto rt_res = ModelRuntime::Open(http, opts);
    REQUIRE(rt_res.has_value());
    ModelRuntime rt = std::move(*rt_res);

    for (const auto& [hdr, val] :
         std::vector<std::pair<std::string, std::string>>{
             {"Authorization", "Bearer sk-leak"},
             {"x-api-key", "sk-leak-ant"},
             {"x-goog-api-key", "sk-leak-gem"},
         }) {
      CAPTURE(hdr);
      const auto rejected = rt.Providers().Add(AddProviderRequest{
          .name = "secret_gw",
          .base_url = "https://gw.example.test/v1",
          .protocol = ProviderProtocol::kOpenAiChatCompletions,
          .auth_mode = ProviderAuthMode::kNoAuth,
          .extra_headers = {{hdr, val}},
      });
      REQUIRE_FALSE(rejected.has_value());
      CHECK(rejected.error().code == ErrorCode::kInvalidArgument);
      CHECK(rejected.error().message.find("config.json") != std::string::npos);
    }
    CHECK_FALSE(std::filesystem::exists(opts.config_dir + "/config.json"));

    // Updating an existing provider that previously had a legacy auth header in
    // config.json scrubs the secret auth header while preserving non-secret
    // custom headers.
    REQUIRE(TryWriteFileWithParents(opts.config_dir + "/config.json",
                                    R"({
          "providers": {
            "legacy_gw": {
              "protocol": "openai_chat_completions",
              "base_url": "http://127.0.0.1:18080/v1",
              "prompt_cache_scope": "session",
              "extra_headers": {
                "Authorization": "Bearer sk-legacy-secret",
                "X-Custom-Header": "keep-me"
              }
            }
          }
        })"));
    auto updated = rt.Providers().Add(AddProviderRequest{
        .name = "legacy_gw",
        .base_url = "http://127.0.0.1:18089/v1",
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .auth_mode = ProviderAuthMode::kNoAuth,
    });
    REQUIRE(updated.has_value());
    const auto saved_cfg =
        pike::ReadFileToString(opts.config_dir + "/config.json");
    REQUIRE(saved_cfg.has_value());
    CHECK(saved_cfg->find("sk-legacy-secret") == std::string::npos);
    CHECK(saved_cfg->find("Authorization") == std::string::npos);
    CHECK(saved_cfg->find("X-Custom-Header") != std::string::npos);
    CHECK(saved_cfg->find("keep-me") != std::string::npos);
    CHECK(saved_cfg->find("\"prompt_cache_scope\"") != std::string::npos);
    CHECK(rt.Catalog().PromptCacheScopeFor("legacy_gw/m") ==
          pike::ai::PromptCacheScope::kSession);
  }

  SUBCASE(
      "PIKE_PROVIDER overrides saved config.json default_model and "
      "enabled_models ordering from another provider") {
    REQUIRE(TryWriteFileWithParents(opts.config_dir + "/config.json",
                                    R"({
          "default_model": "first/alpha",
          "enabled_models": ["first/alpha", "second/beta"],
          "providers": {
            "first": {
              "protocol": "openai_chat_completions",
              "base_url": "http://127.0.0.1:18081/v1",
              "models": [{"id": "alpha"}]
            },
            "second": {
              "protocol": "openai_chat_completions",
              "base_url": "http://127.0.0.1:18082/v1",
              "models": [{"id": "beta"}]
            }
          }
        })"));

    {
      ScopedEnv prov_env{"PIKE_PROVIDER", "second"};
      auto rt_res = ModelRuntime::Open(http, opts);
      REQUIRE(rt_res.has_value());
      CHECK(rt_res->Catalog().DefaultModel() == "second/beta");
      const auto sel =
          rt_res->Catalog().ResolveSelection(pike::ai::SelectionSpec{
              .scope_patterns = {"first/alpha", "second/beta"}});
      REQUIRE(sel.has_value());
      CHECK(sel->provider == "second");
      CHECK(sel->model_key == "second/beta");
      // Even when scope_patterns only lists another provider, PIKE_PROVIDER
      // still resolves to a chat model from the requested provider.
      const auto sel_disjoint = rt_res->Catalog().ResolveSelection(
          pike::ai::SelectionSpec{.scope_patterns = {"first/alpha"}});
      REQUIRE(sel_disjoint.has_value());
      CHECK(sel_disjoint->provider == "second");
      CHECK(sel_disjoint->model_key == "second/beta");
    }

    {
      ScopedEnv prov_env{"PIKE_PROVIDER", "first"};
      auto rt_res = ModelRuntime::Open(http, opts);
      REQUIRE(rt_res.has_value());
      CHECK(rt_res->Catalog().DefaultModel() == "first/alpha");
    }
  }
}

TEST_CASE(
    "ModelRuntime::Providers::Probe: saved & candidate targets, "
    "record_trace = false, cache persistence, 401, and validation") {
  IsolatedProviderEnv env;
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  const std::string trace_path = dir.Path() + "/probe-trace.sse";
  ScopedEnv trace_env{"PIKE_TRACE", trace_path};

  EventLoop loop;
  auto http_res = HttpClient::Create(loop);
  REQUIRE(http_res.has_value());
  HttpClient http = std::move(*http_res);

  std::string last_auth;
  bool return_401 = false;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        std::string lower{req};
        std::transform(
            lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        last_auth.clear();
        if (const auto pos = lower.find("authorization:");
            pos != std::string::npos) {
          const auto end = req.find("\r\n", pos);
          last_auth = std::string{req.substr(pos + 14, end - (pos + 14))};
        }
        if (return_401) {
          return {.status = 401,
                  .status_text = "Unauthorized",
                  .headers = {{"Content-Type", "application/json"}},
                  .chunks = {R"({"error":{"message":"invalid key"}})"}};
        }
        return {
            .status = 200,
            .headers = {{"Content-Type", "application/json"},
                        {"ETag", "\"p1\""}},
            .chunks =
                {R"({"data":[{"id":"m1","context_window":131072},{"id":"m2"},{"id":"m3"},{"id":"m4"},{"id":"m5"},{"id":"m6"}]})"},
        };
      }};
  REQUIRE(server.ok());

  const OpenOptions opts = MakeDiskOptions(dir);
  auto rt_res = ModelRuntime::Open(http, opts);
  REQUIRE(rt_res.has_value());
  ModelRuntime rt = std::move(*rt_res);

  SUBCASE(
      "probes candidate target with record_trace = false and updates disk "
      "cache for subsequent offline Open") {
    auto probe = RunTaskSync(
        loop, rt.Providers().Probe(
                  CandidateProviderTarget{
                      .name = "local_gw",
                      .protocol = ProviderProtocol::kOpenAiChatCompletions,
                      .base_url = server.BaseUrl() + "/v1",
                      .api_key = "sk-probe-key",
                  },
                  ProbeOptions{.save_cache = true}));
    REQUIRE(probe.has_value());
    CHECK(probe->ok);
    CHECK(probe->provider == "local_gw");
    CHECK(probe->http_status == 200);
    CHECK(probe->model_count == 6);
    CHECK(probe->sample_model_ids.size() == 5);
    CHECK(last_auth.find("Bearer sk-probe-key") != std::string::npos);

    // Probing MUST NOT record into PIKE_TRACE (`record_trace = false`).
    const std::string trace_contents = ReadFileOrEmpty(trace_path);
    CHECK(trace_contents.find("/v1/models") == std::string::npos);
    CHECK(trace_contents.find("sk-probe-key") == std::string::npos);

    // Adding the provider and opening offline finds the cached models
    // immediately.
    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "local_gw",
                    .base_url = server.BaseUrl() + "/v1",
                    .auth_mode = ProviderAuthMode::kNoAuth,
                })
                .has_value());
    OpenOptions offline_opts = opts;
    offline_opts.offline = true;
    auto offline_rt = ModelRuntime::Open(http, offline_opts);
    REQUIRE(offline_rt.has_value());
    const auto cached_m1 = offline_rt->Catalog().ResolveModel("local_gw/m1");
    REQUIRE(cached_m1.has_value());
    CHECK(cached_m1->context_window == 131072);
    CHECK(cached_m1->provenance == MetadataProvenance::kCached);
  }

  SUBCASE(
      "probes saved target using stored key, broadcasts update, and reports "
      "401") {
    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "saved_gw",
                    .base_url = server.BaseUrl() + "/v1",
                    .protocol = ProviderProtocol::kOpenAiChatCompletions,
                    .auth_mode = ProviderAuthMode::kStoredKey,
                    .api_key = "sk-saved-key",
                })
                .has_value());

    int updates = 0;
    auto sub = rt.Catalog().SubscribeUpdated([&]() { ++updates; });

    auto ok_probe = RunTaskSync(
        loop, rt.Providers().Probe(SavedProviderTarget{.name = "saved_gw"}));
    REQUIRE(ok_probe.has_value());
    CHECK(ok_probe->ok);
    CHECK(ok_probe->http_status == 200);
    CHECK(ok_probe->model_count == 6);
    CHECK(last_auth.find("Bearer sk-saved-key") != std::string::npos);
    CHECK(updates == 1);
    CHECK(rt.Catalog().AvailableModels().size() == 6);

    // Saved target probe also stays out of PIKE_TRACE.
    const std::string trace_contents = ReadFileOrEmpty(trace_path);
    CHECK(trace_contents.find("sk-saved-key") == std::string::npos);

    return_401 = true;
    auto fail_probe = RunTaskSync(
        loop, rt.Providers().Probe(SavedProviderTarget{.name = "saved_gw"}));
    REQUIRE(fail_probe.has_value());
    CHECK_FALSE(fail_probe->ok);
    CHECK(fail_probe->http_status == 401);
  }

  SUBCASE(
      "validates non-loopback HTTP, unknown saved provider, and CreateMock") {
    auto bad_url =
        RunTaskSync(loop, rt.Providers().Probe(CandidateProviderTarget{
                              .name = "bad_remote",
                              .base_url = "http://10.20.30.40:4000/v1",
                              .api_key = "sk",
                              .allow_insecure_http = false,
                          }));
    REQUIRE_FALSE(bad_url.has_value());
    CHECK(bad_url.error().code == ErrorCode::kInvalidArgument);

    auto unknown = RunTaskSync(
        loop, rt.Providers().Probe(SavedProviderTarget{.name = "no_such_gw"}));
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().code == ErrorCode::kNotFound);

    ModelRuntime mock_rt = ModelRuntime::CreateMock({});
    auto mock_probe = RunTaskSync(
        loop, mock_rt.Providers().Probe(SavedProviderTarget{.name = "openai"}));
    REQUIRE_FALSE(mock_probe.has_value());
    CHECK(mock_probe.error().code == ErrorCode::kInvalidArgument);
  }

  SUBCASE(
      "candidate probe cache sync preserves other providers live kDiscovered "
      "provenance and unsaved in-memory discoveries") {
    pike::testing::LoopbackHttpServer multi_server{
        loop, [](std::string_view req) -> pike::testing::HttpResponseScript {
          if (req.find("GET /alpha/v1/models") != std::string_view::npos) {
            return {
                .status = 200,
                .headers = {{"Content-Type", "application/json"},
                            {"ETag", "\"a1\""}},
                .chunks =
                    {R"({"data":[{"id":"alpha-live","context_window":131072}]})"},
            };
          }
          if (req.find("GET /beta/v1/models") != std::string_view::npos) {
            return {
                .status = 200,
                .headers = {{"Content-Type", "application/json"},
                            {"ETag", "\"b1\""}},
                .chunks =
                    {R"({"data":[{"id":"beta-unsaved","context_window":65536}]})"},
            };
          }
          return {
              .status = 200,
              .headers = {{"Content-Type", "application/json"},
                          {"ETag", "\"c1\""}},
              .chunks =
                  {R"({"data":[{"id":"cand-model","context_window":200000}]})"},
          };
        }};
    REQUIRE(multi_server.ok());

    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "alpha",
                    .base_url = multi_server.BaseUrl() + "/alpha/v1",
                    .protocol = ProviderProtocol::kOpenAiChatCompletions,
                    .auth_mode = ProviderAuthMode::kNoAuth,
                })
                .has_value());
    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "beta",
                    .base_url = multi_server.BaseUrl() + "/beta/v1",
                    .protocol = ProviderProtocol::kOpenAiChatCompletions,
                    .auth_mode = ProviderAuthMode::kNoAuth,
                })
                .has_value());

    // Discover alpha (saved to disk) and beta (in-memory only, unsaved).
    auto alpha_ref =
        RunTaskSync(loop, rt.Catalog().Refresh(pike::ai::CatalogRefreshOptions{
                              .provider = "alpha", .save_cache = true}));
    REQUIRE(alpha_ref.has_value());
    auto beta_ref =
        RunTaskSync(loop, rt.Catalog().Refresh(pike::ai::CatalogRefreshOptions{
                              .provider = "beta", .save_cache = false}));
    REQUIRE(beta_ref.has_value());

    REQUIRE(rt.Catalog().ResolveModel("alpha/alpha-live")->provenance ==
            MetadataProvenance::kDiscovered);
    REQUIRE(rt.Catalog().ResolveModel("beta/beta-unsaved")->provenance ==
            MetadataProvenance::kDiscovered);

    // Probe a third candidate provider with save_cache = true.
    auto cand_probe = RunTaskSync(
        loop, rt.Providers().Probe(
                  CandidateProviderTarget{
                      .name = "cand_gw",
                      .protocol = ProviderProtocol::kOpenAiChatCompletions,
                      .base_url = multi_server.BaseUrl() + "/cand/v1",
                  },
                  ProbeOptions{.save_cache = true}));
    REQUIRE(cand_probe.has_value());
    CHECK(cand_probe->ok);
    CHECK(cand_probe->model_count == 1);

    // Both existing live discoveries MUST retain kDiscovered provenance and
    // unsaved beta MUST NOT be dropped.
    const auto alpha_after = rt.Catalog().ResolveModel("alpha/alpha-live");
    REQUIRE(alpha_after.has_value());
    CHECK(alpha_after->provenance == MetadataProvenance::kDiscovered);
    CHECK(alpha_after->context_window == 131072);

    const auto beta_after = rt.Catalog().ResolveModel("beta/beta-unsaved");
    REQUIRE(beta_after.has_value());
    CHECK(beta_after->provenance == MetadataProvenance::kDiscovered);
    CHECK(beta_after->context_window == 65536);

    // After adding cand_gw, an offline Open loads both alpha and cand_gw from
    // the persisted cache.
    REQUIRE(rt.Providers()
                .Add(AddProviderRequest{
                    .name = "cand_gw",
                    .base_url = multi_server.BaseUrl() + "/cand/v1",
                    .protocol = ProviderProtocol::kOpenAiChatCompletions,
                    .auth_mode = ProviderAuthMode::kNoAuth,
                })
                .has_value());
    OpenOptions offline_opts = opts;
    offline_opts.offline = true;
    auto offline_rt = ModelRuntime::Open(http, offline_opts);
    REQUIRE(offline_rt.has_value());
    CHECK(offline_rt->Catalog().ResolveModel("cand_gw/cand-model").has_value());
    CHECK(offline_rt->Catalog().ResolveModel("alpha/alpha-live").has_value());
  }
}

TEST_CASE(
    "ModelRuntime::Catalog::PrepareForExecution: warm 0ms cache, stale "
    "background ETag 304, bounded cold probe, offline zero-network, and "
    "zero-ready-provider error") {
  IsolatedProviderEnv env;
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  const OpenOptions base_opts = MakeDiskOptions(dir);

  SUBCASE("fails cleanly with actionable error when zero providers are ready") {
    auto rt_res = ModelRuntime::Open(http, base_opts);
    REQUIRE(rt_res.has_value());
    const Status st =
        RunTaskSync(loop, rt_res->Catalog().PrepareForExecution());
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kAuthError);
    CHECK(st.error().message.find("pike provider") != std::string::npos);

    // Mock runtime succeeds immediately with zero network I/O.
    ModelRuntime mock_rt = ModelRuntime::CreateMock({});
    CHECK(
        RunTaskSync(loop, mock_rt.Catalog().PrepareForExecution()).has_value());
  }

  SUBCASE(
      "cold bounded probe populates cache, warm cache makes 0 HTTP requests, "
      "stale cache returns immediately with background ETag 304, offline makes "
      "0 requests, and slow cold probe degrades with diagnostic") {
    int requests = 0;
    std::string last_inm;
    bool return_304 = false;
    bool slow_response = false;
    int chunk_delay_ms = 0;

    pike::testing::LoopbackHttpServer server{
        loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
          ++requests;
          last_inm.clear();
          std::string lower{req};
          std::transform(lower.begin(), lower.end(), lower.begin(),
                         [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                         });
          if (const auto pos = lower.find("if-none-match:");
              pos != std::string::npos) {
            last_inm = std::string{
                req.substr(pos + 14, req.find("\r\n", pos) - (pos + 14))};
          }
          if (slow_response) {
            return {
                .status = 200,
                .headers = {{"Content-Type", "application/json"}},
                .chunks = {R"({"data":[{"id":"slow-model"}]})"},
                .chunk_delays_ms = {chunk_delay_ms > 0 ? chunk_delay_ms : 500},
            };
          }
          if (return_304) {
            return {
                .status = 304,
                .status_text = "Not Modified",
                .headers = {{"ETag", "\"e1\""}},
            };
          }
          return {
              .status = 200,
              .headers = {{"Content-Type", "application/json"},
                          {"ETag", "\"e1\""}},
              .chunks =
                  {R"({"data":[{"id":"live-coder","context_window":131072}]})"},
          };
        }};
    REQUIRE(server.ok());

    REQUIRE(TryWriteFileWithParents(
        base_opts.config_dir + "/config.json",
        R"({"providers":{"gw":{"protocol":"openai_chat_completions","base_url":")" +
            server.BaseUrl() + R"(/v1"}}})"));

    // 1. Offline mode: zero network I/O even when uncached.
    {
      OpenOptions offline_opts = base_opts;
      offline_opts.offline = true;
      auto rt_res = ModelRuntime::Open(http, offline_opts);
      REQUIRE(rt_res.has_value());
      const Status st =
          RunTaskSync(loop, rt_res->Catalog().PrepareForExecution());
      REQUIRE(st.has_value());
      CHECK(requests == 0);
    }

    // 2. Cold start (uncached + online): 1 bounded `/models` probe populates
    // cache and discovers `gw/live-coder`.
    auto make_timed_opts = [&]() {
      OpenOptions o = base_opts;
      o.cache_ttl = std::chrono::seconds{600};
      return o;
    };

    {
      auto cold_rt = ModelRuntime::Open(http, make_timed_opts());
      REQUIRE(cold_rt.has_value());
      const Status st = RunTaskSync(
          loop, cold_rt->Catalog().PrepareForExecution(ExecCatalogOptions{
                    .cold_probe_timeout = std::chrono::milliseconds{1500}}));
      REQUIRE(st.has_value());
      CHECK(requests == 1);
      CHECK(cold_rt->Catalog().DefaultModel() == "gw/live-coder");
      CHECK(cold_rt->Catalog().ResolveModel("gw/live-coder").has_value());
    }

    // 3. Warm disk cache: 0ms, 0 additional HTTP requests.
    {
      auto warm_rt = ModelRuntime::Open(http, make_timed_opts());
      REQUIRE(warm_rt.has_value());
      const Status st = RunTaskSync(
          loop, warm_rt->Catalog().PrepareForExecution(ExecCatalogOptions{
                    .cold_probe_timeout = std::chrono::milliseconds{1500}}));
      REQUIRE(st.has_value());
      CHECK(requests == 1);
      CHECK(warm_rt->Catalog().DefaultModel() == "gw/live-coder");
    }

    // 4. Stale cache: returns Ok() immediately without waiting, while kicking
    // off a non-blocking background If-None-Match -> 304 revalidation.
    {
      REQUIRE(TryWriteFileWithParents(
          pike::config::ModelCatalogCachePath(base_opts.state_dir),
          R"({"version":1,"providers":{"gw":{"endpoint_url":")" +
              server.BaseUrl() +
              R"(/v1/models","fetched_at_unix_sec":1000,"etag":"\"e1\"","models":[{"id":"live-coder","context_window":131072}]}}})"));
      return_304 = true;
      auto stale_rt = ModelRuntime::Open(http, make_timed_opts());
      REQUIRE(stale_rt.has_value());
      REQUIRE(stale_rt->Catalog().HasProviderCache("gw"));
      REQUIRE(stale_rt->Catalog().IsProviderCacheStale("gw"));

      int bg_updates = 0;
      auto sub = stale_rt->Catalog().SubscribeUpdated([&]() { ++bg_updates; });

      const Status st = RunTaskSync(
          loop, stale_rt->Catalog().PrepareForExecution(ExecCatalogOptions{
                    .cold_probe_timeout = std::chrono::milliseconds{1500}}));
      REQUIRE(st.has_value());
      // Returned immediately before the background HTTP round-trip completed;
      // pumping the EventLoop drives the background ETag 304 to completion.
      REQUIRE(pike::test::PumpUntil(
          loop, [&]() { return requests == 2 && bg_updates >= 1; },
          std::chrono::seconds{2}));
      CHECK(last_inm.find("\"e1\"") != std::string::npos);
      CHECK_FALSE(stale_rt->Catalog().IsProviderCacheStale("gw"));
    }

    // 5. Bounded cold probe timeout degrades gracefully to Ok() + diagnostic.
    {
      return_304 = false;
      slow_response = true;
      chunk_delay_ms = 500;
      // Clear cache file so it's a cold probe.
      std::error_code ec;
      std::filesystem::remove(
          pike::config::ModelCatalogCachePath(base_opts.state_dir), ec);

      auto slow_rt = ModelRuntime::Open(http, make_timed_opts());
      REQUIRE(slow_rt.has_value());
      const auto t0 = EventLoop::Now();
      const Status st = RunTaskSync(
          loop, slow_rt->Catalog().PrepareForExecution(ExecCatalogOptions{
                    .cold_probe_timeout = std::chrono::milliseconds{80}}));
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              EventLoop::Now() - t0);
      REQUIRE(st.has_value());
      CHECK(elapsed.count() < 400);
      const auto diags = slow_rt->Catalog().Diagnostics();
      CHECK(std::ranges::any_of(diags, [](const std::string& d) {
        return d.find("Timed out probing /models") != std::string::npos &&
               d.find("gw") != std::string::npos;
      }));
    }

    // 6. Caller CancelToken cancels cold probe and returns kCancelled.
    {
      slow_response = true;
      chunk_delay_ms = 500;
      std::error_code ec;
      std::filesystem::remove(
          pike::config::ModelCatalogCachePath(base_opts.state_dir), ec);

      auto cancel_rt = ModelRuntime::Open(http, make_timed_opts());
      REQUIRE(cancel_rt.has_value());
      CancelSource cs;
      const auto timer_id = loop.ScheduleTimerAfter(
          std::chrono::milliseconds{40}, [&cs]() { cs.Cancel(); });
      const Status st = RunTaskSync(
          loop, cancel_rt->Catalog().PrepareForExecution(
                    ExecCatalogOptions{.cold_probe_timeout =
                                           std::chrono::milliseconds{1500}},
                    cs.Token()));
      (void)loop.CancelTimer(timer_id);
      REQUIRE_FALSE(st.has_value());
      CHECK(st.error().code == ErrorCode::kCancelled);
    }

    // 7. Destroying ModelRuntime while a stale background ETag 304 is in flight
    // cancels cleanly without UAF.
    {
      slow_response = true;
      chunk_delay_ms = 300;
      REQUIRE(TryWriteFileWithParents(
          pike::config::ModelCatalogCachePath(base_opts.state_dir),
          R"({"version":1,"providers":{"gw":{"endpoint_url":")" +
              server.BaseUrl() +
              R"(/v1/models","fetched_at_unix_sec":1000,"etag":"\"e1\"","models":[{"id":"live-coder"}]}}})"));
      {
        auto doomed_rt = ModelRuntime::Open(http, make_timed_opts());
        REQUIRE(doomed_rt.has_value());
        const Status st = RunTaskSync(
            loop, doomed_rt->Catalog().PrepareForExecution(ExecCatalogOptions{
                      .cold_probe_timeout = std::chrono::milliseconds{1500}}));
        REQUIRE(st.has_value());
        // Destroy doomed_rt immediately while background refresh is in flight!
      }
      // Pump loop briefly to ensure no dangling callbacks fire.
      (void)pike::test::PumpUntil(
          loop, []() { return false; }, std::chrono::milliseconds{80});
    }
  }
}
