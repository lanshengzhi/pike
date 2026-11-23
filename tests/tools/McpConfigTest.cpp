#include <doctest/doctest.h>

#include <pike/tools/McpConfig.hpp>

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace {

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-mcp-config-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      const std::string cmd = "rm -rf '" + path_ + "'";
      if (std::system(cmd.c_str()) != 0) {
        // Best-effort cleanup.
      }
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

class ScopedEnv {
 public:
  explicit ScopedEnv(const char* name) : name_(name) {
    if (const char* value = std::getenv(name); value != nullptr) {
      had_value_ = true;
      value_ = value;
    }
    ::unsetenv(name);
  }
  ~ScopedEnv() {
    if (had_value_) {
      ::setenv(name_.c_str(), value_.c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }
  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

  void Set(const std::string& value) {
    ::setenv(name_.c_str(), value.c_str(), 1);
  }
  void Unset() { ::unsetenv(name_.c_str()); }

 private:
  std::string name_{};
  std::string value_{};
  bool had_value_{false};
};

std::string FixturePathForTest(std::string_view name) {
  static TempDir dir;
  return dir.Path() + "/" + std::string{name};
}

void WriteFile(const std::string& path, std::string_view content) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  REQUIRE(file != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), file) ==
          content.size());
  REQUIRE(std::fclose(file) == 0);
}

