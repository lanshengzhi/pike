// What a session is doing besides a Prompt Run is part of the Read Model, so a
// frontend never has to guess it from the commands it sent.
#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/cli/HostProtocol.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

// A two-turn session on disk, so a summary has something to abandon.
struct TwoTurnSession {
  EventLoop loop;
  TempDir ws;
  TempSessionDir dir;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  std::string locator, first_leaf, leaf;

  TwoTurnSession() {
    auto rt =
        ModelRuntime::CreateMock({.turns = {TextTurn("one"), TextTurn("two")}});
    auto c = OpenDurableSession(loop, rt, pipe,
                                SessionOpenSpec::New("s", dir.path()),
                                {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *c, std::string(400, 'x')).has_value());
    first_leaf = c->Snapshot().active_cursor;
    REQUIRE(PromptSync(loop, *c, "second").has_value());
    leaf = c->Snapshot().active_cursor;
    locator = c->Snapshot().session_locator;
  }
  [[nodiscard]] std::unique_ptr<SessionCoordinator> Open(ModelRuntime& rt) {
    SessionCoordinator::Config cfg{.model = "mock-model"};
    cfg.compaction.keep_recent_tokens = 10;
    return OpenDurableSession(loop, rt, pipe,
                              SessionOpenSpec::Open(locator, dir.path()), cfg);
  }
  [[nodiscard]] SwitchBranch SummarizeToFirst() const {
    return {.record_id = first_leaf, .generate_summary = true};
  }
};

}  // namespace

TEST_CASE("Session Activity: a running ! command is in the Read Model") {
  EventLoop loop;
  TempDir ws;
  ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  ManualStreamRuntime m;
  auto c = OpenInMemorySession(loop, m.Runtime(), pipe, "s-ub",
                               {.model = "mock-model"});
  CHECK_FALSE(c->Snapshot().user_bash.has_value());

  SUBCASE("until it ends") {
    REQUIRE(c->Submit(RunUserBash{.command = "echo hi",
                                  .exclude_from_context = true})
                .has_value());
    REQUIRE(c->Snapshot().user_bash.has_value());
    CHECK(c->Snapshot().user_bash->command == "echo hi");
    CHECK(c->Snapshot().user_bash->exclude_from_context);
    REQUIRE(PumpUntil(loop, [&] { return !c->HasActiveWork(); }, 5s));
    CHECK_FALSE(c->Snapshot().user_bash.has_value());
  }
  SUBCASE("until it is interrupted") {
    REQUIRE(c->Submit(RunUserBash{.command = "sleep 20"}).has_value());
    REQUIRE(c->Snapshot().user_bash.has_value());
    REQUIRE(c->Submit(InterruptRun{}).has_value());
    REQUIRE(PumpUntil(loop, [&] { return !c->HasActiveWork(); }, 5s));
    CHECK_FALSE(c->Snapshot().user_bash.has_value());
  }
}

