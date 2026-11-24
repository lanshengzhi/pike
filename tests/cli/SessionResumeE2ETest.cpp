#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "../session/TempSessionDb.hpp"
#include "ConversationHistory.hpp"
#include "PikeE2ERunner.hpp"
#include "SqliteSessionStore.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

using pike::test::RunPike;
using pike::test::RunResult;

class TempDir {
 public:
  explicit TempDir(const char* tmpl) {
    std::vector<char> buf(tmpl, tmpl + std::strlen(tmpl) + 1);
    if (::mkdtemp(buf.data()) != nullptr) {
      path_ = buf.data();
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& path() const { return path_; }

 private:
  std::string path_{};
};

std::string HelloFixturePath() {
  return std::string{PIKE_TEST_FIXTURE_DIR} + "/mock_openai_hello.sse";
}

std::string ReadFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    return {};
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    content.append(buf, n);
  }
  std::fclose(f);
  return content;
}

std::optional<glz::generic> ReadJsonFile(const std::string& path) {
  const std::string text = ReadFile(path);
  if (text.empty()) {
    return std::nullopt;
  }
  glz::generic doc{};
  if (glz::read_json(doc, text)) {
    return std::nullopt;
  }
  return doc;
}

std::vector<std::string> MockEnv(const std::string& session_dir,
                                 const std::string& capture_dir) {
  return {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
          "PIKE_SESSION_DIR=" + session_dir,
          "PIKE_MOCK_CAPTURE_DIR=" + capture_dir};
}

}  // namespace

