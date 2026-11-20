#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ConversationHistory.hpp>
#include <pike/session/ContextCompiler.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/session/JournalWriter.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/RecoveryPolicy.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/session/TurnEngine.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "TempSessionDb.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ToolCall;
using pike::session::AppendBranchSummary;
using pike::session::ApplyReadModelPatches;
using pike::session::AssistantTurnRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionStarted;
using pike::session::ConversationRecord;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RecoveryEvent;
using pike::session::RecoveryPhase;
using pike::session::RecoveryPolicy;
using pike::session::RecoveryRetryCountdown;
using pike::session::RecoveryRetryScheduled;
using pike::session::RecoveryRetryStarted;
using pike::session::RunFinished;
using pike::session::RunOutcome;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::ToolStarted;
using pike::session::TurnEngine;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-recovery-test-XXXXXX";
    char* made = ::mkdtemp(tmpl);
    if (made != nullptr) {
      path_ = made;
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      const std::string cmd = "rm -rf '" + path_ + "'";
      if (std::system(cmd.c_str()) != 0) {
        // Best-effort cleanup.
      }
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

std::string ReadFileText(const std::string& dir, std::string_view name) {
  const std::string path = dir + "/" + std::string{name};
  const int fd = ::open(path.c_str(), O_RDONLY);
  REQUIRE(fd >= 0);
  std::string content;
  char buf[256];
  ssize_t n;
  while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
    content.append(buf, static_cast<std::size_t>(n));
  }
  REQUIRE(::close(fd) == 0);
  return content;
}

ToolCall BashAppend(std::string id, std::string path) {
  return ToolCall{
      .index = 0,
      .id = std::move(id),
      .name = "bash",
      .arguments = "{\"command\":\"printf x >> " + std::move(path) + "\"}"};
}

RecoveryPolicy::Config FastRecovery(std::chrono::milliseconds base,
                                    std::chrono::milliseconds tick,
                                    std::uint32_t max_retries = 2,
                                    std::uint32_t max_compactions = 2) {
  RecoveryPolicy::Config config;
  config.max_retries = max_retries;
  config.max_compactions = max_compactions;
  config.base_retry_delay = base;
  config.max_retry_delay = base * 4;
  config.countdown_tick = tick;
  return config;
}

struct CapturedStream {
  ReadModelBase initial{};
  std::vector<ReadModelPatch> patches{};
  bool saw_base{false};
};

CapturedStream DrainAll(pike::session::ReadModelSubscription& subscription) {
  CapturedStream capture;
  for (ReadModelEvent& event : subscription.Drain()) {
    if (auto* base = std::get_if<ReadModelBase>(&event)) {
      capture.initial = std::move(*base);
      capture.saw_base = true;
    } else {
      capture.patches.push_back(std::get<ReadModelPatch>(std::move(event)));
    }
  }
  return capture;
}

template <typename T>
std::size_t CountPatches(const std::vector<ReadModelPatch>& patches) {
  return static_cast<std::size_t>(std::count_if(
      patches.begin(), patches.end(), [](const ReadModelPatch& patch) {
        return std::holds_alternative<T>(patch.payload);
      }));
}

struct RunStats {
  std::size_t requests{0};
  std::size_t retries{0};
};

RunStats RunRewordedRateLimit(std::string message) {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.terminal_error = pike::MakeError(pike::ErrorCode::kRateLimited,
                                                 std::move(message))},
      MockTurn{.events = {TextDelta{.text = "recovered"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-reword"};
  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.recovery =
      FastRecovery(std::chrono::milliseconds{1}, std::chrono::milliseconds{1});
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  std::size_t retries = 0;
  [[maybe_unused]] auto stream =
      coordinator.Subscribe(256, [&retries](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch != nullptr &&
            std::holds_alternative<RecoveryRetryScheduled>(patch->payload)) {
          ++retries;
        }
      });
  const auto result = coordinator.Submit(SessionCommand{SubmitPrompt{"go"}});
  REQUIRE(result.has_value());
  return RunStats{.requests = adapter.Requests().size(), .retries = retries};
}

}  // namespace

