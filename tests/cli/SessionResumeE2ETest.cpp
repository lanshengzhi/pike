#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "../session/TempSessionDir.hpp"
#include "PikeE2ERunner.hpp"
#include "pike/support/Json.hpp"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pike::test::HelloFixturePath;

using pike::test::ReadFileOrEmpty;

using pike::test::TempDir;

using pike::test::RunPike;
using pike::test::RunResult;

std::optional<pike::json::Value> ReadJsonFile(const std::string& path) {
  const std::string text = ReadFileOrEmpty(path);
  if (text.empty()) {
    return std::nullopt;
  }
  auto doc = pike::json::Parse(text);
  if (!doc.has_value()) {
    return std::nullopt;
  }
  return std::move(*doc);
}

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
  const auto result =
      RunPike({"session", "list", "--all", "--session-dir", session_dir},
              {"PIKE_PROVIDER=mock"});
  REQUIRE(result.exit_code == 0);
  CHECK(result.stderr_text.empty());
  std::istringstream output{result.stdout_text};
  std::vector<ListedSession> sessions;
  for (std::string line; std::getline(output, line);) {
    std::istringstream row{line};
    ListedSession session;
    if (row >> session.id >> session.messages) {
      sessions.push_back(std::move(session));
    }
  }
  return sessions;
}

void ExportSession(const std::string& id, const std::string& output,
                   const std::string& session_dir) {
  const auto result =
      RunPike({"session", "export", id, output, "--session-dir", session_dir},
              {"PIKE_PROVIDER=mock"});
  REQUIRE(result.exit_code == 0);
  CHECK(result.stderr_text.empty());
  std::error_code ec;
  CHECK(std::filesystem::is_regular_file(output, ec));
}

}  // namespace

TEST_CASE(
    "Session E2E: named conversations can be listed, searched, and resumed") {
  pike::test::TempSessionDir session_dir;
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
    const auto request =
        ReadJsonFile(resume_capture.Path() + "/request-0.json");
    REQUIRE(request.has_value());
    const auto* messages = request->GetArray("messages");
    REQUIRE(messages != nullptr);
    REQUIRE(messages->size() == 3);
    CHECK((*messages)[0].GetString("role") == "user");
    CHECK((*messages)[0].GetString("content") == "first prompt");
    CHECK((*messages)[1].GetString("role") == "assistant");
    const auto assistant_content = (*messages)[1].GetString("content");
    REQUIRE(assistant_content.has_value());
    CHECK(std::string{*assistant_content} + "\n" == first.stdout_text);
    CHECK((*messages)[2].GetString("role") == "user");
    CHECK((*messages)[2].GetString("content") == "second prompt");

    TempDir continue_capture;
    const auto continued =
        RunPike({"-p", "-c", "third prompt"},
                MockEnv(session_dir.path(), continue_capture.Path()));
    REQUIRE(continued.exit_code == 0);
    CHECK(continued.stderr_text.empty());
    const auto continuation =
        ReadJsonFile(continue_capture.Path() + "/request-0.json");
    REQUIRE(continuation.has_value());
    const auto* history = continuation->GetArray("messages");
    REQUIRE(history != nullptr);
    REQUIRE(history->size() == 5);
    CHECK((*history)[0].GetString("content") == "first prompt");
    CHECK((*history)[2].GetString("content") == "second prompt");
    CHECK((*history)[4].GetString("content") == "third prompt");
  }

  SUBCASE(
      "an exported session can be reopened or imported into another session "
      "directory") {
    TempDir export_dir;
    const std::string exported = export_dir.Path() + "/exported.jsonl";
    ExportSession(session_id, exported, session_dir.path());
    pike::test::TempSessionDir destination;

    SUBCASE("opens an exported JSONL locator directly") {
      TempDir capture;
      const auto opened = RunPike({"-p", "--session", exported, "after export"},
                                  MockEnv(destination.path(), capture.Path()));
      REQUIRE(opened.exit_code == 0);
      CHECK(opened.stderr_text.empty());
      const auto request = ReadJsonFile(capture.Path() + "/request-0.json");
      REQUIRE(request.has_value());
      const auto* history = request->GetArray("messages");
      REQUIRE(history != nullptr);
      REQUIRE(history->size() == 3);
      CHECK(history->front().GetString("content") == "first prompt");
      CHECK(history->back().GetString("content") == "after export");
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
  pike::test::TempSessionDir temp;
  TempDir capture_first{"/tmp/pike-session-capture-XXXXXX"};
  TempDir capture_fork{"/tmp/pike-session-capture-XXXXXX"};
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture_first.Path().empty());
  REQUIRE(!capture_fork.Path().empty());

  const RunResult first = RunPike({"-p", "origin prompt"},
                                  MockEnv(temp.path(), capture_first.Path()));
  REQUIRE(first.exit_code == 0);

  const auto before = ListSessions(temp.path());
  REQUIRE(before.size() == 1);
  const auto& [origin_id, origin_messages] = before.front();

  const RunResult forked = RunPike({"-p", "--fork", origin_id, "forked prompt"},
                                   MockEnv(temp.path(), capture_fork.Path()));
  CHECK(forked.exit_code == 0);
  CHECK(forked.stderr_text.empty());

  const auto fork_request =
      ReadJsonFile(capture_fork.Path() + "/request-0.json");
  REQUIRE(fork_request.has_value());
  const auto* fork_messages = fork_request->GetArray("messages");
  REQUIRE(fork_messages != nullptr);
  REQUIRE(fork_messages->size() == 3);
  CHECK((*fork_messages)[0].GetString("content") == "origin prompt");
  CHECK((*fork_messages)[1].GetString("role") == "assistant");
  CHECK((*fork_messages)[2].GetString("content") == "forked prompt");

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
  const auto header = pike::test::ParseJson(line);
  const auto parent_sv = header.GetString("parentSession");
  REQUIRE(parent_sv.has_value());
  const std::string parent{*parent_sv};
  TempDir capture_parent;
  const auto resumed = RunPike({"-p", "--session", parent, "resume origin"},
                               MockEnv(temp.path(), capture_parent.Path()));
  REQUIRE(resumed.exit_code == 0);
  CHECK(resumed.stderr_text.empty());
  const auto origin_request =
      ReadJsonFile(capture_parent.Path() + "/request-0.json");
  REQUIRE(origin_request.has_value());
  const auto* history = origin_request->GetArray("messages");
  REQUIRE(history != nullptr);
  REQUIRE(history->size() == 3);
  CHECK(history->front().GetString("content") == "origin prompt");
  CHECK(history->back().GetString("content") == "resume origin");
}

