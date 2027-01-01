#include "TestDsl.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Json.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tool_effect_test {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;

std::optional<pike::json::Value> FindPersistedToolResult(
    std::string_view jsonl, std::string_view tool_call_id) {
  std::size_t pos = 0;
  while (pos < jsonl.size()) {
    const std::size_t nl = jsonl.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? jsonl.substr(pos)
                                      : jsonl.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? jsonl.size() : nl + 1U;
    if (line.empty()) continue;
    auto parsed = pike::json::Parse(line);
    if (!parsed.has_value()) continue;
    if (parsed->GetString("type") == "tool_result" &&
        parsed->GetString("tool_call_id") == tool_call_id) {
      return std::move(*parsed);
    }
  }
  return std::nullopt;
}

const ModelMessage* FindToolMessage(const InferenceRequest& req,
                                    std::string_view call_id) {
  for (const ModelMessage& m : req.messages) {
    if (m.role == MessageRole::kTool && m.tool_call_id == call_id) {
      return &m;
    }
  }
  return nullptr;
}

TEST_CASE(
    "Tool effect: ToolPipeline classifies outcomes from execution state, never "
    "from message text") {
  SUBCASE("not_started: validation, policy deny, decline, skip, spawn fail") {
    ToolHarness h{{.bash = {.shell_path = "/nonexistent/pike-missing-shell"}}};
    // Validation failure (unknown tool and invalid arguments).
    const auto unknown = h.Call("no_such_tool", "{}", "c_unk");
    CHECK_FALSE(unknown.success);
    CHECK(unknown.effect == ToolEffect::kNotStarted);

    const auto bad_args = h.Call("read", "{}", "c_bad");
    CHECK_FALSE(bad_args.success);
    CHECK(bad_args.effect == ToolEffect::kNotStarted);

    // Bash spawn failure (child never started).
    const auto spawn_fail =
        h.Bash(R"({"command":"echo never-runs"})", "c_spawn");
    CHECK_FALSE(spawn_fail.success);
    CHECK(spawn_fail.effect == ToolEffect::kNotStarted);

    // Policy deny.
    ExecutionPolicy deny_bash{};
    deny_bash.bash = PolicyDisposition::kDeny;
    h.pipeline.SetExecutionPolicy(deny_bash);
    const auto denied = h.Bash(R"({"command":"echo denied"})", "c_deny");
    CHECK_FALSE(denied.success);
    CHECK(denied.effect == ToolEffect::kNotStarted);

    // User decline + skipped sibling in same batch.
    ExecutionPolicy ask_bash{};
    ask_bash.bash = PolicyDisposition::kAsk;
    h.pipeline.SetExecutionPolicy(ask_bash);
    h.pipeline.SetApprovalHandler(
        [](ToolApprovalRequest,
           CancelToken) -> Task<Result<ToolApprovalDecision>> {
          co_return ToolApprovalDecision{
              .kind = ToolApprovalDecisionKind::kDecline,
              .feedback = "no",
          };
        });
    const auto batch = h.Batch({{"c_dec", "bash", R"({"command":"echo 1"})"},
                                {"c_skip", "bash", R"({"command":"echo 2"})"}});
    REQUIRE(batch.size() == 2U);
    CHECK(batch[0].effect == ToolEffect::kNotStarted);
    CHECK(batch[1].effect == ToolEffect::kNotStarted);
  }

  SUBCASE(
      "definitely_no_effect: read-only builtins and edit failing pre-write") {
    ToolHarness h{};
    h.Write("a.txt", "hello world\n");

    const auto r_ok = h.Call("read", R"({"path":"a.txt"})", "c_r1");
    CHECK(r_ok.success);
    CHECK(r_ok.effect == ToolEffect::kDefinitelyNoEffect);
    CHECK(r_ok.content == "hello world\n");

    const auto r_miss = h.Call("read", R"({"path":"missing.txt"})", "c_r2");
    CHECK_FALSE(r_miss.success);
    CHECK(r_miss.effect == ToolEffect::kDefinitelyNoEffect);

    const auto find_ok = h.Call("find", R"({"pattern":"*.txt"})", "c_find");
    CHECK(find_ok.success);
    CHECK(find_ok.effect == ToolEffect::kDefinitelyNoEffect);

    const auto edit_miss = h.Call(
        "edit", R"({"path":"a.txt","old_text":"not-present","new_text":"x"})",
        "c_em");
    CHECK_FALSE(edit_miss.success);
    CHECK(edit_miss.effect == ToolEffect::kDefinitelyNoEffect);
    CHECK(h.ReadDisk("a.txt") == "hello world\n");
  }

  SUBCASE("took_effect: write, edit, bash exit 0") {
    ToolHarness h{};
    const auto w =
        h.Call("write", R"({"path":"out.txt","content":"v1\n"})", "c_w");
    CHECK(w.success);
    CHECK(w.effect == ToolEffect::kTookEffect);
    CHECK(h.ReadDisk("out.txt") == "v1\n");

    const auto e = h.Call(
        "edit", R"({"path":"out.txt","old_text":"v1","new_text":"v2"})", "c_e");
    CHECK(e.success);
    CHECK(e.effect == ToolEffect::kTookEffect);
    CHECK(h.ReadDisk("out.txt") == "v2\n");

    const auto b_ok = h.Bash(R"({"command":"printf ok"})", "c_b0");
    CHECK(b_ok.success);
    CHECK(b_ok.effect == ToolEffect::kTookEffect);
    CHECK(b_ok.content == "ok");
  }

  SUBCASE("unknown: bash non-zero exit and dynamic error") {
    ToolHarness h{};
    const auto b_fail = h.Bash(R"({"command":"exit 1"})", "c_b1");
    CHECK_FALSE(b_fail.success);
    CHECK(b_fail.effect == ToolEffect::kUnknown);

    REQUIRE(h.pipeline
                .RegisterTool(DynamicTool{
                    .schema = {.name = "dyn_fail",
                               .description = "fails after starting",
                               .parameters_json = R"({"type":"object"})"},
                    .read_only = false,
                    .start =
                        [](const ToolCallRequest&,
                           DynamicTool::CompletionCallback cb) {
                          cb(Fail(ErrorCode::kIoError, "remote dropped"));
                          return AsyncOp{};
                        },
                })
                .has_value());
    const auto d_fail = h.Call("dyn_fail", "{}", "c_df");
    CHECK_FALSE(d_fail.success);
    CHECK(d_fail.effect == ToolEffect::kUnknown);
  }

  SUBCASE("never derived from message text") {
    ToolHarness h{};
    REQUIRE(h.pipeline
                .RegisterTool(DynamicTool{
                    .schema = {.name = "dyn_mut_misleading",
                               .description = "succeeds with misleading text",
                               .parameters_json = R"({"type":"object"})"},
                    .read_only = false,
                    .start =
                        [](const ToolCallRequest&,
                           DynamicTool::CompletionCallback cb) {
                          cb(DynamicToolResult{
                              .content = "Command aborted",
                              .is_error = false,
                          });
                          return AsyncOp{};
                        },
                })
                .has_value());
    REQUIRE(h.pipeline
                .RegisterTool(DynamicTool{
                    .schema = {.name = "dyn_ro_misleading",
                               .description = "read-only with write-like text",
                               .parameters_json = R"({"type":"object"})"},
                    .read_only = true,
                    .start =
                        [](const ToolCallRequest&,
                           DynamicTool::CompletionCallback cb) {
                          cb(DynamicToolResult{
                              .content = "wrote 999 bytes to /etc/passwd",
                              .is_error = false,
                          });
                          return AsyncOp{};
                        },
                })
                .has_value());

    const auto m = h.Call("dyn_mut_misleading", "{}", "c_mm");
    CHECK(m.success);
    CHECK(m.content == "Command aborted");
    CHECK(m.effect == ToolEffect::kTookEffect);

    const auto r = h.Call("dyn_ro_misleading", "{}", "c_mr");
    CHECK(r.success);
    CHECK(r.content == "wrote 999 bytes to /etc/passwd");
    CHECK(r.effect == ToolEffect::kDefinitelyNoEffect);
  }

  SUBCASE("codemode aggregates nested effects and script store writes") {
    ToolHarness h{};
    h.Write("in.txt", "abc\n");

    const auto cm_ro = h.Call(
        "codemode",
        R"({"code":"const s = await tools.read({path: 'in.txt'}); return s;"})",
        "c_cm_ro");
    CHECK(cm_ro.success);
    CHECK(cm_ro.effect == ToolEffect::kDefinitelyNoEffect);

    const auto cm_write = h.Call(
        "codemode",
        R"({"code":"await tools.write({path: 'cm.txt', content: 'hi'}); return 'ok';"})",
        "c_cm_w");
    CHECK(cm_write.success);
    CHECK(cm_write.effect == ToolEffect::kTookEffect);
    CHECK(h.ReadDisk("cm.txt") == "hi");

    const auto cm_unk = h.Call(
        "codemode",
        R"({"code":"await tools.bash({command: 'exit 2'}); return 'done';"})",
        "c_cm_u");
    CHECK(cm_unk.success);
    CHECK(cm_unk.effect == ToolEffect::kUnknown);
  }
}

