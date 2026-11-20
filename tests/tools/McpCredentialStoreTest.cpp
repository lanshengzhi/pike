#include <doctest/doctest.h>

#include <pike/tools/McpCredentials.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include <sys/stat.h>
#include <unistd.h>

namespace {

using pike::tools::DefaultMcpCredentialPath;
using pike::tools::McpCredential;
using pike::tools::McpCredentialStore;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-mcp-credentials-XXXXXX";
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

 private:
  std::string name_{};
  std::string value_{};
  bool had_value_{false};
};

void WriteFile(const std::string& path, std::string_view content) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  REQUIRE(file != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), file) ==
          content.size());
  REQUIRE(std::fclose(file) == 0);
}

mode_t FileMode(const std::string& path) {
  struct stat info{};
  REQUIRE(::stat(path.c_str(), &info) == 0);
  return info.st_mode & 0777;
}

McpCredential MakeCredential(std::string url) {
  McpCredential credential;
  credential.server_url = std::move(url);
  credential.access_token = "token-one";
  credential.refresh_token = "refresh-one";
  credential.token_type = "Bearer";
  credential.scope = "tools.read tools.write";
  credential.expires_at_unix_ms =
      McpCredentialStore::NowUnixMillis() + 3'600'000;
  credential.client_id = "pike-client";
  return credential;
}

}  // namespace

TEST_CASE("MCP credential store: a missing file is an empty store") {
  TempDir dir;
  const std::string path = dir.Path() + "/mcp-credentials.json";

  auto opened = McpCredentialStore::Open(path);
  REQUIRE(opened.has_value());
  CHECK(opened->path() == path);
  CHECK(opened->entries().empty());

  auto loaded = opened->Load("https://example.test/mcp");
  REQUIRE(loaded.has_value());
  CHECK(!loaded->has_value());
}

TEST_CASE("MCP credential store: save and load round-trips every field") {
  TempDir dir;
  const std::string path = dir.Path() + "/nested/dir/mcp-credentials.json";
  auto opened = McpCredentialStore::Open(path);
  REQUIRE(opened.has_value());

  const McpCredential credential = MakeCredential("https://example.test/mcp");
  REQUIRE(opened->Save(credential).has_value());

  auto reopened = McpCredentialStore::Open(path);
  REQUIRE(reopened.has_value());
  const auto loaded = reopened->Load("https://example.test/mcp");
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->has_value());
  CHECK(**loaded == credential);

  // Tokens on disk are readable only by the owner, inside an owner-only dir.
  CHECK(FileMode(path) == 0600);
  CHECK(FileMode(dir.Path() + "/nested") == 0700);
  CHECK(FileMode(dir.Path() + "/nested/dir") == 0700);
}

TEST_CASE("MCP credential store: entries are keyed per server URL") {
  TempDir dir;
  const std::string path = dir.Path() + "/mcp-credentials.json";
  auto opened = McpCredentialStore::Open(path);
  REQUIRE(opened.has_value());

  McpCredential first = MakeCredential("https://one.test/mcp");
  McpCredential second = MakeCredential("https://two.test/mcp");
  second.access_token = "token-two";
  REQUIRE(opened->Save(first).has_value());
  REQUIRE(opened->Save(second).has_value());

  auto reopened = McpCredentialStore::Open(path);
  REQUIRE(reopened.has_value());
  REQUIRE(reopened->entries().size() == 2);
  const auto one = reopened->Load("https://one.test/mcp");
  const auto two = reopened->Load("https://two.test/mcp");
  REQUIRE(one.has_value());
  REQUIRE(two.has_value());
  CHECK((*one)->access_token == "token-one");
  CHECK((*two)->access_token == "token-two");
}

TEST_CASE(
    "MCP credential store: saving an existing URL replaces only that entry") {
  TempDir dir;
  const std::string path = dir.Path() + "/mcp-credentials.json";
  auto opened = McpCredentialStore::Open(path);
  REQUIRE(opened.has_value());

  REQUIRE(opened->Save(MakeCredential("https://one.test/mcp")).has_value());
  REQUIRE(opened->Save(MakeCredential("https://two.test/mcp")).has_value());

  McpCredential refreshed = MakeCredential("https://one.test/mcp");
  refreshed.access_token = "access-token-refreshed";
  refreshed.refresh_token = "refresh-token-refreshed";
  REQUIRE(opened->Save(refreshed).has_value());

  auto reopened = McpCredentialStore::Open(path);
  REQUIRE(reopened.has_value());
  REQUIRE(reopened->entries().size() == 2);
  const auto one = reopened->Load("https://one.test/mcp");
  REQUIRE(one.has_value());
  REQUIRE(one->has_value());
  CHECK((*one)->access_token == "access-token-refreshed");
  CHECK((*one)->refresh_token == "refresh-token-refreshed");
}