TEST_CASE(
    "TurnEngine: rate-limited failures retry on the reactor timer without "
    "rerunning tools") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  pike::Error rate_limited =
      pike::MakeError(pike::ErrorCode::kRateLimited, "slow down");
  rate_limited.retry_after_ms = 30;
  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "Checking. "},
                          BashAppend("c_append", "side_effects.txt"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.terminal_error = rate_limited},
      MockTurn{.events = {TextDelta{.text = "recovered"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  std::vector<RecoveryEvent> recovery;
  TurnEngine::Config config;
  config.model = "mock-model";
  config.recovery =
      FastRecovery(std::chrono::milliseconds{1}, std::chrono::milliseconds{5});
  TurnEngine engine{loop, adapter, pipeline, config};

  const auto started = pike::EventLoop::Now();
  const auto result = engine.Run(
      "do the work", {}, {},
      [&recovery](const RecoveryEvent& event) { recovery.push_back(event); });
  const auto elapsed = pike::EventLoop::Now() - started;

  REQUIRE(result.has_value());
  CHECK(result->assistant_text == "recovered");
  CHECK(elapsed >= std::chrono::milliseconds{30});
  // The bash side effect ran exactly once (before the failed turn), and the
  // retried request reused the same tool-result transcript.
  CHECK(ReadFileText(workspace.Path(), "side_effects.txt") == "x");
  REQUIRE(adapter.Requests().size() == 3);
  CHECK(adapter.Requests()[1].messages.size() ==
        adapter.Requests()[2].messages.size());
  CHECK(adapter.Requests()[1].messages.back().content.find("exit_code=0") !=
        std::string::npos);

  bool scheduled = false;
  bool countdown = false;
  bool started_retry = false;
  for (const RecoveryEvent& event : recovery) {
    scheduled = scheduled || event.kind == RecoveryEvent::Kind::kRetryScheduled;
    countdown = countdown || event.kind == RecoveryEvent::Kind::kRetryCountdown;
    started_retry =
        started_retry || event.kind == RecoveryEvent::Kind::kRetryStarted;
    if (event.kind == RecoveryEvent::Kind::kRetryScheduled) {
      CHECK(event.error_code == pike::ErrorCode::kRateLimited);
      CHECK(event.attempt == 1);
      CHECK(event.retry_budget == 2);
      CHECK(event.delay_ms == 30);
    }
  }
  CHECK(scheduled);
  CHECK(countdown);
  CHECK(started_retry);
}

TEST_CASE(
    "TurnEngine: retry budget exhaustion returns the last structured error") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  for (int i = 0; i < 3; ++i) {
    MockTurn turn;
    turn.terminal_error = pike::MakeError(pike::ErrorCode::kUpstreamServerError,
                                          "upstream is unavailable");
    script.turns.push_back(std::move(turn));
  }
  MockAdapter adapter{std::move(script)};

  std::size_t retries = 0;
  TurnEngine::Config config;
  config.recovery = FastRecovery(std::chrono::milliseconds{1},
                                 std::chrono::milliseconds{1}, 2);
  TurnEngine engine{loop, adapter, pipeline, config};
  const auto result =
      engine.Run("go", {}, {}, [&retries](const RecoveryEvent& event) {
        if (event.kind == RecoveryEvent::Kind::kRetryScheduled) {
          ++retries;
        }
      });

  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kUpstreamServerError);
  CHECK(adapter.Requests().size() == 3);
  CHECK(retries == 2);
}

