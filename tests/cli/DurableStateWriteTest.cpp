#include "McpHttpFixtures.hpp"
#include "TestLauncher.hpp"
#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::test::CheckDirectoryHasPersistedFileWithoutTempArtifacts;
using pike::test::ReadFileOrEmpty;
using pike::test::TempDir;
using pike::test::TestLauncherBin;
using pike::test::TryWriteFile;
using pike::testing::FakeMcpHttpServer;
using pike::testing::FakeOAuthTokenServer;
using pike::testing::FormValue;
using pike::testing::ParseFormBody;
using pike::testing::UrlQueryParam;

#if defined(__linux__) && defined(__NR_fsync) && \
    (defined(__x86_64__) || defined(__aarch64__))
constexpr bool kDenyFsyncSupported = true;
#else
constexpr bool kDenyFsyncSupported = false;
#endif

struct IsolatedEnv {
  TempDir root;
  std::string ws{root.Path() + "/ws"};
  std::string home{root.Path() + "/home"};
  std::string config{root.Path() + "/config"};
  std::string data{root.Path() + "/data"};
  std::string state{root.Path() + "/state"};

  IsolatedEnv() {
    for (const std::string& dir : {ws, home, config, data, state}) {
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      REQUIRE_FALSE(ec);
    }
  }

  pike::ProcDriver::SpawnConfig SpawnConfig() const {
    pike::ProcDriver::SpawnConfig cfg;
    cfg.retain_output = false;
    cfg.stdin_pipe = true;
    cfg.termination_grace = 200ms;
    cfg.working_directory = ws;
    cfg.env_set = {
        {"HOME", home},          {"PIKE_CONFIG_DIR", config},
        {"PIKE_DATA_DIR", data}, {"PIKE_STATE_DIR", state},
        {"PIKE_WORKSPACE", ws},
    };
    cfg.env_unset = {"PIKE_AGENT_DIR", "PIKE_CODEMODE_SECCOMP",
                     "PIKE_MCP_CONFIG", "PIKE_MCP_CREDENTIALS",
                     "PIKE_SESSION_DIR"};
    return cfg;
  }
};

std::optional<pike::json::Value> FindResponse(std::string_view output,
                                              std::string_view id) {
  for (std::size_t pos = 0U; pos < output.size();) {
    const std::size_t nl = output.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? output.substr(pos)
                                      : output.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? output.size() : nl + 1U;
    auto parsed = pike::json::Parse(line);
    if (!parsed.has_value()) {
      continue;
    }
    if (parsed->GetString("type") ==
            std::optional<std::string_view>{"response"} &&
        parsed->GetString("id") == std::optional<std::string_view>{id}) {
      return std::move(*parsed);
    }
  }
  return std::nullopt;
}

bool WriteStdinLine(pike::ProcDriver& procs, pike::OpId op,
                    std::string_view line) {
  std::string data{line};
  data.push_back('\n');
  const auto written = procs.WriteStdin(op, data);
  return written.has_value() && *written == data.size();
}

struct TrustRunResult {
  std::optional<pike::json::Value> response;
  std::string stdout_text;
  std::string stderr_text;
  std::optional<pike::ProcDriver::Outcome> outcome;
};

TrustRunResult RunSetProjectTrust(const IsolatedEnv& env, bool deny_fsync) {
  pike::EventLoop loop;
  pike::ProcDriver procs{loop};
  TrustRunResult res;
  auto cfg = env.SpawnConfig();
  cfg.deadline = pike::EventLoop::Now() + 10s;
  std::vector<std::string> argv;
  if (deny_fsync) {
    argv.push_back(TestLauncherBin());
    argv.push_back("--deny-fsync");
  }
  argv.insert(
      argv.end(),
      {pike::test::PikeBin(), "--mode", "host", "--no-session", "--no-mcp",
       "--no-tools", "--no-hooks", "--provider", "mock", "--model", "mock/x"});
  auto spawned = procs.Spawn(
      std::move(argv), cfg,
      [&](pike::ProcDriver::Stream stream, std::string_view chunk) {
        if (stream == pike::ProcDriver::Stream::kStdout) {
          res.stdout_text.append(chunk);
        } else {
          res.stderr_text.append(chunk);
        }
      },
      [&](pike::OpId, const pike::ProcDriver::Outcome& result) {
        res.outcome = result;
      });
  REQUIRE(spawned.has_value());
  const pike::OpId op = *spawned;

  REQUIRE(WriteStdinLine(
      procs, op,
      R"({"type":"request","id":"init","command":"initialize","params":{"protocol_version":1}})"));
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindResponse(res.stdout_text, "init").has_value() ||
               res.outcome.has_value();
      },
      5s));
  const auto init = FindResponse(res.stdout_text, "init");
  REQUIRE(init.has_value());
  REQUIRE(init->GetBool("success") == std::optional<bool>{true});

  REQUIRE(WriteStdinLine(
      procs, op,
      R"({"type":"request","id":"trust","command":"set_project_trust","params":{"action":"trust"}})"));
  REQUIRE(pike::test::PumpUntil(
      loop,
      [&] {
        return FindResponse(res.stdout_text, "trust").has_value() ||
               res.outcome.has_value();
      },
      5s));
  res.response = FindResponse(res.stdout_text, "trust");

  CHECK(procs.CloseStdin(op).has_value());
  REQUIRE(
      pike::test::PumpUntil(loop, [&] { return res.outcome.has_value(); }, 5s));
  return res;
}

