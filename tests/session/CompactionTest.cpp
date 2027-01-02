#include "TestDsl.hpp"

#include <chrono>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

struct Seeded {
  std::string locator, first_user_id, leaf_id;
};

Seeded SeedTwoTurns(EventLoop& loop, ToolPipeline& pipe,
                    const std::string& sdir) {
  auto rt = ModelRuntime::CreateMock(
      {.turns = {TextTurn(std::string(400, 'y')), TextTurn("tail reply")}});
  auto c =
      OpenDurableSession(loop, rt, pipe, SessionOpenSpec::New("seed", sdir),
                         {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *c, std::string(400, 'x')).has_value());
  REQUIRE(PromptSync(loop, *c, "tail").has_value());
  const auto& snap = c->Snapshot();
  const auto* u =
      FindRecord<UserPromptRecord>(snap, [](const auto&) { return true; });
  REQUIRE(u != nullptr);
  return {snap.session_locator, u->id, snap.active_cursor};
}

}  // namespace

TEST_CASE("Compaction: interrupt, restart, or destroy inside observers") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  const Seeded s = SeedTwoTurns(loop, pipe, sdir.path());
  SessionCoordinator::Config cfg{.model = "mock-model"};
  cfg.compaction.keep_recent_tokens = 10;
  auto open = [&](ManualStreamRuntime& m) {
    return OpenDurableSession(loop, m.Runtime(), pipe,
                              SessionOpenSpec::Open(s.locator, sdir.path()),
                              cfg);
  };

  SUBCASE("interrupting compaction aborts it and releases the session") {
    ManualStreamRuntime m;
    auto c = open(m);
    std::vector<CompactionFinished> fin;
    auto sub = OnPatch<CompactionFinished>(
        *c, [&](const auto& f) { fin.push_back(f); });
    REQUIRE(c->Submit(CompactSession{}).has_value());
    CHECK(c->HasActiveWork());
    REQUIRE(c->Submit(InterruptRun{}).has_value());
    CHECK_FALSE(c->HasActiveWork());
    REQUIRE(fin.size() == 1);
    CHECK(fin[0].aborted);
  }

  SUBCASE("interrupting branch summarization keeps current branch active") {
    ManualStreamRuntime m;
    auto c = open(m);
    REQUIRE(c->Submit(SwitchBranch{.record_id = s.first_user_id,
                                   .generate_summary = true})
                .has_value());
    REQUIRE(c->Submit(InterruptRun{}).has_value());
    CHECK(c->Snapshot().active_cursor == s.leaf_id);
    CHECK_FALSE(c->LastRunError().has_value());
  }

  SUBCASE("observer can restart or destroy session inside CompactionFinished") {
    {
      ManualStreamRuntime m;
      auto c = open(m);
      bool rel = false;
      auto sub = OnPatch<CompactionFinished>(*c, [&](const auto& f) {
        if (f.aborted && !rel) {
          rel = true;
          CHECK(c->Submit(CompactSession{}).has_value());
        }
      });
      REQUIRE(c->Submit(CompactSession{}).has_value());
      REQUIRE(c->Submit(InterruptRun{}).has_value());
      CHECK(rel);
      CHECK(c->HasActiveWork());
    }
    {
      ManualStreamRuntime m;
      auto c = open(m);
      ReadModelSubscription sub;
      sub = OnPatch<CompactionFinished>(*c, [&](const auto& f) {
        if (f.aborted) c.reset();
      });
      REQUIRE(c->Submit(CompactSession{}).has_value());
      REQUIRE(c->Submit(InterruptRun{}).has_value());
      CHECK(c == nullptr);
      sub.Reset();
    }
  }
}

TEST_CASE("Compaction: overflow on the first prompt has no safe cut") {
  SessionTestFixture f;
  auto rt = ModelRuntime::CreateMock({
      .turns = {ErrorTurn(ErrorCode::kContextLengthExceeded, "too long"),
                TextTurn("summary"), TextTurn("unexpected retry")},
  });
  auto c = OpenInMemorySession(f.loop, rt, f.pipeline, "first-overflow",
                               {.model = "mock-model"});
  const auto result = PromptSync(f.loop, *c, "only question");
  CHECK(rt.Inference().RecordedRequests().size() == 1);
  CHECK(Boundaries(c->Snapshot()).empty());
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code == ErrorCode::kContextLengthExceeded);
  CHECK_FALSE(result.error().message.empty());
}

TEST_CASE(
    "Compaction: a known window too small for the summary stops recovery") {
  SessionTestFixture f;
  auto rt = ModelRuntime::CreateMock({
      .turns = {TextTurn("old answer"),
                ErrorTurn(ErrorCode::kContextLengthExceeded, "too long"),
                TextTurn("unexpected summary"), TextTurn("unexpected retry")},
      .models = {{.id = "small", .provider = "mock", .context_window = 32}},
  });
  auto c = OpenInMemorySession(f.loop, rt, f.pipeline, "small-window",
                               {.model = "small", .provider = "mock"});
  REQUIRE(PromptSync(f.loop, *c, "old question").has_value());
  const auto result = PromptSync(f.loop, *c, "new question");
  CHECK(rt.Inference().RecordedRequests().size() == 2);
  CHECK(Boundaries(c->Snapshot()).empty());
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().code == ErrorCode::kContextLengthExceeded);
}

TEST_CASE("Compaction: failed input stays visible across a later prompt") {
  SessionTestFixture f;
  auto rt = ModelRuntime::CreateMock({
      .turns = {TextTurn("old answer"),
                ErrorTurn(ErrorCode::kInvalidArgument, "bad request"),
                TextTurn("another answer"), TextTurn("summary"),
                TextTurn("resumed")},
  });
  SessionCoordinator::Config cfg{.model = "mock-model"};
  cfg.compaction.keep_recent_tokens = 1;
  auto c = OpenInMemorySession(f.loop, rt, f.pipeline, "failed-input", cfg);
  REQUIRE(PromptSync(f.loop, *c, "old question").has_value());
  REQUIRE_FALSE(PromptSync(f.loop, *c, "unanswered input").has_value());
  REQUIRE(PromptSync(f.loop, *c, "another question").has_value());
  REQUIRE(c->Submit(CompactSession{}).has_value());
  REQUIRE(PromptSync(f.loop, *c, "next").has_value());
  const auto requests = rt.Inference().RecordedRequests();
  REQUIRE(requests.size() == 5);
  CheckHas(requests[3].messages.front().content, "old question");
  CheckLacks(requests[3].messages.front().content, "unanswered input");
  CHECK(std::ranges::any_of(requests[4].messages, [](const auto& message) {
    return message.role == MessageRole::kUser &&
           message.content.contains("unanswered input");
  }));
}