const pike::tools::McpServerDefinition* FindServer(
    const pike::tools::McpConfig& cfg, std::string_view name) {
  for (const auto& s : cfg.servers) {
    if (s.Name() == name) {
      return &s;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("MCP config: a missing implicit file is an empty configuration") {
  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  ScopedEnv agent_dir{"PIKE_AGENT_DIR"};
  ScopedEnv home{"HOME"};
  TempDir dir;
  agent_dir.Set(dir.Path());
  home.Unset();

  const auto config = pike::tools::LoadMcpConfig();
  REQUIRE(config.has_value());
  CHECK(config->servers.empty());
  CHECK(config->auto_enable_codemode == true);
  CHECK(config->source_path.empty());
}

TEST_CASE(
    "MCP config: parses pi mcpServers camelCase stdio servers, env expansion, "
    "exposure, and toolExposure") {
  ScopedEnv token_env{"PIKE_TEST_MCP_TOKEN"};
  token_env.Set("secret-42");

  const std::string text = R"({
    "autoEnableCodemode": false,
    "mcpServers": {
      "files": {
        "command": "mcp-server-files",
        "args": ["--root", "${PIKE_TEST_MCP_TOKEN}"],
        "env": {"API_KEY": "Bearer ${PIKE_TEST_MCP_TOKEN}", "FALLBACK": "${UNSET_VAR:-default-val}"},
        "cwd": "/tmp",
        "timeout": 4.5,
        "exposure": "deferred",
        "toolExposure": {"read_*": "direct", "danger": "hidden"},
        "description": "File tools",
        "recordPath": "/tmp/files.jsonl"
      },
      "search": {
        "command": "mcp-server-search",
        "enabled": false
      }
    }
  })";
  const std::string path = FixturePathForTest("mcp.json");
  WriteFile(path, text);

  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Set(path);

  const auto config = pike::tools::LoadMcpConfig();
  REQUIRE(config.has_value());
  CHECK(config->source_path == path);
  CHECK(config->auto_enable_codemode == false);
  REQUIRE(config->servers.size() == 2);

  const auto* files_def = FindServer(*config, "files");
  REQUIRE(files_def != nullptr);
  CHECK(files_def->transport == pike::tools::McpTransport::kStdio);
  CHECK(files_def->enabled == true);
  CHECK(files_def->exposure == pike::tools::ToolExposure::kDeferred);
  CHECK(files_def->description == "File tools");
  REQUIRE(files_def->stdio.argv.size() == 3);
  CHECK(files_def->stdio.argv[0] == "mcp-server-files");
  CHECK(files_def->stdio.argv[1] == "--root");
  CHECK(files_def->stdio.argv[2] == "secret-42");
  CHECK(files_def->stdio.cwd == "/tmp");
  CHECK(files_def->stdio.request_timeout == std::chrono::milliseconds{4500});
  CHECK(files_def->stdio.record_path == "/tmp/files.jsonl");
  CHECK(files_def->tool_exposure.size() == 2);
  bool saw_api_key = false;
  bool saw_fallback = false;
  for (const auto& [k, v] : files_def->stdio.env) {
    if (k == "API_KEY" && v == "Bearer secret-42") saw_api_key = true;
    if (k == "FALLBACK" && v == "default-val") saw_fallback = true;
  }
  CHECK(saw_api_key);
  CHECK(saw_fallback);

  const auto* search_def = FindServer(*config, "search");
  REQUIRE(search_def != nullptr);
  CHECK(search_def->enabled == false);
  CHECK(search_def->exposure == pike::tools::ToolExposure::kCodemode);
  CHECK(search_def->stdio.request_timeout == std::chrono::milliseconds{60000});
}

TEST_CASE(
    "MCP config: Agent Directory and trust-gated project .pike/mcp.json "
    "discovery including override-only entries") {
  TempDir root;
  const std::string agent_dir = root.Path() + "/agent";
  const std::string workspace = root.Path() + "/workspace";
  const std::string proj_pike = workspace + "/.pike";
  REQUIRE(::mkdir(agent_dir.c_str(), 0755) == 0);
  REQUIRE(::mkdir(workspace.c_str(), 0755) == 0);
  REQUIRE(::mkdir(proj_pike.c_str(), 0755) == 0);

  const std::string user_path = agent_dir + "/mcp.json";
  WriteFile(
      user_path,
      R"({"mcpServers":{"demo":{"command":"user-server","exposure":"codemode"},)"
      R"("shared":{"command":"user-shared"}}})");
  WriteFile(proj_pike + "/mcp.json",
            R"({"mcpServers":{"demo":{"enabled":false,"exposure":"direct"},)"
            R"("shared":{"command":"proj-shared"},)"
            R"("local":{"command":"proj-local"}}})");

  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Unset();
  ScopedEnv env_agent{"PIKE_AGENT_DIR"};
  env_agent.Set(agent_dir);
  ScopedEnv home{"HOME"};
  home.Unset();

  // Untrusted workspace loads only <agent-dir>/mcp.json.
  const auto untrusted =
      pike::tools::LoadMcpConfig({.cwd = workspace, .project_trusted = false});
  REQUIRE(untrusted.has_value());
  CHECK(untrusted->source_path == user_path);
  REQUIRE(untrusted->servers.size() == 2);
  const auto* u_demo = FindServer(*untrusted, "demo");
  REQUIRE(u_demo != nullptr);
  CHECK(u_demo->enabled == true);
  CHECK(u_demo->exposure == pike::tools::ToolExposure::kCodemode);
  CHECK(u_demo->override_path.empty());

  // Trusted workspace merges .pike/mcp.json: override-only entry preserves
  // user command while overriding enabled/exposure and setting override_path.
  const auto trusted =
      pike::tools::LoadMcpConfig({.cwd = workspace, .project_trusted = true});
  REQUIRE(trusted.has_value());
  REQUIRE(trusted->servers.size() == 3);
  const auto* t_demo = FindServer(*trusted, "demo");
  REQUIRE(t_demo != nullptr);
  CHECK(t_demo->stdio.argv[0] == "user-server");
  CHECK(t_demo->enabled == false);
  CHECK(t_demo->exposure == pike::tools::ToolExposure::kDirect);
  CHECK(t_demo->override_path == proj_pike + "/mcp.json");
  const auto* t_shared = FindServer(*trusted, "shared");
  REQUIRE(t_shared != nullptr);
  CHECK(t_shared->stdio.argv[0] == "proj-shared");
  CHECK(FindServer(*trusted, "local") != nullptr);
}

TEST_CASE(
    "MCP config: rejects retired legacy servers array and invalid entries") {
  const std::vector<std::pair<std::string, std::string>> invalid_entries{
      {R"({"servers":[{"name":"old","command":"x"}]})", "retired legacy"},
      {R"({"mcpServers":{"bad name":{"command":"x"}}})", "match [A-Za-z0-9_-]"},
      {R"({"mcpServers":{"x":{}}})", "must set either"},
      {R"({"mcpServers":{"x":{"command":""}}})", "missing \"command\""},
      {R"({"mcpServers":{"x":{"type":"http","command":"y"}}})",
       "must not set \"command\""},
      {R"({"mcpServers":{"x":{"type":"http"}}})", "needs an http(s) \"url\""},
      {R"({"mcpServers":{"x":{"type":"http","url":"ftp://x"}}})",
       "needs an http(s) \"url\""},
      {R"({"mcpServers":{"x":{"type":"sse","url":"http://x"}}})",
       "deprecated transport 'sse'"},
      {R"({"mcpServers":{"x":{"type":"stdio","command":"y","url":"http://x"}}})",
       "sets \"url\""},
      {R"({"mcpServers":{"x":{"command":"y","oauth":{}}}})", "sets \"oauth\""},
      {R"({"mcpServers":{"x":{"url":"http://x","oauth":{}}}})",
       "missing \"clientId\""},
      {R"({"mcpServers":{"x":{"url":"http://x","oauth":{"clientId":"c"}}}})",
       "missing \"authorizationEndpoint\""},
      {R"({"mcpServers":{"x":{"url":"http://x","oauth":{"clientId":"c","authorizationEndpoint":"a"}}}})",
       "missing \"tokenEndpoint\""},
      {R"({"mcpServers":{"x":{"command":"y","timeout":0}}})",
       "must be positive"},
      {R"({"mcpServers":{"my-srv":{"command":"a"},"my_srv":{"command":"b"}}})",
       "collide on namespace"},
      {R"({"mcpServers":{"x":{"url":"http://x","recordPath":"/tmp/r.jsonl"}}})",
       "only supported on stdio"},
  };
  for (const auto& [text, needle] : invalid_entries) {
    CAPTURE(text);
    const std::string path = FixturePathForTest("invalid.json");
    WriteFile(path, text);
    ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
    explicit_path.Set(path);

    const auto config = pike::tools::LoadMcpConfig();
    CHECK(!config.has_value());
    if (!config.has_value()) {
      CHECK(config.error().code == pike::ErrorCode::kInvalidArgument);
      CHECK(config.error().message.find(needle) != std::string::npos);
    }
  }
}

TEST_CASE("MCP config: parses Streamable-HTTP servers with headers and OAuth") {
  ScopedEnv hdr_env{"PIKE_TEST_HDR"};
  hdr_env.Set("tok-99");
  const std::string text = R"({
    "mcpServers": {
      "remote": {
        "type": "http",
        "url": "https://mcp.example/mcp",
        "headers": {"X-Api-Key": "${PIKE_TEST_HDR}"},
        "initializeTimeoutMs": 3000,
        "requestTimeoutMs": 4500,
        "maxResponseBytes": 12345,
        "exposure": "codemode-deferred",
        "oauth": {
          "clientId": "pike",
          "clientSecret": "${PIKE_TEST_HDR}",
          "authorizationEndpoint": "https://auth.example/authorize",
          "tokenEndpoint": "https://auth.example/token",
          "scope": "tools.read tools.write",
          "resource": "https://mcp.example/mcp",
          "callbackPort": 8765,
          "authorizeTimeoutMs": 120000,
          "tokenTimeoutMs": 15000
        }
      },
      "local": {"command": "mcp-local"}
    }
  })";
  const std::string path = FixturePathForTest("mcp-http.json");
  WriteFile(path, text);

  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Set(path);

  const auto config = pike::tools::LoadMcpConfig();
  REQUIRE(config.has_value());
  REQUIRE(config->servers.size() == 2);

  const auto* remote = FindServer(*config, "remote");
  REQUIRE(remote != nullptr);
  CHECK(remote->transport == pike::tools::McpTransport::kHttp);
  CHECK(remote->exposure == pike::tools::ToolExposure::kCodemode);
  CHECK(remote->http.url == "https://mcp.example/mcp");
  REQUIRE(remote->http.headers.size() == 1);
  CHECK(remote->http.headers[0].first == "X-Api-Key");
  CHECK(remote->http.headers[0].second == "tok-99");
  CHECK(remote->http.initialize_timeout == std::chrono::milliseconds{3000});
  CHECK(remote->http.request_timeout == std::chrono::milliseconds{4500});
  CHECK(remote->http.max_response_bytes == 12345);
  REQUIRE(remote->http.oauth.has_value());
  CHECK(remote->http.oauth->client_id == "pike");
  CHECK(remote->http.oauth->client_secret == "tok-99");
  CHECK(remote->http.oauth->callback_port ==
        std::optional<std::uint16_t>{8765});
  CHECK(remote->http.oauth->authorization_endpoint ==
        "https://auth.example/authorize");
  CHECK(remote->http.oauth->token_endpoint == "https://auth.example/token");
  CHECK(remote->http.oauth->scope == "tools.read tools.write");
  CHECK(remote->http.oauth->resource == "https://mcp.example/mcp");
  CHECK(remote->http.oauth->authorize_timeout ==
        std::chrono::milliseconds{120000});
  CHECK(remote->http.oauth->token_timeout == std::chrono::milliseconds{15000});
}

