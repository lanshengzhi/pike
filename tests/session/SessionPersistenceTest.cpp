#include "TestDsl.hpp"

#include <pike/support/FileLock.hpp>
#include <pike/tools/CodemodeDetailsWire.hpp>

#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;

}  // namespace

TEST_CASE("SessionPersistence: create, replay, search, recovery, isolation") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};

  SUBCASE("lazy create, commit, list/search/resolve, and reopen replay") {
    {
      auto idle = ModelRuntime::CreateMock({});
      auto c = OpenDurableSession(loop, idle, pipe,
                                  SessionOpenSpec::New("empty", sdir.path()),
                                  {.model = "mock-model"});
      CHECK(ListPersistedSessions(sdir.path(), ws.Path())->empty());
    }
    std::string loc, sid;
    {
      auto rt = ModelRuntime::CreateMock({.turns = {TextTurn("alpha reply")}});
      auto c = OpenDurableSession(
          loop, rt, pipe, SessionOpenSpec::New("alpha session", sdir.path()),
          {.model = "mock-model"});
      REQUIRE(PromptSync(loop, *c, "alpha question").has_value());
      sid = c->Snapshot().session_id;
      loc = c->Snapshot().session_locator;
      CHECK_FALSE(loc.empty());
      CHECK(std::filesystem::is_regular_file(loc));
    }
    const auto listed = ListPersistedSessions(sdir.path(), ws.Path());
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1);
    CHECK((*listed)[0].session_id == sid);
    CHECK((*listed)[0].title == "alpha session");

    const auto hits = SearchPersistedSessions("alpha question", false, 10,
                                              ws.Path(), sdir.path());
    REQUIRE(hits.has_value());
    REQUIRE_FALSE(hits->empty());
    CHECK((*hits)[0].session_id == sid);

    const auto res =
        ResolveSessionPath(sid.substr(0, 8), ws.Path(), sdir.path());
    REQUIRE(res.has_value());
    CHECK(res->session_id == sid);
    CHECK(res->path == loc);

    auto rt2 = ModelRuntime::CreateMock({.turns = {TextTurn("beta reply")}});
    auto c2 = OpenDurableSession(loop, rt2, pipe,
                                 SessionOpenSpec::Open(loc, sdir.path()),
                                 {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *c2, "beta question").has_value());
    REQUIRE(rt2.Inference().RecordedRequests().size() == 1);
    const auto& msgs = rt2.Inference().RecordedRequests()[0].messages;
    REQUIRE(msgs.size() == 3);
    CHECK(msgs[0].content == "alpha question");
    CHECK(msgs[1].content == "alpha reply");
    CHECK(msgs[2].content == "beta question");
  }

  SUBCASE("truncated trailing JSONL line recovers cleanly") {
    std::string loc;
    {
      auto rt = ModelRuntime::CreateMock({.turns = {TextTurn("saved answer")}});
      auto c = OpenDurableSession(loop, rt, pipe,
                                  SessionOpenSpec::New("crash", sdir.path()),
                                  {.model = "mock-model"});
      REQUIRE(PromptSync(loop, *c, "saved prompt").has_value());
      loc = c->Snapshot().session_locator;
    }
    std::ofstream(loc, std::ios::app)
        << R"({"type":"message","id":"partial-crash","message":{"role":"user")";
    auto rt2 =
        ModelRuntime::CreateMock({.turns = {TextTurn("after recovery")}});
    auto c2 = OpenDurableSession(loop, rt2, pipe,
                                 SessionOpenSpec::Open(loc, sdir.path()),
                                 {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *c2, "next prompt").has_value());
    REQUIRE(rt2.Inference().RecordedRequests().size() == 1);
    const auto& msgs = rt2.Inference().RecordedRequests()[0].messages;
    REQUIRE(msgs.size() == 3);
    CHECK(msgs[0].content == "saved prompt");
    CHECK(msgs[1].content == "saved answer");
    CHECK(msgs[2].content == "next prompt");
  }

  SUBCASE("SessionDirectory validates IDs, isolates workspaces, handles RO") {
    for (const auto& [id, ok] :
         std::initializer_list<std::pair<std::string_view, bool>>{
             {"abc-123_def.0", true},
             {"", false},
             {"../escape", false},
             {"-leading-dash", false}}) {
      CAPTURE(id);
      CHECK(IsValidSessionId(id) == ok);
    }
    {
      TempSessionDir absent;
      std::error_code ec;
      const auto l = ListPersistedSessions(absent.path());
      REQUIRE(l.has_value());
      CHECK(l->empty());
      CHECK_FALSE(std::filesystem::exists(absent.path(), ec));
    }
    TempDir wb;
    ToolPipeline pb{loop, {.workspace_root = wb.Path()}};
    auto seed = [&](ToolPipeline& p, std::string nm, std::string pr) {
      auto rt = ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
      auto c = OpenDurableSession(
          loop, rt, p, SessionOpenSpec::New(std::move(nm), sdir.path()),
          {.model = "mock-model"});
      REQUIRE(PromptSync(loop, *c, std::move(pr)).has_value());
    };
    seed(pipe, "ws-a", "in a");
    seed(pb, "ws-b", "in b");
    const auto a = ListPersistedSessions(sdir.path(), ws.Path());
    REQUIRE(a.has_value());
    REQUIRE(a->size() == 1);
    CHECK((*a)[0].title == "ws-a");
    CHECK(ListAllPersistedSessions(sdir.path())->size() == 2);
    if (::geteuid() != 0) {
      REQUIRE(::chmod(sdir.path().c_str(), 0555) == 0);
      const auto ro = ListPersistedSessions(sdir.path(), ws.Path());
      REQUIRE(::chmod(sdir.path().c_str(), 0755) == 0);
      REQUIRE(ro.has_value());
      REQUIRE(ro->size() == 1);
      CHECK((*ro)[0].title == "ws-a");
    }
  }
}

TEST_CASE("SessionPersistence: codemode details and verbatim ASCII controls") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  WriteFile(ws.Path() + "/fixture.txt", "SENSITIVE_DISK_BODY_DATA");
  ToolPipeline pipe{
      loop,
      {.workspace_root = ws.Path(), .artifacts_dir = ws.Path() + "/artifacts"}};

  SUBCASE("body-free Script Execution details round-trip across reopen") {
    const std::string code =
        "const f=await tools.read({path:'fixture.txt'});const l=[];"
        "for(let "
        "i=1;i<=2500;++i)l.push('PERSIST-LINE-'+String(i).padStart(4,'0'));"
        "return f.trim()+'\\n'+l.join('\\n');";
    std::string loc;
    codemode::CodemodeDetailsWire orig{};
    {
      auto rt = ModelRuntime::CreateMock(
          {.turns = {ToolTurn({CodemodeCall("cm_persist_1", code)}),
                     TextTurn("persisted-codemode-reply")}});
      auto c = OpenDurableSession(
          loop, rt, pipe, SessionOpenSpec::New("cm-persist", sdir.path()),
          {.model = "mock-model"});
      REQUIRE(PromptSync(loop, *c, "run codemode").has_value());
      loc = c->Snapshot().session_locator;
      REQUIRE_FALSE(loc.empty());
      const auto* rec = FindToolRecord(c->Snapshot(), "cm_persist_1");
      REQUIRE(rec != nullptr);
      CheckContainsNone(rec->details_json,
                        {"SENSITIVE_DISK_BODY_DATA", "PERSIST-LINE-0001"});
      orig = ParseCodemodeDetailsJson(rec->details_json);
      CHECK(orig.script_stop == "completed");
      CHECK(orig.truncated);
      CHECK(orig.total_lines >= 2500U);
      CHECK(orig.budget_used.lines > 0U);
      CHECK(orig.budget_used.chars > 0U);
      CHECK(orig.budget_used.est_tokens > 0U);
      REQUIRE(orig.spill_path.has_value());
      CHECK_FALSE(orig.spill_path->empty());
      CHECK(orig.nested_calls_total == 1U);
      CHECK(orig.nested_calls_ok == 1U);
      REQUIRE(orig.calls.size() == 1U);
      CHECK(orig.calls[0].name == "read");
      CHECK(orig.calls[0].status == "ok");
    }
    auto rt2 = ModelRuntime::CreateMock({});
    auto re = OpenDurableSession(loop, rt2, pipe,
                                 SessionOpenSpec::Open(loc, sdir.path()),
                                 {.model = "mock-model"});
    const auto* rec = FindToolRecord(re->Snapshot(), "cm_persist_1");
    REQUIRE(rec != nullptr);
    CheckContainsNone(rec->details_json,
                      {"SENSITIVE_DISK_BODY_DATA", "PERSIST-LINE-0001"});
    CHECK(ParseCodemodeDetailsJson(rec->details_json) == orig);
  }

  SUBCASE("ASCII control characters persist verbatim across reopen") {
    using namespace std::string_literals;
    const std::string prompt = "Inspect \x1b[31mred\x1b[0m\x07\x01\0tail"s,
                      reply = "Reply \x1b]52;c;abc\x07\x02\0done"s;
    std::string loc;
    {
      auto rt = ModelRuntime::CreateMock({.turns = {TextTurn(reply)}});
      auto c = OpenDurableSession(loop, rt, pipe,
                                  SessionOpenSpec::New("ctrl", sdir.path()),
                                  {.model = "mock-model"});
      loc = c->Snapshot().session_locator;
      REQUIRE(PromptSync(loop, *c, prompt).has_value());
    }
    auto rt2 = ModelRuntime::CreateMock({});
    auto re = OpenDurableSession(loop, rt2, pipe,
                                 SessionOpenSpec::Open(loc, sdir.path()),
                                 {.model = "mock-model"});
    const auto* u = FindRecord<UserPromptRecord>(
        re->Snapshot(), [](const auto&) { return true; });
    const auto* a = FindRecord<AssistantTurnRecord>(
        re->Snapshot(), [](const auto&) { return true; });
    REQUIRE(u != nullptr);
    REQUIRE(a != nullptr);
    CHECK(std::get<UserPromptRecord>(*u->record).text == prompt);
    CHECK(std::get<AssistantTurnRecord>(*a->record).text == reply);
  }
}

