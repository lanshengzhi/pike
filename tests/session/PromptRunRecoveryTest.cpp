#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include "ContextCompiler.hpp"
#include "ConversationHistory.hpp"
#include <pike/session/ConversationRecord.hpp>
#include "JsonlSessionStore.hpp"
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "SessionTestHelpers.hpp"
#include "TempSessionDir.hpp"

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
using pike::session::ApplyReadModelPatches;
using pike::session::AssistantTurnRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionStarted;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RecoveryConfig;
using pike::session::RecoveryPhase;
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

RecoveryConfig FastRecovery(std::chrono::milliseconds base,
                            std::chrono::milliseconds tick,
                            std::uint32_t max_retries = 2,
                            std::uint32_t max_compactions = 2) {
  RecoveryConfig config;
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

std::string LastAssistantText(const ConversationHistory& history) {
  const auto records = history.ActiveRecords();
  for (std::size_t i = records.size(); i > 0; --i) {
    if (const auto* assistant =
            std::get_if<AssistantTurnRecord>(&records[i - 1])) {
      return assistant->text;
    }
  }
  return {};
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
  ConversationHistory history{"s-reword"};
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
  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
  REQUIRE(result.has_value());
  return RunStats{.requests = adapter.Requests().size(), .retries = retries};
}

}  // namespace

TEST_CASE(
    "PromptRun: rate-limited failures retry on the reactor timer without "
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
  ConversationHistory history{"s-retry-no-rerun"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.recovery =
      FastRecovery(std::chrono::milliseconds{1}, std::chrono::milliseconds{5});
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  std::vector<ReadModelPatch> patches;
  [[maybe_unused]] auto stream =
      coordinator.Subscribe(256, [&patches](const ReadModelEvent& event) {
        if (const auto* patch = std::get_if<ReadModelPatch>(&event)) {
          patches.push_back(*patch);
        }
      });

  const auto started = pike::EventLoop::Now();
  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"do the work"});
  const auto elapsed = pike::EventLoop::Now() - started;

  REQUIRE(result.has_value());
  CHECK(LastAssistantText(history) == "recovered");
  CHECK(elapsed >= std::chrono::milliseconds{30});
  // The bash side effect ran exactly once (before the failed turn), and the
  // retried request reused the same tool-result transcript.
  CHECK(ReadFileText(workspace.Path(), "side_effects.txt") == "x");
  REQUIRE(adapter.Requests().size() == 3);
  CHECK(adapter.Requests()[1].messages.size() ==
        adapter.Requests()[2].messages.size());
  CHECK(adapter.Requests()[1].messages.back().content.find("exit_code=0") !=
        std::string::npos);

  bool saw_scheduled = false;
  for (const ReadModelPatch& patch : patches) {
    if (const auto* sched =
            std::get_if<RecoveryRetryScheduled>(&patch.payload)) {
      saw_scheduled = true;
      CHECK(sched->error_code == "RateLimited");
      CHECK(sched->attempt == 1);
      CHECK(sched->budget == 2);
      CHECK(sched->delay_ms == 30);
    }
  }
  CHECK(saw_scheduled);
  CHECK(CountPatches<RecoveryRetryCountdown>(patches) >= 1);
  CHECK(CountPatches<RecoveryRetryStarted>(patches) == 1);
}

TEST_CASE(
    "PromptRun: exponential backoff doubles up to max_retry_delay then "
    "exhausts") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  for (int i = 0; i < 4; ++i) {
    MockTurn turn;
    turn.terminal_error = pike::MakeError(pike::ErrorCode::kUpstreamServerError,
                                          "upstream is unavailable");
    script.turns.push_back(std::move(turn));
  }
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-backoff"};

  SessionCoordinator::Config config;
  config.recovery.max_retries = 3;
  config.recovery.base_retry_delay = std::chrono::milliseconds{4};
  config.recovery.max_retry_delay = std::chrono::milliseconds{12};
  config.recovery.countdown_tick = std::chrono::milliseconds{2};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  std::vector<std::uint64_t> scheduled_delays;
  std::vector<std::uint32_t> scheduled_attempts;
  [[maybe_unused]] auto stream =
      coordinator.Subscribe(256, [&](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        if (const auto* sched =
                std::get_if<RecoveryRetryScheduled>(&patch->payload)) {
          scheduled_delays.push_back(sched->delay_ms);
          scheduled_attempts.push_back(sched->attempt);
          CHECK(sched->budget == 3);
        }
      });

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});

  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kUpstreamServerError);
  CHECK(adapter.Requests().size() == 4);
  CHECK(scheduled_attempts == std::vector<std::uint32_t>{1, 2, 3});
  // 4 -> 8 -> 12 (clamped from 16 to max_retry_delay=12).
  CHECK(scheduled_delays == std::vector<std::uint64_t>{4, 8, 12});
}

