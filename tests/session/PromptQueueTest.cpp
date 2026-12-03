#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "LoopbackHttpServer.hpp"
#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"
#include <pike/ai/ModelRuntime.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ModelRuntime;
using pike::ai::TextDelta;
using pike::session::ApplyReadModelPatches;
using pike::session::AssistantTextDelta;
using pike::session::AssistantTurnRecord;
using pike::session::ClearQueuedPrompts;
using pike::session::InterruptRun;
using pike::session::PromptAdmitted;
using pike::session::PromptDelivery;
using pike::session::QueuedPromptsChanged;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RecoveryRetryScheduled;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;
using pike::test::BashCall;
using pike::test::FindRecord;
using pike::test::SessionTestFixture;
using pike::test::StreamRecorder;
using pike::test::TempDir;
using pike::test::TextTurn;
using pike::test::ToolTurn;

std::vector<std::string> UserMessages(const ModelRuntime& models) {
  std::vector<std::string> texts;
  for (const auto& req : models.Inference().RecordedRequests()) {
    for (const auto& msg : req.messages) {
      if (msg.role == pike::ai::MessageRole::kUser) {
        texts.push_back(msg.content);
      }
    }
  }
  return texts;
}

std::vector<std::vector<pike::session::QueuedPrompt>> QueueStates(
    const std::vector<ReadModelPatch>& patches) {
  std::vector<std::vector<pike::session::QueuedPrompt>> states;
  for (const auto& p : patches) {
    if (const auto* ch = std::get_if<QueuedPromptsChanged>(&p.payload)) {
      states.push_back(ch->prompts);
    }
  }
  return states;
}

template <typename PayloadT, typename Fn>
StreamRecorder OnFirst(SessionCoordinator& coord, Fn&& fn) {
  auto fired = std::make_shared<bool>(false);
  return StreamRecorder{
      coord,
      [fired, fn = std::forward<Fn>(fn)](const ReadModelEvent& ev) mutable {
        const auto* patch = std::get_if<ReadModelPatch>(&ev);
        if (patch != nullptr && !*fired &&
            std::holds_alternative<PayloadT>(patch->payload)) {
          *fired = true;
          fn();
        }
      }};
}

std::vector<ReadModelPatch> VerifyPatches(const StreamRecorder& sub,
                                          const ReadModelBase& snap) {
  const auto& cap = sub.Captured();
  const auto applied = ApplyReadModelPatches(cap.initial, cap.patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snap);
  return cap.patches;
}

}  // namespace

