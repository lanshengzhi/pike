#include <doctest/doctest.h>

#include <pike/ai/InferenceRequest.hpp>
#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ModelMessage.hpp>
#include <pike/ai/StreamEvent.hpp>
#include "ContextCompaction.hpp"
#include "ContextCompiler.hpp"
#include "ConversationHistory.hpp"
#include <pike/session/ConversationRecord.hpp>
#include "SqliteSessionStore.hpp"
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "SessionTestHelpers.hpp"
#include "TempSessionDb.hpp"

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ToolCall;
using pike::session::AssistantTurnRecord;
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionConfig;
using pike::session::CompactionStarted;
using pike::session::CompactSession;
using pike::session::ContextCompaction;
using pike::session::ContextCompiler;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::ToolExecutionRecord;
using pike::session::UserPromptRecord;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-compaction-test-XXXXXX";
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

MockTurn TextTurn(std::string text) {
  return MockTurn{.events = {TextDelta{.text = std::move(text)},
                             StreamFinished{.reason = FinishReason::kStop}}};
}

std::string LargeText(std::size_t size, char filler = 'x') {
  return std::string(size, filler);
}

pike::Error ContextOverflow() {
  return pike::MakeError(pike::ErrorCode::kContextLengthExceeded,
                         "maximum context length exceeded");
}

ToolCall BashPrint(std::string id, const std::string& payload) {
  return ToolCall{.index = 0,
                  .id = std::move(id),
                  .name = "bash",
                  .arguments = "{\"command\":\"printf '" + payload + "'\"}"};
}

std::string Append(ConversationHistory& history, ConversationRecord record) {
  auto id = history.Append(std::move(record));
  REQUIRE(id.has_value());
  return *id;
}

std::vector<CompactionBoundaryRecord> Boundaries(
    const pike::session::ReadModelBase& snapshot) {
  std::vector<CompactionBoundaryRecord> boundaries;
  for (const pike::session::ReadRecord& record : snapshot.records) {
    if (const auto* boundary =
            std::get_if<CompactionBoundaryRecord>(&record.record)) {
      boundaries.push_back(*boundary);
    }
  }
  return boundaries;
}

}  // namespace

TEST_CASE(
    "SessionCoordinator: manual compaction summarizes through the provider and "
    "keeps recent records") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  ConversationHistory history{"s-manual-compact"};
  const std::string p0 = Append(
      history, ConversationRecord{UserPromptRecord{.text = "first request"}});
  const std::string a0 = Append(
      history, ConversationRecord{AssistantTurnRecord{.text = "first answer"}});
  const std::string p1 = Append(
      history, ConversationRecord{UserPromptRecord{.text = "second request"}});
  const std::string a1 =
      Append(history,
             ConversationRecord{AssistantTurnRecord{.text = "second answer"}});
  REQUIRE(!p0.empty());
  REQUIRE(!a0.empty());
  REQUIRE(!p1.empty());
  REQUIRE(!a1.empty());

  MockScript script;
  script.turns = {TextTurn("## Goal\nProvider-produced summary.")};
  MockAdapter adapter{std::move(script)};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.system_prompt = "You are pike.";
  // Keep exactly the second user/assistant pair.
  config.compaction.keep_recent_tokens = 11;
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};
  auto stream = coordinator.Subscribe(64);

  const auto submitted = coordinator.Submit(SessionCommand{
      CompactSession{.instructions = "focus on the constraints"}});
  REQUIRE(submitted.has_value());

  // One provider call, tool-less, with the manual focus in the prompt.
  REQUIRE(adapter.Requests().size() == 1);
  const InferenceRequest& request = adapter.Requests()[0];
  CHECK(request.model == "mock-model");
  CHECK(request.tools.empty());
  REQUIRE(request.messages.size() == 1);
  const std::string& prompt = request.messages[0].content;
  CHECK(prompt.find("first request") != std::string::npos);
  CHECK(prompt.find("second request") == std::string::npos);
  CHECK(prompt.find(
            "Additional focus for this summary: focus on the constraints") !=
        std::string::npos);
  CHECK(prompt.find("## Critical Context") != std::string::npos);

  const auto snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  CHECK(snapshot.recovery.compaction_count == 1);
  const auto boundaries = Boundaries(snapshot);
  REQUIRE(boundaries.size() == 1);
  CHECK(boundaries[0].summary == "## Goal\nProvider-produced summary.");
  CHECK(boundaries[0].compacted_record_count == 2);
  CHECK(boundaries[0].kept_record_count == 2);
  CHECK(boundaries[0].first_kept_record_id == p1);

  // The compiled context is summary + the retained user/assistant pair.
  const ContextCompiler compiler;
  const InferenceRequest resumed = compiler.Compile("", history);
  REQUIRE(resumed.messages.size() == 3);
  CHECK(resumed.messages[0].content ==
        "[Compaction summary] ## Goal\nProvider-produced summary.");
  CHECK(resumed.messages[1].content == "second request");
  CHECK(resumed.messages[2].content == "second answer");

  const auto events = stream.Drain();
  CHECK(!events.empty());
}

