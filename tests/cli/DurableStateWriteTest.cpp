#include "McpHttpFixtures.hpp"
#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/McpConfig.hpp"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::test::ReadFileOrEmpty;
using pike::test::TempDir;
using pike::test::TryWriteFile;
using pike::testing::FakeMcpHttpServer;
using pike::testing::FakeOAuthTokenServer;
using pike::testing::FormValue;
using pike::testing::ParseFormBody;
using pike::testing::UrlQueryParam;

std::string TestLauncherBin() {
  return (std::filesystem::path(pike::test::PikeBin()).parent_path() /
          "pike_test_launcher")
      .string();
}

pike::ProcDriver::SpawnConfig BaseSpawnConfig(const std::string& home,
                                              const std::string& config,
                                              const std::string& data,
                                              const std::string& state,
                                              const std::string& ws) {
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
  cfg.env_unset = {"PIKE_CODEMODE_SECCOMP", "PIKE_MCP_CONFIG",
                   "PIKE_SESSION_DIR"};
  return cfg;
}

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

}  // namespace

TEST_CASE("Project Trust and MCP credentials flush before replacement") {
  SUBCASE("Project Trust write fails before replacement when fsync fails") {
    TempDir root;
    const std::string ws = root.Path() + "/ws";
    const std::string home = root.Path() + "/home";
    const std::string config = root.Path() + "/config";
    const std::string data = root.Path() + "/data";
    const std::string state = root.Path() + "/state";
    for (const std::string& dir : {ws, home, config, data, state}) {
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      REQUIRE_FALSE(ec);
    }
    const std::string trust_path = config + "/trust.json";
    const std::string seed = "{}\n";
    REQUIRE(TryWriteFile(trust_path, seed));

    pike::EventLoop loop;
    pike::ProcDriver procs{loop};
    std::string output, errors;
    std::optional<pike::ProcDriver::Outcome> outcome;
    auto cfg = BaseSpawnConfig(home, config, data, state, ws);
    cfg.deadline = pike::EventLoop::Now() + 10s;
    auto spawned = procs.Spawn(
        {TestLauncherBin(), "--deny-fsync", pike::test::PikeBin(), "--mode",
         "host", "--no-session", "--no-mcp", "--no-tools", "--no-hooks",
         "--provider", "mock", "--model", "mock/x"},
        cfg,
        [&](pike::ProcDriver::Stream stream, std::string_view chunk) {
          if (stream == pike::ProcDriver::Stream::kStdout) {
            output.append(chunk);
          } else {
            errors.append(chunk);
          }
        },
        [&](pike::OpId, const pike::ProcDriver::Outcome& result) {
          outcome = result;
        });
    REQUIRE(spawned.has_value());
    const pike::OpId op = *spawned;

    REQUIRE(WriteStdinLine(
        procs, op,
        R"({"type":"request","id":"init","command":"initialize","params":{"protocol_version":1}})"));

    REQUIRE(pike::test::PumpUntil(
        loop,
        [&] {
          return FindResponse(output, "init").has_value() ||
                 outcome.has_value();
        },
        5s));
    const auto init = FindResponse(output, "init");
    REQUIRE(init.has_value());
    REQUIRE(init->GetBool("success") == std::optional<bool>{true});

    REQUIRE(WriteStdinLine(
        procs, op,
        R"({"type":"request","id":"trust","command":"set_project_trust","params":{"action":"trust"}})"));
    REQUIRE(pike::test::PumpUntil(
        loop,
        [&] {
          return FindResponse(output, "trust").has_value() ||
                 outcome.has_value();
        },
        5s));
    const auto response = FindResponse(output, "trust");
    CAPTURE(output);
    CAPTURE(errors);
    REQUIRE(response.has_value());
    CHECK(response->GetBool("success") == std::optional<bool>{false});
    CHECK(response->GetString("error_code") ==
          std::optional<std::string_view>{"io_error"});
    const auto error = response->GetString("error");
    if (error.has_value()) {
      CHECK(error->find("cannot flush trust store") != std::string_view::npos);
      CHECK(error->find("Operation not permitted") != std::string_view::npos);
    } else {
      CHECK(error.has_value());
    }
    CHECK(ReadFileOrEmpty(trust_path) == seed);

    CHECK(procs.CloseStdin(op).has_value());
    REQUIRE(
        pike::test::PumpUntil(loop, [&] { return outcome.has_value(); }, 5s));
    CHECK(outcome->exit_code == 0);
  }

  SUBCASE("stored MCP credentials are not replaced when fsync fails") {
    TempDir root;
    const std::string ws = root.Path() + "/ws";
    const std::string home = root.Path() + "/home";
    const std::string config = root.Path() + "/config";
    const std::string data = root.Path() + "/data";
    const std::string state = root.Path() + "/state";
    for (const std::string& dir : {ws, home, config, data, state}) {
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      REQUIRE_FALSE(ec);
    }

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
    const std::string mcp_config_path = config + "/mcp.json";
    REQUIRE(pike::tools::AddMcpServerConfig(mcp_config_path, def).has_value());

    const std::string creds = pike::config::McpCredentialsPath(data);
    const std::string seed = R"({"credentials":[]})"
                             "\n";
    REQUIRE(TryWriteFile(creds, seed));

    pike::ProcDriver procs{loop};
    std::string output, errors;
    bool pasted = false;
    bool paste_ok = false;
    std::optional<pike::ProcDriver::Outcome> outcome;
    auto cfg = BaseSpawnConfig(home, config, data, state, ws);
    cfg.deadline = pike::EventLoop::Now() + 15s;
    pike::OpId op{0};
    auto spawned = procs.Spawn(
        {TestLauncherBin(), "--deny-fsync", pike::test::PikeBin(), "mcp",
         "login", "remote_headless", "--timeout", "10"},
        cfg,
        [&](pike::ProcDriver::Stream stream, std::string_view chunk) {
          if (stream == pike::ProcDriver::Stream::kStdout) {
            output.append(chunk);
            if (!pasted) {
              const std::size_t url_pos =
                  output.find(oauth.AuthorizationEndpoint());
              if (url_pos != std::string::npos) {
                const std::size_t eol = output.find('\n', url_pos);
                if (eol != std::string::npos) {
                  pasted = true;
                  const std::string_view auth_url =
                      std::string_view{output}.substr(url_pos, eol - url_pos);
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
                  paste_ok = written.has_value() && *written == line.size();
                }
              }
            }
          } else {
            errors.append(chunk);
          }
        },
        [&](pike::OpId, const pike::ProcDriver::Outcome& result) {
          outcome = result;
        });
    REQUIRE(spawned.has_value());
    op = *spawned;

    REQUIRE(
        pike::test::PumpUntil(loop, [&] { return outcome.has_value(); }, 15s));
    CAPTURE(output);
    CAPTURE(errors);
    REQUIRE(pasted);
    CHECK(paste_ok);
    REQUIRE(outcome->reason == pike::ProcDriver::ExitReason::kExited);
    CHECK(outcome->exit_code == 1);
    CHECK(errors.find("cannot flush MCP credential store") !=
          std::string::npos);
    CHECK(errors.find("Operation not permitted") != std::string::npos);
    CHECK(ReadFileOrEmpty(creds) == seed);
    REQUIRE(oauth.requests().size() == 1U);
    CHECK(FormValue(ParseFormBody(oauth.requests()[0].body), "client_secret") ==
          "headless-csec");
  }
}