TEST_CASE("Session Activity: a branch summary is in the Read Model") {
  TwoTurnSession s;
  std::vector<BranchSummaryFinished> finished;
  auto record = [&finished](const BranchSummaryFinished& f) {
    finished.push_back(f);
  };

  SUBCASE("until the branch is switched") {
    ManualStreamRuntime m;
    auto c = s.Open(m.Runtime());
    auto sub = OnPatch<BranchSummaryFinished>(*c, record);
    REQUIRE(c->Submit(s.SummarizeToFirst()).has_value());
    CHECK(c->Snapshot().summarizing_branch);
    REQUIRE(m.Streams().size() == 1U);
    m.CompleteStream(m.Streams()[0].op, "what was tried");
    CHECK_FALSE(c->Snapshot().summarizing_branch);
    CHECK(c->Snapshot().active_cursor != s.leaf);
    REQUIRE(finished.size() == 1U);
    CHECK(finished[0].success);
    CHECK_FALSE(finished[0].aborted);
  }
  SUBCASE("until it fails, with the reason") {
    auto rt = ModelRuntime::CreateMock(
        {.turns = {ErrorTurn(ErrorCode::kAuthError, "bad api key")}});
    auto c = s.Open(rt);
    auto sub = OnPatch<BranchSummaryFinished>(*c, record);
    (void)c->Submit(s.SummarizeToFirst());
    REQUIRE(PumpUntil(s.loop, [&] { return !c->HasActiveWork(); }, 5s));
    CHECK_FALSE(c->Snapshot().summarizing_branch);
    CHECK(c->Snapshot().active_cursor == s.leaf);
    REQUIRE(finished.size() == 1U);
    CHECK_FALSE(finished[0].success);
    CHECK_FALSE(finished[0].aborted);
    CheckHas(finished[0].error_message, "bad api key");
  }
  SUBCASE("until it is interrupted") {
    ManualStreamRuntime m;
    auto c = s.Open(m.Runtime());
    auto sub = OnPatch<BranchSummaryFinished>(*c, record);
    REQUIRE(c->Submit(s.SummarizeToFirst()).has_value());
    REQUIRE(c->Submit(InterruptRun{}).has_value());
    CHECK_FALSE(c->Snapshot().summarizing_branch);
    REQUIRE(finished.size() == 1U);
    CHECK_FALSE(finished[0].success);
    CHECK(finished[0].aborted);
  }
  SUBCASE("and an observer may destroy the session at either end") {
    for (const bool at_start : {true, false}) {
      CAPTURE(at_start);
      ManualStreamRuntime m;
      auto c = s.Open(m.Runtime());
      ReadModelSubscription started, ended;
      started = OnPatch<BranchSummaryStarted>(*c, [&](const auto&) {
        if (at_start) c.reset();
      });
      if (c != nullptr) {
        ended =
            OnPatch<BranchSummaryFinished>(*c, [&](const auto&) { c.reset(); });
      }
      REQUIRE(c->Submit(s.SummarizeToFirst()).has_value());
      CHECK((c == nullptr) == at_start);
      if (c != nullptr) REQUIRE(c->Submit(InterruptRun{}).has_value());
      CHECK(c == nullptr);
      started.Reset();
      ended.Reset();
    }
  }
}

TEST_CASE("Session Activity: the Read Model says why it is compacting") {
  TwoTurnSession s;
  ManualStreamRuntime m;
  auto c = s.Open(m.Runtime());
  REQUIRE(c->Submit(CompactSession{}).has_value());
  CHECK(c->Snapshot().recovery.phase == RecoveryPhase::kCompacting);
  CHECK(c->Snapshot().recovery.compaction_reason == "manual");
  REQUIRE(c->Submit(InterruptRun{}).has_value());
  CHECK(c->Snapshot().recovery.compaction_reason.empty());
}

TEST_CASE("Session Activity: External Hosts see it while it lasts") {
  ReadModelBase base;
  const auto patch = [](ReadModelPatchPayload payload) {
    return cli::EncodeHostPatchEvent(ReadModelPatch{.payload = payload});
  };
  for (const std::string_view field :
       {"user_bash", "summarizing_branch", "compaction_reason"}) {
    CheckLacks(cli::EncodeHostSnapshotEvent(base), field);
  }
  base.user_bash =
      ReadUserBash{.command = "make", .exclude_from_context = true};
  base.summarizing_branch = true;
  base.recovery.compaction_reason = "manual";
  CheckContainsAll(
      cli::EncodeHostSnapshotEvent(base),
      {R"("user_bash":{"command":"make",)"
       R"("exclude_from_context":true})",
       R"("summarizing_branch":true)", R"("compaction_reason":"manual")"});
  CheckContainsAll(patch(UserBashStarted{.request_id = "r1", .command = "ls"}),
                   {R"("kind":"user_bash_started")", R"("request_id":"r1")",
                    R"("command":"ls")", R"("exclude_from_context":false)"});
  CheckHas(patch(BranchSummaryStarted{}), R"("kind":"branch_summary_started")");
  CheckContainsAll(patch(BranchSummaryFinished{.success = false,
                                               .error_code = "auth_error",
                                               .error_message = "bad key"}),
                   {R"("kind":"branch_summary_finished")", R"("success":false)",
                    R"("aborted":false)", R"("error_code":"auth_error")",
                    R"("error_message":"bad key")"});
}