TEST_CASE("PromptQueue: steer, follow-up, mixed drain, clear, and overflow") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;

  SUBCASE("steer mid-run injects before next model request") {
    MockScript script;
    script.turns = {ToolTurn({TextDelta{.text = "Checking. "},
                              BashCall("c1", "true"), BashCall("c2", "true")}),
                    TextTurn("Steered answer.")};
    SessionTestFixture::Run run{
        loop, pipeline, std::move(script), "s-steer", {.model = "mock-model"}};
    auto& [adapter, owned_coordinator, coord] = run;
    bool queued = false;
    auto live = OnFirst<ToolStarted>(coord, [&] {
      queued =
          coord.Submit(SessionCommand{SubmitPrompt{.prompt = "check logs"}})
              .has_value();
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    CHECK(queued);
    REQUIRE(adapter.Inference().RecordedRequests().size() == 2);
    CHECK(adapter.Inference().RecordedRequests()[1].messages.back().content ==
          "check logs");
    const auto snap = coord.Snapshot();
    CHECK(snap.settled());
    CHECK(snap.prompt_runs == 1);
    CHECK(FindRecord<UserPromptRecord>(snap, [](const auto& prompt) {
            return prompt.text == "check logs";
          }) != nullptr);
    CHECK(pike::test::LastAssistantText(snap) == "Steered answer.");
    const auto qs = QueueStates(VerifyPatches(live, snap));
    CHECK(std::ranges::any_of(qs, [](const auto& queue) {
      return std::ranges::any_of(queue, [](const auto& prompt) {
        return prompt.text == "check logs" &&
               prompt.delivery == PromptDelivery::kSteer;
      });
    }));
    CHECK(snap.queued_prompts.empty());
  }

  SUBCASE("follow-up waits until run would settle") {
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "true")}), TextTurn("First."),
                    TextTurn("Follow-up.")};
    SessionTestFixture::Run run{
        loop, pipeline, std::move(script), "s-fu", {.model = "mock-model"}};
    auto& [adapter, owned_coordinator, coord] = run;
    auto live = OnFirst<ToolStarted>(coord, [&] {
      REQUIRE(coord
                  .Submit(SessionCommand{
                      SubmitPrompt{.prompt = "then summarize",
                                   .delivery = PromptDelivery::kFollowUp}})
                  .has_value());
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    REQUIRE(adapter.Inference().RecordedRequests().size() == 3);
    CHECK(adapter.Inference().RecordedRequests()[1].messages.size() == 3);
    CHECK(adapter.Inference().RecordedRequests()[2].messages.back().content ==
          "then summarize");
    const auto snap = coord.Snapshot();
    CHECK(pike::test::LastAssistantText(snap) == "Follow-up.");
    VerifyPatches(live, snap);
  }

  SUBCASE("mixed steer and follow-up drain one at a time") {
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "true")}), TextTurn("a1"),
                    TextTurn("a2"), TextTurn("a3")};
    SessionTestFixture::Run run{
        loop, pipeline, std::move(script), "s-mixed", {.model = "mock-model"}};
    auto& [adapter, owned_coordinator, coord] = run;
    auto live = OnFirst<ToolStarted>(coord, [&] {
      REQUIRE(
          coord.Submit(SessionCommand{SubmitPrompt{"steer-1"}}).has_value());
      REQUIRE(
          coord.Submit(SessionCommand{SubmitPrompt{"steer-2"}}).has_value());
      REQUIRE(
          coord
              .Submit(SessionCommand{SubmitPrompt{
                  .prompt = "follow-1", .delivery = PromptDelivery::kFollowUp}})
              .has_value());
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    REQUIRE(adapter.Inference().RecordedRequests().size() == 4);
    CHECK(adapter.Inference().RecordedRequests()[1].messages.back().content ==
          "steer-1");
    CHECK(adapter.Inference().RecordedRequests()[2].messages.back().content ==
          "steer-2");
    CHECK(adapter.Inference().RecordedRequests()[3].messages.back().content ==
          "follow-1");
    CHECK(coord.Snapshot().queued_prompts.empty());
    VerifyPatches(live, coord.Snapshot());
  }

  SUBCASE("steering outranks a follow-up submitted earlier") {
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "true")}), TextTurn("after steer"),
                    TextTurn("after followup")};
    SessionTestFixture::Run run{loop,
                                pipeline,
                                std::move(script),
                                "s-steer-priority",
                                {.model = "mock-model"}};
    auto& [adapter, owned_coordinator, coord] = run;
    auto live = OnFirst<ToolStarted>(coord, [&] {
      // Queue follow-up first, then steering: steering must still inject first.
      REQUIRE(coord
                  .Submit(SessionCommand{
                      SubmitPrompt{.prompt = "follow-up msg",
                                   .delivery = PromptDelivery::kFollowUp}})
                  .has_value());
      REQUIRE(
          coord
              .Submit(SessionCommand{SubmitPrompt{
                  .prompt = "steer msg", .delivery = PromptDelivery::kSteer}})
              .has_value());
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    REQUIRE(adapter.Inference().RecordedRequests().size() == 3);
    auto has_user = [](const pike::ai::InferenceRequest& req,
                       std::string_view text) {
      for (const auto& m : req.messages) {
        if (m.role == pike::ai::MessageRole::kUser && m.content == text) {
          return true;
        }
      }
      return false;
    };
    CHECK(has_user(adapter.Inference().RecordedRequests()[1], "steer msg"));
    CHECK_FALSE(
        has_user(adapter.Inference().RecordedRequests()[1], "follow-up msg"));
    CHECK(has_user(adapter.Inference().RecordedRequests()[2], "follow-up msg"));
    CHECK(coord.Snapshot().queued_prompts.empty());
    VerifyPatches(live, coord.Snapshot());
  }

  SUBCASE("clearing drops pending messages without disturbing run") {
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "true")}), TextTurn("unsteered")};
    SessionTestFixture::Run run{
        loop, pipeline, std::move(script), "s-clear", {.model = "mock-model"}};
    auto& [adapter, owned_coordinator, coord] = run;
    auto live = OnFirst<ToolStarted>(coord, [&] {
      REQUIRE(
          coord.Submit(SessionCommand{SubmitPrompt{"drop me"}}).has_value());
      REQUIRE(coord.Submit(SessionCommand{ClearQueuedPrompts{}}).has_value());
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    const auto users = UserMessages(adapter);
    CHECK(std::find(users.begin(), users.end(), "drop me") == users.end());
    CHECK(coord.Snapshot().queued_prompts.empty());
    VerifyPatches(live, coord.Snapshot());
  }

  SUBCASE("bounded queue rejects overflow") {
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "true")}), TextTurn("done")};
    SessionTestFixture::Run run{
        loop,
        pipeline,
        std::move(script),
        "s-bound",
        {.model = "mock-model", .max_queued_prompts = 1}};
    auto& [adapter, owned_coordinator, coord] = run;
    std::optional<pike::Error> overflow;
    auto live = OnFirst<ToolStarted>(coord, [&] {
      REQUIRE(coord.Submit(SessionCommand{SubmitPrompt{"kept"}}).has_value());
      const auto rej = coord.Submit(SessionCommand{SubmitPrompt{
          .prompt = "rejected", .delivery = PromptDelivery::kFollowUp}});
      if (!rej.has_value()) {
        overflow = rej.error();
      }
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    REQUIRE(overflow.has_value());
    CHECK(overflow->code == pike::ErrorCode::kInvalidArgument);
    const auto users = UserMessages(adapter);
    CHECK(std::find(users.begin(), users.end(), "kept") != users.end());
    CHECK(std::find(users.begin(), users.end(), "rejected") == users.end());
    VerifyPatches(live, coord.Snapshot());
  }
}

