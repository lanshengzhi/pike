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
