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
    "resume and context stays strictly append-only") {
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
      // Without provider-measured TokenUsage, tokens_before falls back to the
      // full compiled request estimate (system prompt + tool schemas +
      // records).
      CHECK(Boundaries(coord->Snapshot())[0].tokens_before >
            static_cast<std::int64_t>(cfg.system_prompt.size() + schema_bytes));
      REQUIRE(adapter.Requests().size() == 3);
      // Post-compaction requests keep a single trailing CachePlan breakpoint
      // (`[last_idx]`) rather than pinning at the compaction summary index 0.
      REQUIRE(adapter.Requests()[2].cache.message_breakpoints.size() == 1);
      CHECK(adapter.Requests()[2].cache.message_breakpoints[0] ==
            adapter.Requests()[2].messages.size() - 1);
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

  SUBCASE(
      "large historical tool outputs stay verbatim and byte-identical across "
      "turns without observation masking") {
    const std::string line(60, 'Z');
    MockScript script;
    script.turns = {
        ToolTurn(
            {BashCall("c_old", "i=0; while [ $i -lt 60 ]; do printf '%s\\n' '" +
                                   line + "'; i=$((i+1)); done")}),
        TextTurn("turn 1 done"),
        TextTurn("turn 2 done"),
        TextTurn("turn 3 done"),
    };
    MockAdapter adapter{std::move(script)};
    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.compaction.enabled = false;
    cfg.compaction.keep_recent_tokens = 20;
    auto coord =
        OpenInMemorySession(loop, adapter, pipeline, "s-append-only", cfg);

    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{"run big"}).has_value());
    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{std::string(200, 'a')})
            .has_value());
    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{std::string(200, 'b')})
            .has_value());

    REQUIRE(adapter.Requests().size() == 4);
    const auto& req_after_tool = adapter.Requests()[1];
    const auto& req_final = adapter.Requests()[3];
    REQUIRE(req_final.messages.size() > req_after_tool.messages.size());
    // Every earlier message stays byte-identical (strict append-only KV
    // prefix).
    for (std::size_t i = 0; i < req_after_tool.messages.size(); ++i) {
      CHECK(req_final.messages[i] == req_after_tool.messages[i]);
    }
    bool saw_verbatim_tool = false;
    std::string expected_payload;
    expected_payload.reserve(60 * (line.size() + 1));
    for (int i = 0; i < 60; ++i) {
      expected_payload += line;
      expected_payload.push_back('\n');
    }
    for (const auto& msg : req_final.messages) {
      if (msg.role == MessageRole::kTool && msg.tool_call_id == "c_old") {
        CHECK(msg.content.find(expected_payload) != std::string::npos);
        saw_verbatim_tool = true;
      }
    }
    CHECK(saw_verbatim_tool);
    // Single trailing message breakpoint on every non-empty request.
    for (const auto& req : adapter.Requests()) {
      REQUIRE(req.cache.message_breakpoints.size() == 1);
      CHECK(req.cache.message_breakpoints[0] == req.messages.size() - 1);
    }
  }

  auto make_usage_turn = [](std::string text, pike::ai::TokenUsage usage) {
    MockTurn t;
    t.events = {
        TextDelta{.text = std::move(text)},
        usage,
        pike::ai::StreamFinished{.reason = pike::ai::FinishReason::kStop},
    };
    return t;
  };

  SUBCASE(
      "proactive compaction anchors on provider-measured TokenUsage and resets "
      "at CompactionBoundary") {
    MockScript script;
    script.models = {
        {.id = "long-model", .provider = "gw", .context_window = 100'000},
    };
    script.turns = {
        // Tiny text, but provider reports 85,000 total tokens (> 100K - 16K).
        make_usage_turn("first reply",
                        pike::ai::TokenUsage{
                            .input = 5'000,
                            .output = 1'000,
                            .cache_read = 79'000,
                            .total_tokens = 85'000,
                        }),
        TextTurn("MEASURED SUMMARY"),
        // Post-compaction turn returns small measured usage (no re-compact).
        make_usage_turn("second reply",
                        pike::ai::TokenUsage{
                            .input = 500,
                            .output = 100,
                            .total_tokens = 600,
                        }),
        TextTurn("third reply"),
    };
    MockAdapter adapter{std::move(script)};

    SessionCoordinator::Config cfg;
    cfg.provider = "gw";
    cfg.model = "long-model";
    cfg.compaction.enabled = true;
    cfg.compaction.reserve_tokens = 16'000;
    // Keep only the newest record so the first turn is eligible to compact.
    cfg.compaction.keep_recent_tokens = 1;
    auto coord =
        OpenInMemorySession(loop, adapter, pipeline, "s-usage-anchor", cfg);

    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{"turn 1"}).has_value());
    CHECK(Boundaries(coord->Snapshot()).empty());

    // Turn 2 must trigger proactive compaction from Turn 1's 85K measured usage
    // even though raw text is only a few dozen bytes.
    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{"turn 2"}).has_value());
    REQUIRE(Boundaries(coord->Snapshot()).size() == 1);
    CHECK(Boundaries(coord->Snapshot())[0].summary == "MEASURED SUMMARY");
    CHECK(Boundaries(coord->Snapshot())[0].tokens_before == 85'000);

    // Turn 3 must NOT re-trigger compaction using pre-compaction 85K usage.
    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{"turn 3"}).has_value());
    CHECK(Boundaries(coord->Snapshot()).size() == 1);
  }

  SUBCASE(
      "compaction.model_overrides apply per exact provider/modelId and "
      "re-resolve cleanly across model switches") {
    MockScript script;
    script.models = {
        {.id = "anthropic/big-1m",
         .provider = "openrouter",
         .context_window = 1'000'000},
        {.id = "ordinary-1m",
         .provider = "openrouter",
         .context_window = 1'000'000},
    };
    script.turns = {
        // 650K tokens on big-1m: exceeds 1M - 400K (600K) override threshold.
        make_usage_turn(
            "big turn 1",
            pike::ai::TokenUsage{.input = 650'000, .total_tokens = 650'000}),
        TextTurn("BIG MODEL SUMMARY"),
        make_usage_turn(
            "big turn 2",
            pike::ai::TokenUsage{.input = 20'000, .total_tokens = 20'000}),
        // After switching to ordinary-1m, 650K does NOT exceed 1M - 16K.
        make_usage_turn(
            "ord turn 1",
            pike::ai::TokenUsage{.input = 650'000, .total_tokens = 650'000}),
        TextTurn("ord turn 2"),
    };
    MockAdapter adapter{std::move(script)};

    SessionCoordinator::Config cfg;
    cfg.provider = "openrouter";
    cfg.model = "anthropic/big-1m";
    cfg.compaction.enabled = true;
    cfg.compaction.reserve_tokens = 16'000;
    cfg.compaction.keep_recent_tokens = 1;
    cfg.compaction.model_overrides["openrouter/anthropic/big-1m"] = {
        .reserve_tokens = 400'000,
    };
    auto coord =
        OpenInMemorySession(loop, adapter, pipeline, "s-model-override", cfg);

    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"p1"}).has_value());
    CHECK(Boundaries(coord->Snapshot()).empty());

    // Triggers proactive compaction due to 400K reserve_tokens override.
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"p2"}).has_value());
    REQUIRE(Boundaries(coord->Snapshot()).size() == 1);
    CHECK(Boundaries(coord->Snapshot())[0].summary == "BIG MODEL SUMMARY");

    // Switch to ordinary-1m (no override -> falls back to ordinary 16K).
    REQUIRE(coord->Submit(SessionCommand{SwitchModel{.model = "ordinary-1m"}})
                .has_value());
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"p3"}).has_value());
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"p4"}).has_value());
    // Still only 1 compaction boundary; ordinary-1m did not inherit 400K.
    CHECK(Boundaries(coord->Snapshot()).size() == 1);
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
