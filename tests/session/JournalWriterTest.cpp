#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "TempSessionDb.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/session/ContextCompiler.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

using pike::session::AssistantTurnRecord;
using pike::session::BranchSummaryRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::ContextCompiler;
using pike::session::ContextEditRecord;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::CustomEntryRecord;
using pike::session::CustomMessageRecord;
using pike::session::DefaultAgentDir;
using pike::session::DefaultSessionDirForCwd;
using pike::session::EncodeSessionCwd;
using pike::session::IsValidSessionId;
using pike::session::JournalWriter;
using pike::session::LabelRecord;
using pike::session::ListPersistedSessions;
using pike::session::ModelChangeRecord;
using pike::session::SessionInfoRecord;
using pike::session::SystemMessageRecord;
using pike::session::SystemSectionDelta;
using pike::session::ThinkingLevelChangeRecord;
using pike::session::ToolCallRecord;
using pike::session::ToolExecutionRecord;
using pike::session::UnknownEntryRecord;
using pike::session::UsageRecord;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;

std::string ReadFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    return {};
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), f)) {
    content.append(buf, n);
  }
  std::fclose(f);
  return content;
}

void WriteFile(const std::string& path, const std::string& content) {
  std::filesystem::create_directories(
      std::filesystem::path{path}.parent_path());
  std::FILE* f = std::fopen(path.c_str(), "wb");
  REQUIRE(f != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), f) == content.size());
  REQUIRE(std::fclose(f) == 0);
}

std::vector<std::string> SplitNonEmptyLines(const std::string& text) {
  std::vector<std::string> lines;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    const std::string line =
        nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos);
    if (!line.empty()) {
      lines.push_back(line);
    }
    if (nl == std::string::npos) {
      break;
    }
    pos = nl + 1;
  }
  return lines;
}

}  // namespace

TEST_CASE(
    "SessionDirectory: encodes cwd and resolves Agent Directory matching pi") {
  CHECK(EncodeSessionCwd("/home/dev/project") == "--home-dev-project--");
  CHECK(EncodeSessionCwd("/tmp/a/b:c") == "--tmp-a-b-c--");
  CHECK(EncodeSessionCwd("C:\\work\\repo") == "--C--work-repo--");

  pike::test::TempSessionDb temp;
  REQUIRE(::setenv("PIKE_AGENT_DIR", temp.dir().c_str(), 1) == 0);
  auto agent_dir = DefaultAgentDir();
  auto sess_dir = DefaultSessionDirForCwd("/home/dev/project");
  REQUIRE(::unsetenv("PIKE_AGENT_DIR") == 0);
  REQUIRE(agent_dir.has_value());
  CHECK(*agent_dir == temp.dir());
  REQUIRE(sess_dir.has_value());
  CHECK(*sess_dir == temp.dir() + "/sessions/--home-dev-project--");

  CHECK(IsValidSessionId("01948b20-1234-7abc-8def-0123456789ab"));
  CHECK(IsValidSessionId("my_session.v1"));
  CHECK(IsValidSessionId("a"));
  CHECK_FALSE(IsValidSessionId(""));
  CHECK_FALSE(IsValidSessionId("-leading"));
  CHECK_FALSE(IsValidSessionId("trailing-"));
  CHECK_FALSE(IsValidSessionId("has/slash"));
  CHECK_FALSE(IsValidSessionId("has space"));
}

TEST_CASE(
    "ListPersistedSessions: read-only listing never creates directories or "
    "files") {
  pike::test::TempSessionDb temp;

  auto listed = ListPersistedSessions(temp.path());
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
  CHECK(!std::filesystem::exists(temp.path()));

  auto journal = JournalWriter::Open(temp.path(), "/tmp/work");
  REQUIRE(journal.has_value());
  // Opening JournalWriter alone does not create the directory either.
  CHECK(!std::filesystem::exists(temp.path()));

  const auto created = journal->CreateSession("listed title");
  REQUIRE(created.has_value());
  listed = ListPersistedSessions(temp.path());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].session_id == *created);
  CHECK((*listed)[0].name == "listed title");
  CHECK((*listed)[0].title == "listed title");
  CHECK((*listed)[0].cwd == "/tmp/work");

  // An empty path resolves PIKE_SESSION_DIR like the frontends do.
  REQUIRE(::setenv("PIKE_SESSION_DIR", temp.path().c_str(), 1) == 0);
  auto via_env = ListPersistedSessions();
  REQUIRE(::unsetenv("PIKE_SESSION_DIR") == 0);
  REQUIRE(via_env.has_value());
  REQUIRE(via_env->size() == 1);
  CHECK((*via_env)[0].session_id == *created);
}

