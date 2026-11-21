#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "../session/TempSessionDb.hpp"
#include "PikeE2ERunner.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <sys/stat.h>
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
      const std::string cmd = "rm -rf '" + path_ + "'";
      if (std::system(cmd.c_str()) != 0) {
        // Best-effort cleanup.
      }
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
    "Session E2E: pike sessions lists a persisted JSONL v3 session and "
    "--session / --continue continue it") {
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

  auto writer = pike::session::JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());
  auto listed = writer->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  const std::string session_id = (*listed)[0].session_id;
  const std::string session_file = (*listed)[0].path;
  CHECK((*listed)[0].name == "my named session");
  CHECK((*listed)[0].title == "my named session");
  CHECK(session_file.ends_with(".jsonl"));
  // SystemMessage + UserPrompt + AssistantTurn (all `type: "message"` entries,
  // matching pi's SessionInfo.messageCount).
  CHECK((*listed)[0].message_count == 3);

  const RunResult sessions = RunPike({"sessions"}, env_first);
  CHECK(sessions.exit_code == 0);
  CHECK(sessions.stdout_text.find(session_id) != std::string::npos);
  CHECK(sessions.stdout_text.find("my named session") != std::string::npos);
  CHECK(sessions.stderr_text.empty());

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

  // --session also accepts a direct file path.
  const RunResult by_path =
      RunPike({"--session", session_file, "--print", "fourth prompt"},
              MockEnv(temp.path(), capture_continue.path()));
  CHECK(by_path.exit_code == 0);

  auto snapshot = writer->LoadSession(session_id);
  REQUIRE(snapshot.has_value());
  const auto* last_assistant = std::get_if<pike::session::AssistantTurnRecord>(
      &snapshot->records.back().record);
  REQUIRE(last_assistant != nullptr);
  CHECK(last_assistant->stop_reason == "stop");
}

TEST_CASE(
    "Session E2E: --fork creates a new session file linked via parentSession "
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

  auto writer = pike::session::JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());
  auto listed = writer->ListSessions();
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

  // The forked run carried the origin conversation into its first request.
  const auto fork_request =
      ReadJsonFile(capture_fork.path() + "/request-0.json");
  REQUIRE(fork_request.has_value());
  const auto& fork_messages = (*fork_request)["messages"].get_array();
  REQUIRE(fork_messages.size() == 3);
  CHECK(fork_messages[0]["content"].get_string() == "origin prompt");
  CHECK(fork_messages[1]["role"].get_string() == "assistant");
  CHECK(fork_messages[2]["content"].get_string() == "forked prompt");

  // Two sessions now exist: origin is untouched, fork points to parentSession.
  auto after_list = writer->ListSessions();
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

  // --no-session must not create the session directory or any file.
  const RunResult ephemeral =
      RunPike({"--no-session", "--session-dir", temp.path(), "--print",
               "ephemeral prompt"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
  CHECK(ephemeral.exit_code == 0);
  CHECK(!std::filesystem::exists(temp.path()));

  // --session-id creates a new session with the requested ID, then reuses it.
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

TEST_CASE(
    "Session E2E: sessions and CLI session flags surface typed configuration "
    "errors") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());

  const RunResult empty =
      RunPike({"sessions"}, {"PIKE_SESSION_DIR=" + temp.path()});
  CHECK(empty.exit_code == 0);
  CHECK(empty.stdout_text.find("No sessions recorded.") != std::string::npos);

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
    "Session E2E: pike sessions does not create a directory that never "
    "existed") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  const std::string path = temp.path();

  const RunResult result = RunPike({"sessions"}, {"PIKE_SESSION_DIR=" + path});
  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text.find("No sessions recorded.") != std::string::npos);
  CHECK(result.stderr_text.empty());
  CHECK(!std::filesystem::exists(path));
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

  const RunResult listed =
      RunPike({"sessions"}, {"PIKE_SESSION_DIR=" + temp.path()});
  CHECK(listed.exit_code == 0);
  CHECK(listed.stdout_text.find("No sessions recorded.") != std::string::npos);
  CHECK(listed.stderr_text.empty());
}

TEST_CASE(
    "Session E2E: pike sessions lists JSONL sessions inside a read-only "
    "directory") {
  if (::geteuid() == 0) {
    return;  // Root bypasses directory permissions.
  }
  pike::test::TempSessionDb temp;
  TempDir capture{"/tmp/pike-session-capture-XXXXXX"};
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture.path().empty());

  const RunResult first = RunPike({"--print", "first prompt"},
                                  MockEnv(temp.path(), capture.path()));
  REQUIRE(first.exit_code == 0);

  REQUIRE(::chmod(temp.path().c_str(), 0555) == 0);
  const RunResult listed =
      RunPike({"sessions"}, {"PIKE_SESSION_DIR=" + temp.path()});
  REQUIRE(::chmod(temp.path().c_str(), 0755) == 0);

  CHECK(listed.exit_code == 0);
  CHECK(listed.stdout_text.find("first prompt") != std::string::npos);
  CHECK(listed.stderr_text.empty());
}
