#include <doctest/doctest.h>

#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"
#include "TempSessionDb.hpp"

#include <sqlite3.h>

#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using pike::session::AssistantTurnRecord;
using pike::session::BranchSummaryRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::JournalReader;
using pike::session::JournalWriter;
using pike::session::ListPersistedSessions;
using pike::session::RunOutcomeRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;

void SetParent(sqlite3* db, const std::string& record_id,
               const std::string& parent_id) {
  sqlite3_stmt* stmt = nullptr;
  REQUIRE(sqlite3_prepare_v2(db,
                             "UPDATE records SET parent_id = ? WHERE id = ?;",
                             -1, &stmt, nullptr) == SQLITE_OK);
  REQUIRE(stmt != nullptr);
  sqlite3_bind_text(stmt, 1, parent_id.data(),
                    static_cast<int>(parent_id.size()), SQLITE_TRANSIENT);
  sqlite3_bind_text(stmt, 2, record_id.data(),
                    static_cast<int>(record_id.size()), SQLITE_TRANSIENT);
  REQUIRE(sqlite3_step(stmt) == SQLITE_DONE);
  REQUIRE(sqlite3_finalize(stmt) == SQLITE_OK);
}

}  // namespace

TEST_CASE(
    "ListPersistedSessions: read-only listing never creates the journal") {
  pike::test::TempSessionDb temp;

  // A missing database means "no sessions yet": an empty list, no error,
  // and no database file (or WAL sidecar) appears.
  auto listed = ListPersistedSessions(temp.path());
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
  CHECK(!std::filesystem::exists(temp.path()));
  CHECK(!std::filesystem::exists(temp.path() + "-wal"));
  CHECK(!std::filesystem::exists(temp.path() + "-shm"));

  // An explicit path lists committed sessions.
  auto journal = JournalWriter::Open(temp.path());
  REQUIRE(journal.has_value());
  const auto created = journal->CreateSession("listed title");
  REQUIRE(created.has_value());
  listed = ListPersistedSessions(temp.path());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].session_id == *created);
  CHECK((*listed)[0].title == "listed title");

  // An empty path resolves PIKE_SESSION_DB like the frontends do.
  REQUIRE(::setenv("PIKE_SESSION_DB", temp.path().c_str(), 1) == 0);
  auto via_env = ListPersistedSessions();
  REQUIRE(::unsetenv("PIKE_SESSION_DB") == 0);
  REQUIRE(via_env.has_value());
  REQUIRE(via_env->size() == 1);
  CHECK((*via_env)[0].session_id == *created);
}

TEST_CASE("JournalWriter: SQLite opens in WAL mode and commits strict order") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  auto writer = JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());

  const auto mode = writer->JournalMode();
  REQUIRE(mode.has_value());
  CHECK(*mode == "wal");

  auto session = writer->CreateSession("first prompt");
  REQUIRE(session.has_value());

  auto first =
      writer->Append(*session, "", UserPromptRecord{.text = "first prompt"});
  auto second = writer->Append(*session, *first,
                               AssistantTurnRecord{.text = "first answer"});
  auto third = writer->Append(*session, *second,
                              UserPromptRecord{.text = "second prompt"});
  REQUIRE(first.has_value());
  REQUIRE(second.has_value());
  REQUIRE(third.has_value());
  CHECK(*first != *second);
  CHECK(*second != *third);

  auto snapshot = writer->LoadSession(*session);
  REQUIRE(snapshot.has_value());
  REQUIRE(snapshot->records.size() == 3);
  CHECK(snapshot->records[0].seq == 1);
  CHECK(snapshot->records[1].seq == 2);
  CHECK(snapshot->records[2].seq == 3);
  CHECK(snapshot->records[1].parent_id == *first);
  CHECK(snapshot->records[2].parent_id == *second);
  CHECK(snapshot->summary.active_record_id == *third);
  CHECK(snapshot->summary.record_count == 3);
}