TEST_CASE(
    "JournalWriter: JSONL v3 writes schema-compliant header and tree-linked "
    "entries") {
  pike::test::TempSessionDb temp;
  auto writer = JournalWriter::Open(temp.path(), "/home/dev/project");
  REQUIRE(writer.has_value());

  auto created = ConversationHistory::Create(*writer);
  REQUIRE(created.has_value());
  // Lazy creation: no file or directory before the first commit.
  CHECK(!std::filesystem::exists(temp.path()));

  auto first = created->Append(UserPromptRecord{.text = "first prompt"});
  REQUIRE(first.has_value());
  const std::string file_path{created->session_file()};
  REQUIRE(!file_path.empty());
  CHECK(std::filesystem::exists(file_path));
  CHECK(
      file_path.ends_with("_" + std::string{created->session_id()} + ".jsonl"));

  auto second = created->Append(AssistantTurnRecord{
      .text = "first answer",
      .api = "openai-completions",
      .provider = "magpie",
      .model = "mock-model",
      .stop_reason = "stop",
  });
  REQUIRE(second.has_value());

  // Verify raw JSONL v3 lines byte-for-schema.
  const std::vector<std::string> lines =
      SplitNonEmptyLines(ReadFile(file_path));
  REQUIRE(lines.size() == 3);

  glz::generic header_doc{};
  REQUIRE(!glz::read_json(header_doc, lines[0]));
  CHECK(header_doc["type"].get_string() == "session");
  CHECK(static_cast<int>(header_doc["version"].get_number()) == 3);
  CHECK(header_doc["id"].get_string() == created->session_id());
  CHECK(header_doc["cwd"].get_string() == "/home/dev/project");
  CHECK(!header_doc["timestamp"].get_string().empty());

  glz::generic user_doc{};
  REQUIRE(!glz::read_json(user_doc, lines[1]));
  CHECK(user_doc["type"].get_string() == "message");
  CHECK(user_doc["id"].get_string() == *first);
  CHECK(user_doc["parentId"].is_null());
  CHECK(user_doc["message"]["role"].get_string() == "user");
  CHECK(user_doc["message"]["content"].get_string() == "first prompt");

  glz::generic asst_doc{};
  REQUIRE(!glz::read_json(asst_doc, lines[2]));
  CHECK(asst_doc["type"].get_string() == "message");
  CHECK(asst_doc["id"].get_string() == *second);
  CHECK(asst_doc["parentId"].get_string() == *first);
  CHECK(asst_doc["message"]["role"].get_string() == "assistant");
  CHECK(asst_doc["message"]["stopReason"].get_string() == "stop");
}

