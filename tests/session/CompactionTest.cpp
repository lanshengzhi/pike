#include "TestDsl.hpp"

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;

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
    cfg.compaction.keep_recent_tokens = 11;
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
          .turns = {ToolTurn({TextDelta{"working"},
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
      REQUIRE(reqs.size() == 3);
      REQUIRE(reqs[2].cache.message_breakpoints.size() == 1);
      CHECK(reqs[2].cache.message_breakpoints[0] ==
            reqs[2].messages.size() - 1);
      CHECK(std::ranges::any_of(reqs[2].messages, [](const auto& m) {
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
      CHECK(b[0].summary == "MEASURED SUMMARY");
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
            "BIG MODEL SUMMARY");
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
    "Compaction: Plan Mode durability re-emits plan_mode_changed after "
    "boundary") {
  TempDir ws;
  EventLoop loop;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  SessionCoordinator::Config cfg{
      .model = "long-model", .provider = "gw", .plan_mode = true};
  cfg.compaction.enabled = true;
  cfg.compaction.reserve_tokens = 20'000;
  cfg.compaction.keep_recent_tokens = 1;

  SessionTestFixture::Run run{
      loop,
      pipe,
      {.turns = {UsageTurn("r1", {.input = 85'000, .total_tokens = 85'000}),
                 TextTurn("PROACTIVE SUMMARY"),
                 UsageTurn("r2", {.input = 500, .total_tokens = 500}),
                 TextTurn("MANUAL SUMMARY"), TextTurn("r3")},
       .models = {{.id = "long-model",
                   .provider = "gw",
                   .context_window = 100'000}}},
      "s-plan-compact",
      cfg};

  CHECK(run.coordinator.Snapshot().plan_mode);
  CHECK(pipe.EvaluateApprovalRequest(ToolApprovalRequest{
            .tool_name = "write",
            .category = ToolCategory::kEditWorkspace,
            .touches_workspace = true}) == PolicyDisposition::kDeny);

  // Turn 1 commits genesis + initial plan_mode_changed(true) +
  // prompt/assistant.
  REQUIRE(PromptSync(loop, run.coordinator, "t1").has_value());
  // Turn 2 triggers proactive compaction; active plan_mode_changed(true) MUST
  // be re-emitted immediately after the CompactionBoundaryRecord.
  REQUIRE(PromptSync(loop, run.coordinator, "t2").has_value());

  const auto snap_after_proactive = run.coordinator.Snapshot();
  REQUIRE(Boundaries(snap_after_proactive).size() == 1U);
  std::size_t boundary_idx = snap_after_proactive.records.size();
  for (std::size_t i = 0; i < snap_after_proactive.records.size(); ++i) {
    if (snap_after_proactive.records[i].record &&
        std::holds_alternative<CompactionBoundaryRecord>(
            *snap_after_proactive.records[i].record)) {
      boundary_idx = i;
    }
  }
  REQUIRE(boundary_idx + 1U < snap_after_proactive.records.size());
  const auto* post_delta = std::get_if<RuntimeContextDeltaRecord>(
      snap_after_proactive.records[boundary_idx + 1U].record.get());
  REQUIRE(post_delta != nullptr);
  CHECK(post_delta->kind == "plan_mode_changed");
  CHECK(post_delta->details_json == R"({"plan_mode":true})");

  // Manual compaction also re-emits active plan_mode_changed immediately after
  // the boundary.
  REQUIRE(SubmitAndWaitPatch<CompactionFinished>(loop, run.coordinator,
                                                 CompactSession{})
              .has_value());
  const auto snap_after_manual = run.coordinator.Snapshot();
  REQUIRE(Boundaries(snap_after_manual).size() == 2U);
  REQUIRE(snap_after_manual.records.size() >= 2U);
  const auto& last_rec = snap_after_manual.records.back();
  const auto& prev_rec =
      snap_after_manual.records[snap_after_manual.records.size() - 2U];
  CHECK(std::holds_alternative<CompactionBoundaryRecord>(*prev_rec.record));
  const auto* manual_delta =
      std::get_if<RuntimeContextDeltaRecord>(last_rec.record.get());
  REQUIRE(manual_delta != nullptr);
  CHECK(manual_delta->kind == "plan_mode_changed");
  CHECK(manual_delta->details_json == R"({"plan_mode":true})");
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
    cfg.compaction.keep_recent_tokens = 11;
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
    CHECK(completed[0].summary == "PROACTIVE-SUM");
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