TEST_CASE(
    "SessionCoordinator: manual compaction persists a resumable retained "
    "boundary") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  auto journal = pike::session::SqliteSessionStore::Open(db.path());
  REQUIRE(journal.has_value());
  auto created = ConversationHistory::Create(*journal, "compact resume");
  REQUIRE(created.has_value());
  ConversationHistory history = std::move(*created);

  Append(history, ConversationRecord{UserPromptRecord{.text = "old goal"}});
  Append(history, ConversationRecord{AssistantTurnRecord{.text = "old work"}});
  const std::string kept_id =
      Append(history, ConversationRecord{UserPromptRecord{.text = "keep me"}});
  Append(history,
         ConversationRecord{AssistantTurnRecord{.text = "kept answer"}});

  MockScript script;
  script.turns = {TextTurn("persisted summary")};
  MockAdapter adapter{std::move(script)};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.compaction.keep_recent_tokens = 10;
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};
  REQUIRE(coordinator.Submit(SessionCommand{CompactSession{}}).has_value());

  auto persisted = journal->LoadSession(history.session_id());
  REQUIRE(persisted.has_value());
  bool saw_boundary = false;
  for (const pike::session::StoredRecord& stored : persisted->records) {
    if (const auto* boundary =
            std::get_if<CompactionBoundaryRecord>(&stored.record)) {
      saw_boundary = true;
      CHECK(boundary->summary == "persisted summary");
      CHECK(boundary->first_kept_record_id == kept_id);
      CHECK(boundary->kept_record_count == 2);
    }
  }
  CHECK(saw_boundary);

  auto reloaded = ConversationHistory::Load(*journal, history.session_id());
  REQUIRE(reloaded.has_value());
  const ContextCompiler compiler;
  const InferenceRequest resumed = compiler.Compile("", *reloaded);
  REQUIRE(resumed.messages.size() == 3);
  CHECK(resumed.messages[0].content ==
        "[Compaction summary] persisted summary");
  CHECK(resumed.messages[1].content == "keep me");
  CHECK(resumed.messages[2].content == "kept answer");
}

TEST_CASE(
    "SessionCoordinator: manual compaction reports clear boundary errors") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  SUBCASE("empty history") {
    MockAdapter adapter{MockScript{}};
    ConversationHistory history{"s-compact-empty"};
    SessionCoordinator coordinator{
        loop, adapter, pipeline, history, {.model = "mock-model"}};
    const auto submitted = coordinator.Submit(SessionCommand{CompactSession{}});
    REQUIRE(!submitted.has_value());
    CHECK(submitted.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(submitted.error().message.find("empty conversation") !=
          std::string::npos);
    CHECK(coordinator.Snapshot().records.empty());
  }

  SUBCASE("visible context already fits the keep budget") {
    MockAdapter adapter{MockScript{}};
    ConversationHistory history{"s-compact-recent"};
    Append(history, ConversationRecord{UserPromptRecord{.text = "hi"}});
    Append(history, ConversationRecord{AssistantTurnRecord{.text = "hello"}});
    SessionCoordinator coordinator{
        loop, adapter, pipeline, history, {.model = "mock-model"}};
    const auto submitted = coordinator.Submit(SessionCommand{CompactSession{}});
    REQUIRE(!submitted.has_value());
    CHECK(submitted.error().code == pike::ErrorCode::kInvalidArgument);
    CHECK(submitted.error().message.find("nothing to compact") !=
          std::string::npos);
    CHECK(coordinator.Snapshot().records.size() == 2);
  }

  SUBCASE("provider summarizer failure propagates without a boundary") {
    MockTurn failing;
    failing.terminal_error =
        pike::MakeError(pike::ErrorCode::kUpstreamServerError, "summary down");
    MockScript script;
    script.turns = {std::move(failing)};
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-compact-fail"};
    Append(history, ConversationRecord{UserPromptRecord{.text = "hi"}});
    Append(history, ConversationRecord{AssistantTurnRecord{.text = "hello"}});
    SessionCoordinator::Config config;
    config.model = "mock-model";
    config.compaction.keep_recent_tokens = 0;
    SessionCoordinator coordinator{loop, adapter, pipeline, history, config};
    const auto submitted = coordinator.Submit(SessionCommand{CompactSession{}});
    REQUIRE(!submitted.has_value());
    CHECK(submitted.error().code == pike::ErrorCode::kUpstreamServerError);
    CHECK(coordinator.Snapshot().records.size() == 2);
  }
}