TEST_CASE("Compaction: manual, unknown-window diag, reactive, disabled") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE("unknown-window diagnostic, manual updates, and reactive overflow") {
    auto rt = ModelRuntime::CreateMock({
        .turns = {TextTurn("ans 1"), TextTurn("ans 2"), TextTurn("SUM-1"),
                  TextTurn("ans 3"), TextTurn("SUM-2"),
                  ErrorTurn(ErrorCode::kContextLengthExceeded, "too long"),
                  TextTurn("REACTIVE-SUM"), TextTurn("recovered")},
        .models = {{.id = "opaque", .provider = "gw", .context_window = 0},
                   {.id = "known", .provider = "gw", .context_window = 128000}},
    });
    SessionCoordinator::Config cfg{.model = "opaque", .provider = "gw"};
    cfg.compaction.context_window_tokens = 0;
    cfg.compaction.keep_recent_tokens = 7;
    auto c = OpenInMemorySession(loop, rt, pipe, "s-manual-diag", cfg);
    auto diags = [&] {
      return static_cast<std::size_t>(std::ranges::count_if(
          c->Snapshot().resources.diagnostics,
          [](const auto& d) { return d.scope == "compaction"; }));
    };
    CHECK(diags() == 1);
    SUBCASE("switching to known context window clears diagnostic") {
      REQUIRE(c->Submit(SwitchModel{.model = "known"}).has_value());
      CHECK(diags() == 0);
    }
    SUBCASE("manual summaries chain and reactive overflow recovers") {
      REQUIRE(PromptSync(loop, *c, "req 1").has_value());
      REQUIRE(PromptSync(loop, *c, "req 2").has_value());
      REQUIRE(c->Submit(CompactSession{.instructions = "focus"}).has_value());
      REQUIRE(Boundaries(c->Snapshot()).size() == 1);
      CHECK(Boundaries(c->Snapshot())[0].summary == "SUM-1");
      REQUIRE(PromptSync(loop, *c, "req 3").has_value());
      REQUIRE(c->Submit(CompactSession{}).has_value());
      REQUIRE(Boundaries(c->Snapshot()).size() == 2);
      CHECK(rt.Inference().RecordedRequests()[4].messages[0].content.find(
                "SUM-1") != std::string::npos);
      REQUIRE(PromptSync(loop, *c, "go").has_value());
      REQUIRE(Boundaries(c->Snapshot()).size() == 3);
      CHECK(Boundaries(c->Snapshot())[2].summary == "REACTIVE-SUM");
      CHECK(diags() == 1);
    }
  }

  SUBCASE("disabled auto-compaction leaves overflow terminal") {
    SessionCoordinator::Config cfg{.model = "mock-model"};
    cfg.compaction.enabled = false;
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {ErrorTurn(ErrorCode::kContextLengthExceeded, "too long")}},
        "s-disabled",
        cfg};
    (void)PromptSync(loop, run.coordinator, "hi");
    CHECK(run.coordinator.Snapshot().last_outcome == RunOutcome::kError);
    CHECK(Boundaries(run.coordinator.Snapshot()).empty());
  }
}

