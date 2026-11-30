#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "ConversationHistory.hpp"
#include "JsonlSessionStore.hpp"
#include "LoopbackHttpServer.hpp"
#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"
#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/OpenAiCompatAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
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
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;
using pike::test::BashCall;
using pike::test::CountPatches;
using pike::test::DrainPatches;
using pike::test::SessionTestFixture;
using pike::test::TempDir;
using pike::test::TextTurn;
using pike::test::ToolTurn;

std::vector<std::string> UserMessages(const MockAdapter& adapter) {
  std::vector<std::string> texts;
  for (const auto& req : adapter.Requests()) {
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
pike::session::ReadModelSubscription OnFirst(SessionCoordinator& coord,
                                             Fn&& fn) {
  auto fired = std::make_shared<bool>(false);
  return coord.Subscribe(512, [fired, fn = std::forward<Fn>(fn)](
                                  const ReadModelEvent& ev) mutable {
    const auto* patch = std::get_if<ReadModelPatch>(&ev);
    if (patch != nullptr && !*fired &&
        std::holds_alternative<PayloadT>(patch->payload)) {
      *fired = true;
      fn();
    }
  });
}

std::vector<ReadModelPatch> VerifyPatches(
    pike::session::ReadModelSubscription& sub, const ReadModelBase& snap) {
  ReadModelBase initial{};
  const auto patches = DrainPatches(sub, &initial);
  const auto applied = ApplyReadModelPatches(initial, patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snap);
  return patches;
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
    auto& [adapter, history, coord] = run;
    bool queued = false;
    auto live = OnFirst<ToolStarted>(coord, [&] {
      queued =
          coord.Submit(SessionCommand{SubmitPrompt{.prompt = "check logs"}})
              .has_value();
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    CHECK(queued);
    REQUIRE(adapter.Requests().size() == 2);
    CHECK(adapter.Requests()[1].messages.back().content == "check logs");
    const auto snap = coord.Snapshot();
    CHECK(snap.settled());
    CHECK(snap.prompt_runs == 1);
    CHECK(std::get<UserPromptRecord>(snap.records[5].record).text ==
          "check logs");
    CHECK(std::get<AssistantTurnRecord>(snap.records[6].record).text ==
          "Steered answer.");
    const auto qs = QueueStates(VerifyPatches(live, snap));
    REQUIRE(qs.size() == 2);
    CHECK(qs[0][0].delivery == PromptDelivery::kSteer);
    CHECK(qs[1].empty());
  }

  SUBCASE("follow-up waits until run would settle") {
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "true")}), TextTurn("First."),
                    TextTurn("Follow-up.")};
    SessionTestFixture::Run run{
        loop, pipeline, std::move(script), "s-fu", {.model = "mock-model"}};
    auto& [adapter, history, coord] = run;
    auto live = OnFirst<ToolStarted>(coord, [&] {
      REQUIRE(coord
                  .Submit(SessionCommand{
                      SubmitPrompt{.prompt = "then summarize",
                                   .delivery = PromptDelivery::kFollowUp}})
                  .has_value());
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    REQUIRE(adapter.Requests().size() == 3);
    CHECK(adapter.Requests()[1].messages.size() == 3);
    CHECK(adapter.Requests()[2].messages.back().content == "then summarize");
    const auto snap = coord.Snapshot();
    CHECK(std::get<AssistantTurnRecord>(snap.records[6].record).text ==
          "Follow-up.");
    VerifyPatches(live, snap);
  }

  SUBCASE("mixed steer and follow-up drain one at a time") {
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "true")}), TextTurn("a1"),
                    TextTurn("a2"), TextTurn("a3")};
    SessionTestFixture::Run run{
        loop, pipeline, std::move(script), "s-mixed", {.model = "mock-model"}};
    auto& [adapter, history, coord] = run;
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
    REQUIRE(adapter.Requests().size() == 4);
    CHECK(adapter.Requests()[1].messages.back().content == "steer-1");
    CHECK(adapter.Requests()[2].messages.back().content == "steer-2");
    CHECK(adapter.Requests()[3].messages.back().content == "follow-1");
    const auto patches = VerifyPatches(live, coord.Snapshot());
    CHECK(CountPatches<QueuedPromptsChanged>(patches) == 6);
  }

  SUBCASE("clearing drops pending messages without disturbing run") {
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "true")}), TextTurn("unsteered")};
    SessionTestFixture::Run run{
        loop, pipeline, std::move(script), "s-clear", {.model = "mock-model"}};
    auto& [adapter, history, coord] = run;
    auto live = OnFirst<ToolStarted>(coord, [&] {
      REQUIRE(
          coord.Submit(SessionCommand{SubmitPrompt{"drop me"}}).has_value());
      REQUIRE(coord.Submit(SessionCommand{ClearQueuedPrompts{}}).has_value());
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    const auto users = UserMessages(adapter);
    CHECK(std::find(users.begin(), users.end(), "drop me") == users.end());
    CHECK(QueueStates(VerifyPatches(live, coord.Snapshot())).size() == 2);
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
    auto& [adapter, history, coord] = run;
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
    CHECK(overflow->message.find("prompt queue is full") != std::string::npos);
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
  pike::ai::OpenAiCompatAdapter compat_adapter{
      *transport,
      {.base_url = server.BaseUrl() + "/v1", .require_api_key = false}};
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  pike::session::ConversationHistory history{"s-abort-queue"};
  SessionCoordinator coord{
      loop, compat_adapter, pipeline, history, {.model = "mock-model"}};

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

  auto late = coord.Subscribe(64);
  ReadModelBase late_base{};
  CHECK(DrainPatches(late, &late_base).empty());
  REQUIRE(late_base.queued_prompts.size() == 1);
  CHECK(late_base.queued_prompts[0].text == "check other branch");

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
  auto& [adapter, history, coord] = run;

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
  REQUIRE(adapter.Requests().size() == 3);
  const auto& msgs = adapter.Requests()[2].messages;
  REQUIRE(msgs.size() == 4);
  CHECK(msgs[0].content == "first\n\nsecond");
  CHECK(msgs[3].content == "carry this over");
  const auto snap = coord.Snapshot();
  CHECK(snap.settled());
  CHECK(std::get<AssistantTurnRecord>(snap.records[2].record).stop_reason ==
        "error");
  CHECK(std::get<AssistantTurnRecord>(snap.records[7].record).text ==
        "delivered");
  VerifyPatches(live, snap);
}

TEST_CASE(
    "PromptQueue: journaled steer replays on resume and reentrant subscribe "
    "never duplicates a revision") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;

  SUBCASE("journaled steer persists in commit order and replays on resume") {
    pike::test::TempSessionDir db;
    MockScript script;
    script.turns = {ToolTurn({BashCall("c1", "true")}),
                    TextTurn("steered answer")};
    MockAdapter adapter{std::move(script)};
    auto journal = pike::session::JsonlSessionStore::Open(db.path());
    REQUIRE(journal.has_value());
    auto created =
        pike::session::ConversationHistory::Create(*journal, "queued");
    REQUIRE(created.has_value());
    SessionCoordinator coord{
        loop, adapter, pipeline, *created, {.model = "mock-model"}};
    auto live = OnFirst<ToolStarted>(coord, [&] {
      REQUIRE(coord.Submit(SessionCommand{SubmitPrompt{"journaled steer"}})
                  .has_value());
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    auto snap = journal->LoadSession(created->session_id());
    REQUIRE(snap.has_value());
    REQUIRE(snap->records.size() == 7);
    CHECK(std::get<UserPromptRecord>(snap->records[5].record).text ==
          "journaled steer");
    CHECK(snap->records[5].parent_id == snap->records[4].id);
    CHECK(snap->records[6].parent_id == snap->records[5].id);
    auto resumed = pike::session::ConversationHistory::Load(
        *journal, created->session_id());
    REQUIRE(resumed.has_value());
    CHECK(std::get<UserPromptRecord>(resumed->ActiveRecords()[5]).text ==
          "journaled steer");
    DrainPatches(live);
  }

  SUBCASE(
      "reentrant subscribe inside PromptAdmitted skips already-included rev") {
    MockScript script;
    script.turns = {TextTurn("first"), TextTurn("second")};
    SessionTestFixture::Run run{loop,
                                pipeline,
                                std::move(script),
                                "s-reentrant",
                                {.model = "mock-model"}};
    auto& [adapter, history, coord] = run;
    std::optional<pike::session::ReadModelSubscription> late;
    auto existing = OnFirst<PromptAdmitted>(coord, [&] {
      REQUIRE(coord.Submit(SessionCommand{SubmitPrompt{"queued"}}).has_value());
      late.emplace(coord.Subscribe(512));
    });
    REQUIRE(pike::test::SubmitPromptAndWait(loop, coord, SubmitPrompt{"go"})
                .has_value());
    REQUIRE(late.has_value());
    ReadModelBase initial{};
    const auto patches = DrainPatches(*late, &initial);
    CHECK(initial.revision == 2);
    REQUIRE(!patches.empty());
    CHECK(patches.front().revision == initial.revision + 1);
    const auto applied = ApplyReadModelPatches(initial, patches);
    REQUIRE(applied.has_value());
    CHECK(*applied == coord.Snapshot());
    DrainPatches(existing);
  }
}
