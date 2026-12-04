#include "PikeE2ERunner.hpp"
#include "TestDsl.hpp"
#include "pike/support/Json.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pike::test::HelloFixturePath;
using pike::test::ParseJson;
using pike::test::ReadFileOrEmpty;
using pike::test::ReadJsonFile;
using pike::test::RunPike;
using pike::test::TempDir;
using pike::test::TempSessionDir;

std::vector<std::string> MockEnv(const std::string& session_dir,
                                 const std::string& capture_dir) {
  return {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
          "PIKE_SESSION_DIR=" + session_dir,
          "PIKE_MOCK_CAPTURE_DIR=" + capture_dir};
}

struct ListedSession {
  std::string id;
  std::size_t messages{};
};

std::vector<ListedSession> ListSessions(const std::string& session_dir) {
  const auto res =
      RunPike({"session", "list", "--all", "--session-dir", session_dir},
              {"PIKE_PROVIDER=mock"});
  REQUIRE(res.exit_code == 0);
  CHECK(res.stderr_text.empty());
  std::istringstream output{res.stdout_text};
  std::vector<ListedSession> sessions;
  for (std::string line; std::getline(output, line);) {
    std::istringstream row{line};
    ListedSession s;
    if (row >> s.id >> s.messages) sessions.push_back(std::move(s));
  }
  return sessions;
}

void ExportSession(const std::string& id, const std::string& output,
                   const std::string& session_dir) {
  const auto res =
      RunPike({"session", "export", id, output, "--session-dir", session_dir},
              {"PIKE_PROVIDER=mock"});
  REQUIRE(res.exit_code == 0);
  CHECK(res.stderr_text.empty());
  std::error_code ec;
  CHECK(std::filesystem::is_regular_file(output, ec));
}

pike::json::Value RequireRequestMessages(const std::string& capture_dir,
                                         std::size_t expected_size) {
  auto req = ReadJsonFile(capture_dir + "/request-0.json");
  REQUIRE(req.has_value());
  const auto* msgs = req->GetArray("messages");
  REQUIRE(msgs != nullptr);
  REQUIRE(msgs->size() == expected_size);
  return std::move(*req);
}

}  // namespace

