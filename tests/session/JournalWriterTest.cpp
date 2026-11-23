#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include "TempSessionDb.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/tools/ToolPipeline.hpp"
#include "ContextCompiler.hpp"
#include "ConversationHistory.hpp"
#include "JournalCodec.hpp"
#include "JournalWriter.hpp"
#include "SessionTestHelpers.hpp"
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

TEST_CASE(
    "JournalCodec: stopReason wire encoding covers every PiStopReason pair "
    "and empty aborted/error turns") {
  struct Case {
    pike::ai::FinishReason finish;
    pike::session::RunOutcome outcome;
    std::string expected_stop_reason;
    std::string error_message;
    bool empty_content;
  };
  const std::vector<Case> cases{
      {pike::ai::FinishReason::kStop, pike::session::RunOutcome::kCompleted,
       "stop", "", false},
      {pike::ai::FinishReason::kLength, pike::session::RunOutcome::kCompleted,
       "length", "", false},
      {pike::ai::FinishReason::kToolCalls,
       pike::session::RunOutcome::kCompleted, "toolUse", "", false},
      {pike::ai::FinishReason::kContentFilter,
       pike::session::RunOutcome::kCompleted, "error", "content filtered",
       true},
      {pike::ai::FinishReason::kStop, pike::session::RunOutcome::kError,
       "error", "upstream 503", true},
      {pike::ai::FinishReason::kStop, pike::session::RunOutcome::kAborted,
       "aborted", "operator interrupt", true},
      {pike::ai::FinishReason::kToolCalls, pike::session::RunOutcome::kAborted,
       "aborted", "", true},
  };

  const pike::session::SessionHeader header{
      .version = 3,
      .id = "sess-stop-reasons",
      .timestamp = "2026-02-01T00:00:00.000Z",
      .cwd = "/tmp/stop",
  };
  std::string jsonl = pike::session::detail::SerializeHeaderLine(header) + "\n";
  std::string parent_id;

  for (std::size_t i = 0; i < cases.size(); ++i) {
    const Case& c = cases[i];
    const std::string stop_reason{
        pike::session::PiStopReason(c.finish, c.outcome)};
    CHECK(stop_reason == c.expected_stop_reason);

    AssistantTurnRecord rec{
        .text = c.empty_content ? "" : ("turn-" + std::to_string(i)),
        .api = "openai-completions",
        .provider = "magpie",
        .model = "test-model",
        .usage = pike::ai::TokenUsage{.cost = pike::ai::TokenCost{}},
        .stop_reason = stop_reason,
        .error_message = c.error_message,
        .timestamp_ms = 1770000000000 + static_cast<std::int64_t>(i),
    };
    if (c.expected_stop_reason == "toolUse") {
      rec.tool_calls.push_back(ToolCallRecord{
          .id = "tc-1",
          .name = "read",
          .arguments = R"({"path":"README.md"})",
          .thought_signature = "tsig-ns",
          .tool_namespace = "fs_tools",
      });
    }

    const std::string id = "r" + std::to_string(i);
    const std::string line = pike::session::detail::SerializeEntryLine(
        id, parent_id, "2026-02-01T00:00:01.000Z", rec);

    // Verify wire JSON directly against pi v1.6.0 contract.
    glz::generic doc{};
    REQUIRE(!glz::read_json(doc, line));
    CHECK(doc["type"].get_string() == "message");
    CHECK(doc["message"]["role"].get_string() == "assistant");
    CHECK(doc["message"]["stopReason"].get_string() == c.expected_stop_reason);
    CHECK(doc["message"]["content"].is_array());
    if (c.empty_content) {
      CHECK(doc["message"]["content"].get_array().empty());
    }
    if (c.error_message.empty()) {
      CHECK(!doc["message"].get_object().contains("errorMessage"));
    } else {
      CHECK(doc["message"]["errorMessage"].get_string() == c.error_message);
    }
    if (c.expected_stop_reason == "toolUse") {
      const auto& blocks = doc["message"]["content"].get_array();
      REQUIRE(blocks.size() == 2);
      CHECK(blocks[1]["type"].get_string() == "toolCall");
      CHECK(blocks[1]["namespace"].get_string() == "fs_tools");
      CHECK(blocks[1]["thoughtSignature"].get_string() == "tsig-ns");
      CHECK(blocks[1]["arguments"]["path"].get_string() == "README.md");
    }

    jsonl += line + "\n";
    parent_id = id;
  }

  auto parsed = pike::session::detail::ParseSessionFileContent(
      "/tmp/stop/session.jsonl", jsonl);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->records.size() == cases.size());
  for (std::size_t i = 0; i < cases.size(); ++i) {
    const auto* asst =
        std::get_if<AssistantTurnRecord>(&parsed->records[i].record);
    REQUIRE(asst != nullptr);
    CHECK(asst->stop_reason == cases[i].expected_stop_reason);
    CHECK(asst->error_message == cases[i].error_message);
    if (cases[i].empty_content) {
      CHECK(asst->text.empty());
      CHECK(asst->tool_calls.empty());
    }
    if (cases[i].expected_stop_reason == "toolUse") {
      REQUIRE(asst->tool_calls.size() == 1);
      CHECK(asst->tool_calls[0].tool_namespace == "fs_tools");
      CHECK(asst->tool_calls[0].thought_signature == "tsig-ns");
      CHECK(asst->tool_calls[0].arguments == R"({"path":"README.md"})");
    }
  }
}

