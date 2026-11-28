#include <doctest/doctest.h>

#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "pike/cli/ProviderCommand.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-provider-e2e-XXXXXX";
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

std::string ReadText(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.good()) {
    return {};
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

pike::test::RunResult RunPikeOnLoop(pike::EventLoop& loop,
                                    const std::vector<std::string>& args,
                                    const std::vector<std::string>& env,
                                    const std::string& cwd,
                                    std::string_view stdin_text = {}) {
  pike::ProcDriver driver{loop};
  std::vector<std::string> argv;
  argv.push_back(PIKE_E2E_PIKE_BIN);
  argv.insert(argv.end(), args.begin(), args.end());

  pike::ProcDriver::SpawnConfig cfg{};
  cfg.working_directory = cwd;
  cfg.stdin_pipe = !stdin_text.empty();
  cfg.env_unset = {"ANTHROPIC_API_KEY", "OPENAI_API_KEY",     "GEMINI_API_KEY",
                   "GOOGLE_API_KEY",    "OPENROUTER_API_KEY", "PIKE_PROVIDER",
                   "PIKE_MODEL",        "PIKE_OFFLINE",       "PIKE_MCP_CONFIG",
                   "ALL_PROXY",         "HTTP_PROXY",         "HTTPS_PROXY",
                   "all_proxy",         "http_proxy",         "https_proxy"};
  for (const std::string& entry : env) {
    if (const std::size_t eq = entry.find('='); eq != std::string::npos) {
      cfg.env_set.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
    }
  }
  cfg.deadline = pike::EventLoop::Now() + std::chrono::seconds{10};

  pike::test::RunResult res{};
  std::optional<pike::ProcDriver::Outcome> outcome;
  const pike::OpId done_op = loop.CreateOp();
  auto started = driver.Spawn(
      std::move(argv), std::move(cfg), {},
      [&](pike::OpId /*op*/, const pike::ProcDriver::Outcome& out) {
        outcome = out;
        loop.Complete(done_op);
      });
  REQUIRE(started.has_value());
  if (!stdin_text.empty()) {
    REQUIRE(driver.WriteStdin(*started, stdin_text).has_value());
    REQUIRE(driver.CloseStdin(*started).has_value());
  }
  REQUIRE(
      loop.RunUntil(done_op, pike::EventLoop::Now() + std::chrono::seconds{10})
          .has_value());
  REQUIRE(outcome.has_value());
  res.exit_code = outcome->exit_code;
  res.stdout_text = std::move(outcome->stdout_data);
  res.stderr_text = std::move(outcome->stderr_data);
  return res;
}

}  // namespace