TEST_CASE(
    "Session E2E: SQLite WAL session persistence, --session, --continue, and "
    "--export JSONL import") {
  pike::test::TempSessionDb temp;
  TempDir capture_first{"/tmp/pike-session-capture-XXXXXX"};
  TempDir capture_session{"/tmp/pike-session-capture-XXXXXX"};
  TempDir capture_continue{"/tmp/pike-session-capture-XXXXXX"};
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture_first.path().empty());
  REQUIRE(!capture_session.path().empty());
  REQUIRE(!capture_continue.path().empty());

  const std::vector<std::string> env_first =
      MockEnv(temp.path(), capture_first.path());
  const RunResult first =
      RunPike({"--print", "-n", "my named session", "first prompt"}, env_first);
  CHECK(first.exit_code == 0);
  CHECK(first.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(first.stderr_text.empty());

  auto store = pike::session::SqliteSessionStore::Open(temp.path());
  REQUIRE(store.has_value());
  auto listed = store->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  const std::string session_id = (*listed)[0].session_id;
  const std::string session_locator = (*listed)[0].path;
  CHECK((*listed)[0].name == "my named session");
  CHECK((*listed)[0].title == "my named session");
  CHECK(pike::session::SplitSessionLocator(session_locator).has_value());
  // UserPrompt + AssistantTurn counted as messages.
  CHECK((*listed)[0].message_count == 2);

  // --session accepts a prefix of the session ID.
  const std::string prefix = session_id.substr(0, 8);
  const RunResult resumed =
      RunPike({"--session", prefix, "--print", "second prompt"},
              MockEnv(temp.path(), capture_session.path()));
  CHECK(resumed.exit_code == 0);
  CHECK(resumed.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(resumed.stderr_text.empty());

  const auto request = ReadJsonFile(capture_session.path() + "/request-0.json");
  REQUIRE(request.has_value());
  const auto& messages = (*request)["messages"].get_array();
  REQUIRE(messages.size() == 3);
  CHECK(messages[0]["role"].get_string() == "user");
  CHECK(messages[0]["content"].get_string() == "first prompt");
  CHECK(messages[1]["role"].get_string() == "assistant");
  CHECK(messages[1]["content"].get_string() == "Hello, world \xf0\x9f\x8e\x89");
  CHECK(messages[2]["role"].get_string() == "user");
  CHECK(messages[2]["content"].get_string() == "second prompt");

  // -c / --continue resumes the most recent session in the session dir.
  const RunResult cont = RunPike({"-c", "--print", "third prompt"},
                                 MockEnv(temp.path(), capture_continue.path()));
  CHECK(cont.exit_code == 0);
  CHECK(cont.stderr_text.empty());

  const auto cont_request =
      ReadJsonFile(capture_continue.path() + "/request-0.json");
  REQUIRE(cont_request.has_value());
  const auto& cont_messages = (*cont_request)["messages"].get_array();
  REQUIRE(cont_messages.size() == 5);
  CHECK(cont_messages[0]["content"].get_string() == "first prompt");
  CHECK(cont_messages[2]["content"].get_string() == "second prompt");
  CHECK(cont_messages[4]["content"].get_string() == "third prompt");

  // --session also accepts a direct <db>#<id> locator.
  const RunResult by_locator =
      RunPike({"--session", session_locator, "--print", "fourth prompt"},
              MockEnv(temp.path(), capture_continue.path()));
  CHECK(by_locator.exit_code == 0);

  auto snapshot = store->LoadSession(session_id);
  REQUIRE(snapshot.has_value());
  const auto* last_assistant = std::get_if<pike::session::AssistantTurnRecord>(
      &snapshot->records.back().record);
  REQUIRE(last_assistant != nullptr);
  CHECK(last_assistant->stop_reason == "stop");

  // --export writes a portable pike_session_v1 JSONL file that --session can
  // import into a brand-new session directory!
  const std::string export_jsonl = temp.path() + "/exported.jsonl";
  const RunResult exported =
      RunPike({"--session", session_id, "--export", export_jsonl},
              MockEnv(temp.path(), capture_continue.path()));
  CHECK(exported.exit_code == 0);
  std::error_code ec;
  CHECK(std::filesystem::is_regular_file(export_jsonl, ec));

  pike::test::TempSessionDb imported_db;
  TempDir capture_import{"/tmp/pike-session-capture-XXXXXX"};
  const RunResult imported_run =
      RunPike({"--session", export_jsonl, "--print", "fifth prompt"},
              MockEnv(imported_db.path(), capture_import.path()));
  CHECK(imported_run.exit_code == 0);
  const auto imp_req = ReadJsonFile(capture_import.path() + "/request-0.json");
  REQUIRE(imp_req.has_value());
  CHECK((*imp_req)["messages"].get_array().size() == 9);

  // `pike session list|search|export|import|delete` subcommands operate on the
  // SQLite store cleanly.
  const RunResult cli_list =
      RunPike({"session", "list", "--all", "--session-dir", temp.path()},
              {"PIKE_PROVIDER=mock"});
  CHECK(cli_list.exit_code == 0);
  CHECK(cli_list.stdout_text.find(session_id) != std::string::npos);
  CHECK(cli_list.stdout_text.find("my named session") != std::string::npos);

  const RunResult cli_search = RunPike({"session", "search", "fourth prompt",
                                        "--all", "--session-dir", temp.path()},
                                       {"PIKE_PROVIDER=mock"});
  CHECK(cli_search.exit_code == 0);
  CHECK(cli_search.stdout_text.find(session_id) != std::string::npos);

  const std::string subcmd_jsonl = temp.path() + "/subcmd-export.jsonl";
  const RunResult cli_export =
      RunPike({"session", "export", session_id, subcmd_jsonl, "--session-dir",
               temp.path()},
              {"PIKE_PROVIDER=mock"});
  CHECK(cli_export.exit_code == 0);
  CHECK(std::filesystem::is_regular_file(subcmd_jsonl, ec));

  pike::test::TempSessionDb subcmd_import_db;
  const RunResult cli_import =
      RunPike({"session", "import", subcmd_jsonl, "--session-dir",
               subcmd_import_db.path()},
              {"PIKE_PROVIDER=mock"});
  CHECK(cli_import.exit_code == 0);
  CHECK(cli_import.stdout_text.find("Imported session:") != std::string::npos);

  const RunResult cli_delete =
      RunPike({"session", "delete", session_id, "--session-dir",
               subcmd_import_db.path()},
              {"PIKE_PROVIDER=mock"});
  CHECK(cli_delete.exit_code == 0);
  CHECK(cli_delete.stdout_text.find("Deleted session:") != std::string::npos);
}

TEST_CASE(
    "Session E2E: --fork creates a new session linked via parentSession "
    "and leaves the source untouched") {
  pike::test::TempSessionDb temp;
  TempDir capture_first{"/tmp/pike-session-capture-XXXXXX"};
  TempDir capture_fork{"/tmp/pike-session-capture-XXXXXX"};
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture_first.path().empty());
  REQUIRE(!capture_fork.path().empty());

  const RunResult first = RunPike({"--print", "origin prompt"},
                                  MockEnv(temp.path(), capture_first.path()));
  REQUIRE(first.exit_code == 0);

  auto store = pike::session::SqliteSessionStore::Open(temp.path());
  REQUIRE(store.has_value());
  auto listed = store->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  const std::string origin_id = (*listed)[0].session_id;
  const std::string origin_path = (*listed)[0].path;
  const std::size_t origin_records_before = (*listed)[0].record_count;

  const RunResult forked =
      RunPike({"--fork", origin_id, "--print", "forked prompt"},
              MockEnv(temp.path(), capture_fork.path()));
  CHECK(forked.exit_code == 0);
  CHECK(forked.stderr_text.empty());

  const auto fork_request =
      ReadJsonFile(capture_fork.path() + "/request-0.json");
  REQUIRE(fork_request.has_value());
  const auto& fork_messages = (*fork_request)["messages"].get_array();
  REQUIRE(fork_messages.size() == 3);
  CHECK(fork_messages[0]["content"].get_string() == "origin prompt");
  CHECK(fork_messages[1]["role"].get_string() == "assistant");
  CHECK(fork_messages[2]["content"].get_string() == "forked prompt");

  auto after_list = store->ListSessions();
  REQUIRE(after_list.has_value());
  REQUIRE(after_list->size() == 2);
  std::string forked_id;
  for (const auto& s : *after_list) {
    if (s.session_id == origin_id) {
      CHECK(s.record_count == origin_records_before);
    } else {
      forked_id = s.session_id;
      CHECK(s.parent_session_path == origin_path);
      CHECK(s.record_count == origin_records_before + 2);
    }
  }
  REQUIRE(!forked_id.empty());
}

