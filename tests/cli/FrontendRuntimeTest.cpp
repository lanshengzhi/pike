#include <doctest/doctest.h>

#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::frontend::FrontendRuntime;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-frontend-rt-XXXXXX";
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
  explicit ScopedEnv(std::string name, std::optional<std::string> value)
      : name_(std::move(name)) {
    if (const char* existing = std::getenv(name_.c_str());
        existing != nullptr) {
      previous_ = std::string{existing};
    }
    if (value.has_value()) {
      ::setenv(name_.c_str(), value->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

  ~ScopedEnv() {
    if (previous_.has_value()) {
      ::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

  ScopedEnv(const ScopedEnv&) = delete;
  ScopedEnv& operator=(const ScopedEnv&) = delete;

 private:
  std::string name_;
  std::optional<std::string> previous_{};
};

bool WriteFile(const std::string& path, std::string_view content) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) {
    return false;
  }
  const std::size_t written =
      std::fwrite(content.data(), 1, content.size(), file);
  std::fclose(file);
  return written == content.size();
}

std::string HelloFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
}

}  // namespace

TEST_CASE(
    "FrontendRuntime: Open wires provider, workspace, retry budget, MCP "
    "tools, and durable session lifecycle") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  const std::string mcp_path = dir.Path() + "/mcp.json";
  const std::string mcp_json =
      std::string{R"({"servers":[{"name":"demo","transport":"stdio",)"
                  R"("command":")"} +
      PIKE_FAKE_MCP_SERVER_BIN + R"(","args":["normal"]}]})";
  REQUIRE(WriteFile(mcp_path, mcp_json));

  const std::string db_path = dir.Path() + "/sessions.sqlite3";

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", mcp_path};
  ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"7"}};

  auto runtime = FrontendRuntime::Open(FrontendRuntime::Options{
      .session =
          pike::session::SessionOpenSpec{
              .title = "rt-test",
              .journal_path = db_path,
          },
  });
  const std::string open_err =
      runtime.has_value() ? std::string{} : pike::FormatError(runtime.error());
  INFO(open_err);
  REQUIRE(runtime.has_value());
  if (!runtime.has_value()) {
    return;
  }
  CHECK((*runtime)->ProviderName() == "mock");
  CHECK((*runtime)->WorkspaceRoot() == dir.Path());
  CHECK((*runtime)->JournalPath() == db_path);
  CHECK((*runtime)->RecoveryMaxRetries() == 7);
  CHECK((*runtime)->McpToolCount() == 2);

  const std::string first_session_id =
      (*runtime)->Session().Snapshot().session_id;
  REQUIRE_FALSE(first_session_id.empty());

  REQUIRE((*runtime)
              ->Session()
              .Submit(pike::session::SessionCommand{
                  pike::session::SubmitPrompt{.prompt = "hello"}})
              .has_value());
  const pike::session::ReadModelBase snap = (*runtime)->Session().Snapshot();
  REQUIRE(snap.records.size() == 3);
  const auto* assistant =
      std::get_if<pike::session::AssistantTurnRecord>(&snap.records[1].record);
  REQUIRE(assistant != nullptr);
  CHECK(assistant->text == "Hello, world 🎉");
  CHECK(std::holds_alternative<pike::session::RunOutcomeRecord>(
      snap.records[2].record));

  // SwitchModel succeeds on mock and keeps active model empty for mock.
  REQUIRE((*runtime)->SwitchModel("mock").has_value());
  CHECK((*runtime)->ActiveModel().empty());

  // Failed SwitchSession leaves the active session untouched.
  const auto bad_switch = (*runtime)->SwitchSession(
      pike::session::SessionOpenSpec::Resume("s-does-not-exist"));
  REQUIRE_FALSE(bad_switch.has_value());
  CHECK(bad_switch.error().code == pike::ErrorCode::kNotFound);
  CHECK((*runtime)->Session().Snapshot().session_id == first_session_id);

  // Successful SwitchSession reuses the runtime's journal path override.
  REQUIRE((*runtime)
              ->SwitchSession(pike::session::SessionOpenSpec::New("second"))
              .has_value());
  CHECK((*runtime)->Session().Snapshot().session_id != first_session_id);
  CHECK((*runtime)->JournalPath() == db_path);
}

TEST_CASE(
    "FrontendRuntime: invalid PIKE_RECOVERY_MAX_RETRIES fails uniformly for "
    "all frontends") {
  TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());

  ScopedEnv env_provider{"PIKE_PROVIDER", std::string{"mock"}};
  ScopedEnv env_sse{"PIKE_MOCK_SSE", HelloFixturePath()};
  ScopedEnv env_err{"PIKE_MOCK_ERROR", std::nullopt};
  ScopedEnv env_workspace{"PIKE_WORKSPACE", dir.Path()};
  ScopedEnv env_mcp{"PIKE_MCP_CONFIG", std::nullopt};
  ScopedEnv env_xdg{"XDG_CONFIG_HOME", dir.Path()};

  SUBCASE("negative value rejected") {
    ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"-1"}};
    auto runtime = FrontendRuntime::Open(FrontendRuntime::Options{
        .session =
            pike::session::SessionOpenSpec{
                .title = "bad-retry",
                .journal_path = dir.Path() + "/sessions.sqlite3",
            },
    });
    REQUIRE_FALSE(runtime.has_value());
    CHECK(runtime.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(runtime.error().message ==
          "PIKE_RECOVERY_MAX_RETRIES must be a non-negative integer");
  }

  SUBCASE("non-numeric value rejected") {
    ScopedEnv env_retries{"PIKE_RECOVERY_MAX_RETRIES", std::string{"abc"}};
    auto runtime = FrontendRuntime::Open(FrontendRuntime::Options{
        .session =
            pike::session::SessionOpenSpec{
                .title = "bad-retry-2",
                .journal_path = dir.Path() + "/sessions.sqlite3",
            },
    });
    REQUIRE_FALSE(runtime.has_value());
    CHECK(runtime.error().code == pike::ErrorCode::kInvalidArgument);
  }
}
