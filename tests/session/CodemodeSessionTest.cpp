#include "TestDsl.hpp"

#include "pike/tools/CodemodeDetailsWire.hpp"

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

}  // namespace

TEST_CASE("SessionCoordinator: Interrupt during Script Execution aborts") {
  SessionHarness h{
      {},
      "s-cm-abort",
      {.model = "mock-model"},
      {.bash = {.termination_grace = 150ms, .interrupt_settle_wait = 300ms}}};
  const std::string pf = h.workspace.Path() + "/session_abort_nested.pid";
  const std::string code =
      "await "
      "tools.write({path:'written_before_abort.txt',content:'side-effect-kept'}"
      ");"
      "text('partial-session-output');console.log('partial-session-log');"
      "await tools.bash({command:\"echo $$ > '" +
      pf + "'; exec sleep 30\"});";
  auto rt = ModelRuntime::CreateMock(
      {.turns = {ToolTurn({CodemodeCall("cm_abort_1", code)})}});
  auto owned = OpenInMemorySession(h.loop, rt, h.pipeline, "s-cm-abort2",
                                   {.model = "mock-model"});
  auto& c = *owned;
  const OpId done = h.loop.CreateOp();
  std::optional<RunFinished> fin;
  StreamRecorder rec{
      c, [&](const ReadModelEvent& ev) {
        if (const auto* p = std::get_if<ReadModelPatch>(&ev))
          if (const auto* rf = std::get_if<RunFinished>(&p->payload)) {
            fin = *rf;
            h.loop.Complete(done);
          }
      }};
  REQUIRE(c.Submit(SubmitPrompt{"run codemode"}).has_value());
  pid_t npid = 0;
  const auto dl = EventLoop::Now() + 5s;
  std::function<void()> poll;
  poll = [&] {
    if (fin) return;
    npid = ReadPidFile(pf).value_or(0);
    if (npid > 0 || EventLoop::Now() >= dl) {
      CHECK(c.Submit(InterruptRun{}).has_value());
      return;
    }
    (void)h.loop.ScheduleTimerAfter(10ms, poll);
  };
  (void)h.loop.ScheduleTimerAfter(10ms, poll);
  REQUIRE(h.loop.RunUntil(done, EventLoop::Now() + 10s).has_value());
  rec.Reset();

  REQUIRE(fin.has_value());
  CHECK(fin->outcome == RunOutcome::kAborted);
  CHECK(c.Snapshot().last_outcome == RunOutcome::kAborted);
  CHECK(c.Snapshot().active_tools.empty());
  CHECK(CountPatches<ToolProgressUpdated>(rec.Captured().patches) >= 1U);
  REQUIRE(rec.Captured().saw_base);
  VerifyPatchesMatchSnapshot(rec, c.Snapshot());
  REQUIRE(npid > 0);
  CHECK_FALSE(IsPidAlive(npid));
  CHECK(ReadFile(h.workspace.Path() + "/written_before_abort.txt") ==
        "side-effect-kept");
  const auto* cm = FindToolRecord(c.Snapshot(), "cm_abort_1");
  REQUIRE(cm != nullptr);
  CAPTURE(cm->content);
  CHECK_FALSE(cm->success);
  CHECK(cm->error_code == "Cancelled");
  CHECK(cm->content.find("Error[") == std::string::npos);
  CheckContainsAll(
      cm->content,
      {"[codemode aborted", "partial-session-output", "partial-session-log",
       "side effects are not undone", "write", "bash"});
  CHECK(cm->details_json.find("partial-session-output") == std::string::npos);
  const auto det = ParseJson(cm->details_json);
  CHECK(det.GetString("script_stop") == "aborted");
  CHECK(det.GetUint64("nested_calls_total") == 2U);
  CHECK(det.GetUint64("nested_calls_ok") == 1U);
  CHECK(det.GetUint64("nested_calls_cancelled") == 1U);
  CHECK(FindRecord<AssistantTurnRecord>(
            c.Snapshot(), [](const auto&) { return true; }) != nullptr);
}