TEST_CASE(
    "PromptRun: transient codes retry while non-transient and cancelled codes "
    "fail immediately") {
  for (const pike::ErrorCode code :
       {pike::ErrorCode::kNetworkError, pike::ErrorCode::kTimeout,
        pike::ErrorCode::kUpstreamServerError, pike::ErrorCode::kRateLimited}) {
    pike::EventLoop loop;
    TempDir workspace;
    pike::tools::ToolPipeline pipeline{loop,
                                       {.workspace_root = workspace.Path()}};
    MockScript script;
    script.turns = {
        MockTurn{.terminal_error = pike::MakeError(code, "transient")},
        MockTurn{.events = {TextDelta{.text = "ok"},
                            StreamFinished{.reason = FinishReason::kStop}}},
    };
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-transient"};
    SessionCoordinator::Config config;
    config.recovery = FastRecovery(std::chrono::milliseconds{1},
                                   std::chrono::milliseconds{1}, 1);
    SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

    const auto result =
        pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
    REQUIRE(result.has_value());
    CHECK(adapter.Requests().size() == 2);
  }

  for (const pike::ErrorCode code :
       {pike::ErrorCode::kAuthError, pike::ErrorCode::kUpstreamBadRequest,
        pike::ErrorCode::kCancelled, pike::ErrorCode::kProtocolError}) {
    pike::EventLoop loop;
    TempDir workspace;
    pike::tools::ToolPipeline pipeline{loop,
                                       {.workspace_root = workspace.Path()}};
    MockScript script;
    script.turns = {
        MockTurn{.terminal_error = pike::MakeError(code, "terminal")},
        MockTurn{.events = {TextDelta{.text = "unreachable"},
                            StreamFinished{.reason = FinishReason::kStop}}},
    };
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-terminal"};
    SessionCoordinator::Config config;
    config.recovery = FastRecovery(std::chrono::milliseconds{1},
                                   std::chrono::milliseconds{1}, 3);
    SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

    const auto result =
        pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
    REQUIRE(!result.has_value());
    CHECK(result.error().code == code);
    CHECK(adapter.Requests().size() == 1);
    if (code == pike::ErrorCode::kCancelled) {
      CHECK(coordinator.Snapshot().last_outcome == RunOutcome::kAborted);
    } else {
      CHECK(coordinator.Snapshot().last_outcome == RunOutcome::kError);
    }
  }
}

TEST_CASE(
    "PromptRun: partial output is never replayed on transient or overflow "
    "errors") {
  for (const pike::ErrorCode code :
       {pike::ErrorCode::kRateLimited, pike::ErrorCode::kUpstreamServerError,
        pike::ErrorCode::kContextLengthExceeded}) {
    pike::EventLoop loop;
    TempDir workspace;
    pike::tools::ToolPipeline pipeline{loop,
                                       {.workspace_root = workspace.Path()}};
    MockTurn failing;
    failing.events = {TextDelta{.text = "already emitted"}};
    failing.terminal_error = pike::MakeError(code, "failed mid-stream");
    MockScript script;
    script.turns = {
        std::move(failing),
        MockTurn{.events = {TextDelta{.text = "unreachable"},
                            StreamFinished{.reason = FinishReason::kStop}}},
    };
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-partial"};
    SessionCoordinator::Config config;
    config.recovery = FastRecovery(std::chrono::milliseconds{1},
                                   std::chrono::milliseconds{1}, 3, 2);
    SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

    const auto result =
        pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
    REQUIRE(!result.has_value());
    CHECK(result.error().code == code);
    CHECK(result.error().partial_output_emitted);
    CHECK(adapter.Requests().size() == 1);
  }
}

