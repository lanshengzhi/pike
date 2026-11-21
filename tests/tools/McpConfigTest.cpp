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

// Saves and restores one environment variable across a test.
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
  static TempDir dir;  // One scratch directory for this test translation unit.
  return dir.Path() + "/" + std::string{name};
}

void WriteFile(const std::string& path, std::string_view content) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  REQUIRE(file != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), file) ==
          content.size());
  REQUIRE(std::fclose(file) == 0);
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
  CHECK(config->source_path.empty());
}

TEST_CASE("MCP config: parses stdio servers with arguments and timeouts") {
  const std::string text = R"({
    "servers": [
      {"name": "files", "transport": "stdio", "command": "mcp-server-files",
       "args": ["--root", "."], "initialize_timeout_ms": 2000,
       "request_timeout_ms": 4000, "max_frame_bytes": 8192,
       "max_stderr_bytes": 2048},
      {"name": "search", "command": "mcp-server-search"}
    ]
  })";
  const std::string path = FixturePathForTest("mcp.json");
  WriteFile(path, text);

  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Set(path);

  const auto config = pike::tools::LoadMcpConfig();
  REQUIRE(config.has_value());
  CHECK(config->source_path == path);
  REQUIRE(config->servers.size() == 2);
  const pike::tools::McpServerConfig& files = config->servers[0].stdio;
  CHECK(files.name == "files");
  REQUIRE(files.argv.size() == 3);
  CHECK(files.argv[0] == "mcp-server-files");
  CHECK(files.argv[1] == "--root");
  CHECK(files.argv[2] == ".");
  CHECK(files.initialize_timeout == std::chrono::milliseconds{2000});
  CHECK(files.request_timeout == std::chrono::milliseconds{4000});
  CHECK(files.max_frame_bytes == 8192);
  CHECK(files.max_stderr_bytes == 2048);
  CHECK(config->servers[1].stdio.name == "search");
  CHECK(config->servers[1].stdio.initialize_timeout ==
        std::chrono::milliseconds{10000});
  CHECK(config->servers[1].stdio.request_timeout ==
        std::chrono::milliseconds{30000});
}

TEST_CASE(
    "MCP config: Agent Directory and trust-gated project .pike/mcp.json "
    "discovery") {
  TempDir root;
  const std::string agent_dir = root.Path() + "/agent";
  const std::string workspace = root.Path() + "/workspace";
  const std::string proj_pike = workspace + "/.pike";
  REQUIRE(::mkdir(agent_dir.c_str(), 0755) == 0);
  REQUIRE(::mkdir(workspace.c_str(), 0755) == 0);
  REQUIRE(::mkdir(proj_pike.c_str(), 0755) == 0);

  const std::string user_path = agent_dir + "/mcp.json";
  WriteFile(user_path, R"({"servers":[{"name":"demo","command":"user-server"},)"
                       R"({"name":"shared","command":"user-shared"}]})");
  WriteFile(proj_pike + "/mcp.json",
            R"({"servers":[{"name":"shared","command":"proj-shared"},)"
            R"({"name":"local","command":"proj-local"}]})");

  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Unset();
  ScopedEnv env_agent{"PIKE_AGENT_DIR"};
  env_agent.Set(agent_dir);
  ScopedEnv home{"HOME"};
  home.Unset();

  // Untrusted workspace loads only <agent-dir>/mcp.json and never
  // .pike/mcp.json.
  const auto untrusted =
      pike::tools::LoadMcpConfig({.cwd = workspace, .project_trusted = false});
  REQUIRE(untrusted.has_value());
  CHECK(untrusted->source_path == user_path);
  REQUIRE(untrusted->servers.size() == 2);
  CHECK(untrusted->servers[0].stdio.name == "demo");
  CHECK(untrusted->servers[1].stdio.argv[0] == "user-shared");

  // Trusted workspace merges .pike/mcp.json, overriding matching names.
  const auto trusted =
      pike::tools::LoadMcpConfig({.cwd = workspace, .project_trusted = true});
  REQUIRE(trusted.has_value());
  REQUIRE(trusted->servers.size() == 3);
  CHECK(trusted->servers[0].stdio.name == "demo");
  CHECK(trusted->servers[1].stdio.name == "shared");
  CHECK(trusted->servers[1].stdio.argv[0] == "proj-shared");
  CHECK(trusted->servers[2].stdio.name == "local");
}

TEST_CASE("MCP config: a missing explicit path is an error") {
  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Set("/nonexistent/pike/mcp.json");

  const auto config = pike::tools::LoadMcpConfig();
  REQUIRE(!config.has_value());
  CHECK(config.error().code == pike::ErrorCode::kNotFound);
}

TEST_CASE("MCP config: malformed JSON is a parse error") {
  const std::string path = FixturePathForTest("broken.json");
  WriteFile(path, R"cfg({"servers": [)cfg");
  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Set(path);

  const auto config = pike::tools::LoadMcpConfig();
  REQUIRE(!config.has_value());
  CHECK(config.error().code == pike::ErrorCode::kParseError);
}