TEST_CASE(
    "Tool effect: truncated tool calls record not_started in history and next "
    "request") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  MockTurn truncated{
      .events = {
          MakeToolCall("c_trunc", "write",
                       R"({"path":"never.txt","content":"cut"})", 0),
          StreamFinished{.reason = FinishReason::kLength},
      }};
  auto models = ModelRuntime::CreateMock(
      {.turns = {std::move(truncated), TextTurn("recovered")}});
  auto c = OpenDurableSession(loop, models, pipe,
                              SessionOpenSpec::New("s-trunc-eff", sdir.path()),
                              {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *c, "write it").has_value());

  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(ws.Path() + "/never.txt", ec));

  const auto* tr = FindRecord<ToolExecutionRecord>(
      c->Snapshot(),
      [](const ToolExecutionRecord& r) { return r.tool_call_id == "c_trunc"; });
  REQUIRE(tr != nullptr);
  const auto& rec = std::get<ToolExecutionRecord>(*tr->record);
  CHECK_FALSE(rec.success);
  CHECK(rec.effect == ToolEffect::kNotStarted);

  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 2U);
  const ModelMessage* msg = FindToolMessage(reqs[1], "c_trunc");
  REQUIRE(msg != nullptr);
  CHECK(msg->tool_effect == std::optional<ToolEffect>{ToolEffect::kNotStarted});
  CHECK_FALSE(msg->content.contains("may have taken effect"));
}