TEST_CASE(
    "JournalWriter: every ConversationRecord variant round-trips losslessly") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());

  const std::vector<ConversationRecord> expected{
      UserPromptRecord{.text = "prompt with \"quotes\" and \xf0\x9f\x8e\x89"},
      AssistantTurnRecord{
          .text = "assistant text",
          .text_signature = "text-signature-xyz",
          .reasoning = "reasoning text",
          .reasoning_signature = "signature-abc",
          .tool_calls = {ToolCallRecord{.id = "call-a",
                                        .name = "read",
                                        .arguments = R"({"path":"a.txt"})"},
                         ToolCallRecord{
                             .id = "call-b",
                             .name = "bash",
                             .arguments = R"({"command":"printf ok"})"}},
      },
      ToolExecutionRecord{
          .tool_call_id = "call-b",
          .tool_name = "bash",
          .arguments_json = R"({"command":"printf ok"})",
          .success = false,
          .content = "Error[SubprocessFailed]: exit 1\nboom",
          .error_code = "SubprocessFailed",
          .error_message = "exit 1",
      },
      UserBashRecord{
          .command = "ls -la",
          .output = "total 0\n",
          .exit_code = 0,
          .success = true,
      },
      BranchSummaryRecord{
          .summary = "branch explored the journal",
          .source_branch_id = "branch-7",
          .source_record_id = "record-8",
      },
      CompactionBoundaryRecord{
          .summary = "compacted seven older records",
          .compacted_record_count = 7,
      },
      RunOutcomeRecord{
          .outcome = "aborted",
          .finish_reason = "stop",
          .error_code = "UpstreamServerError",
          .error_message = "interrupt raced with an upstream 500",
      },
  };

  std::string session_id;
  {
    auto writer = JournalWriter::Open(temp.path());
    REQUIRE(writer.has_value());
    auto created = writer->CreateSession("round trip");
    REQUIRE(created.has_value());
    session_id = *created;
    std::string parent;
    for (const ConversationRecord& record : expected) {
      auto appended = writer->Append(session_id, parent, record);
      REQUIRE(appended.has_value());
      parent = *appended;
    }
  }

  auto writer = JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());
  auto snapshot = writer->LoadSession(session_id);
  REQUIRE(snapshot.has_value());
  REQUIRE(snapshot->records.size() == expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    CAPTURE(i);
    CHECK(snapshot->records[i].record == expected[i]);
  }
  CHECK(snapshot->summary.title == "round trip");
}

TEST_CASE(
    "JournalWriter: sessions list, active cursor moves, and errors are typed") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  auto writer = JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());

  auto empty = writer->ListSessions();
  REQUIRE(empty.has_value());
  CHECK(empty->empty());

  auto session = writer->CreateSession("titled session");
  REQUIRE(session.has_value());
  auto first = writer->Append(*session, "", UserPromptRecord{.text = "one"});
  REQUIRE(first.has_value());
  auto second =
      writer->Append(*session, *first, AssistantTurnRecord{.text = "two"});
  REQUIRE(second.has_value());

  auto moved = writer->SetActiveCursor(*session, *first);
  REQUIRE(moved.has_value());
  auto snapshot = writer->LoadSession(*session);
  REQUIRE(snapshot.has_value());
  CHECK(snapshot->summary.active_record_id == *first);

  auto listed = writer->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].session_id == *session);
  CHECK((*listed)[0].record_count == 2);
  CHECK((*listed)[0].active_record_id == *first);
  CHECK((*listed)[0].title == "titled session");

  auto missing_session = writer->LoadSession("does-not-exist");
  REQUIRE(!missing_session.has_value());
  CHECK(missing_session.error().code == pike::ErrorCode::kNotFound);

  auto bad_record = writer->SetActiveCursor(*session, "does-not-exist");
  REQUIRE(!bad_record.has_value());
  CHECK(bad_record.error().code == pike::ErrorCode::kNotFound);

  auto bad_parent =
      writer->Append(*session, "missing-parent", UserPromptRecord{.text = "x"});
  REQUIRE(!bad_parent.has_value());
  CHECK(bad_parent.error().code == pike::ErrorCode::kNotFound);
}

TEST_CASE("JournalReader: an absent journal is NotFound and creates no files") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  const std::string path = temp.path();

  auto reader = JournalReader::Open(path);
  REQUIRE(!reader.has_value());
  CHECK(reader.error().code == pike::ErrorCode::kNotFound);
  CHECK(reader.error().message.find("does not exist") != std::string::npos);
  CHECK(!std::filesystem::exists(path));
  CHECK(!std::filesystem::exists(path + "-wal"));
  CHECK(!std::filesystem::exists(path + "-shm"));
}

TEST_CASE("JournalReader: lists a journal without creating WAL side files") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  const std::string path = temp.path();
  {
    auto writer = JournalWriter::Open(path);
    REQUIRE(writer.has_value());
    auto session = writer->CreateSession("listed session");
    REQUIRE(session.has_value());
    auto record =
        writer->Append(*session, "", UserPromptRecord{.text = "durable"});
    REQUIRE(record.has_value());
  }
  // Normalize the setup: only the journal file itself survives.
  std::filesystem::remove(path + "-wal");
  std::filesystem::remove(path + "-shm");

  auto reader = JournalReader::Open(path);
  REQUIRE(reader.has_value());
  auto listed = reader->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].title == "listed session");
  CHECK((*listed)[0].record_count == 1);
  CHECK(!std::filesystem::exists(path + "-wal"));
  CHECK(!std::filesystem::exists(path + "-shm"));
  CHECK(!std::filesystem::exists(path + "-journal"));
}