TEST_CASE(
    "JournalCodec: wire edge cases for all v3 entries (sections order, "
    "context_edit assistant blocks, details, labels, custom messages)") {
  const std::string jsonl =
      R"({"type":"session","version":3,"id":"sess-edge","timestamp":"2026-02-02T00:00:00.000Z","cwd":"/tmp/edge"})"
      "\n"
      // System message with array content (pi v1.6.0 supports string |
      // TextContent[]) and ordered sections with explicit null deletion.
      R"({"type":"message","id":"e1","parentId":null,"timestamp":"2026-02-02T00:00:01.000Z","message":{"role":"system","content":[{"type":"text","text":"Line A"},{"type":"text","text":"Line B"}],"sections":{"z_first":"one","a_removed":null,"m_last":"two"},"toolsAdded":[{"name":"grep","description":"Search","parameters":{"type":"object","properties":{"q":{"type":"string"}}}}],"toolsRemoved":[{"name":"old_tool"}],"timestamp":1770000001000}})"
      "\n"
      // ToolResult with mixed pike + external details and image content.
      R"({"type":"message","id":"e2","parentId":"e1","timestamp":"2026-02-02T00:00:02.000Z","message":{"role":"toolResult","toolCallId":"c1","toolName":"view","content":[{"type":"text","text":"img"},{"type":"image","data":"AAAA","mimeType":"image/png"}],"details":{"pike":{"argumentsJson":"{\"p\":\"x\"}","errorCode":"Warn"},"lines":9},"isError":false,"timestamp":1770000002000}})"
      "\n"
      // BashExecution with omitted exitCode and fullOutputPath.
      R"({"type":"message","id":"e3","parentId":"e2","timestamp":"2026-02-02T00:00:03.000Z","message":{"role":"bashExecution","command":"sleep 99","output":"partial","cancelled":true,"truncated":true,"fullOutputPath":"/tmp/out.log","timestamp":1770000003000}})"
      "\n"
      // Message entry with role "custom" (pi CustomMessage).
      R"({"type":"message","id":"e4","parentId":"e3","timestamp":"2026-02-02T00:00:04.000Z","message":{"role":"custom","customType":"ext-inline","content":[{"type":"text","text":"inline"},{"type":"image","data":"BBBB","mimeType":"image/jpeg"}],"details":{"v":2},"display":false,"timestamp":1770000004000}})"
      "\n"
      // ContextEdit with structured assistant blocks (thinking + text +
      // toolCall).
      R"({"type":"context_edit","id":"e5","parentId":"e4","timestamp":"2026-02-02T00:00:05.000Z","targetId":"e1","replacement":{"content":[{"type":"thinking","thinking":"plan","thinkingSignature":"sig-t"},{"type":"text","text":"answer","textSignature":"sig-x"},{"type":"toolCall","id":"tc-9","name":"read","arguments":{"path":"f.cpp"}}]}})"
      "\n"
      // Label cleared via omitted label (pi undefined) and explicit null.
      R"({"type":"label","id":"e6","parentId":"e5","timestamp":"2026-02-02T00:00:06.000Z","targetId":"e1"})"
      "\n"
      R"({"type":"label","id":"e7","parentId":"e6","timestamp":"2026-02-02T00:00:07.000Z","targetId":"e2","label":null})"
      "\n"
      // SessionInfo with no name and CustomEntry with null data.
      R"({"type":"session_info","id":"e8","parentId":"e7","timestamp":"2026-02-02T00:00:08.000Z"})"
      "\n"
      R"({"type":"custom","id":"e9","parentId":"e8","timestamp":"2026-02-02T00:00:09.000Z","customType":"state-reset","data":null})"
      "\n";

  auto parsed = pike::session::detail::ParseSessionFileContent(
      "/tmp/edge/session.jsonl", jsonl);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->records.size() == 9);

  // e1: SystemMessage with ordered sections + null deletion.
  const auto* sys =
      std::get_if<SystemMessageRecord>(&parsed->records[0].record);
  REQUIRE(sys != nullptr);
  CHECK(sys->content == "Line A\nLine B");
  REQUIRE(sys->sections.size() == 3);
  CHECK(sys->sections[0] ==
        SystemSectionDelta{.name = "z_first", .value = "one"});
  CHECK(sys->sections[1] ==
        SystemSectionDelta{.name = "a_removed", .value = std::nullopt});
  CHECK(sys->sections[2] ==
        SystemSectionDelta{.name = "m_last", .value = "two"});
  REQUIRE(sys->tools_added.size() == 1);
  CHECK(sys->tools_added[0].name == "grep");
  REQUIRE(sys->tools_removed.size() == 1);
  CHECK(sys->tools_removed[0] == "old_tool");

  // Re-serialize e1 and verify JSON wire preserves section order + null value.
  const std::string sys_line = pike::session::detail::SerializeEntryLine(
      "e1", "", "2026-02-02T00:00:01.000Z", *sys);
  CHECK(
      sys_line.find(
          R"("sections":{"z_first":"one","a_removed":null,"m_last":"two"})") !=
      std::string::npos);
  CHECK(sys_line.find(R"("toolsRemoved":[{"name":"old_tool"}])") !=
        std::string::npos);

  // e2: Mixed details preserves external details_json AND pike metadata.
  const auto* tool =
      std::get_if<ToolExecutionRecord>(&parsed->records[1].record);
  REQUIRE(tool != nullptr);
  CHECK(tool->arguments_json == R"({"p":"x"})");
  CHECK(tool->error_code == "Warn");
  CHECK(tool->details_json.find("\"lines\":9") != std::string::npos);
  CHECK(tool->content_blocks.size() == 2);

  // e3: BashExecution with omitted exitCode -> -1 and cancelled -> !success.
  const auto* bash = std::get_if<UserBashRecord>(&parsed->records[2].record);
  REQUIRE(bash != nullptr);
  CHECK(bash->exit_code == -1);
  CHECK(bash->cancelled);
  CHECK(!bash->success);
  CHECK(bash->truncated);
  CHECK(bash->full_output_path == "/tmp/out.log");

  // e4: role: "custom" -> CustomMessageRecord with array content &
  // display=false.
  const auto* cm = std::get_if<CustomMessageRecord>(&parsed->records[3].record);
  REQUIRE(cm != nullptr);
  CHECK(cm->custom_type == "ext-inline");
  CHECK(cm->content_is_array);
  CHECK(cm->content_blocks.size() == 2);
  CHECK(!cm->display);
  CHECK(cm->details_json == R"({"v":2})");

  // e5: ContextEdit with assistant blocks round-trips raw JSON and blocks.
  const auto* edit = std::get_if<ContextEditRecord>(&parsed->records[4].record);
  REQUIRE(edit != nullptr);
  CHECK(!edit->omit);
  REQUIRE(edit->replacement_assistant_blocks.size() == 3);
  CHECK(std::holds_alternative<pike::ai::ThinkingBlock>(
      edit->replacement_assistant_blocks[0]));
  CHECK(std::holds_alternative<pike::ai::TextBlock>(
      edit->replacement_assistant_blocks[1]));
  const auto* tu = std::get_if<pike::ai::ToolUseBlock>(
      &edit->replacement_assistant_blocks[2]);
  REQUIRE(tu != nullptr);
  CHECK(tu->id == "tc-9");
  CHECK(tu->name == "read");
  CHECK(tu->input_json == R"({"path":"f.cpp"})");
  const std::string edit_line = pike::session::detail::SerializeEntryLine(
      "e5", "e4", "2026-02-02T00:00:05.000Z", *edit);
  CHECK(edit_line.find(R"("type":"thinking")") != std::string::npos);
  CHECK(edit_line.find(R"("type":"toolCall")") != std::string::npos);

  // e6, e7: Labels cleared -> std::nullopt, serialize with "label":null.
  const auto* l6 = std::get_if<LabelRecord>(&parsed->records[5].record);
  const auto* l7 = std::get_if<LabelRecord>(&parsed->records[6].record);
  REQUIRE(l6 != nullptr);
  REQUIRE(l7 != nullptr);
  CHECK(!l6->label.has_value());
  CHECK(!l7->label.has_value());
  const std::string l6_line = pike::session::detail::SerializeEntryLine(
      "e6", "e5", "2026-02-02T00:00:06.000Z", *l6);
  CHECK(l6_line.find(R"("label":null)") != std::string::npos);

  // e8: SessionInfo without name; e9: CustomEntry with null data -> empty.
  const auto* info = std::get_if<SessionInfoRecord>(&parsed->records[7].record);
  REQUIRE(info != nullptr);
  CHECK(!info->name.has_value());
  const auto* cust = std::get_if<CustomEntryRecord>(&parsed->records[8].record);
  REQUIRE(cust != nullptr);
  CHECK(cust->custom_type == "state-reset");
  CHECK(cust->data_json.empty());
}

