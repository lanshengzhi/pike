#include "TestDsl.hpp"
#include "pike/session/Interaction.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/tools/ExecutionPolicy.hpp"

#include <chrono>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;

bool PathExists(const std::string& p) {
  std::error_code ec;
  return std::filesystem::exists(p, ec);
}

bool PumpUntilPred(EventLoop& loop, SessionCoordinator& c,
                   std::function<bool()> pred,
                   std::chrono::milliseconds timeout = 5s) {
  if (pred()) return true;
  const OpId done = loop.CreateOp();
  auto sub = c.Subscribe([&](const ReadModelEvent&) {
    if (pred()) loop.Complete(done);
  });
  if (pred()) {
    loop.Complete(done);
    return true;
  }
  const Status st = loop.RunUntil(done, EventLoop::Now() + timeout);
  return st.has_value() && pred();
}

}  // namespace

TEST_CASE(
    "SessionCoordinator: FIFO pending_interactions and accept_for_session "
    "re-evaluation") {
  TempDir ws;
  TempDir ext1;
  TempDir ext2;
  WriteFile(ext1.Path() + "/a.txt", "AAA\n");
  WriteFile(ext1.Path() + "/b.txt", "BBB\n");
  WriteFile(ext2.Path() + "/c.txt", "CCC\n");

  EventLoop loop;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  auto rt = ModelRuntime::CreateMock(
      {.turns = {
           ToolTurn({
               ToolCall{
                   .id = "r1",
                   .name = "read",
                   .arguments = R"({"path":")" + ext1.Path() + R"(/a.txt"})"},
               ToolCall{
                   .id = "r2",
                   .name = "read",
                   .arguments = R"({"path":")" + ext1.Path() + R"(/b.txt"})"},
               ToolCall{
                   .id = "r3",
                   .name = "read",
                   .arguments = R"({"path":")" + ext2.Path() + R"(/c.txt"})"},
           }),
           TextTurn("all three read"),
       }});

  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  cfg.execution_policy = ExecutionPolicy::ApprovalRequired();
  auto coord = OpenInMemorySession(loop, rt, pipe, "s-fifo", std::move(cfg));

  StreamRecorder recorder{*coord};
  std::vector<PendingInteraction> opened_log;
  auto watch =
      OnPatch<InteractionOpened>(*coord, [&](const InteractionOpened& ev) {
        opened_log.push_back(ev.interaction);
      });

  REQUIRE(coord->Submit(SubmitPrompt{"read all"}).has_value());

  // Wait until the first interaction opens. All 3 parallel read calls hit ask,
  // but FIFO serialization exposes ONLY ONE open interaction at a time.
  REQUIRE(PumpUntilPred(loop, *coord, [&]() {
    return !coord->Snapshot().pending_interactions.empty();
  }));
  REQUIRE(coord->Snapshot().pending_interactions.size() == 1U);
  const PendingInteraction first = coord->Snapshot().pending_interactions[0];
  CHECK(first.kind() == "tool_approval");
  CHECK(first.tool_call_id == "r1");
  const auto& first_req =
      std::get<ToolApprovalInteraction>(first.payload).request;
  CHECK(first_req.tool_call_id == "r1");

  // ActiveToolExecution for r1 carries awaiting_interaction_id.
  bool found_r1_awaiting = false;
  for (const auto& t : coord->Snapshot().active_tools) {
    if (t.tool_call_id == "r1") {
      found_r1_awaiting = (t.awaiting_interaction_id ==
                           std::optional<std::string>{first.interaction_id});
    }
  }
  CHECK(found_r1_awaiting);

  // Grant accept_for_session on ext1 -> r2 (same dir ext1) immediately unblocks
  // WITHOUT opening a prompt, and r3 (different dir ext2) opens next!
  REQUIRE(
      coord
          ->Submit(ResolveInteraction{
              .interaction_id = first.interaction_id,
              .resolution =
                  ToolApprovalResolution{
                      .decision =
                          {.kind = ToolApprovalDecisionKind::kAcceptForSession},
                  },
          })
          .has_value());

  REQUIRE(PumpUntilPred(loop, *coord, [&]() {
    return coord->Snapshot().pending_interactions.size() == 1U &&
           coord->Snapshot().pending_interactions[0].interaction_id !=
               first.interaction_id;
  }));

  const PendingInteraction second = coord->Snapshot().pending_interactions[0];
  CHECK(second.tool_call_id == "r3");
  REQUIRE(opened_log.size() == 2U);
  CHECK(opened_log[0].tool_call_id == "r1");
  CHECK(opened_log[1].tool_call_id == "r3");

  // Approve r3 once -> run completes cleanly!
  REQUIRE(
      coord
          ->Submit(ResolveInteraction{
              .interaction_id = second.interaction_id,
              .resolution =
                  ToolApprovalResolution{
                      .decision = {.kind = ToolApprovalDecisionKind::kAccept},
                  },
          })
          .has_value());

  REQUIRE(PumpUntilPred(loop, *coord, [&]() { return coord->turn_settled(); }));
  CHECK(coord->Snapshot().last_outcome == RunOutcome::kCompleted);
  CHECK(coord->Snapshot().pending_interactions.empty());
  VerifyPatchesMatchSnapshot(recorder, coord->Snapshot());
}