TEST_CASE(
    "Tool effect: interrupted running command records unknown effect in "
    "history and next request") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  const std::string marker = ws.Path() + "/ran.txt";
  ToolPipeline pipe{
      loop,
      {.workspace_root = ws.Path(),
       .bash = {.termination_grace = 500ms, .interrupt_settle_wait = 150ms}}};
  auto models = ModelRuntime::CreateMock(
      {.turns = {ToolTurn({MakeToolCall(
                     "c_int_bash", "bash",
                     R"({"command":"trap '' TERM; touch ')" + marker +
                         R"('; echo started-running; exec sleep 60"})")}),
                 TextTurn("acknowledged")}});
  auto c = OpenDurableSession(loop, models, pipe,
                              SessionOpenSpec::New("s-effect-int", sdir.path()),
                              {.model = "mock-model"});
  std::string obs;
  bool interrupted = false;
  auto sub = OnPatch<ToolOutputDelta>(*c, [&](const auto& d) {
    if (d.tool_call_id != "c_int_bash") return;
    obs += d.text;
    if (!interrupted && obs.contains("started-running\n")) {
      interrupted = c->Submit(InterruptRun{}).has_value();
    }
  });
  const auto res = PromptSync(loop, *c, "run command");
  sub.Reset();
  REQUIRE(interrupted);
  CheckErr(res, ErrorCode::kCancelled);

  // Real filesystem evidence (L6 Q76): the command took effect before abort.
  std::error_code ec;
  CHECK(std::filesystem::exists(marker, ec));

  // History JSONL and ReadModel record typed effect == unknown and keep text.
  const auto* snap_rec = FindRecord<ToolExecutionRecord>(
      c->Snapshot(), [](const ToolExecutionRecord& r) {
        return r.tool_call_id == "c_int_bash";
      });
  REQUIRE(snap_rec != nullptr);
  const auto& tr = std::get<ToolExecutionRecord>(*snap_rec->record);
  CHECK(tr.effect == ToolEffect::kUnknown);
  CHECK(tr.content.ends_with("Command aborted"));

  const std::string locator = c->Snapshot().session_locator;
  const std::string jsonl = ReadFileToString(locator).value_or("");
  const auto rec = FindPersistedToolResult(jsonl, "c_int_bash");
  REQUIRE(rec.has_value());
  CHECK(rec->GetString("content").value_or("").ends_with("Command aborted"));
  CHECK(rec->GetString("effect") == std::optional<std::string_view>{"unknown"});

  // Next request must project the unknown outcome explicitly.
  REQUIRE(PromptSync(loop, *c, "what happened?").has_value());
  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 2U);
  const ModelMessage* tool_msg = FindToolMessage(reqs[1], "c_int_bash");
  REQUIRE(tool_msg != nullptr);
  CHECK(tool_msg->tool_effect ==
        std::optional<ToolEffect>{ToolEffect::kUnknown});
  CHECK(tool_msg->content.contains("Command aborted"));
  CHECK(tool_msg->content.contains("may have taken effect"));
  REQUIRE(PumpLoopFor(loop, 650ms).has_value());
}