TEST_CASE(
    "SessionCoordinator: unknown context window disables proactive compaction, "
    "emits deduplicated actionable diagnostic, and keeps reactive overflow "
    "compaction active") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.models = {
      pike::ai::ModelInfo{
          .id = "opaque-model",
          .provider = "local_gw",
          .context_window = 0,
      },
      pike::ai::ModelInfo{
          .id = "known-model",
          .provider = "local_gw",
          .context_window = 128000,
      },
      pike::ai::ModelInfo{
          .id = "opaque-model-2",
          .provider = "local_gw",
          .context_window = 0,
      },
  };
  MockTurn overflow_turn;
  overflow_turn.terminal_error = pike::MakeError(
      pike::ErrorCode::kContextLengthExceeded, "prompt too long");
  script.turns = {
      TextTurn("plain answer"),
      std::move(overflow_turn),
      TextTurn("REACTIVE SUMMARY"),
      TextTurn("recovered answer"),
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-unknown-window"};

  SessionCoordinator::Config config;
  config.provider = "local_gw";
  config.model = "opaque-model";
  config.compaction.enabled = true;
  config.compaction.context_window_tokens = 0;
  config.compaction.keep_recent_tokens = 0;
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  auto count_compaction_diags = [&]() {
    std::vector<pike::session::ReadResourceDiagnostic> out;
    for (const auto& d : coordinator.Snapshot().resources.diagnostics) {
      if (d.scope == "compaction") {
        out.push_back(d);
      }
    }
    return out;
  };

  // Startup emits exactly ONE actionable diagnostic naming the active model
  // and config.json context_window declaration path.
  {
    const auto diags = count_compaction_diags();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].severity == "warning");
    CHECK(diags[0].message.find("opaque-model") != std::string::npos);
    CHECK(diags[0].message.find("providers.local_gw.models") !=
          std::string::npos);
    CHECK(diags[0].message.find("context_window") != std::string::npos);
    CHECK(diags[0].message.find("config.json") != std::string::npos);
  }

  // Turn 1: proactive compaction does NOT run when context_window == 0, and
  // the warning is NOT duplicated.
  const auto first =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"hello"});
  REQUIRE(first.has_value());
  CHECK(adapter.Requests().size() == 1);
  CHECK(Boundaries(coordinator.Snapshot()).empty());
  CHECK(count_compaction_diags().size() == 1);

  // Turn 2: reactive overflow compaction on kContextLengthExceeded still runs!
  const auto second = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"trigger overflow"});
  REQUIRE(second.has_value());
  CHECK(adapter.Requests().size() == 4);
  REQUIRE(Boundaries(coordinator.Snapshot()).size() == 1);
  CHECK(Boundaries(coordinator.Snapshot())[0].summary == "REACTIVE SUMMARY");
  CHECK(count_compaction_diags().size() == 1);

  // Switching to the same unknown-context model keeps the diagnostic count at 1
  // (deduplicated).
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::SwitchModel{.model = "opaque-model"}})
              .has_value());
  CHECK(count_compaction_diags().size() == 1);

  // Switching to a model with known context_window clears the compaction
  // diagnostic.
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::SwitchModel{.model = "known-model"}})
              .has_value());
  CHECK(count_compaction_diags().empty());

  // Switching to a different unknown-context model emits one warning naming it.
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::SwitchModel{.model = "opaque-model-2"}})
              .has_value());
  {
    const auto diags = count_compaction_diags();
    REQUIRE(diags.size() == 1);
    CHECK(diags[0].message.find("opaque-model-2") != std::string::npos);
  }
}