TEST_CASE(
    "SessionCoordinator: decline with feedback continues run, cancel aborts "
    "run") {
  SUBCASE("decline with feedback skips unstarted calls and lets model adapt") {
    TempDir ws;
    EventLoop loop;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    auto rt = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({
                 ToolCall{.id = "w1",
                          .name = "write",
                          .arguments = R"({"path":"foo.txt","content":"1"})"},
                 ToolCall{.id = "w2",
                          .name = "write",
                          .arguments = R"({"path":"bar.txt","content":"2"})"},
             }),
             TextTurn("understood, I will use baz.txt instead"),
         }});

    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = ExecutionPolicy::ApprovalRequired();
    auto coord =
        OpenInMemorySession(loop, rt, pipe, "s-decline", std::move(cfg));

    StreamRecorder recorder{*coord};
    REQUIRE(coord->Submit(SubmitPrompt{"write files"}).has_value());
    REQUIRE(PumpUntilPred(loop, *coord, [&]() {
      return coord->Snapshot().pending_interactions.size() == 1U;
    }));

    const std::string int_id =
        coord->Snapshot().pending_interactions[0].interaction_id;
    REQUIRE(
        coord
            ->Submit(ResolveInteraction{
                .interaction_id = int_id,
                .resolution =
                    ToolApprovalResolution{
                        .decision = {.kind = ToolApprovalDecisionKind::kDecline,
                                     .feedback = "use baz.txt instead"},
                    },
            })
            .has_value());

    REQUIRE(
        PumpUntilPred(loop, *coord, [&]() { return coord->turn_settled(); }));
    CHECK(coord->Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK(coord->Snapshot().pending_interactions.empty());
    CHECK_FALSE(PathExists(ws.Path() + "/foo.txt"));
    CHECK_FALSE(PathExists(ws.Path() + "/bar.txt"));

    // Model received turn 2 with structured feedback from the declined tool.
    REQUIRE(rt.Inference().RecordedRequests().size() == 2U);
    bool saw_feedback = false;
    for (const auto& rec : coord->Snapshot().records) {
      if (rec.record &&
          std::holds_alternative<ToolExecutionRecord>(*rec.record)) {
        const auto& tr = std::get<ToolExecutionRecord>(*rec.record);
        if (tr.tool_call_id == "w1") {
          CHECK_FALSE(tr.success);
          CHECK(tr.error_code == "PermissionDenied");
          if (tr.content.find("use baz.txt instead") != std::string::npos) {
            saw_feedback = true;
          }
        }
        if (tr.tool_call_id == "w2") {
          CHECK_FALSE(tr.success);
          CHECK(tr.content.find("Skipped") != std::string::npos);
        }
      }
    }
    CHECK(saw_feedback);
    VerifyPatchesMatchSnapshot(recorder, coord->Snapshot());
  }

  SUBCASE("cancel triggers Interrupt and settles PromptRun as Aborted") {
    TempDir ws;
    EventLoop loop;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    auto rt = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({
                 ToolCall{.id = "w1",
                          .name = "write",
                          .arguments = R"({"path":"nope.txt","content":"1"})"},
             }),
             TextTurn("should not run"),
         }});

    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = ExecutionPolicy::ApprovalRequired();
    auto coord =
        OpenInMemorySession(loop, rt, pipe, "s-cancel", std::move(cfg));

    StreamRecorder recorder{*coord};
    bool saw_interrupt = false;
    auto int_sub = OnPatch<InterruptRequested>(
        *coord, [&](const InterruptRequested&) { saw_interrupt = true; });

    REQUIRE(coord->Submit(SubmitPrompt{"write"}).has_value());
    REQUIRE(PumpUntilPred(loop, *coord, [&]() {
      return coord->Snapshot().pending_interactions.size() == 1U;
    }));

    const std::string int_id =
        coord->Snapshot().pending_interactions[0].interaction_id;
    REQUIRE(
        coord
            ->Submit(ResolveInteraction{
                .interaction_id = int_id,
                .resolution =
                    ToolApprovalResolution{
                        .decision = {.kind = ToolApprovalDecisionKind::kCancel},
                    },
            })
            .has_value());

    REQUIRE(
        PumpUntilPred(loop, *coord, [&]() { return coord->turn_settled(); }));
    CHECK(saw_interrupt);
    CHECK(coord->Snapshot().last_outcome == RunOutcome::kAborted);
    CHECK(coord->Snapshot().pending_interactions.empty());
    CHECK_FALSE(PathExists(ws.Path() + "/nope.txt"));
    CHECK(rt.Inference().RecordedRequests().size() == 1U);
    VerifyPatchesMatchSnapshot(recorder, coord->Snapshot());
  }
}