struct McpLoginResult {
  std::string stdout_text;
  std::string stderr_text;
  bool pasted{false};
  bool paste_ok{false};
  std::optional<pike::ProcDriver::Outcome> outcome;
};

McpLoginResult RunMcpLogin(const IsolatedEnv& env, pike::EventLoop& loop,
                           FakeOAuthTokenServer& oauth, bool deny_fsync) {
  pike::ProcDriver procs{loop};
  McpLoginResult res;
  auto cfg = env.SpawnConfig();
  cfg.deadline = pike::EventLoop::Now() + 15s;
  std::vector<std::string> argv;
  if (deny_fsync) {
    argv.push_back(TestLauncherBin());
    argv.push_back("--deny-fsync");
  }
  argv.insert(argv.end(), {pike::test::PikeBin(), "mcp", "login",
                           "remote_headless", "--timeout", "10"});
  pike::OpId op{0};
  auto spawned = procs.Spawn(
      std::move(argv), cfg,
      [&](pike::ProcDriver::Stream stream, std::string_view chunk) {
        if (stream == pike::ProcDriver::Stream::kStdout) {
          res.stdout_text.append(chunk);
          if (!res.pasted) {
            const std::size_t url_pos =
                res.stdout_text.find(oauth.AuthorizationEndpoint());
            if (url_pos != std::string::npos) {
              const std::size_t eol = res.stdout_text.find('\n', url_pos);
              if (eol != std::string::npos) {
                res.pasted = true;
                const std::string_view auth_url =
                    std::string_view{res.stdout_text}.substr(url_pos,
                                                             eol - url_pos);
                oauth.SetCodeChallenge(
                    UrlQueryParam(auth_url, "code_challenge"));
                const std::string redirect_uri =
                    UrlQueryParam(auth_url, "redirect_uri");
                const std::string oauth_state =
                    UrlQueryParam(auth_url, "state");
                const std::string line =
                    redirect_uri +
                    "?code=headless-code-42&state=" + oauth_state + "\n";
                const auto written = procs.WriteStdin(op, line);
                res.paste_ok = written.has_value() && *written == line.size();
              }
            }
          }
        } else {
          res.stderr_text.append(chunk);
        }
      },
      [&](pike::OpId, const pike::ProcDriver::Outcome& result) {
        res.outcome = result;
      });
  REQUIRE(spawned.has_value());
  op = *spawned;
  REQUIRE(pike::test::PumpUntil(
      loop, [&] { return res.outcome.has_value(); }, 15s));
  return res;
}

}  // namespace