TEST_CASE(
    "JSONL v4 codec: all 16 variants, strict v4, parent remap, export/clone") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};

  SUBCASE("all 16 ConversationRecord variants, turn_id, and snake_case wire") {
    CreateDirectories(sdir.path());
    const std::string jsonl = sdir.path() + "/all-records.jsonl";
    const TokenUsage u{
        100, 40, 20,  10,
        5,   12, 170, TokenCost{0.001, 0.002, 0.0001, 0.0002, 0.0033, true}};
    const ToolSchema ts{"read", "Read file", R"({"type":"object"})"};
    const SessionGenesisRecord gen{"sys prompt", {ts}, 1700000001000};
    const UserPromptRecord up{
        .text = "look at this",
        .content_blocks = {TextBlock{"look at this", "tsig"},
                           ImageBlock{"AAAA", "image/png"}},
        .timestamp_ms = 1700000003000};
    const ModelChangeRecord mc{"openai", "gpt-5"};
    const CustomMessageRecord custom{
        .custom_type = "extension-update",
        .text = "extension context",
        .content_blocks = {TextBlock{"extension context"},
                           ImageBlock{"CCCC", "image/png"}},
        .display = true,
        .details_json = R"({"source":"extension"})",
        .timestamp_ms = 1767225601000};
    const CompactionBoundaryRecord cmp{
        .summary = "compacted summary",
        .compacted_record_count = 4,
        .first_kept_record_id = "r5",
        .kept_record_count = 2,
        .tokens_before = 12345,
        .usage = u,
        .details_json = R"({"mode":"auto"})",
        .provider = "anthropic",
        .model = "claude-sonnet-4",
    };
    const BranchSummaryRecord br_sum{
        .summary = "branch notes",
        .source_branch_id = "branch-a",
        .source_record_id = "r6",
        .details_json = R"({"kept":3})",
        .usage = u,
        .provider = "openai",
        .model = "gpt-5",
    };
    const BranchHeadRecord br_head{.target_id = std::string{"r15"}};
    struct SeedEntry {
      std::string id;
      ConversationRecord rec;
      std::string turn_id;
    };
    const std::vector<SeedEntry> entries{
        {"r1", gen, "turn-1"},
        {"r2",
         RuntimeContextDeltaRecord{.kind = "resources_reload",
                                   .content = "updated mcp summary",
                                   .timestamp_ms = 1700000002000,
                                   .details_json = R"({"source":"mcp"})"},
         "turn-1"},
        {"r3", up, "turn-1"},
        {"r4",
         AssistantTurnRecord{
             .text = "calling tool",
             .text_signature = "asig",
             .reasoning = "thinking hard",
             .reasoning_signature = "rsig",
             .tool_calls = {{"tc1", "read", R"({"path":"a.txt"})", "thsig",
                             "fs"}},
             .provider = "anthropic",
             .model = "claude-sonnet-4",
             .thinking_level = "high",
             .usage = u,
             .stop_reason = "tool_calls",
             .error_message = "partial note",
             .timestamp_ms = 1700000004000,
             .blocks = {ThinkingBlock{"thinking hard", "rsig"},
                        TextBlock{"calling tool", "asig"},
                        ToolUseBlock{"tc1", "read", R"({"path":"a.txt"})"}}},
         "turn-1"},
        {"r5",
         ToolExecutionRecord{
             "tc1",
             "read",
             R"({"path":"a.txt"})",
             false,
             "file output",
             {TextBlock{"file output"}, ImageBlock{"BBBB", "image/jpeg"}},
             "kIoError",
             "read failed",
             R"({"lines":10})",
             "/tmp/spill.log",
             4096,
             1700000005000},
         "turn-1"},
        {"r6",
         UserBashRecord{"echo hi", "hi\n", 2, false, false, true,
                        "/tmp/bash.log", true, 1700000006000},
         ""},
        {"r7", mc, ""},
        {"r8", ThinkingLevelChangeRecord{"medium"}, ""},
        {"r9", UsageRecord{"compaction", "openai", "gpt-5", u, "auto"},
         "turn-1"},
        {"r10", br_sum, ""},
        {"r11", cmp, "turn-1"},
        {"r12", LabelRecord{"r3", "checkpoint"}, ""},
        {"r13", SessionInfoRecord{"full-roundtrip"}, ""},
        {"r14",
         CodemodeStoreRecord{.writes =
                                 {
                                     {"cursor", R"({"page":2})"},
                                     {"explicit_null", "null"},
                                     {"deleted_key", std::nullopt},
                                 }},
         "turn-1"},
        {"r15", custom, ""},
        {"r16", br_head, ""},
    };
    const std::string header = EncodeSessionHeaderJson(
        "sess-all", "2026-01-01T00:00:00.000Z", ws.Path(), "parent.jsonl");
    CheckContainsAll(header, {R"("type":"session")", R"("version":4)",
                              R"("parent_session":"parent.jsonl")"});
    CheckContainsNone(header, {"parentSession"});

    std::string body = header + "\n";
    std::string prev;
    for (const auto& entry : entries) {
      const std::string line = EncodeSessionEntryJson(
          entry.id, prev, "2026-01-01T00:00:01.000Z", entry.rec, entry.turn_id);
      if (entry.id == "r4") {
        CheckContainsAll(
            line, {R"("type":"assistant")", R"("parent_id":"r3")",
                   R"("turn_id":"turn-1")", R"("stop_reason":"tool_calls")",
                   R"("cache_read":20)", R"("cache_write":10)",
                   R"("cache_write_1h":5)", R"("total_tokens":170)",
                   R"("source":"provider")"});
        CheckContainsNone(
            line, {"parentId", "stopReason", "cacheRead", "cacheWrite",
                   "totalTokens", "totalFromProvider", "thinkingLevel"});
      }
      if (entry.id == "r11") {
        CheckContainsAll(
            line,
            {R"("type":"compaction")", R"("first_kept_record_id":"r5")",
             R"("kept_record_count":2)", R"("tokens_before":12345)",
             R"("provider":"anthropic")", R"("model":"claude-sonnet-4")"});
        CheckContainsNone(line, {"firstKeptEntryId", "tokensBefore",
                                 "systemMessage", "_pike"});
      }
      if (entry.id == "r10") {
        CheckContainsAll(
            line, {R"("type":"branch_summary")", R"("provider":"openai")",
                   R"("model":"gpt-5")"});
      }
      if (entry.id == "r16") {
        CheckContainsAll(line,
                         {R"("type":"branch_head")", R"("target_id":"r15")"});
      }
      body += line + "\n";
      prev = entry.id;
    }
    WriteFile(jsonl, body);

    auto rt = ModelRuntime::CreateMock({});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::Open(jsonl, sdir.path()),
                                {.model = "mock-model"});
    const auto& snap = c->Snapshot();
    CHECK(snap.session_id == "sess-all");
    CHECK(snap.parent_session == "parent.jsonl");
    CHECK(snap.session_name == "full-roundtrip");
    CHECK(snap.active_cursor == "r15");
    REQUIRE(snap.records.size() == entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
      CAPTURE(i);
      CAPTURE(entries[i].id);
      CHECK(snap.records[i].id == entries[i].id);
      const std::optional<std::string> expected_turn_id =
          entries[i].turn_id.empty()
              ? std::nullopt
              : std::optional<std::string>{entries[i].turn_id};
      CHECK(snap.records[i].turn_id == expected_turn_id);
      CHECK(*snap.records[i].record == entries[i].rec);
    }
    REQUIRE(snap.labels.size() == 1);
    CHECK(snap.labels[0].target_id == "r3");
    CHECK(snap.labels[0].label == "checkpoint");

    json::Writer w5;
    WriteSessionEntryJson(w5, "r3", "r2", "2026-01-01T00:00:01.000Z", up,
                          "turn-1");
    CHECK(w5.Finish() == EncodeSessionEntryJson("r3", "r2",
                                                "2026-01-01T00:00:01.000Z", up,
                                                "turn-1"));
  }

  SUBCASE("custom messages larger than 64 KiB join resumed model context") {
    CreateDirectories(sdir.path());
    const std::string jsonl = sdir.path() + "/large-custom-message.jsonl";
    const std::string custom_text(70U * 1024U, 'x');
    const CustomMessageRecord large_custom{
        .custom_type = "extension-update",
        .text = custom_text,
        .display = false,
        .timestamp_ms = 1767225601000,
    };
    WriteFile(
        jsonl,
        EncodeSessionHeaderJson("large-custom", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
            "\n" +
            EncodeSessionEntryJson("custom-large", "",
                                   "2026-01-01T00:00:01.000Z", large_custom) +
            "\n");

    auto rt = ModelRuntime::CreateMock({.turns = {TextTurn("after custom")}});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::Open(jsonl, sdir.path()),
                                {.model = "mock-model"});
    REQUIRE(c->Snapshot().records.size() == 1U);
    CHECK(ConversationRecordKind(*c->Snapshot().records[0].record) ==
          "custom_message");
    REQUIRE(PromptSync(loop, *c, "continue").has_value());
    REQUIRE(rt.Inference().RecordedRequests().size() == 1U);
    const auto& messages = rt.Inference().RecordedRequests()[0].messages;
    REQUIRE(messages.size() == 2U);
    CHECK(messages[0].role == MessageRole::kUser);
    CHECK(messages[0].content == custom_text);
    CHECK(messages[1].content == "continue");
  }

  SUBCASE("legacy v1/v3 rejected, unknown parent remap, and export/clone") {
    CreateDirectories(sdir.path());
    for (int legacy_ver : {1, 2, 3}) {
      CAPTURE(legacy_ver);
      const std::string legacy_file =
          sdir.path() + "/legacy-v" + std::to_string(legacy_ver) + ".jsonl";
      WriteFile(
          legacy_file,
          R"({"type":"session","version":)" + std::to_string(legacy_ver) +
              R"(,"id":"legacy-id","timestamp":"2026-01-01T00:00:00.000Z","cwd":")" +
              ws.Path() + "\"}\n");
      auto rt_legacy = ModelRuntime::CreateMock({});
      CheckErr(SessionCoordinator::Open(
                   loop, rt_legacy, pipe, {.model = "mock-model"},
                   SessionOpenSpec::Open(legacy_file, sdir.path())),
               ErrorCode::kParseError);
    }

    const std::string v4_remap = sdir.path() + "/v4-remap.jsonl";
    WriteFile(
        v4_remap,
        EncodeSessionHeaderJson("v4-remap", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
            "\n" +
            EncodeSessionEntryJson(
                "u1", "", "2026-01-01T00:00:01.000Z",
                UserPromptRecord{.text = "first", .timestamp_ms = 1}) +
            "\nnot valid json at all\n"
            R"({"type":"unknown_future_type","id":"skip-1","parent_id":"u1","timestamp":"2026-01-01T00:00:02.000Z"})"
            "\n" +
            EncodeSessionEntryJson(
                "child-1", "skip-1", "2026-01-01T00:00:03.000Z",
                UserPromptRecord{.text = "second", .timestamp_ms = 3}) +
            "\n");
    {
      auto rt = ModelRuntime::CreateMock({});
      auto c = OpenDurableSession(loop, rt, pipe,
                                  SessionOpenSpec::Open(v4_remap, sdir.path()),
                                  {.model = "mock-model"});
      const auto& recs = c->Snapshot().records;
      REQUIRE(recs.size() == 2);
      CHECK(c->Snapshot().unsupported_record_count == 1U);
      CHECK(recs[0].id == "u1");
      CHECK(recs[0].parent_id.empty());
      CHECK(recs[1].id == "child-1");
      CHECK(recs[1].parent_id == "u1");
    }
    auto rt = ModelRuntime::CreateMock(
        {.turns = {TextTurn("reply 1"), TextTurn("reply 2")}});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::New("edge-ops", sdir.path()),
                                {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *c, "q1").has_value());
    const std::string leaf = c->Snapshot().active_cursor;
    REQUIRE(PromptSync(loop, *c, "q2").has_value());
    const std::string oid = c->Snapshot().session_id,
                      opath = c->Snapshot().session_locator,
                      exp = ws.Path() + "/exported.jsonl";
    CHECK_FALSE(c->Submit(ExportSession{opath}).has_value());
    REQUIRE(c->Submit(ExportSession{exp}).has_value());
    const auto imp = ImportSessionFromJsonl(exp, ws.Path(), sdir.path());
    REQUIRE(imp.has_value());
    CHECK(*imp != opath);
    REQUIRE(c->Submit(SwitchBranch{.record_id = leaf}).has_value());
    REQUIRE(c->Submit(CloneSession{}).has_value());
    CHECK(c->Snapshot().session_id != oid);
    CHECK(c->Snapshot().active_cursor == leaf);
    const std::string cloned_loc = c->Snapshot().session_locator;
    c.reset();
    auto rt2 = ModelRuntime::CreateMock({});
    CHECK(OpenDurableSession(loop, rt2, pipe,
                             SessionOpenSpec::Open(cloned_loc, sdir.path()),
                             {.model = "mock-model"})
              ->Snapshot()
              .active_cursor == leaf);

    const std::string custom_file = sdir.path() + "/custom-skip-fast.jsonl";
    const std::string big_payload(4096U, 'z');
    WriteFile(
        custom_file,
        EncodeSessionHeaderJson("custom-fast", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
            "\n" +
            EncodeSessionEntryJson(
                "m1", "", "2026-01-01T00:00:01.000Z",
                UserPromptRecord{.text = "hello fast", .timestamp_ms = 1}) +
            "\n" +
            R"({"type":"unknown_blob","id":"c1","parent_id":"m1","timestamp":"2026-01-01T00:00:02.000Z","data":{"big":")" +
            big_payload + R"("}})" + "\n" +
            EncodeSessionEntryJson(
                "m2", "c1", "2026-01-01T00:00:03.000Z",
                AssistantTurnRecord{.text = "world fast", .timestamp_ms = 3}) +
            "\n" +
            EncodeSessionEntryJson("s1", "m2", "2026-01-01T00:00:04.000Z",
                                   SessionInfoRecord{.name = "fast-titled"}) +
            "\n");
    {
      auto rt3 = ModelRuntime::CreateMock({});
      auto loaded = OpenDurableSession(
          loop, rt3, pipe, SessionOpenSpec::Open(custom_file, sdir.path()),
          {.model = "mock-model"});
      const auto& snap = loaded->Snapshot();
      CHECK(snap.unsupported_record_count == 1U);
      REQUIRE(snap.records.size() == 3U);
      CHECK(snap.records[0].id == "m1");
      CHECK(snap.records[1].id == "m2");
      CHECK(snap.records[1].parent_id == "m1");
      CHECK(snap.session_name == "fast-titled");
    }
    const auto listed = ListPersistedSessions(sdir.path(), ws.Path());
    REQUIRE(listed.has_value());
    const auto it = std::find_if(
        listed->begin(), listed->end(),
        [](const SessionSummary& s) { return s.session_id == "custom-fast"; });
    REQUIRE(it != listed->end());
    CHECK(it->name == "fast-titled");
    CHECK(it->first_message == "hello fast");
    CHECK(it->message_count == 2U);
    CHECK(it->record_count == 3U);
    CHECK(it->active_record_id == "s1");
  }

  SUBCASE(
      "lazy pre-compaction load matches eager context and hydrates "
      "losslessly") {
    CreateDirectories(sdir.path());
    const std::string lazy_file = sdir.path() + "/lazy-pre-compaction.jsonl";
    std::string body = EncodeSessionHeaderJson(
                           "sess-lazy", "2026-01-01T00:00:00.000Z", ws.Path()) +
                       "\n";
    std::string prev;
    auto push = [&](const std::string& id, const ConversationRecord& rec) {
      body += EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec);
      body.push_back('\n');
      prev = id;
    };

    // Off-lineage RuntimeContextDeltaRecord before genesis must not misclassify
    // the real SessionGenesisRecord; pre-compaction labels and off-lineage
    // SessionInfoRecord must also survive lazy load intact.
    body += EncodeSessionEntryJson(
                "off_delta", "", "2026-01-01T00:00:00.500Z",
                RuntimeContextDeltaRecord{.kind = "skill",
                                          .content = "off-branch delta",
                                          .timestamp_ms = 1700000000000}) +
            "\n";
    push("g0",
         SessionGenesisRecord{
             .frozen_system_prompt = "sys-prompt-v1",
             .frozen_tools = {{"read", "read a file", R"({"type":"object"})"}},
             .timestamp_ms = 1700000000001,
         });
    push("mc0", ModelChangeRecord{"openai", "gpt-4"});
    push("tl0", ThinkingLevelChangeRecord{"low"});
    push("si0", SessionInfoRecord{"initial-title"});
    push("lbl0", LabelRecord{"g0", "genesis-mark"});
    push("cs0", CodemodeStoreRecord{
                    .writes = {{"pre_key", R"("from-before-compaction")"},
                               {"deleted_pre", "123"}}});
    push("cs1", CodemodeStoreRecord{.writes = {{"deleted_pre", std::nullopt},
                                               {"null_pre", "null"}}});
    body += EncodeSessionEntryJson(
                "cs_off", "off_delta", "2026-01-01T00:00:00.800Z",
                CodemodeStoreRecord{.writes = {{"pre_key", R"("wrong-branch")"},
                                               {"off_only", "true"}}}) +
            "\n";

    const std::string payload(16384U, 'x');
    std::string first_kept_id;
    std::size_t total_records = 9U;
    for (int i = 0; i < 72; ++i) {
      const std::string uid = "u" + std::to_string(i);
      const std::string aid = "a" + std::to_string(i);
      const std::string tid = "t" + std::to_string(i);
      if (i == 70) first_kept_id = uid;
      push(uid, UserPromptRecord{.text = "prompt " + std::to_string(i),
                                 .timestamp_ms = 1700000001000 + i * 10});
      push(aid, AssistantTurnRecord{
                    .text = "reply " + std::to_string(i),
                    .text_signature = "tsig-" + std::to_string(i),
                    .reasoning = "think " + std::to_string(i),
                    .reasoning_signature = "rsig-" + std::to_string(i),
                    .tool_calls = {{"call-" + std::to_string(i), "read",
                                    R"({"path":"a.txt"})"}},
                    .provider = i < 70 ? "anthropic" : "",
                    .model = i < 70 ? "claude-sonnet-4" : "",
                    .thinking_level = i == 69 ? "high" : "",
                    .stop_reason = "tool_calls",
                    .timestamp_ms = 1700000001001 + i * 10,
                });
      push(tid, ToolExecutionRecord{.tool_call_id = "call-" + std::to_string(i),
                                    .tool_name = "read",
                                    .arguments_json = R"({"path":"a.txt"})",
                                    .content = payload,
                                    .timestamp_ms = 1700000001002 + i * 10});
      total_records += 3U;
    }

    push("cmp1", CompactionBoundaryRecord{
                     .summary = "compacted summary",
                     .compacted_record_count = 210,
                     .first_kept_record_id = first_kept_id,
                     .kept_record_count = 6,
                     .tokens_before = 90000,
                 });
    push("rcd1", RuntimeContextDeltaRecord{.kind = "skill",
                                           .content = "post-compaction delta",
                                           .timestamp_ms = 1700000090000});
    // Off-lineage rename recorded later in file order must NOT overwrite the
    // active branch's session_name ("initial-title") while keeping a_after as
    // the active branch leaf.
    body += EncodeSessionEntryJson("si_off", "off_delta",
                                   "2026-01-01T00:02:00.000Z",
                                   SessionInfoRecord{"lazy-title"}) +
            "\n";
    ++total_records;
    push("u_after", UserPromptRecord{.text = "final question",
                                     .timestamp_ms = 1700000090001});
    push("a_after", AssistantTurnRecord{
                        .text = "final answer",
                        .text_signature = "final-tsig",
                        .reasoning = "final thought",
                        .reasoning_signature = "final-rsig",
                        .stop_reason = "stop",
                        .timestamp_ms = 1700000090002,
                    });
    total_records += 4U;

    WriteFile(lazy_file, body);

    auto rt_lazy =
        ModelRuntime::CreateMock({.turns = {TextTurn("after resume")}});
    auto loaded = OpenDurableSession(
        loop, rt_lazy, pipe, SessionOpenSpec::Open(lazy_file, sdir.path()),
        {.model = "mock-model"});
    const auto& lazy_snap = loaded->Snapshot();
    CHECK(lazy_snap.has_deferred_prefix);
    CHECK(lazy_snap.records.size() < 24U);
    CHECK(lazy_snap.session_name == "initial-title");
    CHECK(lazy_snap.provider == "anthropic");
    CHECK(lazy_snap.model == "claude-sonnet-4");
    CHECK(lazy_snap.thinking_level == "high");
    CHECK(lazy_snap.active_cursor == "a_after");
    REQUIRE(lazy_snap.labels.size() == 1U);
    CHECK(lazy_snap.labels[0].target_id == "g0");
    CHECK(lazy_snap.labels[0].label == "genesis-mark");

    const auto* gen_rec = FindRecord<SessionGenesisRecord>(
        lazy_snap, [](const auto&) { return true; });
    REQUIRE(gen_rec != nullptr);
    CHECK(gen_rec->id == "g0");

    // Pre-compaction CodemodeStoreRecords on the active branch must survive
    // lazy load (off-lineage CodemodeStoreRecord must remain excluded).
    const auto* cs0_rec = FindRecord<CodemodeStoreRecord>(
        lazy_snap,
        [](const auto& cs) { return cs.writes.contains("pre_key"); });
    REQUIRE(cs0_rec != nullptr);
    CHECK(cs0_rec->id == "cs0");
    CHECK(
        std::get<CodemodeStoreRecord>(*cs0_rec->record).writes.at("pre_key") ==
        std::optional<std::string>{R"("from-before-compaction")"});
    const auto* cs1_rec = FindRecord<CodemodeStoreRecord>(
        lazy_snap,
        [](const auto& cs) { return cs.writes.contains("null_pre"); });
    REQUIRE(cs1_rec != nullptr);
    CHECK(cs1_rec->id == "cs1");
    CHECK(
        std::get<CodemodeStoreRecord>(*cs1_rec->record).writes.at("null_pre") ==
        std::optional<std::string>{"null"});
    CHECK_FALSE(std::get<CodemodeStoreRecord>(*cs1_rec->record)
                    .writes.at("deleted_pre")
                    .has_value());
    CHECK(FindRecord<CodemodeStoreRecord>(lazy_snap, [](const auto& cs) {
            return cs.writes.contains("off_only");
          }) == nullptr);

    const auto* last_asst = FindRecord<AssistantTurnRecord>(
        lazy_snap, [](const auto& a) { return a.text == "final answer"; });
    REQUIRE(last_asst != nullptr);
    const auto& asst_val = std::get<AssistantTurnRecord>(*last_asst->record);
    CHECK(asst_val.text_signature == "final-tsig");
    CHECK(asst_val.reasoning_signature == "final-rsig");

    const auto rcd_it =
        std::find_if(lazy_snap.records.begin(), lazy_snap.records.end(),
                     [](const ReadRecord& r) { return r.id == "rcd1"; });
    REQUIRE(rcd_it != lazy_snap.records.end());
    REQUIRE(rcd_it->record != nullptr);
    CHECK(std::holds_alternative<RuntimeContextDeltaRecord>(*rcd_it->record));

    std::vector<std::string> lazy_ctx_ids;
    for (const auto* r : ActiveContextRecords(lazy_snap)) {
      lazy_ctx_ids.push_back(r->id);
    }
    const std::size_t lazy_count_before = lazy_snap.records.size();

    // Append a new turn while deferred prefix is still unloaded.
    REQUIRE(PromptSync(loop, *loaded, "follow up after lazy open").has_value());
    CHECK(loaded->Snapshot().has_deferred_prefix);
    const std::size_t appended_count =
        loaded->Snapshot().records.size() - lazy_count_before;
    CHECK(appended_count >= 2U);
    const std::string leaf_after_prompt = loaded->Snapshot().active_cursor;

    // Hydrate losslessly via stored deferred offsets and verify full history +
    // newly appended turn.
    REQUIRE(loaded->EnsureFullHistoryLoaded().has_value());
    const auto& full_snap = loaded->Snapshot();
    CHECK_FALSE(full_snap.has_deferred_prefix);
    CHECK(full_snap.records.size() == total_records + appended_count);
    CHECK(full_snap.active_cursor == leaf_after_prompt);
    CHECK(full_snap.records.front().id == "off_delta");
    CHECK(full_snap.session_name == "initial-title");
    REQUIRE(full_snap.labels.size() == 1U);
    CHECK(full_snap.labels[0].label == "genesis-mark");

    // Active context prior to the new prompt must match the prefix of the full
    // hydrated active context 100% identically.
    const auto full_ctx = ActiveContextRecords(full_snap);
    REQUIRE(full_ctx.size() >= lazy_ctx_ids.size() + 2U);
    for (std::size_t i = 0; i < lazy_ctx_ids.size(); ++i) {
      CHECK(full_ctx[i]->id == lazy_ctx_ids[i]);
    }

    // Mid-run hydration must preserve live running/streaming state.
    loaded.reset();
    ManualStreamRuntime manual;
    auto live = OpenDurableSession(
        loop, manual.Runtime(), pipe,
        SessionOpenSpec::Open(lazy_file, sdir.path()), {.model = "mock-model"});
    REQUIRE(live->Snapshot().has_deferred_prefix);
    REQUIRE(live->Submit(SubmitPrompt{"mid-run question"}).has_value());
    REQUIRE(manual.Streams().size() == 1U);
    manual.EmitEvent(manual.Streams()[0].op, TextDelta{"streaming..."});
    REQUIRE(live->Snapshot().status == SessionStatus::kRunning);
    REQUIRE(live->Snapshot().streaming_text == "streaming...");
    REQUIRE(live->EnsureFullHistoryLoaded().has_value());
    CHECK_FALSE(live->Snapshot().has_deferred_prefix);
    CHECK(live->Snapshot().status == SessionStatus::kRunning);
    CHECK(live->Snapshot().streaming_text == "streaming...");
    manual.CompleteStream(manual.Streams()[0].op, " done");
    PumpUntil(loop, [&] { return live->Snapshot().settled(); });
    CHECK(LastAssistantText(live->Snapshot()) == "streaming... done");
  }
}