TEST_CASE(
    "JournalCodec: lossless unknown pi entries/roles and strict v3 header "
    "validation (zero legacy debt)") {
  // Unknown top-level entry type, unknown message role, and legacy hookMessage
  // role (zero v2->v3 legacy fallback) all survive losslessly as
  // UnknownEntryRecord across parse + re-serialize + re-parse.
  const std::string jsonl =
      R"({"type":"session","version":3,"id":"sess-unk","timestamp":"2026-02-03T00:00:00.000Z","cwd":"/tmp/unk"})"
      "\n"
      R"({"type":"future_pi_checkpoint","id":"u1","parentId":null,"timestamp":"2026-02-03T00:00:01.000Z","opaque":{"arr":[1,true,null,"z"],"nested":{"k":42}}})"
      "\n"
      R"({"type":"message","id":"u2","parentId":"u1","timestamp":"2026-02-03T00:00:02.000Z","message":{"role":"future_agent_role","customPayload":[10,20]}})"
      "\n"
      R"({"type":"message","id":"u3","parentId":"u2","timestamp":"2026-02-03T00:00:03.000Z","message":{"role":"hookMessage","customType":"legacy","content":"old"}})"
      "\n";

  auto parsed = pike::session::detail::ParseSessionFileContent(
      "/tmp/unk/session.jsonl", jsonl);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->records.size() == 3);

  const auto* u1 = std::get_if<UnknownEntryRecord>(&parsed->records[0].record);
  const auto* u2 = std::get_if<UnknownEntryRecord>(&parsed->records[1].record);
  const auto* u3 = std::get_if<UnknownEntryRecord>(&parsed->records[2].record);
  REQUIRE(u1 != nullptr);
  REQUIRE(u2 != nullptr);
  REQUIRE(u3 != nullptr);
  CHECK(u1->entry_type == "future_pi_checkpoint");
  CHECK(u2->entry_type == "message:future_agent_role");
  CHECK(u3->entry_type == "message:hookMessage");

  // Re-serialize u1 with a new id/parentId/timestamp and verify opaque payload
  // stays intact while tree-linking fields update cleanly.
  const std::string reencoded = pike::session::detail::SerializeEntryLine(
      "new-u1", "parent-x", "2026-02-03T01:00:00.000Z", *u1);
  CHECK(reencoded.find('\n') == std::string::npos);
  glz::generic doc{};
  REQUIRE(!glz::read_json(doc, reencoded));
  CHECK(doc["type"].get_string() == "future_pi_checkpoint");
  CHECK(doc["id"].get_string() == "new-u1");
  CHECK(doc["parentId"].get_string() == "parent-x");
  CHECK(doc["timestamp"].get_string() == "2026-02-03T01:00:00.000Z");
  CHECK(doc["opaque"]["nested"]["k"].get_number() == 42);
  CHECK(doc["opaque"]["arr"].get_array().size() == 4);

  // Cancelled bashExecution omits `exitCode` instead of serializing `-1`.
  {
    UserBashRecord cancelled_bash;
    cancelled_bash.command = "sleep 30";
    cancelled_bash.output = "interrupted";
    cancelled_bash.exit_code = -1;
    cancelled_bash.cancelled = true;
    cancelled_bash.timestamp_ms = 1700000000000;
    const std::string encoded = pike::session::detail::SerializeEntryLine(
        "bash-c1", "u1", "2026-02-03T01:05:00.000Z", cancelled_bash);
    glz::generic bash_doc{};
    REQUIRE(!glz::read_json(bash_doc, encoded));
    const auto& msg = bash_doc["message"].get_object();
    CHECK(msg.find("exitCode") == msg.end());
    CHECK(msg.at("cancelled").get_boolean() == true);
  }

  // Zero legacy debt: pre-v3 session headers (v1, v2, missing version) are
  // rejected by both ParseSessionFileContent and ReadSessionHeaderFast.
  const std::vector<std::string> invalid_headers{
      R"({"type":"session","version":1,"id":"legacy-v1","timestamp":"2026-01-01T00:00:00.000Z","cwd":"/tmp"})",
      R"({"type":"session","version":2,"id":"legacy-v2","timestamp":"2026-01-01T00:00:00.000Z","cwd":"/tmp"})",
      R"({"type":"session","id":"legacy-no-ver","timestamp":"2026-01-01T00:00:00.000Z","cwd":"/tmp"})",
      R"({"type":"not_session","version":3,"id":"wrong-type","timestamp":"2026-01-01T00:00:00.000Z","cwd":"/tmp"})",
      R"({"type":"session","version":3,"id":"","timestamp":"2026-01-01T00:00:00.000Z","cwd":"/tmp"})",
  };
  pike::test::TempSessionDb temp;
  for (std::size_t i = 0; i < invalid_headers.size(); ++i) {
    CAPTURE(i);
    auto res = pike::session::detail::ParseSessionFileContent(
        "/tmp/bad.jsonl", invalid_headers[i] + "\n");
    CHECK(!res.has_value());
    const std::string p = temp.dir() + "/bad_" + std::to_string(i) + ".jsonl";
    WriteFile(p, invalid_headers[i] + "\n");
    CHECK(!pike::session::detail::ReadSessionHeaderFast(p).has_value());
  }
}

