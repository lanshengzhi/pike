#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <pike/tools/McpConfig.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::TryWriteFileWithParents;
using pike::test::WriteFile;
using pike::tools::McpServerDefinition;
using pike::tools::McpTransport;
using pike::tools::ToolExposure;

std::string FixturePath(std::string_view name) {
  static TempDir dir;
  return dir.Path() + "/" + std::string{name};
}

const McpServerDefinition* FindServer(const pike::tools::McpConfig& cfg,
                                      std::string_view name) {
  for (const auto& s : cfg.servers) {
    if (s.Name() == name) {
      return &s;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE(
    "MCP config: implicit empty, env expansion, BOM/$schema, stdio/HTTP/OAuth, "
    "and trust merge") {
  SUBCASE("missing implicit file yields empty config") {
    ScopedEnv e1{"PIKE_MCP_CONFIG"};
    ScopedEnv e2{"PIKE_CONFIG_DIR"};
    ScopedEnv e3{"XDG_CONFIG_HOME"};
    ScopedEnv e4{"HOME"};
    TempDir dir;
    e2.Set(dir.Path());
    e4.Unset();
    const auto cfg = pike::tools::LoadMcpConfig();
    REQUIRE(cfg.has_value());
    CHECK(cfg->servers.empty());
  }

  SUBCASE(
      "parses BOM, $schema, unknown extra fields, env expansion, stdio, HTTP, "
      "OAuth, and order") {
    ScopedEnv tok{"PIKE_TEST_MCP_TOK"};
    tok.Set("secret-42");
    const std::string path = FixturePath("full.json");
    WriteFile(path,
              "\xEF\xBB\xBF"
              R"({
          "$schema":"https://example.invalid/mcp.json","extra_top":true,
          "mcp_servers":{
            "z-http":{
              "type":"streamable-http","url":"https://mcp.example/mcp","extra_srv":1,
              "headers":{"X-Key":"${PIKE_TEST_MCP_TOK}"},"timeout":12.5,
              "max_response_bytes":12345,"exposure":"deferred",
              "tool_exposure":{"zeta_*":"direct","alpha_*":"deferred","exact":"hidden"},
              "oauth":{
                "client_id":"pike","client_secret":"${PIKE_TEST_MCP_TOK}",
                "authorization_endpoint":"https://auth.example/authorize",
                "token_endpoint":"https://auth.example/token",
                "scope":"tools.read","resource":"https://mcp.example/mcp",
                "callback_port":8765,"callback_url":"http://127.0.0.1:8765/cb",
                "client_name":"Pike CLI","client_registration":"dcr",
                "auth_server_metadata_url":"http://localhost:9000/.well-known/oauth-authorization-server",
                "authorize_timeout_ms":120000,"token_timeout_ms":15000,"extra_o":1
              }
            },
            "files":{
              "command":"mcp-files","args":["--root","${PIKE_TEST_MCP_TOK}"],
              "env":{"API_KEY":"Bearer ${PIKE_TEST_MCP_TOK}","FB":"${UNSET_MCP_FB:-def}"},
              "cwd":"/tmp","timeout":4.5,"exposure":"direct","description":"File tools",
              "max_frame_bytes":1048576,"max_stderr_bytes":8192
            },
            "disabled":{"command":"mcp-off","enabled":false}
          }
        })");
    ScopedEnv e{"PIKE_MCP_CONFIG"};
    e.Set(path);

    const auto cfg = pike::tools::LoadMcpConfig();
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->servers.size() == 3);
    CHECK(cfg->servers[0].Name() == "z-http");
    CHECK(cfg->servers[1].Name() == "files");

    const auto& h = cfg->servers[0];
    CHECK(h.transport == McpTransport::kHttp);
    CHECK(h.http.headers[0].second == "secret-42");
    CHECK(h.http.request_timeout == std::chrono::milliseconds{12500});
    CHECK(h.tool_exposure.size() == 3);
    CHECK(h.tool_exposure[0].first == "zeta_*");
    REQUIRE(h.http.oauth.has_value());
    CHECK(h.http.oauth->client_secret == "secret-42");
    CHECK(h.http.oauth->callback_port == std::optional<std::uint16_t>{8765});
    CHECK(h.http.oauth->client_registration == "dcr");

    const auto& s = cfg->servers[1];
    CHECK(s.transport == McpTransport::kStdio);
    CHECK(s.exposure == ToolExposure::kDirect);
    CHECK(s.stdio.argv ==
          std::vector<std::string>{"mcp-files", "--root", "secret-42"});
    CHECK(s.stdio.request_timeout == std::chrono::milliseconds{4500});
    CHECK(s.stdio.max_frame_bytes == 1048576);
    CHECK(s.stdio.max_stderr_bytes == 8192);
    CHECK_FALSE(FindServer(*cfg, "disabled")->enabled);
  }

  SUBCASE(
      "trust-gated project merge, override-only entries, and invalid override "
      "rejection") {
    TempDir root;
    const std::string cdir = root.Path() + "/cfg";
    const std::string ws = root.Path() + "/ws";
    REQUIRE(TryWriteFileWithParents(
        cdir + "/mcp.json",
        R"({"mcp_servers":{"demo":{"command":"user-srv","exposure":"deferred"},"shared":{"command":"user-shared"}}})"));
    REQUIRE(TryWriteFileWithParents(
        ws + "/.pike/mcp.json",
        R"({"mcp_servers":{"demo":{"enabled":false,"exposure":"direct","tool_exposure":{"s":"direct"},"description":"Proj"},"shared":{"command":"proj-shared"},"local":{"command":"proj-local"}}})"));

    ScopedEnv e1{"PIKE_MCP_CONFIG"};
    e1.Unset();
    ScopedEnv e2{"PIKE_CONFIG_DIR"};
    e2.Set(cdir);
    ScopedEnv e3{"HOME"};
    e3.Unset();

    const auto untrusted =
        pike::tools::LoadMcpConfig({.cwd = ws, .project_trusted = false});
    REQUIRE(untrusted.has_value());
    CHECK(untrusted->servers.size() == 2);
    CHECK(FindServer(*untrusted, "demo")->enabled);

    const auto trusted =
        pike::tools::LoadMcpConfig({.cwd = ws, .project_trusted = true});
    REQUIRE(trusted.has_value());
    CHECK(trusted->servers.size() == 3);
    const auto* demo = FindServer(*trusted, "demo");
    REQUIRE(demo != nullptr);
    CHECK(demo->stdio.argv[0] == "user-srv");
    CHECK_FALSE(demo->enabled);
    CHECK(demo->exposure == ToolExposure::kDirect);
    CHECK(demo->description == "Proj");
    CHECK(demo->override_path == ws + "/.pike/mcp.json");
    CHECK(FindServer(*trusted, "shared")->stdio.argv[0] == "proj-shared");

    // Override targeting unknown server or setting non-override field is
    // rejected.
    WriteFile(ws + "/.pike/mcp.json",
              R"({"mcp_servers":{"ghost":{"enabled":false}}})");
    CHECK_FALSE(pike::tools::LoadMcpConfig({.cwd = ws, .project_trusted = true})
                    .has_value());
    WriteFile(
        ws + "/.pike/mcp.json",
        R"({"mcp_servers":{"demo":{"enabled":false,"headers":{"X":"1"}}}})");
    CHECK_FALSE(pike::tools::LoadMcpConfig({.cwd = ws, .project_trusted = true})
                    .has_value());
  }
}

TEST_CASE(
    "MCP config: Add/Update/Remove round-trip preserves stdio, HTTP, OAuth, "
    "and overrides") {
  TempDir dir;
  const std::string path = dir.Path() + "/nested/mcp.json";
  CHECK_FALSE(*pike::tools::RemoveMcpServerConfig(path, "missing"));

  McpServerDefinition s;
  s.transport = McpTransport::kStdio;
  s.stdio.name = "local-tools";
  s.stdio.argv = {"/usr/bin/mcp-local", "--v"};
  s.stdio.env = {{"TOKEN", "abc"}};
  s.stdio.cwd = "/tmp/work";
  s.stdio.initialize_timeout = std::chrono::milliseconds{4000};
  s.stdio.request_timeout = std::chrono::milliseconds{15000};
  s.stdio.max_frame_bytes = 2u << 20;
  s.stdio.max_stderr_bytes = 16u << 10;
  s.enabled = false;
  s.exposure = ToolExposure::kDeferred;
  s.tool_exposure = {{"read_*", ToolExposure::kDirect}};
  s.description = "Local";
  REQUIRE(pike::tools::AddMcpServerConfig(path, s).has_value());

  McpServerDefinition h;
  h.transport = McpTransport::kHttp;
  h.http.name = "remote-api";
  h.http.url = "https://mcp.example/rpc";
  h.http.headers = {{"X-T", "acme"}};
  h.http.max_response_bytes = 512u << 10;
  h.http.oauth = pike::tools::McpOAuthConfig{
      .client_id = "cid",
      .client_secret = "csec",
      .authorization_endpoint = "https://auth.example/a",
      .token_endpoint = "https://auth.example/t",
      .callback_port = std::uint16_t{9123},
      .callback_url = "http://localhost:9123/cb",
      .client_name = "Pike",
      .client_registration = "auto",
  };
  REQUIRE(pike::tools::AddMcpServerConfig(path, h).has_value());

  auto loaded = pike::tools::LoadMcpConfigFile(path);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->servers.size() == 2);
  CHECK(FindServer(*loaded, "local-tools")->stdio.argv == s.stdio.argv);
  CHECK(FindServer(*loaded, "local-tools")->stdio.max_frame_bytes ==
        (2u << 20));
  CHECK(FindServer(*loaded, "remote-api")->http.oauth->callback_port ==
        std::optional<std::uint16_t>{9123});

  REQUIRE(pike::tools::UpdateMcpServerConfig(path, "local-tools", true,
                                             ToolExposure::kDirect)
              .has_value());
  CHECK(*pike::tools::RemoveMcpServerConfig(path, "remote-api"));
  loaded = pike::tools::LoadMcpConfigFile(path);
  REQUIRE(loaded->servers.size() == 1);
  CHECK(loaded->servers[0].enabled);
  CHECK(loaded->servers[0].exposure == ToolExposure::kDirect);

  // Override-only project entry enables a disabled global server.
  const std::string cdir = dir.Path() + "/cfg";
  std::filesystem::create_directories(cdir);
  REQUIRE(pike::tools::AddMcpServerConfig(cdir + "/mcp.json", s).has_value());
  const std::string proj_path = dir.Path() + "/proj/.pike/mcp.json";
  REQUIRE(pike::tools::UpdateMcpServerConfig(proj_path, "local-tools", true,
                                             ToolExposure::kDeferred, true)
              .has_value());
  ScopedEnv e1{"PIKE_MCP_CONFIG"};
  e1.Unset();
  ScopedEnv e2{"PIKE_CONFIG_DIR"};
  e2.Set(cdir);
  const auto merged = pike::tools::LoadMcpConfig(
      {.cwd = dir.Path() + "/proj", .project_trusted = true});
  REQUIRE(merged.has_value());
  CHECK(merged->servers[0].enabled);
  CHECK(merged->servers[0].override_path == proj_path);
}