TEST_CASE(
    "SessionCoordinator: proactive threshold compacts before a new prompt") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.system_prompt = "You are pike.";

  // Calibrate the window from the tool schemas so the huge assistant record is
  // the only reason the projected request crosses the threshold.
  CompactionConfig budget;
  budget.reserve_tokens = 100;
  const ContextCompaction calculator{budget};
  InferenceRequest probe;
  probe.system = config.system_prompt;
  probe.tools = pipeline.ToolSchemas();
  const std::size_t base = calculator.EstimateRequestTokens(probe);
  config.compaction.context_window_tokens = base + 180;
  config.compaction.reserve_tokens = 100;
  config.compaction.keep_recent_tokens = 20;

  ConversationHistory history{"s-proactive-prompt"};
  Append(history, ConversationRecord{UserPromptRecord{.text = "first goal"}});
  const std::string long_answer = LargeText(400);
  const std::string answer_id = Append(
      history, ConversationRecord{AssistantTurnRecord{.text = long_answer}});
  Append(history, ConversationRecord{UserPromptRecord{.text = "continue"}});

  MockScript script;
  script.turns = {TextTurn("SUMMARY BEFORE PROMPT"),
                  TextTurn("answer after proactive compaction")};
  MockAdapter adapter{std::move(script)};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  const auto submitted = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"next request"});
  REQUIRE(submitted.has_value());

  REQUIRE(adapter.Requests().size() == 2);
  CHECK(adapter.Requests()[0].tools.empty());
  CHECK(adapter.Requests()[0].messages[0].content.find("first goal") !=
        std::string::npos);
  CHECK(adapter.Requests()[0].messages[0].content.find(long_answer) ==
        std::string::npos);

  const InferenceRequest& final_request = adapter.Requests()[1];
  REQUIRE(!final_request.messages.empty());
  CHECK(final_request.messages[0].content ==
        "[Compaction summary] SUMMARY BEFORE PROMPT");
  bool retained_long_answer = false;
  for (const pike::ai::ModelMessage& message : final_request.messages) {
    retained_long_answer =
        retained_long_answer || message.content == long_answer;
  }
  CHECK(retained_long_answer);
  CHECK(final_request.messages.back().content == "next request");

  const auto boundaries = Boundaries(coordinator.Snapshot());
  REQUIRE(boundaries.size() == 1);
  CHECK(boundaries[0].summary == "SUMMARY BEFORE PROMPT");
  CHECK(boundaries[0].compacted_record_count == 1);
  CHECK(boundaries[0].first_kept_record_id == answer_id);
  CHECK(boundaries[0].kept_record_count == 2);
}

