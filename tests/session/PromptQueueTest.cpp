#include "TestDsl.hpp"

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::testing;
using namespace std::chrono_literals;

std::vector<std::string> UserMsgs(const ModelRuntime& m) {
  std::vector<std::string> out;
  for (const auto& r : m.Inference().RecordedRequests())
    for (const auto& msg : r.messages)
      if (msg.role == MessageRole::kUser) out.push_back(msg.content);
  return out;
}

bool HasUser(const InferenceRequest& r, std::string_view t) {
  return std::ranges::any_of(r.messages, [&](const auto& m) {
    return m.role == MessageRole::kUser && m.content == t;
  });
}

}  // namespace

TEST_CASE("PromptQueue: steer, follow-up, mixed drain, clear, and overflow") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE("steer mid-run injects before next model request") {
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {ToolTurn({TextDelta{"Checking. "}, BashCall("c1", "true"),
                             BashCall("c2", "true")}),
                   TextTurn("Steered answer.")}},
        "s-steer",
        {.model = "mock-model"}};
    bool q = false;
    auto live = OnFirstPatch<ToolStarted>(run.coordinator, [&] {
      q = run.coordinator.Submit(SubmitPrompt{"check logs"}).has_value();
    });
    REQUIRE(PromptSync(loop, run.coordinator, "go").has_value());
    CHECK(q);
    REQUIRE(run.models.Inference().RecordedRequests().size() == 2);
    CHECK(
        run.models.Inference().RecordedRequests()[1].messages.back().content ==
        "check logs");
    const auto& snap = run.coordinator.Snapshot();
    CHECK(snap.settled());
    CHECK(snap.prompt_runs == 1);
    CHECK(FindRecord<UserPromptRecord>(snap, [](const auto& p) {
            return p.text == "check logs";
          }) != nullptr);
    CHECK(LastAssistantText(snap) == "Steered answer.");
    const auto ps = VerifyPatchesMatchSnapshot(live, snap);
    CHECK(std::ranges::any_of(ps, [](const auto& p) {
      const auto* qc = std::get_if<QueuedPromptsChanged>(&p.payload);
      return qc && std::ranges::any_of(qc->prompts, [](const auto& it) {
               return it.text == "check logs" &&
                      it.delivery == PromptDelivery::kSteer;
             });
    }));
    CHECK(snap.queued_prompts.empty());
  }

  SUBCASE("follow-up, mixed drain, steer priority, clear, bounded overflow") {
    auto run_tool = [&](const char* id, std::vector<MockTurn> turns,
                        SessionCoordinator::Config cfg, auto on_tool) {
      SessionTestFixture::Run run{
          loop, pipe, {.turns = std::move(turns)}, id, std::move(cfg)};
      auto live = OnFirstPatch<ToolStarted>(run.coordinator,
                                            [&] { on_tool(run.coordinator); });
      REQUIRE(PromptSync(loop, run.coordinator, "go").has_value());
      VerifyPatchesMatchSnapshot(live, run.coordinator.Snapshot());
      return run;
    };
    {
      auto r = run_tool(
          "s-fu",
          {ToolTurn({BashCall("c1", "true")}), TextTurn("First."),
           TextTurn("Follow-up.")},
          {.model = "mock-model"}, [](auto& c) {
            REQUIRE(
                c.Submit(SubmitPrompt{.prompt = "then summarize",
                                      .delivery = PromptDelivery::kFollowUp})
                    .has_value());
          });
      const auto reqs = r.models.Inference().RecordedRequests();
      REQUIRE(reqs.size() == 3);
      CHECK(reqs[1].messages.size() == 3);
      CHECK(reqs[2].messages.back().content == "then summarize");
      CHECK(LastAssistantText(r.coordinator.Snapshot()) == "Follow-up.");
    }
    {
      auto r = run_tool(
          "s-mixed",
          {ToolTurn({BashCall("c1", "true")}), TextTurn("a1"), TextTurn("a2"),
           TextTurn("a3")},
          {.model = "mock-model"}, [](auto& c) {
            REQUIRE(c.Submit(SubmitPrompt{"steer-1"}).has_value());
            REQUIRE(c.Submit(SubmitPrompt{"steer-2"}).has_value());
            REQUIRE(
                c.Submit(SubmitPrompt{.prompt = "follow-1",
                                      .delivery = PromptDelivery::kFollowUp})
                    .has_value());
          });
      const auto reqs = r.models.Inference().RecordedRequests();
      REQUIRE(reqs.size() == 4);
      CHECK(reqs[1].messages.back().content == "steer-1");
      CHECK(reqs[2].messages.back().content == "steer-2");
      CHECK(reqs[3].messages.back().content == "follow-1");
      CHECK(r.coordinator.Snapshot().queued_prompts.empty());
    }
    {
      auto r = run_tool(
          "s-prio",
          {ToolTurn({BashCall("c1", "true")}), TextTurn("after steer"),
           TextTurn("after followup")},
          {.model = "mock-model"}, [](auto& c) {
            REQUIRE(
                c.Submit(SubmitPrompt{.prompt = "follow-up msg",
                                      .delivery = PromptDelivery::kFollowUp})
                    .has_value());
            REQUIRE(c.Submit(SubmitPrompt{.prompt = "steer msg",
                                          .delivery = PromptDelivery::kSteer})
                        .has_value());
          });
      const auto reqs = r.models.Inference().RecordedRequests();
      REQUIRE(reqs.size() == 3);
      CHECK(HasUser(reqs[1], "steer msg"));
      CHECK_FALSE(HasUser(reqs[1], "follow-up msg"));
      CHECK(HasUser(reqs[2], "follow-up msg"));
      CHECK(r.coordinator.Snapshot().queued_prompts.empty());
    }
    {
      auto r =
          run_tool("s-clear",
                   {ToolTurn({BashCall("c1", "true")}), TextTurn("unsteered")},
                   {.model = "mock-model"}, [](auto& c) {
                     REQUIRE(c.Submit(SubmitPrompt{"drop me"}).has_value());
                     REQUIRE(c.Submit(ClearQueuedPrompts{}).has_value());
                   });
      CHECK_FALSE(ContainsName(UserMsgs(r.models), "drop me"));
      CHECK(r.coordinator.Snapshot().queued_prompts.empty());
    }
    {
      std::optional<Error> ov;
      auto r = run_tool(
          "s-bound", {ToolTurn({BashCall("c1", "true")}), TextTurn("done")},
          {.model = "mock-model", .max_queued_prompts = 1}, [&](auto& c) {
            REQUIRE(c.Submit(SubmitPrompt{"kept"}).has_value());
            if (auto rej = c.Submit(
                    SubmitPrompt{.prompt = "rejected",
                                 .delivery = PromptDelivery::kFollowUp});
                !rej)
              ov = rej.error();
          });
      REQUIRE(ov.has_value());
      CHECK(ov->code == ErrorCode::kInvalidArgument);
      const auto us = UserMsgs(r.models);
      CHECK(ContainsName(us, "kept"));
      CHECK_FALSE(ContainsName(us, "rejected"));
    }
  }
}