TEST_CASE(
    "PromptQueue: interrupted run keeps queued prompts for late joiners") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::testing::LoopbackHttpServer server{
      loop, [](std::string_view) {
        return pike::testing::HttpResponseScript{.status = 200, .hang = true};
      }};
  REQUIRE(server.ok());
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  pike::ai::RuntimeConfig rcfg;
  rcfg.providers["local"] = {
      .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/v1",
  };
  rcfg.default_provider = "local";
  auto compat_models = ModelRuntime::FromConfig(*transport, std::move(rcfg));
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  auto owned = pike::test::OpenInMemorySession(loop, compat_models, pipeline,
                                               "s-abort-queue",
                                               {.model = "local/mock-model"});
  auto& coord = *owned;

  const auto t1 =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{20}, [&] {
        REQUIRE(coord.Submit(SessionCommand{SubmitPrompt{"check other branch"}})
                    .has_value());
      });
  const auto t2 =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{60}, [&] {
        REQUIRE(coord.Submit(SessionCommand{InterruptRun{}}).has_value());
      });
  const auto run =
      pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"});
  CHECK(!loop.CancelTimer(t1));
  CHECK(!loop.CancelTimer(t2));
  REQUIRE(!run.has_value());
  CHECK(run.error().code == pike::ErrorCode::kCancelled);

  const auto snap = coord.Snapshot();
  CHECK(snap.status == SessionStatus::kIdle);
  CHECK(snap.last_outcome == pike::session::RunOutcome::kAborted);
  CHECK(snap.last_error_code.empty());
  CHECK(snap.last_error_message.empty());
  REQUIRE(snap.queued_prompts.size() == 1);
  CHECK(snap.queued_prompts[0].text == "check other branch");
  CHECK(!snap.settled());

  StreamRecorder late{coord};
  CHECK(late.Captured().patches.empty());
  REQUIRE(late.Captured().initial.queued_prompts.size() == 1);
  CHECK(late.Captured().initial.queued_prompts[0].text == "check other branch");

  REQUIRE(coord.Submit(SessionCommand{ClearQueuedPrompts{}}).has_value());
  CHECK(coord.Snapshot().settled());
}