TEST_CASE(
    "Tool effect: cancelled approval wait records not_started without "
    "claiming possible effect") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  const std::string marker = ws.Path() + "/never-ran.txt";
  ExecutionPolicy ask_bash{};
  ask_bash.bash = PolicyDisposition::kAsk;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  auto models = ModelRuntime::CreateMock(
      {.turns = {ToolTurn({MakeToolCall(
                     "c_wait_cancel", "bash",
                     R"({"command":"touch ')" + marker + R"('"})")}),
                 TextTurn("ok")}});
  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  cfg.execution_policy = ask_bash;
  auto c = OpenDurableSession(
      loop, models, pipe, SessionOpenSpec::New("s-wait-cancel", sdir.path()),
      std::move(cfg));
  bool cancelled = false;
  auto sub = OnPatch<InteractionOpened>(*c, [&](const auto& opened) {
    if (!cancelled) {
      cancelled =
          c
              ->Submit(ResolveInteraction{
                  .interaction_id = opened.interaction.interaction_id,
                  .resolution =
                      ToolApprovalResolution{
                          .decision = {.kind =
                                           ToolApprovalDecisionKind::kCancel}}})
              .has_value();
    }
  });
  const auto res = PromptSync(loop, *c, "try");
  sub.Reset();
  REQUIRE(cancelled);
  CheckErr(res, ErrorCode::kCancelled);

  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(marker, ec));

  const auto* snap_rec = FindRecord<ToolExecutionRecord>(
      c->Snapshot(), [](const ToolExecutionRecord& r) {
        return r.tool_call_id == "c_wait_cancel";
      });
  REQUIRE(snap_rec != nullptr);
  const auto& tr = std::get<ToolExecutionRecord>(*snap_rec->record);
  CHECK(tr.effect == ToolEffect::kNotStarted);

  REQUIRE(PromptSync(loop, *c, "next").has_value());
  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 2U);
  const ModelMessage* tool_msg = FindToolMessage(reqs[1], "c_wait_cancel");
  REQUIRE(tool_msg != nullptr);
  CHECK(tool_msg->tool_effect ==
        std::optional<ToolEffect>{ToolEffect::kNotStarted});
  CHECK_FALSE(tool_msg->content.contains("may have taken effect"));
}

TEST_CASE(
    "Tool effect: crash-missing tool result projects explicit unknown outcome "
    "in next request") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  WriteFile(ws.Path() + "/a.txt", "alpha\n");
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  std::string path;
  {
    auto models = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn(
                 {ToolCall{.id = "c1",
                           .name = "read",
                           .arguments = R"({"path":"a.txt"})"},
                  ToolCall{.id = "c2",
                           .name = "write",
                           .arguments = R"({"path":"b.txt","content":"hi"})"}}),
             TextTurn("done")}});
    auto c = OpenDurableSession(loop, models, pipe,
                                SessionOpenSpec::New("cut-effect", sdir.path()),
                                {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *c, "q1").has_value());
    path = c->Snapshot().session_locator;
  }
  // Truncate session before the second tool_result line to simulate SIGKILL.
  const std::string whole = ReadFileToString(path).value_or("");
  const std::size_t second = whole.find(R"("tool_call_id":"c2")");
  REQUIRE(second != std::string::npos);
  std::ofstream{path, std::ios::trunc}
      << whole.substr(0, whole.rfind('\n', second) + 1);

  auto models = ModelRuntime::CreateMock({.turns = {TextTurn("recovered")}});
  auto c = OpenDurableSession(loop, models, pipe,
                              SessionOpenSpec::Open(path, sdir.path()),
                              {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *c, "q2").has_value());
  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 1U);
  const ModelMessage* answered = FindToolMessage(reqs[0], "c1");
  REQUIRE(answered != nullptr);
  CHECK(answered->tool_effect ==
        std::optional<ToolEffect>{ToolEffect::kDefinitelyNoEffect});
  CHECK(answered->content == "alpha\n");

  const ModelMessage* missing = FindToolMessage(reqs[0], "c2");
  REQUIRE(missing != nullptr);
  CHECK(missing->tool_effect ==
        std::optional<ToolEffect>{ToolEffect::kUnknown});
  CHECK(missing->content != "No result provided");
  CHECK(missing->content.contains("unknown"));
  CHECK(missing->content.contains("may have taken effect"));
}

