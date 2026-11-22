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
