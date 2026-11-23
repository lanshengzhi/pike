#include <doctest/doctest.h>

#include "InputHistory.hpp"

#include <string>

namespace {

using pike::tui::HistoryCursor;
using pike::tui::HistoryNext;
using pike::tui::HistoryPrevious;
using pike::tui::InputHistory;
using pike::tui::ResetHistoryCursor;

}  // namespace

TEST_CASE("InputHistory: blank and repeated prompts are not recorded") {
  InputHistory history;
  history.Add("");
  history.Add("   \n\t ");
  CHECK(history.empty());

  history.Add("first");
  history.Add("first");
  history.Add("  second  ");
  history.Add("first");
  REQUIRE(history.size() == 2);
  CHECK(history.at(0) == "second");
  CHECK(history.at(1) == "first");
}

TEST_CASE("InputHistory: the oldest entry is dropped past the cap") {
  InputHistory history;
  for (std::size_t i = 0; i < InputHistory::kMaxEntries + 2; ++i) {
    history.Add("entry-" + std::to_string(i));
  }
  REQUIRE(history.size() == InputHistory::kMaxEntries);
  CHECK(history.at(0) == "entry-2");

  // Re-adding an existing entry at capacity moves it to newest without
  // evicting another entry.
  history.Add("entry-2");
  REQUIRE(history.size() == InputHistory::kMaxEntries);
  CHECK(history.at(0) == "entry-3");
  CHECK(history.at(InputHistory::kMaxEntries - 1) == "entry-2");
}

TEST_CASE("InputHistory: a cursor walks from the draft into history and back") {
  InputHistory history;
  HistoryCursor cursor;
  ResetHistoryCursor(cursor, history);
  CHECK(HistoryPrevious(history, cursor, "draft").has_value() == false);

  history.Add("one");
  history.Add("two");
  ResetHistoryCursor(cursor, history);
  CHECK(cursor.position == 2);

  // First Up saves the draft and shows the newest entry.
  auto recalled = HistoryPrevious(history, cursor, "draft");
  REQUIRE(recalled.has_value());
  CHECK(*recalled == "two");
  CHECK(cursor.draft == "draft");

  recalled = HistoryPrevious(history, cursor, *recalled);
  REQUIRE(recalled.has_value());
  CHECK(*recalled == "one");

  // Already at the oldest entry: nothing changes.
  CHECK_FALSE(HistoryPrevious(history, cursor, *recalled).has_value());

  recalled = HistoryNext(history, cursor, *recalled);
  REQUIRE(recalled.has_value());
  CHECK(*recalled == "two");

  // Walking past the newest entry restores the saved draft.
  recalled = HistoryNext(history, cursor, *recalled);
  REQUIRE(recalled.has_value());
  CHECK(*recalled == "draft");
  CHECK_FALSE(cursor.browsing);
  CHECK_FALSE(HistoryNext(history, cursor, "draft").has_value());
}

TEST_CASE("InputHistory: reset after submit starts from the fresh draft slot") {
  InputHistory history;
  HistoryCursor cursor;
  history.Add("one");
  ResetHistoryCursor(cursor, history);
  REQUIRE(HistoryPrevious(history, cursor, "typing").has_value());
  CHECK(cursor.browsing);

  history.Add("two");
  ResetHistoryCursor(cursor, history);
  CHECK_FALSE(cursor.browsing);
  CHECK(cursor.position == 2);
  const auto recalled = HistoryPrevious(history, cursor, "");
  REQUIRE(recalled.has_value());
  CHECK(*recalled == "two");
}

TEST_CASE(
    "InputHistory: SeedFromRecords extracts active lineage prompts and "
    "deduplicates") {
  pike::session::ReadModelBase base;
  base.records = {
      pike::session::ReadRecord{
          .id = "u1",
          .parent_id = "",
          .record = pike::session::UserPromptRecord{.text = "alpha"},
      },
      pike::session::ReadRecord{
          .id = "a1",
          .parent_id = "u1",
          .record = pike::session::AssistantTurnRecord{.text = "reply-1"},
      },
      pike::session::ReadRecord{
          .id = "u-abandoned",
          .parent_id = "a1",
          .record = pike::session::UserPromptRecord{.text = "off-branch"},
      },
      pike::session::ReadRecord{
          .id = "u2",
          .parent_id = "a1",
          .record = pike::session::UserPromptRecord{.text = "   "},
      },
      pike::session::ReadRecord{
          .id = "u3",
          .parent_id = "u2",
          .record = pike::session::UserPromptRecord{.text = "  beta  "},
      },
  };
  base.lineage = {"u1", "a1", "u2", "u3"};

  InputHistory history;
  history.Add("local-before");
  history.Add("alpha");
  history.SeedFromRecords(base);

  // Active lineage order: "local-before" kept, "alpha" moved after local-before
  // then "beta" added newest; off-branch and blank entries skipped.
  REQUIRE(history.size() == 3);
  CHECK(history.at(0) == "local-before");
  CHECK(history.at(1) == "alpha");
  CHECK(history.at(2) == "beta");

  // Re-seeding moves replayed prompts without duplicating.
  history.SeedFromRecords(base);
  REQUIRE(history.size() == 3);
  CHECK(history.at(0) == "local-before");
  CHECK(history.at(1) == "alpha");
  CHECK(history.at(2) == "beta");

  // Fallback when lineage is empty walks base.records chronologically.
  InputHistory fallback_history;
  base.lineage.clear();
  fallback_history.SeedFromRecords(base);
  REQUIRE(fallback_history.size() == 3);
  CHECK(fallback_history.at(0) == "alpha");
  CHECK(fallback_history.at(1) == "off-branch");
  CHECK(fallback_history.at(2) == "beta");
}