TEST_CASE("Session Activity: the Read Model shows exactly the work that runs") {
  enum class Op : std::uint8_t {
    kPrompt,
    kCompact,
    kSummarize,
    kUserBash,
    kFinish,
    kInterrupt,
  };
  constexpr std::array<std::string_view, 6> kNames = {
      "prompt", "compact", "summarize", "user bash", "finish", "interrupt"};
  const auto name = [&](Op op) {
    return std::string{kNames[static_cast<std::size_t>(op)]};
  };
  // Which work the Read Model shows; "several" can never be right.
  const auto shown = [&](const ReadModelBase& s) {
    std::vector<Op> all;
    if (s.status == SessionStatus::kRunning) all.push_back(Op::kPrompt);
    if (s.recovery.phase == RecoveryPhase::kCompacting ||
        !s.recovery.compaction_reason.empty()) {
      all.push_back(Op::kCompact);
    }
    if (s.summarizing_branch) all.push_back(Op::kSummarize);
    if (s.user_bash) all.push_back(Op::kUserBash);
    return all.empty()       ? std::string{"nothing"}
           : all.size() == 1 ? name(all.front())
                             : std::string{"several"};
  };

  property::Property<Op> property;
  property.print = name;
  property.run = [&](const std::vector<Op>& ops) -> std::optional<std::string> {
    EventLoop loop;
    TempDir ws;
    ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
    ManualStreamRuntime m;
    SessionCoordinator::Config cfg{.model = "mock-model"};
    cfg.compaction.keep_recent_tokens = 10;
    auto c = OpenInMemorySession(loop, m.Runtime(), pipe, "s", cfg);
    std::string first_leaf;
    for (const std::string& text : {std::string(400, 'x'), std::string{"b"}}) {
      if (!c->Submit(SubmitPrompt{text})) return "setup prompt refused";
      m.CompleteStream(m.Streams().front().op, "reply");
      if (!PumpUntil(loop, [&] { return !c->HasActiveWork(); }, 5s)) {
        return "setup turn did not end";
      }
      if (first_leaf.empty()) first_leaf = c->Snapshot().active_cursor;
    }

    std::optional<Op> running;  // The model.
    for (const Op op : ops) {
      if (op == Op::kInterrupt) {
        (void)c->Submit(InterruptRun{});
        running.reset();
      } else if (op == Op::kFinish) {
        if (m.Streams().empty()) continue;
        m.CompleteStream(m.Streams().front().op, "done");
        running.reset();
      } else {
        if (running) continue;
        const auto submitted =
            op == Op::kPrompt    ? c->Submit(SubmitPrompt{"more"})
            : op == Op::kCompact ? c->Submit(CompactSession{})
            : op == Op::kSummarize
                ? c->Submit(SwitchBranch{.record_id = first_leaf,
                                         .generate_summary = true})
                : c->Submit(RunUserBash{.command = "sleep 20"});
        // There may be nothing left to compact or summarize.
        const bool started = op == Op::kUserBash || !m.Streams().empty();
        if (submitted && started) running = op;
      }
      if (!running &&
          !PumpUntil(loop, [&] { return !c->HasActiveWork(); }, 5s)) {
        return name(op) + " left work behind";
      }
      const std::string want = running ? name(*running) : "nothing";
      if (const auto got = shown(c->Snapshot()); got != want) {
        return "after " + name(op) + ": shows " + got + ", runs " + want;
      }
    }
    return std::nullopt;
  };
  property::CheckExhaustive<Op>(property,
                                {Op::kPrompt, Op::kCompact, Op::kSummarize,
                                 Op::kUserBash, Op::kFinish, Op::kInterrupt},
                                {.depth = 3});
}