TEST_CASE(
    "JournalWriter: every pi JSONL v3 entry type and unknown entries "
    "round-trip losslessly") {
  pike::test::TempSessionDb temp;

  pike::ai::TokenUsage sample_usage{
      .input = 42,
      .output = 18,
      .cache_read = 5,
      .cache_write = 3,
      .cache_write_1h = 2,
      .reasoning = 7,
      .total_tokens = 68,
      .cost = pike::ai::TokenCost{.input = 0.001,
                                  .output = 0.002,
                                  .cache_read = 0.0001,
                                  .cache_write = 0.0002,
                                  .total = 0.0033,
                                  .total_from_provider = true},
  };

  SystemMessageRecord sys_rec{
      .content = "Base system prompt",
      .sections = {SystemSectionDelta{.name = "env", .value = "Linux"},
                   SystemSectionDelta{.name = "old", .value = std::nullopt}},
      .tools_added = {pike::ai::ToolSchema{
          .name = "read",
          .description = "Read file",
          .parameters_json = R"({"type":"object"})"}},
      .tools_removed = {"legacy_tool"},
      .timestamp_ms = 1700000001000,
  };

  const std::vector<ConversationRecord> expected{
      sys_rec,
      UserPromptRecord{
          .text = "prompt with \"quotes\" and \xf0\x9f\x8e\x89",
          .content_blocks =
              {pike::ai::TextBlock{.text = "prompt with \"quotes\" and "
                                           "\xf0\x9f\x8e\x89"},
               pike::ai::ImageBlock{.data = "AQID", .mime_type = "image/png"}},
          .timestamp_ms = 1700000002000,
      },
      AssistantTurnRecord{
          .text = "assistant text",
          .text_signature = "text-signature-xyz",
          .reasoning = "reasoning text",
          .reasoning_signature = "signature-abc",
          .tool_calls = {ToolCallRecord{.id = "call-a",
                                        .name = "read",
                                        .arguments = R"({"path":"a.txt"})",
                                        .thought_signature = "tsig-1"}},
          .api = "openai-completions",
          .provider = "magpie",
          .model = "claude-sonnet",
          .usage = sample_usage,
          .stop_reason = "toolUse",
          .timestamp_ms = 1700000003000,
      },
      AssistantTurnRecord{
          .api = "openai-completions",
          .provider = "magpie",
          .model = "claude-sonnet",
          .usage = pike::ai::TokenUsage{.cost = pike::ai::TokenCost{}},
          .stop_reason = "aborted",
          .error_message = "interrupt raced with an upstream 500",
          .timestamp_ms = 1700000003500,
      },
      ToolExecutionRecord{
          .tool_call_id = "call-a",
          .tool_name = "read",
          .arguments_json = R"({"path":"a.txt"})",
          .success = false,
          .content = "Error[IoError]: missing",
          .error_code = "IoError",
          .error_message = "missing",
          .timestamp_ms = 1700000004000,
      },
      UserBashRecord{
          .command = "ls -la",
          .output = "total 0\n",
          .exit_code = 0,
          .success = true,
          .cancelled = false,
          .truncated = false,
          .exclude_from_context = true,
          .timestamp_ms = 1700000005000,
      },
      ModelChangeRecord{.provider = "magpie", .model_id = "gpt-5"},
      ThinkingLevelChangeRecord{.thinking_level = "xhigh"},
      UsageRecord{.kind = "cache_warm",
                  .provider = "magpie",
                  .model = "gpt-5",
                  .usage = sample_usage,
                  .note = "warmed"},
      BranchSummaryRecord{
          .summary = "branch explored the journal",
          .source_record_id = "rec-8",
          .details_json = R"({"files":["a.cpp"]})",
          .from_hook = true,
      },
      CompactionBoundaryRecord{
          .summary = "compacted seven older records",
          .compacted_record_count = 4,
          .first_kept_record_id = "kept-1",
          .tokens_before = 45000,
          .system_message = sys_rec,
          .usage = sample_usage,
          .details_json = R"({"version":1})",
          .from_hook = false,
      },
      ContextEditRecord{
          .target_id = "target-1",
          .omit = true,
      },
      ContextEditRecord{
          .target_id = "target-2",
          .omit = false,
          .replacement_text = "replaced body",
          .replacement_raw_json = R"("replaced body")",
      },
      LabelRecord{.target_id = "target-1", .label = std::string{"important"}},
      SessionInfoRecord{.name = std::string{"Round Trip Session"}},
      CustomEntryRecord{.custom_type = "codemode-store",
                        .data_json = R"({"key":"v","n":3})"},
      CustomMessageRecord{.custom_type = "ext-msg",
                          .content_text = "hello from extension",
                          .display = true,
                          .details_json = R"({"ok":true})"},
      UnknownEntryRecord{
          .entry_type = "future_extension_event",
          .raw_json =
              R"({"type":"future_extension_event","id":"x","parentId":null,"timestamp":"2026-01-01T00:00:00.000Z","payload":{"a":1}})",
      },
  };

  std::string session_id;
  {
    auto writer = JournalWriter::Open(temp.path(), "/tmp/rt");
    REQUIRE(writer.has_value());
    auto created = writer->CreateSession();
    REQUIRE(created.has_value());
    session_id = *created;
    std::string parent;
    for (const ConversationRecord& record : expected) {
      auto appended = writer->Append(session_id, parent, record);
      REQUIRE(appended.has_value());
      parent = *appended;
    }
  }

  auto writer = JournalWriter::Open(temp.path(), "/tmp/rt");
  REQUIRE(writer.has_value());
  auto snapshot = writer->LoadSession(session_id);
  REQUIRE(snapshot.has_value());
  REQUIRE(snapshot->records.size() == expected.size());
  for (std::size_t i = 0; i < expected.size() - 1; ++i) {
    CAPTURE(i);
    CHECK(snapshot->records[i].record == expected[i]);
  }
  const auto* unknown =
      std::get_if<UnknownEntryRecord>(&snapshot->records.back().record);
  REQUIRE(unknown != nullptr);
  CHECK(unknown->entry_type == "future_extension_event");
  CHECK(unknown->raw_json.find("\"payload\":{\"a\":1}") != std::string::npos);
  CHECK(snapshot->summary.name == "Round Trip Session");
  CHECK(snapshot->summary.title == "Round Trip Session");
}