TEST_CASE(
    "Session E2E: --session-id creates and reuses an explicit ID and "
    "--no-session writes nothing to disk") {
  pike::test::TempSessionDb temp;
  TempDir capture{"/tmp/pike-session-capture-XXXXXX"};
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture.path().empty());

  std::error_code ec;
  const RunResult ephemeral =
      RunPike({"--no-session", "--session-dir", temp.path(), "--print",
               "ephemeral prompt"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
  CHECK(ephemeral.exit_code == 0);
  CHECK(!std::filesystem::exists(temp.path(), ec));

  const RunResult first =
      RunPike({"--session-id", "my-custom.id_1", "--session-dir", temp.path(),
               "--print", "first"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
  CHECK(first.exit_code == 0);

  const RunResult second =
      RunPike({"--session-id", "my-custom.id_1", "--session-dir", temp.path(),
               "--print", "second"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
               "PIKE_MOCK_CAPTURE_DIR=" + capture.path()});
  CHECK(second.exit_code == 0);

  const auto req = ReadJsonFile(capture.path() + "/request-0.json");
  REQUIRE(req.has_value());
  const auto& msgs = (*req)["messages"].get_array();
  REQUIRE(msgs.size() == 3);
  CHECK(msgs[0]["content"].get_string() == "first");
  CHECK(msgs[2]["content"].get_string() == "second");

  auto listed = pike::session::ListPersistedSessions(temp.path());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].session_id == "my-custom.id_1");
}

TEST_CASE("Session E2E: CLI session flags surface typed configuration errors") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());

  const RunResult missing =
      RunPike({"--session", "s-missing", "--print", "hello"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DIR=" + temp.path()});
  CHECK(missing.exit_code == 2);
  CHECK(missing.stderr_text.find("does not exist") != std::string::npos);

  const RunResult fork_conflict =
      RunPike({"--fork", "s-1", "--continue", "--print", "hello"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DIR=" + temp.path()});
  CHECK(fork_conflict.exit_code == 2);
  CHECK(fork_conflict.stderr_text.find("--fork cannot be combined with") !=
        std::string::npos);

  const RunResult sid_conflict =
      RunPike({"--session-id", "id1", "--session", "s-1", "--print", "hello"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DIR=" + temp.path()});
  CHECK(sid_conflict.exit_code == 2);
  CHECK(sid_conflict.stderr_text.find("--session-id cannot be combined with") !=
        std::string::npos);

  const RunResult bad_sid =
      RunPike({"--session-id", "../escape", "--print", "hello"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DIR=" + temp.path()});
  CHECK(bad_sid.exit_code == 2);
  CHECK(bad_sid.stderr_text.find("Session id must be non-empty") !=
        std::string::npos);

  const RunResult resume_non_tty =
      RunPike({"--resume"}, {"PIKE_SESSION_DIR=" + temp.path()});
  CHECK(resume_non_tty.exit_code == 2);
  CHECK(resume_non_tty.stderr_text.find(
            "--resume requires an interactive terminal") != std::string::npos);
}

TEST_CASE(
    "Session E2E: ListPersistedSessions does not create a directory that never "
    "existed") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  const std::string path = temp.path();

  std::error_code ec;
  const auto listed = pike::session::ListPersistedSessions(path);
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
  CHECK(!std::filesystem::exists(path, ec));
}

TEST_CASE("Session E2E: an early failed run leaves no empty session listed") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());

  const RunResult aborted =
      RunPike({"--print", "aborted prompt"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DIR=" + temp.path(),
               "PIKE_MOCK_ERROR=RateLimited:mock aborted before any record",
               "PIKE_RECOVERY_MAX_RETRIES=0"});
  CHECK(aborted.exit_code != 0);
  CHECK(aborted.stderr_text.find("Error[RateLimited]") != std::string::npos);

  const auto listed = pike::session::ListPersistedSessions(temp.path());
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
}

TEST_CASE(
    "Session E2E: ListPersistedSessions lists SQLite sessions inside a "
    "read-only directory") {
  if (::geteuid() == 0) {
    return;
  }
  pike::test::TempSessionDb temp;
  TempDir capture{"/tmp/pike-session-capture-XXXXXX"};
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture.path().empty());

  const RunResult first = RunPike({"--print", "first prompt"},
                                  MockEnv(temp.path(), capture.path()));
  REQUIRE(first.exit_code == 0);

  REQUIRE(::chmod(temp.path().c_str(), 0555) == 0);
  const auto listed = pike::session::ListPersistedSessions(temp.path());
  REQUIRE(::chmod(temp.path().c_str(), 0755) == 0);

  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].title == "first prompt");
}
