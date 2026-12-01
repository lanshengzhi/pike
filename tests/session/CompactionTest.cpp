#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <pike/ai/InferenceRequest.hpp>
#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ModelMessage.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/CompactionConfig.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::MessageRole;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::TextDelta;
using pike::session::CompactionFinished;
using pike::session::CompactSession;
using pike::session::InterruptRun;
using pike::session::PromptDelivery;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RecoveryRetryScheduled;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SubmitPrompt;
using pike::session::SwitchBranch;
using pike::session::SwitchModel;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;
using pike::test::BashCall;
using pike::test::Boundaries;
using pike::test::ManualStreamAdapter;
using pike::test::OpenDurableSession;
using pike::test::OpenInMemorySession;
using pike::test::SessionTestFixture;
using pike::test::SubmitPromptAndWait;
using pike::test::TextTurn;
using pike::test::ToolTurn;

std::string FirstUserRecordId(const pike::session::ReadModelBase& snap) {
  for (const auto& entry : snap.records) {
    if (std::holds_alternative<UserPromptRecord>(entry.record)) {
      return entry.id;
    }
  }
  return {};
}

// Seeds a two-turn durable session and returns its locator plus root/leaf IDs.
struct SeededSession {
  std::string locator;
  std::string first_user_id;
  std::string leaf_id;
};

SeededSession SeedTwoTurnSession(pike::EventLoop& loop,
                                 pike::tools::ToolPipeline& pipeline,
                                 const std::string& session_dir) {
  MockScript script;
  script.turns = {TextTurn(std::string(400, 'y')), TextTurn("tail reply")};
  MockAdapter adapter{std::move(script)};
  auto coord = OpenDurableSession(loop, adapter, pipeline,
                                  SessionOpenSpec::New("seed", session_dir),
                                  {.model = "mock-model"});
  REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{std::string(400, 'x')})
              .has_value());
  REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"tail"}).has_value());
  const auto& snap = coord->Snapshot();
  return SeededSession{
      .locator = snap.session_locator,
      .first_user_id = FirstUserRecordId(snap),
      .leaf_id = snap.active_cursor,
  };
}

}  // namespace

TEST_CASE(
    "Compaction can be interrupted, restarted, or closed while observers are "
    "notified") {
  pike::EventLoop loop;
  pike::test::TempDir ws;
  pike::test::TempSessionDir session_dir;
  pike::tools::ToolPipeline pipeline{loop, {.workspace_root = ws.Path()}};
  const SeededSession seeded =
      SeedTwoTurnSession(loop, pipeline, session_dir.path());

  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.compaction.keep_recent_tokens = 10;

  SUBCASE("interrupting compaction aborts it and releases the session") {
    ManualStreamAdapter adapter;
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::Open(seeded.locator, session_dir.path()), cfg);
    std::vector<CompactionFinished> finishes;
    auto sub = coord->Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* f = std::get_if<CompactionFinished>(&p->payload)) {
          finishes.push_back(*f);
        }
      }
    });

    REQUIRE(coord->Submit(SessionCommand{CompactSession{}}).has_value());
    CHECK(coord->HasActiveWork());
    REQUIRE(coord->Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK_FALSE(coord->HasActiveWork());
    REQUIRE(finishes.size() == 1);
    CHECK(finishes[0].aborted);
  }

  SUBCASE("interrupting branch summarization keeps the current branch active") {
    ManualStreamAdapter adapter;
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::Open(seeded.locator, session_dir.path()), cfg);
    REQUIRE(
        coord
            ->Submit(SessionCommand{SwitchBranch{
                .record_id = seeded.first_user_id, .generate_summary = true}})
            .has_value());
    REQUIRE(coord->Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(coord->Snapshot().active_cursor == seeded.leaf_id);
    CHECK_FALSE(coord->LastRunError().has_value());
  }

  SUBCASE("an observer can start compaction again after it is aborted") {
    ManualStreamAdapter adapter;
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::Open(seeded.locator, session_dir.path()), cfg);
    bool relaunched = false;
    auto sub = coord->Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* f = std::get_if<CompactionFinished>(&p->payload);
            f != nullptr && f->aborted && !relaunched) {
          relaunched = true;
          CHECK(coord->Submit(SessionCommand{CompactSession{}}).has_value());
        }
      }
    });
    REQUIRE(coord->Submit(SessionCommand{CompactSession{}}).has_value());
    REQUIRE(coord->Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(relaunched);
    CHECK(coord->HasActiveWork());
    sub.Reset();
  }

  SUBCASE("an observer can close the session after compaction is aborted") {
    ManualStreamAdapter adapter;
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::Open(seeded.locator, session_dir.path()), cfg);
    pike::session::ReadModelSubscription sub;
    sub = coord->Subscribe([&](const ReadModelEvent& ev) {
      if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
        if (const auto* f = std::get_if<CompactionFinished>(&p->payload);
            f != nullptr && f->aborted) {
          coord.reset();
        }
      }
    });
    REQUIRE(coord->Submit(SessionCommand{CompactSession{}}).has_value());
    REQUIRE(coord->Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(coord == nullptr);
    sub.Reset();
  }
}