TEST_CASE(
    "Session E2E: --session-id creates and reuses an explicit ID and "
    "--no-session writes nothing to disk") {
  pike::test::TempSessionDir temp;
  TempDir capture{"/tmp/pike-session-capture-XXXXXX"};
  REQUIRE(!temp.path().empty());
  REQUIRE(!capture.Path().empty());

  std::error_code ec;
  const RunResult ephemeral = RunPike(
      {"-p", "--no-session", "--session-dir", temp.path(), "ephemeral prompt"},
      {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
  CHECK(ephemeral.exit_code == 0);
  CHECK(!std::filesystem::exists(temp.path(), ec));

  const RunResult first =
      RunPike({"-p", "--session-id", "my-custom.id_1", "--session-dir",
               temp.path(), "first"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath()});
  CHECK(first.exit_code == 0);

  const RunResult second =
      RunPike({"-p", "--session-id", "my-custom.id_1", "--session-dir",
               temp.path(), "second"},
              {"PIKE_PROVIDER=mock", "PIKE_MOCK_SSE=" + HelloFixturePath(),
               "PIKE_MOCK_CAPTURE_DIR=" + capture.Path()});
  CHECK(second.exit_code == 0);

  const auto req = ReadJsonFile(capture.Path() + "/request-0.json");
  REQUIRE(req.has_value());
  const auto* msgs = req->GetArray("messages");
  REQUIRE(msgs != nullptr);
  REQUIRE(msgs->size() == 3);
  CHECK((*msgs)[0].GetString("content") == "first");
  CHECK((*msgs)[2].GetString("content") == "second");

  const auto listed = ListSessions(temp.path());
  REQUIRE(listed.size() == 1);
  CHECK(listed.front().id == "my-custom.id_1");
}

TEST_CASE(
    "Session E2E: CLI rejects missing sessions and conflicting or invalid "
    "session flags") {
  pike::test::TempSessionDir temp;
  const std::vector<std::string> env{"PIKE_PROVIDER=mock",
                                     "PIKE_SESSION_DIR=" + temp.path()};
  for (const auto& args : std::vector<std::vector<std::string>>{
           {"-p", "--session", "s-missing", "hello"},
           {"-p", "--fork", "s-1", "--continue", "hello"},
           {"-p", "--session-id", "id1", "--session", "s-1", "hello"},
           {"-p", "--session-id", "../escape", "hello"},
           {"--resume"}}) {
    CAPTURE(args);
    const auto result = RunPike(args, env);
    CHECK(result.exit_code == 2);
    CHECK(result.stdout_text.empty());
    CHECK_FALSE(result.stderr_text.empty());
  }
  CHECK(ListSessions(temp.path()).empty());
}

TEST_CASE("Session E2E: an early failed run leaves no empty session listed") {
  pike::test::TempSessionDir temp;
  REQUIRE(!temp.path().empty());

  const RunResult failed =
      RunPike({"-p", "aborted prompt"},
              {"PIKE_PROVIDER=mock", "PIKE_SESSION_DIR=" + temp.path(),
               "PIKE_MOCK_ERROR=RateLimited:mock aborted before any record",
               "PIKE_RECOVERY_MAX_RETRIES=0"});
  CHECK(failed.exit_code == 1);
  CHECK(failed.stderr_text.find("Error[RateLimited]") != std::string::npos);

  CHECK(ListSessions(temp.path()).empty());
}
