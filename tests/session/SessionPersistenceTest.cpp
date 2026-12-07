#include "TestDsl.hpp"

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

TEST_CASE("JSONL codec: all 14 variants, v1 IDs, parent remap, export/clone") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};

  SUBCASE("all 14 ConversationRecord variants and Writer helpers") {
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
        "compacted summary", 4, "r5", 2, 12345, u, R"({"mode":"auto"})", gen};
    const std::vector<std::pair<std::string, ConversationRecord>> entries{
        {"r1", gen},
        {"r2", RuntimeContextDeltaRecord{"tool_activation",
                                         "activated mcp tool",
                                         {ts},
                                         1700000002000,
                                         {"legacy_tool"},
                                         R"({"source":"mcp"})"}},
        {"r3", up},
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
                        ToolUseBlock{"tc1", "read", R"({"path":"a.txt"})"}}}},
        {"r5", ToolExecutionRecord{"tc1",
                                   "read",
                                   R"({"path":"a.txt"})",
                                   false,
                                   "file output",
                                   {TextBlock{"file output"},
                                    ImageBlock{"BBBB", "image/jpeg"}},
                                   "kIoError",
                                   "read failed",
                                   R"({"lines":10})",
                                   "/tmp/spill.log",
                                   4096,
                                   1700000005000}},
        {"r6", UserBashRecord{"echo hi", "hi\n", 2, false, false, true,
                              "/tmp/bash.log", true, 1700000006000}},
        {"r7", mc},
        {"r8", ThinkingLevelChangeRecord{"medium"}},
        {"r9", UsageRecord{"compaction", "openai", "gpt-5", u, "auto"}},
        {"r10", BranchSummaryRecord{"branch notes", "branch-a", "r6",
                                    R"({"kept":3})", u}},
        {"r11", cmp},
        {"r12", LabelRecord{"r3", "checkpoint"}},
        {"r13", SessionInfoRecord{"full-roundtrip"}},
        {"r14", CodemodeStoreRecord{.writes =
                                        {
                                            {"cursor", R"({"page":2})"},
                                            {"explicit_null", "null"},
                                            {"deleted_key", std::nullopt},
                                        }}},
        {"r15", custom},
    };
    std::string body =
        EncodeSessionHeaderJson("sess-all", "2026-01-01T00:00:00.000Z",
                                ws.Path(), "parent.jsonl") +
        "\n";
    std::string prev;
    for (const auto& [id, rec] : entries) {
      const std::string line =
          EncodeSessionEntryJson(id, prev, "2026-01-01T00:00:01.000Z", rec);
      if (id == "r4")
        CheckContainsAll(
            line, {R"("stopReason":"toolUse")", R"("api":"anthropic-messages")",
                   R"("totalFromProvider":true)"});
      body += line + "\n";
      prev = id;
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
    REQUIRE(snap.records.size() == entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
      CAPTURE(i);
      CAPTURE(entries[i].first);
      CHECK(snap.records[i].id == entries[i].first);
      if (i + 1U == entries.size()) {
        const auto& actual =
            std::get<CustomMessageRecord>(*snap.records[i].record);
        CHECK(actual.custom_type == custom.custom_type);
        CHECK(actual.text == custom.text);
        CHECK(actual.display == custom.display);
        CHECK(actual.details_json == custom.details_json);
        CHECK(actual.timestamp_ms == custom.timestamp_ms);
        CHECK(actual.content_blocks == custom.content_blocks);
      }
      CHECK(*snap.records[i].record == entries[i].second);
    }
    REQUIRE(snap.labels.size() == 1);
    CHECK(snap.labels[0].target_id == "r3");
    CHECK(snap.labels[0].label == "checkpoint");

    CHECK(EncodeSessionMessageJson(gen, 100).has_value());
    CHECK(EncodeSessionMessageJson(up, 100).has_value());
    CHECK(EncodeSessionMessageJson(custom, 100).has_value());
    CHECK(EncodeSessionMessageJson(cmp, 100).has_value());
    CHECK_FALSE(EncodeSessionMessageJson(mc, 100).has_value());

    json::Writer w1, w2, w3, w4, w5, w6, w7;
    WriteTokenUsageJson(w1, TokenUsage{.input = 7}, false);
    CHECK(w1.Finish().find("\"cost\"") == std::string::npos);
    WriteTokenUsageJson(w2, TokenUsage{.input = 7}, true);
    CHECK(w2.Finish().find("\"cost\":{") != std::string::npos);
    CHECK(w2.Finish().find("\"source\":\"unknown\"") != std::string::npos);
    json::Writer estimated_writer;
    WriteTokenUsageJson(
        estimated_writer,
        TokenUsage{.cost =
                       TokenCost{.total = 0.25, .total_from_provider = false}},
        true);
    CHECK(estimated_writer.Finish().find("\"source\":\"estimated\"") !=
          std::string::npos);
    json::Writer provider_writer;
    WriteTokenUsageJson(provider_writer, TokenUsage{.cost = u.cost}, true);
    CheckContainsAll(provider_writer.Finish(),
                     {R"("source":"provider")", R"("totalFromProvider":true)"});
    WriteContentBlocksJson(w3, up.content_blocks, false);
    CHECK(w3.Finish().find("textSignature") == std::string::npos);
    WriteToolCallBlockJson(w4, "tc1", "read", R"({"path":"a.txt"})", "thsig",
                           "fs");
    CheckContainsAll(w4.Finish(),
                     {R"("type":"toolCall")", R"("thoughtSignature":"thsig")"});
    WriteSessionEntryJson(w5, "r3", "r2", "2026-01-01T00:00:01.000Z", up);
    CHECK(w5.Finish() ==
          EncodeSessionEntryJson("r3", "r2", "2026-01-01T00:00:01.000Z", up));
    CHECK(WriteSessionMessageJson(w6, up, 100));
    CHECK(w6.Finish() == *EncodeSessionMessageJson(up, 100));
    CHECK_FALSE(WriteSessionMessageJson(w7, mc, 100));
  }

  SUBCASE("Pi custom messages larger than 64 KiB join resumed model context") {
    CreateDirectories(sdir.path());
    const std::string jsonl = sdir.path() + "/large-custom-message.jsonl";
    const std::string custom_text(70U * 1024U, 'x');
    json::Writer custom;
    custom.BeginObject();
    custom.Field("type", "custom_message");
    custom.Field("id", "custom-large");
    custom.Field("parentId", "");
    custom.Field("timestamp", "2026-01-01T00:00:01.000Z");
    custom.Field("customType", "extension-update");
    custom.Field("content", custom_text);
    custom.Field("display", false);
    custom.EndObject();
    WriteFile(jsonl,
              EncodeSessionHeaderJson("large-custom",
                                      "2026-01-01T00:00:00.000Z", ws.Path()) +
                  "\n" + custom.Finish() + "\n");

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

  SUBCASE("v1 header IDs, unknown parent remap, and export/clone") {
    CreateDirectories(sdir.path());
    const std::string v1 = sdir.path() + "/v1-remap.jsonl";
    WriteFile(
        v1,
        R"({"type":"session","version":1,"id":"legacy-v1","timestamp":"2026-01-01T00:00:00.000Z","cwd":")" +
            ws.Path() +
            "\"}\n"
            R"({"type":"message","timestamp":"2026-01-01T00:00:01.000Z","message":{"role":"user","content":"first"}})"
            "\nnot valid json at all\n"
            R"({"type":"unknown_future_type","id":"skip-1","parentId":"","timestamp":"2026-01-01T00:00:02.000Z"})"
            "\n"
            R"({"type":"message","id":"child-1","parentId":"skip-1","timestamp":"2026-01-01T00:00:03.000Z","message":{"role":"user","content":"second"}})"
            "\n");
    {
      auto rt = ModelRuntime::CreateMock({});
      auto c = OpenDurableSession(loop, rt, pipe,
                                  SessionOpenSpec::Open(v1, sdir.path()),
                                  {.model = "mock-model"});
      const auto& recs = c->Snapshot().records;
      REQUIRE(recs.size() == 2);
      CHECK(c->Snapshot().unsupported_record_count == 1U);
      CHECK_FALSE(recs[0].id.empty());
      CHECK(recs[0].parent_id.empty());
      CHECK(recs[1].id == "child-1");
      CHECK(recs[1].parent_id.empty());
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
    auto rt2 = ModelRuntime::CreateMock({});
    CHECK(OpenDurableSession(
              loop, rt2, pipe,
              SessionOpenSpec::Open(c->Snapshot().session_locator, sdir.path()),
              {.model = "mock-model"})
              ->Snapshot()
              .active_cursor == leaf);

    const std::string custom_file = sdir.path() + "/custom-skip-fast.jsonl";
    const std::string big_payload(4096U, 'z');
    WriteFile(
        custom_file,
        R"({"type":"session","version":3,"id":"custom-fast","timestamp":"2026-01-01T00:00:00.000Z","cwd":")" +
            ws.Path() + "\"}\n" +
            R"({"type":"message","id":"m1","parentId":"","timestamp":"2026-01-01T00:00:01.000Z","message":{"role":"user","content":"hello fast"}})"
            "\n" +
            R"({"type":"custom","customType":"blob","data":{"big":")" +
            big_payload +
            R"("},"id":"c1","parentId":"m1","timestamp":"2026-01-01T00:00:02.000Z"})"
            "\n" +
            R"({"type":"message","id":"m2","parentId":"c1","timestamp":"2026-01-01T00:00:03.000Z","message":{"role":"assistant","content":[{"type":"text","text":"world fast"}]}})"
            "\n" +
            R"({"type":"session_info","id":"s1","parentId":"m2","timestamp":"2026-01-01T00:00:04.000Z","name":"fast-titled"})"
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
                RuntimeContextDeltaRecord{
                    "skill", "off-branch delta", {}, 1700000000000}) +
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
    push("rcd1", RuntimeContextDeltaRecord{
                     "skill", "post-compaction delta", {}, 1700000090000});
    // Off-lineage rename recorded later in file order must still win while
    // keeping a_after as the active branch leaf.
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
    CHECK(lazy_snap.session_name == "lazy-title");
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
    CHECK(full_snap.session_name == "lazy-title");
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