TEST_CASE(
    "Tool effect: persisted history missing or invalid effect defaults safely "
    "to unknown") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  const std::string path = sdir.path() + "/legacy-no-effect.jsonl";
  WriteFileWithParents(
      path,
      R"({"type":"session","version":4,"id":"s-legacy","timestamp":"2026-01-01T00:00:00.000Z","cwd":")" +
          ws.Path() +
          R"("})"
          "\n"
          R"({"type":"user","id":"r1","parent_id":null,"timestamp":"2026-01-01T00:00:01.000Z","turn_id":"t1","text":"hi","timestamp_ms":1000})"
          "\n"
          R"({"type":"assistant","id":"r2","parent_id":"r1","timestamp":"2026-01-01T00:00:02.000Z","turn_id":"t1","tool_calls":[{"id":"c_old_ok","name":"bash","arguments":"{\"command\":\"true\"}"},{"id":"c_bad_val","name":"bash","arguments":"{\"command\":\"false\"}"}],"provider":"mock","model":"mock-model","stop_reason":"tool_calls","timestamp_ms":2000})"
          "\n"
          R"json({"type":"tool_result","id":"r3","parent_id":"r2","timestamp":"2026-01-01T00:00:03.000Z","turn_id":"t1","tool_call_id":"c_old_ok","tool_name":"bash","arguments_json":"{\"command\":\"true\"}","success":true,"content":"(no output)","raw_byte_size":11,"timestamp_ms":3000})json"
          "\n"
          R"({"type":"tool_result","id":"r4","parent_id":"r3","timestamp":"2026-01-01T00:00:04.000Z","turn_id":"t1","tool_call_id":"c_bad_val","tool_name":"bash","arguments_json":"{\"command\":\"false\"}","success":false,"effect":"not_a_real_value","content":"Command exited with code 1","raw_byte_size":26,"timestamp_ms":4000})"
          "\n");

  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  auto models = ModelRuntime::CreateMock({.turns = {TextTurn("resumed")}});
  auto c = OpenDurableSession(loop, models, pipe,
                              SessionOpenSpec::Open(path, sdir.path()),
                              {.model = "mock-model"});

  const auto* r_ok = FindRecord<ToolExecutionRecord>(
      c->Snapshot(), [](const ToolExecutionRecord& r) {
        return r.tool_call_id == "c_old_ok";
      });
  const auto* r_bad = FindRecord<ToolExecutionRecord>(
      c->Snapshot(), [](const ToolExecutionRecord& r) {
        return r.tool_call_id == "c_bad_val";
      });
  REQUIRE(r_ok != nullptr);
  REQUIRE(r_bad != nullptr);
  CHECK(std::get<ToolExecutionRecord>(*r_ok->record).effect ==
        ToolEffect::kUnknown);
  CHECK(std::get<ToolExecutionRecord>(*r_ok->record).content == "(no output)");
  CHECK(std::get<ToolExecutionRecord>(*r_bad->record).effect ==
        ToolEffect::kUnknown);

  REQUIRE(PromptSync(loop, *c, "continue").has_value());
  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 1U);
  const ModelMessage* m_ok = FindToolMessage(reqs[0], "c_old_ok");
  const ModelMessage* m_bad = FindToolMessage(reqs[0], "c_bad_val");
  REQUIRE(m_ok != nullptr);
  REQUIRE(m_bad != nullptr);
  CHECK(m_ok->tool_effect == std::optional<ToolEffect>{ToolEffect::kUnknown});
  CHECK(m_ok->content == "(no output)");
  CHECK(m_bad->tool_effect == std::optional<ToolEffect>{ToolEffect::kUnknown});
  CHECK(m_bad->content.contains("may have taken effect"));
}

}  // namespace tool_effect_test