TEST_CASE(
    "JournalWriter: real pi v3 fixture loads cleanly and projects through "
    "ContextCompiler") {
  const std::string fixture =
      std::string{PIKE_TEST_FIXTURE_DIR} + "/pi_v3_session.jsonl";
  JournalWriter reader = JournalWriter::InMemory("/home/dev/project");
  auto loaded = ConversationHistory::Load(reader, fixture);
  REQUIRE(loaded.has_value());

  CHECK(loaded->session_id() == "01948b20-1234-7abc-8def-0123456789ab");
  CHECK(loaded->cwd() == "/home/dev/project");
  CHECK(loaded->parent_session() ==
        "/home/dev/.pi/agent/sessions/--home-dev-project--/parent.jsonl");
  CHECK(loaded->SessionName() == "Pi Interop Fixture");
  CHECK(loaded->LabelFor("usr00001") ==
        std::optional<std::string>{"checkpoint-1"});

  const auto settings = loaded->ContextSettings();
  CHECK(settings.provider == "anthropic");
  CHECK(settings.model_id == "claude-sonnet-4-5");
  CHECK(settings.thinking_level == "high");

  // Unknown future entry survived load losslessly.
  const auto* future = loaded->Find("fut00001");
  REQUIRE(future != nullptr);
  const auto* unk = std::get_if<UnknownEntryRecord>(&future->record);
  REQUIRE(unk != nullptr);
  CHECK(unk->entry_type == "future_pi_v4_entry");
  CHECK(unk->raw_json.find("\"opaquePayload\"") != std::string::npos);

  // ContextCompiler projects the pi fixture matching pi's
  // buildSessionContext():
  // - System deltas replayed: content merged, `skills` removed, `extra` added,
  //   `bash` removed, `grep` added alongside `read`.
  // - `bsh00001` (excludeFromContext: true) omitted; `bsh00002` included.
  // - `ast00002` (stopReason: aborted) skipped from model context.
  // - `csm00001` edited by `edt00001` -> "Edited extension note".
  // - `cst00001` (codemode-store custom) and `fut00001` excluded from LLM msgs.
  const ContextCompiler compiler;
  const pike::ai::InferenceRequest req = compiler.Compile("fallback", *loaded);
  CHECK(req.system ==
        "You are pi.\n\nExtra instruction.\n\nRepo: project\n\nAdded section");
  REQUIRE(req.tools.size() == 2);
  CHECK(req.tools[0].name == "read");
  CHECK(req.tools[1].name == "grep");

  REQUIRE(req.messages.size() == 5);
  CHECK(req.messages[0].role == pike::ai::MessageRole::kUser);
  CHECK(req.messages[0].content == "Inspect this screenshot");
  CHECK(req.messages[0].content_blocks.size() == 2);
  CHECK(req.messages[1].role == pike::ai::MessageRole::kAssistant);
  CHECK(req.messages[2].role == pike::ai::MessageRole::kTool);
  CHECK(req.messages[2].content_blocks.size() == 2);
  CHECK(req.messages[3].role == pike::ai::MessageRole::kUser);
  CHECK(req.messages[3].content.find("echo hi") != std::string::npos);
  CHECK(req.messages[4].role == pike::ai::MessageRole::kUser);
  CHECK(req.messages[4].content == "Edited extension note");
}

TEST_CASE("JournalWriter: --no-session InMemory never writes to disk") {
  JournalWriter writer = JournalWriter::InMemory("/tmp/mem");
  CHECK(!writer.is_persisted());
  auto created = ConversationHistory::Create(writer, "ephemeral");
  REQUIRE(created.has_value());
  CHECK(created->session_file().empty());
  REQUIRE(created->Append(UserPromptRecord{.text = "memory only"}).has_value());
  CHECK(created->session_file().empty());
  CHECK(created->entries().size() == 2);  // session_info + user
  CHECK(created->SessionName() == "ephemeral");
}