TEST_CASE(
    "MCP config: record_path opts a stdio server into transport recording") {
  const std::string text = R"({
    "servers": [
      {"name": "recorded", "command": "mcp-server-x",
       "record_path": "/tmp/recorded-session.jsonl"},
      {"name": "plain", "command": "mcp-server-y", "record_path": ""}
    ]
  })";
  const std::string path = FixturePathForTest("mcp.json");
  WriteFile(path, text);

  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Set(path);

  const auto config = pike::tools::LoadMcpConfig();
  REQUIRE(config.has_value());
  REQUIRE(config->servers.size() == 2);
  CHECK(config->servers[0].stdio.record_path == "/tmp/recorded-session.jsonl");
  // An explicit empty record_path means disabled, like an absent one.
  CHECK(config->servers[1].stdio.record_path.empty());
}

TEST_CASE("MCP config: invalid entries are rejected with actionable messages") {
  const std::vector<std::pair<std::string, std::string>> invalid_entries{
      {R"({"servers":[{"command":"x"}]})", "name matching"},
      {R"({"servers":[{"name":"bad name","command":"x"}]})", "name matching"},
      {R"({"servers":[{"name":"x"}]})", "missing \"command\""},
      {R"({"servers":[{"name":"x","command":""}]})", "missing \"command\""},
      {R"({"servers":[{"name":"x","command":"y","transport":"http"}]})",
       "must not set \"command\""},
      {R"({"servers":[{"name":"x","transport":"http"}]})",
       "needs an http(s) \"url\""},
      {R"({"servers":[{"name":"x","transport":"http","url":"ftp://x"}]})",
       "needs an http(s) \"url\""},
      {R"({"servers":[{"name":"x","command":"y","transport":"sse"}]})",
       "unsupported transport 'sse'"},
      {R"({"servers":[{"name":"x","command":"y","url":"http://x"}]})",
       "sets \"url\""},
      {R"({"servers":[{"name":"x","command":"y","oauth":{}}]})",
       "sets \"oauth\""},
      {R"({"servers":[{"name":"x","transport":"http","url":"http://x","oauth":{}}]})",
       "missing \"client_id\""},
      {R"({"servers":[{"name":"x","transport":"http","url":"http://x","oauth":{"client_id":"c"}}]})",
       "missing \"authorization_endpoint\""},
      {R"({"servers":[{"name":"x","transport":"http","url":"http://x","oauth":{"client_id":"c","authorization_endpoint":"a"}}]})",
       "missing \"token_endpoint\""},
      {R"({"servers":[{"name":"x","command":"y","request_timeout_ms":0}]})",
       "request_timeout_ms must be positive"},
      {R"({"servers":[{"name":"x","command":"y"},{"name":"x","command":"z"}]})",
       "more than once"},
      {R"({"servers":[{"name":"x","transport":"http","url":"http://x","record_path":"/tmp/r.jsonl"}]})",
       "records only"},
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

TEST_CASE("MCP config: parses Streamable-HTTP servers with OAuth endpoints") {
  const std::string text = R"({
    "servers": [
      {"name": "remote", "transport": "http", "url": "https://mcp.example/mcp",
       "initialize_timeout_ms": 3000, "request_timeout_ms": 4500,
       "max_response_bytes": 12345,
       "oauth": {"client_id": "pike",
                 "authorization_endpoint": "https://auth.example/authorize",
                 "token_endpoint": "https://auth.example/token",
                 "scope": "tools.read tools.write",
                 "resource": "https://mcp.example/mcp",
                 "authorize_timeout_ms": 120000,
                 "token_timeout_ms": 15000}},
      {"name": "local", "command": "mcp-local"}
    ]
  })";
  const std::string path = FixturePathForTest("mcp-http.json");
  WriteFile(path, text);

  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Set(path);

  const auto config = pike::tools::LoadMcpConfig();
  REQUIRE(config.has_value());
  REQUIRE(config->servers.size() == 2);
  const pike::tools::McpServerDefinition& remote = config->servers[0];
  CHECK(remote.transport == pike::tools::McpTransport::kHttp);
  CHECK(remote.Name() == "remote");
  CHECK(remote.http.url == "https://mcp.example/mcp");
  CHECK(remote.http.initialize_timeout == std::chrono::milliseconds{3000});
  CHECK(remote.http.request_timeout == std::chrono::milliseconds{4500});
  CHECK(remote.http.max_response_bytes == 12345);
  REQUIRE(remote.http.oauth.has_value());
  CHECK(remote.http.oauth->client_id == "pike");
  CHECK(remote.http.oauth->authorization_endpoint ==
        "https://auth.example/authorize");
  CHECK(remote.http.oauth->token_endpoint == "https://auth.example/token");
  CHECK(remote.http.oauth->scope == "tools.read tools.write");
  CHECK(remote.http.oauth->resource == "https://mcp.example/mcp");
  CHECK(remote.http.oauth->authorize_timeout ==
        std::chrono::milliseconds{120000});
  CHECK(remote.http.oauth->token_timeout == std::chrono::milliseconds{15000});

  const pike::tools::McpServerDefinition& local = config->servers[1];
  CHECK(local.transport == pike::tools::McpTransport::kStdio);
  CHECK(local.Name() == "local");
  REQUIRE(local.stdio.argv.size() == 1);
  CHECK(local.stdio.argv[0] == "mcp-local");
}