TEST_CASE(
    "Session E2E: named conversations can be listed, searched, and resumed") {
  TempSessionDir session_dir;
  TempDir first_capture;
  const auto first = RunPike({"-p", "-n", "my named session", "first prompt"},
                             MockEnv(session_dir.path(), first_capture.Path()));
  REQUIRE(first.exit_code == 0);
  CHECK(first.stdout_text == "Hello, world \xf0\x9f\x8e\x89\n");
  CHECK(first.stderr_text.empty());
  const auto listed = ListSessions(session_dir.path());
  REQUIRE(listed.size() == 1);
  const auto& [session_id, message_count] = listed.front();
  CHECK(message_count == 2);

  SUBCASE("lists the session name and searches its user messages") {
    const auto listing = RunPike(
        {"session", "list", "--all", "--session-dir", session_dir.path()},
        {"PIKE_PROVIDER=mock"});
    CHECK(listing.exit_code == 0);
    CHECK(listing.stdout_text.find("my named session") != std::string::npos);
    const auto search = RunPike({"session", "search", "first prompt", "--all",
                                 "--session-dir", session_dir.path()},
                                {"PIKE_PROVIDER=mock"});
    CHECK(search.exit_code == 0);
    CHECK(search.stdout_text.find(session_id) != std::string::npos);
  }

  SUBCASE("resumes by ID prefix and continues the most recent conversation") {
    TempDir resume_capture;
    const auto resumed =
        RunPike({"-p", "--session", session_id.substr(0, 8), "second prompt"},
                MockEnv(session_dir.path(), resume_capture.Path()));
    REQUIRE(resumed.exit_code == 0);
    CHECK(resumed.stdout_text == first.stdout_text);
    CHECK(resumed.stderr_text.empty());
    const auto req = RequireRequestMessages(resume_capture.Path(), 3);
    const auto& msgs = *req.GetArray("messages");
    CHECK(msgs[0].GetString("role") == "user");
    CHECK(msgs[0].GetString("content") == "first prompt");
    CHECK(msgs[1].GetString("role") == "assistant");
    const auto assistant_content = msgs[1].GetString("content");
    REQUIRE(assistant_content.has_value());
    CHECK(std::string{*assistant_content} + "\n" == first.stdout_text);
    CHECK(msgs[2].GetString("role") == "user");
    CHECK(msgs[2].GetString("content") == "second prompt");

    TempDir continue_capture;
    const auto continued =
        RunPike({"-p", "-c", "third prompt"},
                MockEnv(session_dir.path(), continue_capture.Path()));
    REQUIRE(continued.exit_code == 0);
    CHECK(continued.stderr_text.empty());
    const auto cont = RequireRequestMessages(continue_capture.Path(), 5);
    const auto& history = *cont.GetArray("messages");
    CHECK(history[0].GetString("content") == "first prompt");
    CHECK(history[2].GetString("content") == "second prompt");
    CHECK(history[4].GetString("content") == "third prompt");
  }

  SUBCASE(
      "an exported session can be reopened or imported into another session "
      "directory") {
    TempDir export_dir;
    const std::string exported = export_dir.Path() + "/exported.jsonl";
    ExportSession(session_id, exported, session_dir.path());
    TempSessionDir destination;

    SUBCASE("opens an exported JSONL locator directly") {
      TempDir capture;
      const auto opened = RunPike({"-p", "--session", exported, "after export"},
                                  MockEnv(destination.path(), capture.Path()));
      REQUIRE(opened.exit_code == 0);
      CHECK(opened.stderr_text.empty());
      const auto req = RequireRequestMessages(capture.Path(), 3);
      const auto& history = *req.GetArray("messages");
      CHECK(history.front().GetString("content") == "first prompt");
      CHECK(history.back().GetString("content") == "after export");
    }

    SUBCASE("import makes the session listable and delete removes it") {
      CHECK(ListSessions(destination.path()).empty());
      const auto imported = RunPike(
          {"session", "import", exported, "--session-dir", destination.path()},
          {"PIKE_PROVIDER=mock"});
      REQUIRE(imported.exit_code == 0);
      CHECK(imported.stderr_text.empty());
      const auto imported_sessions = ListSessions(destination.path());
      REQUIRE(imported_sessions.size() == 1);
      CHECK(imported_sessions.front().id == session_id);
      CHECK(imported_sessions.front().messages == message_count);

      const auto deleted = RunPike({"session", "delete", session_id,
                                    "--session-dir", destination.path()},
                                   {"PIKE_PROVIDER=mock"});
      REQUIRE(deleted.exit_code == 0);
      CHECK(deleted.stderr_text.empty());
      CHECK(ListSessions(destination.path()).empty());
      CHECK(ListSessions(session_dir.path()).size() == 1);
    }
  }
}

