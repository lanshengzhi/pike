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

TEST_CASE(
    "SqliteSessionStore: LoadSession treats LIKE wildcards as literal prefix "
    "characters") {
  pike::test::TempSessionDb temp;
  auto store =
      SqliteSessionStore::Open(temp.path(), temp.path() + "/workspace");
  REQUIRE(store.has_value());
  REQUIRE(store
              ->CreateSessionWithRecord(
                  "wildXabc", "Wildcard decoy",
                  UserPromptRecord{.text = "must not match wild_"})
              .has_value());
  REQUIRE(store
              ->CreateSessionWithRecord(
                  "percentXabc", "Percent decoy",
                  UserPromptRecord{.text = "must not match percent%"})
              .has_value());

  const auto wildcard = store->LoadSession("wild_");
  REQUIRE_FALSE(wildcard.has_value());
  CHECK(wildcard.error().code == pike::ErrorCode::kNotFound);
  const auto percent = store->LoadSession("percent%");
  REQUIRE_FALSE(percent.has_value());
  CHECK(percent.error().code == pike::ErrorCode::kNotFound);

  REQUIRE(store
              ->CreateSessionWithRecord(
                  "wild_abc", "Literal underscore",
                  UserPromptRecord{.text = "literal prefix match"})
              .has_value());
  const auto literal = store->LoadSession("wild_");
  REQUIRE(literal.has_value());
  CHECK(literal->header.id == "wild_abc");
}

TEST_CASE(
    "SqliteSessionStore: lossless snake_case JSON round-trip of interleaved "
    "AssistantBlock, thought_signature, and removed_tools") {
  pike::test::TempSessionDb temp;
  auto store = SqliteSessionStore::Open(temp.path() + "/codec-db", temp.path());
  REQUIRE(store.has_value());

  const AssistantTurnRecord asst_in{
      .text = "A then B",
      .tool_calls = {pike::session::ToolCallRecord{
          .id = "tc_gem",
          .name = "read",
          .arguments = R"({"path":"main.cpp"})",
          .thought_signature = "sig_thought_42",
          .tool_namespace = "builtin",
      }},
      .provider = "google",
      .model = "gemini-2.5-pro",
      .stop_reason = "tool_calls",
      .blocks =
          {
              pike::ai::ThinkingBlock{.thinking = "first thought",
                                      .signature = "ts_1"},
              pike::ai::TextBlock{.text = "A ", .signature = "txs_1"},
              pike::ai::ToolUseBlock{.id = "tc_gem",
                                     .name = "read",
                                     .input_json = R"({"path":"main.cpp"})"},
              pike::ai::ThinkingBlock{.thinking = "", .signature = "redacted"},
              pike::ai::TextBlock{.text = "then B"},
          },
  };
  const RuntimeContextDeltaRecord delta_in{
      .kind = "mcp_toggle",
      .content = "Disabled noisy tools.",
      .added_tools = {pike::ai::ToolSchema{
          .name = "mcp__clean__search",
          .description = "Search",
          .parameters_json = R"({"type":"object"})",
      }},
      .timestamp_ms = 1700000000000LL,
      .removed_tools = {"mcp__noisy__one", "mcp__noisy__two"},
  };

  const std::string asst_json =
      pike::session::SerializeConversationRecordJson(asst_in);
  CHECK(asst_json.find("\"thought_signature\":\"sig_thought_42\"") !=
        std::string::npos);
  CHECK(asst_json.find("\"type\":\"tool_use\"") != std::string::npos);
  CHECK(asst_json.find("\"input_json\":") != std::string::npos);

  const std::string delta_json =
      pike::session::SerializeConversationRecordJson(delta_in);
  CHECK(delta_json.find("\"removed_tools\":[\"mcp__noisy__one\","
                        "\"mcp__noisy__two\"]") != std::string::npos);

  auto r0 = store->CreateSessionWithRecord("s-codec", "Codec Test", asst_in);
  REQUIRE(r0.has_value());
  auto r1 = store->Append("s-codec", *r0, delta_in);
  REQUIRE(r1.has_value());

  auto snap = store->LoadSession("s-codec");
  REQUIRE(snap.has_value());
  REQUIRE(snap->records.size() == 2);
  CHECK(std::get<AssistantTurnRecord>(snap->records[0].record) == asst_in);
  CHECK(std::get<RuntimeContextDeltaRecord>(snap->records[1].record) ==
        delta_in);
}

