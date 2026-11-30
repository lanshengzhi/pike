#include "ImageTestData.hpp"
#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "ConversationHistory.hpp"
#include "JsonlSessionCodec.hpp"
#include "JsonlSessionStore.hpp"
#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <array>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <unordered_map>
#include <variant>
#include <vector>

namespace {

using pike::session::AssistantTurnRecord;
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
    "JsonlSessionStore: lazy creation, v3 JSONL format, DAG, Fork/Clone, "
    "Search, Export/Import, Delete, and literal prefix matching") {
  pike::test::TempSessionDir temp;
  REQUIRE(!temp.path().empty());
  const std::string ws_a = temp.path() + "/ws-alpha";
  const std::string ws_b = temp.path() + "/ws-beta";
  const std::string store_dir = temp.path() + "/data";

  auto store_a = JsonlSessionStore::Open(store_dir, ws_a);
  REQUIRE(store_a.has_value());

  std::error_code ec;
  CHECK(!std::filesystem::exists(store_dir, ec));
  CHECK(store_a->ListSessions(ws_a)->empty());
  CHECK(store_a->SearchSessions("anything", ws_a, 10)->empty());
  CHECK(!std::filesystem::exists(store_dir, ec));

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
  REQUIRE(hist.Append(AssistantTurnRecord{
                          .text = "Implemented AnthropicAdapter.",
                          .reasoning = "Need 1h TTL",
                          .reasoning_signature = "sig_wal_1",
                          .provider = "anthropic",
                          .model = "claude-sonnet-4-5",
                          .thinking_level = "high",
                          .usage = pike::ai::TokenUsage{.input = 100,
                                                        .output = 50,
                                                        .cache_read = 20,
                                                        .cache_write = 10,
                                                        .cache_write_1h = 5,
                                                        .total_tokens = 180},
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

  {
    auto raw = pike::ReadFileToString(file_a);
    REQUIRE(raw.has_value());
    const auto lines = SplitNonEmptyLines(*raw);
    REQUIRE(lines.size() == 8);
    glz::generic hdr{};
    glz::generic first{};
    glz::generic genesis{};
    REQUIRE(!glz::read_json(hdr, lines[0]));
    REQUIRE(!glz::read_json(first, lines[1]));
    REQUIRE(!glz::read_json(genesis, lines[2]));
    CHECK(hdr["type"].get_string() == "session");
    CHECK(static_cast<int>(hdr["version"].get_number()) == 3);
    CHECK(hdr["id"].get_string() == sid_a);
    CHECK(hdr["cwd"].get_string() == ws_a);
    CHECK(first["type"].get_string() == "session_info");
    CHECK(first["parentId"].is_null());
    CHECK(first["name"].get_string() == "Alpha Architecture");
    CHECK(genesis["message"]["role"].get_string() == "system");
  }

  const std::string main_tip{hist.active_cursor()};
  REQUIRE(hist.Fork(*u1).has_value());
  auto alt_leaf =
      hist.Append(AssistantTurnRecord{.text = "Alternate Gemini branch"});
  REQUIRE(alt_leaf.has_value());

  auto store_b = JsonlSessionStore::Open(store_dir, ws_b);
  REQUIRE(store_b.has_value());
  REQUIRE(store_b
              ->CreateSessionWithRecord(
                  "sess-beta-1", "Beta Payments",
                  UserPromptRecord{.text = "Fix Stripe webhook retry jitter"})
              .has_value());

  CHECK(store_a->ListSessions(ws_a)->size() == 1);
  CHECK(store_a->ListSessions({})->size() == 2);
  CHECK(store_a->SearchSessions("Stripe webhook", ws_a, 10)->empty());
  auto global = store_a->SearchSessions("Stripe webhook", {}, 10);
  REQUIRE(global.has_value());
  REQUIRE(global->size() == 1);
  CHECK((*global)[0].session_id == "sess-beta-1");
  CHECK((*global)[0].snippet.find("[Stripe]") != std::string::npos);
  CHECK(!store_a
             ->SearchSessions(R"(AnthropicAdapter::Encode --flag "unclosed *)",
                              ws_a, 10)
             ->empty());

  const auto full_snap = store_a->LoadSession(sid_a);
  REQUIRE(full_snap.has_value());
  CHECK(full_snap->records.size() == 8);
  CHECK(full_snap->summary.active_record_id == *alt_leaf);

  auto forked_snap = store_a->LoadSession(*store_a->ForkSession(sid_a, ws_a));
  REQUIRE(forked_snap.has_value());
  CHECK(forked_snap->records.size() == 4);
  CHECK(forked_snap->header.parent_session == file_a);

  auto cloned_snap = store_a->LoadSession(
      *store_a->CloneSession(full_snap->header, full_snap->summary.path,
                             full_snap->records, main_tip));
  REQUIRE(cloned_snap.has_value());
  CHECK(cloned_snap->records.size() == 8);
  CHECK(cloned_snap->summary.active_record_id == main_tip);

  const std::string jsonl_file = temp.path() + "/roundtrip.jsonl";
  REQUIRE(JsonlSessionStore::ExportToJsonlFile(
              full_snap->header, full_snap->records, ws_a, jsonl_file)
              .has_value());
  auto fresh_store =
      JsonlSessionStore::Open(temp.path() + "/imported-dir", ws_a);
  REQUIRE(fresh_store.has_value());
  auto imp_snap =
      fresh_store->LoadSession(*fresh_store->ImportJsonlFile(jsonl_file));
  REQUIRE(imp_snap.has_value());
  REQUIRE(imp_snap->records.size() == full_snap->records.size());
  const auto* imp_tool =
      std::get_if<ToolExecutionRecord>(&imp_snap->records[4].record);
  REQUIRE(imp_tool != nullptr);
  CHECK(imp_tool->spilled_output_path == "/tmp/spill-123.log");
  CHECK(imp_tool->raw_byte_size == 65536);
  CHECK(imp_tool->details_json == R"({"exit":0})");

  REQUIRE(store_b->DeleteSession("sess-beta-1").has_value());
  CHECK(store_a->SearchSessions("Stripe webhook", {}, 10)->empty());

  // Special characters in LoadSession are treated as literal prefixes.
  REQUIRE(store_a
              ->CreateSessionWithRecord("wildXabc", "",
                                        UserPromptRecord{.text = "decoy"})
              .has_value());
  REQUIRE(store_a
              ->CreateSessionWithRecord("percentXabc", "",
                                        UserPromptRecord{.text = "decoy"})
              .has_value());
  CHECK(store_a->LoadSession("wild_").error().code ==
        pike::ErrorCode::kNotFound);
  CHECK(store_a->LoadSession("percent%").error().code ==
        pike::ErrorCode::kNotFound);
  REQUIRE(store_a
              ->CreateSessionWithRecord("wild_abc", "",
                                        UserPromptRecord{.text = "literal"})
              .has_value());
  CHECK(store_a->LoadSession("wild_")->header.id == "wild_abc");
}

TEST_CASE(
    "JsonlSessionStore: interleaved AssistantBlock round-trip, external v3 "
    "unknown entries, and deterministic v1 migration") {
  pike::test::TempSessionDir temp;
  auto store = JsonlSessionStore::Open(temp.path() + "/codec-dir", temp.path());
  REQUIRE(store.has_value());

  const AssistantTurnRecord asst_in{
      .text = "A then B",
      .text_signature = "txs_1",
      .reasoning = "first thought",
      .reasoning_signature = "ts_1",
      .tool_calls = {ToolCallRecord{.id = "tc_gem",
                                    .name = "read",
                                    .arguments = R"({"path":"main.cpp"})",
                                    .thought_signature = "sig_thought_42",
                                    .tool_namespace = "builtin"}},
      .provider = "google",
      .model = "gemini-2.5-pro",
      .thinking_level = "high",
      .stop_reason = "tool_calls",
      .timestamp_ms = 1700000000123LL,
      .blocks = {pike::ai::ThinkingBlock{.thinking = "first thought",
                                         .signature = "ts_1"},
                 pike::ai::TextBlock{.text = "A ", .signature = "txs_1"},
                 pike::ai::ToolUseBlock{.id = "tc_gem",
                                        .name = "read",
                                        .input_json = R"({"path":"main.cpp"})"},
                 pike::ai::ThinkingBlock{.thinking = "",
                                         .signature = "redacted"},
                 pike::ai::TextBlock{.text = "then B"}},
  };
  const RuntimeContextDeltaRecord delta_in{
      .kind = "mcp_toggle",
      .content = "Disabled noisy tools.",
      .added_tools = {pike::ai::ToolSchema{
          .name = "mcp__clean__search",
          .description = "Search",
          .parameters_json = R"({"type":"object"})"}},
      .timestamp_ms = 1700000000000LL,
      .removed_tools = {"mcp__noisy__one", "mcp__noisy__two"},
  };

  auto r0 = store->CreateSessionWithRecord("s-codec", "", asst_in);
  REQUIRE(r0.has_value());
  REQUIRE(store->Append("s-codec", *r0, delta_in).has_value());

  const auto raw =
      pike::ReadFileToString(*store->FindFileForSessionId("s-codec"));
  REQUIRE(raw.has_value());
  CHECK(raw->find("\"api\":\"google-generative-ai\"") != std::string::npos);
  CHECK(raw->find("\"stopReason\":\"toolUse\"") != std::string::npos);
  CHECK(raw->find("\"thoughtSignature\":\"sig_thought_42\"") !=
        std::string::npos);
  CHECK(raw->find("\"toolsRemoved\"") != std::string::npos);

  auto snap = store->LoadSession("s-codec");
  REQUIRE(snap.has_value());
  REQUIRE(snap->records.size() == 2);
  CHECK(std::get<AssistantTurnRecord>(snap->records[0].record) == asst_in);
  CHECK(std::get<RuntimeContextDeltaRecord>(snap->records[1].record) ==
        delta_in);

  const std::string pi_v3 =
      R"({"type":"session","version":3,"id":"pi-ext-1","timestamp":"2026-05-01T10:00:00.000Z","cwd":"/work/pi-proj"})"
      "\n"
      R"({"type":"message","id":"e1","parentId":null,"timestamp":"2026-05-01T10:00:01.000Z","message":{"role":"system","content":"","sections":{"preamble":"You are Pi."},"toolsAdded":[{"name":"read","description":"Read","parameters":{"type":"object"}}],"timestamp":1777629601000}})"
      "\n"
      R"({"type":"message","id":"e2","parentId":"e1","timestamp":"2026-05-01T10:00:02.000Z","message":{"role":"user","content":"Hello Pi","timestamp":1777629602000}})"
      "\n"
      R"({"type":"custom","id":"e3","parentId":"e2","timestamp":"2026-05-01T10:00:03.000Z","customType":"pi.state","data":{}})"
      "\n"
      R"({"type":"message","id":"e4","parentId":"e3","timestamp":"2026-05-01T10:00:04.000Z","message":{"role":"assistant","content":[{"type":"text","text":"Hi!"}],"provider":"anthropic","model":"claude-sonnet-4-5","stopReason":"stop","timestamp":1777629604000}})"
      "\n"
      R"({"type":"model_change","id":"e5","parentId":"e4","timestamp":"2026-05-01T10:00:05.000Z","provider":"openai","modelId":"gpt-5"})"
      "\n"
      R"({"type":"thinking_level_change","id":"e6","parentId":"e5","timestamp":"2026-05-01T10:00:06.000Z","thinkingLevel":"medium"})"
      "\n"
      R"({"type":"session_info","id":"e7","parentId":"e6","timestamp":"2026-05-01T10:00:07.000Z","name":"Imported Pi"})"
      "\n";
  auto p3 = pike::session::detail::ParseJsonlContent(
      pi_v3, "/tmp/pi-ext-1.jsonl", "/fallback");
  REQUIRE(p3.has_value());
  REQUIRE(p3->records.size() == 6);
  CHECK(p3->summary.title == "Imported Pi");
  CHECK(p3->records[2].id == "e4");
  CHECK(p3->records[2].parent_id == "e2");
  CHECK(std::get<ModelChangeRecord>(p3->records[3].record).model_id == "gpt-5");
  CHECK(std::get<ThinkingLevelChangeRecord>(p3->records[4].record)
            .thinking_level == "medium");
  CHECK(std::get<SessionInfoRecord>(p3->records[5].record).name ==
        std::optional<std::string>{"Imported Pi"});

  const std::string pi_v1 =
      R"({"type":"session","id":"pi-v1","timestamp":"2025-01-01T00:00:00.000Z","cwd":"/work/v1"})"
      "\n"
      R"({"type":"message","timestamp":"2025-01-01T00:00:01.000Z","message":{"role":"user","content":"v1","timestamp":1735689601000}})"
      "\n"
      R"({"type":"message","timestamp":"2025-01-01T00:00:02.000Z","message":{"role":"assistant","content":[{"type":"text","text":"ok"}],"stopReason":"stop","timestamp":1735689602000}})"
      "\n";
  auto p1a =
      pike::session::detail::ParseJsonlContent(pi_v1, "/tmp/v1.jsonl", "/fb");
  auto p1b =
      pike::session::detail::ParseJsonlContent(pi_v1, "/tmp/v1.jsonl", "/fb");
  REQUIRE(p1a.has_value());
  REQUIRE(p1a->records.size() == 2);
  CHECK(p1a->records[1].parent_id == p1a->records[0].id);
  CHECK(p1a->records[0].id == p1b->records[0].id);
  CHECK(p1a->records[1].id == p1b->records[1].id);
}

TEST_CASE(
    "JsonlSessionStore: security guards, workspace collision isolation, and "
    "AppendBatch") {
  CHECK(pike::session::EncodeSessionDirName("/home/user/my-repo") ==
        "--home-user-my-repo--");
  CHECK(pike::session::EncodeSessionDirName("/a/b:c") == "--a-b-c--");

  pike::test::TempSessionDir temp;
  std::error_code ec;
  std::filesystem::create_directories(temp.path(), ec);

  const std::string evil_jsonl = temp.path() + "/evil-import.jsonl";
  {
    std::ofstream ofs(evil_jsonl);
    ofs << R"({"type":"session","version":3,"id":"safe-id","timestamp":"../../escape","cwd":"/work/demo"})"
           "\n"
        << R"({"type":"compaction","id":"c1","parentId":null,"timestamp":"2026-05-01T10:00:01.000Z","summary":"Compacted","firstKeptEntryId":"c1","tokensBefore":12000,"systemMessage":{"role":"system","content":"Checkpoint prompt","toolsAdded":[{"name":"read","description":"Read","parameters":{"type":"object"}}],"timestamp":1777629601000}})"
           "\n";
  }
  const std::string import_dir = temp.path() + "/imported";
  auto store = JsonlSessionStore::Open(import_dir, "/work/demo");
  REQUIRE(store.has_value());
  auto imp_path = store->ImportJsonlFile(evil_jsonl);
  REQUIRE(imp_path.has_value());
  CHECK(imp_path->starts_with(import_dir + "/"));
  CHECK(imp_path->find("..") == std::string::npos);

  auto loaded = store->LoadSession(*imp_path);
  REQUIRE(loaded.has_value());
  const auto* comp =
      std::get_if<CompactionBoundaryRecord>(&loaded->records[0].record);
  REQUIRE(comp != nullptr);
  REQUIRE(comp->system_checkpoint.has_value());
  CHECK(comp->system_checkpoint->frozen_system_prompt == "Checkpoint prompt");

  CHECK(JsonlSessionStore::ExportToJsonlFile(loaded->header, loaded->records,
                                             "/work/demo", *imp_path, *imp_path)
            .error()
            .code == pike::ErrorCode::kInvalidArgument);

  const std::string non_session = temp.path() + "/not-a-session.jsonl";
  {
    std::ofstream ofs(non_session);
    ofs << R"({"hello":"world"})" << "\n";
  }
  CHECK_FALSE(pike::session::DeletePersistedSession(non_session).has_value());
  CHECK_FALSE(store->DeleteSession(non_session).has_value());
  CHECK(std::filesystem::is_regular_file(non_session, ec));

  // Encoded dir collision (`/a/b` vs `/a-b`) stays isolated by workspace cwd.
  const std::string prev_data =
      std::getenv("PIKE_DATA_DIR") ? std::getenv("PIKE_DATA_DIR") : "";
  const std::string prev_sdir =
      std::getenv("PIKE_SESSION_DIR") ? std::getenv("PIKE_SESSION_DIR") : "";
  ::setenv("PIKE_DATA_DIR", (temp.path() + "/xdg-data").c_str(), 1);
  ::unsetenv("PIKE_SESSION_DIR");
  const std::string ws_slash = temp.path() + "/a/b";
  const std::string ws_dash = temp.path() + "/a-b";
  auto dir_slash = pike::session::ResolveSessionDir("", ws_slash);
  REQUIRE(dir_slash.has_value());
  CHECK(*dir_slash == *pike::session::ResolveSessionDir("", ws_dash));
  auto s_slash = JsonlSessionStore::Open(*dir_slash, ws_slash);
  auto s_dash = JsonlSessionStore::Open(*dir_slash, ws_dash);
  REQUIRE(s_slash
              ->CreateSessionWithRecord("id-slash", "",
                                        UserPromptRecord{.text = "sharedterm"})
              .has_value());
  REQUIRE(s_dash
              ->CreateSessionWithRecord("id-dash", "",
                                        UserPromptRecord{.text = "sharedterm"})
              .has_value());
  CHECK((*pike::session::ListPersistedSessions("", ws_slash))[0].session_id ==
        "id-slash");
  CHECK((*pike::session::ListPersistedSessions("", ws_dash))[0].session_id ==
        "id-dash");
  CHECK((*pike::session::SearchPersistedSessions("sharedterm", false, 10,
                                                 ws_slash))[0]
            .session_id == "id-slash");
  if (!prev_data.empty()) {
    ::setenv("PIKE_DATA_DIR", prev_data.c_str(), 1);
  } else {
    ::unsetenv("PIKE_DATA_DIR");
  }
  if (!prev_sdir.empty()) {
    ::setenv("PIKE_SESSION_DIR", prev_sdir.c_str(), 1);
  }

  // AppendBatch + workspace search isolation against noisy workspace.
  const std::string shared_dir = temp.path() + "/shared";
  const std::string ws_t = temp.path() + "/ws-target";
  const std::string ws_n = temp.path() + "/ws-noisy";
  auto ts = JsonlSessionStore::Open(shared_dir, ws_t);
  auto ns = JsonlSessionStore::Open(shared_dir, ws_n);
  REQUIRE(ts->EnsureSessionFile("s-t", "Target", "p1", ws_t).has_value());
  const std::vector<ConversationRecord> batch{
      UserPromptRecord{.text = "QuantumFluxTokenizer edge case"},
      AssistantTurnRecord{.text = "Checking QuantumFluxTokenizer."},
      ToolExecutionRecord{.tool_call_id = "tc1",
                          .tool_name = "read",
                          .success = true,
                          .content = "QuantumFluxTokenizer::Next()"},
  };
  auto ids = ts->AppendBatch("s-t", "", batch);
  REQUIRE(ids.has_value());
  REQUIRE(ids->size() == 3);
  CHECK(ts->AppendBatch("s-t", (*ids)[2], std::span<const ConversationRecord>{})
            ->empty());
  CHECK_FALSE(ts->AppendBatch("missing", "", batch).has_value());
  for (int i = 0; i < 6; ++i) {
    REQUIRE(ns->CreateSessionWithRecord(
                  "s-n-" + std::to_string(i), "Noisy",
                  UserPromptRecord{.text = "QuantumFluxTokenizer repeated"})
                .has_value());
  }
  auto hits = ts->SearchSessions("QuantumFluxTokenizer", ws_t, 2);
  REQUIRE(hits.has_value());
  REQUIRE(hits->size() == 2);
  for (const auto& h : *hits) {
    CHECK(h.session_id == "s-t");
    CHECK(h.workspace_root == ws_t);
  }
}

TEST_CASE(
    "JsonlSessionStore: read details_json persists body-free with exact 64-bit "
    "mtime_ns and strips _pike on reload") {
  pike::test::TempSessionDir temp;
  const std::string store_dir = temp.path() + "/store";
  const std::string ws_dir = temp.path() + "/ws";
  std::error_code ec;
  REQUIRE(std::filesystem::create_directories(ws_dir, ec));

  const std::string text_path = ws_dir + "/notes.txt";
  const std::string png_path = ws_dir + "/dot.png";
  const std::string png_bytes = pike::test::MakeMinimalPng(2, 2);
  const std::string png_b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(png_bytes.data()),
      png_bytes.size()});
  {
    std::ofstream ofs(text_path, std::ios::binary | std::ios::trunc);
    ofs << "secret-unique-body-line-1\nline-2\nline-3\n";
  }
  {
    std::ofstream ofs(png_path, std::ios::binary | std::ios::trunc);
    ofs.write(png_bytes.data(), static_cast<std::streamsize>(png_bytes.size()));
  }
  const std::array<timespec, 2> exact_times{
      timespec{.tv_sec = 1'795'846'752LL, .tv_nsec = 123'456'789LL},
      timespec{.tv_sec = 1'795'846'752LL, .tv_nsec = 123'456'789LL},
  };
  REQUIRE(::utimensat(AT_FDCWD, text_path.c_str(), exact_times.data(), 0) == 0);
  REQUIRE(::utimensat(AT_FDCWD, png_path.c_str(), exact_times.data(), 0) == 0);
  struct stat text_st{};
  REQUIRE(::stat(text_path.c_str(), &text_st) == 0);
  const std::int64_t expected_mtime_ns =
      static_cast<std::int64_t>(text_st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(text_st.st_mtim.tv_nsec);

  auto store = JsonlSessionStore::Open(store_dir, ws_dir);
  REQUIRE(store.has_value());
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = ws_dir}};
  pike::ai::MockScript script;
  script.models = {pike::ai::ModelInfo{
      .id = "vision-model",
      .provider = "mock",
      .input_modalities = {pike::ai::InputModality::kText,
                           pike::ai::InputModality::kImage}}};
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
  auto hist = ConversationHistory::Create(*store, "Read Details Roundtrip");
  REQUIRE(hist.has_value());
  pike::session::SessionCoordinator coord{
      loop, adapter, pipeline, *hist, {.model = "vision-model"}};
  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, coord, pike::session::SubmitPrompt{"read both"})
              .has_value());

  const std::string session_path = (*store->ListSessions(ws_dir))[0].path;
  const auto raw_jsonl = pike::ReadFileToString(session_path);
  REQUIRE(raw_jsonl.has_value());
  int raw_seen = 0;
  for (const std::string& line : SplitNonEmptyLines(*raw_jsonl)) {
    glz::generic_u64 entry{};
    REQUIRE(!glz::read_json(entry, line));
    if (!entry.contains("message") ||
        entry["message"]["role"].get_string() != "toolResult") {
      continue;
    }
    const auto& det = entry["message"]["details"];
    CHECK(det.contains("_pike"));
    std::string ser;
    REQUIRE(!glz::write_json(det, ser));
    CHECK(ser.find("secret-unique-body-line-1") == std::string::npos);
    CHECK(ser.find(png_b64) == std::string::npos);
    CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
          expected_mtime_ns);
    ++raw_seen;
  }
  CHECK(raw_seen == 2);

  auto reloaded_hist = ConversationHistory::Load(*store, session_path);
  REQUIRE(reloaded_hist.has_value());
  pike::ai::MockAdapter reload_adapter{pike::ai::MockScript{}};
  pike::session::SessionCoordinator reload_coord{loop,
                                                 reload_adapter,
                                                 pipeline,
                                                 *reloaded_hist,
                                                 {.model = "vision-model"}};
  std::unordered_map<std::string, ToolExecutionRecord> tools;
  for (const auto& rec : reload_coord.Snapshot().records) {
    if (const auto* t = std::get_if<ToolExecutionRecord>(&rec.record)) {
      tools[t->tool_call_id] = *t;
    }
  }
  REQUIRE(tools.contains("tc_txt"));
  REQUIRE(tools.contains("tc_img"));
  for (const std::string& id : {"tc_txt", "tc_img"}) {
    glz::generic_u64 det{};
    REQUIRE(!glz::read_json(det, tools.at(id).details_json));
    CHECK_FALSE(det.contains("_pike"));
    CHECK(det["file_identity"]["mtime_ns"].as<std::int64_t>() ==
          expected_mtime_ns);
  }
  glz::generic_u64 img_det{};
  REQUIRE(!glz::read_json(img_det, tools.at("tc_img").details_json));
  CHECK(img_det["image_meta"]["mime_type"].get_string() == "image/png");
  CHECK(img_det["image_meta"]["width"].as<std::uint64_t>() == 2U);
}
