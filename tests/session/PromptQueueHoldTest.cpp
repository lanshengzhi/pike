#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace prompt_queue_hold_test {

using namespace std::chrono_literals;
using namespace pike::session;
using namespace pike::test;
using pike::ErrorCode;
using pike::ai::MockTurn;
using pike::ai::TextDelta;

using Texts = std::vector<std::string>;

Texts Prompts(const SessionCoordinator& session) {
  Texts out;
  for (const auto& entry : session.Snapshot().records) {
    if (const auto* user = std::get_if<UserPromptRecord>(entry.record.get())) {
      out.push_back(user->text);
    }
  }
  return out;
}

Texts Queued(const SessionCoordinator& session) {
  Texts out;
  for (const auto& queued : session.Snapshot().queued_prompts) {
    out.push_back(queued.text);
  }
  return out;
}

struct Rig {
  SessionTestFixture fixture{};
  SessionTestFixture::Run run;

  explicit Rig(std::vector<MockTurn> turns)
      : run(fixture.loop, fixture.pipeline, {.turns = std::move(turns)},
            "s-queue-hold", {.model = "mock-model"}) {}

  SessionCoordinator& session() { return run.coordinator; }

  // Leaves "queued" behind a run that ended without delivering it.
  void StopRunWithQueuedPrompt(bool interrupt) {
    auto during = OnFirstPatch<AssistantTextDelta>(session(), [&] {
      REQUIRE(session().Submit(SubmitPrompt{"queued"}).has_value());
      if (interrupt) REQUIRE(session().Submit(InterruptRun{}).has_value());
    });
    REQUIRE_FALSE(PromptSync(fixture.loop, session(), "first").has_value());
    REQUIRE(Queued(session()) == Texts{"queued"});
  }

  bool Settle() {
    return PumpUntil(
        fixture.loop, [&] { return session().Snapshot().settled(); }, 5s);
  }
};

MockTurn FailingTurn() {
  return ErrorTurn(ErrorCode::kInvalidArgument, "bad request",
                   {TextDelta{"partial"}});
}

}  // namespace prompt_queue_hold_test

using namespace prompt_queue_hold_test;

TEST_CASE("PromptQueue hold: other activities do not release the queue") {
  for (const bool interrupt : {true, false}) {
    CAPTURE(interrupt);
    Rig rig{{FailingTurn(), TextTurn("answer"), TextTurn("answer")}};
    auto& session = rig.session();
    rig.StopRunWithQueuedPrompt(interrupt);

    REQUIRE(SubmitUserBashAndWait(rig.fixture.loop, session,
                                  RunUserBash{.command = "true"})
                .has_value());
    (void)session.Submit(CompactSession{});
    REQUIRE(PumpUntil(
        rig.fixture.loop, [&] { return !session.HasActiveWork(); }, 5s));
    CHECK(Queued(session) == Texts{"queued"});
    CHECK(Prompts(session) == Texts{"first"});

    REQUIRE(PromptSync(rig.fixture.loop, session, "second").has_value());
    CHECK(session.Snapshot().settled());
    CHECK(Prompts(session) == Texts{"first", "second", "queued"});
  }
}

TEST_CASE("PromptQueue hold: a prompt sent during another activity ends it") {
  Rig rig{{FailingTurn(), TextTurn("answer"), TextTurn("answer")}};
  auto& session = rig.session();
  rig.StopRunWithQueuedPrompt(/*interrupt=*/false);

  REQUIRE(session.Submit(RunUserBash{.command = "sleep 0.05"}).has_value());
  REQUIRE(session.Submit(SubmitPrompt{"second"}).has_value());
  CHECK(Queued(session) == Texts{"queued", "second"});
  REQUIRE(rig.Settle());
  CHECK(Prompts(session) == Texts{"first", "queued", "second"});
}

TEST_CASE("PromptQueue hold: an interrupted command keeps the queue") {
  Rig rig{{TextTurn("answer"), TextTurn("answer")}};
  auto& session = rig.session();

  REQUIRE(session.Submit(RunUserBash{.command = "sleep 10"}).has_value());
  REQUIRE(session.Submit(SubmitPrompt{"queued"}).has_value());
  REQUIRE(session.Submit(InterruptRun{}).has_value());
  REQUIRE(PumpUntil(
      rig.fixture.loop, [&] { return !session.HasActiveWork(); }, 5s));
  CHECK(Queued(session) == Texts{"queued"});
  CHECK(Prompts(session).empty());
}

TEST_CASE("PromptQueue: a prompt sent while a run ends still starts") {
  // The record of the failed turn is published after the run took its last look
  // at the queue.
  Rig rig{{FailingTurn(), TextTurn("answer")}};
  auto& session = rig.session();
  bool sent = false;
  auto subscription = OnPatch<RecordAppended>(session, [&](const auto& patch) {
    if (!sent && std::holds_alternative<AssistantTurnRecord>(patch.record)) {
      sent = true;
      REQUIRE(session.Submit(SubmitPrompt{"late"}).has_value());
    }
  });
  REQUIRE(session.Submit(SubmitPrompt{"first"}).has_value());
  REQUIRE(PumpUntil(rig.fixture.loop, [&] { return sent; }, 5s));
  REQUIRE(rig.Settle());
  CHECK(Prompts(session) == Texts{"first", "late"});
}

