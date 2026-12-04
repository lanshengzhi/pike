#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include <pike/ai/ModelRuntime.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/session/SessionDirectory.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/Json.hpp>
#include <pike/tools/CodemodeDetailsWire.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using pike::ai::MockScript;
using pike::ai::ModelRuntime;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SubmitPrompt;
using pike::test::CodemodeCall;
using pike::test::FindToolRecord;
using pike::test::OpenDurableSession;
using pike::test::SubmitPromptAndWait;
using pike::test::TempDir;
using pike::test::TextTurn;
using pike::test::ToolTurn;

}  // namespace

TEST_CASE(
    "Persisted sessions survive reopen, support search and resolution, and "
    "stay lazily created until first commit") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::test::TempSessionDir session_dir;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  // Opening a fresh session does not write to disk until a turn commits.
  {
    auto idle_adapter = ModelRuntime::CreateMock(MockScript{});
    auto coord =
        OpenDurableSession(loop, idle_adapter, pipeline,
                           SessionOpenSpec::New("empty", session_dir.path()),
                           {.model = "mock-model"});
    const auto listed = pike::session::ListPersistedSessions(session_dir.path(),
                                                             workspace.Path());
    REQUIRE(listed.has_value());
    CHECK(listed->empty());
  }

  // Committing turns persists history; reopening replays it to the model.
  std::string locator;
  std::string session_id;
  {
    auto adapter = ModelRuntime::CreateMock(
        MockScript{.turns = {TextTurn("alpha reply")}});
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::New("alpha session", session_dir.path()),
        {.model = "mock-model"});
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"alpha question"})
                .has_value());
    session_id = coord->Snapshot().session_id;
    locator = coord->Snapshot().session_locator;
    CHECK(!locator.empty());
    CHECK(std::filesystem::is_regular_file(locator));
  }

  // Listing, searching, and resolving find the committed session.
  const auto listed = pike::session::ListPersistedSessions(session_dir.path(),
                                                           workspace.Path());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].session_id == session_id);
  CHECK((*listed)[0].title == "alpha session");

  const auto hits = pike::session::SearchPersistedSessions(
      "alpha question", /*all_workspaces=*/false, /*limit=*/10,
      workspace.Path(), session_dir.path());
  REQUIRE(hits.has_value());
  REQUIRE(!hits->empty());
  CHECK((*hits)[0].session_id == session_id);

  const auto resolved = pike::session::ResolveSessionPath(
      session_id.substr(0, 8), workspace.Path(), session_dir.path());
  REQUIRE(resolved.has_value());
  CHECK(resolved->session_id == session_id);
  CHECK(resolved->path == locator);

  // Reopening replays the persisted history in the next InferenceRequest.
  {
    auto adapter =
        ModelRuntime::CreateMock(MockScript{.turns = {TextTurn("beta reply")}});
    auto coord =
        OpenDurableSession(loop, adapter, pipeline,
                           SessionOpenSpec::Open(locator, session_dir.path()),
                           {.model = "mock-model"});
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"beta question"})
                .has_value());
    REQUIRE(adapter.Inference().RecordedRequests().size() == 1);
    CHECK(adapter.Inference().RecordedRequests()[0].messages.size() == 3);
    CHECK(adapter.Inference().RecordedRequests()[0].messages[0].content ==
          "alpha question");
    CHECK(adapter.Inference().RecordedRequests()[0].messages[1].content ==
          "alpha reply");
    CHECK(adapter.Inference().RecordedRequests()[0].messages[2].content ==
          "beta question");
  }
}