TEST_CASE("MCP config: Add, Update, and Remove persist clean mcpServers JSON") {
  TempDir dir;
  const std::string path = dir.Path() + "/mcp.json";

  pike::tools::McpServerDefinition def;
  def.transport = pike::tools::McpTransport::kStdio;
  def.stdio.name = "alpha";
  def.stdio.argv = {"node", "srv.js"};
  def.exposure = pike::tools::ToolExposure::kDeferred;
  REQUIRE(pike::tools::AddMcpServerConfig(path, def).has_value());

  auto loaded = pike::tools::LoadMcpConfigFile(path);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->servers.size() == 1);
  CHECK(loaded->servers[0].Name() == "alpha");
  CHECK(loaded->servers[0].exposure == pike::tools::ToolExposure::kDeferred);

  REQUIRE(pike::tools::UpdateMcpServerConfig(path, "alpha", false,
                                             pike::tools::ToolExposure::kDirect)
              .has_value());
  loaded = pike::tools::LoadMcpConfigFile(path);
  REQUIRE(loaded.has_value());
  CHECK(loaded->servers[0].enabled == false);
  CHECK(loaded->servers[0].exposure == pike::tools::ToolExposure::kDirect);

  auto removed = pike::tools::RemoveMcpServerConfig(path, "alpha");
  REQUIRE(removed.has_value());
  CHECK(*removed == true);
  loaded = pike::tools::LoadMcpConfigFile(path);
  REQUIRE(loaded.has_value());
  CHECK(loaded->servers.empty());
}