TEST_CASE("PromptQueue hold: resume, clear, and switch in every order") {
  enum class Op { kResume, kClear, kSwitch };
  const std::vector<std::vector<Op>> orders{
      {Op::kResume, Op::kClear, Op::kSwitch},
      {Op::kResume, Op::kSwitch, Op::kClear},
      {Op::kClear, Op::kResume, Op::kSwitch},
      {Op::kClear, Op::kSwitch, Op::kResume},
      {Op::kSwitch, Op::kResume, Op::kClear},
      {Op::kSwitch, Op::kClear, Op::kResume},
  };

  for (const bool switch_model : {false, true}) {
    CAPTURE(switch_model);
    for (std::size_t order_idx = 0; order_idx < orders.size(); ++order_idx) {
      CAPTURE(order_idx);
      const auto& order = orders[order_idx];

      SessionTestFixture fixture;
      auto models = pike::ai::ModelRuntime::CreateMock({
          .turns = {FailingTurn(), TextTurn("resumed"), TextTurn("extra")},
          .models = {{.id = "model-a", .name = "A", .provider = "mock"},
                     {.id = "model-b", .name = "B", .provider = "mock"}},
      });
      auto session = OpenInMemorySession(fixture.loop, models, fixture.pipeline,
                                         "s-order", {.model = "model-a"});

      {
        auto during = OnFirstPatch<AssistantTextDelta>(*session, [&] {
          REQUIRE(session
                      ->Submit(SubmitPrompt{.prompt = "queued-steer",
                                            .delivery = PromptDelivery::kSteer})
                      .has_value());
          REQUIRE(
              session
                  ->Submit(SubmitPrompt{.prompt = "queued-follow",
                                        .delivery = PromptDelivery::kFollowUp})
                  .has_value());
          REQUIRE(session->Submit(InterruptRun{}).has_value());
        });
        REQUIRE_FALSE(
            PromptSync(fixture.loop, *session, "unfinished").has_value());
      }
      REQUIRE(Queued(*session) == Texts{"queued-steer", "queued-follow"});
      const std::string original_model = session->Snapshot().model;

      bool cleared = false;
      bool switched = false;
      for (const Op op : order) {
        switch (op) {
          case Op::kResume: {
            const auto res = session->Submit(ResumeRun{});
            if (switched && !switch_model) {
              CHECK_FALSE(res.has_value());
              if (!res) CHECK(res.error().code == ErrorCode::kInvalidArgument);
            } else {
              REQUIRE(res.has_value());
              REQUIRE(PumpUntil(
                  fixture.loop,
                  [&] {
                    return session->Snapshot().status == SessionStatus::kIdle;
                  },
                  5s));
              CHECK(session->Snapshot().last_outcome == RunOutcome::kCompleted);
              if (!cleared) {
                CHECK(Queued(*session) ==
                      Texts{"queued-steer", "queued-follow"});
              } else {
                CHECK(Queued(*session).empty());
              }
              CHECK(Prompts(*session) == Texts{"unfinished"});
            }
            break;
          }
          case Op::kClear: {
            REQUIRE(session->Submit(ClearQueuedPrompts{}).has_value());
            cleared = true;
            CHECK(Queued(*session).empty());
            break;
          }
          case Op::kSwitch: {
            const std::string cursor_before = session->Snapshot().active_cursor;
            const auto res =
                switch_model ? session->Submit(SwitchModel{.model = "model-b"})
                             : session->Submit(SwitchBranch{.record_id = ""});
            if (!cleared) {
              CHECK_FALSE(res.has_value());
              if (!res) CHECK(res.error().code == ErrorCode::kBusy);
              CHECK(session->Snapshot().active_cursor == cursor_before);
              CHECK(session->Snapshot().model == original_model);
              CHECK(Queued(*session) == Texts{"queued-steer", "queued-follow"});
            } else {
              REQUIRE(res.has_value());
              switched = true;
              if (switch_model) {
                CHECK(session->Snapshot().model == "model-b");
              } else {
                CHECK(session->Snapshot().active_cursor.empty());
              }
            }
            break;
          }
        }
      }
    }
  }
}