TEST_CASE(
    "Reopening a session with a truncated trailing JSONL line recovers cleanly "
    "without losing prior turns") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::test::TempSessionDir session_dir;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  std::string locator;
  {
    auto adapter = ModelRuntime::CreateMock(
        MockScript{.turns = {TextTurn("saved answer")}});
    auto coord =
        OpenDurableSession(loop, adapter, pipeline,
                           SessionOpenSpec::New("crash", session_dir.path()),
                           {.model = "mock-model"});
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"saved prompt"})
                .has_value());
    locator = coord->Snapshot().session_locator;
  }

  // Simulate a mid-write crash leaving an incomplete JSON line at EOF.
  {
    std::ofstream out(locator, std::ios::app);
    out << R"({"type":"message","id":"partial-crash","message":{"role":"user")";
  }

  auto adapter = ModelRuntime::CreateMock(
      MockScript{.turns = {TextTurn("after recovery")}});
  auto coord =
      OpenDurableSession(loop, adapter, pipeline,
                         SessionOpenSpec::Open(locator, session_dir.path()),
                         {.model = "mock-model"});
  REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"next prompt"})
              .has_value());
  REQUIRE(adapter.Inference().RecordedRequests().size() == 1);
  CHECK(adapter.Inference().RecordedRequests()[0].messages.size() == 3);
  CHECK(adapter.Inference().RecordedRequests()[0].messages[0].content ==
        "saved prompt");
  CHECK(adapter.Inference().RecordedRequests()[0].messages[1].content ==
        "saved answer");
  CHECK(adapter.Inference().RecordedRequests()[0].messages[2].content ==
        "next prompt");
}

TEST_CASE("SessionDirectory validates session IDs and isolates workspaces") {
  constexpr std::pair<std::string_view, bool> kSessionIdCases[] = {
      {"abc-123_def.0", true},
      {"", false},
      {"../escape", false},
      {"-leading-dash", false},
  };
  for (const auto& [id, valid] : kSessionIdCases) {
    CAPTURE(id);
    CHECK(pike::session::IsValidSessionId(id) == valid);
  }

  pike::EventLoop loop;
  TempDir ws_a;
  TempDir ws_b;
  pike::test::TempSessionDir root_dir;
  pike::tools::ToolPipeline pipe_a{loop, {.workspace_root = ws_a.Path()}};
  pike::tools::ToolPipeline pipe_b{loop, {.workspace_root = ws_b.Path()}};

  auto a1 = ModelRuntime::CreateMock(MockScript{.turns = {TextTurn("ok a")}});
  auto ca = OpenDurableSession(loop, a1, pipe_a,
                               SessionOpenSpec::New("ws-a", root_dir.path()),
                               {.model = "mock-model"});
  REQUIRE(SubmitPromptAndWait(loop, *ca, SubmitPrompt{"in a"}).has_value());

  auto a2 = ModelRuntime::CreateMock(MockScript{.turns = {TextTurn("ok b")}});
  auto cb = OpenDurableSession(loop, a2, pipe_b,
                               SessionOpenSpec::New("ws-b", root_dir.path()),
                               {.model = "mock-model"});
  REQUIRE(SubmitPromptAndWait(loop, *cb, SubmitPrompt{"in b"}).has_value());

  const auto only_a =
      pike::session::ListPersistedSessions(root_dir.path(), ws_a.Path());
  REQUIRE(only_a.has_value());
  REQUIRE(only_a->size() == 1);
  CHECK((*only_a)[0].title == "ws-a");

  const auto all = pike::session::ListAllPersistedSessions(root_dir.path());
  REQUIRE(all.has_value());
  CHECK(all->size() == 2);
}

TEST_CASE(
    "ListPersistedSessions does not create a directory that never "
    "existed") {
  pike::test::TempSessionDir temp;
  REQUIRE(!temp.path().empty());
  const std::string path = temp.path();

  std::error_code ec;
  const auto listed = pike::session::ListPersistedSessions(path);
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
  CHECK(!std::filesystem::exists(path, ec));
}