TEST_CASE(
    "PromptQueue: failed run carries over queued work and reject_if_busy "
    "guards active or leftover prompts") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;

  MockTurn failing;
  failing.events = {TextDelta{.text = "partial "}};
  failing.terminal_error =
      pike::MakeError(pike::ErrorCode::kUpstreamServerError, "mock 500");
  MockScript script;
  script.turns = {std::move(failing), ToolTurn({BashCall("c1", "true")}),
                  TextTurn("delivered")};
  SessionTestFixture::Run run{
      loop, pipeline, std::move(script), "s-carry", {.model = "mock-model"}};
  auto& [adapter, owned_coordinator, coord] = run;

  std::optional<pike::ErrorCode> mid_run_busy;
  auto live = OnFirst<AssistantTextDelta>(coord, [&] {
    const auto busy = coord.Submit(SessionCommand{
        SubmitPrompt{.prompt = "blocked", .reject_if_busy = true}});
    REQUIRE(!busy.has_value());
    mid_run_busy = busy.error().code;
    REQUIRE(coord.Submit(SessionCommand{SubmitPrompt{"carry this over"}})
                .has_value());
  });

  REQUIRE(!pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"first"})
               .has_value());
  CHECK(mid_run_busy == pike::ErrorCode::kBusy);
  REQUIRE(coord.Snapshot().queued_prompts.size() == 1);
  CHECK(!coord.Snapshot().settled());

  // Leftover queued prompt still rejects reject_if_busy callers.
  const auto leftover_busy = coord.Submit(SessionCommand{
      SubmitPrompt{.prompt = "still blocked", .reject_if_busy = true}});
  REQUIRE(!leftover_busy.has_value());
  CHECK(leftover_busy.error().code == pike::ErrorCode::kBusy);

  // Normal next prompt delivers leftover at first injection boundary and
  // coalesces adjacent user prompts after omitting the errored assistant turn.
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"second"})
              .has_value());
  REQUIRE(adapter.Inference().RecordedRequests().size() == 3);
  const auto& msgs = adapter.Inference().RecordedRequests()[2].messages;
  REQUIRE(msgs.size() == 4);
  CHECK(msgs[0].content == "first\n\nsecond");
  CHECK(msgs[3].content == "carry this over");
  const auto snap = coord.Snapshot();
  CHECK(snap.settled());
  CHECK(FindRecord<AssistantTurnRecord>(snap, [](const auto& turn) {
          return turn.stop_reason == "error";
        }) != nullptr);
  CHECK(pike::test::LastAssistantText(snap) == "delivered");
  VerifyPatches(live, snap);
}

