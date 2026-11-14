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

  void Set(const std::string& value) { ::setenv(name_.c_str(), value.c_str(), 1); }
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
  REQUIRE(std::fwrite(content.data(), 1, content.size(), file) == content.size());
  REQUIRE(std::fclose(file) == 0);
}

}  // namespace

TEST_CASE("MCP config: a missing implicit file is an empty configuration") {
  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  ScopedEnv xdg{"XDG_CONFIG_HOME"};
  ScopedEnv home{"HOME"};
  TempDir dir;
  xdg.Set(dir.Path());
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
  const pike::tools::McpServerConfig& files = config->servers[0];
  CHECK(files.name == "files");
  REQUIRE(files.argv.size() == 3);
  CHECK(files.argv[0] == "mcp-server-files");
  CHECK(files.argv[1] == "--root");
  CHECK(files.argv[2] == ".");
  CHECK(files.initialize_timeout == std::chrono::milliseconds{2000});
  CHECK(files.request_timeout == std::chrono::milliseconds{4000});
  CHECK(files.max_frame_bytes == 8192);
  CHECK(files.max_stderr_bytes == 2048);
  CHECK(config->servers[1].name == "search");
  CHECK(config->servers[1].initialize_timeout ==
        std::chrono::milliseconds{10000});
  CHECK(config->servers[1].request_timeout ==
        std::chrono::milliseconds{30000});
}

TEST_CASE("MCP config: the XDG location is discovered when no explicit path is set") {
  TempDir config_home;
  const std::string pike_dir = config_home.Path() + "/pike";
  REQUIRE(::mkdir(pike_dir.c_str(), 0755) == 0);
  const std::string path = pike_dir + "/mcp.json";
  WriteFile(path, R"({"servers":[{"name":"demo","command":"demo-server"}]})");

  ScopedEnv explicit_path{"PIKE_MCP_CONFIG"};
  explicit_path.Unset();
  ScopedEnv xdg{"XDG_CONFIG_HOME"};
  xdg.Set(config_home.Path());
  ScopedEnv home{"HOME"};
  home.Unset();

  const auto config = pike::tools::LoadMcpConfig();
  REQUIRE(config.has_value());
  CHECK(config->source_path == path);
  REQUIRE(config->servers.size() == 1);
  CHECK(config->servers[0].name == "demo");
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

TEST_CASE("MCP config: invalid entries are rejected with actionable messages") {
  const std::vector<std::pair<std::string, std::string>> invalid_entries{
      {R"({"servers":[{"command":"x"}]})", "name matching"},
      {R"({"servers":[{"name":"bad name","command":"x"}]})", "name matching"},
      {R"({"servers":[{"name":"x"}]})", "missing \"command\""},
      {R"({"servers":[{"name":"x","command":""}]})", "missing \"command\""},
      {R"({"servers":[{"name":"x","command":"y","transport":"http"}]})",
       "unsupported transport 'http'"},
      {R"({"servers":[{"name":"x","command":"y","request_timeout_ms":0}]})",
       "request_timeout_ms must be positive"},
      {R"({"servers":[{"name":"x","command":"y"},{"name":"x","command":"z"}]})",
       "more than once"},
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