TEST_CASE(
    "MCP config: Wire Struct decodes $schema, UTF-8 BOM, streamable-http, "
    "full pi v1.6.0 OAuth, and preserves toolExposure order") {
  const std::string bom = "\xEF\xBB\xBF";
  const std::string text = bom + R"({
    "$schema": "https://example.invalid/mcp.schema.json",
    "autoEnableCodemode": true,
    "mcpServers": {
      "z-http": {
        "type": "streamable-http",
        "url": "https://mcp.example/v1",
        "timeout": 12.5,
        "toolExposure": {
          "zeta_*": "direct",
          "alpha_*": "deferred",
          "exact_tool": "hidden"
        },
        "oauth": {
          "clientId": "pike-client",
          "authorizationEndpoint": "https://auth.example/authorize",
          "tokenEndpoint": "https://auth.example/token",
          "callbackPort": 8080,
          "callbackUrl": "http://127.0.0.1:8080/oauth/callback",
          "clientName": "Pike CLI",
          "clientRegistration": "dcr",
          "authServerMetadataUrl": "http://localhost:9000/.well-known/oauth-authorization-server"
        }
      },
      "a-stdio": {
        "command": "mcp-a",
        "maxFrameBytes": 1048576,
        "maxStderrBytes": 8192
      }
    }
  })";
  const std::string path = FixturePathForTest("mcp-wire-full.json");
  WriteFile(path, text);

  const auto loaded = pike::tools::LoadMcpConfigFile(path);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->servers.size() == 2);
  // Registration order from mcpServers is preserved.
  CHECK(loaded->servers[0].Name() == "z-http");
  CHECK(loaded->servers[1].Name() == "a-stdio");

  const auto& http_def = loaded->servers[0];
  CHECK(http_def.transport == pike::tools::McpTransport::kHttp);
  CHECK(http_def.http.request_timeout == std::chrono::milliseconds{12500});
  CHECK(http_def.http.initialize_timeout == std::chrono::milliseconds{12500});
  REQUIRE(http_def.tool_exposure.size() == 3);
  CHECK(http_def.tool_exposure[0].first == "zeta_*");
  CHECK(http_def.tool_exposure[0].second == pike::tools::ToolExposure::kDirect);
  CHECK(http_def.tool_exposure[1].first == "alpha_*");
  CHECK(http_def.tool_exposure[1].second ==
        pike::tools::ToolExposure::kDeferred);
  CHECK(http_def.tool_exposure[2].first == "exact_tool");
  CHECK(http_def.tool_exposure[2].second == pike::tools::ToolExposure::kHidden);
  REQUIRE(http_def.http.oauth.has_value());
  CHECK(http_def.http.oauth->callback_port ==
        std::optional<std::uint16_t>{8080});
  CHECK(http_def.http.oauth->callback_url ==
        "http://127.0.0.1:8080/oauth/callback");
  CHECK(http_def.http.oauth->client_name == "Pike CLI");
  CHECK(http_def.http.oauth->client_registration == "dcr");
  CHECK(http_def.http.oauth->auth_server_metadata_url ==
        "http://localhost:9000/.well-known/oauth-authorization-server");

  const auto& stdio_def = loaded->servers[1];
  CHECK(stdio_def.stdio.max_frame_bytes == 1048576);
  CHECK(stdio_def.stdio.max_stderr_bytes == 8192);
}