TEST_CASE(
    "SessionCoordinator: proactive threshold after tool results keeps "
    "tool-call pairing") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.system_prompt = "You are pike.";

  CompactionConfig budget;
  budget.reserve_tokens = 50;
  const ContextCompaction calculator{budget};
  InferenceRequest probe;
  probe.system = config.system_prompt;
  probe.tools = pipeline.ToolSchemas();
  const std::size_t base = calculator.EstimateRequestTokens(probe);
  // The first request (prompt + tool call) fits; the tool result does not.
  config.compaction.context_window_tokens = base + 80;
  config.compaction.reserve_tokens = 50;
  config.compaction.keep_recent_tokens = 20;

  const std::string tool_output = LargeText(400);
  const ToolCall call = BashPrint("c_big", tool_output);
  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "running. "}, call,
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      TextTurn("SUMMARY AFTER TOOL"),
      TextTurn("final answer"),
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-proactive-tool"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  const auto submitted = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"run the tool"});
  REQUIRE(submitted.has_value());

  // turn 1 request, summarizer request, final request.
  REQUIRE(adapter.Requests().size() == 3);
  CHECK(adapter.Requests()[1].tools.empty());
  CHECK(adapter.Requests()[1].messages[0].content.find("run the tool") !=
        std::string::npos);

  const InferenceRequest& final_request = adapter.Requests()[2];
  REQUIRE(final_request.messages.size() == 3);
  CHECK(final_request.messages[0].content ==
        "[Compaction summary] SUMMARY AFTER TOOL");
  CHECK(final_request.messages[1].role == MessageRole::kAssistant);
  const pike::ai::ToolUseBlock* big_call = nullptr;
  for (const auto& block : final_request.messages[1].blocks) {
    if (const auto* tu = std::get_if<pike::ai::ToolUseBlock>(&block)) {
      big_call = tu;
    }
  }
  REQUIRE(big_call != nullptr);
  if (big_call != nullptr) {
    CHECK(big_call->id == "c_big");
  }
  CHECK(final_request.messages[2].role == MessageRole::kTool);
  CHECK(final_request.messages[2].tool_call_id == "c_big");
  CHECK(final_request.messages[2].content.find(tool_output) !=
        std::string::npos);

  const auto boundaries = Boundaries(coordinator.Snapshot());
  REQUIRE(boundaries.size() == 1);
  CHECK(boundaries[0].summary == "SUMMARY AFTER TOOL");
  CHECK(boundaries[0].compacted_record_count == 1);
  CHECK(boundaries[0].kept_record_count == 2);

  const ContextCompiler compiler;
  const InferenceRequest resumed = compiler.Compile("", history);
  REQUIRE(resumed.messages.size() == 4);
  CHECK(resumed.messages[1].role == MessageRole::kAssistant);
  CHECK(resumed.messages[2].role == MessageRole::kTool);
  CHECK(resumed.messages[3].content == "final answer");
}

TEST_CASE(
    "SessionCoordinator: overflow recovery retains the recent tool pair") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  const std::string tool_output = LargeText(400);
  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "running. "},
                          BashPrint("c_overflow", tool_output),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.terminal_error = ContextOverflow()},
      TextTurn("OVERFLOW SUMMARY"),
      TextTurn("recovered answer"),
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-overflow-pair"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.compaction.keep_recent_tokens = 20;
  config.recovery.max_retries = 0;
  config.recovery.base_retry_delay = std::chrono::milliseconds{1};
  config.recovery.max_retry_delay = std::chrono::milliseconds{1};
  config.recovery.countdown_tick = std::chrono::milliseconds{1};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  bool saw_overflow_compaction = false;
  [[maybe_unused]] auto stream = coordinator.Subscribe(
      256, [&saw_overflow_compaction](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        if (const auto* started =
                std::get_if<CompactionStarted>(&patch->payload)) {
          saw_overflow_compaction = true;
          CHECK(started->error_code == "ContextLengthExceeded");
          CHECK(started->compaction_attempt == 1);
        }
      });

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"run the tool"});
  REQUIRE(result.has_value());
  REQUIRE(adapter.Requests().size() == 4);
  // Request 1 was the failed overflow; request 2 is the summary; request 3 is
  // the retried smaller context with the assistant tool call and its result.
  const InferenceRequest& retried = adapter.Requests()[3];
  REQUIRE(retried.messages.size() == 3);
  CHECK(retried.messages[0].content == "[Compaction summary] OVERFLOW SUMMARY");
  CHECK(retried.messages[1].role == MessageRole::kAssistant);
  const pike::ai::ToolUseBlock* overflow_call = nullptr;
  for (const auto& block : retried.messages[1].blocks) {
    if (const auto* tu = std::get_if<pike::ai::ToolUseBlock>(&block)) {
      overflow_call = tu;
    }
  }
  REQUIRE(overflow_call != nullptr);
  if (overflow_call != nullptr) {
    CHECK(overflow_call->id == "c_overflow");
  }
  CHECK(retried.messages[2].role == MessageRole::kTool);
  CHECK(retried.messages[2].tool_call_id == "c_overflow");

  CHECK(saw_overflow_compaction);
  const auto boundaries = Boundaries(coordinator.Snapshot());
  REQUIRE(boundaries.size() == 1);
  CHECK(boundaries[0].summary == "OVERFLOW SUMMARY");
  CHECK(boundaries[0].compacted_record_count == 1);
  CHECK(boundaries[0].kept_record_count == 2);
}