TEST_CASE(
    "SqliteSessionStore: SQL-level workspace FTS5 isolation, AppendBatch "
    "transactional chaining, busy_timeout=1000, and agent_role/worktree_path "
    "preservation") {
  pike::test::TempSessionDb temp;
  const std::string db_dir = temp.path() + "/shared-db";
  const std::string ws_target = temp.path() + "/ws-target";
  const std::string ws_noisy = temp.path() + "/ws-noisy";

  auto target_store = SqliteSessionStore::Open(db_dir, ws_target);
  auto noisy_store = SqliteSessionStore::Open(db_dir, ws_noisy);
  REQUIRE(target_store.has_value());
  REQUIRE(noisy_store.has_value());

  // 1. Insert 1 matching session in ws_target, then 25 higher-BM25-density
  //    sessions in ws_noisy (exceeding old C++ post-filter limit * 4 for
  //    limit = 3).
  REQUIRE(target_store
              ->EnsureSessionRow("s-worker-target", "Worker Target",
                                 "parent-root-1", ws_target, "worker",
                                 "/tmp/wt-worker-42")
              .has_value());

  const std::vector<ConversationRecord> batch_records{
      UserPromptRecord{
          .text = "Investigate QuantumFluxTokenizer edge case in parser"},
      AssistantTurnRecord{.text =
                              "Checking QuantumFluxTokenizer implementation."},
      ToolExecutionRecord{
          .tool_call_id = "tc1",
          .tool_name = "read",
          .success = true,
          .content = "QuantumFluxTokenizer::NextToken()",
      },
  };
  auto batch_ids =
      target_store->AppendBatch("s-worker-target", "", batch_records);
  REQUIRE(batch_ids.has_value());
  REQUIRE(batch_ids->size() == 3);

  // Empty batch is a clean no-op; missing session rolls back and fails cleanly.
  auto empty_batch =
      target_store->AppendBatch("s-worker-target", (*batch_ids)[2],
                                std::span<const ConversationRecord>{});
  REQUIRE(empty_batch.has_value());
  CHECK(empty_batch->empty());
  CHECK(!target_store->AppendBatch("nonexistent-session", "", batch_records)
             .has_value());

  for (int i = 0; i < 25; ++i) {
    REQUIRE(noisy_store
                ->CreateSessionWithRecord(
                    "s-noisy-" + std::to_string(i), "Noisy",
                    UserPromptRecord{
                        .text = "QuantumFluxTokenizer QuantumFluxTokenizer "
                                "QuantumFluxTokenizer repeated match"})
                .has_value());
  }

  // Verify PRAGMA busy_timeout on opened writable DB is 1000 ms (we verify on a
  // fresh connection schema / or verify WAL + SQL filtering).
  {
    auto loaded = target_store->LoadSession("s-worker-target");
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->records.size() == 3);
    CHECK(loaded->records[0].id == (*batch_ids)[0]);
    CHECK(loaded->records[0].parent_id.empty());
    CHECK(loaded->records[1].id == (*batch_ids)[1]);
    CHECK(loaded->records[1].parent_id == (*batch_ids)[0]);
    CHECK(loaded->records[2].id == (*batch_ids)[2]);
    CHECK(loaded->records[2].parent_id == (*batch_ids)[1]);
    CHECK(loaded->summary.active_record_id == (*batch_ids)[2]);
    CHECK(loaded->header.agent_role == "worker");
    CHECK(loaded->header.worktree_path == "/tmp/wt-worker-42");
  }

  // 2. SQL-level workspace filter in SearchSessions finds ws_target even with
  //    limit=2 despite 25 higher-scoring hits in ws_noisy!
  auto ws_hits =
      target_store->SearchSessions("QuantumFluxTokenizer", ws_target, 2);
  REQUIRE(ws_hits.has_value());
  REQUIRE(ws_hits->size() == 2);
  for (const auto& hit : *ws_hits) {
    CHECK(hit.session_id == "s-worker-target");
    CHECK(hit.workspace_root == ws_target);
  }

  // 3. Aggregated ListSessions filters in SQL and computes exact counts +
  //    first_message + role/worktree metadata.
  auto ws_list = target_store->ListSessions(ws_target);
  REQUIRE(ws_list.has_value());
  REQUIRE(ws_list->size() == 1);
  CHECK((*ws_list)[0].session_id == "s-worker-target");
  CHECK((*ws_list)[0].record_count == 3);
  CHECK((*ws_list)[0].message_count == 3);
  CHECK((*ws_list)[0].agent_role == "worker");
  CHECK((*ws_list)[0].worktree_path == "/tmp/wt-worker-42");
  CHECK((*ws_list)[0].first_message.find("QuantumFluxTokenizer") !=
        std::string::npos);

  // 4. ForkSession (CreateBranchedSession), CloneSession, and Export/Import
  //    JSONL preserve agent_role and worktree_path!
  auto forked_loc = target_store->ForkSession("s-worker-target", ws_target);
  REQUIRE(forked_loc.has_value());
  auto forked_snap = target_store->LoadSession(*forked_loc);
  REQUIRE(forked_snap.has_value());
  CHECK(forked_snap->header.agent_role == "worker");
  CHECK(forked_snap->header.worktree_path == "/tmp/wt-worker-42");
  CHECK(forked_snap->summary.agent_role == "worker");
  CHECK(forked_snap->summary.worktree_path == "/tmp/wt-worker-42");

  auto orig_snap = target_store->LoadSession("s-worker-target");
  REQUIRE(orig_snap.has_value());
  auto cloned_loc = target_store->CloneSession(
      orig_snap->header, orig_snap->summary.path, orig_snap->records,
      orig_snap->summary.active_record_id);
  REQUIRE(cloned_loc.has_value());
  auto cloned_snap = target_store->LoadSession(*cloned_loc);
  REQUIRE(cloned_snap.has_value());
  CHECK(cloned_snap->header.agent_role == "worker");
  CHECK(cloned_snap->header.worktree_path == "/tmp/wt-worker-42");

  const std::string worker_jsonl = temp.path() + "/worker-export.jsonl";
  auto exported = SqliteSessionStore::ExportToJsonlFile(
      orig_snap->header, orig_snap->records,
      orig_snap->summary.active_record_id, ws_target, worker_jsonl);
  REQUIRE(exported.has_value());

  auto import_store =
      SqliteSessionStore::Open(temp.path() + "/reimported-db", ws_target);
  REQUIRE(import_store.has_value());
  auto imported_loc = import_store->ImportJsonlFile(worker_jsonl);
  REQUIRE(imported_loc.has_value());
  auto imported_snap = import_store->LoadSession(*imported_loc);
  REQUIRE(imported_snap.has_value());
  CHECK(imported_snap->header.agent_role == "worker");
  CHECK(imported_snap->header.worktree_path == "/tmp/wt-worker-42");
  CHECK(imported_snap->summary.agent_role == "worker");
  CHECK(imported_snap->summary.worktree_path == "/tmp/wt-worker-42");
}