TEST_CASE("PromptQueue: abort, error carry-over, backoff, resume, reentrant") {
  SUBCASE("interrupted run keeps queued prompts for late joiners") {
    EventLoop loop;
    TempDir ws;
    LoopbackHttpServer srv{loop, [](std::string_view) {
                             return HttpResponseScript{.hang = true};
                           }};
    REQUIRE(srv.ok());
    auto http = HttpClient::Create(loop);
    REQUIRE(http.has_value());
    RuntimeConfig rc;
    rc.providers["local"] = {
        .protocol = ProviderProtocol::kOpenAiChatCompletions,
        .base_url = srv.BaseUrl() + "/v1"};
    rc.default_provider = "local";
    auto models = ModelRuntime::FromConfig(*http, std::move(rc));
    tools::ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    auto c = OpenInMemorySession(loop, models, pipe, "s-abort-queue",
                                 {.model = "local/mock-model"});
    const auto t1 = loop.ScheduleTimerAfter(20ms, [&] {
      REQUIRE(c->Submit(SubmitPrompt{"check other branch"}).has_value());
    });
    const auto t2 = loop.ScheduleTimerAfter(
        60ms, [&] { REQUIRE(c->Submit(InterruptRun{}).has_value()); });
    const auto res = PromptSync(loop, *c, "go");
    CHECK_FALSE(loop.CancelTimer(t1));
    CHECK_FALSE(loop.CancelTimer(t2));
    CheckErr(res, ErrorCode::kCancelled);
    const auto& snap = c->Snapshot();
    CHECK(snap.status == SessionStatus::kIdle);
    CHECK(snap.last_outcome == RunOutcome::kAborted);
    CHECK(snap.last_error_code.empty());
    CHECK(snap.last_error_message.empty());
    REQUIRE(snap.queued_prompts.size() == 1);
    CHECK(snap.queued_prompts[0].text == "check other branch");
    CHECK_FALSE(snap.settled());
    StreamRecorder late{*c};
    CHECK(late.Captured().patches.empty());
    REQUIRE(late.Captured().initial.queued_prompts.size() == 1);
    CHECK(late.Captured().initial.queued_prompts[0].text ==
          "check other branch");
    REQUIRE(c->Submit(ClearQueuedPrompts{}).has_value());
    CHECK(c->Snapshot().settled());
  }

  SUBCASE("failed run carries over, reject_if_busy, backoff-interrupt") {
    SessionTestFixture f;
    auto& [loop, ws, pipe] = f;
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {ErrorTurn(ErrorCode::kUpstreamServerError, "mock 500",
                             {TextDelta{"partial "}}),
                   ToolTurn({BashCall("c1", "true")}), TextTurn("delivered")}},
        "s-carry",
        {.model = "mock-model"}};
    std::optional<ErrorCode> busy_code;
    auto live = OnFirstPatch<AssistantTextDelta>(run.coordinator, [&] {
      const auto b = run.coordinator.Submit(
          SubmitPrompt{.prompt = "blocked", .reject_if_busy = true});
      REQUIRE_FALSE(b.has_value());
      busy_code = b.error().code;
      REQUIRE(
          run.coordinator.Submit(SubmitPrompt{"carry this over"}).has_value());
    });
    REQUIRE_FALSE(PromptSync(loop, run.coordinator, "first").has_value());
    CHECK(busy_code == ErrorCode::kBusy);
    REQUIRE(run.coordinator.Snapshot().queued_prompts.size() == 1);
    CHECK_FALSE(run.coordinator.Snapshot().settled());
    CheckErr(run.coordinator.Submit(SubmitPrompt{.prompt = "still blocked",
                                                 .reject_if_busy = true}),
             ErrorCode::kBusy);
    REQUIRE(PromptSync(loop, run.coordinator, "second").has_value());
    REQUIRE(run.models.Inference().RecordedRequests().size() == 3);
    const auto& msgs = run.models.Inference().RecordedRequests()[2].messages;
    REQUIRE(msgs.size() == 4);
    CHECK(msgs[0].content == "first\n\nsecond");
    CHECK(msgs[3].content == "carry this over");
    const auto& snap = run.coordinator.Snapshot();
    CHECK(snap.settled());
    CHECK(FindRecord<AssistantTurnRecord>(snap, [](const auto& t) {
            return t.stop_reason == "error";
          }) != nullptr);
    CHECK(LastAssistantText(snap) == "delivered");
    VerifyPatchesMatchSnapshot(live, snap);

    SessionCoordinator::Config rcfg{.model = "mock-model"};
    rcfg.recovery.max_retries = 2;
    rcfg.recovery.base_retry_delay = 500ms;
    SessionTestFixture::Run rrun{
        loop,
        pipe,
        {.turns = {ErrorTurn(ErrorCode::kRateLimited, "429"),
                   TextTurn("later ok")}},
        "s-retry-q",
        rcfg};
    bool intr = false;
    auto rsub = OnFirstPatch<RecoveryRetryScheduled>(rrun.coordinator, [&] {
      intr = true;
      CHECK(rrun.coordinator
                .Submit(SubmitPrompt{.prompt = "queued steer",
                                     .delivery = PromptDelivery::kSteer})
                .has_value());
      CHECK(rrun.coordinator.Submit(InterruptRun{}).has_value());
    });
    (void)PromptSync(loop, rrun.coordinator, "first");
    rsub.Reset();
    REQUIRE(intr);
    CHECK(rrun.coordinator.Snapshot().last_outcome == RunOutcome::kAborted);
    REQUIRE(rrun.coordinator.Snapshot().queued_prompts.size() == 1);
    CHECK(rrun.coordinator.Snapshot().queued_prompts[0].text == "queued steer");
  }

  SUBCASE("journaled steer replays on resume and reentrant subscribe") {
    SessionTestFixture f;
    auto& [loop, ws, pipe] = f;
    TempSessionDir sdir;
    std::string loc;
    {
      auto rt = ModelRuntime::CreateMock(
          {.turns = {ToolTurn({BashCall("c1", "true")}),
                     TextTurn("steered answer")}});
      auto c = OpenDurableSession(loop, rt, pipe,
                                  SessionOpenSpec::New("queued", sdir.path()),
                                  {.model = "mock-model"});
      auto live = OnFirstPatch<ToolStarted>(*c, [&] {
        REQUIRE(c->Submit(SubmitPrompt{"journaled steer"}).has_value());
      });
      REQUIRE(PromptSync(loop, *c, "go").has_value());
      loc = c->Snapshot().session_locator;
      REQUIRE_FALSE(loc.empty());
    }
    auto rt2 = ModelRuntime::CreateMock({.turns = {TextTurn("resumed ok")}});
    auto re = OpenDurableSession(loop, rt2, pipe,
                                 SessionOpenSpec::Open(loc, sdir.path()),
                                 {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *re, "after resume").has_value());
    REQUIRE(rt2.Inference().RecordedRequests().size() == 1);
    CHECK(std::ranges::any_of(
        rt2.Inference().RecordedRequests()[0].messages,
        [](const auto& m) { return m.content == "journaled steer"; }));

    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {TextTurn("first"), TextTurn("second")}},
        "s-reentrant",
        {.model = "mock-model"}};
    std::optional<StreamRecorder> late;
    auto ex = OnFirstPatch<PromptAdmitted>(run.coordinator, [&] {
      REQUIRE(run.coordinator.Submit(SubmitPrompt{"queued"}).has_value());
      late.emplace(run.coordinator);
    });
    REQUIRE(PromptSync(loop, run.coordinator, "go").has_value());
    REQUIRE(late.has_value());
    const auto& cap = late->Captured();
    REQUIRE_FALSE(cap.patches.empty());
    CHECK(cap.patches[0].revision == cap.initial.revision + 1);
    VerifyPatchesMatchSnapshot(*late, run.coordinator.Snapshot());
  }
}

