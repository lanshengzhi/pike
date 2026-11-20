#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "../session/TempSessionDb.hpp"
#include "PikeE2ERunner.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"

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
  TempDir(const char* tmpl) {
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

std::vector<std::string> MockEnv(const std::string& db,
                                 const std::string& capture_dir) {
  return {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
          "PIKE_SESSION_DB=" + db, "PIKE_MOCK_CAPTURE_DIR=" + capture_dir};
}

}  // namespace

TEST_CASE(
    "Session E2E: pike sessions lists a persisted session and --resume "
    "continues its branch") {
  pike::test::TempSessionDb temp;
  TempDir capture_first{"/tmp/pike-session-capture-XXXXXX"};
  TempDir capture_resume{"/tmp/pike-session-capture-XXXXXX"};
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture_first.path().empty());
  REQUIRE(!capture_resume.path().empty());

  const std::vector<std::string> env_first =
      MockEnv(temp.path(), capture_first.path());
  const RunResult first = RunPike({"--print", "first prompt"}, env_first);
  CHECK(first.exit_code == 0);
  CHECK(first.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(first.stderr_text.empty());

  auto writer = pike::session::JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());
  auto listed = writer->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  const std::string session_id = (*listed)[0].session_id;
  CHECK((*listed)[0].title == "first prompt");
  // prompt, assistant, and the run's terminal outcome marker (ADR-0007).
  CHECK((*listed)[0].record_count == 3);

  const RunResult sessions = RunPike({"sessions"}, env_first);
  CHECK(sessions.exit_code == 0);
  CHECK(sessions.stdout_text.find(session_id) != std::string::npos);
  CHECK(sessions.stdout_text.find("first prompt") != std::string::npos);
  CHECK(sessions.stderr_text.empty());

  const RunResult resumed =
      RunPike({"--resume", session_id, "--print", "second prompt"},
              MockEnv(temp.path(), capture_resume.path()));
  CHECK(resumed.exit_code == 0);
  CHECK(resumed.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(resumed.stderr_text.empty());

  // A brand-new process reloaded the branch and sent it to the adapter before
  // the new prompt: user, assistant, user.
  const auto request = ReadJsonFile(capture_resume.path() + "/request-0.json");
  REQUIRE(request.has_value());
  const auto& messages = (*request)["messages"].get_array();
  REQUIRE(messages.size() == 3);
  CHECK(messages[0]["role"].get_string() == "user");
  CHECK(messages[0]["content"].get_string() == "first prompt");
  CHECK(messages[1]["role"].get_string() == "assistant");
  CHECK(messages[1]["content"].get_string() == "Hello, world \xf0\x9f\x8e\x89");
  CHECK(messages[2]["role"].get_string() == "user");
  CHECK(messages[2]["content"].get_string() == "second prompt");

  auto snapshot = writer->LoadSession(session_id);
  REQUIRE(snapshot.has_value());
  REQUIRE(snapshot->records.size() == 6);
  // The journal mirrors each run's terminal outcome: completed with the
  // final turn's stop reason (ADR-0007).
  CHECK(snapshot->records[2].record ==
        pike::session::ConversationRecord{pike::session::RunOutcomeRecord{
            .outcome = "completed", .finish_reason = "stop"}});
  CHECK(snapshot->records[5].record ==
        pike::session::ConversationRecord{pike::session::RunOutcomeRecord{
            .outcome = "completed", .finish_reason = "stop"}});
  CHECK(snapshot->records[3].parent_id == snapshot->records[2].id);
  CHECK(snapshot->records[4].parent_id == snapshot->records[3].id);
  CHECK(snapshot->records[5].parent_id == snapshot->records[4].id);
  CHECK(snapshot->summary.active_record_id == snapshot->records[5].id);

  auto history = pike::session::ConversationHistory::Load(*writer, session_id);
  REQUIRE(history.has_value());
  REQUIRE(history->ActiveRecords().size() == 6);
  CHECK(std::get<pike::session::UserPromptRecord>(history->ActiveRecords()[3])
            .text == "second prompt");
}