TEST_CASE(
    "MCP config: round-trip Add, Update, and Remove preserve stdio, HTTP, "
    "OAuth, recordPath, and override entries") {
  TempDir dir;
  const std::string path = dir.Path() + "/nested/mcp.json";

  // Removing from a missing file returns false without failing.
  auto absent = pike::tools::RemoveMcpServerConfig(path, "missing");
  REQUIRE(absent.has_value());
  CHECK(*absent == false);

  pike::tools::McpServerDefinition stdio_def;
  stdio_def.transport = pike::tools::McpTransport::kStdio;
  stdio_def.stdio.name = "local-tools";
  stdio_def.stdio.argv = {"/usr/bin/mcp-local", "--verbose", "--port=0"};
  stdio_def.stdio.env = {{"TOKEN", "abc"}, {"MODE", "test"}};
  stdio_def.stdio.cwd = "/tmp/work";
  stdio_def.stdio.initialize_timeout = std::chrono::milliseconds{4000};
  stdio_def.stdio.request_timeout = std::chrono::milliseconds{15000};
  stdio_def.stdio.max_frame_bytes = 2u << 20;
  stdio_def.stdio.max_stderr_bytes = 16u << 10;
  stdio_def.stdio.record_path = "/tmp/local-tools.jsonl";
  stdio_def.enabled = false;
  stdio_def.exposure = pike::tools::ToolExposure::kDeferred;
  stdio_def.tool_exposure = {
      {"read_*", pike::tools::ToolExposure::kDirect},
      {"write_*", pike::tools::ToolExposure::kHidden},
  };
  stdio_def.description = "Local workspace tools";
  REQUIRE(pike::tools::AddMcpServerConfig(path, stdio_def).has_value());

  pike::tools::McpServerDefinition http_def;
  http_def.transport = pike::tools::McpTransport::kHttp;
  http_def.http.name = "remote-api";
  http_def.http.url = "https://mcp.example/rpc";
  http_def.http.headers = {{"X-Tenant", "acme"}};
  http_def.http.initialize_timeout = std::chrono::milliseconds{2500};
  http_def.http.request_timeout = std::chrono::milliseconds{45000};
  http_def.http.max_response_bytes = 512u << 10;
  http_def.http.oauth = pike::tools::McpOAuthConfig{
      .client_id = "cid-1",
      .client_secret = "csec-1",
      .authorization_endpoint = "https://auth.example/authorize",
      .token_endpoint = "https://auth.example/token",
      .scope = "mcp.read",
      .resource = "https://mcp.example/rpc",
      .callback_port = std::uint16_t{9123},
      .callback_url = "http://localhost:9123/callback",
      .client_name = "Pike",
      .client_registration = "auto",
      .auth_server_metadata_url =
          "https://auth.example/.well-known/oauth-authorization-server",
      .authorize_timeout = std::chrono::milliseconds{90000},
      .token_timeout = std::chrono::milliseconds{12000},
  };
  http_def.exposure = pike::tools::ToolExposure::kDirect;
  http_def.description = "Remote API";
  REQUIRE(pike::tools::AddMcpServerConfig(path, http_def).has_value());

  auto loaded = pike::tools::LoadMcpConfigFile(path);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->servers.size() == 2);

  const auto* s_out = FindServer(*loaded, "local-tools");
  REQUIRE(s_out != nullptr);
  CHECK(s_out->transport == pike::tools::McpTransport::kStdio);
  CHECK(s_out->stdio.argv == stdio_def.stdio.argv);
  CHECK(s_out->stdio.env == stdio_def.stdio.env);
  CHECK(s_out->stdio.cwd == "/tmp/work");
  CHECK(s_out->stdio.initialize_timeout == std::chrono::milliseconds{4000});
  CHECK(s_out->stdio.request_timeout == std::chrono::milliseconds{15000});
  CHECK(s_out->stdio.max_frame_bytes == (2u << 20));
  CHECK(s_out->stdio.max_stderr_bytes == (16u << 10));
  CHECK(s_out->stdio.record_path == "/tmp/local-tools.jsonl");
  CHECK(s_out->enabled == false);
  CHECK(s_out->exposure == pike::tools::ToolExposure::kDeferred);
  CHECK(s_out->tool_exposure == stdio_def.tool_exposure);
  CHECK(s_out->description == "Local workspace tools");

  const auto* h_out = FindServer(*loaded, "remote-api");
  REQUIRE(h_out != nullptr);
  CHECK(h_out->transport == pike::tools::McpTransport::kHttp);
  CHECK(h_out->http.url == "https://mcp.example/rpc");
  CHECK(h_out->http.headers == http_def.http.headers);
  CHECK(h_out->http.initialize_timeout == std::chrono::milliseconds{2500});
  CHECK(h_out->http.request_timeout == std::chrono::milliseconds{45000});
  CHECK(h_out->http.max_response_bytes == (512u << 10));
  CHECK(h_out->exposure == pike::tools::ToolExposure::kDirect);
  REQUIRE(h_out->http.oauth.has_value());
  CHECK(h_out->http.oauth->client_id == "cid-1");
  CHECK(h_out->http.oauth->client_secret == "csec-1");
  CHECK(h_out->http.oauth->authorization_endpoint ==
        "https://auth.example/authorize");
  CHECK(h_out->http.oauth->token_endpoint == "https://auth.example/token");
  CHECK(h_out->http.oauth->scope == "mcp.read");
  CHECK(h_out->http.oauth->resource == "https://mcp.example/rpc");
  CHECK(h_out->http.oauth->callback_port == std::optional<std::uint16_t>{9123});
  CHECK(h_out->http.oauth->callback_url == "http://localhost:9123/callback");
  CHECK(h_out->http.oauth->client_name == "Pike");
  CHECK(h_out->http.oauth->client_registration == "auto");
  CHECK(h_out->http.oauth->auth_server_metadata_url ==
        "https://auth.example/.well-known/oauth-authorization-server");
  CHECK(h_out->http.oauth->authorize_timeout ==
        std::chrono::milliseconds{90000});
  CHECK(h_out->http.oauth->token_timeout == std::chrono::milliseconds{12000});

  // Resetting a full server back to defaults works and removes sibling cleanly.
  REQUIRE(pike::tools::UpdateMcpServerConfig(
              path, "local-tools", true, pike::tools::ToolExposure::kCodemode)
              .has_value());
  auto removed_http = pike::tools::RemoveMcpServerConfig(path, "remote-api");
  REQUIRE(removed_http.has_value());
  CHECK(*removed_http == true);

  loaded = pike::tools::LoadMcpConfigFile(path);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->servers.size() == 1);
  CHECK(loaded->servers[0].Name() == "local-tools");
  CHECK(loaded->servers[0].enabled == true);
  CHECK(loaded->servers[0].exposure == pike::tools::ToolExposure::kCodemode);

  // Override-only project entry written via UpdateMcpServerConfig keeps
  // explicit default values so it overrides a disabled global server.
  const std::string proj_path = dir.Path() + "/proj/.pike/mcp.json";
  REQUIRE(
      pike::tools::UpdateMcpServerConfig(proj_path, "local-tools", true,
                                         pike::tools::ToolExposure::kCodemode,
                                         /*allow_override_entry=*/true)
          .has_value());
  const std::string agent_dir = dir.Path() + "/agent";
  REQUIRE(::mkdir(agent_dir.c_str(), 0755) == 0);
  REQUIRE(pike::tools::AddMcpServerConfig(agent_dir + "/mcp.json", stdio_def)
              .has_value());
  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Unset();
  ScopedEnv env_agent{"PIKE_AGENT_DIR"};
  env_agent.Set(agent_dir);
  const auto merged = pike::tools::LoadMcpConfig(
      {.cwd = dir.Path() + "/proj", .project_trusted = true});
  REQUIRE(merged.has_value());
  REQUIRE(merged->servers.size() == 1);
  CHECK(merged->servers[0].enabled == true);
  CHECK(merged->servers[0].exposure == pike::tools::ToolExposure::kCodemode);
  CHECK(merged->servers[0].override_path == proj_path);
}