TEST_CASE(
    "SessionCoordinator: SetExecutionPolicy hot-switches without KV-cache "
    "perturbation") {
  SUBCASE(
      "relaxing policy unblocks pending approval with zero genesis or reminder "
      "churn") {
    TempDir ws;
    EventLoop loop;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    auto rt = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({
                 ToolCall{.id = "w1",
                          .name = "write",
                          .arguments = R"({"path":"hot.txt","content":"ok"})"},
             }),
             TextTurn("wrote hot.txt"),
         }});

    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = ExecutionPolicy::ApprovalRequired();
    auto coord =
        OpenInMemorySession(loop, rt, pipe, "s-hotswitch", std::move(cfg));

    StreamRecorder recorder{*coord};
    std::vector<InteractionResolved> resolved_log;
    auto res_sub = OnPatch<InteractionResolved>(
        *coord,
        [&](const InteractionResolved& ev) { resolved_log.push_back(ev); });

    REQUIRE(coord->Submit(SubmitPrompt{"go"}).has_value());
    REQUIRE(PumpUntilPred(loop, *coord, [&]() {
      return coord->Snapshot().pending_interactions.size() == 1U;
    }));

    // Hot-switch mid-run to AutoAcceptEdits -> pending workspace write
    // immediately unblocks via policy re-evaluation!
    REQUIRE(coord
                ->Submit(SetExecutionPolicy{
                    .policy = ExecutionPolicy::AutoAcceptEdits()})
                .has_value());

    REQUIRE(
        PumpUntilPred(loop, *coord, [&]() { return coord->turn_settled(); }));
    CHECK(coord->Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK(coord->Snapshot().execution_policy ==
          ExecutionPolicy::AutoAcceptEdits());
    CHECK(ReadFile(ws.Path() + "/hot.txt") == "ok");
    REQUIRE(resolved_log.size() == 1U);
    CHECK(resolved_log[0].reason == InteractionCloseReason::kPolicyChanged);

    // Verify ZERO Session Genesis mutation, ZERO <system_reminder> delta, and
    // identical Cache Routing Key across turns!
    REQUIRE(rt.Inference().RecordedRequests().size() == 2U);
    CHECK(rt.Inference().RecordedRequests()[0].system ==
          rt.Inference().RecordedRequests()[1].system);
    CHECK(rt.Inference().RecordedRequests()[0].tools ==
          rt.Inference().RecordedRequests()[1].tools);
    CHECK(rt.Inference().RecordedRequests()[0].cache.routing_key ==
          rt.Inference().RecordedRequests()[1].cache.routing_key);

    int delta_count = 0;
    for (const auto& rec : coord->Snapshot().records) {
      if (rec.record &&
          std::holds_alternative<RuntimeContextDeltaRecord>(*rec.record)) {
        ++delta_count;
      }
    }
    CHECK(delta_count == 0);
    VerifyPatchesMatchSnapshot(recorder, coord->Snapshot());
  }

  SUBCASE(
      "tightening policy denies pending approval and clears ephemeral grants") {
    TempDir ws;
    EventLoop loop;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    auto rt = ModelRuntime::CreateMock(
        {.turns = {
             // Prompt 1: writes a.txt -> resolved with accept_for_session
             ToolTurn({
                 ToolCall{.id = "w1",
                          .name = "write",
                          .arguments = R"({"path":"a.txt","content":"1"})"},
             }),
             TextTurn("wrote a"),
             // Prompt 2: writes b.txt -> should auto-allow via session grant
             ToolTurn({
                 ToolCall{.id = "w2",
                          .name = "write",
                          .arguments = R"({"path":"b.txt","content":"2"})"},
             }),
             TextTurn("wrote b"),
             // Prompt 3 (after SetExecutionPolicy clears grants): writes c.txt
             // -> must prompt again, then denied when policy tightens!
             ToolTurn({
                 ToolCall{.id = "w3",
                          .name = "write",
                          .arguments = R"({"path":"c.txt","content":"3"})"},
             }),
             TextTurn("c denied"),
         }});

    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = ExecutionPolicy::ApprovalRequired();
    auto coord =
        OpenInMemorySession(loop, rt, pipe, "s-tighten", std::move(cfg));

    // Prompt 1: prompts for w1, grant accept_for_session.
    REQUIRE(coord->Submit(SubmitPrompt{"p1"}).has_value());
    REQUIRE(PumpUntilPred(loop, *coord, [&]() {
      return coord->Snapshot().pending_interactions.size() == 1U;
    }));
    const std::string id1 =
        coord->Snapshot().pending_interactions[0].interaction_id;
    REQUIRE(
        coord
            ->Submit(ResolveInteraction{
                .interaction_id = id1,
                .resolution =
                    ToolApprovalResolution{
                        .decision =
                            {.kind =
                                 ToolApprovalDecisionKind::kAcceptForSession},
                    },
            })
            .has_value());
    REQUIRE(
        PumpUntilPred(loop, *coord, [&]() { return coord->turn_settled(); }));
    CHECK(ReadFile(ws.Path() + "/a.txt") == "1");

    // Prompt 2: w2 auto-allows without prompting because of session grant.
    int opened_on_p2 = 0;
    auto watch_p2 = OnPatch<InteractionOpened>(
        *coord, [&](const InteractionOpened&) { ++opened_on_p2; });
    REQUIRE(PromptSync(loop, *coord, "p2").has_value());
    watch_p2.Reset();
    CHECK(opened_on_p2 == 0);
    CHECK(ReadFile(ws.Path() + "/b.txt") == "2");

    // Any SetExecutionPolicy call clears all ephemeral session grants!
    REQUIRE(coord
                ->Submit(SetExecutionPolicy{
                    .policy = ExecutionPolicy::ApprovalRequired()})
                .has_value());

    // Prompt 3: w3 MUST prompt again because ephemeral grants were cleared.
    REQUIRE(coord->Submit(SubmitPrompt{"p3"}).has_value());
    REQUIRE(PumpUntilPred(loop, *coord, [&]() {
      return coord->Snapshot().pending_interactions.size() == 1U;
    }));
    CHECK(coord->Snapshot().pending_interactions[0].tool_call_id == "w3");

    // Tighten policy to deny workspace edits -> w3 immediately resolves via
    // kPolicyChanged and fails closed with kPermissionDenied!
    ExecutionPolicy deny_edits = ExecutionPolicy::ApprovalRequired();
    deny_edits.edit_workspace = PolicyDisposition::kDeny;
    REQUIRE(
        coord->Submit(SetExecutionPolicy{.policy = deny_edits}).has_value());

    REQUIRE(
        PumpUntilPred(loop, *coord, [&]() { return coord->turn_settled(); }));
    CHECK(coord->Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK(coord->Snapshot().pending_interactions.empty());
    CHECK_FALSE(PathExists(ws.Path() + "/c.txt"));
  }

  SUBCASE("allow_interactions=false fails closed immediately without hanging") {
    TempDir ws;
    EventLoop loop;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    auto rt = ModelRuntime::CreateMock(
        {.turns = {
             ToolTurn({
                 ToolCall{
                     .id = "w1",
                     .name = "write",
                     .arguments = R"({"path":"blocked.txt","content":"nope"})"},
             }),
             TextTurn("denied as expected"),
         }});

    SessionCoordinator::Config cfg{};
    cfg.model = "mock-model";
    cfg.execution_policy = ExecutionPolicy::ApprovalRequired();
    cfg.allow_interactions = false;
    auto coord =
        OpenInMemorySession(loop, rt, pipe, "s-noninteractive", std::move(cfg));

    int opened_count = 0;
    auto watch = OnPatch<InteractionOpened>(
        *coord, [&](const InteractionOpened&) { ++opened_count; });

    REQUIRE(PromptSync(loop, *coord, "try write").has_value());
    CHECK(opened_count == 0);
    CHECK(coord->Snapshot().last_outcome == RunOutcome::kCompleted);
    CHECK_FALSE(PathExists(ws.Path() + "/blocked.txt"));
  }
}