TEST_CASE(
    "ListPersistedSessions lists JSONL sessions inside a "
    "read-only directory") {
  if (::geteuid() == 0) {
    return;
  }
  pike::test::TempSessionDir temp;
  REQUIRE_FALSE(temp.path().empty());
  TempDir workspace;
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  auto adapter =
      ModelRuntime::CreateMock(MockScript{.turns = {TextTurn("reply")}});
  auto coordinator = OpenDurableSession(loop, adapter, pipeline,
                                        SessionOpenSpec::New("", temp.path()),
                                        {.model = "mock-model"});
  REQUIRE(SubmitPromptAndWait(loop, *coordinator, SubmitPrompt{"first prompt"})
              .has_value());
  coordinator.reset();

  REQUIRE(::chmod(temp.path().c_str(), 0555) == 0);
  const auto listed =
      pike::session::ListPersistedSessions(temp.path(), workspace.Path());
  REQUIRE(::chmod(temp.path().c_str(), 0755) == 0);

  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].title == "first prompt");
}

TEST_CASE(
    "Persisted sessions preserve body-free Script Execution details across "
    "save and reopen") {
  using pike::ai::FinishReason;
  using pike::ai::MockTurn;
  using pike::ai::StreamFinished;
  using pike::ai::TextDelta;
  using pike::ai::ToolCall;
  using pike::session::ToolExecutionRecord;
  using pike::tools::codemode::CodemodeDetailsWire;

  pike::EventLoop loop;
  TempDir workspace;
  pike::test::TempSessionDir session_dir;
  const std::string artifacts_dir = workspace.Path() + "/artifacts";
  pike::test::WriteFile(workspace.Path() + "/fixture.txt",
                        "SENSITIVE_DISK_BODY_DATA");
  pike::tools::ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(), .artifacts_dir = artifacts_dir}};

  const std::string cm_code =
      "const f = await tools.read({ path: 'fixture.txt' });\n"
      "const lines = [];\n"
      "for (let i = 1; i <= 2500; ++i) {\n"
      "  lines.push('PERSIST-LINE-' + String(i).padStart(4, '0'));\n"
      "}\n"
      "return f.trim() + '\\n' + lines.join('\\n');\n";

  std::string locator;
  CodemodeDetailsWire original_details{};
  {
    MockScript script{
        .turns = {ToolTurn({CodemodeCall("cm_persist_1", cm_code)}),
                  TextTurn("persisted-codemode-reply")}};
    auto adapter = ModelRuntime::CreateMock(std::move(script));
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::New("codemode persistence", session_dir.path()),
        {.model = "mock-model"});
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"run codemode"})
                .has_value());
    locator = coord->Snapshot().session_locator;
    REQUIRE_FALSE(locator.empty());

    const ToolExecutionRecord* cm_rec =
        FindToolRecord(coord->Snapshot(), "cm_persist_1");
    REQUIRE(cm_rec != nullptr);
    CHECK(cm_rec->details_json.find("SENSITIVE_DISK_BODY_DATA") ==
          std::string::npos);
    CHECK(cm_rec->details_json.find("PERSIST-LINE-0001") == std::string::npos);
    original_details =
        pike::test::ParseCodemodeDetailsJson(cm_rec->details_json);
    CHECK(original_details.script_stop == "completed");
    CHECK(original_details.truncated);
    CHECK(original_details.total_lines >= 2500U);
    CHECK(original_details.budget_used.lines > 0U);
    CHECK(original_details.budget_used.chars > 0U);
    CHECK(original_details.budget_used.est_tokens > 0U);
    REQUIRE(original_details.spill_path.has_value());
    CHECK_FALSE(original_details.spill_path->empty());
    CHECK(original_details.nested_calls_total == 1U);
    CHECK(original_details.nested_calls_ok == 1U);
    REQUIRE(original_details.calls.size() == 1U);
    CHECK(original_details.calls[0].name == "read");
    CHECK(original_details.calls[0].status == "ok");
  }

  // Reopen the JSONL session from disk and verify exact CodemodeDetailsWire
  // restoration.
  {
    auto adapter = ModelRuntime::CreateMock(MockScript{});
    auto reopened =
        OpenDurableSession(loop, adapter, pipeline,
                           SessionOpenSpec::Open(locator, session_dir.path()),
                           {.model = "mock-model"});
    const ToolExecutionRecord* cm_rec =
        FindToolRecord(reopened->Snapshot(), "cm_persist_1");
    REQUIRE(cm_rec != nullptr);
    CHECK(cm_rec->details_json.find("SENSITIVE_DISK_BODY_DATA") ==
          std::string::npos);
    CHECK(cm_rec->details_json.find("PERSIST-LINE-0001") == std::string::npos);
    const CodemodeDetailsWire restored_details =
        pike::test::ParseCodemodeDetailsJson(cm_rec->details_json);
    CHECK(restored_details == original_details);
  }
}