TEST_CASE("JSONL v4: durable turn_id, branch_head, and AdvisoryFileLock") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  WriteFile(ws.Path() + "/sample.txt", "hello world\n");
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};

  SUBCASE("PromptRun assigns a durable turn_id preserved across reopen/fork") {
    std::string loc;
    std::string run1_turn_id;
    std::string run2_turn_id;
    {
      auto rt = ModelRuntime::CreateMock(
          {.turns = {
               ToolTurn({ToolCall{.id = "tc1",
                                  .name = "read",
                                  .arguments = R"({"path":"sample.txt"})"}}),
               TextTurn("first done"), TextTurn("second done")}});
      auto c = OpenDurableSession(
          loop, rt, pipe, SessionOpenSpec::New("turn-test", sdir.path()),
          {.model = "mock-model"});
      REQUIRE(PromptSync(loop, *c, "run one").has_value());
      REQUIRE(c->Submit(SetSessionName{"renamed"}).has_value());
      REQUIRE(PromptSync(loop, *c, "run two").has_value());

      const auto& snap = c->Snapshot();
      loc = snap.session_locator;
      REQUIRE_FALSE(loc.empty());

      const auto* u1 = FindRecord<UserPromptRecord>(
          snap, [](const auto& r) { return r.text == "run one"; });
      const auto* tr1 = FindRecord<ToolExecutionRecord>(
          snap, [](const auto& r) { return r.tool_call_id == "tc1"; });
      const auto* a1 = FindRecord<AssistantTurnRecord>(
          snap, [](const auto& r) { return r.text == "first done"; });
      const auto* si = FindRecord<SessionInfoRecord>(
          snap, [](const auto& r) { return r.name == "renamed"; });
      const auto* u2 = FindRecord<UserPromptRecord>(
          snap, [](const auto& r) { return r.text == "run two"; });
      const auto* a2 = FindRecord<AssistantTurnRecord>(
          snap, [](const auto& r) { return r.text == "second done"; });
      REQUIRE(u1 != nullptr);
      REQUIRE(tr1 != nullptr);
      REQUIRE(a1 != nullptr);
      REQUIRE(si != nullptr);
      REQUIRE(u2 != nullptr);
      REQUIRE(a2 != nullptr);

      REQUIRE(u1->turn_id.has_value());
      CHECK_FALSE(u1->turn_id->empty());
      CHECK(tr1->turn_id == u1->turn_id);
      CHECK(a1->turn_id == u1->turn_id);
      CHECK_FALSE(si->turn_id.has_value());
      REQUIRE(u2->turn_id.has_value());
      CHECK_FALSE(u2->turn_id->empty());
      CHECK(a2->turn_id == u2->turn_id);
      CHECK(*u2->turn_id != *u1->turn_id);
      run1_turn_id = *u1->turn_id;
      run2_turn_id = *u2->turn_id;
    }

    // Reopen from disk and confirm turn_id round-trips verbatim.
    auto rt2 = ModelRuntime::CreateMock({});
    auto reopened = OpenDurableSession(loop, rt2, pipe,
                                       SessionOpenSpec::Open(loc, sdir.path()),
                                       {.model = "mock-model"});
    const auto& rsnap = reopened->Snapshot();
    const auto* u1 = FindRecord<UserPromptRecord>(
        rsnap, [](const auto& r) { return r.text == "run one"; });
    const auto* tr1 = FindRecord<ToolExecutionRecord>(
        rsnap, [](const auto& r) { return r.tool_call_id == "tc1"; });
    const auto* si = FindRecord<SessionInfoRecord>(
        rsnap, [](const auto& r) { return r.name == "renamed"; });
    const auto* u2 = FindRecord<UserPromptRecord>(
        rsnap, [](const auto& r) { return r.text == "run two"; });
    REQUIRE(u1 != nullptr);
    REQUIRE(tr1 != nullptr);
    REQUIRE(si != nullptr);
    REQUIRE(u2 != nullptr);
    CHECK(u1->turn_id == std::optional<std::string>{run1_turn_id});
    CHECK(tr1->turn_id == std::optional<std::string>{run1_turn_id});
    CHECK_FALSE(si->turn_id.has_value());
    CHECK(u2->turn_id == std::optional<std::string>{run2_turn_id});

    // Fork preserves turn_id on copied lineage entries.
    REQUIRE(reopened->Submit(ForkSession{}).has_value());
    const auto* fu2 = FindRecord<UserPromptRecord>(
        reopened->Snapshot(),
        [](const auto& r) { return r.text == "run two"; });
    REQUIRE(fu2 != nullptr);
    CHECK(fu2->turn_id == std::optional<std::string>{run2_turn_id});
  }

  SUBCASE("SwitchBranch persists durable branch_head reconstructed on reload") {
    std::string loc;
    std::string leaf1;
    {
      auto rt = ModelRuntime::CreateMock(
          {.turns = {TextTurn("ans-1"), TextTurn("ans-2")}});
      auto c = OpenDurableSession(
          loop, rt, pipe, SessionOpenSpec::New("branch-head", sdir.path()),
          {.model = "mock-model"});
      StreamRecorder stream{*c};
      REQUIRE(PromptSync(loop, *c, "q1").has_value());
      leaf1 = c->Snapshot().active_cursor;
      REQUIRE_FALSE(leaf1.empty());
      REQUIRE(PromptSync(loop, *c, "q2").has_value());
      CHECK(c->Snapshot().active_cursor != leaf1);

      REQUIRE(c->Submit(SwitchBranch{.record_id = leaf1}).has_value());
      CHECK(c->Snapshot().active_cursor == leaf1);
      VerifyPatchesMatchSnapshot(stream, c->Snapshot());
      loc = c->Snapshot().session_locator;
    }

    // Reload must reconstruct active_cursor at leaf1 from durable branch_head.
    const auto listed = ListPersistedSessions(sdir.path(), ws.Path());
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1U);
    CHECK((*listed)[0].active_record_id == leaf1);

    std::string leaf3;
    {
      auto rt2 = ModelRuntime::CreateMock({.turns = {TextTurn("ans-3")}});
      auto c2 = OpenDurableSession(loop, rt2, pipe,
                                   SessionOpenSpec::Open(loc, sdir.path()),
                                   {.model = "mock-model"});
      CHECK(c2->Snapshot().active_cursor == leaf1);
      REQUIRE(PromptSync(loop, *c2, "q3").has_value());
      REQUIRE(rt2.Inference().RecordedRequests().size() == 1U);
      const auto& msgs = rt2.Inference().RecordedRequests()[0].messages;
      REQUIRE(msgs.size() == 3U);
      CHECK(msgs[0].content == "q1");
      CHECK(msgs[1].content == "ans-1");
      CHECK(msgs[2].content == "q3");

      const auto* u3 = FindRecord<UserPromptRecord>(
          c2->Snapshot(), [](const auto& r) { return r.text == "q3"; });
      REQUIRE(u3 != nullptr);
      CHECK(u3->parent_id == leaf1);
      leaf3 = c2->Snapshot().active_cursor;
    }

    // Reopen after appending on the switched branch restores leaf3, then
    // switching to root persists target_id: null across reload.
    {
      auto rt3 = ModelRuntime::CreateMock({});
      auto c3 = OpenDurableSession(loop, rt3, pipe,
                                   SessionOpenSpec::Open(loc, sdir.path()),
                                   {.model = "mock-model"});
      CHECK(c3->Snapshot().active_cursor == leaf3);
      REQUIRE(c3->Submit(SwitchBranch{.record_id = ""}).has_value());
      CHECK(c3->Snapshot().active_cursor.empty());
      CHECK(c3->Snapshot().lineage.empty());
    }
    {
      auto rt4 = ModelRuntime::CreateMock({.turns = {TextTurn("root-ans")}});
      auto c4 = OpenDurableSession(loop, rt4, pipe,
                                   SessionOpenSpec::Open(loc, sdir.path()),
                                   {.model = "mock-model"});
      CHECK(c4->Snapshot().active_cursor.empty());
      CHECK(c4->Snapshot().lineage.empty());
      REQUIRE(PromptSync(loop, *c4, "fresh root").has_value());
      REQUIRE(rt4.Inference().RecordedRequests().size() == 1U);
      const auto& msgs = rt4.Inference().RecordedRequests()[0].messages;
      REQUIRE(msgs.size() == 1U);
      CHECK(msgs[0].content == "fresh root");
    }
  }

  SUBCASE("AdvisoryFileLock fails fast with kBusy on contention and releases") {
    std::string loc;
    auto rt1 = ModelRuntime::CreateMock({.turns = {TextTurn("locked-reply")}});
    auto c1 = OpenDurableSession(loop, rt1, pipe,
                                 SessionOpenSpec::New("locked", sdir.path()),
                                 {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *c1, "seed lock").has_value());
    loc = c1->Snapshot().session_locator;
    REQUIRE_FALSE(loc.empty());

    // Second open on the same persisted session fails non-blockingly with
    // kBusy.
    auto rt_dup = ModelRuntime::CreateMock({});
    CheckErr(
        SessionCoordinator::Open(loop, rt_dup, pipe, {.model = "mock-model"},
                                 SessionOpenSpec::Open(loc, sdir.path())),
        ErrorCode::kBusy);

    // Mutating standalone operations fail fast with kBusy while held.
    CheckErr(RenamePersistedSession(loc, "contested", sdir.path()),
             ErrorCode::kBusy);
    CheckErr(DeletePersistedSession(loc, sdir.path()), ErrorCode::kBusy);

    // Read-only listing, search, and snapshot fork continue to succeed.
    REQUIRE(ListPersistedSessions(sdir.path(), ws.Path()).has_value());
    REQUIRE(
        SearchPersistedSessions("seed lock", false, 10, ws.Path(), sdir.path())
            .has_value());
    {
      auto rt_fork = ModelRuntime::CreateMock({});
      auto forked = OpenDurableSession(loop, rt_fork, pipe,
                                       SessionOpenSpec::Fork(loc, sdir.path()),
                                       {.model = "mock-model"});
      CHECK(forked->Snapshot().session_locator != loc);
    }

    // Self-resume on the already-held session succeeds without self-contention.
    REQUIRE(c1->Submit(ResumeSession{loc}).has_value());

    // Failed ResumeSession to an externally locked file returns kBusy and
    // preserves c1's lock on `loc`.
    const std::string other_loc = sdir.path() + "/externally-locked.jsonl";
    WriteFile(other_loc,
              EncodeSessionHeaderJson("ext-locked", "2026-01-01T00:00:00.000Z",
                                      ws.Path()) +
                  "\n");
    {
      auto ext_lock = AdvisoryFileLock::Acquire(other_loc, {.exclusive = true});
      REQUIRE(ext_lock.has_value());
      CheckErr(c1->Submit(ResumeSession{other_loc}), ErrorCode::kBusy);
      CheckErr(
          SessionCoordinator::Open(loop, rt_dup, pipe, {.model = "mock-model"},
                                   SessionOpenSpec::Open(loc, sdir.path())),
          ErrorCode::kBusy);
    }

    // Closing the session releases the lock so another open succeeds.
    REQUIRE(c1->Submit(CloseSession{}).has_value());
    auto rt2 = ModelRuntime::CreateMock({});
    auto c2 = OpenDurableSession(loop, rt2, pipe,
                                 SessionOpenSpec::Open(loc, sdir.path()),
                                 {.model = "mock-model"});
    CHECK(c2->Snapshot().session_locator == loc);

    // Holding an external flock blocks open until released.
    c2.reset();
    {
      auto ext = AdvisoryFileLock::Acquire(loc, {.exclusive = true});
      REQUIRE(ext.has_value());
      auto rt3 = ModelRuntime::CreateMock({});
      CheckErr(
          SessionCoordinator::Open(loop, rt3, pipe, {.model = "mock-model"},
                                   SessionOpenSpec::Open(loc, sdir.path())),
          ErrorCode::kBusy);
    }
    auto rt4 = ModelRuntime::CreateMock({});
    REQUIRE(SessionCoordinator::Open(loop, rt4, pipe, {.model = "mock-model"},
                                     SessionOpenSpec::Open(loc, sdir.path()))
                .has_value());
  }

  SUBCASE(
      "lazy pre-compaction load respects branch_head and hydrates turn_id") {
    CreateDirectories(sdir.path());
    const std::string lazy_bh = sdir.path() + "/lazy-branch-head.jsonl";
    std::string body =
        EncodeSessionHeaderJson("sess-lazy-bh", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
        "\n";
    std::string prev;
    auto push = [&](const std::string& id, const ConversationRecord& rec,
                    std::string_view tid = {}) {
      body += EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec,
                                     tid);
      body.push_back('\n');
      prev = id;
    };
    push("g0",
         SessionGenesisRecord{.frozen_system_prompt = "sys", .timestamp_ms = 1},
         "turn-0");
    const std::string payload(16384U, 'y');
    std::string first_kept;
    for (int i = 0; i < 72; ++i) {
      const std::string tid = "turn-" + std::to_string(i);
      const std::string uid = "u" + std::to_string(i);
      const std::string aid = "a" + std::to_string(i);
      const std::string rid = "t" + std::to_string(i);
      if (i == 70) first_kept = uid;
      push(uid,
           UserPromptRecord{.text = "p" + std::to_string(i),
                            .timestamp_ms = 10 + i},
           tid);
      push(aid,
           AssistantTurnRecord{.text = "r" + std::to_string(i),
                               .stop_reason = "stop",
                               .timestamp_ms = 11 + i},
           tid);
      push(rid,
           ToolExecutionRecord{.tool_call_id = "c" + std::to_string(i),
                               .tool_name = "read",
                               .content = payload,
                               .timestamp_ms = 12 + i},
           tid);
    }
    push("cmp1",
         CompactionBoundaryRecord{.summary = "summary-main",
                                  .compacted_record_count = 210,
                                  .first_kept_record_id = first_kept,
                                  .kept_record_count = 6,
                                  .tokens_before = 80000,
                                  .provider = "anthropic",
                                  .model = "claude-sonnet-4"},
         "turn-cmp");
    push("u_main", UserPromptRecord{.text = "main-q", .timestamp_ms = 900},
         "turn-main");
    push("a_main", AssistantTurnRecord{.text = "main-a", .timestamp_ms = 901},
         "turn-main");
    // Append an abandoned sibling branch after a_main, then point branch_head
    // back to a_main.
    body += EncodeSessionEntryJson(
                "u_side", "u_main", "2026-01-01T00:02:00.000Z",
                UserPromptRecord{.text = "side-q", .timestamp_ms = 950},
                "turn-side") +
            "\n";
    body += EncodeSessionEntryJson(
                "bh1", "a_main", "2026-01-01T00:02:01.000Z",
                BranchHeadRecord{.target_id = std::string{"a_main"}}) +
            "\n";
    WriteFile(lazy_bh, body);

    auto rt = ModelRuntime::CreateMock({});
    auto loaded = OpenDurableSession(
        loop, rt, pipe, SessionOpenSpec::Open(lazy_bh, sdir.path()),
        {.model = "mock-model"});
    CHECK(loaded->Snapshot().has_deferred_prefix);
    CHECK(loaded->Snapshot().active_cursor == "a_main");
    const auto* cmp = FindRecord<CompactionBoundaryRecord>(
        loaded->Snapshot(), [](const auto&) { return true; });
    REQUIRE(cmp != nullptr);
    CHECK(cmp->turn_id == std::optional<std::string>{"turn-cmp"});
    const auto& cmp_val = std::get<CompactionBoundaryRecord>(*cmp->record);
    CHECK(cmp_val.provider == "anthropic");
    CHECK(cmp_val.model == "claude-sonnet-4");

    // Full hydration restores deferred entries with their original turn_ids.
    REQUIRE(loaded->EnsureFullHistoryLoaded().has_value());
    CHECK_FALSE(loaded->Snapshot().has_deferred_prefix);
    CHECK(loaded->Snapshot().active_cursor == "a_main");
    const auto* u0 = FindRecord<UserPromptRecord>(
        loaded->Snapshot(), [](const auto& r) { return r.text == "p0"; });
    REQUIRE(u0 != nullptr);
    CHECK(u0->turn_id == std::optional<std::string>{"turn-0"});
  }

  SUBCASE(
      "lazy pre-compaction load and branch switch replay todo_list and "
      "proposed_plan with zero sidecars") {
    CreateDirectories(sdir.path());
    const std::string lazy_plan = sdir.path() + "/lazy-planning.jsonl";
    std::string body =
        EncodeSessionHeaderJson("sess-lazy-plan", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
        "\n";
    std::string prev;
    auto push = [&](const std::string& id, const ConversationRecord& rec,
                    std::string_view tid = {}) {
      body += EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec,
                                     tid);
      body.push_back('\n');
      prev = id;
    };
    push("g0",
         SessionGenesisRecord{.frozen_system_prompt = "sys", .timestamp_ms = 1},
         "turn-0");
    push(
        "todo_pre",
        ToolExecutionRecord{
            .tool_call_id = "call_todo_pre",
            .tool_name = "update_todo",
            .success = true,
            .content = "Updated task checklist (1 item).",
            .details_json =
                R"({"kind":"todo_list","explanation":"Before compaction","items":[{"id":"1","text":"Keep across compaction","status":"in_progress"}]})",
            .timestamp_ms = 2},
        "turn-0");
    push(
        "plan_pre",
        ToolExecutionRecord{
            .tool_call_id = "call_plan_pre",
            .tool_name = "propose_plan",
            .success = true,
            .content = "Proposed plan captured.",
            .details_json =
                R"({"kind":"proposed_plan","plan_id":"call_plan_pre","title":"Pre-Compaction Plan","plan_markdown":"# Plan\n- Survive lazy load\n"})",
            .timestamp_ms = 3},
        "turn-0");
    const std::string payload(16384U, 'z');
    std::string first_kept;
    for (int i = 0; i < 72; ++i) {
      const std::string tid = "turn-" + std::to_string(i + 1);
      const std::string uid = "u" + std::to_string(i);
      const std::string aid = "a" + std::to_string(i);
      const std::string rid = "t" + std::to_string(i);
      if (i == 70) first_kept = uid;
      push(uid,
           UserPromptRecord{.text = "p" + std::to_string(i),
                            .timestamp_ms = 10 + i},
           tid);
      push(aid,
           AssistantTurnRecord{.text = "r" + std::to_string(i),
                               .stop_reason = "stop",
                               .timestamp_ms = 11 + i},
           tid);
      push(rid,
           ToolExecutionRecord{.tool_call_id = "c" + std::to_string(i),
                               .tool_name = "read",
                               .content = payload,
                               .timestamp_ms = 12 + i},
           tid);
    }
    push("cmp1",
         CompactionBoundaryRecord{.summary = "summary-plan",
                                  .compacted_record_count = 212,
                                  .first_kept_record_id = first_kept,
                                  .kept_record_count = 6,
                                  .tokens_before = 80000},
         "turn-cmp");
    push("u_after", UserPromptRecord{.text = "continue", .timestamp_ms = 900},
         "turn-after");
    WriteFile(lazy_plan, body);

    auto rt = ModelRuntime::CreateMock({});
    auto loaded = OpenDurableSession(
        loop, rt, pipe, SessionOpenSpec::Open(lazy_plan, sdir.path()),
        {.model = "mock-model"});
    const auto snap = loaded->Snapshot();
    CHECK(snap.has_deferred_prefix);
    REQUIRE(snap.todo_list.has_value());
    CHECK(snap.todo_list->explanation == "Before compaction");
    REQUIRE(snap.todo_list->items.size() == 1U);
    CHECK(snap.todo_list->items[0].text == "Keep across compaction");
    REQUIRE(snap.proposed_plan.has_value());
    CHECK(snap.proposed_plan->plan_id == "call_plan_pre");
    CHECK(snap.proposed_plan->title == "Pre-Compaction Plan");
    CHECK(snap.proposed_plan->plan_markdown == "# Plan\n- Survive lazy load\n");
    CHECK_FALSE(snap.proposed_plan->streaming);

    // Verify zero sidecar files exist in session directory.
    std::size_t file_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(sdir.path())) {
      if (entry.is_regular_file()) {
        ++file_count;
      }
    }
    CHECK(file_count == 1U);

    // Branch switch back to g0 clears both todo_list and proposed_plan.
    REQUIRE(loaded->Submit(SwitchBranch{.record_id = "g0"}).has_value());
    CHECK_FALSE(loaded->Snapshot().todo_list.has_value());
    CHECK_FALSE(loaded->Snapshot().proposed_plan.has_value());
  }

  SUBCASE(
      "lazy-load indexing reads snake_case kept_record_count fallback when "
      "first_kept_record_id is empty") {
    CreateDirectories(sdir.path());
    const std::string lazy_krc = sdir.path() + "/lazy-kept-record-count.jsonl";
    std::string body =
        EncodeSessionHeaderJson("sess-lazy-krc", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
        "\n";
    std::string prev;
    auto push = [&](const std::string& id, const ConversationRecord& rec,
                    std::string_view tid = {}) {
      body += EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec,
                                     tid);
      body.push_back('\n');
      prev = id;
    };
    push("g0",
         SessionGenesisRecord{.frozen_system_prompt = "sys", .timestamp_ms = 1},
         "turn-0");
    const std::string payload(16384U, 'z');
    for (int i = 0; i < 72; ++i) {
      const std::string tid = "turn-" + std::to_string(i);
      push("u" + std::to_string(i),
           UserPromptRecord{.text = "krc-p" + std::to_string(i),
                            .timestamp_ms = 10 + i},
           tid);
      push("a" + std::to_string(i),
           AssistantTurnRecord{.text = "krc-r" + std::to_string(i),
                               .stop_reason = "stop",
                               .timestamp_ms = 11 + i},
           tid);
      push("t" + std::to_string(i),
           ToolExecutionRecord{.tool_call_id = "c" + std::to_string(i),
                               .tool_name = "read",
                               .content = payload,
                               .timestamp_ms = 12 + i},
           tid);
    }
    // Omit first_kept_record_id so lazy indexing MUST rely on snake_case
    // kept_record_count = 6 (turns 70 and 71: u70,a70,t70,u71,a71,t71).
    push("cmp1",
         CompactionBoundaryRecord{.summary = "summary-krc",
                                  .compacted_record_count = 210,
                                  .first_kept_record_id = "",
                                  .kept_record_count = 6,
                                  .tokens_before = 80000,
                                  .provider = "anthropic",
                                  .model = "claude-sonnet-4"},
         "turn-cmp");
    push("u_tail", UserPromptRecord{.text = "tail-q", .timestamp_ms = 900},
         "turn-tail");
    push("a_tail", AssistantTurnRecord{.text = "tail-a", .timestamp_ms = 901},
         "turn-tail");
    REQUIRE(body.find(R"("kept_record_count":6)") != std::string::npos);
    WriteFile(lazy_krc, body);

    auto rt = ModelRuntime::CreateMock({});
    auto loaded = OpenDurableSession(
        loop, rt, pipe, SessionOpenSpec::Open(lazy_krc, sdir.path()),
        {.model = "mock-model"});
    const auto& lazy_snap = loaded->Snapshot();
    CHECK(lazy_snap.has_deferred_prefix);
    CHECK(lazy_snap.active_cursor == "a_tail");
    // Kept suffix (turns 70 & 71) must be loaded immediately; turn 69 must be
    // deferred.
    CHECK(FindRecord<UserPromptRecord>(lazy_snap, [](const auto& r) {
            return r.text == "krc-p70";
          }) != nullptr);
    CHECK(FindRecord<UserPromptRecord>(lazy_snap, [](const auto& r) {
            return r.text == "krc-p71";
          }) != nullptr);
    CHECK(FindRecord<UserPromptRecord>(lazy_snap, [](const auto& r) {
            return r.text == "krc-p69";
          }) == nullptr);
    const auto* cmp = FindRecord<CompactionBoundaryRecord>(
        lazy_snap, [](const auto&) { return true; });
    REQUIRE(cmp != nullptr);
    CHECK(std::get<CompactionBoundaryRecord>(*cmp->record).kept_record_count ==
          6);
    CHECK(std::get<CompactionBoundaryRecord>(*cmp->record)
              .compacted_record_count == 210);

    // Full hydration restores all 70 deferred turns (210 records) and preserves
    // the boundary counts.
    const std::size_t lazy_count = lazy_snap.records.size();
    REQUIRE(loaded->EnsureFullHistoryLoaded().has_value());
    const auto& full_snap = loaded->Snapshot();
    CHECK_FALSE(full_snap.has_deferred_prefix);
    CHECK(full_snap.records.size() == lazy_count + 210U);
    CHECK(FindRecord<UserPromptRecord>(full_snap, [](const auto& r) {
            return r.text == "krc-p0";
          }) != nullptr);
    CHECK(FindRecord<UserPromptRecord>(full_snap, [](const auto& r) {
            return r.text == "krc-p69";
          }) != nullptr);
  }

  SUBCASE(
      "snapshot fork hydrates deferred pre-compaction segments read-only and "
      "supports turn_id, entry_id, and target_cwd") {
    CreateDirectories(sdir.path());
    TempDir worktree_ws;
    TempSessionDir worktree_sdir;
    const std::string lazy_src = sdir.path() + "/lazy-fork-src.jsonl";
    std::string body =
        EncodeSessionHeaderJson("sess-lazy-fork", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
        "\n";
    std::string prev;
    auto push = [&](const std::string& id, const ConversationRecord& rec,
                    std::string_view tid = {}) {
      body += EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec,
                                     tid);
      body.push_back('\n');
      prev = id;
    };
    push("g0",
         SessionGenesisRecord{.frozen_system_prompt = "frozen-sys",
                              .timestamp_ms = 1},
         "turn-0");
    const std::string payload(16384U, 'z');
    std::string first_kept;
    for (int i = 0; i < 72; ++i) {
      const std::string tid = "turn-" + std::to_string(i);
      const std::string uid = "u" + std::to_string(i);
      const std::string aid = "a" + std::to_string(i);
      const std::string rid = "t" + std::to_string(i);
      if (i == 70) first_kept = uid;
      push(uid,
           UserPromptRecord{.text = "p" + std::to_string(i),
                            .timestamp_ms = 10 + i},
           tid);
      push(aid,
           AssistantTurnRecord{.text = "r" + std::to_string(i),
                               .stop_reason = "stop",
                               .timestamp_ms = 11 + i},
           tid);
      push(rid,
           ToolExecutionRecord{.tool_call_id = "c" + std::to_string(i),
                               .tool_name = "read",
                               .content = payload,
                               .timestamp_ms = 12 + i},
           tid);
    }
    push("cmp1",
         CompactionBoundaryRecord{.summary = "summary-main",
                                  .compacted_record_count = 210,
                                  .first_kept_record_id = first_kept,
                                  .kept_record_count = 6,
                                  .tokens_before = 80000},
         "turn-cmp");
    push("u_main", UserPromptRecord{.text = "main-q", .timestamp_ms = 900},
         "turn-main");
    push("a_main", AssistantTurnRecord{.text = "main-a", .timestamp_ms = 901},
         "turn-main");
    WriteFile(lazy_src, body);

    auto rt = ModelRuntime::CreateMock({});
    auto loaded = OpenDurableSession(
        loop, rt, pipe, SessionOpenSpec::Open(lazy_src, sdir.path()),
        {.model = "mock-model"});
    REQUIRE(loaded->Snapshot().has_deferred_prefix);
    REQUIRE(loaded->Snapshot().active_cursor == "a_main");

    // 1. Fork at a deferred pre-compaction turn_id without mutating source.
    auto forked_turn = loaded->ForkSnapshot({
        .up_to_turn_id = std::string{"turn-5"},
        .target_cwd = worktree_ws.Path(),
        .target_session_dir = worktree_sdir.path(),
    });
    REQUIRE(forked_turn.has_value());
    CHECK_FALSE(forked_turn->session_id.empty());
    CHECK_FALSE(forked_turn->session_locator.empty());
    CHECK(forked_turn->active_cursor == std::optional<std::string>{"t5"});

    // Source coordinator remains completely unmutated (still deferred!).
    CHECK(loaded->Snapshot().has_deferred_prefix);
    CHECK(loaded->Snapshot().active_cursor == "a_main");

    // Verify forked file header and records via public SessionCoordinator::Open
    // and raw JSONL header inspection.
    {
      const std::string raw = ReadFile(forked_turn->session_locator);
      const auto nl = raw.find('\n');
      REQUIRE(nl != std::string::npos);
      auto hdr_doc = pike::json::ParseDoc(raw.substr(0, nl));
      REQUIRE(hdr_doc.has_value());
      CHECK(hdr_doc->Root().GetString("id") == forked_turn->session_id);
      CHECK(hdr_doc->Root().GetString("cwd") == worktree_ws.Path());
      CHECK(hdr_doc->Root().GetString("parent_session") == lazy_src);
    }
    auto rt_f1 = ModelRuntime::CreateMock({});
    auto opened_f1 =
        OpenDurableSession(loop, rt_f1, pipe,
                           SessionOpenSpec::Open(forked_turn->session_locator,
                                                 worktree_sdir.path()),
                           {.model = "mock-model"});
    CHECK(opened_f1->Snapshot().session_id == forked_turn->session_id);
    CHECK(opened_f1->Snapshot().cwd == worktree_ws.Path());
    CHECK(opened_f1->Snapshot().active_cursor == "t5");
    REQUIRE(!opened_f1->Snapshot().records.empty());
    CHECK(opened_f1->Snapshot().records.front().id == "g0");
    CHECK(opened_f1->Snapshot().records.back().id == "t5");

    // 2. Fork from disk (unhosted) at up_to_entry_id into worktree_cwd.
    auto disk_fork = ForkPersistedSessionSnapshot(
        lazy_src, {.up_to_entry_id = std::string{"a3"},
                   .target_cwd = worktree_ws.Path(),
                   .target_session_dir = worktree_sdir.path()});
    REQUIRE(disk_fork.has_value());
    CHECK(disk_fork->active_cursor == std::optional<std::string>{"a3"});
    {
      const std::string raw = ReadFile(disk_fork->session_locator);
      const auto nl = raw.find('\n');
      REQUIRE(nl != std::string::npos);
      auto hdr_doc = pike::json::ParseDoc(raw.substr(0, nl));
      REQUIRE(hdr_doc.has_value());
      CHECK(hdr_doc->Root().GetString("cwd") == worktree_ws.Path());
      CHECK(hdr_doc->Root().GetString("parent_session") == lazy_src);
    }
    auto rt_f2 = ModelRuntime::CreateMock({});
    auto opened_f2 = OpenDurableSession(
        loop, rt_f2, pipe,
        SessionOpenSpec::Open(disk_fork->session_locator, worktree_sdir.path()),
        {.model = "mock-model"});
    CHECK(opened_f2->Snapshot().active_cursor == "a3");
    CHECK(opened_f2->Snapshot().records.back().id == "a3");

    // 3. Invalid arguments & not-found checks.
    CheckErr(loaded->ForkSnapshot({
                 .up_to_turn_id = std::string{"turn-1"},
                 .up_to_entry_id = std::string{"a1"},
             }),
             ErrorCode::kInvalidArgument);
    CheckErr(loaded->ForkSnapshot({
                 .up_to_turn_id = std::string{"turn-does-not-exist"},
             }),
             ErrorCode::kNotFound);
    CheckErr(loaded->ForkSnapshot({
                 .up_to_entry_id = std::string{"entry-does-not-exist"},
             }),
             ErrorCode::kNotFound);
  }

  SUBCASE(
      "concurrent ForkSnapshot succeeds while streaming or blocked on Tool "
      "Approval without mutating active run") {
    ManualStreamRuntime manual;
    pike::tools::ExecutionPolicy policy =
        pike::tools::ExecutionPolicy::FullAccess();
    policy.edit_workspace = pike::tools::PolicyDisposition::kAsk;
    auto c =
        OpenDurableSession(loop, manual.Runtime(), pipe,
                           SessionOpenSpec::New("concurrent-fork", sdir.path()),
                           {.model = "mock-model",
                            .execution_policy = policy,
                            .allow_interactions = true});

    // Turn 1: complete normally so we have a committed prefix + turn_id.
    REQUIRE(c->Submit(SubmitPrompt{"first prompt"}).has_value());
    REQUIRE(manual.Streams().size() == 1U);
    manual.CompleteStream(manual.Streams()[0].op, "first reply");
    PumpUntil(loop, [&] { return c->Snapshot().settled(); });
    const std::string turn1_id = c->Snapshot().last_turn_id;
    const std::string cursor_after_t1 = c->Snapshot().active_cursor;
    REQUIRE_FALSE(turn1_id.empty());
    REQUIRE_FALSE(cursor_after_t1.empty());

    // Turn 2: start streaming, emit partial uncommitted text, and fork mid-run.
    REQUIRE(c->Submit(SubmitPrompt{"second prompt"}).has_value());
    REQUIRE(manual.Streams().size() == 1U);
    manual.EmitEvent(manual.Streams()[0].op, TextDelta{"uncommitted partial"});
    REQUIRE(c->Snapshot().status == SessionStatus::kRunning);
    REQUIRE(c->Snapshot().streaming_text == "uncommitted partial");

    auto mid_stream_fork = c->ForkSnapshot({.up_to_turn_id = turn1_id});
    REQUIRE(mid_stream_fork.has_value());
    CHECK(mid_stream_fork->active_cursor ==
          std::optional<std::string>{cursor_after_t1});
    // Active run is completely unmutated and still streaming.
    CHECK(c->Snapshot().status == SessionStatus::kRunning);
    CHECK(c->Snapshot().streaming_text == "uncommitted partial");

    // Emit a tool call that triggers Tool Approval so the run blocks on an
    // Interaction Request.
    const auto op2 = manual.Streams()[0].op;
    manual.EmitEvent(
        op2, ToolCall{.id = "tc_write_1",
                      .name = "write",
                      .arguments = R"({"path":"out.txt","content":"hi"})"});
    manual.EmitEvent(op2, pike::ai::StreamFinished{
                              .reason = pike::ai::FinishReason::kToolCalls});
    manual.Streams()[0].control.finish(Ok());
    PumpUntil(loop,
              [&] { return !c->Snapshot().pending_interactions.empty(); });
    REQUIRE(c->Snapshot().status == SessionStatus::kRunning);
    REQUIRE(c->Snapshot().pending_interactions.size() == 1U);
    const std::string approval_id =
        c->Snapshot().pending_interactions.front().interaction_id;

    // Fork while blocked on Interaction Request (default cursor).
    auto blocked_fork = c->ForkSnapshot();
    REQUIRE(blocked_fork.has_value());
    // Pending interaction and active run remain untouched.
    CHECK(c->Snapshot().status == SessionStatus::kRunning);
    REQUIRE(c->Snapshot().pending_interactions.size() == 1U);
    CHECK(c->Snapshot().pending_interactions.front().interaction_id ==
          approval_id);

    // Resolve approval and verify source run finishes normally.
    REQUIRE(
        c->Submit(ResolveInteraction{
                      .interaction_id = approval_id,
                      .resolution =
                          ToolApprovalResolution{
                              .decision =
                                  pike::tools::ToolApprovalDecision{
                                      .kind = pike::tools::
                                          ToolApprovalDecisionKind::kAccept}},
                  })
            .has_value());
    PumpUntil(loop, [&] { return manual.Streams().size() == 2U; });
    manual.CompleteStream(manual.Streams().back().op, "wrote file");
    PumpUntil(loop, [&] { return c->Snapshot().settled(); });
    CHECK(LastAssistantText(c->Snapshot()) == "wrote file");

    // Verify mid-stream fork contains only turn 1 (no uncommitted text).
    auto rt_check = ModelRuntime::CreateMock({});
    auto opened = OpenDurableSession(
        loop, rt_check, pipe,
        SessionOpenSpec::Open(mid_stream_fork->session_locator, sdir.path()),
        {.model = "mock-model"});
    CHECK(opened->Snapshot().active_cursor == cursor_after_t1);
    CHECK(LastAssistantText(opened->Snapshot()) == "first reply");
  }

  SUBCASE(
      "worktree target_cwd fork preserves frozen Session Genesis and Cache "
      "Routing Key while resolving tools and Project Trust against "
      "target_cwd") {
    TempDir wt2;
    TempSessionDir sdir2;
    TempDir cfg_dir;
    WriteFile(wt2.Path() + "/worktree_only.txt", "hello from worktree 2\n");
    CreateDirectories(wt2.Path() + "/.pike");
    WriteFile(wt2.Path() + "/.pike/mcp.json", R"({"servers":{}})");

    auto rt1 = ModelRuntime::CreateMock({.turns = {TextTurn("turn 1 ok")}});
    auto c1 = OpenDurableSession(
        loop, rt1, pipe, SessionOpenSpec::New("wt-src", sdir.path()),
        {.system_prompt = "immutable base prompt",
         .model = "mock-model",
         .resources = pike::config::ResourceLoaderOptions{
             .cwd = ws.Path(),
             .config_dir = cfg_dir.Path(),
             .project_trust_override = true}});
    REQUIRE(PromptSync(loop, *c1, "initial prompt").has_value());
    const auto reqs1 = rt1.Inference().RecordedRequests();
    REQUIRE(reqs1.size() == 1U);
    const std::string genesis_routing_key = reqs1[0].cache.routing_key;
    REQUIRE_FALSE(genesis_routing_key.empty());
    CHECK(reqs1[0].system_suffix.find(ws.Path()) != std::string::npos);

    auto forked = c1->ForkSnapshot({
        .target_cwd = wt2.Path(),
        .target_session_dir = sdir2.path(),
    });
    REQUIRE(forked.has_value());

    // Open forked session in wt2 with its own ToolPipeline and ResourceLoader.
    ToolPipeline pipe2{loop, {.workspace_root = wt2.Path()}};
    auto rt2 = ModelRuntime::CreateMock(
        {.turns = {ToolTurn({ToolCall{
                       .id = "tc_wt2_read",
                       .name = "read",
                       .arguments = R"({"path":"worktree_only.txt"})"}}),
                   TextTurn("read wt2 ok")}});
    SessionOpenSpec open_wt2 =
        SessionOpenSpec::Open(forked->session_locator, sdir2.path());
    open_wt2.cwd = wt2.Path();
    auto c2 = OpenDurableSession(
        loop, rt2, pipe2, std::move(open_wt2),
        {.system_prompt = "DIFFERENT fallback prompt that must be ignored",
         .model = "mock-model",
         .resources = pike::config::ResourceLoaderOptions{
             .cwd = wt2.Path(), .config_dir = cfg_dir.Path()}});

    // Project Trust resolves against wt2 (which has an untrusted
    // .pike/mcp.json).
    CHECK(c2->Snapshot().cwd == wt2.Path());
    CHECK(c2->Snapshot().resources.project_trust_state == "undecided");
    CHECK(c2->Snapshot().resources.has_trust_requiring_resources);
    CHECK_FALSE(c2->Snapshot().resources.project_trusted);

    REQUIRE(PromptSync(loop, *c2, "read worktree file").has_value());
    const auto reqs2 = rt2.Inference().RecordedRequests();
    REQUIRE(reqs2.size() == 2U);

    // 100% frozen Session Genesis and Cache Routing Key prefix reuse!
    CHECK(reqs2[0].system == reqs1[0].system);
    CHECK(reqs2[0].tools == reqs1[0].tools);
    CHECK(reqs2[0].cache.routing_key == genesis_routing_key);
    CHECK(reqs2[0].system_suffix.find(wt2.Path()) != std::string::npos);
    CHECK(reqs2[0].system_suffix.find(ws.Path()) == std::string::npos);

    // Workspace tool resolved against wt2.
    const auto* tool_rec = FindRecord<ToolExecutionRecord>(
        c2->Snapshot(),
        [](const auto& r) { return r.tool_call_id == "tc_wt2_read"; });
    REQUIRE(tool_rec != nullptr);
    const auto& tool_val = std::get<ToolExecutionRecord>(*tool_rec->record);
    CHECK(tool_val.success);
    CHECK(tool_val.content.find("hello from worktree 2") != std::string::npos);
  }

  SUBCASE(
      "branch-scoped session_name, deferred compaction_count, and null "
      "pre-genesis BranchHeadRecord durability") {
    CreateDirectories(sdir.path());
    const std::string path = sdir.path() + "/branch-replay-durability.jsonl";
    std::string body =
        EncodeSessionHeaderJson("sess-branch-durability",
                                "2026-01-01T00:00:00.000Z", ws.Path()) +
        "\n";
    std::string prev;
    auto push = [&](const std::string& id, const ConversationRecord& rec,
                    std::string_view tid = {}) {
      body += EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec,
                                     tid);
      body.push_back('\n');
      prev = id;
    };
    push("g0",
         SessionGenesisRecord{.frozen_system_prompt = "sys", .timestamp_ms = 1},
         "turn-0");
    push("n_root", SessionInfoRecord{.name = std::string{"Root Name"}});
    push("u0", UserPromptRecord{.text = "root-q", .timestamp_ms = 2}, "turn-0");
    push("a0",
         AssistantTurnRecord{
             .text = "root-a", .stop_reason = "stop", .timestamp_ms = 3},
         "turn-0");

    // Two compactions along main branch so lazy load defers cmp1.
    const std::string payload(16384U, 'c');
    for (int i = 1; i <= 35; ++i) {
      const std::string tid = "turn-" + std::to_string(i);
      push("u" + std::to_string(i),
           UserPromptRecord{.text = "q" + std::to_string(i),
                            .timestamp_ms = 10 + i},
           tid);
      push("a" + std::to_string(i),
           AssistantTurnRecord{.text = "a" + std::to_string(i),
                               .stop_reason = "stop",
                               .timestamp_ms = 11 + i},
           tid);
      push("t" + std::to_string(i),
           ToolExecutionRecord{.tool_call_id = "tc" + std::to_string(i),
                               .tool_name = "read",
                               .content = payload,
                               .timestamp_ms = 12 + i},
           tid);
    }
    push("cmp1",
         CompactionBoundaryRecord{.summary = "compaction-1",
                                  .compacted_record_count = 90,
                                  .first_kept_record_id = "u34",
                                  .kept_record_count = 6,
                                  .tokens_before = 50000},
         "turn-cmp1");
    for (int i = 36; i <= 72; ++i) {
      const std::string tid = "turn-" + std::to_string(i);
      push("u" + std::to_string(i),
           UserPromptRecord{.text = "q" + std::to_string(i),
                            .timestamp_ms = 200 + i},
           tid);
      push("a" + std::to_string(i),
           AssistantTurnRecord{.text = "a" + std::to_string(i),
                               .stop_reason = "stop",
                               .timestamp_ms = 201 + i},
           tid);
      push("t" + std::to_string(i),
           ToolExecutionRecord{.tool_call_id = "tc" + std::to_string(i),
                               .tool_name = "read",
                               .content = payload,
                               .timestamp_ms = 202 + i},
           tid);
    }
    push("cmp2",
         CompactionBoundaryRecord{.summary = "compaction-2",
                                  .compacted_record_count = 100,
                                  .first_kept_record_id = "u71",
                                  .kept_record_count = 6,
                                  .tokens_before = 60000},
         "turn-cmp2");
    push("u_main", UserPromptRecord{.text = "main-q", .timestamp_ms = 900},
         "turn-main");
    push("a_main", AssistantTurnRecord{.text = "main-a", .timestamp_ms = 901},
         "turn-main");

    // Sibling branch off a0 renames the session to "Side Name", then
    // BranchHeadRecord points back to a_main.
    body += EncodeSessionEntryJson(
                "n_side", "a0", "2026-01-01T00:02:00.000Z",
                SessionInfoRecord{.name = std::string{"Side Name"}}) +
            "\n";
    body += EncodeSessionEntryJson(
                "bh_main", "a_main", "2026-01-01T00:02:01.000Z",
                BranchHeadRecord{.target_id = std::string{"a_main"}}) +
            "\n";
    WriteFile(path, body);

    auto rt = ModelRuntime::CreateMock({});
    auto loaded = OpenDurableSession(loop, rt, pipe,
                                     SessionOpenSpec::Open(path, sdir.path()),
                                     {.model = "mock-model"});
    const auto& lazy_snap = loaded->Snapshot();
    CHECK(lazy_snap.has_deferred_prefix);
    CHECK(lazy_snap.active_cursor == "a_main");
    // SessionName must come from active lineage ("Root Name"), NOT the
    // abandoned sibling branch ("Side Name").
    CHECK(lazy_snap.session_name == "Root Name");
    // Both compactions on the active lineage must be counted even before full
    // hydration.
    CHECK(lazy_snap.recovery.compaction_count == 2U);

    // Switch back to a0 (before any compaction) -> compaction_count drops to 0.
    REQUIRE(loaded->Submit(SessionCommand{SwitchBranch{.record_id = "a0"}})
                .has_value());
    CHECK(loaded->Snapshot().active_cursor == "a0");
    CHECK(loaded->Snapshot().session_name == "Root Name");
    CHECK(loaded->Snapshot().recovery.compaction_count == 0U);

    // Switch to null (thread_start before Session Genesis), close, and reopen:
    // active_cursor stays empty, has_committed_genesis is false, session_name
    // is empty, and the next turn freezes a fresh SessionGenesisRecord.
    REQUIRE(loaded->Submit(SessionCommand{SwitchBranch{}}).has_value());
    CHECK(loaded->Snapshot().active_cursor.empty());
    CHECK_FALSE(loaded->Snapshot().has_committed_genesis);
    CHECK(loaded->Snapshot().session_name.empty());
    loaded.reset();

    auto rt2 = ModelRuntime::CreateMock(
        MockScript{.turns = {TextTurn("fresh genesis reply")}});
    auto reopened = OpenDurableSession(loop, rt2, pipe,
                                       SessionOpenSpec::Open(path, sdir.path()),
                                       {.model = "mock-model"});
    CHECK(reopened->Snapshot().active_cursor.empty());
    CHECK_FALSE(reopened->Snapshot().has_committed_genesis);
    CHECK(reopened->Snapshot().session_name.empty());
    CHECK(reopened->Snapshot().recovery.compaction_count == 0U);

    REQUIRE(
        reopened->Submit(SessionCommand{SubmitPrompt{.prompt = "new start"}})
            .has_value());
    PumpUntil(loop, [&] { return reopened->Snapshot().settled(); });
    CHECK(reopened->Snapshot().has_committed_genesis);
    const auto active = ActiveLineageRecords(reopened->Snapshot());
    bool found_new_genesis = false;
    for (const ReadRecord* r : active) {
      if (r != nullptr && r->record != nullptr &&
          std::holds_alternative<SessionGenesisRecord>(*r->record)) {
        CHECK(r->id != "g0");
        found_new_genesis = true;
      }
    }
    CHECK(found_new_genesis);
  }

  SUBCASE(
      "ContextHandoffRecord JSONL v4 round-trip and lazy pre-compaction "
      "classification") {
    CreateDirectories(sdir.path());
    const std::string path = sdir.path() + "/context-handoff-lazy.jsonl";
    std::string body =
        EncodeSessionHeaderJson("sess-handoff", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
        "\n";
    std::string prev;
    auto push = [&](const std::string& id, const ConversationRecord& rec,
                    std::string_view tid = {}) {
      body += EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec,
                                     tid);
      body.push_back('\n');
      prev = id;
    };

    const ContextHandoffRecord pre_handoff{
        .handoff_id = std::string{"handoff-pre-1"},
        .context = "Imported from prior thread A.",
        .messages =
            {
                {.role = "user", .text = "Prior question"},
                {.role = "assistant", .text = "Prior answer"},
            },
        .timestamp_ms = 5,
    };
    const std::string encoded_pre = EncodeSessionEntryJson(
        "h_pre", "", "2026-01-01T00:00:01.000Z", pre_handoff);
    CHECK(encoded_pre.find("\"type\":\"context_handoff\"") !=
          std::string::npos);
    CHECK(encoded_pre.find("\"handoff_id\":\"handoff-pre-1\"") !=
          std::string::npos);
    CHECK(encoded_pre.find("\"context\":\"Imported from prior thread A.\"") !=
          std::string::npos);
    CHECK(encoded_pre.find("\"role\":\"user\"") != std::string::npos);
    CHECK(encoded_pre.find("\"role\":\"assistant\"") != std::string::npos);

    push("h_pre", pre_handoff);
    push("g0",
         SessionGenesisRecord{.frozen_system_prompt = "sys", .timestamp_ms = 6},
         "turn-0");
    const std::string payload(16384U, 'z');
    std::string first_kept;
    for (int i = 0; i < 72; ++i) {
      const std::string uid = "u" + std::to_string(i);
      const std::string aid = "a" + std::to_string(i);
      const std::string rid = "t" + std::to_string(i);
      if (i == 70) first_kept = uid;
      push(uid, UserPromptRecord{.text = "p" + std::to_string(i),
                                 .timestamp_ms = 10 + i});
      push(aid, AssistantTurnRecord{.text = "r" + std::to_string(i),
                                    .stop_reason = "stop",
                                    .timestamp_ms = 11 + i});
      push(rid, ToolExecutionRecord{.tool_call_id = "c" + std::to_string(i),
                                    .tool_name = "read",
                                    .content = payload,
                                    .timestamp_ms = 12 + i});
    }
    push("cmp1", CompactionBoundaryRecord{.summary = "summary-handoff",
                                          .compacted_record_count = 211,
                                          .first_kept_record_id = first_kept,
                                          .kept_record_count = 6,
                                          .tokens_before = 80000});
    const ContextHandoffRecord post_handoff{
        .handoff_id = std::nullopt,
        .context = "Post-compaction handoff.",
        .messages = {{.role = "user", .text = "Follow-up imported context"}},
        .timestamp_ms = 900,
    };
    push("h_post", post_handoff);
    WriteFile(path, body);

    auto rt = ModelRuntime::CreateMock({});
    auto loaded = OpenDurableSession(loop, rt, pipe,
                                     SessionOpenSpec::Open(path, sdir.path()),
                                     {.model = "mock-model"});
    const auto lazy_snap = loaded->Snapshot();
    CHECK(lazy_snap.has_deferred_prefix);
    CHECK(lazy_snap.unsupported_record_count == 0U);
    const auto* post_rec = FindRecord<ContextHandoffRecord>(
        lazy_snap, [](const ContextHandoffRecord& r) {
          return !r.handoff_id.has_value();
        });
    REQUIRE(post_rec != nullptr);
    CHECK(std::get<ContextHandoffRecord>(*post_rec->record) == post_handoff);

    REQUIRE(loaded->EnsureFullHistoryLoaded().has_value());
    const auto full_snap = loaded->Snapshot();
    CHECK_FALSE(full_snap.has_deferred_prefix);
    CHECK(full_snap.unsupported_record_count == 0U);
    const auto* pre_rec = FindRecord<ContextHandoffRecord>(
        full_snap, [](const ContextHandoffRecord& r) {
          return r.handoff_id == std::optional<std::string>{"handoff-pre-1"};
        });
    REQUIRE(pre_rec != nullptr);
    CHECK(std::get<ContextHandoffRecord>(*pre_rec->record) == pre_handoff);
  }
}