TEST_CASE(
    "PromptQueue: reject_if_busy, non-interrupting steer, compaction queue") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE("reject_if_busy fails while steering spares running tool batch") {
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {ToolTurn(
                       {BashCall("tc_slow",
                                 "sleep 0.12; printf 'tool-finished-intact'")}),
                   TextTurn("steered after tool")}},
        "s-steer-tool",
        {.model = "mock-model"}};
    std::optional<ErrorCode> busy_err;
    bool steered = false;
    auto sub = OnFirstPatch<ToolStarted>(run.coordinator, [&] {
      const auto rej = run.coordinator.Submit(
          SubmitPrompt{.prompt = "blocked", .reject_if_busy = true});
      if (!rej) busy_err = rej.error().code;
      steered = run.coordinator
                    .Submit(SubmitPrompt{.prompt = "steer after tool",
                                         .delivery = PromptDelivery::kSteer})
                    .has_value();
    });
    REQUIRE(PromptSync(loop, run.coordinator, "start tool").has_value());
    sub.Reset();
    CHECK(busy_err == std::optional<ErrorCode>{ErrorCode::kBusy});
    CHECK(steered);
    const auto* tr = FindToolRecord(run.coordinator.Snapshot(), "tc_slow");
    REQUIRE(tr != nullptr);
    CHECK(tr->success);
    CHECK(tr->content.find("tool-finished-intact") != std::string::npos);
    const auto reqs = run.models.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 2U);
    CHECK(reqs[1].messages.back().content == "steer after tool");
    const std::string t1 = run.coordinator.Snapshot().last_turn_id;
    REQUIRE_FALSE(t1.empty());
    const auto* steer_rec = FindRecord<UserPromptRecord>(
        run.coordinator.Snapshot(),
        [](const auto& u) { return u.text == "steer after tool"; });
    REQUIRE(steer_rec != nullptr);
    CHECK(steer_rec->turn_id == std::optional<std::string>{t1});
  }

  SUBCASE("steering during manual compaction queues until compaction ends") {
    MockScript script{.turns = {TextTurn("t1 " + std::string(120, 'a')),
                                TextTurn("t2 " + std::string(120, 'b')),
                                TextTurn("handled after compaction")}};
    bool compact_finished = false;
    bool prompt_ran_during_compact = false;
    script.hook = [&loop, &compact_finished, &prompt_ran_during_compact](
                      const InferenceRequest&,
                      MockStreamControl ctrl) -> MockCancelCallback {
      if (ctrl.turn_index == 2U) {
        const OpId tid =
            loop.ScheduleTimerAfter(80ms, [ctrl, &compact_finished]() {
              compact_finished = true;
              ctrl.emit(TextDelta{"compacted summary"});
              ctrl.emit(StreamFinished{FinishReason::kStop});
              ctrl.finish(Ok());
            });
        return [&loop, tid]() { (void)loop.CancelTimer(tid); };
      }
      if (ctrl.turn_index == 3U && !compact_finished) {
        prompt_ran_during_compact = true;
      }
      ctrl.replay_scripted();
      return {};
    };
    SessionCoordinator::Config cfg{.model = "mock-model"};
    cfg.compaction.keep_recent_tokens = 1;
    SessionTestFixture::Run run{loop, pipe, std::move(script),
                                "s-compact-steer", cfg};
    REQUIRE(PromptSync(loop, run.coordinator, "p1 " + std::string(120, 'x'))
                .has_value());
    REQUIRE(PromptSync(loop, run.coordinator, "p2 " + std::string(120, 'y'))
                .has_value());

    int run_finished_count = 0;
    auto rf_sub = OnPatch<RunFinished>(
        run.coordinator, [&](const auto&) { ++run_finished_count; });

    REQUIRE(run.coordinator.Submit(CompactSession{}).has_value());
    REQUIRE(run.coordinator.HasActiveWork());
    CHECK(run.coordinator.Snapshot().status == SessionStatus::kIdle);
    CheckErr(run.coordinator.Submit(
                 SubmitPrompt{.prompt = "blocked", .reject_if_busy = true}),
             ErrorCode::kBusy);
    REQUIRE(run.coordinator
                .Submit(SubmitPrompt{.prompt = "steer during compact",
                                     .delivery = PromptDelivery::kSteer})
                .has_value());
    REQUIRE(run.coordinator.Snapshot().queued_prompts.size() == 1U);
    CHECK(run.coordinator.Snapshot().queued_prompts[0].text ==
          "steer during compact");
    CHECK(run.coordinator.Snapshot().status == SessionStatus::kIdle);

    REQUIRE(PumpUntil(
        loop,
        [&] {
          return run_finished_count == 1 && run.coordinator.turn_settled();
        },
        3s));
    rf_sub.Reset();
    CHECK_FALSE(prompt_ran_during_compact);
    CHECK(LastAssistantText(run.coordinator.Snapshot()) ==
          "handled after compaction");
  }
}

