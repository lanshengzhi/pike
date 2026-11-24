#include <doctest/doctest.h>

#include "ConversationHistory.hpp"
#include "SqliteSessionStore.hpp"
#include "TempSessionDb.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <sqlite3.h>

#include <filesystem>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

namespace {

using pike::session::AssistantTurnRecord;
using pike::session::CheckpointRecord;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::LabelRecord;
using pike::session::RuntimeContextDeltaRecord;
using pike::session::SessionGenesisRecord;
using pike::session::SqliteSessionStore;
using pike::session::SubagentExecutionRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UserPromptRecord;

std::string QueryJournalMode(const std::string& db_path) {
  sqlite3* db = nullptr;
  if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) !=
      SQLITE_OK) {
    if (db != nullptr) sqlite3_close(db);
    return {};
  }
  sqlite3_stmt* stmt = nullptr;
  std::string mode;
  if (sqlite3_prepare_v2(db, "PRAGMA journal_mode;", -1, &stmt, nullptr) ==
          SQLITE_OK &&
      sqlite3_step(stmt) == SQLITE_ROW) {
    const unsigned char* txt = sqlite3_column_text(stmt, 0);
    if (txt != nullptr) {
      mode = reinterpret_cast<const char*>(txt);
    }
  }
  if (stmt != nullptr) sqlite3_finalize(stmt);
  sqlite3_close(db);
  return mode;
}

}  // namespace