TEST_CASE("Compaction: proactive, append-only, usage anchoring, overrides") {
  TempSessionDir sdir;
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE("steering survives proactive compaction and JSONL resume") {
    std::string sid;
    {
      auto rt = ModelRuntime::CreateMock({
          .turns = {TextTurn("old answer"),
                    ToolTurn({TextDelta{"working"},
                              BashCall("c_big", "printf 'tool output'"),
                              TokenUsage{.input = 5'000,
                                         .output = 1'000,
                                         .cache_read = 79'000,
                                         .total_tokens = 85'000}}),
                    TextTurn("PROACTIVE SUMMARY"), TextTurn("final answer")},
          .models = {{.id = "mock-model",
                      .provider = "mock",
                      .context_window = 100'000}},
      });
      SessionCoordinator::Config cfg{.system_prompt = "You are pike.",
                                     .model = "mock-model",
                                     .provider = "mock"};
      cfg.compaction.enabled = true;
      cfg.compaction.reserve_tokens = 16'000;
      cfg.compaction.keep_recent_tokens = 1;
      auto c = OpenDurableSession(loop, rt, pipe,
                                  SessionOpenSpec::New("", sdir.path()), cfg);
      sid = c->Snapshot().session_id;
      REQUIRE(PromptSync(loop, *c, "old question").has_value());
      auto sub = OnFirstPatch<ToolStarted>(*c, [&] {
        CHECK(c->Submit(SubmitPrompt{.prompt = "steer me",
                                     .delivery = PromptDelivery::kSteer})
                  .has_value());
      });
      REQUIRE(PromptSync(loop, *c, "start").has_value());
      sub.Reset();
      const auto b = Boundaries(c->Snapshot());
      REQUIRE(b.size() == 1);
      CHECK(b[0].summary == "PROACTIVE SUMMARY");
      CHECK(b[0].tokens_before >= 85'000);
      const auto reqs = rt.Inference().RecordedRequests();
      REQUIRE(reqs.size() == 4);
      CheckHas(reqs[2].messages.front().content, "old question");
      CheckLacks(reqs[2].messages.front().content, "steer me");
      CheckLacks(reqs[2].messages.front().content, "tool output");
      REQUIRE(reqs[3].cache.message_breakpoints.size() == 1);
      CHECK(reqs[3].cache.message_breakpoints[0] ==
            reqs[3].messages.size() - 1);
      CHECK(std::ranges::any_of(reqs[3].messages, [](const auto& m) {
        return m.role == MessageRole::kUser && m.content == "start";
      }));
      CHECK(std::ranges::any_of(reqs[3].messages, [](const auto& m) {
        return m.role == MessageRole::kTool && m.content == "tool output";
      }));
      CHECK(std::ranges::any_of(reqs[3].messages, [](const auto& m) {
        return m.role == MessageRole::kUser && m.content == "steer me";
      }));
    }
    auto rt2 = ModelRuntime::CreateMock({});
    const auto b = Boundaries(
        OpenDurableSession(loop, rt2, pipe,
                           SessionOpenSpec::WithSessionId(sid, sdir.path()),
                           {.model = "mock-model"})
            ->Snapshot());
    REQUIRE(b.size() == 1);
    CHECK(b[0].summary == "PROACTIVE SUMMARY");
  }

  SUBCASE("large tool outputs stay verbatim and byte-identical across turns") {
    const std::string line(60, 'Z');
    SessionCoordinator::Config cfg{.model = "mock-model"};
    cfg.compaction.enabled = false;
    cfg.compaction.keep_recent_tokens = 20;
    SessionTestFixture::Run run{
        loop,
        pipe,
        {.turns = {ToolTurn({BashCall(
                       "c_old",
                       "i=0; while [ $i -lt 60 ]; do printf '%s\\n' '" + line +
                           "'; i=$((i+1)); done")}),
                   TextTurn("t1"), TextTurn("t2"), TextTurn("t3")}},
        "s-append-only",
        cfg};
    REQUIRE(PromptSync(loop, run.coordinator, "run big").has_value());
    REQUIRE(
        PromptSync(loop, run.coordinator, std::string(200, 'a')).has_value());
    REQUIRE(
        PromptSync(loop, run.coordinator, std::string(200, 'b')).has_value());
    const auto reqs = run.models.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 4);
    const auto &r1 = reqs[1], &rf = reqs[3];
    REQUIRE(rf.messages.size() > r1.messages.size());
    for (std::size_t i = 0; i < r1.messages.size(); ++i) {
      CAPTURE(i);
      CHECK(rf.messages[i] == r1.messages[i]);
    }
    std::string exp;
    for (int i = 0; i < 60; ++i) exp += line + "\n";
    CHECK(std::ranges::any_of(rf.messages, [&](const auto& m) {
      return m.role == MessageRole::kTool && m.tool_call_id == "c_old" &&
             m.content.find(exp) != std::string::npos;
    }));
    for (std::size_t i = 0; i < reqs.size(); ++i) {
      CAPTURE(i);
      REQUIRE(reqs[i].cache.message_breakpoints.size() == 1);
      CHECK(reqs[i].cache.message_breakpoints[0] ==
            reqs[i].messages.size() - 1);
    }
  }

  SUBCASE("usage anchoring and per-model compaction overrides") {
    {
      SessionCoordinator::Config cfg{.model = "long-model", .provider = "gw"};
      cfg.compaction.enabled = true;
      cfg.compaction.reserve_tokens = 16'000;
      cfg.compaction.keep_recent_tokens = 1;
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {UsageTurn("r1", {.input = 5'000,
                                      .output = 1'000,
                                      .cache_read = 79'000,
                                      .total_tokens = 85'000}),
                     TextTurn("MEASURED SUMMARY"),
                     UsageTurn(
                         "r2",
                         {.input = 500, .output = 100, .total_tokens = 600}),
                     TextTurn("r3")},
           .models = {{.id = "long-model",
                       .provider = "gw",
                       .context_window = 100'000}}},
          "s-usage-anchor",
          cfg};
      REQUIRE(PromptSync(loop, run.coordinator, "t1").has_value());
      CHECK(Boundaries(run.coordinator.Snapshot()).empty());
      REQUIRE(PromptSync(loop, run.coordinator, "t2").has_value());
      const auto b = Boundaries(run.coordinator.Snapshot());
      REQUIRE(b.size() == 1);
      CHECK(b[0].summary ==
            "No prior history.\n\n---\n\n**Turn Context (split "
            "turn):**\n\nMEASURED SUMMARY");
      CHECK(b[0].tokens_before == 85'000);
      REQUIRE(PromptSync(loop, run.coordinator, "t3").has_value());
      CHECK(Boundaries(run.coordinator.Snapshot()).size() == 1);
    }
    {
      SessionCoordinator::Config cfg{.model = "anthropic/big-1m",
                                     .provider = "openrouter"};
      cfg.compaction.enabled = true;
      cfg.compaction.reserve_tokens = 16'000;
      cfg.compaction.keep_recent_tokens = 1;
      cfg.compaction.model_overrides["openrouter/anthropic/big-1m"] = {
          .reserve_tokens = 400'000};
      SessionTestFixture::Run run{
          loop,
          pipe,
          {.turns = {UsageTurn("b1",
                               {.input = 650'000, .total_tokens = 650'000}),
                     TextTurn("BIG MODEL SUMMARY"),
                     UsageTurn("b2", {.input = 20'000, .total_tokens = 20'000}),
                     UsageTurn("o1",
                               {.input = 650'000, .total_tokens = 650'000}),
                     TextTurn("o2")},
           .models = {{.id = "anthropic/big-1m",
                       .provider = "openrouter",
                       .context_window = 1'000'000},
                      {.id = "ordinary-1m",
                       .provider = "openrouter",
                       .context_window = 1'000'000}}},
          "s-override",
          cfg};
      REQUIRE(PromptSync(loop, run.coordinator, "p1").has_value());
      CHECK(Boundaries(run.coordinator.Snapshot()).empty());
      REQUIRE(PromptSync(loop, run.coordinator, "p2").has_value());
      REQUIRE(Boundaries(run.coordinator.Snapshot()).size() == 1);
      CHECK(Boundaries(run.coordinator.Snapshot())[0].summary ==
            "No prior history.\n\n---\n\n**Turn Context (split turn):**\n\nBIG "
            "MODEL SUMMARY");
      REQUIRE(run.coordinator.Submit(SwitchModel{.model = "ordinary-1m"})
                  .has_value());
      REQUIRE(PromptSync(loop, run.coordinator, "p3").has_value());
      REQUIRE(PromptSync(loop, run.coordinator, "p4").has_value());
      CHECK(Boundaries(run.coordinator.Snapshot()).size() == 1);
    }
  }

  SUBCASE(
      "ContextHandoffRecord expands after frozen Session Genesis and "
      "summarizes cleanly on compaction") {
    CreateDirectories(sdir.path());
    const std::string path = sdir.path() + "/handoff-compile.jsonl";
    std::string body =
        EncodeSessionHeaderJson("sess-handoff-cmp", "2026-01-01T00:00:00.000Z",
                                ws.Path()) +
        "\n";
    body += EncodeSessionEntryJson(
                "h1", "", "2026-01-01T00:00:01.000Z",
                ContextHandoffRecord{
                    .handoff_id = std::string{"hid-compile-1"},
                    .context = "Imported from Codex thread #42.",
                    .messages =
                        {
                            {.role = "user",
                             .text = "Design the parser for module X."},
                            {.role = "assistant",
                             .text = "Drafted parser skeleton in parser.cpp."},
                            {.role = "user",
                             .text = "Add error recovery for unterminated "
                                     "strings."},
                            {.role = "assistant",
                             .text = "Added recovery and unit tests."},
                        },
                    .timestamp_ms = 100,
                }) +
            "\n";
    WriteFile(path, body);

    auto rt = ModelRuntime::CreateMock(
        {.turns = {TextTurn("Implemented step 2."),
                   TextTurn("HANDOFF COMPACTION SUMMARY"),
                   TextTurn("Continued after compaction.")}});
    SessionCoordinator::Config cfg{.system_prompt = "Frozen genesis prompt",
                                   .model = "mock-model"};
    cfg.compaction.keep_recent_tokens = 10;
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::Open(path, sdir.path()), cfg);

    // Turn 1: frozen Session Genesis + expanded handoff turns + clean first
    // UserPromptRecord.
    REQUIRE(PromptSync(loop, *c, "Proceed with step 2").has_value());
    {
      const auto reqs = rt.Inference().RecordedRequests();
      REQUIRE(reqs.size() == 1U);
      CHECK(reqs[0].system == "Frozen genesis prompt");
      REQUIRE(reqs[0].messages.size() == 5U);
      CHECK(reqs[0].messages[0].role == MessageRole::kUser);
      CHECK(reqs[0].messages[0].content.find(
                "Imported from Codex thread #42.") != std::string::npos);
      CHECK(reqs[0].messages[0].content.find(
                "Design the parser for module X.") != std::string::npos);
      CHECK(reqs[0].messages[1].role == MessageRole::kAssistant);
      CHECK(reqs[0].messages[1].content ==
            "Drafted parser skeleton in parser.cpp.");
      CHECK(reqs[0].messages[2].role == MessageRole::kUser);
      CHECK(reqs[0].messages[2].content ==
            "Add error recovery for unterminated strings.");
      CHECK(reqs[0].messages[3].role == MessageRole::kAssistant);
      CHECK(reqs[0].messages[3].content == "Added recovery and unit tests.");
      CHECK(reqs[0].messages[4].role == MessageRole::kUser);
      CHECK(reqs[0].messages[4].content == "Proceed with step 2");
    }

    // First UserPromptRecord is persisted verbatim without handoff pollution.
    const auto* first_user = FindRecord<UserPromptRecord>(
        c->Snapshot(), [](const UserPromptRecord&) { return true; });
    REQUIRE(first_user != nullptr);
    CHECK(std::get<UserPromptRecord>(*first_user->record).text ==
          "Proceed with step 2");

    // Manual compaction summarizes the handoff record naturally.
    REQUIRE(SubmitAndWaitPatch<CompactionFinished>(
                loop, *c, SessionCommand{CompactSession{}})
                .has_value());
    {
      const auto reqs = rt.Inference().RecordedRequests();
      REQUIRE(reqs.size() == 2U);
      const std::string& sum_prompt = reqs[1].messages.back().content;
      CHECK(sum_prompt.find("Imported from Codex thread #42.") !=
            std::string::npos);
      CHECK(sum_prompt.find("Drafted parser skeleton in parser.cpp.") !=
            std::string::npos);
    }
    const auto bounds = Boundaries(c->Snapshot());
    REQUIRE(bounds.size() == 1U);
    CHECK(bounds[0].summary == "HANDOFF COMPACTION SUMMARY");

    // Subsequent prompt compiles the compaction summary without repeating the
    // compacted handoff messages.
    REQUIRE(PromptSync(loop, *c, "Next step").has_value());
    {
      const auto reqs = rt.Inference().RecordedRequests();
      REQUIRE(reqs.size() == 3U);
      CHECK(reqs[2].messages.front().content.find(
                "HANDOFF COMPACTION SUMMARY") != std::string::npos);
    }
  }
}

TEST_CASE(
    "Compaction: unified CompactionStarted/CompactionCompleted projection, "
    "noop, and /compact slash command") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE(
      "manual compact_session and /compact <instructions> emit unified "
      "patches and noop on already-compact branch") {
    auto rt = ModelRuntime::CreateMock({
        .turns = {TextTurn("ans 1"), TextTurn("ans 2"),
                  TextTurn("MANUAL-SUM-1"), TextTurn("ans 3"),
                  TextTurn("SLASH-SUM-2")},
        .models = {{.id = "mock-model",
                    .provider = "mock",
                    .context_window = 128000}},
    });
    SessionCoordinator::Config cfg{.model = "mock-model", .provider = "mock"};
    cfg.compaction.keep_recent_tokens = 7;
    auto c = OpenInMemorySession(loop, rt, pipe, "s-unified-manual", cfg);

    std::vector<CompactionStarted> started;
    std::vector<CompactionCompleted> completed;
    auto sub_s = OnPatch<CompactionStarted>(
        *c, [&](const auto& p) { started.push_back(p); });
    auto sub_c = OnPatch<CompactionCompleted>(
        *c, [&](const auto& p) { completed.push_back(p); });

    // Empty branch -> noop (never an error).
    REQUIRE(c->Submit(CompactSession{}).has_value());
    REQUIRE(started.size() == 1);
    CHECK(started[0].trigger == "manual");
    REQUIRE(completed.size() == 1);
    CHECK(completed[0].status == "noop");
    CHECK(completed[0].trigger == "manual");
    CHECK(completed[0].compacted_record_count == 0);
    CHECK(completed[0].kept_record_count == 0);
    CHECK(completed[0].before_tokens == completed[0].after_tokens);
    CHECK(completed[0].summary.empty());
    CHECK(completed[0].error.empty());

    // Two turns -> real manual compaction.
    REQUIRE(PromptSync(loop, *c, "req 1").has_value());
    REQUIRE(PromptSync(loop, *c, "req 2").has_value());
    REQUIRE(c->Submit(CompactSession{.instructions = "focus api"}).has_value());
    REQUIRE(started.size() == 2);
    CHECK(started[1].trigger == "manual");
    REQUIRE(completed.size() == 2);
    CHECK(completed[1].status == "completed");
    CHECK(completed[1].trigger == "manual");
    CHECK(completed[1].summary == "MANUAL-SUM-1");
    CHECK(completed[1].before_tokens > 0);
    CHECK(completed[1].after_tokens > 0);
    CHECK(completed[1].compacted_record_count >= 1);
    CHECK(completed[1].kept_record_count >= 1);
    CHECK(completed[1].error.empty());

    // Immediate second manual compact on already-compact branch -> noop.
    REQUIRE(c->Submit(CompactSession{}).has_value());
    REQUIRE(started.size() == 3);
    CHECK(started[2].trigger == "manual");
    REQUIRE(completed.size() == 3);
    CHECK(completed[2].status == "noop");
    CHECK(completed[2].trigger == "manual");
    CHECK(completed[2].compacted_record_count == 0);
    CHECK(completed[2].kept_record_count == completed[1].kept_record_count);
    CHECK(completed[2].before_tokens == completed[2].after_tokens);

    // Native /compact <instructions> via SubmitPrompt.
    REQUIRE(PromptSync(loop, *c, "req 3").has_value());
    REQUIRE(c->Submit(SubmitPrompt{.prompt = "/compact keep decisions"})
                .has_value());
    REQUIRE(started.size() == 4);
    CHECK(started[3].trigger == "manual");
    REQUIRE(completed.size() == 4);
    CHECK(completed[3].status == "completed");
    CHECK(completed[3].trigger == "manual");
    CHECK(completed[3].summary == "SLASH-SUM-2");
    CHECK(completed[3].compacted_record_count >= 1);
    // Verify custom instructions reached the summarization inference request.
    const auto reqs = rt.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 5);
    CHECK(reqs[4].messages[0].content.find("keep decisions") !=
          std::string::npos);
  }

  SUBCASE(
      "proactive threshold and reactive overflow emit trigger and metrics") {
    auto rt = ModelRuntime::CreateMock({
        .turns = {UsageTurn("r1", {.input = 5'000,
                                   .output = 1'000,
                                   .cache_read = 79'000,
                                   .total_tokens = 85'000}),
                  TextTurn("PROACTIVE-SUM"), TextTurn("r2"),
                  ErrorTurn(ErrorCode::kContextLengthExceeded, "too long"),
                  TextTurn("REACTIVE-SUM"), TextTurn("recovered")},
        .models = {{.id = "mock-model",
                    .provider = "mock",
                    .context_window = 100'000}},
    });
    SessionCoordinator::Config cfg{.model = "mock-model", .provider = "mock"};
    cfg.compaction.enabled = true;
    cfg.compaction.reserve_tokens = 16'000;
    cfg.compaction.keep_recent_tokens = 1;
    auto c = OpenInMemorySession(loop, rt, pipe, "s-unified-auto", cfg);

    std::vector<CompactionStarted> started;
    std::vector<CompactionCompleted> completed;
    auto sub_s = OnPatch<CompactionStarted>(
        *c, [&](const auto& p) { started.push_back(p); });
    auto sub_c = OnPatch<CompactionCompleted>(
        *c, [&](const auto& p) { completed.push_back(p); });

    REQUIRE(PromptSync(loop, *c, "turn 1").has_value());
    REQUIRE(PromptSync(loop, *c, "turn 2").has_value());
    REQUIRE(started.size() == 1);
    CHECK(started[0].trigger == "proactive");
    CHECK(started[0].reason == "threshold");
    REQUIRE(completed.size() == 1);
    CHECK(completed[0].status == "completed");
    CHECK(completed[0].trigger == "proactive");
    CHECK(completed[0].summary ==
          "No prior history.\n\n---\n\n**Turn Context (split "
          "turn):**\n\nPROACTIVE-SUM");
    CHECK(completed[0].before_tokens == 85'000);
    CHECK(completed[0].after_tokens > 0);
    CHECK(completed[0].compacted_record_count >= 1);

    REQUIRE(PromptSync(loop, *c, "turn 3 overflow").has_value());
    REQUIRE(started.size() == 2);
    CHECK(started[1].trigger == "reactive");
    CHECK(started[1].reason == "overflow");
    REQUIRE(completed.size() == 2);
    CHECK(completed[1].status == "completed");
    CHECK(completed[1].trigger == "reactive");
    CHECK(completed[1].summary == "REACTIVE-SUM");
    CHECK(completed[1].before_tokens > 0);
    CHECK(completed[1].after_tokens > 0);
    CHECK(completed[1].compacted_record_count >= 1);
  }

  SUBCASE("failed compaction emits CompactionCompleted with status failed") {
    auto rt = ModelRuntime::CreateMock({
        .turns = {TextTurn("ans 1"), TextTurn("ans 2"),
                  ErrorTurn(ErrorCode::kInternal, "summarizer boom")},
        .models = {{.id = "mock-model",
                    .provider = "mock",
                    .context_window = 128000}},
    });
    SessionCoordinator::Config cfg{.model = "mock-model", .provider = "mock"};
    cfg.compaction.keep_recent_tokens = 11;
    auto c = OpenInMemorySession(loop, rt, pipe, "s-unified-fail", cfg);

    std::vector<CompactionCompleted> completed;
    auto sub_c = OnPatch<CompactionCompleted>(
        *c, [&](const auto& p) { completed.push_back(p); });

    REQUIRE(PromptSync(loop, *c, "req 1").has_value());
    REQUIRE(PromptSync(loop, *c, "req 2").has_value());
    CHECK_FALSE(c->Submit(CompactSession{}).has_value());
    REQUIRE(completed.size() == 1);
    CHECK(completed[0].status == "failed");
    CHECK(completed[0].trigger == "manual");
    CHECK(completed[0].error.find("summarizer boom") != std::string::npos);
  }
}

TEST_CASE(
    "Compaction & Branch Summary: file ops tracking, retry, caps, strict "
    "validation, and split-turn") {
  SessionTestFixture f;
  auto& [loop, ws, pipe] = f;

  SUBCASE(
      "cumulative read_files/modified_files across compactions, codemode, "
      "and branch summaries") {
    WriteFileWithParents(ws.Path() + "/a.txt", "alpha\n");
    WriteFileWithParents(ws.Path() + "/b.txt", "beta\n");
    WriteFileWithParents(ws.Path() + "/c.txt", "gamma\n");
    WriteFileWithParents(ws.Path() + "/d.txt", "delta\n");
    WriteFileWithParents(ws.Path() + "/e.txt", "epsilon\n");
    WriteFileWithParents(ws.Path() + "/f.txt", "zeta\n");
    WriteFileWithParents(ws.Path() + "/g.txt", "eta\n");
    WriteFileWithParents(ws.Path() + "/cm_read.txt", "cm-r\n");
    WriteFileWithParents(ws.Path() + "/cm_edit.txt", "cm-old\n");

    auto rt = ModelRuntime::CreateMock({
        .turns =
            {
                // Turn 1: read a, read b, write b (b becomes modified), edit c,
                // read_many [d, e], edit_many [f], plus codemode nested calls.
                ToolTurn({
                    MakeToolCall("c1", "read", R"({"path":"a.txt"})", 0),
                    MakeToolCall("c2", "read", R"({"path":"b.txt"})", 1),
                    MakeToolCall("c3", "write",
                                 R"({"path":"b.txt","content":"beta2\n"})", 2),
                    MakeToolCall(
                        "c4", "edit",
                        R"({"path":"c.txt","old_text":"gamma","new_text":"GAMMA"})",
                        3),
                    MakeToolCall("c5", "read_many",
                                 R"({"paths":["d.txt","e.txt"]})", 4),
                    MakeToolCall(
                        "c6", "edit_many",
                        R"({"files":[{"path":"f.txt","edits":[{"old_text":"zeta","new_text":"ZETA"}]}]})",
                        5),
                    CodemodeCall(
                        "c6_cm",
                        "tools.read({path:'cm_read.txt'}); "
                        "tools.edit({path:'cm_edit.txt',old_text:'cm-old',"
                        "new_text:'cm-new'}); return 'ok';"),
                }),
                TextTurn("turn 1 complete " + std::string(120, 'x')),
                // Turn 2: tail turn kept during compaction 1.
                TextTurn("turn 2 tail " + std::string(120, 'y')),
                // Compaction 1 summary.
                TextTurn("COMPACT-1"),
                // Turn 3: edit a.txt (previously read-only -> moves to
                // modified) and read g.txt.
                ToolTurn({
                    MakeToolCall(
                        "c7", "edit",
                        R"({"path":"a.txt","old_text":"alpha","new_text":"ALPHA"})",
                        0),
                    MakeToolCall("c8", "read", R"({"path":"g.txt"})", 1),
                }),
                TextTurn("turn 3 complete " + std::string(120, 'z')),
                // Turn 4: tail turn kept during compaction 2.
                TextTurn("turn 4 tail " + std::string(120, 'w')),
                // Compaction 2 summary.
                TextTurn("COMPACT-2"),
            },
        .models = {{.id = "mock-model",
                    .provider = "mock",
                    .context_window = 128000}},
    });
    SessionCoordinator::Config cfg{.model = "mock-model", .provider = "mock"};
    cfg.compaction.keep_recent_tokens = 20;
    auto c = OpenInMemorySession(loop, rt, pipe, "s-file-ops", cfg);

    REQUIRE(PromptSync(loop, *c, "step 1").has_value());
    REQUIRE(PromptSync(loop, *c, "step 2").has_value());
    REQUIRE(c->Submit(CompactSession{}).has_value());

    const auto b1 = Boundaries(c->Snapshot());
    REQUIRE(b1.size() == 1U);
    CheckHas(b1[0].summary, "COMPACT-1");
    CheckHas(b1[0].summary,
             "<read-files>\na.txt\ncm_read.txt\nd.txt\ne.txt\n</read-files>");
    CheckHas(b1[0].summary,
             "<modified-files>\nb.txt\nc.txt\ncm_edit.txt\nf.txt\n</"
             "modified-files>");
    auto json_strings = [](const json::Value& obj, std::string_view key) {
      std::vector<std::string> out;
      for (const auto& item : RequireArray(obj, key)) {
        REQUIRE(item.AsString() != nullptr);
        out.push_back(*item.AsString());
      }
      return out;
    };

    const auto d1 = ParseJson(b1[0].details_json);
    CHECK(json_strings(d1, "read_files") ==
          std::vector<std::string>{"a.txt", "cm_read.txt", "d.txt", "e.txt"});
    CHECK(json_strings(d1, "modified_files") ==
          std::vector<std::string>{"b.txt", "c.txt", "cm_edit.txt", "f.txt"});

    REQUIRE(PromptSync(loop, *c, "step 3").has_value());
    REQUIRE(PromptSync(loop, *c, "step 4").has_value());
    REQUIRE(c->Submit(CompactSession{}).has_value());

    const auto b2 = Boundaries(c->Snapshot());
    REQUIRE(b2.size() == 2U);
    CheckHas(b2[1].summary, "COMPACT-2");
    CheckHas(b2[1].summary,
             "<read-files>\ncm_read.txt\nd.txt\ne.txt\ng.txt\n</read-files>");
    CheckHas(b2[1].summary,
             "<modified-files>\na.txt\nb.txt\nc.txt\ncm_edit.txt\nf.txt\n</"
             "modified-files>");
    const auto d2 = ParseJson(b2[1].details_json);
    CHECK(json_strings(d2, "read_files") ==
          std::vector<std::string>{"cm_read.txt", "d.txt", "e.txt", "g.txt"});
    CHECK(json_strings(d2, "modified_files") ==
          std::vector<std::string>{"a.txt", "b.txt", "c.txt", "cm_edit.txt",
                                   "f.txt"});

    // Branch summarization also extracts file ops and persists details_json.
    auto rt_br = ModelRuntime::CreateMock({
        .turns =
            {
                TextTurn("root reply"),
                ToolTurn({
                    MakeToolCall("br1", "read", R"({"path":"a.txt"})", 0),
                    MakeToolCall("br2", "write",
                                 R"({"path":"b.txt","content":"br\n"})", 1),
                }),
                TextTurn("branch exploration"),
                UsageTurn("BRANCH-SUM",
                          {.input = 40, .output = 20, .total_tokens = 60}),
            },
    });
    auto cb = OpenInMemorySession(loop, rt_br, pipe, "s-br-file-ops", cfg);
    REQUIRE(PromptSync(loop, *cb, "root").has_value());
    const std::string root_leaf = cb->Snapshot().active_cursor;
    REQUIRE(PromptSync(loop, *cb, "explore").has_value());
    REQUIRE(cb->Submit(SwitchBranch{.record_id = root_leaf,
                                    .generate_summary = true})
                .has_value());
    const auto* br_rec = FindRecord<BranchSummaryRecord>(
        cb->Snapshot(), [](const auto&) { return true; });
    REQUIRE(br_rec != nullptr);
    const auto& br = std::get<BranchSummaryRecord>(*br_rec->record);
    CheckHas(br.summary, "BRANCH-SUM");
    CheckHas(br.summary, "<read-files>\na.txt\n</read-files>");
    CheckHas(br.summary, "<modified-files>\nb.txt\n</modified-files>");
    const auto br_d = ParseJson(br.details_json);
    CHECK(json_strings(br_d, "read_files") ==
          std::vector<std::string>{"a.txt"});
    CHECK(json_strings(br_d, "modified_files") ==
          std::vector<std::string>{"b.txt"});
  }

  SUBCASE("turning retry off mid-summary stops further attempts") {
    auto rt = ModelRuntime::CreateMock({
        .turns = {TextTurn("ans 1 " + std::string(100, 'a')),
                  TextTurn("ans 2 " + std::string(100, 'b')),
                  ErrorTurn(ErrorCode::kRateLimited, "429 one"),
                  ErrorTurn(ErrorCode::kRateLimited, "429 two"),
                  TextTurn("unreached")},
    });
    SessionCoordinator::Config cfg{.model = "mock-model", .provider = "mock"};
    cfg.compaction.keep_recent_tokens = 20;
    cfg.recovery.max_retries = 3;
    cfg.recovery.base_retry_delay = 1ms;
    auto c = OpenInMemorySession(loop, rt, pipe, "s-sum-retry-off", cfg);
    REQUIRE(PromptSync(loop, *c, "q1").has_value());
    REQUIRE(PromptSync(loop, *c, "q2").has_value());
    const std::size_t before = rt.Inference().RecordedRequests().size();

    REQUIRE(c->Submit(CompactSession{}).has_value());
    // The first retry is already scheduled; only the decision after it changes.
    REQUIRE(c->Submit(SetAutoRetry{.enabled = false}).has_value());
    REQUIRE(PumpUntil(loop, [&] { return !c->HasActiveWork(); }, 3s));
    CHECK(rt.Inference().RecordedRequests().size() == before + 2U);
    CHECK(Boundaries(c->Snapshot()).empty());
  }

  SUBCASE(
      "transient summarization errors retry with backoff; auth fails fast") {
    auto rt = ModelRuntime::CreateMock({
        .turns =
            {
                TextTurn("ans 1 " + std::string(100, 'a')),
                TextTurn("ans 2 " + std::string(100, 'b')),
                ErrorTurn(ErrorCode::kRateLimited, "429 retry"),
                ErrorTurn(ErrorCode::kNetworkError, "socket reset"),
                TextTurn("RETRIED-COMPACT-SUM"),
                TextTurn("branch reply"),
                ErrorTurn(ErrorCode::kTimeout, "timed out"),
                UsageTurn("RETRIED-BRANCH-SUM",
                          {.input = 30, .output = 10, .total_tokens = 40}),
                TextTurn("ans 3 " + std::string(100, 'c')),
                ErrorTurn(ErrorCode::kAuthError, "bad api key"),
            },
    });
    SessionCoordinator::Config cfg{.model = "mock-model", .provider = "mock"};
    cfg.compaction.keep_recent_tokens = 20;
    cfg.recovery.max_retries = 3;
    cfg.recovery.base_retry_delay = 1ms;
    cfg.recovery.max_retry_delay = 5ms;
    auto c = OpenInMemorySession(loop, rt, pipe, "s-sum-retry", cfg);

    REQUIRE(PromptSync(loop, *c, "q1").has_value());
    const std::string leaf1 = c->Snapshot().active_cursor;
    REQUIRE(PromptSync(loop, *c, "q2").has_value());

    REQUIRE(SubmitAndWaitPatch<CompactionFinished>(
                loop, *c, SessionCommand{CompactSession{}})
                .has_value());
    REQUIRE(Boundaries(c->Snapshot()).size() == 1U);
    CHECK(Boundaries(c->Snapshot())[0].summary == "RETRIED-COMPACT-SUM");

    // Branch summarization also retries transient kTimeout.
    REQUIRE(PromptSync(loop, *c, "q-branch").has_value());
    REQUIRE(
        c->Submit(SwitchBranch{.record_id = leaf1, .generate_summary = true})
            .has_value());
    REQUIRE(PumpUntil(loop, [&] { return !c->HasActiveWork(); }, 3s));
    const auto* br_rec = FindRecord<BranchSummaryRecord>(
        c->Snapshot(), [](const auto&) { return true; });
    REQUIRE(br_rec != nullptr);
    CheckHas(std::get<BranchSummaryRecord>(*br_rec->record).summary,
             "RETRIED-BRANCH-SUM");

    // Non-transient kAuthError fails immediately on first attempt (no retry).
    REQUIRE(PromptSync(loop, *c, "q3 " + std::string(100, 'd')).has_value());
    const std::size_t reqs_before = rt.Inference().RecordedRequests().size();
    CHECK_FALSE(c->Submit(CompactSession{}).has_value());
    CHECK(rt.Inference().RecordedRequests().size() == reqs_before + 1U);
  }

  SUBCASE(
      "output ceiling scales with model capacity and digest scales past "
      "32 KiB while truncating oversized tool results") {
    const std::string long_summary(10'000, 'S');
    const std::string big_msg_1(22'000, 'M');
    const std::string big_msg_2(22'000, 'N');
    const std::string big_tool_out(5'000, 'T');
    WriteFileWithParents(ws.Path() + "/big.txt", big_tool_out);

    auto rt = ModelRuntime::CreateMock({
        .turns =
            {
                ToolTurn(
                    {MakeToolCall("r_big", "read", R"({"path":"big.txt"})")}),
                TextTurn(big_msg_1),
                TextTurn(big_msg_2),
                TextTurn("tail reply"),
                TextTurn(long_summary),
            },
        .models = {{.id = "big-cap-model",
                    .provider = "mock",
                    .context_window = 200'000,
                    .max_output_tokens = 32'768}},
    });
    SessionCoordinator::Config cfg{.model = "big-cap-model",
                                   .provider = "mock"};
    cfg.compaction.keep_recent_tokens = 5;
    auto c = OpenInMemorySession(loop, rt, pipe, "s-caps", cfg);

    REQUIRE(PromptSync(loop, *c, "read big").has_value());
    REQUIRE(PromptSync(loop, *c, "more context").has_value());
    REQUIRE(PromptSync(loop, *c, "tail").has_value());
    REQUIRE(c->Submit(CompactSession{}).has_value());

    const auto reqs = rt.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 5U);
    const auto& sum_req = reqs[4];
    // Output ceiling uses model max_output_tokens (32768), NOT hardcoded 2048.
    CHECK(sum_req.sampling.max_tokens == std::optional<std::int32_t>{32768});
    // Input digest holds > 44 KiB of conversation (no 32 KiB drop).
    const std::string& sum_prompt = sum_req.messages[0].content;
    CHECK(sum_prompt.size() > 44'000U);
    CheckHas(sum_prompt, big_msg_1.substr(0, 1000));
    CheckHas(sum_prompt, big_msg_2.substr(0, 1000));
    // Oversized tool result was cleanly truncated with marker.
    CheckHas(sum_prompt, "more bytes truncated]");

    // > 8 KiB summary is NOT truncated.
    const auto bounds = Boundaries(c->Snapshot());
    REQUIRE(bounds.size() == 1U);
    CHECK(bounds[0].summary.size() >= long_summary.size());
    CheckHas(bounds[0].summary, long_summary);
  }

  SUBCASE(
      "rejects truncated (kLength), tool-calling, and empty summary "
      "responses without raw transcript fallback") {
    auto run_bad_summary = [&](MockTurn bad_turn, std::string_view needle) {
      auto rt = ModelRuntime::CreateMock({
          .turns = {TextTurn("ans 1 " + std::string(100, 'a')),
                    TextTurn("ans 2 " + std::string(100, 'b')),
                    std::move(bad_turn)},
      });
      SessionCoordinator::Config cfg{.model = "mock-model"};
      cfg.compaction.keep_recent_tokens = 20;
      auto c = OpenInMemorySession(loop, rt, pipe, "s-bad-sum", cfg);
      REQUIRE(PromptSync(loop, *c, "req 1").has_value());
      REQUIRE(PromptSync(loop, *c, "req 2").has_value());
      const auto res = c->Submit(CompactSession{});
      REQUIRE_FALSE(res.has_value());
      CHECK(res.error().code == ErrorCode::kProtocolError);
      CheckHas(res.error().message, needle);
      CHECK(Boundaries(c->Snapshot()).empty());
    };

    run_bad_summary(
        {.events = {TextDelta{"partial cut"},
                    StreamFinished{.reason = FinishReason::kLength}}},
        "incomplete");
    run_bad_summary(ToolTurn({BashCall("bad_tc", "echo hi")}),
                    "attempted to call a tool");
    run_bad_summary(TextTurn("   \n\t  "), "empty summary");
  }

  SUBCASE(
      "two-step split-turn compaction runs separate history and turn-prefix "
      "calls, merges with separator, and sums token usage") {
    auto rt = ModelRuntime::CreateMock({
        .turns =
            {
                // Turn 1: prior completed history.
                TextTurn("PRIOR-HISTORY-ANSWER " + std::string(120, 'a')),
                // Turn 2: multi-step tool turn that will be split.
                ToolTurn({BashCall("s_tc1", "printf 'step-one-out'")}),
                TextTurn("SPLIT-FINAL-ANSWER " + std::string(200, 'b')),
                // Compaction Call 1: prior history summary.
                UsageTurn("HISTORY-SUMMARY",
                          {.input = 100, .output = 40, .total_tokens = 140}),
                // Compaction Call 2: split turn-prefix summary.
                UsageTurn("TURN-PREFIX-SUMMARY",
                          {.input = 60, .output = 25, .total_tokens = 85}),
            },
    });
    SessionCoordinator::Config cfg{.model = "mock-model", .provider = "mock"};
    // Keep only SPLIT-FINAL-ANSWER (~55 tokens), splitting Turn 2 after
    // User + Assistant(bash) + ToolResult.
    cfg.compaction.keep_recent_tokens = 30;
    auto c = OpenInMemorySession(loop, rt, pipe, "s-split-turn", cfg);

    REQUIRE(PromptSync(loop, *c, "PRIOR-HISTORY-PROMPT").has_value());
    REQUIRE(PromptSync(loop, *c, "SPLIT-TURN-PROMPT").has_value());
    REQUIRE(c->Submit(CompactSession{}).has_value());

    const auto reqs = rt.Inference().RecordedRequests();
    REQUIRE(reqs.size() == 5U);
    // Call 1 summarizes prior history (Turn 1), NOT the split turn prefix.
    CheckHas(reqs[3].messages[0].content, "PRIOR-HISTORY-PROMPT");
    CheckHas(reqs[3].messages[0].content, "PRIOR-HISTORY-ANSWER");
    CHECK(reqs[3].messages[0].content.find("SPLIT-TURN-PROMPT") ==
          std::string::npos);
    // Call 2 summarizes the split turn prefix (Turn 2 before the cut).
    CheckHas(reqs[4].messages[0].content, "SPLIT-TURN-PROMPT");
    CheckHas(reqs[4].messages[0].content, "step-one-out");
    CheckHas(reqs[4].messages[0].content, "## Original Request");

    const auto bounds = Boundaries(c->Snapshot());
    REQUIRE(bounds.size() == 1U);
    CHECK(bounds[0].summary ==
          "HISTORY-SUMMARY\n\n---\n\n**Turn Context (split "
          "turn):**\n\nTURN-PREFIX-SUMMARY");
    REQUIRE(bounds[0].usage.has_value());
    CHECK(bounds[0].usage->input == 160);
    CHECK(bounds[0].usage->output == 65);
    CHECK(bounds[0].usage->total_tokens == 225);
  }
}