TEST_CASE(
    "Persisted sessions preserve ASCII control characters verbatim across save "
    "and reopen") {
  using pike::ai::FinishReason;
  using pike::ai::MockTurn;
  using pike::ai::StreamFinished;
  using pike::ai::TextDelta;
  using pike::session::AssistantTurnRecord;
  using pike::session::UserPromptRecord;

  pike::EventLoop loop;
  TempDir workspace;
  pike::test::TempSessionDir session_dir;

  using namespace std::string_literals;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  const std::string prompt_with_controls =
      "Inspect \x1b[31mred\x1b[0m\x07\x01\0tail"s;
  const std::string reply_with_controls = "Reply \x1b]52;c;abc\x07\x02\0done"s;
  std::string locator;

  {
    auto adapter = ModelRuntime::CreateMock(
        MockScript{.turns = {TextTurn(reply_with_controls)}});
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::New("control escape persistence", session_dir.path()),
        {.model = "mock-model"});
    locator = coord->Snapshot().session_locator;
    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{prompt_with_controls})
            .has_value());
  }

  {
    auto adapter = ModelRuntime::CreateMock(MockScript{});
    auto reopened =
        OpenDurableSession(loop, adapter, pipeline,
                           SessionOpenSpec::Open(locator, session_dir.path()),
                           {.model = "mock-model"});
    std::string restored_prompt;
    std::string restored_reply;
    for (const auto& entry : reopened->Snapshot().records) {
      if (const auto* u = std::get_if<UserPromptRecord>(&entry.record)) {
        restored_prompt = u->text;
      } else if (const auto* a =
                     std::get_if<AssistantTurnRecord>(&entry.record)) {
        restored_reply = a->text;
      }
    }
    CHECK(restored_prompt == prompt_with_controls);
    CHECK(restored_reply == reply_with_controls);
  }
}