TEST_CASE(
    "MCP config: project merge overrides toolExposure, description, "
    "autoEnableCodemode, and rejects invalid overrides") {
  TempDir root;
  const std::string agent_dir = root.Path() + "/agent";
  const std::string workspace = root.Path() + "/workspace";
  const std::string proj_pike = workspace + "/.pike";
  REQUIRE(::mkdir(agent_dir.c_str(), 0755) == 0);
  REQUIRE(::mkdir(workspace.c_str(), 0755) == 0);
  REQUIRE(::mkdir(proj_pike.c_str(), 0755) == 0);

  WriteFile(agent_dir + "/mcp.json",
            R"({
              "autoEnableCodemode": true,
              "mcpServers": {
                "docs": {
                  "url": "https://docs.example/mcp",
                  "headers": {"Authorization": "Bearer secret"},
                  "description": "User docs"
                }
              }
            })");
  WriteFile(proj_pike + "/mcp.json",
            R"({
              "autoEnableCodemode": false,
              "mcpServers": {
                "docs": {
                  "toolExposure": {"search": "direct"},
                  "description": "Project docs"
                }
              }
            })");

  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Unset();
  ScopedEnv env_agent{"PIKE_AGENT_DIR"};
  env_agent.Set(agent_dir);

  const auto merged =
      pike::tools::LoadMcpConfig({.cwd = workspace, .project_trusted = true});
  REQUIRE(merged.has_value());
  CHECK(merged->auto_enable_codemode == false);
  REQUIRE(merged->servers.size() == 1);
  const auto& docs = merged->servers[0];
  CHECK(docs.transport == pike::tools::McpTransport::kHttp);
  CHECK(docs.http.url == "https://docs.example/mcp");
  REQUIRE(docs.http.headers.size() == 1);
  CHECK(docs.http.headers[0].second == "Bearer secret");
  CHECK(docs.description == "Project docs");
  REQUIRE(docs.tool_exposure.size() == 1);
  CHECK(docs.tool_exposure[0].first == "search");
  CHECK(docs.tool_exposure[0].second == pike::tools::ToolExposure::kDirect);
  CHECK(docs.override_path == proj_pike + "/mcp.json");

  // Override targeting an unknown user server is rejected.
  WriteFile(proj_pike + "/mcp.json",
            R"({"mcpServers":{"ghost":{"enabled":false}}})");
  const auto missing_target =
      pike::tools::LoadMcpConfig({.cwd = workspace, .project_trusted = true});
  REQUIRE(!missing_target.has_value());
  CHECK(missing_target.error().code == pike::ErrorCode::kInvalidArgument);
  CHECK(missing_target.error().message.find("does not match any user-level") !=
        std::string::npos);

  // Override attempting to set non-override fields (e.g. headers) is rejected.
  WriteFile(
      proj_pike + "/mcp.json",
      R"({"mcpServers":{"docs":{"enabled":false,"headers":{"X-Hack":"1"}}}})");
  const auto bad_override =
      pike::tools::LoadMcpConfig({.cwd = workspace, .project_trusted = true});
  REQUIRE(!bad_override.has_value());
  CHECK(bad_override.error().code == pike::ErrorCode::kInvalidArgument);
  CHECK(bad_override.error().message.find("override can only set") !=
        std::string::npos);
}