TEST_CASE("MCP credential store: remove drops one server and reports misses") {
  TempDir dir;
  const std::string path = dir.Path() + "/mcp-credentials.json";
  auto opened = McpCredentialStore::Open(path);
  REQUIRE(opened.has_value());
  REQUIRE(opened->Save(MakeCredential("https://one.test/mcp")).has_value());

  const auto removed = opened->Remove("https://one.test/mcp");
  REQUIRE(removed.has_value());
  CHECK(*removed);
  const auto removed_again = opened->Remove("https://one.test/mcp");
  REQUIRE(removed_again.has_value());
  CHECK(!*removed_again);

  auto reopened = McpCredentialStore::Open(path);
  REQUIRE(reopened.has_value());
  CHECK(reopened->entries().empty());
}

TEST_CASE(
    "MCP credential store: a malformed file fails Open with kParseError") {
  TempDir dir;
  const std::string path = dir.Path() + "/mcp-credentials.json";
  WriteFile(path, R"({"credentials":[{"server_url":42}]})");

  const auto opened = McpCredentialStore::Open(path);
  REQUIRE(!opened.has_value());
  CHECK(opened.error().code == pike::ErrorCode::kParseError);
}

TEST_CASE("MCP credential store: expiry accounts for the refresh skew") {
  const std::int64_t now = 1'700'000'000'000;

  McpCredential no_expiry;
  no_expiry.expires_at_unix_ms = 0;
  CHECK(!McpCredentialStore::IsExpired(no_expiry, now));

  McpCredential future;
  future.expires_at_unix_ms = now + 120'000;
  CHECK(!McpCredentialStore::IsExpired(future, now));

  McpCredential inside_skew;
  inside_skew.expires_at_unix_ms = now + 10'000;  // < 30s skew
  CHECK(McpCredentialStore::IsExpired(inside_skew, now));

  McpCredential past;
  past.expires_at_unix_ms = now - 1;
  CHECK(McpCredentialStore::IsExpired(past, now));

  CHECK(!McpCredentialStore::IsExpired(future, now, std::chrono::seconds{0}));
}

TEST_CASE("MCP credential store: default path honours the environment") {
  TempDir dir;
  ScopedEnv explicit_path{"PIKE_MCP_CREDENTIALS"};
  ScopedEnv state_home{"XDG_STATE_HOME"};
  ScopedEnv home{"HOME"};

  explicit_path.Set(dir.Path() + "/explicit.json");
  const auto explicit_result = DefaultMcpCredentialPath();
  REQUIRE(explicit_result.has_value());
  CHECK(*explicit_result == dir.Path() + "/explicit.json");

  ::unsetenv("PIKE_MCP_CREDENTIALS");
  state_home.Set(dir.Path() + "/state");
  const auto state_result = DefaultMcpCredentialPath();
  REQUIRE(state_result.has_value());
  CHECK(*state_result == dir.Path() + "/state/pike/mcp-credentials.json");

  ::unsetenv("XDG_STATE_HOME");
  home.Set(dir.Path() + "/home");
  const auto home_result = DefaultMcpCredentialPath();
  REQUIRE(home_result.has_value());
  CHECK(*home_result ==
        dir.Path() + "/home/.local/state/pike/mcp-credentials.json");
}

TEST_CASE("MCP credential store: no usable home is an error") {
  ScopedEnv explicit_path{"PIKE_MCP_CREDENTIALS"};
  ScopedEnv state_home{"XDG_STATE_HOME"};
  ScopedEnv home{"HOME"};

  const auto resolved = DefaultMcpCredentialPath();
  REQUIRE(!resolved.has_value());
  CHECK(resolved.error().code == pike::ErrorCode::kNotFound);
}