TEST_CASE(
    "JournalCodec: AssistantTurnRecord thinkingLevel round-trips cleanly") {
  AssistantTurnRecord with_thinking;
  with_thinking.text = "reasoned reply";
  with_thinking.provider = "anthropic";
  with_thinking.model = "claude-sonnet-4-5";
  with_thinking.thinking_level = "high";
  with_thinking.stop_reason = "stop";
  with_thinking.timestamp_ms = 1700000000123;

  const std::string line_with = pike::session::detail::SerializeEntryLine(
      "asst-1", "u-1", "2026-02-03T01:10:00.000Z", with_thinking);
  glz::generic doc_with{};
  REQUIRE(!glz::read_json(doc_with, line_with));
  CHECK(doc_with["message"]["thinkingLevel"].get_string() == "high");

  AssistantTurnRecord legacy_turn;
  legacy_turn.text = "legacy reply";
  legacy_turn.provider = "openai";
  legacy_turn.model = "gpt-4o-mini";
  legacy_turn.stop_reason = "stop";
  legacy_turn.timestamp_ms = 1700000000456;

  const std::string line_without = pike::session::detail::SerializeEntryLine(
      "asst-2", "asst-1", "2026-02-03T01:11:00.000Z", legacy_turn);
  glz::generic doc_without{};
  REQUIRE(!glz::read_json(doc_without, line_without));
  CHECK(!doc_without["message"].get_object().contains("thinkingLevel"));

  const std::string jsonl =
      R"({"type":"session","version":3,"id":"sess-thk","timestamp":"2026-02-03T01:00:00.000Z","cwd":"/tmp/thk"})"
      "\n" +
      line_with + "\n" + line_without + "\n";
  auto parsed = pike::session::detail::ParseSessionFileContent(
      "/tmp/thk/session.jsonl", jsonl);
  REQUIRE(parsed.has_value());
  REQUIRE(parsed->records.size() == 2);

  const auto* r0 = std::get_if<AssistantTurnRecord>(&parsed->records[0].record);
  const auto* r1 = std::get_if<AssistantTurnRecord>(&parsed->records[1].record);
  REQUIRE(r0 != nullptr);
  REQUIRE(r1 != nullptr);
  CHECK(r0->thinking_level == "high");
  CHECK(r1->thinking_level.empty());
}