TEST_CASE("Project Trust replacement flushes before publication") {
  IsolatedEnv env;
  const std::string trust_path = pike::config::TrustStorePath(env.config);
  const std::string seed = "{}\n";
  REQUIRE(TryWriteFile(trust_path, seed));

  if constexpr (kDenyFsyncSupported) {
    const auto denied = RunSetProjectTrust(env, /*deny_fsync=*/true);
    CAPTURE(denied.stdout_text);
    CAPTURE(denied.stderr_text);
    REQUIRE(denied.response.has_value());
    CHECK(denied.response->GetBool("success") == std::optional<bool>{false});
    CHECK(denied.response->GetString("error_code") ==
          std::optional<std::string_view>{"io_error"});
    const auto error = denied.response->GetString("error");
    CHECK((error.has_value() && !error->empty()));
    CHECK(ReadFileOrEmpty(trust_path) == seed);
    CheckDirectoryHasPersistedFileWithoutTempArtifacts(env.config, trust_path);
    CHECK(denied.outcome->reason == pike::ProcDriver::ExitReason::kExited);
    CHECK(denied.outcome->exit_code == 0);
  } else {
    MESSAGE(
        "--deny-fsync is only supported on Linux x86_64/aarch64; verified "
        "ordinary trust replacement only");
  }

  // Ordinary trust updates keep working when fsync is allowed.
  const auto allowed = RunSetProjectTrust(env, /*deny_fsync=*/false);
  CAPTURE(allowed.stdout_text);
  CAPTURE(allowed.stderr_text);
  REQUIRE(allowed.response.has_value());
  CHECK(allowed.response->GetBool("success") == std::optional<bool>{true});
  CHECK(allowed.outcome->reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(allowed.outcome->exit_code == 0);
  CheckDirectoryHasPersistedFileWithoutTempArtifacts(env.config, trust_path);
  pike::config::ProjectTrustStore store{env.config};
  const auto saved = store.Get(env.ws);
  REQUIRE(saved.has_value());
  CHECK(*saved == pike::config::TrustDecision::kTrusted);
}

TEST_CASE("Stored MCP credential replacement flushes before publication") {
  IsolatedEnv env;
  pike::EventLoop loop;
  FakeMcpHttpServer srv{loop};
  REQUIRE(srv.ok());
  srv.RequireBearer("headless-access-tok");
  FakeOAuthTokenServer oauth{loop,
                             {.access_token = "headless-access-tok",
                              .refresh_token = "headless-refresh-tok",
                              .expires_in_seconds = 3600}};
  REQUIRE(oauth.ok());
  oauth.SetAuthorizationCode("headless-code-42");

  pike::tools::McpServerDefinition def;
  def.transport = pike::tools::McpTransport::kHttp;
  def.http.name = "remote_headless";
  def.http.url = srv.McpUrl();
  def.http.oauth = pike::tools::McpOAuthConfig{
      .client_id = "headless-cid",
      .client_secret = "headless-csec",
      .authorization_endpoint = oauth.AuthorizationEndpoint(),
      .token_endpoint = oauth.TokenEndpoint(),
  };
  const std::string mcp_config_path =
      pike::config::UserMcpConfigPath(env.config);
  REQUIRE(pike::tools::AddMcpServerConfig(mcp_config_path, def).has_value());

  const std::string creds = pike::config::McpCredentialsPath(env.data);
  const std::string seed = R"({"credentials":[]})"
                           "\n";
  REQUIRE(TryWriteFile(creds, seed));

  if constexpr (kDenyFsyncSupported) {
    const auto denied = RunMcpLogin(env, loop, oauth, /*deny_fsync=*/true);
    CAPTURE(denied.stdout_text);
    CAPTURE(denied.stderr_text);
    REQUIRE(denied.pasted);
    CHECK(denied.paste_ok);
    REQUIRE(denied.outcome->reason == pike::ProcDriver::ExitReason::kExited);
    CHECK(denied.outcome->exit_code == 1);
    CHECK_FALSE(denied.stderr_text.empty());
    CHECK(ReadFileOrEmpty(creds) == seed);
    CheckDirectoryHasPersistedFileWithoutTempArtifacts(env.data, creds);
    const auto token_it = std::ranges::find_if(
        oauth.requests(), [](const pike::testing::RecordedHttpRequest& req) {
          return req.method == "POST" && req.target == "/token" &&
                 FormValue(ParseFormBody(req.body), "grant_type") ==
                     "authorization_code";
        });
    REQUIRE(token_it != oauth.requests().end());
    CHECK(FormValue(ParseFormBody(token_it->body), "client_secret") ==
          "headless-csec");
  } else {
    MESSAGE(
        "--deny-fsync is only supported on Linux x86_64/aarch64; verified "
        "ordinary MCP credential persistence only");
  }

  // Ordinary MCP credential updates keep working when fsync is allowed.
  const auto allowed = RunMcpLogin(env, loop, oauth, /*deny_fsync=*/false);
  CAPTURE(allowed.stdout_text);
  CAPTURE(allowed.stderr_text);
  REQUIRE(allowed.pasted);
  CHECK(allowed.paste_ok);
  REQUIRE(allowed.outcome->reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(allowed.outcome->exit_code == 0);
  CheckDirectoryHasPersistedFileWithoutTempArtifacts(env.data, creds);
  struct stat st{};
  REQUIRE(::stat(creds.c_str(), &st) == 0);
  CHECK((st.st_mode & 0777) == 0600);
  const auto removed =
      pike::tools::McpHost::RemoveOAuthCredential(srv.McpUrl(), creds);
  REQUIRE(removed.has_value());
  CHECK(*removed);
}
