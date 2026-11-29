#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "ConversationHistory.hpp"
#include "JsonlSessionCodec.hpp"
#include "JsonlSessionStore.hpp"
#include "SessionTestHelpers.hpp"
#include "TempSessionDir.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace {

using pike::session::AssistantTurnRecord;
using pike::session::BranchSummaryRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::JsonlSessionStore;
using pike::session::LabelRecord;
using pike::session::ModelChangeRecord;
using pike::session::RuntimeContextDeltaRecord;
using pike::session::SessionGenesisRecord;
using pike::session::SessionInfoRecord;
using pike::session::ThinkingLevelChangeRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UsageRecord;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;

std::vector<std::string> SplitNonEmptyLines(std::string_view text) {
  std::vector<std::string> lines;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view part = nl == std::string_view::npos
                                      ? text.substr(pos)
                                      : text.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? text.size() : nl + 1;
    if (!part.empty()) {
      lines.emplace_back(part);
    }
  }
  return lines;
}

}  // namespace

TEST_CASE(
    "JsonlSessionStore: lazy creation, session JSONL wire format, DAG "
    "branching, Fork/Clone, SearchSessions, and JSONL round-trip") {
  pike::test::TempSessionDir temp;
  REQUIRE(!temp.path().empty());
  const std::string ws_a = temp.path() + "/ws-alpha";
  const std::string ws_b = temp.path() + "/ws-beta";
  const std::string store_dir = temp.path() + "/data";

  auto store_a = JsonlSessionStore::Open(store_dir, ws_a);
  REQUIRE(store_a.has_value());

  // 1. Lazy creation: opening, listing, and searching create NO directory or
  // file on disk.
  std::error_code ec;
  CHECK(!std::filesystem::exists(store_dir, ec));
  REQUIRE(store_a->ListSessions(ws_a).has_value());
  CHECK(store_a->ListSessions(ws_a)->empty());
  REQUIRE(store_a->SearchSessions("anything", ws_a, 10).has_value());
  CHECK(store_a->SearchSessions("anything", ws_a, 10)->empty());
  CHECK(!std::filesystem::exists(store_dir, ec));

  // 2. First write creates `<timestamp>_<id>.jsonl` in session JSONL format
  // and round-trips all ConversationRecord variants + DAG branches.
  auto hist_res = ConversationHistory::Create(*store_a, "Alpha Architecture");
  REQUIRE(hist_res.has_value());
  ConversationHistory hist = std::move(*hist_res);
  const std::string sid_a{hist.session_id()};
  const std::string file_a{hist.session_locator()};
  CHECK(file_a.ends_with("_" + sid_a + ".jsonl"));
  CHECK(!std::filesystem::exists(file_a, ec));

  REQUIRE(hist.Append(SessionGenesisRecord{
                          .frozen_system_prompt = "You are Pike.",
                          .frozen_tools = {pike::ai::ToolSchema{
                              .name = "read",
                              .description = "Read",
                              .parameters_json = R"({"type":"object"})"}},
                      })
              .has_value());
  CHECK(std::filesystem::is_regular_file(file_a, ec));

  auto u1 = hist.Append(
      UserPromptRecord{.text = "Implement native AnthropicAdapter SSE"});
  REQUIRE(u1.has_value());
  REQUIRE(hist
              .Append(AssistantTurnRecord{
                  .text = "Implemented AnthropicAdapter with cache_control.",
                  .reasoning = "Need 1h TTL support",
                  .reasoning_signature = "sig_wal_1",
                  .provider = "anthropic",
                  .model = "claude-sonnet-4-5",
                  .thinking_level = "high",
                  .usage =
                      pike::ai::TokenUsage{
                          .input = 100,
                          .output = 50,
                          .cache_read = 20,
                          .cache_write = 10,
                          .cache_write_1h = 5,
                          .total_tokens = 180,
                          .cost =
                              pike::ai::TokenCost{
                                  .input = 0.001,
                                  .output = 0.002,
                                  .cache_read = 0.0001,
                                  .cache_write = 0.0002,
                                  .total = 0.0033,
                              },
                      },
                  .stop_reason = "stop",
              })
              .has_value());
  REQUIRE(hist.Append(ToolExecutionRecord{
                          .tool_call_id = "tc_spill",
                          .tool_name = "bash",
                          .success = true,
                          .content = "build green",
                          .details_json = R"({"exit":0})",
                          .spilled_output_path = "/tmp/spill-123.log",
                          .raw_byte_size = 65536,
                      })
              .has_value());
  REQUIRE(hist.Append(RuntimeContextDeltaRecord{
                          .kind = "tool_search",
                          .added_tools = {pike::ai::ToolSchema{
                              .name = "mcp__gh__pr",
                              .parameters_json = R"({"type":"object"})"}},
                      })
              .has_value());
  REQUIRE(hist.Append(LabelRecord{.target_id = *u1, .label = "milestone"})
              .has_value());

  // Verify raw session JSONL wire format on disk.
  {
    auto raw = pike::ReadFileToString(file_a);
    REQUIRE(raw.has_value());
    const auto lines = SplitNonEmptyLines(*raw);
    REQUIRE(lines.size() == 8);  // header + session_info + 6 records

    glz::generic hdr{};
    REQUIRE(!glz::read_json(hdr, lines[0]));
    CHECK(hdr["type"].get_string() == "session");
    CHECK(static_cast<int>(hdr["version"].get_number()) == 3);
    CHECK(hdr["id"].get_string() == sid_a);
    CHECK(hdr["cwd"].get_string() == ws_a);

    glz::generic first_entry{};
    REQUIRE(!glz::read_json(first_entry, lines[1]));
    CHECK(first_entry["type"].get_string() == "session_info");
    CHECK(first_entry["parentId"].is_null());
    CHECK(first_entry["name"].get_string() == "Alpha Architecture");

    glz::generic genesis_entry{};
    REQUIRE(!glz::read_json(genesis_entry, lines[2]));
    CHECK(genesis_entry["type"].get_string() == "message");
    CHECK(genesis_entry["message"]["role"].get_string() == "system");
  }

  // Branch from u1 onto an alternate exploration leaf.
  const std::string main_tip{hist.active_cursor()};
  REQUIRE(hist.Fork(*u1).has_value());
  auto alt_leaf =
      hist.Append(AssistantTurnRecord{.text = "Alternate Gemini branch"});
  REQUIRE(alt_leaf.has_value());

  // 3. Second session in a different workspace inside the same store dir.
  auto store_b = JsonlSessionStore::Open(store_dir, ws_b);
  REQUIRE(store_b.has_value());
  REQUIRE(store_b
              ->CreateSessionWithRecord(
                  "sess-beta-1", "Beta Payments",
                  UserPromptRecord{.text = "Fix Stripe webhook retry jitter"})
              .has_value());

  // Workspace-scoped vs global listing & SearchSessions.
  auto list_a = store_a->ListSessions(ws_a);
  REQUIRE(list_a.has_value());
  REQUIRE(list_a->size() == 1);
  CHECK((*list_a)[0].session_id == sid_a);
  CHECK((*list_a)[0].path == file_a);

  auto list_all = store_a->ListSessions({});
  REQUIRE(list_all.has_value());
  CHECK(list_all->size() == 2);

  auto search_ws = store_a->SearchSessions("Stripe webhook", ws_a, 10);
  REQUIRE(search_ws.has_value());
  CHECK(search_ws->empty());

  auto search_global = store_a->SearchSessions("Stripe webhook", {}, 10);
  REQUIRE(search_global.has_value());
  REQUIRE(search_global->size() == 1);
  CHECK((*search_global)[0].session_id == "sess-beta-1");
  CHECK((*search_global)[0].snippet.find("[Stripe]") != std::string::npos);

  // Punctuation / operator characters never fail search tokenization.
  auto search_punct = store_a->SearchSessions(
      R"(AnthropicAdapter::Encode --flag "unclosed -neg OR AND *)", ws_a, 10);
  REQUIRE(search_punct.has_value());
  CHECK(!search_punct->empty());

  // 4. ForkSession & CloneSession.
  const auto full_snap = store_a->LoadSession(sid_a);
  REQUIRE(full_snap.has_value());
  CHECK(full_snap->records.size() == 8);  // session_info + 6 + alt_leaf
  CHECK(full_snap->summary.active_record_id == *alt_leaf);

  auto forked_path = store_a->ForkSession(sid_a, ws_a);
  REQUIRE(forked_path.has_value());
  auto forked_snap = store_a->LoadSession(*forked_path);
  REQUIRE(forked_snap.has_value());
  // Active lineage at alt_leaf: session_info -> genesis -> u1 -> alt_leaf.
  CHECK(forked_snap->records.size() == 4);
  CHECK(forked_snap->header.parent_session == file_a);

  auto cloned_path = store_a->CloneSession(
      full_snap->header, full_snap->summary.path, full_snap->records, main_tip);
  REQUIRE(cloned_path.has_value());
  auto cloned_snap = store_a->LoadSession(*cloned_path);
  REQUIRE(cloned_snap.has_value());
  CHECK(cloned_snap->records.size() == 8);
  CHECK(cloned_snap->summary.active_record_id == main_tip);

  // 5. ExportToJsonlFile + ImportJsonlFile into a brand-new session directory
  // preserves every record, spilled_output_path, raw_byte_size, and DAG links.
  const std::string jsonl_file = temp.path() + "/roundtrip.jsonl";
  auto exported = JsonlSessionStore::ExportToJsonlFile(
      full_snap->header, full_snap->records, ws_a, jsonl_file);
  REQUIRE(exported.has_value());

  auto fresh_store =
      JsonlSessionStore::Open(temp.path() + "/imported-dir", ws_a);
  REQUIRE(fresh_store.has_value());
  auto imported_path = fresh_store->ImportJsonlFile(jsonl_file);
  REQUIRE(imported_path.has_value());
  auto imported_snap = fresh_store->LoadSession(*imported_path);
  REQUIRE(imported_snap.has_value());
  REQUIRE(imported_snap->records.size() == full_snap->records.size());
  const auto* imp_tool =
      std::get_if<ToolExecutionRecord>(&imported_snap->records[4].record);
  REQUIRE(imp_tool != nullptr);
  CHECK(imp_tool->spilled_output_path == "/tmp/spill-123.log");
  CHECK(imp_tool->raw_byte_size == 65536);
  CHECK(imp_tool->details_json == R"({"exit":0})");

  // 6. DeleteSession removes the `.jsonl` file and drops it from search.
  REQUIRE(store_b->DeleteSession("sess-beta-1").has_value());
  auto search_after_del = store_a->SearchSessions("Stripe webhook", {}, 10);
  REQUIRE(search_after_del.has_value());
  CHECK(search_after_del->empty());
}