TEST_CASE(
    "SessionCoordinator: nested codemode approval links parent card and honors "
    "feedback") {
  TempDir ws;
  EventLoop loop;
  ToolPipeline pipe{
      loop,
      {.workspace_root = ws.Path(),
       .selection = {.cli_tools = std::vector<std::string>{"+codemode"}}}};
  const std::string code =
      R"(try { await tools.write({path:"nested.txt", content:"1"}); return "ran"; })"
      R"( catch (e) { return "swallowed"; })";
  auto rt = ModelRuntime::CreateMock(
      {.turns = {
           ToolTurn({
               ToolCall{.id = "cm_1",
                        .name = "codemode",
                        .arguments = R"({"code":)" +
                                     pike::json::QuoteString(code) + "}"},
           }),
           TextTurn("adapted to feedback"),
       }});

  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  cfg.execution_policy = ExecutionPolicy::ApprovalRequired();
  auto coord =
      OpenInMemorySession(loop, rt, pipe, "s-codemode-coord", std::move(cfg));

  StreamRecorder recorder{*coord};
  REQUIRE(coord->Submit(SubmitPrompt{"run script"}).has_value());
  REQUIRE(PumpUntilPred(loop, *coord, [&]() {
    return coord->Snapshot().pending_interactions.size() == 1U;
  }));

  const PendingInteraction pending = coord->Snapshot().pending_interactions[0];
  CHECK(pending.tool_call_id == "cm_1");
  const auto& req = std::get<ToolApprovalInteraction>(pending.payload).request;
  CHECK(req.nested_in_codemode);
  CHECK(req.parent_tool_call_id == "cm_1");
  CHECK(req.tool_name == "write");

  // Parent codemode ActiveToolExecution reflects awaiting_interaction_id.
  bool linked_parent = false;
  for (const auto& t : coord->Snapshot().active_tools) {
    if (t.tool_call_id == "cm_1" &&
        t.awaiting_interaction_id ==
            std::optional<std::string>{pending.interaction_id}) {
      linked_parent = true;
    }
  }
  CHECK(linked_parent);

  // Decline with non-empty feedback terminates codemode immediately without
  // aborting the Prompt Run.
  REQUIRE(
      coord
          ->Submit(ResolveInteraction{
              .interaction_id = pending.interaction_id,
              .resolution =
                  ToolApprovalResolution{
                      .decision = {.kind = ToolApprovalDecisionKind::kDecline,
                                   .feedback = "do not write nested.txt"},
                  },
          })
          .has_value());

  REQUIRE(PumpUntilPred(loop, *coord, [&]() { return coord->turn_settled(); }));
  CHECK(coord->Snapshot().last_outcome == RunOutcome::kCompleted);
  CHECK(coord->Snapshot().pending_interactions.empty());
  CHECK_FALSE(PathExists(ws.Path() + "/nested.txt"));
  REQUIRE(rt.Inference().RecordedRequests().size() == 2U);

  bool saw_codemode_feedback = false;
  for (const auto& rec : coord->Snapshot().records) {
    if (rec.record &&
        std::holds_alternative<ToolExecutionRecord>(*rec.record)) {
      const auto& tr = std::get<ToolExecutionRecord>(*rec.record);
      if (tr.tool_call_id == "cm_1") {
        CHECK_FALSE(tr.success);
        CHECK(tr.error_code == "PermissionDenied");
        if (tr.content.find("do not write nested.txt") != std::string::npos) {
          saw_codemode_feedback = true;
        }
      }
    }
  }
  CHECK(saw_codemode_feedback);
  VerifyPatchesMatchSnapshot(recorder, coord->Snapshot());
}

