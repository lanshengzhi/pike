#include <doctest/doctest.h>

#include "LoopbackHttpServer.hpp"
#include "PikeE2ERunner.hpp"
#include "pike/cli/ListModelsCommand.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-models-e2e-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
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

bool WriteText(const std::string& path, std::string_view content) {
  std::error_code ec;
  const std::filesystem::path p{path};
  if (p.has_parent_path()) {
    std::filesystem::create_directories(p.parent_path(), ec);
    if (ec) {
      return false;
    }
  }
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.good()) {
    return false;
  }
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
  return ofs.good();
}

pike::test::RunResult RunPikeOnLoop(pike::EventLoop& loop,
                                    const std::vector<std::string>& args,
                                    const std::vector<std::string>& env,
                                    const std::string& cwd) {
  pike::ProcDriver driver{loop};
  std::vector<std::string> argv;
  argv.push_back(PIKE_E2E_PIKE_BIN);
  argv.insert(argv.end(), args.begin(), args.end());

  pike::ProcDriver::SpawnConfig cfg{};
  cfg.working_directory = cwd;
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
    "pike --list-models with zero ready providers prints actionable onboarding "
    "hint and --all lists inactive Provider Presets") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::vector<std::string> env = {
      "HOME=" + dir.Path(),
      "PIKE_CONFIG_DIR=" + dir.Path() + "/config",
      "PIKE_DATA_DIR=" + dir.Path() + "/data",
      "PIKE_STATE_DIR=" + dir.Path() + "/state",
      "PIKE_WORKSPACE=" + dir.Path(),
  };

  const auto empty = pike::test::RunPike({"--list-models"}, env, dir.Path());
  CHECK(empty.exit_code == 0);
  CHECK(empty.stderr_text.empty());
  CHECK(empty.stdout_text.find("pike provider add") != std::string::npos);
  // Zero hardcoded compiled-in vendor model IDs appear when uncredentialed.
  CHECK(empty.stdout_text.find("claude-sonnet-4-5") == std::string::npos);
  CHECK(empty.stdout_text.find("gpt-5.2-codex") == std::string::npos);
  CHECK(empty.stdout_text.find("gemini-2.5-pro") == std::string::npos);

  const auto with_all =
      pike::test::RunPike({"--list-models", "--all"}, env, dir.Path());
  CHECK(with_all.exit_code == 0);
  CHECK(with_all.stdout_text.find("Inactive providers") != std::string::npos);
  CHECK(with_all.stdout_text.find("anthropic") != std::string::npos);
  CHECK(with_all.stdout_text.find("ANTHROPIC_API_KEY") != std::string::npos);
  CHECK(with_all.stdout_text.find("openai") != std::string::npos);
  CHECK(with_all.stdout_text.find("OPENAI_API_KEY") != std::string::npos);
  CHECK(with_all.stdout_text.find("gemini") != std::string::npos);
  CHECK(with_all.stdout_text.find("openrouter") != std::string::npos);
}