TEST_CASE(
    "JsonlSessionStore: LoadSession treats special characters as literal "
    "prefix characters") {
  pike::test::TempSessionDir temp;
  auto store = JsonlSessionStore::Open(temp.path(), temp.path() + "/workspace");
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
    "JsonlSessionStore: lossless session JSONL round-trip of interleaved "
    "AssistantBlock, thought_signature, removed_tools, and stopReason") {
  pike::test::TempSessionDir temp;
  auto store = JsonlSessionStore::Open(temp.path() + "/codec-dir", temp.path());
  REQUIRE(store.has_value());

  const AssistantTurnRecord asst_in{
      .text = "A then B",
      .text_signature = "txs_1",
      .reasoning = "first thought",
      .reasoning_signature = "ts_1",
      .tool_calls = {ToolCallRecord{
          .id = "tc_gem",
          .name = "read",
          .arguments = R"({"path":"main.cpp"})",
          .thought_signature = "sig_thought_42",
          .tool_namespace = "builtin",
      }},
      .provider = "google",
      .model = "gemini-2.5-pro",
      .thinking_level = "high",
      .stop_reason = "tool_calls",
      .timestamp_ms = 1700000000123LL,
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

  // Persisted session JSONL uses the camelCase tree schema
  // (`stopReason: "toolUse"`, `toolCall`, `thoughtSignature`, `toolsRemoved`).
  auto r0 = store->CreateSessionWithRecord("s-codec", "", asst_in);
  REQUIRE(r0.has_value());
  auto r1 = store->Append("s-codec", *r0, delta_in);
  REQUIRE(r1.has_value());

  const auto file_path = store->FindFileForSessionId("s-codec");
  REQUIRE(file_path.has_value());
  const auto raw = pike::ReadFileToString(*file_path);
  REQUIRE(raw.has_value());
  CHECK(raw->find("\"api\":\"google-generative-ai\"") != std::string::npos);
  CHECK(raw->find("\"stopReason\":\"toolUse\"") != std::string::npos);
  CHECK(raw->find("\"type\":\"toolCall\"") != std::string::npos);
  CHECK(raw->find("\"thoughtSignature\":\"sig_thought_42\"") !=
        std::string::npos);
  CHECK(raw->find("\"toolsRemoved\"") != std::string::npos);

  auto snap = store->LoadSession("s-codec");
  REQUIRE(snap.has_value());
  REQUIRE(snap->records.size() == 2);
  CHECK(std::get<AssistantTurnRecord>(snap->records[0].record) == asst_in);
  CHECK(std::get<RuntimeContextDeltaRecord>(snap->records[1].record) ==
        delta_in);
}

TEST_CASE(
    "JsonlSessionStore: parses external version-3 sessions with unknown entry "
    "types and version-1 auto-migration without breaking parent chains") {
  const std::string pi_v3 =
      R"({"type":"session","version":3,"id":"pi-ext-1","timestamp":"2026-05-01T10:00:00.000Z","cwd":"/work/pi-proj"})"
      "\n"
      R"({"type":"message","id":"e0000001","parentId":null,"timestamp":"2026-05-01T10:00:01.000Z","message":{"role":"system","content":"","sections":{"preamble":"You are Pi.","cwd":"/work/pi-proj"},"toolsAdded":[{"name":"read","description":"Read file","parameters":{"type":"object"}}],"timestamp":1777629601000}})"
      "\n"
      R"({"type":"message","id":"e0000002","parentId":"e0000001","timestamp":"2026-05-01T10:00:02.000Z","message":{"role":"user","content":"Hello Pi","timestamp":1777629602000}})"
      "\n"
      R"({"type":"custom","id":"e0000003","parentId":"e0000002","timestamp":"2026-05-01T10:00:03.000Z","customType":"pi.virtual-model-state","data":{"provider":"anthropic"}})"
      "\n"
      R"({"type":"message","id":"e0000004","parentId":"e0000003","timestamp":"2026-05-01T10:00:04.000Z","message":{"role":"assistant","content":[{"type":"text","text":"Hi from Pi!"}],"provider":"anthropic","model":"claude-sonnet-4-5","stopReason":"stop","timestamp":1777629604000}})"
      "\n"
      R"({"type":"model_change","id":"e0000005","parentId":"e0000004","timestamp":"2026-05-01T10:00:05.000Z","provider":"openai","modelId":"gpt-5"})"
      "\n"
      R"({"type":"thinking_level_change","id":"e0000006","parentId":"e0000005","timestamp":"2026-05-01T10:00:06.000Z","thinkingLevel":"medium"})"
      "\n"
      R"({"type":"session_info","id":"e0000007","parentId":"e0000006","timestamp":"2026-05-01T10:00:07.000Z","name":"Imported Pi Session"})"
      "\n";

  auto parsed = pike::session::detail::ParseJsonlContent(
      pi_v3, "/tmp/pi-ext-1.jsonl", "/fallback");
  REQUIRE(parsed.has_value());
  CHECK(parsed->header.version == 3);
  CHECK(parsed->header.id == "pi-ext-1");
  CHECK(parsed->header.cwd == "/work/pi-proj");
  CHECK(parsed->summary.name == "Imported Pi Session");
  CHECK(parsed->summary.title == "Imported Pi Session");
  CHECK(parsed->summary.first_message == "Hello Pi");
  CHECK(parsed->summary.message_count == 2);

  // Unknown `custom` entry (e0000003) is skipped and e0000004's parentId is
  // remapped cleanly to e0000002 so the active lineage stays intact.
  REQUIRE(parsed->records.size() == 6);
  CHECK(parsed->records[0].id == "e0000001");
  CHECK(
      std::holds_alternative<SessionGenesisRecord>(parsed->records[0].record));
  CHECK(std::get<SessionGenesisRecord>(parsed->records[0].record)
            .frozen_system_prompt.find("You are Pi.") != std::string::npos);
  CHECK(parsed->records[1].id == "e0000002");
  CHECK(parsed->records[2].id == "e0000004");
  CHECK(parsed->records[2].parent_id == "e0000002");
  CHECK(std::get<AssistantTurnRecord>(parsed->records[2].record).text ==
        "Hi from Pi!");
  CHECK(std::get<ModelChangeRecord>(parsed->records[3].record).model_id ==
        "gpt-5");
  CHECK(std::get<ThinkingLevelChangeRecord>(parsed->records[4].record)
            .thinking_level == "medium");
  CHECK(std::get<SessionInfoRecord>(parsed->records[5].record).name ==
        std::optional<std::string>{"Imported Pi Session"});

  // Pi v1 linear format (no id/parentId on entries) auto-chains into a tree.
  const std::string pi_v1 =
      R"({"type":"session","id":"pi-v1","timestamp":"2025-01-01T00:00:00.000Z","cwd":"/work/v1"})"
      "\n"
      R"({"type":"message","timestamp":"2025-01-01T00:00:01.000Z","message":{"role":"user","content":"v1 hello","timestamp":1735689601000}})"
      "\n"
      R"({"type":"message","timestamp":"2025-01-01T00:00:02.000Z","message":{"role":"assistant","content":[{"type":"text","text":"v1 world"}],"stopReason":"stop","timestamp":1735689602000}})"
      "\n";
  auto parsed_v1 = pike::session::detail::ParseJsonlContent(
      pi_v1, "/tmp/pi-v1.jsonl", "/fallback");
  auto parsed_v1_again = pike::session::detail::ParseJsonlContent(
      pi_v1, "/tmp/pi-v1.jsonl", "/fallback");
  REQUIRE(parsed_v1.has_value());
  REQUIRE(parsed_v1_again.has_value());
  REQUIRE(parsed_v1->records.size() == 2);
  CHECK(!parsed_v1->records[0].id.empty());
  CHECK(parsed_v1->records[0].parent_id.empty());
  CHECK(parsed_v1->records[1].parent_id == parsed_v1->records[0].id);
  // Deterministic migration: repeated loads produce identical record IDs.
  CHECK(parsed_v1->records[0].id == parsed_v1_again->records[0].id);
  CHECK(parsed_v1->records[1].id == parsed_v1_again->records[1].id);
}

TEST_CASE(
    "JsonlSessionStore: fail-closed import timestamp sanitization, non-session "
    "delete guard, export overwrite guard, compaction systemMessage, and "
    "workspace encoding collision isolation") {
  pike::test::TempSessionDir temp;
  REQUIRE(!temp.path().empty());
  std::error_code ec;
  std::filesystem::create_directories(temp.path(), ec);

  // 1. Malicious header timestamp with traversal segments must still write
  // inside store_dir (never outside).
  const std::string evil_jsonl = temp.path() + "/evil-import.jsonl";
  {
    std::ofstream ofs(evil_jsonl);
    ofs << R"({"type":"session","version":3,"id":"safe-id","timestamp":"../../escape","cwd":"/work/demo"})"
        << "\n"
        << R"({"type":"compaction","id":"c0000001","parentId":null,"timestamp":"2026-05-01T10:00:01.000Z","summary":"Compacted","firstKeptEntryId":"c0000001","tokensBefore":12000,"systemMessage":{"role":"system","content":"Checkpoint prompt","toolsAdded":[{"name":"read","description":"Read","parameters":{"type":"object"}}],"timestamp":1777629601000}})"
        << "\n";
  }
  const std::string import_dir = temp.path() + "/imported";
  auto store = JsonlSessionStore::Open(import_dir, "/work/demo");
  REQUIRE(store.has_value());
  auto imported_path = store->ImportJsonlFile(evil_jsonl);
  REQUIRE(imported_path.has_value());
  CHECK(imported_path->starts_with(import_dir + "/"));
  CHECK(imported_path->find("..") == std::string::npos);

  // Compaction systemMessage checkpoint round-trips losslessly.
  auto loaded = store->LoadSession(*imported_path);
  REQUIRE(loaded.has_value());
  REQUIRE(loaded->records.size() == 1);
  const auto* comp =
      std::get_if<CompactionBoundaryRecord>(&loaded->records[0].record);
  REQUIRE(comp != nullptr);
  REQUIRE(comp->system_checkpoint.has_value());
  CHECK(comp->system_checkpoint->frozen_system_prompt == "Checkpoint prompt");
  REQUIRE(comp->system_checkpoint->frozen_tools.size() == 1);
  CHECK(comp->system_checkpoint->frozen_tools[0].name == "read");

  // 2. Export refuses to overwrite the active/source session file.
  auto overwrite = JsonlSessionStore::ExportToJsonlFile(
      loaded->header, loaded->records, "/work/demo", *imported_path,
      *imported_path);
  REQUIRE_FALSE(overwrite.has_value());
  CHECK(overwrite.error().code == pike::ErrorCode::kInvalidArgument);

  // 3. Delete refuses arbitrary non-session `.jsonl` files.
  const std::string non_session = temp.path() + "/not-a-session.jsonl";
  {
    std::ofstream ofs(non_session);
    ofs << R"({"hello":"world"})" << "\n";
  }
  CHECK_FALSE(pike::session::DeletePersistedSession(non_session).has_value());
  CHECK_FALSE(store->DeleteSession(non_session).has_value());
  CHECK(std::filesystem::is_regular_file(non_session, ec));

  // 4. Workspaces whose encoded dir names collide (`/a/b` vs `/a-b`) stay
  // isolated in default XDG session listing and search.
  const std::string prev_data = std::getenv("PIKE_DATA_DIR") != nullptr
                                    ? std::getenv("PIKE_DATA_DIR")
                                    : "";
  const std::string prev_sdir = std::getenv("PIKE_SESSION_DIR") != nullptr
                                    ? std::getenv("PIKE_SESSION_DIR")
                                    : "";
  ::setenv("PIKE_DATA_DIR", (temp.path() + "/xdg-data").c_str(), 1);
  ::unsetenv("PIKE_SESSION_DIR");

  const std::string ws_slash = temp.path() + "/a/b";
  const std::string ws_dash = temp.path() + "/a-b";
  CHECK(pike::session::EncodeSessionDirName(ws_slash) ==
        pike::session::EncodeSessionDirName(ws_dash));

  auto dir_slash = pike::session::ResolveSessionDir("", ws_slash);
  auto dir_dash = pike::session::ResolveSessionDir("", ws_dash);
  REQUIRE(dir_slash.has_value());
  REQUIRE(dir_dash.has_value());
  CHECK(*dir_slash == *dir_dash);

  auto store_slash = JsonlSessionStore::Open(*dir_slash, ws_slash);
  auto store_dash = JsonlSessionStore::Open(*dir_dash, ws_dash);
  REQUIRE(store_slash.has_value());
  REQUIRE(store_dash.has_value());
  REQUIRE(store_slash
              ->CreateSessionWithRecord("id-slash", "",
                                        UserPromptRecord{.text = "sharedterm"})
              .has_value());
  REQUIRE(store_dash
              ->CreateSessionWithRecord("id-dash", "",
                                        UserPromptRecord{.text = "sharedterm"})
              .has_value());

  auto list_slash = pike::session::ListPersistedSessions("", ws_slash);
  auto list_dash = pike::session::ListPersistedSessions("", ws_dash);
  REQUIRE(list_slash.has_value());
  REQUIRE(list_dash.has_value());
  REQUIRE(list_slash->size() == 1);
  REQUIRE(list_dash->size() == 1);
  CHECK((*list_slash)[0].session_id == "id-slash");
  CHECK((*list_dash)[0].session_id == "id-dash");

  auto search_slash =
      pike::session::SearchPersistedSessions("sharedterm", false, 10, ws_slash);
  REQUIRE(search_slash.has_value());
  REQUIRE(search_slash->size() == 1);
  CHECK((*search_slash)[0].session_id == "id-slash");

  if (!prev_data.empty()) {
    ::setenv("PIKE_DATA_DIR", prev_data.c_str(), 1);
  } else {
    ::unsetenv("PIKE_DATA_DIR");
  }
  if (!prev_sdir.empty()) {
    ::setenv("PIKE_SESSION_DIR", prev_sdir.c_str(), 1);
  }
}

TEST_CASE(
    "JsonlSessionStore: workspace search isolation, AppendBatch chaining, and "
    "EncodeSessionDirName") {
  CHECK(pike::session::EncodeSessionDirName("/home/user/my-repo") ==
        "--home-user-my-repo--");
  CHECK(pike::session::EncodeSessionDirName("/a/b:c") == "--a-b-c--");

  pike::test::TempSessionDir temp;
  const std::string store_dir = temp.path() + "/shared";
  const std::string ws_target = temp.path() + "/ws-target";
  const std::string ws_noisy = temp.path() + "/ws-noisy";

  auto target_store = JsonlSessionStore::Open(store_dir, ws_target);
  auto noisy_store = JsonlSessionStore::Open(store_dir, ws_noisy);
  REQUIRE(target_store.has_value());
  REQUIRE(noisy_store.has_value());

  REQUIRE(target_store
              ->EnsureSessionFile("s-target-1", "Target Session", "parent-1",
                                  ws_target)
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
  auto batch_ids = target_store->AppendBatch("s-target-1", "", batch_records);
  REQUIRE(batch_ids.has_value());
  REQUIRE(batch_ids->size() == 3);

  auto empty_batch = target_store->AppendBatch(
      "s-target-1", (*batch_ids)[2], std::span<const ConversationRecord>{});
  REQUIRE(empty_batch.has_value());
  CHECK(empty_batch->empty());
  CHECK(!target_store->AppendBatch("nonexistent-session", "", batch_records)
             .has_value());

  for (int i = 0; i < 10; ++i) {
    REQUIRE(noisy_store
                ->CreateSessionWithRecord(
                    "s-noisy-" + std::to_string(i), "Noisy",
                    UserPromptRecord{
                        .text = "QuantumFluxTokenizer QuantumFluxTokenizer "
                                "QuantumFluxTokenizer repeated match"})
                .has_value());
  }

  auto ws_hits =
      target_store->SearchSessions("QuantumFluxTokenizer", ws_target, 2);
  REQUIRE(ws_hits.has_value());
  REQUIRE(ws_hits->size() == 2);
  for (const auto& hit : *ws_hits) {
    CHECK(hit.session_id == "s-target-1");
    CHECK(hit.workspace_root == ws_target);
  }

  auto ws_list = target_store->ListSessions(ws_target);
  REQUIRE(ws_list.has_value());
  REQUIRE(ws_list->size() == 1);
  CHECK((*ws_list)[0].session_id == "s-target-1");
  CHECK((*ws_list)[0].message_count == 3);
  CHECK((*ws_list)[0].first_message.find("QuantumFluxTokenizer") !=
        std::string::npos);
}

TEST_CASE(
    "JsonlSessionStore: read text and image details_json round-trip losslessly "
    "through JSONL and ReadModel") {
  pike::test::TempSessionDir temp;
  const std::string store_dir = temp.path() + "/store";
  const std::string ws_dir = temp.path() + "/ws";
  std::error_code fs_ec;
  REQUIRE(std::filesystem::create_directories(ws_dir, fs_ec));

  const std::string text_path = ws_dir + "/notes.txt";
  {
    std::ofstream ofs(text_path, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs << "secret-unique-body-line-1\nline-2\nline-3\n";
  }
  // Set an exact 64-bit nanosecond mtime with non-zero low bits (> 2^53) to
  // prove JSONL persistence does not lose integer precision via IEEE-754
  // double.
  constexpr std::int64_t kExactSec = 1'795'846'752LL;
  constexpr std::int64_t kExactNsec = 123'456'789LL;
  const std::array<timespec, 2> exact_times{
      timespec{.tv_sec = kExactSec, .tv_nsec = kExactNsec},
      timespec{.tv_sec = kExactSec, .tv_nsec = kExactNsec},
  };
  REQUIRE(::utimensat(AT_FDCWD, text_path.c_str(), exact_times.data(), 0) == 0);

  struct stat text_st{};
  REQUIRE(::stat(text_path.c_str(), &text_st) == 0);
  const std::int64_t expected_text_mtime_ns =
      static_cast<std::int64_t>(text_st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(text_st.st_mtim.tv_nsec);

  const std::string png_bytes{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x00\x02\x00\x00\x00\x02\x08\x02\x00\x00\x00"
      "\x00\x00\x00\x00"
      "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
      "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
  const std::string png_path = ws_dir + "/dot.png";
  {
    std::ofstream ofs(png_path, std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs.write(png_bytes.data(), static_cast<std::streamsize>(png_bytes.size()));
  }
  REQUIRE(::utimensat(AT_FDCWD, png_path.c_str(), exact_times.data(), 0) == 0);
  struct stat png_st{};
  REQUIRE(::stat(png_path.c_str(), &png_st) == 0);
  const std::int64_t expected_png_mtime_ns =
      static_cast<std::int64_t>(png_st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(png_st.st_mtim.tv_nsec);

  const std::string png_b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(png_bytes.data()),
      png_bytes.size()});

  auto store = JsonlSessionStore::Open(store_dir, ws_dir);
  REQUIRE(store.has_value());

  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = ws_dir}};
  pike::ai::MockScript script;
  script.models = {pike::ai::ModelInfo{
      .id = "vision-model",
      .provider = "mock",
      .input_modalities = {pike::ai::InputModality::kText,
                           pike::ai::InputModality::kImage},
  }};
  script.turns = {
      pike::ai::MockTurn{
          .events = {pike::ai::ToolCall{
                         .index = 0,
                         .id = "tc_txt",
                         .name = "read",
                         .arguments = R"({"path":"notes.txt","limit":2})"},
                     pike::ai::ToolCall{.index = 1,
                                        .id = "tc_img",
                                        .name = "read",
                                        .arguments = R"({"path":"dot.png"})"},
                     pike::ai::StreamFinished{
                         .reason = pike::ai::FinishReason::kToolCalls}}},
      pike::ai::MockTurn{
          .events = {pike::ai::TextDelta{.text = "done"},
                     pike::ai::StreamFinished{
                         .reason = pike::ai::FinishReason::kStop}}},
  };
  pike::ai::MockAdapter adapter{std::move(script)};
  auto hist_res = ConversationHistory::Create(*store, "Read Details Roundtrip");
  REQUIRE(hist_res.has_value());
  ConversationHistory history = std::move(*hist_res);
  pike::session::SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "vision-model"}};

  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, coordinator, pike::session::SubmitPrompt{"read both"})
              .has_value());

  // 1. Inspect raw JSONL file on disk: `details` holds read metadata alongside
  //    `_pike` metadata and NEVER duplicates projected text body or base64.
  auto list = store->ListSessions(ws_dir);
  REQUIRE(list.has_value());
  REQUIRE(list->size() == 1);
  auto raw_jsonl = pike::ReadFileToString((*list)[0].path);
  REQUIRE(raw_jsonl.has_value());
  const auto lines = SplitNonEmptyLines(*raw_jsonl);

  bool saw_raw_txt = false;
  bool saw_raw_img = false;
  for (const std::string& line : lines) {
    glz::generic_u64 entry{};
    REQUIRE(!glz::read_json(entry, line));
    if (!entry.contains("type") || entry["type"].get_string() != "message") {
      continue;
    }
    const auto& msg = entry["message"];
    if (!msg.contains("role") || msg["role"].get_string() != "toolResult") {
      continue;
    }
    const std::string call_id = msg["toolCallId"].get_string();
    REQUIRE(msg.contains("details"));
    const auto& det = msg["details"];
    REQUIRE(det.is_object());
    CHECK(det.contains("_pike"));

    std::string det_serialized;
    REQUIRE(!glz::write_json(det, det_serialized));

    if (call_id == "tc_txt") {
      saw_raw_txt = true;
      CHECK(det_serialized.find("secret-unique-body-line-1") ==
            std::string::npos);
      CHECK(det["page_stop"].get_string() == "line_limit_reached");
      CHECK(det["page_hash"].get_string().size() == 16U);
      CHECK(det["mutated_during_read"].get_boolean() == false);
      CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
            expected_text_mtime_ns);
    } else if (call_id == "tc_img") {
      saw_raw_img = true;
      CHECK_FALSE(det.contains("data"));
      CHECK(det_serialized.find(png_b64) == std::string::npos);
      CHECK(det["image_meta"]["mime_type"].get_string() == "image/png");
      CHECK(det["image_meta"]["width"].as<std::uint64_t>() == 2U);
      CHECK(det["image_meta"]["height"].as<std::uint64_t>() == 2U);
      CHECK(det["image_meta"]["byte_size"].as<std::uint64_t>() ==
            png_bytes.size());
      CHECK(det["page_hash"].get_string().size() == 16U);
      CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
            expected_png_mtime_ns);
    }
  }
  CHECK(saw_raw_txt);
  CHECK(saw_raw_img);

  // 2. Reload from JSONL into a fresh ConversationHistory and
  // SessionCoordinator
  //    ReadModel snapshot: details_json round-trips cleanly with `_pike`
  //    stripped and exact 64-bit `file_identity.mtime_ns` preserved.
  auto reloaded_store = JsonlSessionStore::Open(store_dir, ws_dir);
  REQUIRE(reloaded_store.has_value());
  auto reloaded_hist =
      ConversationHistory::Load(*reloaded_store, (*list)[0].path);
  REQUIRE(reloaded_hist.has_value());

  pike::ai::MockAdapter reload_adapter{pike::ai::MockScript{}};
  pike::session::SessionCoordinator reload_coord{loop,
                                                 reload_adapter,
                                                 pipeline,
                                                 *reloaded_hist,
                                                 {.model = "vision-model"}};

  std::unordered_map<std::string, ToolExecutionRecord> reloaded_tools;
  for (const pike::session::ReadRecord& rec : reload_coord.Snapshot().records) {
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&rec.record)) {
      reloaded_tools[tool->tool_call_id] = *tool;
    }
  }
  REQUIRE(reloaded_tools.contains("tc_txt"));
  REQUIRE(reloaded_tools.contains("tc_img"));

  {
    const ToolExecutionRecord& txt = reloaded_tools.at("tc_txt");
    CHECK(txt.arguments_json == R"({"path":"notes.txt","limit":2})");
    CHECK(txt.details_json.find("secret-unique-body-line-1") ==
          std::string::npos);
    glz::generic_u64 det{};
    REQUIRE(!glz::read_json(det, txt.details_json));
    CHECK_FALSE(det.contains("_pike"));
    CHECK(det["file_kind"].get_string() == "regular");
    CHECK(det["page_stop"].get_string() == "line_limit_reached");
    CHECK(det["page_hash"].get_string().size() == 16U);
    CHECK(det["file_identity"]["dev"].as<std::uint64_t>() ==
          static_cast<std::uint64_t>(text_st.st_dev));
    CHECK(det["file_identity"]["ino"].as<std::uint64_t>() ==
          static_cast<std::uint64_t>(text_st.st_ino));
    CHECK(det["file_identity"]["size"].as<std::uint64_t>() ==
          static_cast<std::uint64_t>(text_st.st_size));
    CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
          expected_text_mtime_ns);
  }
  {
    const ToolExecutionRecord& img = reloaded_tools.at("tc_img");
    CHECK(img.arguments_json == R"({"path":"dot.png"})");
    CHECK(img.details_json.find(png_b64) == std::string::npos);
    glz::generic_u64 det{};
    REQUIRE(!glz::read_json(det, img.details_json));
    CHECK_FALSE(det.contains("_pike"));
    CHECK_FALSE(det.contains("data"));
    CHECK(det["image_meta"]["mime_type"].get_string() == "image/png");
    CHECK(det["image_meta"]["width"].as<std::uint64_t>() == 2U);
    CHECK(det["image_meta"]["height"].as<std::uint64_t>() == 2U);
    CHECK(det["image_meta"]["byte_size"].as<std::uint64_t>() ==
          png_bytes.size());
    CHECK(det["page_hash"].get_string().size() == 16U);
    CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
          expected_png_mtime_ns);
  }
}

