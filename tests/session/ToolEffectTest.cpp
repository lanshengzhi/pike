#include "TestDsl.hpp"
#include "pike/session/SessionDirectory.hpp"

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
    "Tool effect: truncated tool calls record not_started in history and the "
    "next explicit request") {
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
  REQUIRE_FALSE(PromptSync(loop, *c, "write it").has_value());
  CHECK(models.Inference().RecordedRequests().size() == 1);
  CHECK_FALSE(c->Submit(ResumeRun{}).has_value());

  std::error_code ec;
  CHECK_FALSE(std::filesystem::exists(ws.Path() + "/never.txt", ec));

  const auto* tr = FindRecord<ToolExecutionRecord>(
      c->Snapshot(),
      [](const ToolExecutionRecord& r) { return r.tool_call_id == "c_trunc"; });
  REQUIRE(tr != nullptr);
  const auto& rec = std::get<ToolExecutionRecord>(*tr->record);
  CHECK_FALSE(rec.success);
  CHECK(rec.effect == ToolEffect::kNotStarted);

  REQUIRE(PromptSync(loop, *c, "continue").has_value());
  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 2U);
  const ModelMessage* msg = FindToolMessage(reqs[1], "c_trunc");
  REQUIRE(msg != nullptr);
  CHECK(msg->tool_effect == std::optional<ToolEffect>{ToolEffect::kNotStarted});
  CHECK_FALSE(msg->content.contains("may have taken effect"));
}

TEST_CASE(
    "Tool effect: interrupted running command records unknown effect across "
    "reopen and next request") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  const std::string marker = ws.Path() + "/ran.txt";
  ToolPipeline pipe{
      loop,
      {.workspace_root = ws.Path(),
       .bash = {.termination_grace = 500ms, .interrupt_settle_wait = 150ms}}};
  std::string locator;
  {
    auto models = ModelRuntime::CreateMock(
        {.turns = {ToolTurn({MakeToolCall(
                       "c_int_bash", "bash",
                       R"({"command":"trap '' TERM; touch ')" + marker +
                           R"('; echo started-running; exec sleep 60"})")}),
                   TextTurn("acknowledged")}});
    auto c = OpenDurableSession(
        loop, models, pipe, SessionOpenSpec::New("s-effect-int", sdir.path()),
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

    const auto* snap_rec = FindRecord<ToolExecutionRecord>(
        c->Snapshot(), [](const ToolExecutionRecord& r) {
          return r.tool_call_id == "c_int_bash";
        });
    REQUIRE(snap_rec != nullptr);
    const auto& tr = std::get<ToolExecutionRecord>(*snap_rec->record);
    CHECK(tr.effect == ToolEffect::kUnknown);
    CHECK(tr.content.ends_with("Command aborted"));
    locator = c->Snapshot().session_locator;
  }

  // Reopen persisted session via public seam to verify durable round-trip and
  // next-request projection.
  auto models2 = ModelRuntime::CreateMock({.turns = {TextTurn("resumed")}});
  auto c2 = OpenDurableSession(loop, models2, pipe,
                               SessionOpenSpec::Open(locator, sdir.path()),
                               {.model = "mock-model"});
  const auto* reopened = FindRecord<ToolExecutionRecord>(
      c2->Snapshot(), [](const ToolExecutionRecord& r) {
        return r.tool_call_id == "c_int_bash";
      });
  REQUIRE(reopened != nullptr);
  const auto& rtr = std::get<ToolExecutionRecord>(*reopened->record);
  CHECK(rtr.effect == ToolEffect::kUnknown);
  CHECK(rtr.content.ends_with("Command aborted"));

  REQUIRE(PromptSync(loop, *c2, "what happened?").has_value());
  const auto reqs = models2.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 1U);
  const ModelMessage* tool_msg = FindToolMessage(reqs[0], "c_int_bash");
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
    "Tool effect: failing image-only unknown result preserves original error "
    "text in content_blocks") {
  EventLoop loop;
  TempDir ws;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  REQUIRE(pipe
              .RegisterTool(DynamicTool{
                  .schema = {.name = "img_err",
                             .description = "fails with image block",
                             .parameters_json = R"({"type":"object"})"},
                  .read_only = false,
                  .start =
                      [](const ToolCallRequest&,
                         DynamicTool::CompletionCallback cb) {
                        cb(DynamicToolResult{
                            .content = "original error detail",
                            .content_blocks = {ImageBlock{
                                .data = "AAAA", .mime_type = "image/png"}},
                            .is_error = true,
                        });
                        return AsyncOp{};
                      },
              })
              .has_value());
  auto models = ModelRuntime::CreateMock(
      {.turns = {ToolTurn({MakeToolCall("c_img_err", "img_err", "{}")}),
                 TextTurn("done")}});
  auto c = OpenInMemorySession(loop, models, pipe, "s-img-err",
                               {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *c, "run").has_value());
  const auto reqs = models.Inference().RecordedRequests();
  REQUIRE(reqs.size() == 2U);
  const ModelMessage* msg = FindToolMessage(reqs[1], "c_img_err");
  REQUIRE(msg != nullptr);
  CHECK(msg->tool_effect == std::optional<ToolEffect>{ToolEffect::kUnknown});
  std::string joined_text;
  for (const ContentBlock& blk : msg->content_blocks) {
    if (const auto* tb = std::get_if<TextBlock>(&blk)) {
      joined_text += tb->text;
    }
  }
  CHECK(joined_text.contains("original error detail"));
  CHECK(joined_text.contains("may have taken effect"));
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