TEST_CASE(
    "JSONL codec roundtrips all ConversationRecord variants, v1 IDs, "
    "unknown-entry parent remapping, and fork/clone/import/export edge cases") {
  using namespace pike::session;

  pike::EventLoop loop;
  TempDir workspace;
  pike::test::TempSessionDir session_dir;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  SUBCASE("all 13 ConversationRecord variants roundtrip with exact wire keys") {
    const std::string jsonl_path = session_dir.path() + "/all-records.jsonl";
    std::filesystem::create_directories(session_dir.path());

    const pike::ai::TokenUsage rich_usage{
        .input = 100,
        .output = 40,
        .cache_read = 20,
        .cache_write = 10,
        .cache_write_1h = 5,
        .reasoning = 12,
        .total_tokens = 170,
        .cost =
            pike::ai::TokenCost{
                .input = 0.001,
                .output = 0.002,
                .cache_read = 0.0001,
                .cache_write = 0.0002,
                .total = 0.0033,
                .total_from_provider = true,
            },
    };
    const pike::ai::ToolSchema tool_schema{
        .name = "read",
        .description = "Read file",
        .parameters_json = R"({"type":"object"})",
    };

    const SessionGenesisRecord genesis{
        .frozen_system_prompt = "sys prompt",
        .frozen_tools = {tool_schema},
        .timestamp_ms = 1700000001000,
    };
    const RuntimeContextDeltaRecord delta{
        .kind = "tool_activation",
        .content = "activated mcp tool",
        .added_tools = {tool_schema},
        .timestamp_ms = 1700000002000,
        .removed_tools = {"legacy_tool"},
        .details_json = R"({"source":"mcp"})",
    };
    const UserPromptRecord user_prompt{
        .text = "look at this",
        .content_blocks = {pike::ai::TextBlock{.text = "look at this",
                                               .signature = "tsig"},
                           pike::ai::ImageBlock{.data = "AAAA",
                                                .mime_type = "image/png"}},
        .timestamp_ms = 1700000003000,
    };
    const AssistantTurnRecord assistant{
        .text = "calling tool",
        .text_signature = "asig",
        .reasoning = "thinking hard",
        .reasoning_signature = "rsig",
        .tool_calls = {ToolCallRecord{
            .id = "tc1",
            .name = "read",
            .arguments = R"({"path":"a.txt"})",
            .thought_signature = "thsig",
            .tool_namespace = "fs",
        }},
        .provider = "anthropic",
        .model = "claude-sonnet-4",
        .thinking_level = "high",
        .usage = rich_usage,
        .stop_reason = "tool_calls",
        .error_message = "partial note",
        .timestamp_ms = 1700000004000,
        .blocks = {pike::ai::ThinkingBlock{.thinking = "thinking hard",
                                           .signature = "rsig"},
                   pike::ai::TextBlock{.text = "calling tool",
                                       .signature = "asig"},
                   pike::ai::ToolUseBlock{.id = "tc1",
                                          .name = "read",
                                          .input_json = R"({"path":"a.txt"})"}},
    };
    const ToolExecutionRecord tool_exec{
        .tool_call_id = "tc1",
        .tool_name = "read",
        .arguments_json = R"({"path":"a.txt"})",
        .success = false,
        .content = "file output",
        .content_blocks = {pike::ai::TextBlock{.text = "file output"},
                           pike::ai::ImageBlock{.data = "BBBB",
                                                .mime_type = "image/jpeg"}},
        .error_code = "kIoError",
        .error_message = "read failed",
        .details_json = R"({"lines":10})",
        .spilled_output_path = "/tmp/spill.log",
        .raw_byte_size = 4096,
        .timestamp_ms = 1700000005000,
    };
    const UserBashRecord bash_rec{
        .command = "echo hi",
        .output = "hi\n",
        .exit_code = 2,
        .success = false,
        .cancelled = false,
        .truncated = true,
        .full_output_path = "/tmp/bash.log",
        .exclude_from_context = true,
        .timestamp_ms = 1700000006000,
    };
    const ModelChangeRecord model_change{
        .provider = "openai",
        .model_id = "gpt-5",
    };
    const ThinkingLevelChangeRecord thinking_change{
        .thinking_level = "medium",
    };
    const UsageRecord usage_rec{
        .kind = "compaction",
        .provider = "openai",
        .model = "gpt-5",
        .usage = rich_usage,
        .note = "auto",
    };
    const BranchSummaryRecord branch_summary{
        .summary = "branch notes",
        .source_branch_id = "branch-a",
        .source_record_id = "r6",
        .details_json = R"({"kept":3})",
        .usage = rich_usage,
    };
    const CompactionBoundaryRecord compaction{
        .summary = "compacted summary",
        .compacted_record_count = 4,
        .first_kept_record_id = "r5",
        .kept_record_count = 2,
        .tokens_before = 12345,
        .usage = rich_usage,
        .details_json = R"({"mode":"auto"})",
        .system_checkpoint = genesis,
    };
    const LabelRecord label_rec{
        .target_id = "r3",
        .label = "checkpoint",
    };
    const SessionInfoRecord info_rec{
        .name = "full-roundtrip",
    };

    const std::vector<std::pair<std::string, ConversationRecord>> entries = {
        {"r1", genesis},         {"r2", delta},           {"r3", user_prompt},
        {"r4", assistant},       {"r5", tool_exec},       {"r6", bash_rec},
        {"r7", model_change},    {"r8", thinking_change}, {"r9", usage_rec},
        {"r10", branch_summary}, {"r11", compaction},     {"r12", label_rec},
        {"r13", info_rec},
    };

    std::string body =
        EncodeSessionHeaderJson("sess-all", "2026-01-01T00:00:00.000Z",
                                workspace.Path(), "parent.jsonl");
    body.push_back('\n');
    std::string prev;
    for (const auto& [id, rec] : entries) {
      const std::string line =
          EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec);
      // Verify canonical wire keys on the assistant line.
      if (id == "r4") {
        CHECK(line.find(R"("stopReason":"toolUse")") != std::string::npos);
        CHECK(line.find(R"("api":"anthropic-messages")") != std::string::npos);
        CHECK(line.find(R"("totalFromProvider":true)") != std::string::npos);
      }
      body += line;
      body.push_back('\n');
      prev = id;
    }
    pike::test::WriteFile(jsonl_path, body);

    auto adapter = ModelRuntime::CreateMock(MockScript{});
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::Open(jsonl_path, session_dir.path()),
        {.model = "mock-model"});
    const auto& snap = coord->Snapshot();
    CHECK(snap.session_id == "sess-all");
    CHECK(snap.parent_session == "parent.jsonl");
    CHECK(snap.session_name == "full-roundtrip");
    REQUIRE(snap.records.size() == entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
      CAPTURE(i);
      CAPTURE(entries[i].first);
      CHECK(snap.records[i].id == entries[i].first);
      CHECK(snap.records[i].record == entries[i].second);
    }
    REQUIRE(snap.labels.size() == 1);
    CHECK(snap.labels[0].target_id == "r3");
    CHECK(snap.labels[0].label == "checkpoint");

    // Verify EncodeSessionMessageJson returns nullopt for bookkeeping records
    // and valid JSON for message-bearing records.
    CHECK(EncodeSessionMessageJson(genesis, 100).has_value());
    CHECK(EncodeSessionMessageJson(user_prompt, 100).has_value());
    CHECK_FALSE(EncodeSessionMessageJson(model_change, 100).has_value());
    CHECK_FALSE(EncodeSessionMessageJson(compaction, 100).has_value());

    // Verify reusable Writer-based session JSON helpers exposed for CLI/RPC.
    {
      pike::json::Writer usage_omit_cost;
      WriteTokenUsageJson(usage_omit_cost, pike::ai::TokenUsage{.input = 7},
                          /*always_include_cost=*/false);
      CHECK(usage_omit_cost.Finish().find("\"cost\"") == std::string::npos);

      pike::json::Writer usage_with_cost;
      WriteTokenUsageJson(usage_with_cost, pike::ai::TokenUsage{.input = 7},
                          /*always_include_cost=*/true);
      CHECK(usage_with_cost.Finish().find("\"cost\":{") != std::string::npos);

      pike::json::Writer blocks_no_sig;
      WriteContentBlocksJson(blocks_no_sig, user_prompt.content_blocks,
                             /*include_text_signature=*/false);
      CHECK(blocks_no_sig.Finish().find("textSignature") == std::string::npos);

      pike::json::Writer tc_writer;
      WriteToolCallBlockJson(tc_writer, "tc1", "read", R"({"path":"a.txt"})",
                             "thsig", "fs");
      const std::string tc_json = tc_writer.Finish();
      CHECK(tc_json.find(R"("type":"toolCall")") != std::string::npos);
      CHECK(tc_json.find(R"("thoughtSignature":"thsig")") != std::string::npos);

      pike::json::Writer entry_writer;
      WriteSessionEntryJson(entry_writer, "r3", "r2",
                            "2026-01-01T00:00:01.000Z", user_prompt);
      CHECK(entry_writer.Finish() ==
            EncodeSessionEntryJson("r3", "r2", "2026-01-01T00:00:01.000Z",
                                   user_prompt));

      pike::json::Writer msg_writer;
      CHECK(WriteSessionMessageJson(msg_writer, user_prompt, 100));
      CHECK(msg_writer.Finish() == *EncodeSessionMessageJson(user_prompt, 100));

      pike::json::Writer noop_writer;
      CHECK_FALSE(WriteSessionMessageJson(noop_writer, model_change, 100));
    }
  }

  SUBCASE(
      "v1 header generates deterministic IDs and unknown entries remap "
      "children") {
    const std::string jsonl_path = session_dir.path() + "/v1-remap.jsonl";
    std::filesystem::create_directories(session_dir.path());
    pike::test::WriteFile(
        jsonl_path,
        R"({"type":"session","version":1,"id":"legacy-v1","timestamp":"2026-01-01T00:00:00.000Z","cwd":")" +
            workspace.Path() +
            "\"}\n"
            R"({"type":"message","timestamp":"2026-01-01T00:00:01.000Z","message":{"role":"user","content":"first"}})"
            "\n"
            "not valid json at all\n"
            R"({"type":"unknown_future_type","id":"skip-1","parentId":"","timestamp":"2026-01-01T00:00:02.000Z"})"
            "\n"
            R"({"type":"message","id":"child-1","parentId":"skip-1","timestamp":"2026-01-01T00:00:03.000Z","message":{"role":"user","content":"second"}})"
            "\n");

    auto adapter = ModelRuntime::CreateMock(MockScript{});
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::Open(jsonl_path, session_dir.path()),
        {.model = "mock-model"});
    const auto& recs = coord->Snapshot().records;
    REQUIRE(recs.size() == 2);
    CHECK_FALSE(recs[0].id.empty());
    CHECK(recs[0].parent_id.empty());
    CHECK(recs[1].id == "child-1");
    CHECK(recs[1].parent_id.empty());
  }

  SUBCASE(
      "export rejects active session overwrite, import resolves ID collision, "
      "and clone preserves non-last active cursor") {
    auto adapter = ModelRuntime::CreateMock(MockScript{
        .turns = {TextTurn("reply 1"), TextTurn("reply 2")},
    });
    auto coord =
        OpenDurableSession(loop, adapter, pipeline,
                           SessionOpenSpec::New("edge-ops", session_dir.path()),
                           {.model = "mock-model"});
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"q1"}).has_value());
    const std::string first_leaf = coord->Snapshot().active_cursor;
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"q2"}).has_value());
    const std::string orig_id = coord->Snapshot().session_id;
    const std::string orig_path = coord->Snapshot().session_locator;

    // Export refusing to overwrite the active session file.
    const auto bad_export =
        coord->Submit(SessionCommand{ExportSession{.output_path = orig_path}});
    CHECK_FALSE(bad_export.has_value());

    // Valid export + re-import into the same session dir assigns a fresh ID.
    const std::string exported = workspace.Path() + "/exported.jsonl";
    REQUIRE(
        coord->Submit(SessionCommand{ExportSession{.output_path = exported}})
            .has_value());
    const auto imported_path = pike::session::ImportSessionFromJsonl(
        exported, workspace.Path(), session_dir.path());
    REQUIRE(imported_path.has_value());
    CHECK(*imported_path != orig_path);

    // Switch back to first_leaf and clone -> cloned session preserves
    // first_leaf as active cursor on reopen.
    REQUIRE(coord->Submit(SessionCommand{SwitchBranch{.record_id = first_leaf}})
                .has_value());
    REQUIRE(coord->Submit(SessionCommand{CloneSession{}}).has_value());
    CHECK(coord->Snapshot().session_id != orig_id);
    CHECK(coord->Snapshot().active_cursor == first_leaf);
    const std::string cloned_path = coord->Snapshot().session_locator;

    auto adapter2 = ModelRuntime::CreateMock(MockScript{});
    auto reopened_clone = OpenDurableSession(
        loop, adapter2, pipeline,
        SessionOpenSpec::Open(cloned_path, session_dir.path()),
        {.model = "mock-model"});
    CHECK(reopened_clone->Snapshot().active_cursor == first_leaf);
  }
}