TEST_CASE(
    "MCP config: pi v1.6.0 unknown-field tolerance and structured diagnostics "
    "on wrong types, cross-transport fields, invalid OAuth, and malformed "
    "JSON") {
  // Match pi v1.6.0 (`packages/mcp/src/config.ts`): unknown extra fields at
  // top, server, and oauth levels are tolerated cleanly for cross-tool interop.
  {
    const std::string path = FixturePathForTest("interop-extra-fields.json");
    WriteFile(path,
              R"({
          "bogusTopLevel": true,
          "mcpServers": {
            "x": {
              "url": "https://x.example/mcp",
              "extraServerField": {"nested": [1, 2]},
              "oauth": {
                "clientId": "c",
                "authorizationEndpoint": "https://auth.example/authorize",
                "tokenEndpoint": "https://auth.example/token",
                "extraOAuthField": 1
              }
            }
          }
        })");
    const auto loaded = pike::tools::LoadMcpConfigFile(path);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->servers.size() == 1);
    CHECK(loaded->servers[0].http.url == "https://x.example/mcp");
    REQUIRE(loaded->servers[0].http.oauth.has_value());
    CHECK(loaded->servers[0].http.oauth->client_id == "c");
  }

  const std::vector<std::pair<std::string, std::string>> invalid_cases{
      // Wrong field types caught by Wire Struct decoding.
      {R"({"autoEnableCodemode":"no"})", "invalid MCP config"},
      {R"({"mcpServers":[]})", "invalid MCP config"},
      {R"({"mcpServers":{"x":{"command":"y","enabled":"yes"}}})",
       "invalid MCP config"},
      {R"({"mcpServers":{"x":{"command":"y","args":"not-array"}}})",
       "invalid MCP config"},
      {R"({"mcpServers":{"x":{"command":"y","timeout":"ten"}}})",
       "invalid MCP config"},
      {R"({"mcpServers":{"x":{"command":"y","toolExposure":{"a":123}}}})",
       "invalid MCP config"},
      // Cross-transport field mismatches.
      {R"({"mcpServers":{"x":{"command":"y","headers":{"A":"B"}}}})",
       "only supported on http"},
      {R"({"mcpServers":{"x":{"command":"y","maxResponseBytes":1024}}})",
       "only supported on http"},
      {R"({"mcpServers":{"x":{"url":"http://x","args":["--a"]}}})",
       "only supported on stdio"},
      {R"({"mcpServers":{"x":{"url":"http://x","env":{"A":"B"}}}})",
       "only supported on stdio"},
      {R"({"mcpServers":{"x":{"url":"http://x","cwd":"/tmp"}}})",
       "only supported on stdio"},
      {R"({"mcpServers":{"x":{"url":"http://x","maxFrameBytes":1024}}})",
       "only supported on stdio"},
      {R"({"mcpServers":{"x":{"url":"http://x","maxStderrBytes":1024}}})",
       "only supported on stdio"},
      // OAuth field validation (pi v1.6.0 parity).
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientRegistration":"cimd","clientId":"c"}}}})",
       "cannot be combined with oauth.clientId or oauth.clientName"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientRegistration":"cimd","clientName":"Pike"}}}})",
       "cannot be combined with oauth.clientId or oauth.clientName"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientRegistration":"cimd"}}}})",
       "no Client ID Metadata Documents"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientId":"c","authorizationEndpoint":"a","tokenEndpoint":"t","callbackPort":0}}}})",
       "1..65535"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientId":"c","authorizationEndpoint":"a","tokenEndpoint":"t","callbackPort":8080.5}}}})",
       "1..65535"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientId":"c","authorizationEndpoint":"a","tokenEndpoint":"t","callbackUrl":"https://example.com/cb"}}}})",
       "http URI on localhost"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientId":"c","authorizationEndpoint":"a","tokenEndpoint":"t","callbackUrl":"http://127.0.0.1:8080/cb?q=1"}}}})",
       "without query or fragment"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientId":"c","authorizationEndpoint":"a","tokenEndpoint":"t","callbackPort":8081,"callbackUrl":"http://127.0.0.1:8080/cb"}}}})",
       "different ports"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientId":"c","authorizationEndpoint":"a","tokenEndpoint":"t","clientName":"   "}}}})",
       "non-empty string"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientId":"c","authorizationEndpoint":"a","tokenEndpoint":"t","clientRegistration":"bogus"}}}})",
       "\"auto\", \"dcr\", or \"cimd\""},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientId":"c","authorizationEndpoint":"a","tokenEndpoint":"t","authServerMetadataUrl":"http://remote.example/meta"}}}})",
       "https URL"},
      {R"({"mcpServers":{"x":{"url":"https://x","oauth":{"clientId":"c","authorizationEndpoint":"a","tokenEndpoint":"t","authorizeTimeoutMs":-5}}}})",
       "must be positive"},
      {R"({"mcpServers":{"x":{"command":"y","exposure":"bogus"}}})",
       "invalid MCP exposure"},
  };

  for (const auto& [text, needle] : invalid_cases) {
    CAPTURE(text);
    const std::string path = FixturePathForTest("invalid-wire.json");
    WriteFile(path, text);
    const auto loaded = pike::tools::LoadMcpConfigFile(path);
    CHECK(!loaded.has_value());
    if (!loaded.has_value()) {
      CHECK(loaded.error().code == pike::ErrorCode::kInvalidArgument);
      CHECK(loaded.error().message.find(needle) != std::string::npos);
    }
  }

  // Malformed JSON and non-object roots return kParseError.
  const std::vector<std::string> parse_error_cases{
      "{not valid json",
      "[1, 2, 3]",
  };
  for (const auto& text : parse_error_cases) {
    CAPTURE(text);
    const std::string path = FixturePathForTest("malformed.json");
    WriteFile(path, text);
    const auto loaded = pike::tools::LoadMcpConfigFile(path);
    CHECK(!loaded.has_value());
    if (!loaded.has_value()) {
      CHECK(loaded.error().code == pike::ErrorCode::kParseError);
    }
  }
}
