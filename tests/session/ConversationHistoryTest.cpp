#include <doctest/doctest.h>

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/session/ContextCompiler.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"
#include "TempSessionDb.hpp"

#include <absl/container/inlined_vector.h>

#include <string>
#include <type_traits>
#include <vector>

namespace {

using pike::session::AssistantTurnRecord;
using pike::session::ContextCompiler;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::JournalWriter;
using pike::session::ToolExecutionRecord;
using pike::session::UserPromptRecord;

static_assert(std::is_same_v<pike::session::Lineage,
                             absl::InlinedVector<pike::session::RecordId, 1>>,
              "spec #16 mandates an absl::InlinedVector<RecordId, 1> lineage");
static_assert(!std::is_copy_constructible_v<ConversationHistory>);
static_assert(!std::is_copy_assignable_v<ConversationHistory>);
static_assert(std::is_nothrow_move_constructible_v<ConversationHistory>);
static_assert(std::is_nothrow_move_assignable_v<ConversationHistory>);

std::vector<std::string> Texts(const std::vector<ConversationRecord>& records) {
  std::vector<std::string> texts;
  for (const ConversationRecord& record : records) {
    if (const auto* prompt = std::get_if<UserPromptRecord>(&record)) {
      texts.push_back(prompt->text);
    } else if (const auto* turn = std::get_if<AssistantTurnRecord>(&record)) {
      texts.push_back(turn->text);
    } else if (const auto* tool = std::get_if<ToolExecutionRecord>(&record)) {
      texts.push_back(tool->content);
    }
  }
  return texts;
}

}  // namespace

TEST_CASE(
    "ConversationHistory: fork scopes the active lineage and compiles only "
    "that branch") {
  ConversationHistory history{"session-1"};
  auto prompt = history.Append(UserPromptRecord{.text = "first prompt"});
  REQUIRE(prompt.has_value());
  auto answer = history.Append(AssistantTurnRecord{.text = "first answer"});
  REQUIRE(answer.has_value());
  auto followup = history.Append(UserPromptRecord{.text = "follow-up"});
  REQUIRE(followup.has_value());

  CHECK(history.LineageIds() ==
        pike::session::Lineage{*prompt, *answer, *followup});
  CHECK(Texts(history.ActiveRecords()) ==
        std::vector<std::string>{"first prompt", "first answer", "follow-up"});

  // Fork from the first prompt: a sibling user turn branches there.
  auto fork = history.Fork(*prompt);
  REQUIRE(fork.has_value());
  CHECK(history.active_cursor() == *prompt);
  auto forked_turn = history.Append(UserPromptRecord{.text = "forked prompt"});
  REQUIRE(forked_turn.has_value());
  auto forked_answer =
      history.Append(AssistantTurnRecord{.text = "forked answer"});
  REQUIRE(forked_answer.has_value());

  CHECK(history.LineageIds() ==
        pike::session::Lineage{*prompt, *forked_turn, *forked_answer});
  const auto active_lineage = history.ActiveLineage();
  REQUIRE(active_lineage.size() == 3);
  CHECK(active_lineage[0]->id == *prompt);
  CHECK(active_lineage[1]->id == *forked_turn);
  CHECK(active_lineage[2]->id == *forked_answer);
  CHECK(Texts(history.ActiveRecords()) ==
        std::vector<std::string>{"first prompt", "forked prompt",
                                 "forked answer"});

  const ContextCompiler compiler;
  const pike::ai::InferenceRequest request =
      compiler.Compile("system", history, "mock-model");
  REQUIRE(request.messages.size() == 3);
  CHECK(request.messages[0].content == "first prompt");
  CHECK(request.messages[1].content == "forked prompt");
  CHECK(request.messages[2].content == "forked answer");
  CHECK(request.messages[0].role == pike::ai::MessageRole::kUser);
  CHECK(request.messages[2].role == pike::ai::MessageRole::kAssistant);

  // Moving to an unknown record is rejected and leaves the cursor untouched.
  auto missing = history.MoveCursor("missing");
  REQUIRE(!missing.has_value());
  CHECK(missing.error().code == pike::ErrorCode::kNotFound);
  CHECK(history.active_cursor() == *forked_answer);
}