TEST_CASE(
    "ProviderCommand E2E: pike provider list, add (--api-key-stdin, "
    "--allow-insecure-http, --api-key rejection), test, login, logout, and "
    "remove against LoopbackHttpServer") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string cfg_dir = dir.Path() + "/config";
  const std::string data_dir = dir.Path() + "/data";
  const std::string state_dir = dir.Path() + "/state";
  const std::vector<std::string> env = {
      "HOME=" + dir.Path(),           "PIKE_CONFIG_DIR=" + cfg_dir,
      "PIKE_DATA_DIR=" + data_dir,    "PIKE_STATE_DIR=" + state_dir,
      "PIKE_WORKSPACE=" + dir.Path(),
  };

  pike::EventLoop loop;
  std::string last_auth;
  bool fail_probe = false;

  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        last_auth.clear();
        const std::string req_str{req};
        std::string lower = req_str;
        std::transform(
            lower.begin(), lower.end(), lower.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (const auto pos = lower.find("authorization:");
            pos != std::string::npos) {
          const auto end = req_str.find("\r\n", pos);
          last_auth = req_str.substr(pos + 14, end - (pos + 14));
        }
        if (fail_probe) {
          return pike::testing::HttpResponseScript{
              .status = 401,
              .status_text = "Unauthorized",
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({"error":{"message":"bad token"}})"},
          };
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks = {R"({
              "data": [
                {"id": "gw-alpha", "context_window": 131072, "max_output_tokens": 16384},
                {"id": "gw-beta"}
              ]
            })"},
        };
      }};
  REQUIRE(server.ok());

  // 1. Initial `pike provider list` shows zero ready providers + inactive
  //    Provider Presets with missing-credential reasons.
  const auto initial_list =
      RunPikeOnLoop(loop, {"provider", "list"}, env, dir.Path());
  CHECK(initial_list.exit_code == 0);
  CHECK(initial_list.stdout_text.find("No ready providers configured") !=
        std::string::npos);
  CHECK(initial_list.stdout_text.find("anthropic") != std::string::npos);
  CHECK(initial_list.stdout_text.find("openai") != std::string::npos);
  CHECK(initial_list.stdout_text.find("gemini") != std::string::npos);
  CHECK(initial_list.stdout_text.find("openrouter") != std::string::npos);
  CHECK(initial_list.stdout_text.find("missing") != std::string::npos);

  // 2. Plaintext `--api-key <secret>` MUST be rejected explicitly.
  const auto rejected_key =
      RunPikeOnLoop(loop,
                    {"provider", "add", "bad_gw", "--url",
                     server.BaseUrl() + "/v1", "--api-key", "sk-leak"},
                    env, dir.Path());
  CHECK(rejected_key.exit_code == 2);
  CHECK(rejected_key.stderr_text.find("--api-key-stdin") != std::string::npos);

  // 3. Non-loopback plaintext `http://` rejected without --allow-insecure-http,
  //    and accepted with --allow-insecure-http + --api-key-env.
  const auto rejected_http = RunPikeOnLoop(
      loop,
      {"provider", "add", "lan_gw", "--url", "http://192.0.2.10:4000/v1",
       "--api-key-env", "LAN_GW_KEY"},
      env, dir.Path());
  CHECK(rejected_http.exit_code == 2);
  CHECK(rejected_http.stderr_text.find("--allow-insecure-http") !=
        std::string::npos);

  const auto allowed_http = RunPikeOnLoop(
      loop,
      {"provider", "add", "lan_gw", "--url", "http://192.0.2.10:4000/v1",
       "--api-key-env", "LAN_GW_KEY", "--allow-insecure-http"},
      env, dir.Path());
  CHECK(allowed_http.exit_code == 0);
  CHECK(allowed_http.stdout_text.find("Saved provider 'lan_gw'") !=
        std::string::npos);

  // 4. Add custom gateway with `--api-key-stdin` and `--default-model`: probes
  //    `/models` live, saves route to config.json (secret-free), saves key to
  //    0600 Provider Credential Store, and caches discovered models.
  const std::string secret = "sk-e2e-live-secret-42";
  const auto added = RunPikeOnLoop(
      loop,
      {"provider", "add", "local_gw", "--url", server.BaseUrl() + "/v1/",
       "--protocol", "openai_chat_completions", "--api-key-stdin",
       "--default-model", "gw-alpha"},
      env, dir.Path(), secret + "\n");
  CHECK(added.exit_code == 0);
  CHECK(added.stdout_text.find("HTTP 200") != std::string::npos);
  CHECK(added.stdout_text.find("gw-alpha") != std::string::npos);
  CHECK(added.stdout_text.find(secret) == std::string::npos);
  CHECK(last_auth.find("Bearer " + secret) != std::string::npos);

  const std::string cfg_text = ReadText(cfg_dir + "/config.json");
  CHECK(cfg_text.find("local_gw") != std::string::npos);
  CHECK(cfg_text.find("local_gw/gw-alpha") != std::string::npos);
  CHECK(cfg_text.find(secret) == std::string::npos);

  const std::string creds_path =
      pike::config::ProviderCredentialsPath(data_dir);
  struct stat st{};
  REQUIRE(::stat(creds_path.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
  CHECK(ReadText(creds_path).find(secret) != std::string::npos);

  // 5. `pike provider list` shows `local_gw` ready with `stored` auth, and
  //    `pike --list-models --offline` sees the newly probed models immediately!
  const auto list_ready =
      RunPikeOnLoop(loop, {"provider", "list"}, env, dir.Path());
  CHECK(list_ready.exit_code == 0);
  CHECK(list_ready.stdout_text.find("local_gw") != std::string::npos);
  CHECK(list_ready.stdout_text.find("ready") != std::string::npos);
  CHECK(list_ready.stdout_text.find("stored") != std::string::npos);

  const auto offline_models =
      RunPikeOnLoop(loop, {"--list-models", "--offline"}, env, dir.Path());
  CHECK(offline_models.exit_code == 0);
  CHECK(offline_models.stdout_text.find("gw-alpha") != std::string::npos);
  CHECK(offline_models.stdout_text.find("gw-beta") != std::string::npos);

  // 6. `pike provider test local_gw` reports HTTP 200, latency, count, samples;
  //    fails cleanly on HTTP 401.
  const auto test_ok =
      RunPikeOnLoop(loop, {"provider", "test", "local_gw"}, env, dir.Path());
  CHECK(test_ok.exit_code == 0);
  CHECK(test_ok.stdout_text.find("http_status: 200") != std::string::npos);
  CHECK(test_ok.stdout_text.find("latency:") != std::string::npos);
  CHECK(test_ok.stdout_text.find("models: 2") != std::string::npos);
  CHECK(test_ok.stdout_text.find("gw-alpha") != std::string::npos);

  fail_probe = true;
  const auto test_fail =
      RunPikeOnLoop(loop, {"provider", "test", "local_gw"}, env, dir.Path());
  CHECK(test_fail.exit_code == 1);
  CHECK(test_fail.stderr_text.find("401") != std::string::npos);
  fail_probe = false;

  // 7. `pike provider login` & `logout` work for a built-in Provider Preset.
  const auto preset_login =
      RunPikeOnLoop(loop, {"provider", "login", "openai", "--api-key-stdin"},
                    env, dir.Path(), "sk-openai-preset-token\n");
  CHECK(preset_login.exit_code == 0);
  CHECK(preset_login.stdout_text.find("sk-openai-preset-token") ==
        std::string::npos);

  const auto list_with_openai =
      RunPikeOnLoop(loop, {"provider", "list"}, env, dir.Path());
  CHECK(list_with_openai.exit_code == 0);
  CHECK(list_with_openai.stdout_text.find("openai") != std::string::npos);

  const auto preset_logout =
      RunPikeOnLoop(loop, {"provider", "logout", "openai"}, env, dir.Path());
  CHECK(preset_logout.exit_code == 0);
  CHECK(preset_logout.stdout_text.find("Removed stored API key") !=
        std::string::npos);

  // 8. `pike provider list --json` emits valid snake_case JSON, and preset
  //    `add <preset> --api-key-stdin` defaults URL/protocol cleanly.
  const auto list_json =
      RunPikeOnLoop(loop, {"provider", "list", "--json"}, env, dir.Path());
  CHECK(list_json.exit_code == 0);
  CHECK(list_json.stdout_text.find("\"auth_source\"") != std::string::npos);
  CHECK(list_json.stdout_text.find("\"is_preset\"") != std::string::npos);
  CHECK(list_json.stdout_text.find("\"local_gw\"") != std::string::npos);

  // Undocumented --skip-probe flag is rejected cleanly as an unknown option.
  const auto rejected_skip = RunPikeOnLoop(
      loop,
      {"provider", "add", "openrouter", "--api-key-stdin", "--skip-probe"}, env,
      dir.Path(), "sk-or-preset-key\n");
  CHECK(rejected_skip.exit_code == 2);
  CHECK(rejected_skip.stderr_text.find("unknown option '--skip-probe'") !=
        std::string::npos);

  auto offline_env = env;
  offline_env.push_back("PIKE_OFFLINE=1");
  const auto preset_add =
      RunPikeOnLoop(loop, {"provider", "add", "openrouter", "--api-key-stdin"},
                    offline_env, dir.Path(), "sk-or-preset-key\n");
  CHECK(preset_add.exit_code == 0);
  CHECK(preset_add.stdout_text.find("https://openrouter.ai/api/v1") !=
        std::string::npos);
  CHECK(preset_add.stdout_text.find("sk-or-preset-key") == std::string::npos);

  const auto preset_removed = RunPikeOnLoop(
      loop, {"provider", "remove", "openrouter"}, env, dir.Path());
  CHECK(preset_removed.exit_code == 0);
  CHECK(preset_removed.stdout_text.find("built-in preset remains available") !=
        std::string::npos);

  // 9. `pike provider remove` removes config entry and stored credential.
  const auto removed =
      RunPikeOnLoop(loop, {"provider", "remove", "local_gw"}, env, dir.Path());
  CHECK(removed.exit_code == 0);
  CHECK(removed.stdout_text.find("Removed provider 'local_gw'") !=
        std::string::npos);
  CHECK(ReadText(cfg_dir + "/config.json").find("local_gw") ==
        std::string::npos);
}

TEST_CASE(
    "ProviderCommand interactive add wizard supports custom gateway, live "
    "/models probe, default model selection, and non-loopback HTTP "
    "confirmation") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server{
      loop, [](std::string_view /*req*/) -> pike::testing::HttpResponseScript {
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"}},
            .chunks =
                {R"({"data":[{"id":"wizard-model-1"},{"id":"wizard-model-2"}]})"},
        };
      }};
  REQUIRE(server.ok());

  // Flow: 5 (custom) -> wiz_gw -> loopback URL -> Enter (default proto) ->
  // 2 (stored key) -> sk-wiz-secret -> 2 (select wizard-model-2 as default).
  const std::string wizard_input =
      "5\n"
      "wiz_gw\n" +
      server.BaseUrl() + "/v1\n" +
      "\n"
      "2\n"
      "sk-wiz-secret\n"
      "2\n";

  std::string out;
  std::string err;
  const std::array<std::string_view, 1> add_args{"add"};
  const int rc =
      pike::cli::RunProviderCommand(add_args,
                                    pike::cli::ProviderCommandOptions{
                                        .cwd = dir.Path(),
                                        .config_dir = dir.Path() + "/config",
                                        .data_dir = dir.Path() + "/data",
                                        .state_dir = dir.Path() + "/state",
                                        .stdin_text = wizard_input,
                                        .stdin_tty = true,
                                        .stdout_tty = false,
                                        .external_loop = &loop,
                                    },
                                    &out, &err);
  INFO("stdout=" << out << " stderr=" << err);
  CHECK(rc == 0);
  CHECK(err.empty());
  CHECK(out.find("HTTP 200") != std::string::npos);
  CHECK(out.find("wiz_gw/wizard-model-2") != std::string::npos);
  CHECK(out.find("sk-wiz-secret") == std::string::npos);
  CHECK(ReadText(dir.Path() + "/config/config.json").find("sk-wiz-secret") ==
        std::string::npos);

  // Declining non-loopback plaintext HTTP confirmation aborts cleanly.
  const std::string declined_http =
      "5\n"
      "bad_remote\n"
      "http://198.51.100.9:4000/v1\n"
      "n\n";
  std::string out2;
  std::string err2;
  const int rc2 =
      pike::cli::RunProviderCommand(add_args,
                                    pike::cli::ProviderCommandOptions{
                                        .cwd = dir.Path(),
                                        .config_dir = dir.Path() + "/config",
                                        .data_dir = dir.Path() + "/data",
                                        .state_dir = dir.Path() + "/state",
                                        .stdin_text = declined_http,
                                        .stdin_tty = true,
                                        .stdout_tty = false,
                                        .external_loop = &loop,
                                    },
                                    &out2, &err2);
  CHECK(rc2 == 1);
  CHECK(err2.find("aborted insecure HTTP") != std::string::npos);
  CHECK(ReadText(dir.Path() + "/config/config.json").find("bad_remote") ==
        std::string::npos);
}
