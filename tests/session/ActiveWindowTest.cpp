#include "TestDsl.hpp"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace active_window_test {

using namespace pike;
using namespace pike::session;
using namespace pike::test;
using namespace std::chrono_literals;

// Three finished turns, reopened with a budget that keeps only the last one.
struct ThreeTurns {
  EventLoop loop{};
  TempDir workspace{};
  TempSessionDir sessions{};
  tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  ManualStreamRuntime models{};
  std::unique_ptr<SessionCoordinator> session{};

  ThreeTurns() {
    const std::string pad(400, 'p');
    auto seed_models = ai::ModelRuntime::CreateMock(
        {.turns = {TextTurn("ANSWER-ONE " + pad), TextTurn("ANSWER-TWO " + pad),
                   TextTurn("ANSWER-THREE")}});
    auto seed = OpenDurableSession(
        loop, seed_models, pipeline,
        SessionOpenSpec::New("seed", sessions.path()), {.model = "mock-model"});
    REQUIRE(PromptSync(loop, *seed, "QUESTION-ONE " + pad).has_value());
    REQUIRE(PromptSync(loop, *seed, "QUESTION-TWO " + pad).has_value());
    REQUIRE(PromptSync(loop, *seed, "QUESTION-THREE").has_value());
    const std::string locator = seed->Snapshot().session_locator;
    seed.reset();

    SessionCoordinator::Config config{.model = "mock-model"};
    config.compaction.keep_recent_tokens = 10;
    session = OpenDurableSession(
        loop, models.Runtime(), pipeline,
        SessionOpenSpec::Open(locator, sessions.path()), config);
  }

  void Compact(const std::function<void()>& while_summarizing = {}) {
    REQUIRE(session->Submit(CompactSession{}).has_value());
    REQUIRE(PumpUntil(loop, [&] { return !models.Streams().empty(); }, 5s));
    if (while_summarizing) while_summarizing();
    models.CompleteStream(models.Streams().front().op, "SUMMARY");
    REQUIRE(PumpUntil(loop, [&] { return !session->HasActiveWork(); }, 5s));
    REQUIRE(Boundaries(session->Snapshot()).size() == 1U);
  }

  // The first word of every message the model is sent for the next prompt.
  std::vector<std::string> NextRequest() {
    REQUIRE(
        session->Submit(SubmitPrompt{.prompt = "QUESTION-FOUR"}).has_value());
    REQUIRE(PumpUntil(loop, [&] { return !models.Streams().empty(); }, 5s));
    std::vector<std::string> out;
    for (const auto& message :
         models.Runtime().Inference().RecordedRequests().back().messages) {
      out.push_back(message.content.substr(0, message.content.find(' ')));
    }
    return out;
  }
};

const std::vector<std::string> kLastTurnKept{"[Compaction", "QUESTION-THREE",
                                             "ANSWER-THREE", "QUESTION-FOUR"};

TEST_CASE("Active Window: a record committed while a summary streams") {
  ThreeTurns t;

  SUBCASE("nothing is committed") { t.Compact(); }
  SUBCASE("the session is renamed") {
    t.Compact([&] {
      REQUIRE(t.session->Submit(SetSessionName{.name = "new"}).has_value());
    });
  }
  SUBCASE("the thinking level changes") {
    t.Compact([&] {
      REQUIRE(
          t.session->Submit(SetThinkingLevel{.level = ai::ThinkingLevel::kHigh})
              .has_value());
    });
  }

  CHECK(t.NextRequest() == kLastTurnKept);
}

TEST_CASE("Active Window: a fork that drops a label from the kept records") {
  ThreeTurns t;
  REQUIRE(t.session
              ->Submit(SetEntryLabel{
                  .target_id = t.session->Snapshot().active_cursor,
                  .label = "checkpoint"})
              .has_value());
  t.Compact();
  REQUIRE(
      t.session
          ->Submit(ForkSession{.entry_id = t.session->Snapshot().active_cursor,
                               .at_entry = true})
          .has_value());

  CHECK(t.NextRequest() == kLastTurnKept);
}

TEST_CASE("Active Window: a first-kept id naming no earlier record") {
  EventLoop loop;
  TempDir workspace;
  TempSessionDir sessions;
  tools::ToolPipeline pipeline{loop, {.workspace_root = workspace.Path()}};
  std::string first_kept;
  SUBCASE("empty") {}
  SUBCASE("the boundary's own id") { first_kept = "boundary"; }
  SUBCASE("an id that is not in the file") { first_kept = "lost"; }

  std::string file = EncodeSessionHeaderJson("s", "2026-01-01T00:00:00.000Z",
                                             workspace.Path()) +
                     "\n";
  std::string parent;
  const auto add = [&](const std::string& id, const ConversationRecord& rec) {
    file += EncodeSessionEntryJson(id, parent, "2026-01-01T00:00:01.000Z", rec,
                                   {}) +
            "\n";
    parent = id;
  };
  add("genesis", SessionGenesisRecord{.content = "sys"});
  add("old", UserPromptRecord{.text = "OLD"});
  add("boundary", CompactionBoundaryRecord{.summary = "SUMMARY",
                                           .first_kept_record_id = first_kept});
  add("new", UserPromptRecord{.text = "NEW"});
  CreateDirectories(sessions.path());
  const std::string path = sessions.path() + "/s.jsonl";
  WriteFile(path, file);

  auto models = ai::ModelRuntime::CreateMock({.turns = {TextTurn("ok")}});
  auto session = OpenDurableSession(
      loop, models, pipeline, SessionOpenSpec::Open(path, sessions.path()),
      {.model = "mock-model"});
  std::vector<std::string> shown;
  for (const auto* r : ActiveWindowRecords(session->Snapshot())) {
    shown.push_back(r->id);
  }
  CHECK(shown == std::vector<std::string>{"boundary", "new"});

  REQUIRE(PromptSync(loop, *session, "PROMPT").has_value());
  std::vector<std::string> sent;
  for (const auto& message :
       models.Inference().RecordedRequests().back().messages) {
    sent.push_back(message.content.substr(0, message.content.find(' ')));
  }
  CHECK(sent == std::vector<std::string>{"[Compaction", "NEW", "PROMPT"});
}

}  // namespace active_window_test