TEST_CASE(
    "SessionCoordinator compaction: manual, unknown-window diagnostic, "
    "reactive overflow, and disabled auto-compaction") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;

  SUBCASE("compacts with an unknown context window") {
    MockScript script;
    script.models = {
        {.id = "opaque", .provider = "gw", .context_window = 0},
        {.id = "known", .provider = "gw", .context_window = 128000},
    };
    MockTurn overflow;
    overflow.terminal_error =
        pike::MakeError(pike::ErrorCode::kContextLengthExceeded, "too long");
    script.turns = {
        TextTurn("ans 1"),        TextTurn("ans 2"),     TextTurn("SUM-1"),
        TextTurn("ans 3"),        TextTurn("SUM-2"),     std::move(overflow),
        TextTurn("REACTIVE-SUM"), TextTurn("recovered"),
    };
    MockAdapter adapter{std::move(script)};

    SessionCoordinator::Config cfg;
    cfg.provider = "gw";
    cfg.model = "opaque";
    cfg.compaction.context_window_tokens = 0;
    cfg.compaction.keep_recent_tokens = 11;
    auto coord =
        OpenInMemorySession(loop, adapter, pipeline, "s-manual-diag", cfg);

    auto count_diags = [&]() {
      std::size_t n = 0;
      for (const auto& d : coord->Snapshot().resources.diagnostics) {
        if (d.scope == "compaction") ++n;
      }
      return n;
    };
    CHECK(count_diags() == 1);

    SUBCASE(
        "selecting a model with a known context window clears the diagnostic") {
      REQUIRE(coord->Submit(SessionCommand{SwitchModel{.model = "known"}})
                  .has_value());
      CHECK(count_diags() == 0);
    }

    SUBCASE(
        "manual summaries can be updated and reused during overflow recovery") {
      REQUIRE(
          SubmitPromptAndWait(loop, *coord, SubmitPrompt{"req 1"}).has_value());
      REQUIRE(
          SubmitPromptAndWait(loop, *coord, SubmitPrompt{"req 2"}).has_value());

      // Manual compact #1 & #2 (updates previous summary).
      REQUIRE(
          coord->Submit(SessionCommand{CompactSession{.instructions = "focus"}})
              .has_value());
      REQUIRE(Boundaries(coord->Snapshot()).size() == 1);
      CHECK(Boundaries(coord->Snapshot())[0].summary == "SUM-1");

      REQUIRE(
          SubmitPromptAndWait(loop, *coord, SubmitPrompt{"req 3"}).has_value());
      REQUIRE(coord->Submit(SessionCommand{CompactSession{}}).has_value());
      REQUIRE(Boundaries(coord->Snapshot()).size() == 2);
      CHECK(adapter.Requests()[4].messages[0].content.find("SUM-1") !=
            std::string::npos);

      // Reactive overflow still runs even with unknown context_window.
      REQUIRE(
          SubmitPromptAndWait(loop, *coord, SubmitPrompt{"go"}).has_value());
      REQUIRE(Boundaries(coord->Snapshot()).size() == 3);
      CHECK(Boundaries(coord->Snapshot())[2].summary == "REACTIVE-SUM");
      CHECK(count_diags() == 1);
    }
  }

  SUBCASE("disabled auto-compaction leaves overflow terminal") {
    MockScript script;
    MockTurn overflow;
    overflow.terminal_error =
        pike::MakeError(pike::ErrorCode::kContextLengthExceeded, "too long");
    script.turns = {std::move(overflow)};
    MockAdapter adapter{std::move(script)};
    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.compaction.enabled = false;
    auto coord =
        OpenInMemorySession(loop, adapter, pipeline, "s-disabled", cfg);
    (void)SubmitPromptAndWait(loop, *coord, SubmitPrompt{"hi"});
    CHECK(coord->Snapshot().last_outcome == pike::session::RunOutcome::kError);
    CHECK(Boundaries(coord->Snapshot()).empty());
  }
}