TEST_CASE("PromptQueue hold: CycleModel requires deciding on held input") {
  SessionTestFixture fixture;
  auto models = pike::ai::ModelRuntime::CreateMock({
      .turns = {FailingTurn(), TextTurn("ok")},
      .models = {{.id = "model-a", .name = "A", .provider = "mock"},
                 {.id = "model-b", .name = "B", .provider = "mock"}},
  });
  const auto avail = models.Catalog().AvailableModels();
  models.Catalog().SetScopedModels({{avail[0], {}}, {avail[1], {}}});
  auto session = OpenInMemorySession(fixture.loop, models, fixture.pipeline,
                                     "s-cycle-hold", {.model = "model-a"});
  {
    auto during = OnFirstPatch<AssistantTextDelta>(*session, [&] {
      REQUIRE(session->Submit(SubmitPrompt{"held"}).has_value());
      REQUIRE(session->Submit(InterruptRun{}).has_value());
    });
    REQUIRE_FALSE(PromptSync(fixture.loop, *session, "first").has_value());
  }
  REQUIRE(Queued(*session) == Texts{"held"});

  const auto cycled = session->CycleModel(false);
  CHECK_FALSE(cycled.has_value());
  if (!cycled) CHECK(cycled.error().code == ErrorCode::kBusy);
  CHECK(session->Snapshot().model == "model-a");
  CHECK(Queued(*session) == Texts{"held"});

  REQUIRE(session->Submit(ClearQueuedPrompts{}).has_value());
  const auto cycled_ok = session->CycleModel(false);
  REQUIRE(cycled_ok.has_value());
  CHECK(session->Snapshot().model == "model-b");
}

TEST_CASE(
    "PromptQueue hold: ResumeRun rejects when active branch has no unfinished "
    "work") {
  SessionTestFixture fixture;

  SUBCASE("empty branch") {
    Rig rig{{TextTurn("unused")}};
    const auto res = rig.session().Submit(ResumeRun{});
    CHECK_FALSE(res.has_value());
    if (!res) CHECK(res.error().code == ErrorCode::kInvalidArgument);
  }

  SUBCASE("external context handoff alone") {
    Rig rig{{TextTurn("unused")}};
    REQUIRE(rig.session()
                .InjectHistory(InjectHistory{
                    .context = "External context",
                    .messages = {{.role = "user", .text = "prior"},
                                 {.role = "assistant", .text = "reply"}}})
                .has_value());
    const auto res = rig.session().Submit(ResumeRun{});
    CHECK_FALSE(res.has_value());
    if (!res) CHECK(res.error().code == ErrorCode::kInvalidArgument);
  }

  SUBCASE("normal completed answer") {
    Rig rig{{TextTurn("done"), TextTurn("should not run")}};
    REQUIRE(PromptSync(rig.fixture.loop, rig.session(), "hello").has_value());
    const auto res = rig.session().Submit(ResumeRun{});
    CHECK_FALSE(res.has_value());
    if (!res) CHECK(res.error().code == ErrorCode::kInvalidArgument);
  }

  SUBCASE("text answer cut off by length") {
    pike::ai::MockScript script;
    script.turns.push_back({.events = {TextDelta{"truncated"},
                                       pike::ai::StreamFinished{
                                           pike::ai::FinishReason::kLength}}});
    script.turns.push_back(TextTurn("should not run"));
    SessionTestFixture::Run run{fixture.loop,
                                fixture.pipeline,
                                std::move(script),
                                "s-length",
                                {.model = "mock-model"}};
    REQUIRE(
        PromptSync(fixture.loop, run.coordinator, "write essay").has_value());
    const auto res = run.coordinator.Submit(ResumeRun{});
    CHECK_FALSE(res.has_value());
    if (!res) CHECK(res.error().code == ErrorCode::kInvalidArgument);
  }
}

TEST_CASE(
    "PromptQueue hold: ordinary submission after ResumeRun releases held "
    "input in order") {
  Rig rig{{FailingTurn(), TextTurn("resumed"), TextTurn("d"), TextTurn("b"),
           TextTurn("a"), TextTurn("c")}};
  auto& session = rig.session();
  {
    auto during = OnFirstPatch<AssistantTextDelta>(session, [&] {
      REQUIRE(session
                  .Submit(SubmitPrompt{.prompt = "A",
                                       .delivery = PromptDelivery::kFollowUp})
                  .has_value());
      REQUIRE(session
                  .Submit(SubmitPrompt{.prompt = "B",
                                       .delivery = PromptDelivery::kSteer})
                  .has_value());
      REQUIRE(session
                  .Submit(SubmitPrompt{.prompt = "C",
                                       .delivery = PromptDelivery::kFollowUp})
                  .has_value());
      REQUIRE(session.Submit(InterruptRun{}).has_value());
    });
    REQUIRE_FALSE(PromptSync(rig.fixture.loop, session, "first").has_value());
  }
  REQUIRE(Queued(session) == Texts{"A", "B", "C"});

  // ResumeRun finishes "first" without touching A, B, or C.
  REQUIRE(session.Submit(ResumeRun{}).has_value());
  REQUIRE(PumpUntil(
      rig.fixture.loop,
      [&] { return session.Snapshot().status == SessionStatus::kIdle; }, 5s));
  CHECK(Queued(session) == Texts{"A", "B", "C"});
  CHECK(Prompts(session) == Texts{"first"});

  // Ordinary submission D leads, then held Steering B, then Follow-Ups A, C.
  REQUIRE(PromptSync(rig.fixture.loop, session, "D").has_value());
  CHECK(session.Snapshot().settled());
  CHECK(Prompts(session) == Texts{"first", "D", "B", "A", "C"});
}