TEST_CASE("SessionCoordinator: Script Execution OOM framing and spill") {
  SessionHarness h{
      {.turns = {ToolTurn({CodemodeCall("cm_oom",
                                        "text('before-session-oom');const "
                                        "b=new Uint8Array(16*1024*1024);")}),
                 ToolTurn({CodemodeCall(
                     "cm_big",
                     "const o=[];for(let "
                     "i=1;i<=2500;++i)o.push('SESS-LINE-'+String(i).padStart(4,"
                     "'0'));return o.join('\\n');")}),
                 TextTurn("recovered-and-spilled")}},
      "s-cm-spill-session",
      {.model = "mock-model"},
      {.codemode = {.memory_limit_bytes = std::uint64_t{4} * 1024U * 1024U}}};
  REQUIRE(h.Prompt("test codemode").has_value());
  CHECK(LastAssistantText(h.Snapshot()) == "recovered-and-spilled");
  const auto *oom = h.FindTool("cm_oom"), *big = h.FindTool("cm_big");
  REQUIRE(oom != nullptr);
  REQUIRE(big != nullptr);
  CHECK_FALSE(oom->success);
  CHECK(oom->content.find("Error[") == std::string::npos);
  CheckContainsAll(oom->content,
                   {"[codemode memory_limit", "before-session-oom"});
  CHECK(ParseJson(oom->details_json).GetString("script_stop") ==
        "memory_limit");

  CHECK(big->success);
  CheckContainsAll(big->spilled_output_path,
                   {"s-cm-spill-session", "cm_big.log"});
  CheckContainsAll(big->content, {"SESS-LINE-0001", "SESS-LINE-2500"});
  CHECK(big->content.find("SESS-LINE-0500") == std::string::npos);
  CHECK(big->details_json.find("SESS-LINE-0001") == std::string::npos);
  const auto bd = ParseJson(big->details_json);
  CHECK(bd.GetString("script_stop") == "completed");
  CHECK(bd.GetBool("truncated") == true);
  CHECK(bd.GetString("spill_path") == big->spilled_output_path);
  CHECK(bd.GetUint64("total_lines") == 2500U);

  const auto rd = ExecuteBatchSync(
      h.loop, h.pipeline,
      std::vector<ToolCallRequest>{
          {.id = "rd_sess_spill",
           .name = "read",
           .arguments = MakeReadArgs(big->spilled_output_path, 500, 3)}},
      5s);
  REQUIRE(rd.size() == 1U);
  CHECK(rd[0].success);
  CheckContainsAll(rd[0].content, {"SESS-LINE-0500", "SESS-LINE-0502"});
}

TEST_CASE("SessionCoordinator: live Script Execution progress, zero orphans") {
  const std::string code =
      "const b=await tools.read({path:'secret_input.txt'});"
      "const s=await tools.bash({command:'cat secret_input.txt'});"
      "await tools.write({path:'out_flag.txt',content:'ok'});"
      "return 'SCRIPT_OUTPUT_MARKER|'+b.trim()+'|'+s.output.trim();";
  SessionHarness h{{.turns = {ToolTurn({CodemodeCall("cm_live_1", code)}),
                              TextTurn("done-live-progress")}},
                   "s-cm-live"};
  WriteFile(h.workspace.Path() + "/secret_input.txt",
            "SECRET_FILE_BODY_FROM_DISK");
  std::vector<std::string> started;
  std::vector<ToolProgressUpdated> upd;
  ReadModelBase rep{};
  bool saw_proj = false, saw_nested = false;
  StreamRecorder rec{
      h.coordinator, [&](const ReadModelEvent& ev) {
        if (const auto* b = std::get_if<ReadModelBase>(&ev)) {
          rep = *b;
          return;
        }
        const auto& p = std::get<ReadModelPatch>(ev);
        rep = ApplyReadModelPatch(rep, p);
        for (const auto& a : rep.active_tools)
          if (a.tool_name != "codemode") saw_nested = true;
        if (const auto* ts = std::get_if<ToolStarted>(&p.payload))
          started.push_back(ts->tool.tool_name);
        else if (const auto* tp =
                     std::get_if<ToolProgressUpdated>(&p.payload)) {
          upd.push_back(*tp);
          if (rep.active_tools.size() == 1U &&
              rep.active_tools[0].tool_call_id == "cm_live_1" &&
              rep.active_tools[0].progress_json == tp->progress_json)
            saw_proj = true;
        }
      }};
  REQUIRE(h.Prompt("run live progress").has_value());
  rec.Reset();
  REQUIRE(rec.Captured().saw_base);
  CHECK_FALSE(saw_nested);
  CHECK(started == std::vector<std::string>{"codemode"});
  REQUIRE(upd.size() >= 2U);
  CHECK(saw_proj);
  for (const auto& tp : upd) {
    CAPTURE(tp.progress_json);
    CHECK(tp.tool_call_id == "cm_live_1");
    CheckContainsNone(tp.progress_json,
                      {"SECRET_FILE_BODY_FROM_DISK", "SCRIPT_OUTPUT_MARKER"});
    CHECK(ParseCodemodeProgressJson(tp.progress_json).nested_calls_total >= 1U);
  }
  const auto last = ParseCodemodeProgressJson(upd.back().progress_json);
  CHECK(last.nested_calls_total == 3U);
  CHECK(last.nested_calls_running == 0U);
  CHECK(last.nested_calls_ok == 3U);
  REQUIRE(last.calls.size() == 3U);
  CHECK(last.calls[0].name == "read");
  CHECK(last.calls[1].name == "bash");
  CHECK(last.calls[2].name == "write");
  VerifyPatchesMatchSnapshot(rec, h.Snapshot());
  CHECK(h.Snapshot().active_tools.empty());
  CHECK(LastAssistantText(h.Snapshot()) == "done-live-progress");

  const auto* cm = h.FindTool("cm_live_1");
  REQUIRE(cm != nullptr);
  CheckContainsNone(cm->details_json,
                    {"SECRET_FILE_BODY_FROM_DISK", "SCRIPT_OUTPUT_MARKER"});
  const auto det = ParseCodemodeDetailsJson(cm->details_json);
  CHECK(det.script_stop == "completed");
  CHECK(det.nested_calls_total == 3U);
  CHECK(det.nested_calls_ok == 3U);
  REQUIRE(det.calls.size() == 3U);
  CHECK(det.calls[0].name == "read");
  CHECK(det.calls[1].name == "bash");
  CHECK(det.calls[2].name == "write");
}