TEST_CASE(
    "pike --list-models discovers live loopback /models with provenance, "
    "caches for --offline, revalidates with --refresh ETag 304, and degrades "
    "with stderr notice when unreachable") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string cfg_dir = dir.Path() + "/config";
  const std::string data_dir = dir.Path() + "/data";
  const std::string state_dir = dir.Path() + "/state";

  pike::EventLoop loop;
  int models_hits = 0;
  bool return_304 = false;
  bool return_503 = false;
  std::string last_if_none_match;

  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        ++models_hits;
        last_if_none_match.clear();
        const std::string req_str{req};
        std::string req_lower = req_str;
        std::transform(
            req_lower.begin(), req_lower.end(), req_lower.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (const auto pos = req_lower.find("if-none-match:");
            pos != std::string::npos) {
          const auto line_end = req_str.find("\r\n", pos);
          last_if_none_match = req_str.substr(pos + 14, line_end - (pos + 14));
        }
        if (return_503) {
          return pike::testing::HttpResponseScript{
              .status = 503,
              .status_text = "Service Unavailable",
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({"error":{"message":"gateway offline"}})"},
          };
        }
        if (return_304) {
          return pike::testing::HttpResponseScript{
              .status = 304,
              .status_text = "Not Modified",
              .headers = {{"ETag", "\"gw-v1\""}},
          };
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "application/json"},
                        {"ETag", "\"gw-v1\""}},
            .chunks = {R"({
              "data": [
                {
                  "id": "alpha-coder",
                  "name": "Alpha Coder",
                  "context_window": 131072,
                  "max_output_tokens": 16384,
                  "reasoning_levels": ["low", "high", "xhigh"],
                  "modalities": {"input": ["text", "image"]}
                },
                {
                  "id": "opaque-local"
                }
              ]
            })"},
        };
      }};
  REQUIRE(server.ok());

  REQUIRE(WriteText(
      cfg_dir + "/config.json",
      "{\"providers\":{\"local_gw\":{\"protocol\":\"openai_chat_completions\","
      "\"base_url\":\"" +
          server.BaseUrl() +
          "/v1\",\"models\":[{\"id\":\"declared-fast\",\"context_window\":"
          "65536,\"max_output_tokens\":8192}]}}}"));

  const std::vector<std::string> env = {
      "HOME=" + dir.Path(),           "PIKE_CONFIG_DIR=" + cfg_dir,
      "PIKE_DATA_DIR=" + data_dir,    "PIKE_STATE_DIR=" + state_dir,
      "PIKE_WORKSPACE=" + dir.Path(),
  };

  // 1. Live online `pike --list-models`: discovers remote models + declared
  // models, displays `source` column (`discovered`, `declared`) and `—` for
  // unknown limits on `opaque-local`.
  const auto online = RunPikeOnLoop(loop, {"--list-models"}, env, dir.Path());
  CHECK(online.exit_code == 0);
  CHECK(online.stderr_text.empty());
  CHECK(models_hits == 1);
  CHECK(online.stdout_text.find("source") != std::string::npos);
  CHECK(online.stdout_text.find("local_gw") != std::string::npos);
  CHECK(online.stdout_text.find("alpha-coder") != std::string::npos);
  CHECK(online.stdout_text.find("discovered") != std::string::npos);
  CHECK(online.stdout_text.find("declared-fast") != std::string::npos);
  CHECK(online.stdout_text.find("declared") != std::string::npos);
  CHECK(online.stdout_text.find("opaque-local") != std::string::npos);
  CHECK(online.stdout_text.find("—") != std::string::npos);

  // 2. `pike --list-models --offline`: zero network I/O, reads disk cache
  // (`cached`).
  const auto offline =
      RunPikeOnLoop(loop, {"--list-models", "--offline"}, env, dir.Path());
  CHECK(offline.exit_code == 0);
  CHECK(offline.stderr_text.empty());
  CHECK(models_hits == 1);
  CHECK(offline.stdout_text.find("alpha-coder") != std::string::npos);
  CHECK(offline.stdout_text.find("cached") != std::string::npos);

  // 3. Fuzzy search filter works against cached models.
  const auto filtered = RunPikeOnLoop(
      loop, {"--list-models", "alpha", "--offline"}, env, dir.Path());
  CHECK(filtered.exit_code == 0);
  CHECK(filtered.stdout_text.find("alpha-coder") != std::string::npos);
  CHECK(filtered.stdout_text.find("opaque-local") == std::string::npos);

  // 4. `--refresh` bypasses TTL, sends `If-None-Match: "gw-v1"`, and handles
  // 304 Not Modified cleanly.
  return_304 = true;
  const auto refreshed =
      RunPikeOnLoop(loop, {"--list-models", "--refresh"}, env, dir.Path());
  CHECK(refreshed.exit_code == 0);
  CHECK(refreshed.stderr_text.empty());
  CHECK(models_hits == 2);
  CHECK(last_if_none_match.find("\"gw-v1\"") != std::string::npos);
  CHECK(refreshed.stdout_text.find("alpha-coder") != std::string::npos);

  // 5. Unreachable upstream on `--refresh` falls back to cached models with a
  // clear stderr notice.
  return_304 = false;
  return_503 = true;
  const auto fallback =
      RunPikeOnLoop(loop, {"--list-models", "--refresh"}, env, dir.Path());
  CHECK(fallback.exit_code == 0);
  CHECK(models_hits == 3);
  CHECK(fallback.stderr_text.find("Warning:") != std::string::npos);
  CHECK(fallback.stderr_text.find("local_gw") != std::string::npos);
  CHECK(fallback.stdout_text.find("alpha-coder") != std::string::npos);
}

