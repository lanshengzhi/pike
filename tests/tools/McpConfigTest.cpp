#include "TestDsl.hpp"

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using KV = std::vector<std::pair<std::string, std::string>>;
using ExpMap = std::vector<std::pair<std::string, ToolExposure>>;

const McpServerDefinition* FindSrv(const McpConfig& c, std::string_view n) {
  auto it = std::ranges::find_if(c.servers,
                                 [&](const auto& s) { return s.Name() == n; });
  return it != c.servers.end() ? &*it : nullptr;
}

}  // namespace

TEST_CASE("MCP config: parsing, merge, CRUD round-trip, and validation") {
  SUBCASE("missing implicit file yields empty config") {
    TempDir dir;
    ScopedEnv e1{"PIKE_MCP_CONFIG"}, e2{"PIKE_CONFIG_DIR", dir.Path()},
        e3{"XDG_CONFIG_HOME"}, e4{"HOME"};
    const auto cfg = LoadMcpConfig();
    REQUIRE(cfg.has_value());
    CHECK(cfg->servers.empty());
  }

  SUBCASE("BOM, $schema, env expansion, stdio, HTTP, OAuth, and order") {
    ScopedEnv tok{"PIKE_TEST_MCP_TOK", "secret-42"}, fb{"UNSET_MCP_FB"};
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
              "callback_url":"http://127.0.0.1:8765/cb",
              "authorize_timeout_ms":120000,"token_timeout_ms":15000,"extra_o":1}},
          "files":{"command":"mcp-files","args":["--root","${PIKE_TEST_MCP_TOK}"],
            "env":{"API_KEY":"Bearer ${PIKE_TEST_MCP_TOK}","FB":"${UNSET_MCP_FB:-def}"},
            "cwd":"/tmp","timeout":4.5,"exposure":"direct","description":"File tools",
            "max_frame_bytes":1048576,"max_stderr_bytes":8192},
          "disabled":{"command":"mcp-off","enabled":false}}})");
    ScopedEnv e{"PIKE_MCP_CONFIG", path};
    const auto cfg = LoadMcpConfig();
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
    CHECK(h.http.headers == KV{{"X-Key", "secret-42"}});
    CHECK(h.http.request_timeout == 12500ms);
    CHECK(h.http.max_response_bytes == 12345U);
    CHECK(h.tool_exposure == ExpMap{{"zeta_*", ToolExposure::kDirect},
                                    {"alpha_*", ToolExposure::kDeferred},
                                    {"exact", ToolExposure::kHidden}});
    REQUIRE(h.http.oauth.has_value());
    const auto& o = *h.http.oauth;
    CHECK(o.client_id == "pike");
    CHECK(o.client_secret == "secret-42");
    CHECK(o.authorization_endpoint == "https://auth.example/authorize");
    CHECK(o.token_endpoint == "https://auth.example/token");
    CHECK(o.scope == "tools.read");
    CHECK(o.resource == "https://mcp.example/mcp");
    CHECK(o.callback_port == std::optional<std::uint16_t>{8765});
    CHECK(o.callback_url == "http://127.0.0.1:8765/cb");
    CHECK(o.authorize_timeout == 120000ms);
    CHECK(o.token_timeout == 15000ms);

    const auto& s = cfg->servers[1];
    CHECK(s.transport == McpTransport::kStdio);
    CHECK(s.enabled);
    CHECK(s.exposure == ToolExposure::kDirect);
    CHECK(s.description == "File tools");
    CHECK(s.stdio.argv ==
          std::vector<std::string>{"mcp-files", "--root", "secret-42"});
    CHECK(s.stdio.env == KV{{"API_KEY", "Bearer secret-42"}, {"FB", "def"}});
    CHECK(s.stdio.cwd == "/tmp");
    CHECK(s.stdio.request_timeout == 4500ms);
    CHECK(s.stdio.max_frame_bytes == 1048576U);
    CHECK(s.stdio.max_stderr_bytes == 8192U);

    const auto& d = cfg->servers[2];
    CHECK(d.transport == McpTransport::kStdio);
    CHECK(d.stdio.argv == std::vector<std::string>{"mcp-off"});
    CHECK_FALSE(d.enabled);
  }

  SUBCASE("trust-gated project merge and invalid override rejection") {
    TempDir root;
    const std::string cdir = root.Path() + "/cfg", ws = root.Path() + "/ws";
    WriteFileWithParents(
        cdir + "/mcp.json",
        R"({"mcp_servers":{"demo":{"command":"user-srv","exposure":"deferred"},"shared":{"command":"user-shared"}}})");
    WriteFileWithParents(
        ws + "/.pike/mcp.json",
        R"({"mcp_servers":{"demo":{"enabled":false,"exposure":"direct","tool_exposure":{"s":"direct"},"description":"Proj"},"shared":{"command":"proj-shared"},"local":{"command":"proj-local"}}})");
    ScopedEnv e1{"PIKE_MCP_CONFIG"}, e2{"PIKE_CONFIG_DIR", cdir}, e3{"HOME"};

    const auto ut = LoadMcpConfig({.cwd = ws, .project_trusted = false});
    REQUIRE(ut.has_value());
    CHECK(ut->servers.size() == 2);
    CHECK(FindSrv(*ut, "demo")->enabled);

    const auto tr = LoadMcpConfig({.cwd = ws, .project_trusted = true});
    REQUIRE(tr.has_value());
    CHECK(tr->servers.size() == 3);
    const auto* demo = FindSrv(*tr, "demo");
    REQUIRE(demo != nullptr);
    CHECK(demo->stdio.argv[0] == "user-srv");
    CHECK_FALSE(demo->enabled);
    CHECK(demo->exposure == ToolExposure::kDirect);
    CHECK(demo->tool_exposure == ExpMap{{"s", ToolExposure::kDirect}});
    CHECK(demo->description == "Proj");
    CHECK(demo->override_path == ws + "/.pike/mcp.json");
    CHECK(FindSrv(*tr, "shared")->stdio.argv[0] == "proj-shared");
    const auto* local = FindSrv(*tr, "local");
    REQUIRE(local != nullptr);
    CHECK(local->stdio.argv == std::vector<std::string>{"proj-local"});

    for (
        const char* bad :
        {R"({"mcp_servers":{"ghost":{"enabled":false}}})",
         R"({"mcp_servers":{"demo":{"enabled":false,"headers":{"X":"1"}}}})"}) {
      CAPTURE(bad);
      WriteFile(ws + "/.pike/mcp.json", bad);
      CHECK_FALSE(
          LoadMcpConfig({.cwd = ws, .project_trusted = true}).has_value());
    }
  }

  SUBCASE("Add/Update/Remove round-trip and trusted project enable") {
    TempDir dir;
    const std::string path = dir.Path() + "/nested/mcp.json";
    CHECK_FALSE(*RemoveMcpServerConfig(path, "missing"));

    McpServerDefinition s;
    s.transport = McpTransport::kStdio;
    s.stdio = {.name = "local-tools",
               .argv = {"/usr/bin/mcp-local", "--v"},
               .env = {{"TOKEN", "abc"}},
               .cwd = "/tmp/work",
               .initialize_timeout = 4000ms,
               .request_timeout = 15000ms,
               .max_frame_bytes = 2u << 20,
               .max_stderr_bytes = 16u << 10};
    s.enabled = false;
    s.exposure = ToolExposure::kDeferred;
    s.tool_exposure = {{"read_*", ToolExposure::kDirect}};
    s.description = "Local";
    REQUIRE(AddMcpServerConfig(path, s).has_value());

    McpServerDefinition h;
    h.transport = McpTransport::kHttp;
    h.http = {.name = "remote-api",
              .url = "https://mcp.example/rpc",
              .headers = {{"X-T", "acme"}},
              .max_response_bytes = 512u << 10,
              .oauth = McpOAuthConfig{
                  .client_id = "cid",
                  .client_secret = "csec",
                  .authorization_endpoint = "https://auth.example/a",
                  .token_endpoint = "https://auth.example/t",
                  .callback_port = std::uint16_t{9123},
                  .callback_url = "http://localhost:9123/cb"}};
    REQUIRE(AddMcpServerConfig(path, h).has_value());

    auto loaded = LoadMcpConfigFile(path);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->servers.size() == 2);
    const auto* ls = FindSrv(*loaded, "local-tools");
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

    const auto* rs = FindSrv(*loaded, "remote-api");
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

    REQUIRE(
        UpdateMcpServerConfig(path, "local-tools", true, ToolExposure::kDirect)
            .has_value());
    CHECK(*RemoveMcpServerConfig(path, "remote-api"));
    loaded = LoadMcpConfigFile(path);
    REQUIRE(loaded->servers.size() == 1);
    CHECK(loaded->servers[0].enabled);
    CHECK(loaded->servers[0].exposure == ToolExposure::kDirect);

    const std::string cdir = dir.Path() + "/cfg",
                      pp = dir.Path() + "/proj/.pike/mcp.json";
    REQUIRE(AddMcpServerConfig(cdir + "/mcp.json", s).has_value());
    REQUIRE(UpdateMcpServerConfig(pp, "local-tools", true,
                                  ToolExposure::kDeferred, true)
                .has_value());
    ScopedEnv e1{"PIKE_MCP_CONFIG"}, e2{"PIKE_CONFIG_DIR", cdir};
    const auto merged =
        LoadMcpConfig({.cwd = dir.Path() + "/proj", .project_trusted = true});
    REQUIRE(merged.has_value());
    CHECK(merged->servers[0].enabled);
    CHECK(merged->servers[0].override_path == pp);
  }

  SUBCASE("rejects invalid entries, cross-transport fields, and bad JSON") {
    TempDir dir;
    const std::string path = dir.Path() + "/invalid.json";
    auto check_err = [&](std::string_view text, ErrorCode code) {
      CAPTURE(text);
      WriteFile(path, text);
      CheckErr(LoadMcpConfigFile(path), code);
    };
    for (
        const char* top :
        {R"({"mcp_servers":{"bad name":{"command":"x"}}})",
         R"({"mcp_servers":{"my.srv":{"command":"a"},"my_srv":{"command":"b"}}})",
         R"({"mcp_servers":[]})"})
      check_err(top, ErrorCode::kInvalidArgument);
    // Hyphenated server names preserve hyphens in their namespace and do not
    // collide with underscored siblings.
    WriteFile(
        path,
        R"({"mcp_servers":{"my-srv":{"command":"a"},"my_srv":{"command":"b"}}})");
    const auto distinct_ns = LoadMcpConfigFile(path);
    REQUIRE(distinct_ns.has_value());
    CHECK(distinct_ns->servers.size() == 2U);
    const std::string oa =
        R"({"url":"https://x","oauth":{"client_id":"c","authorization_endpoint":"a","token_endpoint":"t",)";
    for (
        const std::string& entry : std::vector<std::string>{
            "{}", R"({"command":""})", R"({"type":"http","command":"y"})",
            R"({"type":"http","url":"ftp://x"})",
            R"({"type":"sse","url":"http://x"})",
            R"({"type":"stdio","command":"y","url":"http://x"})",
            R"({"command":"y","timeout":0})",
            R"({"command":"y","enabled":"yes"})",
            R"({"command":"y","exposure":"bogus"})",
            R"({"command":"y","oauth":{}})",
            R"({"command":"y","headers":{"A":"B"}})",
            R"({"url":"http://x","args":["--a"]})",
            R"({"url":"http://x","env":{"A":"B"}})",
            R"({"url":"http://x","cwd":"/tmp"})",
            R"({"url":"http://x","max_frame_bytes":1024})",
            oa + R"("callback_port":0}})",
            oa + R"("callback_url":"https://example.com/cb"}})",
            oa + R"("callback_url":"http://127.0.0.1:8080/cb?q=1"}})",
            oa +
                R"("callback_port":8081,"callback_url":"http://127.0.0.1:8080/cb"}})"})
      check_err(R"({"mcp_servers":{"x":)" + entry + "}}",
                ErrorCode::kInvalidArgument);
    for (const char* m : {"{not valid json", "[1, 2, 3]"})
      check_err(m, ErrorCode::kParseError);
  }

  SUBCASE("accepts empty and partial oauth blocks for dynamic discovery") {
    TempDir dir;
    const std::string path = dir.Path() + "/dynamic_oauth.json";
    WriteFile(path,
              R"({"mcp_servers":{
          "empty_oauth":{"url":"https://mcp.example/a","oauth":{}},
          "client_only":{"url":"https://mcp.example/b","oauth":{"client_id":"cid","scope":"read"}},
          "callback_only":{"url":"https://mcp.example/c","oauth":{"callback_port":8765}}
        }})");
    const auto cfg = LoadMcpConfigFile(path);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->servers.size() == 3U);

    const auto* a = FindSrv(*cfg, "empty_oauth");
    REQUIRE(a != nullptr);
    REQUIRE(a->http.oauth.has_value());
    CHECK(a->http.oauth->client_id.empty());
    CHECK(a->http.oauth->authorization_endpoint.empty());
    CHECK(a->http.oauth->token_endpoint.empty());

    const auto* b = FindSrv(*cfg, "client_only");
    REQUIRE(b != nullptr);
    REQUIRE(b->http.oauth.has_value());
    CHECK(b->http.oauth->client_id == "cid");
    CHECK(b->http.oauth->scope == "read");
    CHECK(b->http.oauth->authorization_endpoint.empty());

    const auto* c = FindSrv(*cfg, "callback_only");
    REQUIRE(c != nullptr);
    REQUIRE(c->http.oauth.has_value());
    CHECK(c->http.oauth->callback_port == std::optional<std::uint16_t>{8765});

    // Round-trip empty oauth block via AddMcpServerConfig.
    const std::string rt_path = dir.Path() + "/rt.json";
    REQUIRE(AddMcpServerConfig(rt_path, *a).has_value());
    const auto rt = LoadMcpConfigFile(rt_path);
    REQUIRE(rt.has_value());
    REQUIRE(rt->servers.size() == 1U);
    REQUIRE(rt->servers[0].http.oauth.has_value());
    CHECK(rt->servers[0].http.oauth->client_id.empty());
  }

  SUBCASE("codemode exposure mode and auto_enable_codemode parsing/merge") {
    REQUIRE(ParseToolExposure("codemode").has_value());
    CHECK(*ParseToolExposure("codemode") == ToolExposure::kCodemode);
    CHECK(ToolExposureToString(ToolExposure::kCodemode) == "codemode");

    TempDir dir;
    const std::string cdir = dir.Path() + "/cfg";
    const std::string ws = dir.Path() + "/ws";
    WriteFileWithParents(cdir + "/mcp.json",
                         R"({"auto_enable_codemode":true,"mcp_servers":{
          "docs":{"command":"mcp-docs","exposure":"codemode","tool_exposure":{"search_*":"codemode","raw":"direct"}}
        }})");
    ScopedEnv e1{"PIKE_MCP_CONFIG"}, e2{"PIKE_CONFIG_DIR", cdir}, e3{"HOME"};

    const auto loaded = LoadMcpConfig({.cwd = ws, .project_trusted = false});
    REQUIRE(loaded.has_value());
    CHECK(loaded->auto_enable_codemode);
    REQUIRE(loaded->servers.size() == 1U);
    CHECK(loaded->servers[0].exposure == ToolExposure::kCodemode);
    CHECK(loaded->servers[0].tool_exposure ==
          ExpMap{{"search_*", ToolExposure::kCodemode},
                 {"raw", ToolExposure::kDirect}});

    // Trusted project mcp.json overrides top-level auto_enable_codemode.
    WriteFileWithParents(ws + "/.pike/mcp.json",
                         R"({"auto_enable_codemode":false,"mcp_servers":{}})");
    const auto untrusted = LoadMcpConfig({.cwd = ws, .project_trusted = false});
    REQUIRE(untrusted.has_value());
    CHECK(untrusted->auto_enable_codemode);
    const auto trusted = LoadMcpConfig({.cwd = ws, .project_trusted = true});
    REQUIRE(trusted.has_value());
    CHECK_FALSE(trusted->auto_enable_codemode);

    // Non-boolean auto_enable_codemode fails closed.
    const std::string bad_path = dir.Path() + "/bad_auto.json";
    WriteFile(bad_path, R"({"auto_enable_codemode":"yes","mcp_servers":{}})");
    CheckErr(LoadMcpConfigFile(bad_path), ErrorCode::kInvalidArgument);

    // Round-trip codemode exposure through AddMcpServerConfig &
    // UpdateMcpServerConfig.
    const std::string rt_path = dir.Path() + "/cm_rt.json";
    McpServerDefinition cm_def;
    cm_def.transport = McpTransport::kStdio;
    cm_def.stdio = {.name = "cm_srv", .argv = {"mcp-cm"}};
    cm_def.exposure = ToolExposure::kCodemode;
    cm_def.tool_exposure = {{"run", ToolExposure::kCodemode}};
    REQUIRE(AddMcpServerConfig(rt_path, cm_def).has_value());
    auto rt = LoadMcpConfigFile(rt_path);
    REQUIRE(rt.has_value());
    REQUIRE(rt->servers.size() == 1U);
    CHECK(rt->servers[0].exposure == ToolExposure::kCodemode);
    CHECK(rt->servers[0].tool_exposure ==
          ExpMap{{"run", ToolExposure::kCodemode}});

    REQUIRE(UpdateMcpServerConfig(rt_path, "cm_srv", std::nullopt,
                                  ToolExposure::kDirect)
                .has_value());
    REQUIRE(UpdateMcpServerConfig(rt_path, "cm_srv", std::nullopt,
                                  ToolExposure::kCodemode)
                .has_value());
    rt = LoadMcpConfigFile(rt_path);
    REQUIRE(rt.has_value());
    CHECK(rt->servers[0].exposure == ToolExposure::kCodemode);
  }
}
