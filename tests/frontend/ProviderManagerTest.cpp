#include <doctest/doctest.h>

#include "LoopbackHttpServer.hpp"
#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/ProviderCredentialStore.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/DaemonServer.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/ProviderManager.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/EventLoop.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-provider-mgr-XXXXXX";
    if (char* made = ::mkdtemp(tmpl); made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

class ScopedEnvVar {
 public:
  ScopedEnvVar(std::string name, std::optional<std::string> value)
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
  ~ScopedEnvVar() {
    if (prev_.has_value()) {
      ::setenv(name_.c_str(), prev_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnvVar(const ScopedEnvVar&) = delete;
  ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

 private:
  std::string name_;
  std::optional<std::string> prev_{};
};

std::string ReadFile(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.good()) {
    return {};
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

pike::frontend::ProviderManagerPaths MakePaths(const TempDir& dir) {
  return pike::frontend::ProviderManagerPaths{
      .cwd = dir.Path(),
      .config_dir = dir.Path() + "/config",
      .data_dir = dir.Path() + "/data",
      .state_dir = dir.Path() + "/state",
  };
}

}  // namespace

TEST_CASE(
    "ProviderManager validates URLs, enforces non-loopback http guard, and "
    "infers default protocols") {
  using pike::ai::ProviderProtocol;
  using pike::frontend::ProviderManager;

  SUBCASE("normalizes whitespace, scheme case, and trailing slashes") {
    auto res = ProviderManager::ValidateAndNormalizeUrl(
        "  HTTPS://gateway.example.com/v1///  ");
    REQUIRE(res.has_value());
    CHECK(res->normalized_url == "https://gateway.example.com/v1");
    CHECK_FALSE(res->is_loopback);
    CHECK_FALSE(res->is_insecure_http);
  }

  SUBCASE("permits plaintext http on loopback hosts seamlessly") {
    for (std::string_view url :
         {"http://localhost:4000/v1/", "http://127.0.0.1:8080/v1",
          "http://[::1]:11434/v1/"}) {
      auto res = ProviderManager::ValidateAndNormalizeUrl(url);
      REQUIRE(res.has_value());
      CHECK(res->is_loopback);
      CHECK_FALSE(res->is_insecure_http);
    }
  }

  SUBCASE("rejects non-loopback plaintext http unless explicitly opted in") {
    auto blocked = ProviderManager::ValidateAndNormalizeUrl(
        "http://192.168.1.50:4000/v1", /*allow_insecure_http=*/false);
    CHECK_FALSE(blocked.has_value());
    CHECK(blocked.error().message.find("--allow-insecure-http") !=
          std::string::npos);

    // Spoofed localhost subdomain must NOT pass as loopback.
    auto spoofed = ProviderManager::ValidateAndNormalizeUrl(
        "http://localhost.evil.test/v1", /*allow_insecure_http=*/false);
    CHECK_FALSE(spoofed.has_value());

    auto opted_in = ProviderManager::ValidateAndNormalizeUrl(
        "http://192.168.1.50:4000/v1/", /*allow_insecure_http=*/true);
    REQUIRE(opted_in.has_value());
    CHECK(opted_in->normalized_url == "http://192.168.1.50:4000/v1");
    CHECK_FALSE(opted_in->is_loopback);
    CHECK(opted_in->is_insecure_http);
  }

  SUBCASE("rejects invalid schemes and empty hosts") {
    CHECK_FALSE(ProviderManager::ValidateAndNormalizeUrl("ftp://example.com/v1")
                    .has_value());
    CHECK_FALSE(
        ProviderManager::ValidateAndNormalizeUrl("https://").has_value());
    CHECK_FALSE(
        ProviderManager::ValidateAndNormalizeUrl("not-a-url").has_value());
  }

  SUBCASE("infers default protocol from preset or URL") {
    CHECK(ProviderManager::InferDefaultProtocol("anthropic",
                                                "https://api.anthropic.com") ==
          ProviderProtocol::kAnthropicMessages);
    CHECK(ProviderManager::InferDefaultProtocol("openai",
                                                "https://api.openai.com") ==
          ProviderProtocol::kOpenAiResponses);
    CHECK(ProviderManager::InferDefaultProtocol(
              "gemini", "https://generativelanguage.googleapis.com") ==
          ProviderProtocol::kGeminiGenerateContent);
    CHECK(ProviderManager::InferDefaultProtocol(
              "openrouter", "https://openrouter.ai/api/v1") ==
          ProviderProtocol::kOpenAiChatCompletions);
    CHECK(ProviderManager::InferDefaultProtocol("local_gw",
                                                "http://127.0.0.1:4000/v1") ==
          ProviderProtocol::kOpenAiChatCompletions);
    CHECK(ProviderManager::InferDefaultProtocol(
              "custom", "https://llm.internal.example") ==
          ProviderProtocol::kOpenAiChatCompletions);
  }
}

TEST_CASE(
    "ProviderManager lists presets, persists config secret-free and keys in "
    "0600 store, and handles login/logout/remove") {
  using pike::ai::ProviderAuthSource;
  using pike::ai::ProviderProtocol;
  using pike::frontend::AddProviderRequest;
  using pike::frontend::ProviderAuthMode;
  using pike::frontend::ProviderManager;

  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  ScopedEnvVar clear_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnvVar clear_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnvVar clear_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnvVar clear_goo{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnvVar clear_or{"OPENROUTER_API_KEY", std::nullopt};

  const auto paths = MakePaths(dir);
  ProviderManager mgr{paths};

  // Initially all 4 Provider Presets appear as unready with missing reasons.
  auto initial = mgr.ListProviders();
  REQUIRE(initial.has_value());
  REQUIRE(initial->providers.size() == 4);
  for (const auto& st : initial->providers) {
    CHECK(st.is_preset);
    CHECK_FALSE(st.ready);
    CHECK(st.auth_source == ProviderAuthSource::kMissing);
    CHECK_FALSE(st.missing_reason.empty());
  }

  // Add a custom HTTPS gateway with stored API key and default_model.
  const std::string secret_token = "sk-super-secret-gw-token-999";
  auto added = mgr.AddProvider(AddProviderRequest{
      .name = "my_gw",
      .base_url = "https://gw.example.test/v1/",
      .auth_mode = ProviderAuthMode::kStoredKey,
      .api_key = secret_token,
      .default_model = "coder-xl",
  });
  REQUIRE(added.has_value());
  CHECK(added->name == "my_gw");
  CHECK(added->protocol == ProviderProtocol::kOpenAiChatCompletions);
  CHECK(added->base_url == "https://gw.example.test/v1");
  CHECK(added->credential_saved);
  CHECK(added->default_model == std::optional<std::string>{"my_gw/coder-xl"});

  // config.json must NEVER contain the secret token!
  const std::string cfg_text = ReadFile(paths.config_dir + "/config.json");
  CHECK_FALSE(cfg_text.empty());
  CHECK(cfg_text.find("my_gw") != std::string::npos);
  CHECK(cfg_text.find("https://gw.example.test/v1") != std::string::npos);
  CHECK(cfg_text.find("my_gw/coder-xl") != std::string::npos);
  CHECK(cfg_text.find(secret_token) == std::string::npos);

  // provider-credentials.json must exist with strict 0600 permissions.
  const std::string creds_path =
      pike::config::ProviderCredentialsPath(paths.data_dir);
  struct stat st{};
  REQUIRE(::stat(creds_path.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
  const std::string creds_text = ReadFile(creds_path);
  CHECK(creds_text.find(secret_token) != std::string::npos);

  // Listing now reports `my_gw` as ready with auth_source == stored.
  auto after_add = mgr.ListProviders();
  REQUIRE(after_add.has_value());
  CHECK(after_add->default_model ==
        std::optional<std::string>{"my_gw/coder-xl"});
  auto it_gw =
      std::find_if(after_add->providers.begin(), after_add->providers.end(),
                   [](const auto& p) { return p.name == "my_gw"; });
  REQUIRE(it_gw != after_add->providers.end());
  CHECK(it_gw->ready);
  CHECK(it_gw->configured);
  CHECK_FALSE(it_gw->is_preset);
  CHECK(it_gw->auth_source == ProviderAuthSource::kStored);

  // Login & logout on a built-in Provider Preset (`openai`).
  REQUIRE(mgr.LoginProvider("openai", "sk-openai-stored-123").has_value());
  auto after_login = mgr.ListProviders();
  REQUIRE(after_login.has_value());
  auto it_oai =
      std::find_if(after_login->providers.begin(), after_login->providers.end(),
                   [](const auto& p) { return p.name == "openai"; });
  REQUIRE(it_oai != after_login->providers.end());
  CHECK(it_oai->is_preset);
  CHECK(it_oai->ready);
  CHECK(it_oai->auth_source == ProviderAuthSource::kStored);

  auto logged_out = mgr.LogoutProvider("openai");
  REQUIRE(logged_out.has_value());
  CHECK(*logged_out);
  auto logged_out_again = mgr.LogoutProvider("openai");
  REQUIRE(logged_out_again.has_value());
  CHECK_FALSE(*logged_out_again);

  // Removing `my_gw` clears config entry, stored credential, and default_model.
  auto removed = mgr.RemoveProvider("my_gw");
  REQUIRE(removed.has_value());
  CHECK(removed->removed_config);
  CHECK(removed->removed_credential);
  CHECK_FALSE(removed->is_preset);

  const auto loaded = pike::config::LoadSettings(paths.cwd, paths.config_dir,
                                                 /*project_trusted=*/false);
  CHECK_FALSE(loaded.user.providers.contains("my_gw"));
  CHECK_FALSE(loaded.user.default_model.has_value());

  const pike::config::ProviderCredentialStore store{paths.data_dir};
  auto has_gw = store.Has("my_gw");
  REQUIRE(has_gw.has_value());
  CHECK_FALSE(*has_gw);
}

TEST_CASE(
    "ProviderManager probes /models live, reports status/latency/samples, "
    "persists catalog cache, and tests saved providers with stored auth") {
  using pike::ai::ProviderProtocol;
  using pike::frontend::AddProviderRequest;
  using pike::frontend::ProviderAuthMode;
  using pike::frontend::ProviderManager;
  using pike::frontend::ProviderProbeRequest;

  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const auto paths = MakePaths(dir);
  ProviderManager mgr{paths};

  pike::EventLoop loop;
  std::string last_auth_header;
  bool return_401 = false;

  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        last_auth_header.clear();
        const std::string req_str{req};
        std::string lower = req_str;
        std::transform(
            lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (const auto pos = lower.find("authorization:");
            pos != std::string::npos) {
          const auto end = req_str.find("\r\n", pos);
          last_auth_header = req_str.substr(pos + 14, end - (pos + 14));
        }
        if (return_401) {
          return pike::testing::HttpResponseScript{
              .status = 401,
              .status_text = "Unauthorized",
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({"error":{"message":"invalid key"}})"},
          };
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"},
                        {"ETag", "\"probe-v1\""}},
            .chunks = {R"({
              "data": [
                {"id": "gw-model-1", "context_window": 128000},
                {"id": "gw-model-2"},
                {"id": "gw-model-3"},
                {"id": "gw-model-4"},
                {"id": "gw-model-5"},
                {"id": "gw-model-6"}
              ]
            })"},
        };
      }};
  REQUIRE(server.ok());

  // 1. Direct candidate probe reports HTTP 200, latency, count=6, 5 samples,
  //    and writes `model-catalog-cache.json`.
  auto probe = mgr.ProbeProvider(
      ProviderProbeRequest{
          .name = "local_gw",
          .protocol = ProviderProtocol::kOpenAiChatCompletions,
          .base_url = server.BaseUrl() + "/v1",
          .api_key = "sk-probe-token",
          .save_cache = true,
      },
      &loop);
  REQUIRE(probe.has_value());
  CHECK(probe->ok);
  CHECK(probe->http_status == 200);
  CHECK(probe->latency_ms >= 0);
  CHECK(probe->model_count == 6);
  REQUIRE(probe->sample_model_ids.size() == 5);
  CHECK(probe->sample_model_ids.front() == "gw-model-1");
  CHECK(last_auth_header.find("Bearer sk-probe-token") != std::string::npos);

  const std::string cache_text =
      ReadFile(pike::config::ModelCatalogCachePath(paths.state_dir));
  CHECK(cache_text.find("gw-model-1") != std::string::npos);

  // 2. Save provider with stored key and test it via TestProvider().
  REQUIRE(
      mgr.AddProvider(AddProviderRequest{
                          .name = "local_gw",
                          .base_url = server.BaseUrl() + "/v1",
                          .protocol = ProviderProtocol::kOpenAiChatCompletions,
                          .auth_mode = ProviderAuthMode::kStoredKey,
                          .api_key = "sk-saved-token",
                      })
          .has_value());
  auto tested = mgr.TestProvider("local_gw", &loop);
  REQUIRE(tested.has_value());
  CHECK(tested->ok);
  CHECK(tested->http_status == 200);
  CHECK(tested->model_count == 6);
  CHECK(last_auth_header.find("Bearer sk-saved-token") != std::string::npos);

  // 3. HTTP 401 returns ok=false with http_status=401 and diagnostic message.
  return_401 = true;
  auto failed = mgr.TestProvider("local_gw", &loop);
  REQUIRE(failed.has_value());
  CHECK_FALSE(failed->ok);
  CHECK(failed->http_status == 401);
  CHECK(failed->error_message.find("401") != std::string::npos);

  // 4. Non-loopback plaintext http:// is rejected before any network call.
  auto blocked = mgr.ProbeProvider(
      ProviderProbeRequest{
          .name = "remote_bad",
          .base_url = "http://10.20.30.40:4000/v1",
          .api_key = "sk-x",
          .allow_insecure_http = false,
      },
      &loop);
  CHECK_FALSE(blocked.has_value());
  CHECK(blocked.error().message.find("--allow-insecure-http") !=
        std::string::npos);
}

TEST_CASE(
    "ProviderManager hot-reloads active ModelRouter and catalog through "
    "FrontendRuntime and SessionChannel in both in-process and Workspace "
    "Daemon modes") {
  using pike::ai::ProviderAuthSource;
  using pike::ai::ProviderProtocol;
  using pike::frontend::AddProviderRequest;
  using pike::frontend::DaemonServer;
  using pike::frontend::FrontendRuntime;
  using pike::frontend::ProviderAuthMode;
  using pike::frontend::ProviderManager;
  using pike::frontend::SessionChannel;

  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const auto paths = MakePaths(dir);

  ScopedEnvVar env_provider{"PIKE_PROVIDER", std::nullopt};
  ScopedEnvVar env_ant{"ANTHROPIC_API_KEY", std::nullopt};
  ScopedEnvVar env_oai{"OPENAI_API_KEY", std::nullopt};
  ScopedEnvVar env_gem{"GEMINI_API_KEY", std::nullopt};
  ScopedEnvVar env_goo{"GOOGLE_API_KEY", std::nullopt};
  ScopedEnvVar env_or{"OPENROUTER_API_KEY", std::nullopt};
  ScopedEnvVar env_cfg{"PIKE_CONFIG_DIR", paths.config_dir};
  ScopedEnvVar env_data{"PIKE_DATA_DIR", paths.data_dir};
  ScopedEnvVar env_state{"PIKE_STATE_DIR", paths.state_dir};

  FrontendRuntime::Options rt_opts{};
  rt_opts.session.mode = pike::session::SessionOpenSpec::Mode::kInMemory;
  rt_opts.session.cwd = dir.Path();
  rt_opts.resources.cwd = dir.Path();
  rt_opts.resources.config_dir = paths.config_dir;
  rt_opts.tools.no_mcp = true;

  auto runtime = FrontendRuntime::Open(std::move(rt_opts));
  REQUIRE(runtime.has_value());
  pike::EventLoop& loop = (*runtime)->Loop();

  // Cold start: zero ready providers, empty catalog.
  CHECK((*runtime)->AvailableModels().empty());
  auto in_proc = SessionChannel::CreateInProcess(**runtime);
  CHECK(in_proc->AvailableModels().empty());
  REQUIRE(in_proc->ProviderStatuses().size() == 4);

  // Start a loopback gateway serving live `/models` on the SAME EventLoop.
  pike::testing::LoopbackHttpServer server{
      loop, [](std::string_view /*req*/) -> pike::testing::HttpResponseScript {
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks =
                {R"({"data":[{"id":"hot-model-alpha","context_window":131072}]})"},
        };
      }};
  REQUIRE(server.ok());

  // Start a Workspace Daemon over the same FrontendRuntime and connect two
  // remote SessionChannel clients.
  const std::string sock_path = dir.Path() + "/daemon.sock";
  auto daemon = DaemonServer::Start(
      **runtime, DaemonServer::Config{.socket_path = sock_path});
  REQUIRE(daemon.has_value());

  pike::session::SessionOpenSpec spec{};
  spec.mode = pike::session::SessionOpenSpec::Mode::kNew;
  spec.cwd = dir.Path();
  auto remote1 = SessionChannel::ConnectUnixSocket(loop, sock_path, spec);
  REQUIRE(remote1.has_value());
  auto remote2 = SessionChannel::ConnectUnixSocket(loop, sock_path, spec);
  REQUIRE(remote2.has_value());
  CHECK((*remote1)->AvailableModels().empty());
  CHECK((*remote2)->AvailableModels().empty());
  CHECK((*remote1)->ProviderStatuses().size() == 4);

  bool remote2_notified = false;
  auto cat_sub = (*remote2)->SubscribeCatalogUpdated(
      [&remote2_notified]() { remote2_notified = true; });

  // Persist a new loopback gateway via ProviderManager and hot-reload through
  // remote1 (`refresh_catalog = true`) without restarting the daemon!
  ProviderManager mgr{paths};
  REQUIRE(
      mgr.AddProvider(AddProviderRequest{
                          .name = "live_gw",
                          .base_url = server.BaseUrl() + "/v1",
                          .protocol = ProviderProtocol::kOpenAiChatCompletions,
                          .auth_mode = ProviderAuthMode::kNoAuth,
                          .default_model = "hot-model-alpha",
                      })
          .has_value());

  std::optional<pike::Result<SessionChannel::ProviderReloadResult>> reload_res;
  pike::AsyncOp reload_op = (*remote1)->ReloadProviders(
      [&reload_res](pike::Result<SessionChannel::ProviderReloadResult> res) {
        reload_res = std::move(res);
      },
      /*refresh_catalog=*/true);
  REQUIRE(loop.RunUntil(reload_op.op,
                        pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  REQUIRE(reload_res.has_value());
  REQUIRE(reload_res->has_value());
  REQUIRE((*remote1)->AvailableModels().size() == 1);
  CHECK((*remote1)->AvailableModels().front().provider == "live_gw");
  CHECK((*remote1)->AvailableModels().front().id == "hot-model-alpha");

  auto has_ready_live_gw =
      [](const std::vector<pike::ai::ProviderStatus>& statuses) {
        for (const auto& st : statuses) {
          if (st.name == "live_gw" && st.ready &&
              st.auth_source == ProviderAuthSource::kLoopback) {
            return true;
          }
        }
        return false;
      };
  CHECK(has_ready_live_gw((*remote1)->ProviderStatuses()));

  // Pump briefly so remote2 receives the unsolicited daemon broadcast!
  const auto deadline = pike::EventLoop::Now() + std::chrono::seconds{2};
  while (!remote2_notified && pike::EventLoop::Now() < deadline) {
    const pike::OpId tick = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                  [&loop, tick]() { loop.Complete(tick); });
    REQUIRE(loop.RunUntil(tick, deadline).has_value());
  }
  CHECK(remote2_notified);
  REQUIRE((*remote2)->AvailableModels().size() == 1);
  CHECK((*remote2)->AvailableModels().front().id == "hot-model-alpha");
  CHECK(has_ready_live_gw((*remote2)->ProviderStatuses()));

  // Also verify in-process SessionChannel hot-reload picks up provider removal!
  REQUIRE(mgr.RemoveProvider("live_gw").has_value());
  std::optional<pike::Result<SessionChannel::ProviderReloadResult>> in_proc_res;
  pike::AsyncOp in_proc_op = in_proc->ReloadProviders(
      [&in_proc_res](pike::Result<SessionChannel::ProviderReloadResult> res) {
        in_proc_res = std::move(res);
      },
      /*refresh_catalog=*/false);
  if (!in_proc_res.has_value() && in_proc_op.op != 0) {
    REQUIRE(loop.RunUntil(in_proc_op.op,
                          pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
  }
  REQUIRE(in_proc_res.has_value());
  REQUIRE(in_proc_res->has_value());
  CHECK(in_proc->AvailableModels().empty());
  CHECK_FALSE(has_ready_live_gw(in_proc->ProviderStatuses()));

  cat_sub.Reset();
  (*remote1)->Disconnect();
  (*remote2)->Disconnect();
  (*daemon)->Stop();
}

TEST_CASE(
    "ProviderManager removes stale stored credential when re-adding with "
    "kNoAuth or kEnvVar") {
  using pike::ai::ProviderAuthSource;
  using pike::ai::ProviderProtocol;
  using pike::frontend::AddProviderRequest;
  using pike::frontend::ProviderAuthMode;
  using pike::frontend::ProviderManager;

  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const auto paths = MakePaths(dir);
  const ProviderManager mgr{paths};

  std::string last_auth_header;
  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        last_auth_header.clear();
        const std::string req_str{req};
        std::string lower = req_str;
        std::transform(
            lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (const auto pos = lower.find("authorization:");
            pos != std::string::npos) {
          const auto end = req_str.find("\r\n", pos);
          last_auth_header = req_str.substr(pos, end - pos);
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks = {R"({"data":[{"id":"local-m1"}]})"},
        };
      }};
  REQUIRE(server.ok());

  // 1. Save loopback route with a stored API key.
  REQUIRE(
      mgr.AddProvider(AddProviderRequest{
                          .name = "local_gw",
                          .base_url = server.BaseUrl() + "/v1",
                          .protocol = ProviderProtocol::kOpenAiChatCompletions,
                          .auth_mode = ProviderAuthMode::kStoredKey,
                          .api_key = "sk-old-loopback-secret",
                      })
          .has_value());

  const pike::config::ProviderCredentialStore store{paths.data_dir};
  CHECK(store.Has("local_gw").value_or(false));
  const auto list1 = mgr.ListProviders();
  REQUIRE(list1.has_value());
  bool saw_stored = false;
  for (const auto& st : list1->providers) {
    if (st.name == "local_gw") {
      saw_stored = true;
      CHECK(st.has_stored_key);
      CHECK(st.auth_source == ProviderAuthSource::kStored);
    }
  }
  CHECK(saw_stored);

  // 2. Re-add the same route with kNoAuth -> stored key must be removed and
  //    subsequent requests must NOT send the old secret.
  REQUIRE(
      mgr.AddProvider(AddProviderRequest{
                          .name = "local_gw",
                          .base_url = server.BaseUrl() + "/v1",
                          .protocol = ProviderProtocol::kOpenAiChatCompletions,
                          .auth_mode = ProviderAuthMode::kNoAuth,
                      })
          .has_value());
  CHECK_FALSE(store.Has("local_gw").value_or(true));

  const auto list2 = mgr.ListProviders();
  REQUIRE(list2.has_value());
  for (const auto& st : list2->providers) {
    if (st.name == "local_gw") {
      CHECK_FALSE(st.has_stored_key);
      CHECK(st.auth_source == ProviderAuthSource::kLoopback);
    }
  }

  const auto tested = mgr.TestProvider("local_gw", &loop);
  REQUIRE(tested.has_value());
  CHECK(tested->ok);
  CHECK(last_auth_header.empty());

  // 3. Re-add with stored key, then switch to kEnvVar -> stored key removed.
  REQUIRE(
      mgr.AddProvider(AddProviderRequest{
                          .name = "local_gw",
                          .base_url = server.BaseUrl() + "/v1",
                          .protocol = ProviderProtocol::kOpenAiChatCompletions,
                          .auth_mode = ProviderAuthMode::kStoredKey,
                          .api_key = "sk-second-secret",
                      })
          .has_value());
  CHECK(store.Has("local_gw").value_or(false));
  REQUIRE(
      mgr.AddProvider(AddProviderRequest{
                          .name = "local_gw",
                          .base_url = server.BaseUrl() + "/v1",
                          .protocol = ProviderProtocol::kOpenAiChatCompletions,
                          .auth_mode = ProviderAuthMode::kEnvVar,
                          .api_key_env = "LOCAL_GW_SWITCHED_KEY",
                      })
          .has_value());
  CHECK_FALSE(store.Has("local_gw").value_or(true));
}

TEST_CASE(
    "ProviderManager respects saved ProjectTrust for .pike/config.json "
    "routes") {
  using pike::config::ProjectTrustStore;
  using pike::config::TrustDecision;
  using pike::frontend::ProviderManager;

  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const auto paths = MakePaths(dir);
  const ProviderManager mgr{paths};

  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server{
      loop, [](std::string_view /*req*/) -> pike::testing::HttpResponseScript {
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks = {R"({"data":[{"id":"proj-model-1"}]})"},
        };
      }};
  REQUIRE(server.ok());

  std::error_code ec;
  std::filesystem::create_directories(dir.Path() + "/.pike", ec);
  REQUIRE_FALSE(ec);
  {
    std::ofstream ofs(dir.Path() + "/.pike/config.json", std::ios::binary);
    REQUIRE(ofs.good());
    ofs << R"({"providers":{"proj_gw":{"protocol":"openai_chat_completions","base_url":")"
        << server.BaseUrl() << R"(/v1"}}})";
  }

  auto has_proj_gw = [](const pike::frontend::ProviderListReport& rep) {
    return std::any_of(rep.providers.begin(), rep.providers.end(),
                       [](const pike::ai::ProviderStatus& st) {
                         return st.name == "proj_gw";
                       });
  };

  // Untrusted workspace: .pike/config.json route is NOT visible.
  const auto untrusted_list = mgr.ListProviders();
  REQUIRE(untrusted_list.has_value());
  CHECK_FALSE(has_proj_gw(*untrusted_list));
  CHECK_FALSE(mgr.LoginProvider("proj_gw", "sk-proj").has_value());

  // Trust workspace in <config_dir>/trust.json -> route becomes visible across
  // ListProviders, TestProvider, and LoginProvider.
  const ProjectTrustStore trust_store{paths.config_dir};
  REQUIRE(trust_store.Set(paths.cwd, TrustDecision::kTrusted).has_value());

  const auto trusted_list = mgr.ListProviders();
  REQUIRE(trusted_list.has_value());
  CHECK(has_proj_gw(*trusted_list));

  const auto tested = mgr.TestProvider("proj_gw", &loop);
  REQUIRE(tested.has_value());
  CHECK(tested->ok);
  CHECK(tested->model_count == 1);

  CHECK(mgr.LoginProvider("proj_gw", "sk-proj-token").has_value());
}