TEST_CASE(
    "TurnEngine: context overflow compacts to a smaller request and "
    "continues") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "Checking. "},
                          BashAppend("c_append", "side_effects.txt"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.terminal_error =
                   pike::MakeError(pike::ErrorCode::kContextLengthExceeded,
                                   "maximum context length exceeded")},
      MockTurn{.events = {TextDelta{.text = "finished after compaction"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  std::vector<RecoveryEvent> recovery;
  TurnEngine::Config config;
  config.model = "mock-model";
  config.recovery =
      FastRecovery(std::chrono::milliseconds{1}, std::chrono::milliseconds{1});
  config.summarizer = [](const pike::session::CompactionPlan& plan)
      -> pike::Result<std::string> {
    CHECK(plan.compacted_record_count == 3);
    return std::string{"summary of the prior work"};
  };
  TurnEngine engine{loop, adapter, pipeline, config};

  const auto result = engine.Run(
      "do the work", {}, {},
      [&recovery](const RecoveryEvent& event) { recovery.push_back(event); });

  REQUIRE(result.has_value());
  CHECK(result->assistant_text == "finished after compaction");
  CHECK(ReadFileText(workspace.Path(), "side_effects.txt") == "x");
  REQUIRE(adapter.Requests().size() == 3);
  // The retried request is the compacted context: one summary message only.
  REQUIRE(adapter.Requests()[2].messages.size() == 1);
  CHECK(adapter.Requests()[2].messages[0].content ==
        "[Compaction summary] summary of the prior work");
  CHECK(adapter.Requests()[2].tools.size() == 5);

  bool compaction_started = false;
  for (const RecoveryEvent& event : recovery) {
    if (event.kind == RecoveryEvent::Kind::kCompactionStarted) {
      compaction_started = true;
      CHECK(event.error_code == pike::ErrorCode::kContextLengthExceeded);
      CHECK(event.compactions_used == 1);
    }
  }
  CHECK(compaction_started);

  bool saw_boundary = false;
  for (const ConversationRecord& record : result->new_records) {
    if (const auto* boundary = std::get_if<CompactionBoundaryRecord>(&record)) {
      saw_boundary = true;
      CHECK(boundary->summary == "summary of the prior work");
      CHECK(boundary->compacted_record_count == 3);
    }
  }
  CHECK(saw_boundary);
}

TEST_CASE(
    "SessionCoordinator: retry countdown and attempt count are projected into "
    "the ReadModel") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.terminal_error = pike::MakeError(
                   pike::ErrorCode::kRateLimited,
                   "provider-specific prose that must not be parsed")},
      MockTurn{.events = {TextDelta{.text = "ok"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-retry-projection"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.recovery = FastRecovery(std::chrono::milliseconds{150},
                                 std::chrono::milliseconds{10});
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  std::vector<ReadModelPatch> patches;
  ReadModelBase during_retry{};
  bool sampled = false;
  auto stream = coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr) {
      return;
    }
    patches.push_back(*patch);
    if (!sampled &&
        std::holds_alternative<RecoveryRetryCountdown>(patch->payload)) {
      during_retry = coordinator.Snapshot();
      sampled = true;
    }
  });

  const auto result = coordinator.Submit(SessionCommand{SubmitPrompt{"go"}});
  REQUIRE(result.has_value());
  REQUIRE(sampled);

  // A late observer's Base alone shows the live countdown and attempt count.
  CHECK(during_retry.status == SessionStatus::kRunning);
  CHECK(during_retry.recovery.phase == RecoveryPhase::kRetryScheduled);
  CHECK(during_retry.recovery.retry_attempt == 1);
  CHECK(during_retry.recovery.retry_budget == 2);
  CHECK(during_retry.recovery.retry_delay_ms == 150);
  CHECK(during_retry.recovery.retry_remaining_ms > 0);
  CHECK(during_retry.recovery.retry_remaining_ms <= 150);
  CHECK(during_retry.recovery.error_code == "RateLimited");

  CHECK(CountPatches<RecoveryRetryScheduled>(patches) == 1);
  CHECK(CountPatches<RecoveryRetryCountdown>(patches) >= 1);
  CHECK(CountPatches<RecoveryRetryStarted>(patches) == 1);

  const ReadModelBase final_state = coordinator.Snapshot();
  CHECK(final_state.status == SessionStatus::kIdle);
  CHECK(final_state.recovery.phase == RecoveryPhase::kIdle);
  CHECK(final_state.recovery.retry_attempt == 1);
  CHECK(final_state.recovery.retry_remaining_ms == 0);
  CHECK(final_state.streaming_text.empty());
  CHECK(adapter.Requests().size() == 2);

  CapturedStream captured = DrainAll(stream);
  REQUIRE(captured.saw_base);
  const auto applied =
      ApplyReadModelPatches(captured.initial, captured.patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == final_state);
}