TEST_CASE(
    "Exec mode enforces zero-provider onboarding, unknown provider rejection, "
    "missing credential errors, and unknown context_window stderr warning") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string cfg_dir = dir.Path() + "/config";
  const std::string data_dir = dir.Path() + "/data";
  const std::string state_dir = dir.Path() + "/state";
  const std::vector<std::string> base_env = {
      "HOME=" + dir.Path(),           "PIKE_CONFIG_DIR=" + cfg_dir,
      "PIKE_DATA_DIR=" + data_dir,    "PIKE_STATE_DIR=" + state_dir,
      "PIKE_WORKSPACE=" + dir.Path(),
  };

  {
    auto env = base_env;
    env.push_back("PIKE_PROVIDER=nonexistent-provider");
    const auto unknown =
        pike::test::RunPike({"-p", "--no-session", "hi"}, env, dir.Path());
    CHECK(unknown.exit_code == 2);
    CHECK(unknown.stderr_text.find("nonexistent-provider") !=
          std::string::npos);
  }

  {
    auto env = base_env;
    env.push_back("PIKE_PROVIDER=openai");
    env.push_back("OPENAI_API_KEY=");
    const auto missing_key =
        pike::test::RunPike({"-p", "--no-session", "hi"}, env, dir.Path());
    CHECK(missing_key.exit_code != 0);
    CHECK(missing_key.stderr_text.find("OPENAI_API_KEY") != std::string::npos);
  }

  {
    const auto no_providers =
        pike::test::RunPike({"-p", "--no-session", "hi"}, base_env, dir.Path());
    CHECK(no_providers.exit_code != 0);
    CHECK(no_providers.stderr_text.find("pike provider add") !=
          std::string::npos);
  }

  // Headless `pike -p` against a loopback gateway serving an opaque model
  // (unknown context_window): cold probe runs, assistant replies, and stderr
  // surfaces the actionable compaction context_window warning.
  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        if (req.starts_with("GET ")) {
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({"data":[{"id":"opaque-exec-model"}]})"},
          };
        }
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                 "\"exec-ok\"},\"finish_reason\":\"stop\"}]}\n\n"
                 "data: [DONE]\n\n"},
        };
      }};
  REQUIRE(server.ok());
  REQUIRE(WriteText(
      cfg_dir + "/config.json",
      "{\"providers\":{\"local_gw\":{\"protocol\":\"openai_chat_completions\","
      "\"base_url\":\"" +
          server.BaseUrl() + "/v1\"}}}"));

  const auto exec_res = RunPikeOnLoop(
      loop, {"-p", "--no-session", "--no-mcp", "say hi"}, base_env, dir.Path());
  CHECK(exec_res.exit_code == 0);
  CHECK(exec_res.stdout_text.find("exec-ok") != std::string::npos);
  CHECK(exec_res.stderr_text.find("context_window") != std::string::npos);
  CHECK(exec_res.stderr_text.find("config.json") != std::string::npos);
}