TEST_CASE(
    "Session E2E: --fork branches from an earlier record and later resumes "
    "follow the fork") {
  pike::test::TempSessionDb temp;
  TempDir capture_first{"/tmp/pike-session-capture-XXXXXX"};
  TempDir capture_fork{"/tmp/pike-session-capture-XXXXXX"};
  TempDir capture_after{"/tmp/pike-session-capture-XXXXXX"};
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture_first.path().empty());
  REQUIRE(!capture_fork.path().empty());
  REQUIRE(!capture_after.path().empty());

  const RunResult first = RunPike({"--print", "first prompt"},
                                  MockEnv(temp.path(), capture_first.path()));
  REQUIRE(first.exit_code == 0);

  auto writer = pike::session::JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());
  auto listed = writer->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  const std::string session_id = (*listed)[0].session_id;
  auto initial = writer->LoadSession(session_id);
  REQUIRE(initial.has_value());
  REQUIRE(initial->records.size() == 3);
  const std::string root_prompt_id = initial->records[0].id;

  // Fork from the first prompt: the old assistant answer must not enter the
  // new branch's compiled context.
  const RunResult forked = RunPike({"--resume", session_id, "--fork",
                                    root_prompt_id, "--print", "forked prompt"},
                                   MockEnv(temp.path(), capture_fork.path()));
  CHECK(forked.exit_code == 0);
  CHECK(forked.stderr_text.empty());

  const auto fork_request =
      ReadJsonFile(capture_fork.path() + "/request-0.json");
  REQUIRE(fork_request.has_value());
  const auto& fork_messages = (*fork_request)["messages"].get_array();
  REQUIRE(fork_messages.size() == 2);
  CHECK(fork_messages[0]["content"].get_string() == "first prompt");
  CHECK(fork_messages[1]["content"].get_string() == "forked prompt");

  auto branched = writer->LoadSession(session_id);
  REQUIRE(branched.has_value());
  REQUIRE(branched->records.size() == 6);
  CHECK(branched->records[3].parent_id == root_prompt_id);
  CHECK(branched->records[4].parent_id == branched->records[3].id);
  CHECK(branched->records[5].parent_id == branched->records[4].id);
  CHECK(branched->records[5].record ==
        pike::session::ConversationRecord{pike::session::RunOutcomeRecord{
            .outcome = "completed", .finish_reason = "stop"}});
  CHECK(branched->summary.active_record_id == branched->records[5].id);

  auto history = pike::session::ConversationHistory::Load(*writer, session_id);
  REQUIRE(history.has_value());
  CHECK(history->LineageIds().size() == 4);
  CHECK(history->LineageIds()[0] == root_prompt_id);
  const auto active = history->ActiveRecords();
  REQUIRE(active.size() == 4);
  CHECK(std::get<pike::session::UserPromptRecord>(active[1]).text ==
        "forked prompt");

  // A later resume continues the forked branch tip, not the abandoned one.
  const RunResult after =
      RunPike({"--resume", session_id, "--print", "after fork"},
              MockEnv(temp.path(), capture_after.path()));
  CHECK(after.exit_code == 0);
  const auto after_request =
      ReadJsonFile(capture_after.path() + "/request-0.json");
  REQUIRE(after_request.has_value());
  const auto& after_messages = (*after_request)["messages"].get_array();
  REQUIRE(after_messages.size() == 4);
  CHECK(after_messages[0]["content"].get_string() == "first prompt");
  CHECK(after_messages[1]["content"].get_string() == "forked prompt");
  CHECK(after_messages[2]["role"].get_string() == "assistant");
  CHECK(after_messages[3]["content"].get_string() == "after fork");
}

TEST_CASE(
    "Session E2E: sessions and resume surface typed configuration errors") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());

  const RunResult empty =
      RunPike({"sessions"}, {"PIKE_SESSION_DB=" + temp.path()});
  CHECK(empty.exit_code == 0);
  CHECK(empty.stdout_text.find("No sessions recorded.") != std::string::npos);

  const RunResult missing =
      RunPike({"--resume", "s-missing", "--print", "hello"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DB=" + temp.path()});
  CHECK(missing.exit_code == 2);
  CHECK(missing.stderr_text.find("does not exist") != std::string::npos);

  const RunResult fork_without_resume =
      RunPike({"--fork", "r-missing", "--print", "hello"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DB=" + temp.path()});
  CHECK(fork_without_resume.exit_code == 2);
  CHECK(fork_without_resume.stderr_text.find("--fork requires --resume") !=
        std::string::npos);

  const RunResult resume_without_print =
      RunPike({"--resume", "s-missing"}, {"PIKE_SESSION_DB=" + temp.path()});
  CHECK(resume_without_print.exit_code == 2);
  CHECK(resume_without_print.stderr_text.find("--resume requires --print") !=
        std::string::npos);
}

TEST_CASE(
    "Session E2E: pike sessions does not create a journal that never existed") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  const std::string path = temp.path();

  const RunResult result = RunPike({"sessions"}, {"PIKE_SESSION_DB=" + path});
  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text.find("No sessions recorded.") != std::string::npos);
  CHECK(result.stderr_text.empty());
  CHECK(!std::filesystem::exists(path));
  CHECK(!std::filesystem::exists(path + "-wal"));
  CHECK(!std::filesystem::exists(path + "-shm"));
}

TEST_CASE("Session E2E: an aborted run leaves no empty session listed") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());

  const RunResult aborted =
      RunPike({"--print", "aborted prompt"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DB=" + temp.path(),
               "PIKE_MOCK_ERROR=RateLimited:mock aborted before any record",
               "PIKE_RECOVERY_MAX_RETRIES=0"});
  CHECK(aborted.exit_code != 0);
  CHECK(aborted.stderr_text.find("Error[RateLimited]") != std::string::npos);

  const RunResult listed =
      RunPike({"sessions"}, {"PIKE_SESSION_DB=" + temp.path()});
  CHECK(listed.exit_code == 0);
  CHECK(listed.stdout_text.find("No sessions recorded.") != std::string::npos);
  CHECK(listed.stderr_text.empty());
}

TEST_CASE(
    "Session E2E: pike sessions lists a journal inside a read-only directory") {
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

  REQUIRE(::chmod(temp.dir().c_str(), 0555) == 0);
  const RunResult listed =
      RunPike({"sessions"}, {"PIKE_SESSION_DB=" + temp.path()});
  REQUIRE(::chmod(temp.dir().c_str(), 0755) == 0);

  CHECK(listed.exit_code == 0);
  CHECK(listed.stdout_text.find("first prompt") != std::string::npos);
  CHECK(listed.stderr_text.empty());
}