TEST_CASE("JournalReader: sees committed records in a live WAL") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  const std::string path = temp.path();
  auto writer = JournalWriter::Open(path);
  REQUIRE(writer.has_value());
  auto session = writer->CreateSession("live session");
  REQUIRE(session.has_value());
  REQUIRE(writer->Append(*session, "", UserPromptRecord{.text = "committed"})
              .has_value());
  // The writer connection stays open, so the record lives in the WAL and its
  // -shm sidecar exists: a read-only listing must still observe it.
  REQUIRE(std::filesystem::exists(path + "-wal"));

  auto reader = JournalReader::Open(path);
  REQUIRE(reader.has_value());
  auto listed = reader->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].session_id == *session);
  CHECK((*listed)[0].record_count == 1);
}

TEST_CASE("JournalReader: reads a journal path containing URI metacharacters") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  const std::string dir = temp.dir() + "/space dir%#?";
  REQUIRE(std::filesystem::create_directories(dir));
  const std::string path = dir + "/sessions.db";
  {
    auto writer = JournalWriter::Open(path);
    REQUIRE(writer.has_value());
    REQUIRE(writer->CreateSession("encoded path").has_value());
  }
  std::filesystem::remove(path + "-wal");
  std::filesystem::remove(path + "-shm");

  auto reader = JournalReader::Open(path);
  REQUIRE(reader.has_value());
  auto listed = reader->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].title == "encoded path");
}

TEST_CASE("JournalReader: lists a journal inside a read-only directory") {
  if (::geteuid() == 0) {
    return;  // Root bypasses directory permissions.
  }
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  const std::string path = temp.path();
  {
    auto writer = JournalWriter::Open(path);
    REQUIRE(writer.has_value());
    auto session = writer->CreateSession("read only session");
    REQUIRE(session.has_value());
    REQUIRE(writer->Append(*session, "", UserPromptRecord{.text = "durable"})
                .has_value());
  }
  std::filesystem::remove(path + "-wal");
  std::filesystem::remove(path + "-shm");

  REQUIRE(::chmod(temp.dir().c_str(), 0555) == 0);
  auto reader = JournalReader::Open(path);
  pike::Result<std::vector<pike::session::SessionSummary>> listed =
      reader.has_value()
          ? reader->ListSessions()
          : pike::Result<std::vector<pike::session::SessionSummary>>{
                std::unexpected(reader.error())};
  REQUIRE(::chmod(temp.dir().c_str(), 0755) == 0);

  REQUIRE(reader.has_value());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].title == "read only session");
}

TEST_CASE("JournalWriter: LoadSession rejects a persisted parent cycle") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  std::string session_id;
  std::string first_id;
  std::string second_id;
  {
    auto writer = JournalWriter::Open(temp.path());
    REQUIRE(writer.has_value());
    auto session = writer->CreateSession("cycle");
    REQUIRE(session.has_value());
    session_id = *session;
    auto first =
        writer->Append(session_id, "", UserPromptRecord{.text = "first"});
    REQUIRE(first.has_value());
    first_id = *first;
    auto second = writer->Append(session_id, first_id,
                                 AssistantTurnRecord{.text = "second"});
    REQUIRE(second.has_value());
    second_id = *second;
  }
  {
    sqlite3* db = nullptr;
    REQUIRE(sqlite3_open_v2(temp.path().c_str(), &db, SQLITE_OPEN_READWRITE,
                            nullptr) == SQLITE_OK);
    REQUIRE(db != nullptr);
    SetParent(db, first_id, second_id);
    SetParent(db, second_id, first_id);
    REQUIRE(sqlite3_close_v2(db) == SQLITE_OK);
  }

  auto writer = JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());
  auto snapshot = writer->LoadSession(session_id);
  REQUIRE(!snapshot.has_value());
  CHECK(snapshot.error().code == pike::ErrorCode::kDatabaseError);
  CHECK(snapshot.error().message.find("cycle") != std::string::npos);
  CHECK(snapshot.error().message.find(session_id) != std::string::npos);

  auto history = ConversationHistory::Load(*writer, session_id);
  REQUIRE(!history.has_value());
  CHECK(history.error().code == pike::ErrorCode::kDatabaseError);
  CHECK(history.error().message.find("cycle") != std::string::npos);
}