TEST_CASE(
    "SessionCoordinator: overflow commits a boundary to history and journal "
    "without replaying tools") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  auto journal = pike::session::JournalWriter::Open(db.path());
  REQUIRE(journal.has_value());
  auto created =
      pike::session::ConversationHistory::Create(*journal, "compaction");
  REQUIRE(created.has_value());
  pike::session::ConversationHistory history = std::move(*created);

  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "Checking. "},
                          BashAppend("c_append", "side_effects.txt"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.terminal_error =
                   pike::MakeError(pike::ErrorCode::kContextLengthExceeded,
                                   "context window is full")},
      MockTurn{
          .events = {TextDelta{.text =
                                   "Work summary: the file was appended once."},
                     StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "done"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.compaction.max_digest_bytes = 4096;
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  std::vector<ReadModelPatch> patches;
  auto stream =
      coordinator.Subscribe(512, [&patches](const ReadModelEvent& event) {
        if (const auto* patch = std::get_if<ReadModelPatch>(&event)) {
          patches.push_back(*patch);
        }
      });

  const auto result = coordinator.Submit(SessionCommand{SubmitPrompt{"go"}});
  REQUIRE(result.has_value());

  // Completed tool side effects are durable and never replayed.
  CHECK(ReadFileText(workspace.Path(), "side_effects.txt") == "x");
  CHECK(CountPatches<ToolStarted>(patches) == 1);
  CHECK(CountPatches<CompactionStarted>(patches) == 1);

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  CHECK(snapshot.recovery.compaction_count == 1);
  CHECK(snapshot.recovery.phase == RecoveryPhase::kIdle);

  bool saw_boundary = false;
  for (const pike::session::ReadRecord& record : snapshot.records) {
    if (const auto* boundary =
            std::get_if<CompactionBoundaryRecord>(&record.record)) {
      saw_boundary = true;
      CHECK(boundary->summary == "Work summary: the file was appended once.");
      CHECK(boundary->compacted_record_count == 3);
    }
  }
  CHECK(saw_boundary);

  auto persisted = journal->LoadSession(history.session_id());
  REQUIRE(persisted.has_value());
  bool persisted_boundary = false;
  for (const pike::session::StoredRecord& stored : persisted->records) {
    if (const auto* boundary =
            std::get_if<CompactionBoundaryRecord>(&stored.record)) {
      persisted_boundary = true;
      CHECK(boundary->summary == "Work summary: the file was appended once.");
      CHECK(boundary->compacted_record_count == 3);
    }
  }
  CHECK(persisted_boundary);

  // A fresh process that reloads the journal compiles the smaller context
  // from the boundary, not the discarded pre-compaction records.
  auto reloaded =
      pike::session::ConversationHistory::Load(*journal, history.session_id());
  REQUIRE(reloaded.has_value());
  const pike::session::ContextCompiler compiler;
  const auto resumed_request = compiler.Compile("", *reloaded);
  REQUIRE(resumed_request.messages.size() == 2);
  CHECK(resumed_request.messages[0].content ==
        "[Compaction summary] Work summary: the file was appended once.");
  CHECK(resumed_request.messages[1].content == "done");

  REQUIRE(adapter.Requests().size() == 4);
  // The summarizer is a stateless request with no tools and only the bounded
  // digest, so it is smaller than the failed model request.
  CHECK(adapter.Requests()[2].tools.empty());
  CHECK(adapter.Requests()[2].system.find("compaction summarizer") !=
        std::string::npos);
  REQUIRE(adapter.Requests()[2].messages.size() == 1);
  CHECK(adapter.Requests()[2].messages[0].content.find("printf x") !=
        std::string::npos);
  // The continued run recompiled a smaller request from the boundary.
  REQUIRE(adapter.Requests()[3].messages.size() == 1);
  CHECK(adapter.Requests()[3].messages[0].content ==
        "[Compaction summary] Work summary: the file was appended once.");
  CHECK(adapter.Requests()[3].tools.size() == 5);

  CapturedStream captured = DrainAll(stream);
  REQUIRE(captured.saw_base);
  const auto applied =
      ApplyReadModelPatches(captured.initial, captured.patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snapshot);
}

TEST_CASE(
    "SessionCoordinator: reworded provider error text preserves retry "
    "behavior") {
  const RunStats first =
      RunRewordedRateLimit("FreeUsageLimitError: monthly usage limit reached");
  const RunStats second =
      RunRewordedRateLimit("the gateway said: try again later");

  CHECK(first.requests == 2);
  CHECK(second.requests == 2);
  CHECK(first.retries == 1);
  CHECK(second.retries == 1);
}

TEST_CASE(
    "SessionCoordinator: interrupt during retry backoff ends the run without "
    "waiting") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.terminal_error =
                   pike::MakeError(pike::ErrorCode::kRateLimited, "slow down")},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-retry-interrupt"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.recovery = FastRecovery(std::chrono::milliseconds{500},
                                 std::chrono::milliseconds{10});
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  bool interrupt_submitted = false;
  const pike::OpId timer =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{20}, [&] {
        interrupt_submitted =
            coordinator.Submit(SessionCommand{pike::session::InterruptRun{}})
                .has_value();
      });

  auto stream = coordinator.Subscribe(64);
  const auto started = pike::EventLoop::Now();
  const auto result = coordinator.Submit(SessionCommand{SubmitPrompt{"go"}});
  const auto elapsed = pike::EventLoop::Now() - started;

  CHECK(!loop.CancelTimer(timer));
  REQUIRE(!result.has_value());
  CHECK(interrupt_submitted);
  CHECK(elapsed < std::chrono::milliseconds{500});
  CHECK(coordinator.Snapshot().status == SessionStatus::kIdle);

  // Cancellation wins over the in-flight provider failure, and that failure
  // is preserved as the Aborted outcome's detail (ADR-0007): the run reports
  // aborted, not RateLimited-failed, and the real error stays visible as
  // the outcome's detail while the error projection stays clean.
  CHECK(result.error().code == pike::ErrorCode::kRateLimited);
  CHECK(result.error().message == "slow down");
  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.last_outcome == pike::session::RunOutcome::kAborted);
  CHECK(snapshot.last_error_code.empty());
  CHECK(snapshot.last_error_message.empty());

  // The RunFinished patch carries the three-valued outcome with the real
  // error as the aborted detail.
  const CapturedStream captured = DrainAll(stream);
  const auto finished =
      std::find_if(captured.patches.begin(), captured.patches.end(),
                   [](const ReadModelPatch& patch) {
                     return std::holds_alternative<RunFinished>(patch.payload);
                   });
  REQUIRE(finished != captured.patches.end());
  const auto& terminal = std::get<RunFinished>(finished->payload);
  CHECK(terminal.outcome == pike::session::RunOutcome::kAborted);
  CHECK(terminal.error_code == "RateLimited");
  CHECK(terminal.error_message == "slow down");
}