TEST_CASE(
    "JournalWriter: fork, clone, import, and HTML/JSONL export work "
    "end-to-end") {
  pike::test::TempSessionDb temp;
  auto writer = JournalWriter::Open(temp.path(), "/tmp/work");
  REQUIRE(writer.has_value());
  auto history = ConversationHistory::Create(*writer);
  REQUIRE(history.has_value());
  const auto u1 = history->Append(UserPromptRecord{.text = "hello"});
  REQUIRE(u1.has_value());
  const auto a1 = history->Append(
      AssistantTurnRecord{.text = "world", .stop_reason = "stop"});
  REQUIRE(a1.has_value());

  // Fork source file into a new session file with parentSession set.
  auto forked_path =
      writer->ForkSessionFile(history->session_file(), "/tmp/work-2");
  REQUIRE(forked_path.has_value());
  auto forked_snap = writer->LoadSessionFile(*forked_path);
  REQUIRE(forked_snap.has_value());
  CHECK(forked_snap->header.parent_session == history->session_file());
  CHECK(forked_snap->header.cwd == "/tmp/work-2");
  CHECK(forked_snap->records.size() == 2);

  // Export branch to JSONL and re-import.
  const std::string exported_jsonl = temp.dir() + "/out.jsonl";
  std::vector<pike::session::HistoryEntry> branch;
  for (const auto* e : history->ActiveLineage()) {
    branch.push_back(*e);
  }
  auto j_out =
      writer->ExportBranchToJsonl(history->header(), branch, exported_jsonl);
  REQUIRE(j_out.has_value());
  CHECK(*j_out == exported_jsonl);
  auto imported_path = writer->ImportSessionFile(exported_jsonl);
  REQUIRE(imported_path.has_value());
  CHECK(std::filesystem::exists(*imported_path));

  // Export to self-contained HTML via JournalWriter::ExportToHtml.
  const std::string exported_html = temp.dir() + "/out.html";
  auto h_out =
      writer->ExportToHtml(history->header(), history->entries(),
                           history->active_cursor(), "sys", exported_html);
  REQUIRE(h_out.has_value());
  const std::string html = ReadFile(*h_out);
  CHECK(html.find("<!DOCTYPE html>") != std::string::npos);
  CHECK(html.find("hello") != std::string::npos);
  CHECK(html.find("world") != std::string::npos);
  CHECK(html.find("id=\"session-data\"") != std::string::npos);
}

TEST_CASE("JournalWriter: LoadSession rejects a persisted parent cycle") {
  pike::test::TempSessionDb temp;
  const std::string cyclic_path = temp.path() + "/cyclic.jsonl";
  WriteFile(
      cyclic_path,
      R"({"type":"session","version":3,"id":"s-cycle","timestamp":"2026-01-01T00:00:00.000Z","cwd":"/tmp"})"
      "\n"
      R"({"type":"message","id":"r1","parentId":"r2","timestamp":"2026-01-01T00:00:01.000Z","message":{"role":"user","content":"a","timestamp":1}})"
      "\n"
      R"({"type":"message","id":"r2","parentId":"r1","timestamp":"2026-01-01T00:00:02.000Z","message":{"role":"assistant","content":[{"type":"text","text":"b"}],"api":"openai-completions","provider":"mock","model":"m","usage":{"input":0,"output":0,"cacheRead":0,"cacheWrite":0,"totalTokens":0,"cost":{"input":0,"output":0,"cacheRead":0,"cacheWrite":0,"total":0}},"stopReason":"stop","timestamp":2}})"
      "\n");

  auto writer = JournalWriter::Open(temp.path());
  REQUIRE(writer.has_value());
  auto snapshot = writer->LoadSession("s-cycle");
  REQUIRE(!snapshot.has_value());
  CHECK(snapshot.error().code == pike::ErrorCode::kParseError);
  CHECK(snapshot.error().message.find("cycle") != std::string::npos);
  CHECK(snapshot.error().message.find("s-cycle") != std::string::npos);
}

TEST_CASE("JournalWriter: lists sessions inside a read-only directory") {
  if (::geteuid() == 0) {
    return;
  }
  pike::test::TempSessionDb temp;
  {
    auto writer = JournalWriter::Open(temp.path(), "/tmp/ro");
    REQUIRE(writer.has_value());
    auto session = writer->CreateSession("read only session");
    REQUIRE(session.has_value());
    REQUIRE(writer->Append(*session, "", UserPromptRecord{.text = "durable"})
                .has_value());
  }
  REQUIRE(::chmod(temp.path().c_str(), 0555) == 0);
  auto listed = ListPersistedSessions(temp.path());
  REQUIRE(::chmod(temp.path().c_str(), 0755) == 0);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].title == "read only session");
}