TEST_CASE(
    "PromptQueue: InterruptRun clear_user_queue discards queued prompts") {
  EventLoop loop;
  TempDir ws;
  tools::ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  ManualStreamRuntime manual{77};
  auto c = OpenInMemorySession(loop, manual.Runtime(), pipe, "s-int-clear-q",
                               {.model = "mock-model"});
  StreamRecorder rec{*c};
  std::optional<RunFinished> rf;
  auto sub = OnPatch<RunFinished>(*c, [&](const auto& f) { rf = f; });

  REQUIRE(c->Submit(SubmitPrompt{"in flight"}).has_value());
  REQUIRE(manual.Streams().size() == 1U);
  manual.EmitEvent(manual.Streams()[0].op, TextDelta{"partial"});
  REQUIRE(c->Submit(SubmitPrompt{.prompt = "queued steer",
                                 .delivery = PromptDelivery::kSteer})
              .has_value());
  REQUIRE(c->Submit(SubmitPrompt{.prompt = "queued followup",
                                 .delivery = PromptDelivery::kFollowUp})
              .has_value());
  REQUIRE(c->Snapshot().queued_prompts.size() == 2U);

  REQUIRE(c->Submit(InterruptRun{.clear_user_queue = true}).has_value());
  REQUIRE(rf.has_value());
  CHECK(rf->outcome == RunOutcome::kAborted);
  CHECK(c->Snapshot().last_outcome == RunOutcome::kAborted);
  CHECK(c->Snapshot().queued_prompts.empty());
  CHECK(c->turn_settled());
  CHECK_FALSE(c->HasActiveWork());
  sub.Reset();
  VerifyPatchesMatchSnapshot(rec, c->Snapshot());
}