TEST_CASE(
    "SessionCoordinator: proactive compaction preserves steering across JSONL "
    "resume and observation masking shrinks stale tool output") {
  pike::test::TempSessionDir session_dir;
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;

  SUBCASE("steering survives proactive compaction and JSONL resume") {
    const std::string tool_out(400, 'x');
    std::string session_id;
    {
      MockScript script;
      script.turns = {
          ToolTurn({TextDelta{.text = "working"},
                    BashCall("c_big", "printf '" + tool_out + "'")}),
          TextTurn("PROACTIVE SUMMARY"),
          TextTurn("final answer"),
      };
      MockAdapter adapter{std::move(script)};

      // Estimate 1 byte = 1 token; measure schema+system baseline via first
      // request budget headroom.
      std::size_t schema_bytes = 0;
      for (const auto& s : pipeline.ToolSchemas()) {
        schema_bytes +=
            s.name.size() + s.description.size() + s.parameters_json.size();
      }

      SessionCoordinator::Config cfg;
      cfg.model = "mock-model";
      cfg.system_prompt = "You are pike.";
      cfg.compaction.enabled = true;
      cfg.compaction.token_estimator = [](std::string_view s) {
        return s.size();
      };
      cfg.compaction.context_window_tokens =
          cfg.system_prompt.size() + schema_bytes + 300;
      cfg.compaction.reserve_tokens = 50;
      cfg.compaction.keep_recent_tokens = 250;

      auto coord =
          OpenDurableSession(loop, adapter, pipeline,
                             SessionOpenSpec::New("", session_dir.path()), cfg);
      session_id = coord->Snapshot().session_id;

      bool steered = false;
      auto sub = coord->Subscribe([&](const ReadModelEvent& ev) {
        if (steered) return;
        if (const auto* p = std::get_if<ReadModelPatch>(&ev)) {
          if (std::holds_alternative<ToolStarted>(p->payload)) {
            steered = true;
            CHECK(coord
                      ->Submit(SessionCommand{
                          SubmitPrompt{.prompt = "steer me",
                                       .delivery = PromptDelivery::kSteer}})
                      .has_value());
          }
        }
      });

      REQUIRE(
          SubmitPromptAndWait(loop, *coord, SubmitPrompt{"start"}).has_value());
      sub.Reset();
      REQUIRE(Boundaries(coord->Snapshot()).size() == 1);
      CHECK(Boundaries(coord->Snapshot())[0].summary == "PROACTIVE SUMMARY");
      REQUIRE(adapter.Requests().size() == 3);
      bool saw_steer = false;
      for (const auto& m : adapter.Requests()[2].messages) {
        if (m.role == MessageRole::kUser && m.content == "steer me") {
          saw_steer = true;
        }
      }
      CHECK(saw_steer);
    }

    // Resume from JSONL preserves compaction boundary and steered turn.
    MockAdapter resume_adapter{MockScript{}};
    auto reopened = OpenDurableSession(
        loop, resume_adapter, pipeline,
        SessionOpenSpec::WithSessionId(session_id, session_dir.path()),
        {.model = "mock-model"});
    REQUIRE(Boundaries(reopened->Snapshot()).size() == 1);
    CHECK(Boundaries(reopened->Snapshot())[0].summary == "PROACTIVE SUMMARY");
  }

  SUBCASE("stale large tool outputs are masked in later InferenceRequests") {
    const std::string big_payload(3000, 'Z');
    MockScript script;
    script.turns = {
        ToolTurn({BashCall("c_old", "printf '" + big_payload + "'")}),
        TextTurn("turn 1 done"),
        TextTurn("turn 2 done"),
        TextTurn("turn 3 done"),
    };
    MockAdapter adapter{std::move(script)};
    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.compaction.enabled = false;
    cfg.compaction.keep_recent_tokens = 20;
    cfg.compaction.observation_mask_step_tokens = 1;
    auto coord = OpenInMemorySession(loop, adapter, pipeline, "s-mask", cfg);

    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{"run big"}).has_value());
    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{std::string(200, 'a')})
            .has_value());
    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{std::string(200, 'b')})
            .has_value());

    REQUIRE(adapter.Requests().size() == 4);
    bool saw_masked_tool = false;
    for (const auto& msg : adapter.Requests().back().messages) {
      if (msg.role == MessageRole::kTool && msg.tool_call_id == "c_old") {
        CHECK(msg.content.size() < big_payload.size());
        CHECK(msg.content.find("ZZZZZZZZZZ") == std::string::npos);
        saw_masked_tool = true;
      }
    }
    CHECK(saw_masked_tool);
  }
}

TEST_CASE(
    "PromptQueue retains pending prompts when an Interrupt aborts retry "
    "backoff") {
  SessionTestFixture fixture;
  auto& [loop, workspace, pipeline] = fixture;
  MockScript script;
  MockTurn rate_limit;
  rate_limit.terminal_error =
      pike::MakeError(pike::ErrorCode::kRateLimited, "429");
  script.turns = {std::move(rate_limit), TextTurn("later ok")};
  MockAdapter adapter{std::move(script)};

  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.recovery.max_retries = 2;
  cfg.recovery.base_retry_delay = std::chrono::milliseconds{500};
  auto coord =
      OpenInMemorySession(loop, adapter, pipeline, "s-retry-queue", cfg);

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

  (void)SubmitPromptAndWait(loop, *coord, SubmitPrompt{"first"});
  sub.Reset();
  REQUIRE(interrupted);
  CHECK(coord->Snapshot().last_outcome == pike::session::RunOutcome::kAborted);
  REQUIRE(coord->Snapshot().queued_prompts.size() == 1);
  CHECK(coord->Snapshot().queued_prompts.front().text == "queued steer");
}