TEST_CASE(
    "MCP config: rejects invalid entries, cross-transport fields, bad OAuth, "
    "and malformed JSON") {
  const std::vector<std::pair<std::string, std::string>> bad_args{
      {R"({"mcp_servers":{"bad name":{"command":"x"}}})",
       "match [A-Za-z0-9_-]"},
      {R"({"mcp_servers":{"x":{}}})", "must set either"},
      {R"({"mcp_servers":{"x":{"command":""}}})", "missing \"command\""},
      {R"({"mcp_servers":{"x":{"type":"http","command":"y"}}})",
       "must not set \"command\""},
      {R"({"mcp_servers":{"x":{"type":"http","url":"ftp://x"}}})",
       "needs an http(s) \"url\""},
      {R"({"mcp_servers":{"x":{"type":"sse","url":"http://x"}}})",
       "deprecated transport 'sse'"},
      {R"({"mcp_servers":{"x":{"type":"stdio","command":"y","url":"http://x"}}})",
       "sets \"url\""},
      {R"({"mcp_servers":{"x":{"command":"y","oauth":{}}}})", "sets \"oauth\""},
      {R"({"mcp_servers":{"x":{"url":"http://x","oauth":{}}}})",
       "missing \"client_id\""},
      {R"({"mcp_servers":{"x":{"url":"http://x","oauth":{"client_id":"c"}}}})",
       "missing \"authorization_endpoint\""},
      {R"({"mcp_servers":{"x":{"url":"http://x","oauth":{"client_id":"c","authorization_endpoint":"a"}}}})",
       "missing \"token_endpoint\""},
      {R"({"mcp_servers":{"x":{"command":"y","timeout":0}}})",
       "must be positive"},
      {R"({"mcp_servers":{"my-srv":{"command":"a"},"my_srv":{"command":"b"}}})",
       "collide on namespace"},
      {R"({"mcp_servers":[]})", "invalid MCP config"},
      {R"({"mcp_servers":{"x":{"command":"y","enabled":"yes"}}})",
       "invalid MCP config"},
      {R"({"mcp_servers":{"x":{"command":"y","headers":{"A":"B"}}}})",
       "only supported on http"},
      {R"({"mcp_servers":{"x":{"url":"http://x","args":["--a"]}}})",
       "only supported on stdio"},
      {R"({"mcp_servers":{"x":{"url":"http://x","env":{"A":"B"}}}})",
       "only supported on stdio"},
      {R"({"mcp_servers":{"x":{"url":"http://x","cwd":"/tmp"}}})",
       "only supported on stdio"},
      {R"({"mcp_servers":{"x":{"url":"http://x","max_frame_bytes":1024}}})",
       "only supported on stdio"},
      {R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_registration":"cimd","client_id":"c"}}}})",
       "cannot be combined"},
      {R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_registration":"cimd"}}}})",
       "no Client ID Metadata Documents"},
      {R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","callback_port":0}}}})",
       "1..65535"},
      {R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","callback_url":"https://example.com/cb"}}}})",
       "http URI on localhost"},
      {R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","callback_url":"http://127.0.0.1:8080/cb?q=1"}}}})",
       "without query or fragment"},
      {R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","callback_port":8081,"callback_url":"http://127.0.0.1:8080/cb"}}}})",
       "different ports"},
      {R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","client_registration":"bogus"}}}})",
       "\"auto\", \"dcr\", or \"cimd\""},
      {R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","auth_server_metadata_url":"http://remote.example/meta"}}}})",
       "https URL"},
      {R"({"mcp_servers":{"x":{"command":"y","exposure":"bogus"}}})",
       "invalid MCP exposure"},
  };
  for (const auto& [text, needle] : bad_args) {
    CAPTURE(text);
    const std::string p = FixturePath("bad.json");
    WriteFile(p, text);
    const auto res = pike::tools::LoadMcpConfigFile(p);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(res.error().message.find(needle) != std::string::npos);
  }
  for (const char* malformed : {"{not valid json", "[1, 2, 3]"}) {
    const std::string p = FixturePath("malformed.json");
    WriteFile(p, malformed);
    CHECK(pike::tools::LoadMcpConfigFile(p).error().code ==
          pike::ErrorCode::kParseError);
  }
}
