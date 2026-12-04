#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <pike/tools/McpConfig.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::test::ScopedEnv;
using pike::test::TempDir;
using pike::test::WriteFile;
using pike::test::WriteFileWithParents;
using pike::tools::McpServerDefinition;
using pike::tools::McpTransport;
using pike::tools::ToolExposure;

const McpServerDefinition* FindServer(const pike::tools::McpConfig& cfg,
                                      std::string_view name) {
  const auto it = std::ranges::find_if(
      cfg.servers, [&](const auto& s) { return s.Name() == name; });
  return it != cfg.servers.end() ? &*it : nullptr;
}

}  // namespace

TEST_CASE(
    "MCP config: implicit empty, env expansion, BOM/$schema, stdio/HTTP/OAuth, "
    "and trust merge") {
  SUBCASE("missing implicit file yields empty config") {
    TempDir dir;
    ScopedEnv e1{"PIKE_MCP_CONFIG"}, e2{"PIKE_CONFIG_DIR", dir.Path()},
        e3{"XDG_CONFIG_HOME"}, e4{"HOME"};
    const auto cfg = pike::tools::LoadMcpConfig();
    REQUIRE(cfg.has_value());
    CHECK(cfg->servers.empty());
  }

  SUBCASE(
      "parses BOM, $schema, unknown extra fields, env expansion, stdio, HTTP, "
      "OAuth, and order") {
    ScopedEnv tok{"PIKE_TEST_MCP_TOK", "secret-42"}, unset_fb{"UNSET_MCP_FB"};
    TempDir dir;
    const std::string path = dir.Path() + "/full.json";
    WriteFile(
        path,
        "\xEF\xBB\xBF"
        R"({"$schema":"https://example.invalid/mcp.json","extra_top":true,"mcp_servers":{
          "z-http":{"type":"streamable-http","url":"https://mcp.example/mcp","extra_srv":1,
            "headers":{"X-Key":"${PIKE_TEST_MCP_TOK}"},"timeout":12.5,"max_response_bytes":12345,
            "exposure":"deferred","tool_exposure":{"zeta_*":"direct","alpha_*":"deferred","exact":"hidden"},
            "oauth":{"client_id":"pike","client_secret":"${PIKE_TEST_MCP_TOK}",
              "authorization_endpoint":"https://auth.example/authorize","token_endpoint":"https://auth.example/token",
              "scope":"tools.read","resource":"https://mcp.example/mcp","callback_port":8765,
              "callback_url":"http://127.0.0.1:8765/cb","client_name":"Pike CLI","client_registration":"dcr",
              "auth_server_metadata_url":"http://localhost:9000/.well-known/oauth-authorization-server",
              "authorize_timeout_ms":120000,"token_timeout_ms":15000,"extra_o":1}},
          "files":{"command":"mcp-files","args":["--root","${PIKE_TEST_MCP_TOK}"],
            "env":{"API_KEY":"Bearer ${PIKE_TEST_MCP_TOK}","FB":"${UNSET_MCP_FB:-def}"},
            "cwd":"/tmp","timeout":4.5,"exposure":"direct","description":"File tools",
            "max_frame_bytes":1048576,"max_stderr_bytes":8192},
          "disabled":{"command":"mcp-off","enabled":false}}})");
    ScopedEnv e{"PIKE_MCP_CONFIG", path};

    const auto cfg = pike::tools::LoadMcpConfig();
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->servers.size() == 3);
    CHECK(cfg->servers[0].Name() == "z-http");
    CHECK(cfg->servers[1].Name() == "files");
    CHECK(cfg->servers[2].Name() == "disabled");

    const auto& h = cfg->servers[0];
    CHECK(h.transport == McpTransport::kHttp);
    CHECK(h.enabled);
    CHECK(h.exposure == ToolExposure::kDeferred);
    CHECK(h.http.url == "https://mcp.example/mcp");
    CHECK(h.http.headers == std::vector<std::pair<std::string, std::string>>{
                                {"X-Key", "secret-42"}});
    CHECK(h.http.request_timeout == std::chrono::milliseconds{12500});
    CHECK(h.http.max_response_bytes == 12345U);
    CHECK(h.tool_exposure == std::vector<std::pair<std::string, ToolExposure>>{
                                 {"zeta_*", ToolExposure::kDirect},
                                 {"alpha_*", ToolExposure::kDeferred},
                                 {"exact", ToolExposure::kHidden}});
    REQUIRE(h.http.oauth.has_value());
    CHECK(h.http.oauth->client_id == "pike");
    CHECK(h.http.oauth->client_secret == "secret-42");
    CHECK(h.http.oauth->authorization_endpoint ==
          "https://auth.example/authorize");
    CHECK(h.http.oauth->token_endpoint == "https://auth.example/token");
    CHECK(h.http.oauth->scope == "tools.read");
    CHECK(h.http.oauth->resource == "https://mcp.example/mcp");
    CHECK(h.http.oauth->callback_port == std::optional<std::uint16_t>{8765});
    CHECK(h.http.oauth->callback_url == "http://127.0.0.1:8765/cb");
    CHECK(h.http.oauth->client_name == "Pike CLI");
    CHECK(h.http.oauth->client_registration == "dcr");
    CHECK(h.http.oauth->auth_server_metadata_url ==
          "http://localhost:9000/.well-known/oauth-authorization-server");
    CHECK(h.http.oauth->authorize_timeout == std::chrono::milliseconds{120000});
    CHECK(h.http.oauth->token_timeout == std::chrono::milliseconds{15000});

    const auto& s = cfg->servers[1];
    CHECK(s.transport == McpTransport::kStdio);
    CHECK(s.enabled);
    CHECK(s.exposure == ToolExposure::kDirect);
    CHECK(s.description == "File tools");
    CHECK(s.stdio.argv ==
          std::vector<std::string>{"mcp-files", "--root", "secret-42"});
    CHECK(s.stdio.env == std::vector<std::pair<std::string, std::string>>{
                             {"API_KEY", "Bearer secret-42"}, {"FB", "def"}});
    CHECK(s.stdio.cwd == "/tmp");
    CHECK(s.stdio.request_timeout == std::chrono::milliseconds{4500});
    CHECK(s.stdio.max_frame_bytes == 1048576U);
    CHECK(s.stdio.max_stderr_bytes == 8192U);

    const auto& d = cfg->servers[2];
    CHECK(d.transport == McpTransport::kStdio);
    CHECK(d.stdio.argv == std::vector<std::string>{"mcp-off"});
    CHECK_FALSE(d.enabled);
  }

  SUBCASE(
      "trust-gated project merge, override-only entries, and invalid override "
      "rejection") {
    TempDir root;
    const std::string cdir = root.Path() + "/cfg", ws = root.Path() + "/ws";
    WriteFileWithParents(
        cdir + "/mcp.json",
        R"({"mcp_servers":{"demo":{"command":"user-srv","exposure":"deferred"},"shared":{"command":"user-shared"}}})");
    WriteFileWithParents(
        ws + "/.pike/mcp.json",
        R"({"mcp_servers":{"demo":{"enabled":false,"exposure":"direct","tool_exposure":{"s":"direct"},"description":"Proj"},"shared":{"command":"proj-shared"},"local":{"command":"proj-local"}}})");
    ScopedEnv e1{"PIKE_MCP_CONFIG"}, e2{"PIKE_CONFIG_DIR", cdir}, e3{"HOME"};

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
    CHECK(demo->tool_exposure ==
          std::vector<std::pair<std::string, ToolExposure>>{
              {"s", ToolExposure::kDirect}});
    CHECK(demo->description == "Proj");
    CHECK(demo->override_path == ws + "/.pike/mcp.json");
    CHECK(FindServer(*trusted, "shared")->stdio.argv[0] == "proj-shared");
    const auto* local = FindServer(*trusted, "local");
    REQUIRE(local != nullptr);
    CHECK(local->stdio.argv == std::vector<std::string>{"proj-local"});

    for (
        const char* bad :
        {R"({"mcp_servers":{"ghost":{"enabled":false}}})",
         R"({"mcp_servers":{"demo":{"enabled":false,"headers":{"X":"1"}}}})"}) {
      CAPTURE(bad);
      WriteFile(ws + "/.pike/mcp.json", bad);
      CHECK_FALSE(
          pike::tools::LoadMcpConfig({.cwd = ws, .project_trusted = true})
              .has_value());
    }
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
  s.stdio = {.name = "local-tools",
             .argv = {"/usr/bin/mcp-local", "--v"},
             .env = {{"TOKEN", "abc"}},
             .cwd = "/tmp/work",
             .initialize_timeout = std::chrono::milliseconds{4000},
             .request_timeout = std::chrono::milliseconds{15000},
             .max_frame_bytes = 2u << 20,
             .max_stderr_bytes = 16u << 10};
  s.enabled = false;
  s.exposure = ToolExposure::kDeferred;
  s.tool_exposure = {{"read_*", ToolExposure::kDirect}};
  s.description = "Local";

  SUBCASE("server definitions round-trip and can be updated or removed") {
    REQUIRE(pike::tools::AddMcpServerConfig(path, s).has_value());
    McpServerDefinition h;
    h.transport = McpTransport::kHttp;
    h.http = {.name = "remote-api",
              .url = "https://mcp.example/rpc",
              .headers = {{"X-T", "acme"}},
              .max_response_bytes = 512u << 10,
              .oauth = pike::tools::McpOAuthConfig{
                  .client_id = "cid",
                  .client_secret = "csec",
                  .authorization_endpoint = "https://auth.example/a",
                  .token_endpoint = "https://auth.example/t",
                  .callback_port = std::uint16_t{9123},
                  .callback_url = "http://localhost:9123/cb",
                  .client_name = "Pike",
                  .client_registration = "auto",
              }};
    REQUIRE(pike::tools::AddMcpServerConfig(path, h).has_value());

    auto loaded = pike::tools::LoadMcpConfigFile(path);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->servers.size() == 2);
    const auto* ls = FindServer(*loaded, "local-tools");
    REQUIRE(ls != nullptr);
    CHECK(ls->transport == McpTransport::kStdio);
    CHECK(ls->stdio.argv == s.stdio.argv);
    CHECK(ls->stdio.env == s.stdio.env);
    CHECK(ls->stdio.cwd == s.stdio.cwd);
    CHECK(ls->stdio.initialize_timeout == s.stdio.initialize_timeout);
    CHECK(ls->stdio.request_timeout == s.stdio.request_timeout);
    CHECK(ls->stdio.max_frame_bytes == s.stdio.max_frame_bytes);
    CHECK(ls->stdio.max_stderr_bytes == s.stdio.max_stderr_bytes);
    CHECK(ls->enabled == s.enabled);
    CHECK(ls->exposure == s.exposure);
    CHECK(ls->tool_exposure == s.tool_exposure);
    CHECK(ls->description == s.description);

    const auto* rs = FindServer(*loaded, "remote-api");
    REQUIRE(rs != nullptr);
    CHECK(rs->transport == McpTransport::kHttp);
    CHECK(rs->http.url == h.http.url);
    CHECK(rs->http.headers == h.http.headers);
    CHECK(rs->http.max_response_bytes == h.http.max_response_bytes);
    REQUIRE(rs->http.oauth.has_value());
    CHECK(rs->http.oauth->client_id == h.http.oauth->client_id);
    CHECK(rs->http.oauth->client_secret == h.http.oauth->client_secret);
    CHECK(rs->http.oauth->authorization_endpoint ==
          h.http.oauth->authorization_endpoint);
    CHECK(rs->http.oauth->token_endpoint == h.http.oauth->token_endpoint);
    CHECK(rs->http.oauth->callback_port == h.http.oauth->callback_port);
    CHECK(rs->http.oauth->callback_url == h.http.oauth->callback_url);
    CHECK(rs->http.oauth->client_name == h.http.oauth->client_name);
    CHECK(rs->http.oauth->client_registration ==
          h.http.oauth->client_registration);

    REQUIRE(pike::tools::UpdateMcpServerConfig(path, "local-tools", true,
                                               ToolExposure::kDirect)
                .has_value());
    CHECK(*pike::tools::RemoveMcpServerConfig(path, "remote-api"));
    loaded = pike::tools::LoadMcpConfigFile(path);
    REQUIRE(loaded->servers.size() == 1);
    CHECK(loaded->servers[0].enabled);
    CHECK(loaded->servers[0].exposure == ToolExposure::kDirect);
  }

  SUBCASE("a trusted project can enable a disabled global server") {
    const std::string cdir = dir.Path() + "/cfg";
    const std::string proj_path = dir.Path() + "/proj/.pike/mcp.json";
    REQUIRE(pike::tools::AddMcpServerConfig(cdir + "/mcp.json", s).has_value());
    REQUIRE(pike::tools::UpdateMcpServerConfig(proj_path, "local-tools", true,
                                               ToolExposure::kDeferred, true)
                .has_value());
    ScopedEnv e1{"PIKE_MCP_CONFIG"}, e2{"PIKE_CONFIG_DIR", cdir};
    const auto merged = pike::tools::LoadMcpConfig(
        {.cwd = dir.Path() + "/proj", .project_trusted = true});
    REQUIRE(merged.has_value());
    CHECK(merged->servers[0].enabled);
    CHECK(merged->servers[0].override_path == proj_path);
  }
}