TEST_CASE(
    "SqliteSessionStore: lazy WAL creation, DAG branching, Fork/Clone, "
    "FTS5 SearchSessions, and pike_session_v1 JSONL round-trip") {
  pike::test::TempSessionDb temp;
  REQUIRE(!temp.path().empty());
  const std::string ws_a = temp.path() + "/ws-alpha";
  const std::string ws_b = temp.path() + "/ws-beta";
  const std::string db_dir = temp.path() + "/data";

  auto store_a = SqliteSessionStore::Open(db_dir, ws_a);
  REQUIRE(store_a.has_value());

  // 1. Lazy creation: opening, listing, and searching create NO directory or
  // DB.
  std::error_code ec;
  CHECK(!std::filesystem::exists(db_dir, ec));
  REQUIRE(store_a->ListSessions(ws_a).has_value());
  CHECK(store_a->ListSessions(ws_a)->empty());
  REQUIRE(store_a->SearchSessions("anything", ws_a, 10).has_value());
  CHECK(store_a->SearchSessions("anything", ws_a, 10)->empty());
  CHECK(!std::filesystem::exists(db_dir, ec));

  // 2. First write creates WAL-enabled pike.db and round-trips all Phase 1
  //    ConversationRecord variants + DAG branches.
  auto hist_res = ConversationHistory::Create(*store_a, "Alpha Architecture");
  REQUIRE(hist_res.has_value());
  ConversationHistory hist = std::move(*hist_res);
  const std::string sid_a{hist.session_id()};

  REQUIRE(hist.Append(SessionGenesisRecord{
                          .frozen_system_prompt = "You are Pike.",
                          .frozen_tools = {pike::ai::ToolSchema{
                              .name = "read",
                              .description = "Read",
                              .parameters_json = "{}"}},
                      })
              .has_value());
  auto u1 = hist.Append(
      UserPromptRecord{.text = "Implement zero-daemon AnthropicAdapter SSE"});
  REQUIRE(u1.has_value());
  REQUIRE(hist
              .Append(AssistantTurnRecord{
                  .text = "Implemented AnthropicAdapter with cache_control.",
                  .reasoning = "Need 1h TTL support",
                  .reasoning_signature = "sig_wal_1",
                  .provider = "anthropic",
                  .model = "claude-sonnet-4-5",
              })
              .has_value());
  REQUIRE(hist.Append(ToolExecutionRecord{
                          .tool_call_id = "tc_spill",
                          .tool_name = "bash",
                          .success = true,
                          .content = "build green",
                          .spilled_output_path = "/tmp/spill-123.log",
                          .raw_byte_size = 65536,
                      })
              .has_value());
  REQUIRE(hist.Append(RuntimeContextDeltaRecord{
                          .kind = "tool_search",
                          .added_tools = {pike::ai::ToolSchema{
                              .name = "mcp__gh__pr", .parameters_json = "{}"}},
                      })
              .has_value());
  REQUIRE(hist.Append(CheckpointRecord{.git_tree_sha = "deadbeef42",
                                       .label = "phase1-green"})
              .has_value());
  REQUIRE(hist.Append(SubagentExecutionRecord{
                          .child_session_id = "child-99",
                          .agent_role = "verifier",
                          .task_summary = "run sanitizers",
                          .result_summary = "ASan + UBSan clean",
                          .success = true,
                      })
              .has_value());
  REQUIRE(hist.Append(LabelRecord{.target_id = *u1, .label = "milestone"})
              .has_value());

  // Branch from u1 onto an alternate exploration leaf!
  const std::string main_tip{hist.active_cursor()};
  REQUIRE(hist.Fork(*u1).has_value());
  auto alt_leaf =
      hist.Append(AssistantTurnRecord{.text = "Alternate Gemini branch"});
  REQUIRE(alt_leaf.has_value());
  // Move cursor back to main_tip and verify active_cursor persists.
  REQUIRE(hist.MoveCursor(main_tip).has_value());

  CHECK(QueryJournalMode(std::string{store_a->db_path()}) == "wal");

  // 3. Second session in a different workspace inside the SAME pike.db.
  auto store_b = SqliteSessionStore::Open(db_dir, ws_b);
  REQUIRE(store_b.has_value());
  REQUIRE(store_b
              ->CreateSessionWithRecord(
                  "sess-beta-1", "Beta Payments",
                  UserPromptRecord{.text = "Fix Stripe webhook retry jitter"})
              .has_value());

  // Workspace-scoped vs global listing & FTS5 SearchSessions.
  auto list_a = store_a->ListSessions(ws_a);
  REQUIRE(list_a.has_value());
  REQUIRE(list_a->size() == 1);
  CHECK((*list_a)[0].session_id == sid_a);

  auto list_all = store_a->ListSessions({});
  REQUIRE(list_all.has_value());
  CHECK(list_all->size() == 2);

  auto fts_ws = store_a->SearchSessions("Stripe webhook", ws_a, 10);
  REQUIRE(fts_ws.has_value());
  CHECK(fts_ws->empty());

  auto fts_global = store_a->SearchSessions("Stripe webhook", {}, 10);
  REQUIRE(fts_global.has_value());
  REQUIRE(fts_global->size() == 1);
  CHECK((*fts_global)[0].session_id == "sess-beta-1");
  CHECK((*fts_global)[0].snippet.find("[Stripe]") != std::string::npos);

  // Punctuation / FTS5 operator characters never fail with SQL syntax errors!
  auto fts_punct = store_a->SearchSessions(
      R"(AnthropicAdapter::Encode --flag "unclosed -neg OR AND *)", ws_a, 10);
  REQUIRE(fts_punct.has_value());
  CHECK(!fts_punct->empty());

  // 4. ForkSession & CloneSession.
  auto forked_loc = store_a->ForkSession(sid_a, ws_a);
  REQUIRE(forked_loc.has_value());
  auto forked_snap = store_a->LoadSession(*forked_loc);
  REQUIRE(forked_snap.has_value());
  // Fork copies only the active main_tip lineage (excludes alt_leaf).
  CHECK(forked_snap->records.size() == 7);

  const auto full_snap = store_a->LoadSession(sid_a);
  REQUIRE(full_snap.has_value());
  CHECK(full_snap->records.size() == 9);
  auto cloned_loc = store_a->CloneSession(
      full_snap->header, full_snap->summary.path, full_snap->records, main_tip);
  REQUIRE(cloned_loc.has_value());
  auto cloned_snap = store_a->LoadSession(*cloned_loc);
  REQUIRE(cloned_snap.has_value());
  CHECK(cloned_snap->records.size() == 9);
  CHECK(cloned_snap->summary.active_record_id == main_tip);

  // 5. ExportToJsonlFile + ImportJsonlFile into a brand-new SQLite DB preserves
  //    every record, spilled_output_path, raw_byte_size, and DAG parent_id!
  const std::string jsonl_file = temp.path() + "/roundtrip.jsonl";
  auto exported = SqliteSessionStore::ExportToJsonlFile(
      full_snap->header, full_snap->records,
      full_snap->summary.active_record_id, ws_a, jsonl_file);
  REQUIRE(exported.has_value());

  auto fresh_store =
      SqliteSessionStore::Open(temp.path() + "/imported-db", ws_a);
  REQUIRE(fresh_store.has_value());
  auto imported_loc = fresh_store->ImportJsonlFile(jsonl_file);
  REQUIRE(imported_loc.has_value());
  auto imported_snap = fresh_store->LoadSession(*imported_loc);
  REQUIRE(imported_snap.has_value());
  REQUIRE(imported_snap->records.size() == full_snap->records.size());
  CHECK(imported_snap->summary.active_record_id == main_tip);
  const auto* imp_tool =
      std::get_if<ToolExecutionRecord>(&imported_snap->records[3].record);
  REQUIRE(imp_tool != nullptr);
  CHECK(imp_tool->spilled_output_path == "/tmp/spill-123.log");
  CHECK(imp_tool->raw_byte_size == 65536);

  // 6. DeleteSession removes both session row and FTS5 index entries.
  REQUIRE(store_b->DeleteSession("sess-beta-1").has_value());
  auto fts_after_del = store_a->SearchSessions("Stripe webhook", {}, 10);
  REQUIRE(fts_after_del.has_value());
  CHECK(fts_after_del->empty());
}