TEST_CASE(
    "PromptRun: records configured thinking_level on committed assistant "
    "turns") {
  pike::test::TempSessionDb temp;
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = temp.dir()}};

  SUBCASE("completed turn records high thinking level") {
    pike::ai::MockTurn turn;
    turn.events.push_back(pike::ai::TextDelta{.text = "done"});
    turn.events.push_back(
        pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop});
    pike::ai::MockScript script;
    script.turns = {std::move(turn)};
    pike::ai::MockAdapter adapter{std::move(script)};

    pike::session::SessionCoordinator::Config cfg;
    cfg.model = "claude-sonnet-4-5";
    cfg.provider = "anthropic";
    cfg.thinking = pike::ai::ThinkingLevel::kHigh;

    ConversationHistory history{"s-think-ok"};
    pike::session::SessionCoordinator coordinator{loop, adapter, pipeline,
                                                  history, std::move(cfg)};
    const auto st = pike::test::SubmitPromptAndWait(
        loop, coordinator, pike::session::SubmitPrompt{"think carefully"});
    REQUIRE(st.has_value());

    const auto snap = coordinator.Snapshot();
    const AssistantTurnRecord* committed = nullptr;
    for (const auto& rec : snap.records) {
      if (const auto* asst = std::get_if<AssistantTurnRecord>(&rec.record)) {
        committed = asst;
      }
    }
    REQUIRE(committed != nullptr);
    CHECK(committed->thinking_level == "high");
  }

  SUBCASE("failed turn with partial output records medium thinking level") {
    pike::ai::MockTurn turn;
    turn.events.push_back(pike::ai::TextDelta{.text = "partial"});
    turn.terminal_error =
        pike::MakeError(pike::ErrorCode::kUpstreamServerError, "upstream down");
    pike::ai::MockScript script;
    script.turns = {std::move(turn)};
    pike::ai::MockAdapter adapter{std::move(script)};

    pike::session::SessionCoordinator::Config cfg;
    cfg.model = "claude-sonnet-4-5";
    cfg.provider = "anthropic";
    cfg.thinking = pike::ai::ThinkingLevel::kMedium;

    ConversationHistory history{"s-think-err"};
    pike::session::SessionCoordinator coordinator{loop, adapter, pipeline,
                                                  history, std::move(cfg)};
    const auto st = pike::test::SubmitPromptAndWait(
        loop, coordinator, pike::session::SubmitPrompt{"fail partway"});
    CHECK(!st.has_value());

    const auto snap = coordinator.Snapshot();
    const AssistantTurnRecord* committed = nullptr;
    for (const auto& rec : snap.records) {
      if (const auto* asst = std::get_if<AssistantTurnRecord>(&rec.record)) {
        committed = asst;
      }
    }
    REQUIRE(committed != nullptr);
    CHECK(committed->stop_reason == "error");
    CHECK(committed->thinking_level == "medium");
  }
}