TEST_CASE(
    "ConversationHistory: persisted branch tree reloads in a fresh writer") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  std::string session_id;
  std::string root_id;
  std::string fork_id;

  {
    auto writer = JournalWriter::Open(temp.path());
    REQUIRE(writer.has_value());
    auto created = ConversationHistory::Create(*writer);
    REQUIRE(created.has_value());
    session_id = std::string{created->session_id()};

    auto root = created->Append(UserPromptRecord{.text = "root prompt"});
    REQUIRE(root.has_value());
    root_id = *root;
    auto old_answer =
        created->Append(AssistantTurnRecord{.text = "old answer"});
    REQUIRE(old_answer.has_value());
    auto old_more = created->Append(UserPromptRecord{.text = "old more"});
    REQUIRE(old_more.has_value());

    auto forked = created->Fork(*root);
    REQUIRE(forked.has_value());
    auto branch_prompt =
        created->Append(UserPromptRecord{.text = "branch prompt"});
    REQUIRE(branch_prompt.has_value());
    fork_id = *branch_prompt;
    auto branch_answer =
        created->Append(AssistantTurnRecord{.text = "branch answer"});
    REQUIRE(branch_answer.has_value());
  }

  auto writer = JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());
  auto loaded = ConversationHistory::Load(*writer, session_id);
  REQUIRE(loaded.has_value());
  CHECK(loaded->active_cursor() != root_id);
  CHECK(loaded->LineageIds() ==
        pike::session::Lineage{root_id, fork_id,
                               std::string{loaded->active_cursor()}});
  CHECK(Texts(loaded->ActiveRecords()) ==
        std::vector<std::string>{"root prompt", "branch prompt",
                                 "branch answer"});

  // An existing branch tip continues: append a follow-up and reload again.
  auto followup = loaded->Append(UserPromptRecord{.text = "continue"});
  REQUIRE(followup.has_value());
  const std::string continued = std::string{loaded->active_cursor()};

  auto reopened = JournalWriter::Open(temp.path());
  REQUIRE(reopened.has_value());
  auto resumed = ConversationHistory::Load(*reopened, session_id);
  REQUIRE(resumed.has_value());
  CHECK(resumed->active_cursor() == continued);
  CHECK(Texts(resumed->ActiveRecords()) ==
        std::vector<std::string>{"root prompt", "branch prompt",
                                 "branch answer", "continue"});
  REQUIRE(resumed->entries().size() == 6);
}

TEST_CASE(
    "ConversationHistory: no empty session is persisted before the first "
    "record") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  auto writer = JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());

  auto created = ConversationHistory::Create(*writer, "aborted run");
  REQUIRE(created.has_value());
  CHECK(!created->session_id().empty());
  CHECK(created->entries().empty());

  // A process that exits before committing a record leaves no listed session.
  auto before = writer->ListSessions();
  REQUIRE(before.has_value());
  CHECK(before->empty());

  auto first =
      created->Append(UserPromptRecord{.text = "first durable record"});
  REQUIRE(first.has_value());
  auto after = writer->ListSessions();
  REQUIRE(after.has_value());
  REQUIRE(after->size() == 1);
  CHECK((*after)[0].session_id == created->session_id());
  // session_info ("aborted run") + first UserPromptRecord.
  CHECK((*after)[0].record_count == 2);
  CHECK((*after)[0].active_record_id == *first);
  CHECK((*after)[0].title == "aborted run");
}

TEST_CASE(
    "ConversationHistory: moving transfers the journal binding and empties the "
    "source") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  auto writer = JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());
  auto created = ConversationHistory::Create(*writer, "moved session");
  REQUIRE(created.has_value());
  const std::string session_id{created->session_id()};

  ConversationHistory moved{std::move(*created)};
  CHECK(moved.session_id() == session_id);
  CHECK(created->session_id().empty());
  CHECK(created->active_cursor().empty());
  CHECK(created->entries().empty());

  auto record = moved.Append(UserPromptRecord{.text = "after move"});
  REQUIRE(record.has_value());
  auto listed = writer->ListSessions();
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].session_id == session_id);
  // session_info ("moved session") + UserPromptRecord.
  CHECK((*listed)[0].record_count == 2);
}