TEST_CASE(
    "Session E2E: --fork creates a new session linked via parentSession "
    "and leaves the source untouched") {
  TempSessionDir temp;
  TempDir capture_first, capture_fork;
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture_first.Path().empty());
  REQUIRE(!capture_fork.Path().empty());

  REQUIRE(RunPike({"-p", "origin prompt"},
                  MockEnv(temp.path(), capture_first.Path()))
              .exit_code == 0);
  const auto before = ListSessions(temp.path());
  REQUIRE(before.size() == 1);
  const auto& [origin_id, origin_messages] = before.front();

  const auto forked = RunPike({"-p", "--fork", origin_id, "forked prompt"},
                              MockEnv(temp.path(), capture_fork.Path()));
  CHECK(forked.exit_code == 0);
  CHECK(forked.stderr_text.empty());

  const auto fork_req = RequireRequestMessages(capture_fork.Path(), 3);
  const auto& fork_msgs = *fork_req.GetArray("messages");
  CHECK(fork_msgs[0].GetString("content") == "origin prompt");
  CHECK(fork_msgs[1].GetString("role") == "assistant");
  CHECK(fork_msgs[2].GetString("content") == "forked prompt");

  const auto listing = ListSessions(temp.path());
  REQUIRE(listing.size() == 2);
  const auto source = std::ranges::find(listing, origin_id, &ListedSession::id);
  REQUIRE(source != listing.end());
  CHECK(source->messages == origin_messages);
  const auto branched = std::ranges::find_if(
      listing, [&](const auto& row) { return row.id != origin_id; });
  REQUIRE(branched != listing.end());
  CHECK(branched->messages == origin_messages + 2);

  TempDir export_dir;
  const std::string exported = export_dir.Path() + "/fork.jsonl";
  ExportSession(branched->id, exported, temp.path());
  std::istringstream file{ReadFileOrEmpty(exported)};
  std::string line;
  REQUIRE(static_cast<bool>(std::getline(file, line)));
  const auto header = ParseJson(line);
  const auto parent_sv = header.GetString("parentSession");
  REQUIRE(parent_sv.has_value());

  TempDir capture_parent;
  const auto resumed =
      RunPike({"-p", "--session", std::string{*parent_sv}, "resume origin"},
              MockEnv(temp.path(), capture_parent.Path()));
  REQUIRE(resumed.exit_code == 0);
  CHECK(resumed.stderr_text.empty());
  const auto orig_req = RequireRequestMessages(capture_parent.Path(), 3);
  const auto& history = *orig_req.GetArray("messages");
  CHECK(history.front().GetString("content") == "origin prompt");
  CHECK(history.back().GetString("content") == "resume origin");
}

TEST_CASE(
    "Session E2E: --session-id creates and reuses an explicit ID and "
    "--no-session writes nothing to disk") {
  TempSessionDir temp;
  TempDir capture;
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture.Path().empty());

  const std::vector<std::string> base_env{
      "PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()};
  std::error_code ec;
  CHECK(RunPike({"-p", "--no-session", "--session-dir", temp.path(),
                 "ephemeral prompt"},
                base_env)
            .exit_code == 0);
  CHECK(!std::filesystem::exists(temp.path(), ec));

  CHECK(RunPike({"-p", "--session-id", "my-custom.id_1", "--session-dir",
                 temp.path(), "first"},
                base_env)
            .exit_code == 0);
  CHECK(RunPike({"-p", "--session-id", "my-custom.id_1", "--session-dir",
                 temp.path(), "second"},
                {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
                 "PIKE_MOCK_CAPTURE_DIR=" + capture.Path()})
            .exit_code == 0);

  const auto req = RequireRequestMessages(capture.Path(), 3);
  const auto& msgs = *req.GetArray("messages");
  CHECK(msgs[0].GetString("content") == "first");
  CHECK(msgs[2].GetString("content") == "second");

  const auto listed = ListSessions(temp.path());
  REQUIRE(listed.size() == 1);
  CHECK(listed.front().id == "my-custom.id_1");
}

TEST_CASE(
    "Session E2E: CLI rejects missing sessions and conflicting or invalid "
    "session flags") {
  TempSessionDir temp;
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_SESSION_DIR=" + temp.path()};
  for (const auto& args : std::vector<std::vector<std::string>>{
           {"-p", "--session", "s-missing", "hello"},
           {"-p", "--fork", "s-1", "--continue", "hello"},
           {"-p", "--session-id", "id1", "--session", "s-1", "hello"},
           {"-p", "--session-id", "../escape", "hello"},
           {"--resume"}}) {
    CAPTURE(args);
    const auto res = RunPike(args, env);
    CHECK(res.exit_code == 2);
    CHECK(res.stdout_text.empty());
    CHECK_FALSE(res.stderr_text.empty());
  }
  CHECK(ListSessions(temp.path()).empty());
}

TEST_CASE("Session E2E: an early failed run leaves no empty session listed") {
  TempSessionDir temp;
  REQUIRE(!temp.path().empty());
  const auto failed =
      RunPike({"-p", "aborted prompt"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DIR=" + temp.path(),
               "PIKE_MOCK_ERROR=RateLimited:mock aborted before any record",
               "PIKE_RECOVERY_MAX_RETRIES=0"});
  CHECK(failed.exit_code == 1);
  CHECK(failed.stderr_text.find("Error[RateLimited]") != std::string::npos);
  CHECK(ListSessions(temp.path()).empty());
}