TEST_CASE(
    "MCP config: rejects invalid entries, cross-transport fields, bad OAuth, "
    "and malformed JSON") {
  TempDir dir;
  const std::string path = dir.Path() + "/invalid.json";
  const auto check_err = [&](std::string_view text, pike::ErrorCode code) {
    CAPTURE(text);
    WriteFile(path, text);
    const auto res = pike::tools::LoadMcpConfigFile(path);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == code);
  };

  for (
      const char* bad : {
          R"({"mcp_servers":{"bad name":{"command":"x"}}})",
          R"({"mcp_servers":{"x":{}}})",
          R"({"mcp_servers":{"x":{"command":""}}})",
          R"({"mcp_servers":{"x":{"type":"http","command":"y"}}})",
          R"({"mcp_servers":{"x":{"type":"http","url":"ftp://x"}}})",
          R"({"mcp_servers":{"x":{"type":"sse","url":"http://x"}}})",
          R"({"mcp_servers":{"x":{"type":"stdio","command":"y","url":"http://x"}}})",
          R"({"mcp_servers":{"x":{"command":"y","timeout":0}}})",
          R"({"mcp_servers":{"my-srv":{"command":"a"},"my_srv":{"command":"b"}}})",
          R"({"mcp_servers":[]})",
          R"({"mcp_servers":{"x":{"command":"y","enabled":"yes"}}})",
          R"({"mcp_servers":{"x":{"command":"y","exposure":"bogus"}}})",
          R"({"mcp_servers":{"x":{"command":"y","oauth":{}}}})",
          R"({"mcp_servers":{"x":{"command":"y","headers":{"A":"B"}}}})",
          R"({"mcp_servers":{"x":{"url":"http://x","args":["--a"]}}})",
          R"({"mcp_servers":{"x":{"url":"http://x","env":{"A":"B"}}}})",
          R"({"mcp_servers":{"x":{"url":"http://x","cwd":"/tmp"}}})",
          R"({"mcp_servers":{"x":{"url":"http://x","max_frame_bytes":1024}}})",
          R"({"mcp_servers":{"x":{"url":"http://x","oauth":{}}}})",
          R"({"mcp_servers":{"x":{"url":"http://x","oauth":{"client_id":"c"}}}})",
          R"({"mcp_servers":{"x":{"url":"http://x","oauth":{"client_id":"c","authorization_endpoint":"a"}}}})",
          R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_registration":"cimd","client_id":"c"}}}})",
          R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_registration":"cimd"}}}})",
          R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","callback_port":0}}}})",
          R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","callback_url":"https://example.com/cb"}}}})",
          R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","callback_url":"http://127.0.0.1:8080/cb?q=1"}}}})",
          R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","callback_port":8081,"callback_url":"http://127.0.0.1:8080/cb"}}}})",
          R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","client_registration":"bogus"}}}})",
          R"({"mcp_servers":{"x":{"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t","auth_server_metadata_url":"http://remote.example/meta"}}}})",
      }) {
    check_err(bad, pike::ErrorCode::kInvalidArgument);
  }
  for (const char* malformed : {"{not valid json", "[1, 2, 3]"}) {
    check_err(malformed, pike::ErrorCode::kParseError);
  }
}