TEST_CASE(
    "SessionCoordinator: codemode Freeform grammar persists across JSONL "
    "resume and hashes into prefix routing key") {
  EventLoop loop;
  HttpClient http = HttpClient::CreateUntraced(loop);
  TempDir ws;
  TempSessionDir sess_dir;
  std::vector<std::string> recorded_bodies;
  std::size_t turn_idx = 0U;

  testing::LoopbackHttpServer srv(
      loop, [&](std::string_view raw) -> testing::HttpResponseScript {
        auto p = testing::ParseRecordedRequest(raw);
        recorded_bodies.push_back(p.body);
        const std::size_t idx = turn_idx++;
        if (idx == 0U) {
          return sse::StreamBuilder{}
              .Data(
                  R"({"type":"response.output_item.added","output_index":0,"item":{"type":"custom_tool_call","id":"ctc_e2e","call_id":"call_e2e_1","name":"codemode","input":""}})")
              .Data(
                  R"({"type":"response.custom_tool_call_input.delta","output_index":0,"item_id":"ctc_e2e","delta":"// @options: {\"timeout_ms\": 5000}\nreturn 21 * 2;"})")
              .Data(
                  R"({"type":"response.output_item.done","output_index":0,"item":{"type":"custom_tool_call","id":"ctc_e2e","call_id":"call_e2e_1","name":"codemode","input":"// @options: {\"timeout_ms\": 5000}\nreturn 21 * 2;"}})")
              .ResponsesCompleted()
              .Response();
        }
        return sse::StreamBuilder{}
            .ResponsesTextDelta(idx == 1U ? "done-turn-1" : "done-turn-2")
            .ResponsesCompleted()
            .Response();
      });
  REQUIRE(srv.ok());

  RuntimeConfig rt_cfg;
  rt_cfg.providers["oai"] = {
      .protocol = ProviderProtocol::kOpenAiResponses,
      .base_url = srv.BaseUrl(),
      .api_key = "sk-oai",
  };
  ModelRuntime rt = ModelRuntime::FromConfig(http, std::move(rt_cfg));

  ToolPipeline pipeline{
      loop,
      {.workspace_root = ws.Path(),
       .selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};
  const auto cm_schema = FindToolSchema(pipeline, "codemode");
  REQUIRE(cm_schema.has_value());
  REQUIRE(cm_schema->openai_lark_grammar.has_value());

  // Turn 1 in a durable JSONL session.
  std::string turn1_cache_key;
  {
    auto coord =
        OpenDurableSession(loop, rt, pipeline,
                           SessionOpenSpec::New("cm-freeform", sess_dir.path()),
                           {.model = "oai/gpt-5.2-codex", .provider = "oai"});
    REQUIRE(PromptSync(loop, *coord, "compute 21*2").has_value());
    CHECK(LastAssistantText(coord->Snapshot()) == "done-turn-1");
    const auto* tr = FindToolRecord(coord->Snapshot(), "call_e2e_1");
    REQUIRE(tr != nullptr);
    CHECK(tr->success);
    CheckHas(tr->content, "42");
  }
  REQUIRE(recorded_bodies.size() == 2U);
  const auto req0 = ParseJson(recorded_bodies[0]);
  const auto req1 = ParseJson(recorded_bodies[1]);
  turn1_cache_key =
      std::string{req0.GetString("prompt_cache_key").value_or("")};
  CHECK_FALSE(turn1_cache_key.empty());
  CHECK(req1.GetString("prompt_cache_key") == turn1_cache_key);

  // Resume session from JSONL and verify frozen ToolSchema grammar survives
  // reload and turn 2 still serializes codemode as custom tool + replays
  // custom_tool_call(_output).
  {
    auto resumed = OpenDurableSession(
        loop, rt, pipeline, SessionOpenSpec::Continue(sess_dir.path()),
        {.model = "oai/gpt-5.2-codex", .provider = "oai"});
    const auto* gen_entry = FindRecord<SessionGenesisRecord>(
        resumed->Snapshot(), [](const auto&) { return true; });
    REQUIRE(gen_entry != nullptr);
    REQUIRE(gen_entry->record != nullptr);
    const auto& gen = std::get<SessionGenesisRecord>(*gen_entry->record);
    const auto it =
        std::ranges::find(gen.frozen_tools, "codemode", &ToolSchema::name);
    REQUIRE(it != gen.frozen_tools.end());
    REQUIRE(it->openai_lark_grammar.has_value());
    CHECK(*it->openai_lark_grammar == *cm_schema->openai_lark_grammar);

    REQUIRE(PromptSync(loop, *resumed, "follow up").has_value());
    CHECK(LastAssistantText(resumed->Snapshot()) == "done-turn-2");
  }
  REQUIRE(recorded_bodies.size() == 3U);
  const auto req2 = ParseJson(recorded_bodies[2]);
  CHECK(req2.GetString("prompt_cache_key") == turn1_cache_key);
  const auto* tools_arr = req2.GetArray("tools");
  REQUIRE(tools_arr != nullptr);
  bool found_custom_codemode = false;
  for (const auto& t : *tools_arr) {
    if (t.GetString("name") == "codemode") {
      found_custom_codemode = true;
      CHECK(t.GetString("type") == "custom");
      CHECK(JsonPath(t, "format").GetString("syntax") == "lark");
    }
  }
  CHECK(found_custom_codemode);
  const auto* in_arr = req2.GetArray("input");
  REQUIRE(in_arr != nullptr);
  bool saw_custom_call = false;
  bool saw_custom_out = false;
  for (const auto& item : *in_arr) {
    if (item.GetString("type") == "custom_tool_call" &&
        item.GetString("call_id") == "call_e2e_1") {
      saw_custom_call = true;
      CHECK(item.GetString("input") ==
            "// @options: {\"timeout_ms\": 5000}\nreturn 21 * 2;");
    }
    if (item.GetString("type") == "custom_tool_call_output" &&
        item.GetString("call_id") == "call_e2e_1") {
      saw_custom_out = true;
      CheckHas(item.GetString("output").value_or(""), "42");
    }
  }
  CHECK(saw_custom_call);
  CHECK(saw_custom_out);

  // Prefix routing key changes when a ToolSchema carries openai_lark_grammar
  // vs omitting it.
  ToolPipeline pipe_no_gram{loop, {.workspace_root = ws.Path()}};
  ToolPipeline pipe_with_gram{loop, {.workspace_root = ws.Path()}};
  DynamicTool base_tool = MakeStaticDynamicTool("custom_dsl", "ok");
  DynamicTool gram_tool = base_tool;
  gram_tool.schema.openai_lark_grammar = "start: /[a-z]+/\n";
  REQUIRE(pipe_no_gram.RegisterTool(base_tool).has_value());
  REQUIRE(pipe_with_gram.RegisterTool(gram_tool).has_value());

  auto mock =
      ModelRuntime::CreateMock({.turns = {TextTurn("ok-a"), TextTurn("ok-b")}});
  auto sa = OpenInMemorySession(loop, mock, pipe_no_gram, "rk-no-gram",
                                {.model = "mock-model"});
  auto sb = OpenInMemorySession(loop, mock, pipe_with_gram, "rk-with-gram",
                                {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *sa, "hi").has_value());
  REQUIRE(PromptSync(loop, *sb, "hi").has_value());
  const auto mreqs = mock.Inference().RecordedRequests();
  REQUIRE(mreqs.size() == 2U);
  CHECK_FALSE(mreqs[0].cache.routing_key.empty());
  CHECK_FALSE(mreqs[1].cache.routing_key.empty());
  CHECK(mreqs[0].cache.routing_key != mreqs[1].cache.routing_key);
}