TEST_CASE(
    "SessionCoordinator: an empty summarizer result falls back "
    "deterministically") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  ConversationHistory history{"s-compact-fallback"};
  Append(history, ConversationRecord{UserPromptRecord{.text = "keep this"}});
  Append(history, ConversationRecord{AssistantTurnRecord{.text = "and this"}});

  // A provider that produces no text at all.
  MockScript script;
  script.turns = {
      MockTurn{.events = {StreamFinished{.reason = FinishReason::kStop}}}};
  MockAdapter adapter{std::move(script)};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.compaction.keep_recent_tokens = 0;
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};
  REQUIRE(coordinator.Submit(SessionCommand{CompactSession{}}).has_value());

  const auto boundaries = Boundaries(coordinator.Snapshot());
  REQUIRE(boundaries.size() == 1);
  CHECK(boundaries[0].summary.starts_with("Context compacted after "));
  CHECK(boundaries[0].summary.find("keep this") != std::string::npos);
}

TEST_CASE(
    "SessionCoordinator: disabled automatic compaction leaves overflow "
    "terminal") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.turns = {
      MockTurn{.terminal_error = ContextOverflow()},
      TextTurn("must not be reached"),
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-compact-disabled"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.compaction.enabled = false;
  config.compaction.keep_recent_tokens = 0;
  config.recovery.max_retries = 0;
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};
  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"hello"});
  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kContextLengthExceeded);
  CHECK(adapter.Requests().size() == 1);
}

TEST_CASE(
    "SessionCoordinator::Open: automatic threshold compaction survives "
    "resume") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  const std::string long_answer = LargeText(400);
  std::string session_id;
  std::string answer_id;
  {
    auto journal = pike::session::SqliteSessionStore::Open(db.path());
    REQUIRE(journal.has_value());
    auto created = ConversationHistory::Create(*journal, "auto resume");
    REQUIRE(created.has_value());
    ConversationHistory history = std::move(*created);
    session_id = std::string{history.session_id()};
    Append(history, ConversationRecord{UserPromptRecord{.text = "first goal"}});
    answer_id = Append(
        history, ConversationRecord{AssistantTurnRecord{.text = long_answer}});
    Append(history, ConversationRecord{UserPromptRecord{.text = "continue"}});
  }

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.system_prompt = "You are pike.";
  CompactionConfig budget;
  budget.reserve_tokens = 100;
  const ContextCompaction calculator{budget};
  InferenceRequest probe;
  probe.system = config.system_prompt;
  probe.tools = pipeline.ToolSchemas();
  const std::size_t base = calculator.EstimateRequestTokens(probe);
  config.compaction.context_window_tokens = base + 180;
  config.compaction.reserve_tokens = 100;
  config.compaction.keep_recent_tokens = 20;

  {
    MockScript script;
    script.turns = {TextTurn("AUTO SUMMARY"), TextTurn("done")};
    MockAdapter adapter{std::move(script)};
    pike::session::SessionOpenSpec spec =
        pike::session::SessionOpenSpec::Open(session_id, db.path());
    auto coordinator = SessionCoordinator::Open(loop, adapter, pipeline, config,
                                                std::move(spec));
    REQUIRE(coordinator.has_value());
    REQUIRE(pike::test::SubmitPromptAndWait(loop, **coordinator,
                                            SubmitPrompt{"next request"})
                .has_value());
    const auto boundaries = Boundaries((*coordinator)->Snapshot());
    REQUIRE(boundaries.size() == 1);
    CHECK(boundaries[0].summary == "AUTO SUMMARY");
    CHECK(boundaries[0].first_kept_record_id == answer_id);
    CHECK(boundaries[0].kept_record_count == 2);
  }

  auto journal = pike::session::SqliteSessionStore::Open(db.path());
  REQUIRE(journal.has_value());
  auto reloaded = ConversationHistory::Load(*journal, session_id);
  REQUIRE(reloaded.has_value());
  const ContextCompiler compiler;
  const InferenceRequest resumed = compiler.Compile("", *reloaded);
  REQUIRE(resumed.messages.size() == 5);
  CHECK(resumed.messages[0].content == "[Compaction summary] AUTO SUMMARY");
  CHECK(resumed.messages[1].content == long_answer);
  CHECK(resumed.messages[2].content == "continue");
  CHECK(resumed.messages[3].content == "next request");
  CHECK(resumed.messages[4].content == "done");
}