TEST_CASE(
    "SessionCoordinator: SetPlanMode transitions, mid-run re-evaluation, and "
    "initial plan_mode") {
  TempDir ws;
  EventLoop loop;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  auto rt = ModelRuntime::CreateMock(
      {.turns = {
           ToolTurn({ToolCall{
               .id = "w1",
               .name = "write",
               .arguments = R"({"path":"mid.txt","content":"nope"})"}}),
           TextTurn("handled denial"),
       }});

  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  cfg.execution_policy = ExecutionPolicy::ApprovalRequired();
  cfg.plan_mode = false;
  auto coord = OpenInMemorySession(loop, rt, pipe, "s-plan-live", cfg);

  StreamRecorder recorder{*coord};
  std::vector<bool> observed_plan_mode_patches;
  auto watch = OnPatch<PlanModeChanged>(*coord, [&](const PlanModeChanged& ev) {
    observed_plan_mode_patches.push_back(ev.plan_mode);
  });

  CHECK_FALSE(coord->Snapshot().plan_mode);
  CHECK_FALSE(pipe.PlanMode());

  // Redundant SetPlanMode(false) is a no-op: no patch, no delta record.
  REQUIRE(coord->Submit(SetPlanMode{.plan_mode = false}).has_value());
  CHECK(observed_plan_mode_patches.empty());
  CHECK(coord->Snapshot().records.empty());

  // Toggle ON appends one RuntimeContextDeltaRecord with details_json and emits
  // one PlanModeChanged patch.
  REQUIRE(coord->Submit(SetPlanMode{.plan_mode = true}).has_value());
  CHECK(coord->Snapshot().plan_mode);
  CHECK(pipe.PlanMode());
  REQUIRE(observed_plan_mode_patches == std::vector<bool>{true});
  REQUIRE(coord->Snapshot().records.size() == 1U);
  const auto* delta_on = std::get_if<RuntimeContextDeltaRecord>(
      coord->Snapshot().records[0].record.get());
  REQUIRE(delta_on != nullptr);
  CHECK(delta_on->kind == "plan_mode_changed");
  CHECK(delta_on->details_json == R"({"plan_mode":true})");

  // Redundant SetPlanMode(true) is a no-op.
  REQUIRE(coord->Submit(SetPlanMode{.plan_mode = true}).has_value());
  CHECK(observed_plan_mode_patches.size() == 1U);
  CHECK(coord->Snapshot().records.size() == 1U);

  // Toggle OFF appends a second delta and emits PlanModeChanged(false).
  REQUIRE(coord->Submit(SetPlanMode{.plan_mode = false}).has_value());
  CHECK_FALSE(coord->Snapshot().plan_mode);
  CHECK_FALSE(pipe.PlanMode());
  REQUIRE(observed_plan_mode_patches == std::vector<bool>{true, false});
  REQUIRE(coord->Snapshot().records.size() == 2U);
  const auto* delta_off = std::get_if<RuntimeContextDeltaRecord>(
      coord->Snapshot().records[1].record.get());
  REQUIRE(delta_off != nullptr);
  CHECK(delta_off->kind == "plan_mode_changed");
  CHECK(delta_off->details_json == R"({"plan_mode":false})");

  // Mid-run toggle ON while a write ToolApproval is open immediately denies the
  // pending approval without user resolution.
  REQUIRE(coord->Submit(SubmitPrompt{"try writing"}).has_value());
  REQUIRE(PumpUntilPred(loop, *coord, [&]() {
    return coord->Snapshot().pending_interactions.size() == 1U;
  }));
  REQUIRE(coord->Submit(SetPlanMode{.plan_mode = true}).has_value());
  REQUIRE(PumpUntilPred(loop, *coord, [&]() { return coord->turn_settled(); }));
  CHECK(coord->Snapshot().plan_mode);
  CHECK(coord->Snapshot().pending_interactions.empty());
  CHECK_FALSE(PathExists(ws.Path() + "/mid.txt"));
  VerifyPatchesMatchSnapshot(recorder, coord->Snapshot());
}