TEST_CASE(
    "PromptQueue: journaled steer replays on resume and reentrant subscribe "
    "never duplicates a revision") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;

  SUBCASE("journaled steer persists in commit order and replays on resume") {
    pike::test::TempSessionDir session_dir;
    std::string locator;
    {
      MockScript script;
      script.turns = {ToolTurn({BashCall("c1", "true")}),
                      TextTurn("steered answer")};
      auto adapter = ModelRuntime::CreateMock(std::move(script));
      auto coord = pike::test::OpenDurableSession(
          loop, adapter, pipeline,
          pike::session::SessionOpenSpec::New("queued", session_dir.path()),
          {.model = "mock-model"});
      auto live = OnFirst<ToolStarted>(*coord, [&] {
        REQUIRE(coord->Submit(SessionCommand{SubmitPrompt{"journaled steer"}})
                    .has_value());
      });
      REQUIRE(pike::test::SubmitPromptAndWait(loop, *coord, SubmitPrompt{"go"})
                  .has_value());
      locator = coord->Snapshot().session_locator;
      REQUIRE(!locator.empty());
    }

    auto resume_adapter =
        ModelRuntime::CreateMock(MockScript{.turns = {TextTurn("resumed ok")}});
    auto reopened = pike::test::OpenDurableSession(
        loop, resume_adapter, pipeline,
        pike::session::SessionOpenSpec::Open(locator, session_dir.path()),
        {.model = "mock-model"});
    REQUIRE(pike::test::SubmitPromptAndWait(loop, *reopened,
                                            SubmitPrompt{"after resume"})
                .has_value());
    REQUIRE(resume_adapter.Inference().RecordedRequests().size() == 1);
    bool saw_steered = false;
    for (const auto& msg :
         resume_adapter.Inference().RecordedRequests()[0].messages) {
      if (msg.content == "journaled steer") {
        saw_steered = true;
      }
    }
    CHECK(saw_steered);
  }

  SUBCASE("a new subscriber sees no duplicate or missing revisions") {
    MockScript script;
    script.turns = {TextTurn("first"), TextTurn("second")};
    SessionTestFixture::Run run{loop,
                                pipeline,
                                std::move(script),
                                "s-reentrant",
                                {.model = "mock-model"}};
    auto& [adapter, owned_coordinator, coord] = run;
    std::optional<StreamRecorder> late;
    auto existing = OnFirst<PromptAdmitted>(coord, [&] {
      REQUIRE(coord.Submit(SessionCommand{SubmitPrompt{"queued"}}).has_value());
      late.emplace(coord);
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    REQUIRE(late.has_value());
    const auto& cap = late->Captured();
    REQUIRE(!cap.patches.empty());
    CHECK(cap.patches.front().revision == cap.initial.revision + 1);
    const auto applied = ApplyReadModelPatches(cap.initial, cap.patches);
    REQUIRE(applied.has_value());
    CHECK(*applied == coord.Snapshot());
  }
}

TEST_CASE(
    "Prompt Queue retains pending prompts when an Interrupt aborts retry "
    "backoff") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  MockScript script;
  MockTurn rate_limit;
  rate_limit.terminal_error =
      pike::MakeError(pike::ErrorCode::kRateLimited, "429");
  script.turns = {std::move(rate_limit), TextTurn("later ok")};
  auto adapter = ModelRuntime::CreateMock(std::move(script));

  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.recovery.max_retries = 2;
  cfg.recovery.base_retry_delay = std::chrono::milliseconds{500};
  auto coord = pike::test::OpenInMemorySession(loop, adapter, pipeline,
                                               "s-retry-queue", cfg);

  bool interrupted = false;
  auto sub = coord->Subscribe([&](const ReadModelEvent& ev) {
    if (interrupted) return;
    if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
      if (std::holds_alternative<RecoveryRetryScheduled>(p->payload)) {
        interrupted = true;
        CHECK(coord
                  ->Submit(SessionCommand{
                      SubmitPrompt{.prompt = "queued steer",
                                   .delivery = PromptDelivery::kSteer}})
                  .has_value());
        CHECK(coord->Submit(SessionCommand{InterruptRun{}}).has_value());
      }
    }
  });

  (void)pike::test::SubmitPromptAndWait(loop, *coord, SubmitPrompt{"first"});
  sub.Reset();
  REQUIRE(interrupted);
  CHECK(coord->Snapshot().last_outcome == pike::session::RunOutcome::kAborted);
  REQUIRE(coord->Snapshot().queued_prompts.size() == 1);
  CHECK(coord->Snapshot().queued_prompts.front().text == "queued steer");
}