TEST_CASE(
    "SessionCoordinator: repeated manual compaction updates the previous "
    "summary") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  ConversationHistory history{"s-repeated-compact"};
  Append(history, ConversationRecord{UserPromptRecord{.text = "old goal"}});
  Append(history, ConversationRecord{AssistantTurnRecord{.text = "old work"}});

  std::vector<pike::session::CompactionPlan> plans;
  MockAdapter adapter{MockScript{}};
  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.compaction.keep_recent_tokens = 0;
  config.summarizer = [&plans](const pike::session::CompactionPlan& plan)
      -> pike::Result<std::string> {
    plans.push_back(plan);
    return plans.size() == 1 ? std::string{"FIRST SUMMARY"}
                             : std::string{"UPDATED SUMMARY"};
  };
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  REQUIRE(coordinator.Submit(SessionCommand{CompactSession{}}).has_value());
  REQUIRE(plans.size() == 1);
  CHECK(plans[0].previous_summary.empty());

  Append(history, ConversationRecord{UserPromptRecord{.text = "new request"}});
  Append(history, ConversationRecord{AssistantTurnRecord{.text = "new work"}});

  REQUIRE(coordinator.Submit(SessionCommand{CompactSession{}}).has_value());
  REQUIRE(plans.size() == 2);
  CHECK(plans[1].previous_summary == "FIRST SUMMARY");
  CHECK(plans[1].transcript_digest.find("old work") != std::string::npos);
  CHECK(plans[1].transcript_digest.find("new request") != std::string::npos);
  CHECK(plans[1].transcript_digest.find("FIRST SUMMARY") == std::string::npos);

  const auto boundaries = Boundaries(coordinator.Snapshot());
  REQUIRE(boundaries.size() == 2);
  CHECK(boundaries[1].summary == "UPDATED SUMMARY");

  const ContextCompiler compiler;
  const InferenceRequest resumed = compiler.Compile("", history);
  REQUIRE(resumed.messages.size() == 2);
  CHECK(resumed.messages[0].content == "[Compaction summary] UPDATED SUMMARY");
  CHECK(resumed.messages[1].content == "new work");
}

TEST_CASE(
    "SessionCoordinator: manual compaction populates estimated_tokens_after "
    "and details_json") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  ConversationHistory history{"s-compact-estimate"};
  const std::string filler(2000, 'x');
  Append(history, ConversationRecord{UserPromptRecord{.text = filler}});
  Append(history, ConversationRecord{AssistantTurnRecord{.text = filler}});
  Append(history, ConversationRecord{UserPromptRecord{.text = "recent"}});

  MockAdapter adapter{MockScript{}};
  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.compaction.keep_recent_tokens = 20;
  config.summarizer =
      [](const pike::session::CompactionPlan&) -> pike::Result<std::string> {
    return std::string{"Short summary."};
  };
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  std::vector<pike::session::CompactionFinished> finished_patches;
  const auto sub =
      coordinator.Subscribe(0, [&](const pike::session::ReadModelEvent& ev) {
        if (const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&ev)) {
          if (const auto* fin = std::get_if<pike::session::CompactionFinished>(
                  &patch->payload)) {
            finished_patches.push_back(*fin);
          }
        }
      });
  (void)sub;

  REQUIRE(coordinator.Submit(SessionCommand{CompactSession{}}).has_value());
  REQUIRE(finished_patches.size() == 1);
  const auto& fin = finished_patches[0];
  CHECK(fin.success);
  CHECK(fin.summary == "Short summary.");
  REQUIRE(fin.estimated_tokens_after.has_value());
  CHECK(*fin.estimated_tokens_after > 0);
  CHECK(*fin.estimated_tokens_after < fin.tokens_before);
  CHECK(fin.details_json.empty());
}