TEST_CASE(
    "SessionCoordinator: built-in /plan [on|off|<prompt>] slash command") {
  TempDir ws;
  EventLoop loop;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  auto rt = ModelRuntime::CreateMock(
      {.turns = {TextTurn("plan reply"), TextTurn("ordinary reply")}});

  SessionCoordinator::Config cfg{};
  cfg.model = "mock-model";
  auto coord = OpenInMemorySession(loop, rt, pipe, "s-slash-plan", cfg);
  StreamRecorder recorder{*coord};

  CHECK_FALSE(coord->Snapshot().plan_mode);

  // Bare `/plan` toggles false -> true without starting a Prompt Run.
  REQUIRE(coord->Submit(SubmitPrompt{"/plan"}).has_value());
  CHECK(coord->Snapshot().plan_mode);
  CHECK(pipe.PlanMode());
  CHECK(coord->Snapshot().prompt_runs == 0U);
  CHECK(rt.Inference().RecordedRequests().empty());

  // Bare `/plan` toggles true -> false without starting a Prompt Run.
  REQUIRE(coord->Submit(SubmitPrompt{"  /plan  "}).has_value());
  CHECK_FALSE(coord->Snapshot().plan_mode);
  CHECK_FALSE(pipe.PlanMode());
  CHECK(coord->Snapshot().prompt_runs == 0U);

  // `/plan on` sets true; redundant `/plan on` is a no-op.
  REQUIRE(coord->Submit(SubmitPrompt{"/plan on"}).has_value());
  CHECK(coord->Snapshot().plan_mode);
  const std::size_t recs_after_on = coord->Snapshot().records.size();
  REQUIRE(coord->Submit(SubmitPrompt{"/plan on"}).has_value());
  CHECK(coord->Snapshot().records.size() == recs_after_on);
  CHECK(coord->Snapshot().prompt_runs == 0U);

  // `/plan off` sets false without starting a Prompt Run.
  REQUIRE(coord->Submit(SubmitPrompt{"/plan off"}).has_value());
  CHECK_FALSE(coord->Snapshot().plan_mode);
  CHECK(coord->Snapshot().prompt_runs == 0U);

  // `/plan <prompt>` enables Plan Mode and runs `<prompt>` directly.
  REQUIRE(PromptSync(loop, *coord, "/plan design the refactor").has_value());
  CHECK(coord->Snapshot().plan_mode);
  CHECK(pipe.PlanMode());
  CHECK(coord->Snapshot().prompt_runs == 1U);
  REQUIRE(rt.Inference().RecordedRequests().size() == 1U);
  bool saw_stripped_prompt = false;
  for (const auto& msg : rt.Inference().RecordedRequests()[0].messages) {
    if (msg.role == MessageRole::kUser &&
        msg.content == "design the refactor") {
      saw_stripped_prompt = true;
    }
  }
  CHECK(saw_stripped_prompt);

  // `/planning ...` is NOT a built-in `/plan` command.
  REQUIRE(PromptSync(loop, *coord, "/planning notes").has_value());
  CHECK(coord->Snapshot().prompt_runs == 2U);
  VerifyPatchesMatchSnapshot(recorder, coord->Snapshot());
}