TEST_CASE(
    "Cold pike -p probes /models before selecting bare CLI --model, "
    "config.json default_model, enabled_models, and --provider/--api-key") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string cfg_dir = dir.Path() + "/config";
  const std::string data_dir = dir.Path() + "/data";
  const std::string state_dir = dir.Path() + "/state";
  const std::string cache_file = state_dir + "/model-catalog-cache.json";

  const std::vector<std::string> base_env = {
      "HOME=" + dir.Path(),           "PIKE_CONFIG_DIR=" + cfg_dir,
      "PIKE_DATA_DIR=" + data_dir,    "PIKE_STATE_DIR=" + state_dir,
      "PIKE_WORKSPACE=" + dir.Path(),
  };

  std::string last_post_body;
  std::string last_auth_header;
  int models_hits = 0;
  pike::EventLoop loop;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view req) -> pike::testing::HttpResponseScript {
        {
          std::string req_lower{req};
          std::transform(req_lower.begin(), req_lower.end(), req_lower.begin(),
                         [](unsigned char c) {
                           return static_cast<char>(std::tolower(c));
                         });
          if (const auto pos = req_lower.find("authorization: ");
              pos != std::string::npos) {
            const auto end = req.find("\r\n", pos);
            last_auth_header =
                std::string{req.substr(pos + 15, end - (pos + 15))};
          }
        }
        if (req.starts_with("GET ")) {
          ++models_hits;
          return pike::testing::HttpResponseScript{
              .status = 200,
              .headers = {{"Content-Type", "application/json"}},
              .chunks = {R"({
                "data": [
                  {"id": "first-model", "context_window": 131072},
                  {"id": "bare-cli-model", "context_window": 131072},
                  {"id": "bare-default-model", "context_window": 131072},
                  {"id": "scoped-only-model", "context_window": 131072}
                ]
              })"},
          };
        }
        const std::size_t sep = req.find("\r\n\r\n");
        last_post_body = sep != std::string_view::npos
                             ? std::string{req.substr(sep + 4)}
                             : std::string{};
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                 "\"cold-ok\"},\"finish_reason\":\"stop\"}]}\n\n"
                 "data: [DONE]\n\n"},
        };
      }};
  REQUIRE(server.ok());

  // 1. Cold start (no cache) with bare discovered model via CLI --model +
  //    --provider + --api-key.
  REQUIRE(WriteText(
      cfg_dir + "/config.json",
      "{\"providers\":{\"local_gw\":{\"protocol\":\"openai_chat_completions\","
      "\"base_url\":\"" +
          server.BaseUrl() + "/v1\"}}}"));
  (void)std::remove(cache_file.c_str());

  const auto cli_bare = RunPikeOnLoop(
      loop,
      {"-p", "--no-session", "--no-mcp", "--provider", "local_gw", "--api-key",
       "sk-cli-override-key", "--model", "bare-cli-model", "hi"},
      base_env, dir.Path());
  CHECK(cli_bare.exit_code == 0);
  CHECK(cli_bare.stdout_text.find("cold-ok") != std::string::npos);
  CHECK(models_hits == 1);
  CHECK(last_post_body.find("\"bare-cli-model\"") != std::string::npos);
  CHECK(last_auth_header == "Bearer sk-cli-override-key");

  // 2. Cold start (no cache) with bare discovered model via config.json
  //    default_model.
  REQUIRE(WriteText(
      cfg_dir + "/config.json",
      "{\"default_model\":\"bare-default-model\",\"providers\":{\"local_gw\":{"
      "\"protocol\":\"openai_chat_completions\",\"base_url\":\"" +
          server.BaseUrl() + "/v1\"}}}"));
  (void)std::remove(cache_file.c_str());
  last_post_body.clear();

  const auto cfg_default = RunPikeOnLoop(
      loop, {"-p", "--no-session", "--no-mcp", "hi"}, base_env, dir.Path());
  CHECK(cfg_default.exit_code == 0);
  CHECK(cfg_default.stdout_text.find("cold-ok") != std::string::npos);
  CHECK(models_hits == 2);
  CHECK(last_post_body.find("\"bare-default-model\"") != std::string::npos);

  // 3. Cold start (no cache) honoring config.json enabled_models scope.
  REQUIRE(WriteText(
      cfg_dir + "/config.json",
      "{\"enabled_models\":[\"local_gw/scoped-only-model\"],\"providers\":{"
      "\"local_gw\":{\"protocol\":\"openai_chat_completions\",\"base_url\":\"" +
          server.BaseUrl() + "/v1\"}}}"));
  (void)std::remove(cache_file.c_str());
  last_post_body.clear();

  const auto cfg_scoped = RunPikeOnLoop(
      loop, {"-p", "--no-session", "--no-mcp", "hi"}, base_env, dir.Path());
  CHECK(cfg_scoped.exit_code == 0);
  CHECK(cfg_scoped.stdout_text.find("cold-ok") != std::string::npos);
  CHECK(models_hits == 3);
  CHECK(last_post_body.find("\"scoped-only-model\"") != std::string::npos);

  // 4. `--api-key` paired with `--models <provider>/*` resolves target provider
  //    from the scoped pattern without requiring `--provider` or `--model`.
  REQUIRE(WriteText(
      cfg_dir + "/config.json",
      "{\"providers\":{\"local_gw\":{\"protocol\":\"openai_chat_completions\","
      "\"base_url\":\"" +
          server.BaseUrl() + "/v1\"}}}"));
  (void)std::remove(cache_file.c_str());
  last_post_body.clear();
  last_auth_header.clear();

  const auto cli_models_key = RunPikeOnLoop(
      loop,
      {"-p", "--no-session", "--no-mcp", "--models",
       "local_gw/scoped-only-model", "--api-key", "sk-scoped-cli-key", "hi"},
      base_env, dir.Path());
  CHECK(cli_models_key.exit_code == 0);
  CHECK(cli_models_key.stdout_text.find("cold-ok") != std::string::npos);
  CHECK(last_auth_header == "Bearer sk-scoped-cli-key");
}
