#include <doctest/doctest.h>

#include "pike/session/JournalWriter.hpp"
#include "TempSessionDb.hpp"

#include <string>
#include <vector>

namespace {

using pike::session::AssistantTurnRecord;
using pike::session::BranchSummaryRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::ConversationRecord;
using pike::session::JournalWriter;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;

}  // namespace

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

  auto first = writer->Append(*session, "", UserPromptRecord{.text = "first prompt"});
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

TEST_CASE("JournalWriter: every ConversationRecord variant round-trips losslessly") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());

  const std::vector<ConversationRecord> expected{
      UserPromptRecord{.text = "prompt with \"quotes\" and \xf0\x9f\x8e\x89"},
      AssistantTurnRecord{
          .text = "assistant text",
          .reasoning = "reasoning text",
          .reasoning_signature = "signature-abc",
          .tool_calls =
              {ToolCallRecord{.id = "call-a",
                              .name = "read_file",
                              .arguments = R"({"path":"a.txt"})"},
               ToolCallRecord{.id = "call-b",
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

TEST_CASE("JournalWriter: sessions list, active cursor moves, and errors are typed") {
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
  auto second = writer->Append(*session, *first,
                               AssistantTurnRecord{.text = "two"});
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

  auto bad_record =
      writer->SetActiveCursor(*session, "does-not-exist");
  REQUIRE(!bad_record.has_value());
  CHECK(bad_record.error().code == pike::ErrorCode::kNotFound);

  auto bad_parent = writer->Append(*session, "missing-parent",
                                   UserPromptRecord{.text = "x"});
  REQUIRE(!bad_parent.has_value());
  CHECK(bad_parent.error().code == pike::ErrorCode::kNotFound);
}