TEST_CASE(
    "JsonlSessionStore: truncated, UTF-16 BOM CRLF, and lossy non-UTF-8 read "
    "details_json round-trip losslessly") {
  pike::test::TempSessionDir temp;
  const std::string store_dir = temp.path() + "/store";
  const std::string ws_dir = temp.path() + "/ws";
  std::error_code fs_ec;
  REQUIRE(std::filesystem::create_directories(ws_dir, fs_ec));

  {
    std::ofstream ofs(ws_dir + "/long_line.txt",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs << "JSONLSECRET-" << std::string(60U, 'z') << "\nline-two\n";
  }
  {
    const std::string u16_ascii = "U16JSONLSECRET\r\nline2\r\nline3\r\n";
    std::ofstream ofs(ws_dir + "/win_u16.txt",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    const std::array<char, 2> bom{static_cast<char>(0xFFU),
                                  static_cast<char>(0xFEU)};
    ofs.write(bom.data(), 2);
    for (const char ch : u16_ascii) {
      const std::array<char, 2> unit{ch, '\0'};
      ofs.write(unit.data(), 2);
    }
  }
  {
    std::string lossy =
        "\xEF\xBB\xBF"
        "LOSSYJSONL caf";
    lossy.push_back(static_cast<char>(0xE9U));
    lossy += "\r\nsecond\n";
    std::ofstream ofs(ws_dir + "/lossy_mixed.txt",
                      std::ios::binary | std::ios::trunc);
    REQUIRE(ofs.good());
    ofs.write(lossy.data(), static_cast<std::streamsize>(lossy.size()));
  }

  auto store = JsonlSessionStore::Open(store_dir, ws_dir);
  REQUIRE(store.has_value());

  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = ws_dir}};
  pike::ai::MockScript script;
  script.turns = {
      pike::ai::MockTurn{
          .events =
              {pike::ai::ToolCall{
                   .index = 0,
                   .id = "tc_trunc",
                   .name = "read",
                   .arguments =
                       R"({"path":"long_line.txt","line_offset":1,"limit":1,"max_chars":20})"},
               pike::ai::ToolCall{
                   .index = 1,
                   .id = "tc_u16",
                   .name = "read",
                   .arguments = R"({"path":"win_u16.txt","limit":2})"},
               pike::ai::ToolCall{.index = 2,
                                  .id = "tc_lossy",
                                  .name = "read",
                                  .arguments = R"({"path":"lossy_mixed.txt"})"},
               pike::ai::StreamFinished{
                   .reason = pike::ai::FinishReason::kToolCalls}}},
      pike::ai::MockTurn{
          .events = {pike::ai::TextDelta{.text = "done"},
                     pike::ai::StreamFinished{
                         .reason = pike::ai::FinishReason::kStop}}},
  };
  pike::ai::MockAdapter adapter{std::move(script)};
  auto hist_res = ConversationHistory::Create(*store, "Encoding Details Audit");
  REQUIRE(hist_res.has_value());
  ConversationHistory history = std::move(*hist_res);
  pike::session::SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {}};

  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, coordinator, pike::session::SubmitPrompt{"read all three"})
              .has_value());

  auto check_details = [](const std::string& call_id,
                          const glz::generic_u64& det, bool expect_pike_meta) {
    REQUIRE(det.is_object());
    CHECK(det.contains("_pike") == expect_pike_meta);
    std::string serialized;
    REQUIRE(!glz::write_json(det, serialized));
    CHECK(serialized.find("JSONLSECRET-") == std::string::npos);
    CHECK(serialized.find("U16JSONLSECRET") == std::string::npos);
    CHECK(serialized.find("LOSSYJSONL") == std::string::npos);
    if (call_id == "tc_trunc") {
      CHECK(det["page_stop"].get_string() == "line_truncated");
      CHECK(det["encoding"].get_string() == "utf-8");
      CHECK(det["line_endings"].get_string() == "none");
      CHECK(det["bom"].get_boolean() == false);
      CHECK(det["lossy"].get_boolean() == false);
      REQUIRE(det.contains("next_read"));
      CHECK(det["next_read"]["path"].get_string() == "long_line.txt");
      CHECK(det["next_read"]["line_offset"].as<std::int64_t>() == 1);
      CHECK(det["next_read"]["column_offset"].as<std::uint64_t>() == 21U);
      CHECK(det["next_read"]["limit"].as<std::uint64_t>() == 1U);
      CHECK(det["next_read"]["max_chars"].as<std::uint64_t>() == 20U);
    } else if (call_id == "tc_u16") {
      CHECK(det["page_stop"].get_string() == "line_limit_reached");
      CHECK(det["encoding"].get_string() == "utf-16le");
      CHECK(det["line_endings"].get_string() == "crlf");
      CHECK(det["bom"].get_boolean() == true);
      CHECK(det["lossy"].get_boolean() == false);
      REQUIRE(det.contains("next_read"));
      CHECK(det["next_read"]["path"].get_string() == "win_u16.txt");
      CHECK(det["next_read"]["line_offset"].as<std::int64_t>() == 3);
      CHECK(det["next_read"]["limit"].as<std::uint64_t>() == 2U);
    } else if (call_id == "tc_lossy") {
      CHECK(det["page_stop"].get_string() == "end_of_file");
      CHECK(det["encoding"].get_string() == "utf-8");
      CHECK(det["line_endings"].get_string() == "mixed");
      CHECK(det["bom"].get_boolean() == true);
      CHECK(det["lossy"].get_boolean() == true);
      CHECK_FALSE(det.contains("next_read"));
    }
  };

  auto list = store->ListSessions(ws_dir);
  REQUIRE(list.has_value());
  REQUIRE(list->size() == 1);
  auto raw_jsonl = pike::ReadFileToString((*list)[0].path);
  REQUIRE(raw_jsonl.has_value());

  std::unordered_set<std::string> seen_raw;
  for (const std::string& line : SplitNonEmptyLines(*raw_jsonl)) {
    glz::generic_u64 entry{};
    REQUIRE(!glz::read_json(entry, line));
    if (!entry.contains("type") || entry["type"].get_string() != "message") {
      continue;
    }
    const auto& msg = entry["message"];
    if (!msg.contains("role") || msg["role"].get_string() != "toolResult") {
      continue;
    }
    const std::string call_id = msg["toolCallId"].get_string();
    seen_raw.insert(call_id);
    check_details(call_id, msg["details"], /*expect_pike_meta=*/true);
  }
  CHECK(seen_raw.contains("tc_trunc"));
  CHECK(seen_raw.contains("tc_u16"));
  CHECK(seen_raw.contains("tc_lossy"));

  auto reloaded_store = JsonlSessionStore::Open(store_dir, ws_dir);
  REQUIRE(reloaded_store.has_value());
  auto reloaded_hist =
      ConversationHistory::Load(*reloaded_store, (*list)[0].path);
  REQUIRE(reloaded_hist.has_value());

  pike::ai::MockAdapter reload_adapter{pike::ai::MockScript{}};
  pike::session::SessionCoordinator reload_coord{
      loop, reload_adapter, pipeline, *reloaded_hist, {}};

  std::unordered_set<std::string> seen_reloaded;
  for (const pike::session::ReadRecord& rec : reload_coord.Snapshot().records) {
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&rec.record)) {
      seen_reloaded.insert(tool->tool_call_id);
      glz::generic_u64 det{};
      REQUIRE(!glz::read_json(det, tool->details_json));
      check_details(tool->tool_call_id, det, /*expect_pike_meta=*/false);
    }
  }
  CHECK(seen_reloaded.contains("tc_trunc"));
  CHECK(seen_reloaded.contains("tc_u16"));
  CHECK(seen_reloaded.contains("tc_lossy"));
}