TEST_CASE("PromptRun: zero recovery budgets disable retries and compaction") {
  {
    pike::EventLoop loop;
    TempDir workspace;
    pike::tools::ToolPipeline pipeline{loop,
                                       {.workspace_root = workspace.Path()}};
    MockScript script;
    script.turns = {
        MockTurn{.terminal_error =
                     pike::MakeError(pike::ErrorCode::kRateLimited, "x")},
    };
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-zero-retry"};
    SessionCoordinator::Config config;
    config.recovery.max_retries = 0;
    config.recovery.max_compactions = 0;
    SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

    const auto result =
        pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
    REQUIRE(!result.has_value());
    CHECK(result.error().code == pike::ErrorCode::kRateLimited);
    CHECK(adapter.Requests().size() == 1);
  }
  {
    pike::EventLoop loop;
    TempDir workspace;
    pike::tools::ToolPipeline pipeline{loop,
                                       {.workspace_root = workspace.Path()}};
    MockScript script;
    script.turns = {
        MockTurn{.terminal_error = pike::MakeError(
                     pike::ErrorCode::kContextLengthExceeded, "x")},
    };
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-zero-compact"};
    SessionCoordinator::Config config;
    config.recovery.max_retries = 0;
    config.recovery.max_compactions = 0;
    SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

    const auto result =
        pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
    REQUIRE(!result.has_value());
    CHECK(result.error().code == pike::ErrorCode::kContextLengthExceeded);
    CHECK(adapter.Requests().size() == 1);
  }
}

TEST_CASE(
    "PromptRun: context overflow compacts within its budget then fails when "
    "exhausted") {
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
  ConversationHistory history{"s-overflow-compact"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.recovery =
      FastRecovery(std::chrono::milliseconds{1}, std::chrono::milliseconds{1});
  config.summarizer = [](const pike::session::CompactionPlan& plan)
      -> pike::Result<std::string> {
    CHECK(plan.compacted_record_count == 3);
    return std::string{"summary of the prior work"};
  };
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  std::vector<ReadModelPatch> patches;
  [[maybe_unused]] auto stream =
      coordinator.Subscribe(256, [&patches](const ReadModelEvent& event) {
        if (const auto* patch = std::get_if<ReadModelPatch>(&event)) {
          patches.push_back(*patch);
        }
      });

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"do the work"});

  REQUIRE(result.has_value());
  CHECK(LastAssistantText(history) == "finished after compaction");
  CHECK(ReadFileText(workspace.Path(), "side_effects.txt") == "x");
  REQUIRE(adapter.Requests().size() == 3);
  // The retried request is the compacted context: one summary message only.
  REQUIRE(adapter.Requests()[2].messages.size() == 1);
  CHECK(adapter.Requests()[2].messages[0].content ==
        "[Compaction summary] summary of the prior work");
  CHECK(adapter.Requests()[2].tools.size() == pipeline.ToolSchemas().size());

  bool compaction_started = false;
  for (const ReadModelPatch& patch : patches) {
    if (const auto* started = std::get_if<CompactionStarted>(&patch.payload)) {
      compaction_started = true;
      CHECK(started->error_code == "ContextLengthExceeded");
      CHECK(started->compaction_attempt == 1);
    }
  }
  CHECK(compaction_started);

  bool saw_boundary = false;
  for (const ConversationRecord& record : history.ActiveRecords()) {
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
  ConversationHistory history{"s-retry-projection"};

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

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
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
  pike::test::TempSessionDir db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  auto journal = pike::session::JsonlSessionStore::Open(db.path());
  REQUIRE(journal.has_value());
  auto created = ConversationHistory::Create(*journal, "compaction");
  REQUIRE(created.has_value());
  ConversationHistory history = std::move(*created);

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

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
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
  auto reloaded = ConversationHistory::Load(*journal, history.session_id());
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
  CHECK(adapter.Requests()[3].tools.size() == pipeline.ToolSchemas().size());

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
  ConversationHistory history{"s-retry-interrupt"};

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
  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
  const auto elapsed = pike::EventLoop::Now() - started;

  CHECK(!loop.CancelTimer(timer));
  REQUIRE(!result.has_value());
  CHECK(interrupt_submitted);
  CHECK(elapsed < std::chrono::milliseconds{500});
  CHECK(coordinator.Snapshot().status == SessionStatus::kIdle);

  // Cancellation wins over the in-flight provider failure, and that failure
  // is preserved as the Aborted outcome's detail (ADR-0003).
  CHECK(result.error().code == pike::ErrorCode::kRateLimited);
  CHECK(result.error().message == "slow down");
  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.last_outcome == RunOutcome::kAborted);
  CHECK(snapshot.last_error_code.empty());
  CHECK(snapshot.last_error_message.empty());

  const CapturedStream captured = DrainAll(stream);
  const auto finished =
      std::find_if(captured.patches.begin(), captured.patches.end(),
                   [](const ReadModelPatch& patch) {
                     return std::holds_alternative<RunFinished>(patch.payload);
                   });
  REQUIRE(finished != captured.patches.end());
  const auto& terminal = std::get<RunFinished>(finished->payload);
  CHECK(terminal.outcome == RunOutcome::kAborted);
  CHECK(terminal.error_code == "RateLimited");
  CHECK(terminal.error_message == "slow down");
}
