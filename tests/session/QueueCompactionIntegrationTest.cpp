#include <doctest/doctest.h>

#include <pike/ai/InferenceRequest.hpp>
#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ModelMessage.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ContextCompaction.hpp>
#include <pike/session/ConversationHistory.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/session/JournalWriter.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "SessionTestHelpers.hpp"
#include "TempSessionDb.hpp"

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::InferenceRequest;
using pike::ai::MessageRole;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ModelMessage;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ToolCall;
using pike::session::AssistantTurnRecord;
using pike::session::ClearQueuedPrompts;
using pike::session::CompactionBoundaryRecord;
using pike::session::CompactionConfig;
using pike::session::ContextCompaction;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::InterruptRun;
using pike::session::PromptDelivery;
using pike::session::QueuedPrompt;
using pike::session::QueuedPromptsChanged;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RecoveryPhase;
using pike::session::RecoveryRetryScheduled;
using pike::session::RunOutcomeRecord;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::ToolExecutionRecord;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-queue-compaction-test-XXXXXX";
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

ToolCall BashCall(std::string id, std::string command) {
  return ToolCall{.index = 0,
                  .id = std::move(id),
                  .name = "bash",
                  .arguments = "{\"command\":\"" + command + "\"}"};
}

ToolCall BashPrint(std::string id, const std::string& payload) {
  return BashCall(std::move(id), "printf '" + payload + "'");
}

MockTurn TextTurn(std::string text) {
  return MockTurn{.events = {TextDelta{.text = std::move(text)},
                             StreamFinished{.reason = FinishReason::kStop}}};
}

std::string LargeText(std::size_t size) { return std::string(size, 'x'); }

std::string ReadFile(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  REQUIRE(file != nullptr);
  std::string content;
  char buffer[256];
  while (const std::size_t read = std::fread(buffer, 1, sizeof(buffer), file)) {
    content.append(buffer, read);
  }
  REQUIRE(std::fclose(file) == 0);
  return content;
}

bool HasUserText(const InferenceRequest& request, std::string_view text) {
  for (const ModelMessage& message : request.messages) {
    if (message.role == MessageRole::kUser && message.content == text) {
      return true;
    }
  }
  return false;
}

void CheckSameMessages(const std::vector<ModelMessage>& lhs,
                       const std::vector<ModelMessage>& rhs) {
  REQUIRE(lhs.size() == rhs.size());
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    CHECK(lhs[i].role == rhs[i].role);
    CHECK(lhs[i].content == rhs[i].content);
    CHECK(lhs[i].tool_use_id == rhs[i].tool_use_id);
    CHECK(lhs[i].tool_call_id == rhs[i].tool_call_id);
    REQUIRE(lhs[i].tool_calls.size() == rhs[i].tool_calls.size());
    for (std::size_t call = 0; call < lhs[i].tool_calls.size(); ++call) {
      CHECK(lhs[i].tool_calls[call].id == rhs[i].tool_calls[call].id);
      CHECK(lhs[i].tool_calls[call].name == rhs[i].tool_calls[call].name);
      CHECK(lhs[i].tool_calls[call].arguments ==
            rhs[i].tool_calls[call].arguments);
    }
  }
}

void CheckToolPair(std::span<const ModelMessage> messages,
                   std::size_t assistant_index, std::string_view call_id) {
  REQUIRE(assistant_index + 1 < messages.size());
  CHECK(messages[assistant_index].role == MessageRole::kAssistant);
  REQUIRE(messages[assistant_index].tool_calls.size() == 1);
  CHECK(messages[assistant_index].tool_calls[0].id == call_id);
  CHECK(messages[assistant_index + 1].role == MessageRole::kTool);
  CHECK(messages[assistant_index + 1].tool_call_id == call_id);
  CHECK(messages[assistant_index + 1].tool_use_id == call_id);
}

}  // namespace

TEST_CASE(
    "QueueCompactionIntegration: steering survives proactive compaction and "
    "SQLite resume") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  const std::string tool_output = LargeText(400);
  std::string session_id;

  {
    MockScript script;
    script.turns = {
        MockTurn{
            .events = {TextDelta{.text = "working. "},
                       BashPrint("c_big", tool_output),
                       StreamFinished{.reason = FinishReason::kToolCalls}}},
        TextTurn("PROACTIVE SUMMARY"),
        TextTurn("final answer"),
    };
    MockAdapter adapter{std::move(script)};

    // Byte-based estimator makes both the proactive threshold and the
    // keep-recent cut deterministic instead of depending on the chars/4
    // heuristic's exact rounding.
    const auto estimator = [](std::string_view text) -> std::size_t {
      return text.size();
    };
    CompactionConfig budget;
    budget.token_estimator = estimator;
    const ContextCompaction calculator{budget};
    InferenceRequest probe;
    probe.system = "You are pike.";
    probe.tools = pipeline.ToolSchemas();
    const std::size_t base = calculator.EstimateRequestTokens(probe);

    SessionCoordinator::Config config;
    config.model = "mock-model";
    config.system_prompt = "You are pike.";
    config.compaction.token_estimator = estimator;
    config.compaction.context_window_tokens = base + 500;
    config.compaction.reserve_tokens = 100;
    // The steering message plus the tool pair fits; the opening prompt does
    // not, so exactly one record is compacted and the pair stays verbatim.
    config.compaction.keep_recent_tokens = 500;

    SessionOpenSpec spec = SessionOpenSpec::New("queue compaction");
    spec.journal_path = db.path();
    auto opened = SessionCoordinator::Open(loop, adapter, pipeline, config,
                                           std::move(spec));
    REQUIRE(opened.has_value());
    SessionCoordinator& coordinator = **opened;

    bool queued = false;
    std::vector<std::vector<QueuedPrompt>> queue_states;
    [[maybe_unused]] auto live =
        coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
          const auto* patch = std::get_if<ReadModelPatch>(&event);
          if (patch == nullptr) {
            return;
          }
          if (const auto* change =
                  std::get_if<QueuedPromptsChanged>(&patch->payload)) {
            queue_states.push_back(change->prompts);
          }
          if (queued || !std::holds_alternative<ToolStarted>(patch->payload)) {
            return;
          }
          queued = coordinator
                       .Submit(SessionCommand{
                           SubmitPrompt{.prompt = "also check the logs"}})
                       .has_value();
        });

    REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                            SubmitPrompt{"run the tool"})
                .has_value());
    CHECK(queued);
    session_id = coordinator.Snapshot().session_id;

    // Request 0 is the tool turn; request 1 is the proactive summarizer;
    // request 2 is the post-compaction turn that carries the steering message.
    REQUIRE(adapter.Requests().size() == 3);
    const InferenceRequest& turn1 = adapter.Requests()[0];
    REQUIRE(turn1.messages.size() == 1);
    CHECK(turn1.messages[0].role == MessageRole::kUser);
    CHECK(turn1.messages[0].content == "run the tool");
    CHECK(turn1.tools.size() == pipeline.ToolSchemas().size());

    const InferenceRequest& summary_request = adapter.Requests()[1];
    CHECK(summary_request.tools.empty());
    CHECK(summary_request.system.find("compaction summarizer") !=
          std::string::npos);
    REQUIRE(summary_request.messages.size() == 1);
    CHECK(summary_request.messages[0].content.find("run the tool") !=
          std::string::npos);
    // The tool pair and the steering message are retained verbatim, so they
    // must not leak into the summarized prefix.
    CHECK(summary_request.messages[0].content.find(tool_output) ==
          std::string::npos);
    CHECK(summary_request.messages[0].content.find("also check the logs") ==
          std::string::npos);

    const InferenceRequest& compacted = adapter.Requests()[2];
    REQUIRE(compacted.messages.size() == 4);
    CHECK(compacted.messages[0].content ==
          "[Compaction summary] PROACTIVE SUMMARY");
    CheckToolPair(compacted.messages, 1, "c_big");
    CHECK(compacted.messages[3].role == MessageRole::kUser);
    CHECK(compacted.messages[3].content == "also check the logs");
    CHECK(!HasUserText(compacted, "run the tool"));

    REQUIRE(queue_states.size() == 2);
    REQUIRE(queue_states[0].size() == 1);
    CHECK(queue_states[0][0].text == "also check the logs");
    CHECK(queue_states[0][0].delivery == PromptDelivery::kSteer);
    CHECK(queue_states[1].empty());

    const ReadModelBase snapshot = coordinator.Snapshot();
    CHECK(snapshot.status == SessionStatus::kIdle);
    CHECK(snapshot.settled());
    CHECK(snapshot.queued_prompts.empty());
    CHECK(snapshot.recovery.compaction_count == 1);
    CHECK(snapshot.prompt_runs == 1);
    REQUIRE(snapshot.records.size() == 7);
    CHECK(snapshot.records[0].record ==
          ConversationRecord{UserPromptRecord{.text = "run the tool"}});
    const auto* committed_call =
        std::get_if<AssistantTurnRecord>(&snapshot.records[1].record);
    REQUIRE(committed_call != nullptr);
    REQUIRE(committed_call->tool_calls.size() == 1);
    CHECK(committed_call->tool_calls[0].id == "c_big");
    CHECK(committed_call->text == "working. ");
    const auto* committed_result =
        std::get_if<ToolExecutionRecord>(&snapshot.records[2].record);
    REQUIRE(committed_result != nullptr);
    CHECK(committed_result->tool_call_id == "c_big");
    CHECK(committed_result->success);
    CHECK(snapshot.records[3].record ==
          ConversationRecord{UserPromptRecord{.text = "also check the logs"}});

    const auto* boundary =
        std::get_if<CompactionBoundaryRecord>(&snapshot.records[4].record);
    REQUIRE(boundary != nullptr);
    CHECK(boundary->summary == "PROACTIVE SUMMARY");
    CHECK(boundary->compacted_record_count == 1);
    CHECK(boundary->kept_record_count == 3);
    CHECK(boundary->first_kept_record_id == snapshot.records[1].id);
    CHECK(snapshot.records[5].record ==
          ConversationRecord{AssistantTurnRecord{.text = "final answer"}});
    CHECK(snapshot.records[6].record ==
          ConversationRecord{RunOutcomeRecord{.outcome = "completed",
                                              .finish_reason = "stop"}});
    CHECK(snapshot.active_cursor == snapshot.records.back().id);
  }

  // The boundary and the injected steering message are durable before the
  // answering turn, with a strict parent chain and the final cursor set.
  auto journal = pike::session::JournalWriter::Open(db.path());
  REQUIRE(journal.has_value());
  REQUIRE(!session_id.empty());
  auto persisted = journal->LoadSession(session_id);
  REQUIRE(persisted.has_value());
  REQUIRE(persisted->records.size() == 7);
  CHECK(persisted->summary.active_record_id == persisted->records[6].id);
  for (std::size_t i = 1; i < persisted->records.size(); ++i) {
    CHECK(persisted->records[i].parent_id == persisted->records[i - 1].id);
  }
  CHECK(persisted->records[0].seq == 1);
  CHECK(persisted->records[6].seq == 7);
  // The terminal marker is durable and closes the parent chain.
  CHECK(persisted->records[6].record ==
        ConversationRecord{
            RunOutcomeRecord{.outcome = "completed", .finish_reason = "stop"}});
  CHECK(persisted->records[0].record ==
        ConversationRecord{UserPromptRecord{.text = "run the tool"}});
  CHECK(persisted->records[3].record ==
        ConversationRecord{UserPromptRecord{.text = "also check the logs"}});
  const auto* stored_boundary =
      std::get_if<CompactionBoundaryRecord>(&persisted->records[4].record);
  REQUIRE(stored_boundary != nullptr);
  CHECK(stored_boundary->summary == "PROACTIVE SUMMARY");
  CHECK(stored_boundary->compacted_record_count == 1);
  CHECK(stored_boundary->kept_record_count == 3);
  CHECK(stored_boundary->first_kept_record_id == persisted->records[1].id);
  const auto* stored_call =
      std::get_if<AssistantTurnRecord>(&persisted->records[1].record);
  REQUIRE(stored_call != nullptr);
  REQUIRE(stored_call->tool_calls.size() == 1);
  CHECK(stored_call->tool_calls[0].id == "c_big");
  const auto* stored_result =
      std::get_if<ToolExecutionRecord>(&persisted->records[2].record);
  REQUIRE(stored_result != nullptr);
  CHECK(stored_result->tool_call_id == "c_big");

  // A fresh coordinator loading the SQLite journal compiles the boundary plus
  // its retained tool pair and steering message, never the replaced prompt.
  MockScript resume_script;
  resume_script.turns = {TextTurn("resumed answer")};
  MockAdapter resume_adapter{std::move(resume_script)};
  SessionCoordinator::Config resume_config;
  resume_config.model = "mock-model";
  resume_config.system_prompt = "You are pike.";
  // The resumed host does not know the context window; only reactive
  // compaction would apply, so this request is exactly the resumed context.
  resume_config.compaction.enabled = false;
  SessionOpenSpec resume_spec = SessionOpenSpec::Resume(session_id);
  resume_spec.journal_path = db.path();
  auto resumed = SessionCoordinator::Open(
      loop, resume_adapter, pipeline, resume_config, std::move(resume_spec));
  REQUIRE(resumed.has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(loop, **resumed,
                                          SubmitPrompt{"resume after restart"})
              .has_value());

  REQUIRE(resume_adapter.Requests().size() == 1);
  const InferenceRequest& resumed_request = resume_adapter.Requests()[0];
  REQUIRE(resumed_request.messages.size() == 6);
  CHECK(resumed_request.messages[0].content ==
        "[Compaction summary] PROACTIVE SUMMARY");
  CheckToolPair(resumed_request.messages, 1, "c_big");
  CHECK(resumed_request.messages[3].role == MessageRole::kUser);
  CHECK(resumed_request.messages[3].content == "also check the logs");
  CHECK(resumed_request.messages[4].content == "final answer");
  CHECK(resumed_request.messages[5].role == MessageRole::kUser);
  CHECK(resumed_request.messages[5].content == "resume after restart");
  CHECK(!HasUserText(resumed_request, "run the tool"));
  CHECK(resumed_request.tools.size() == pipeline.ToolSchemas().size());

  const ReadModelBase resumed_snapshot = (*resumed)->Snapshot();
  CHECK(resumed_snapshot.status == SessionStatus::kIdle);
  CHECK(resumed_snapshot.settled());
  CHECK(resumed_snapshot.queued_prompts.empty());
  REQUIRE(resumed_snapshot.records.size() == 10);
  CHECK(resumed_snapshot.active_cursor == resumed_snapshot.records.back().id);
}

TEST_CASE(
    "QueueCompactionIntegration: steering queued during retry waits past the "
    "retried request") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "checking. "},
                          BashCall("c_retry", "printf x >> side-effects.txt"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.terminal_error =
                   pike::MakeError(pike::ErrorCode::kRateLimited, "slow down")},
      TextTurn("Retry answer."),
      TextTurn("Steered after retry."),
      TextTurn("Follow after retry."),
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-retry-boundary"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.recovery.max_retries = 2;
  config.recovery.max_compactions = 1;
  config.recovery.base_retry_delay = std::chrono::milliseconds{40};
  config.recovery.max_retry_delay = std::chrono::milliseconds{40};
  config.recovery.countdown_tick = std::chrono::milliseconds{5};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  bool queued = false;
  std::vector<std::vector<QueuedPrompt>> queue_states;
  [[maybe_unused]] auto live =
      coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        if (const auto* change =
                std::get_if<QueuedPromptsChanged>(&patch->payload)) {
          queue_states.push_back(change->prompts);
        }
        if (queued ||
            !std::holds_alternative<RecoveryRetryScheduled>(patch->payload)) {
          return;
        }
        // Submit the lower-priority class first, so the assertions below pin
        // class priority rather than accidental submission order.
        queued = coordinator
                     .Submit(SessionCommand{
                         SubmitPrompt{.prompt = "follow after retry",
                                      .delivery = PromptDelivery::kFollowUp}})
                     .has_value() &&
                 coordinator
                     .Submit(SessionCommand{
                         SubmitPrompt{.prompt = "steer during retry",
                                      .delivery = PromptDelivery::kSteer}})
                     .has_value();
      });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"do the work"})
              .has_value());
  CHECK(queued);

  // Five requests: tool turn, failed turn, byte-identical retry, the steering
  // continuation, then the follow-up continuation.
  REQUIRE(adapter.Requests().size() == 5);
  CHECK(adapter.Requests()[1].messages.size() == 3);
  CheckSameMessages(adapter.Requests()[1].messages,
                    adapter.Requests()[2].messages);
  CHECK(adapter.Requests()[2].messages.back().role == MessageRole::kTool);
  CHECK(!HasUserText(adapter.Requests()[2], "steer during retry"));
  CHECK(!HasUserText(adapter.Requests()[2], "follow after retry"));

  const InferenceRequest& steered = adapter.Requests()[3];
  REQUIRE(steered.messages.size() == 5);
  CHECK(steered.messages[3].content == "Retry answer.");
  CHECK(steered.messages[4].role == MessageRole::kUser);
  CHECK(steered.messages[4].content == "steer during retry");
  CHECK(!HasUserText(steered, "follow after retry"));

  const InferenceRequest& followed = adapter.Requests()[4];
  REQUIRE(followed.messages.size() == 7);
  CHECK(followed.messages[4].content == "steer during retry");
  CHECK(followed.messages[5].content == "Steered after retry.");
  CHECK(followed.messages[6].role == MessageRole::kUser);
  CHECK(followed.messages[6].content == "follow after retry");

  // Follow-up was submitted first, but steering is injected first.
  REQUIRE(queue_states.size() == 4);
  REQUIRE(queue_states[0].size() == 1);
  CHECK(queue_states[0][0].text == "follow after retry");
  CHECK(queue_states[0][0].delivery == PromptDelivery::kFollowUp);
  REQUIRE(queue_states[1].size() == 2);
  CHECK(queue_states[1][0].text == "follow after retry");
  CHECK(queue_states[1][1].text == "steer during retry");
  REQUIRE(queue_states[2].size() == 1);
  CHECK(queue_states[2][0].text == "follow after retry");
  CHECK(queue_states[3].empty());

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  CHECK(snapshot.settled());
  CHECK(snapshot.queued_prompts.empty());
  CHECK(snapshot.last_error_code.empty());
  REQUIRE(snapshot.records.size() == 9);
  CHECK(snapshot.records[0].record ==
        ConversationRecord{UserPromptRecord{.text = "do the work"}});
  const auto* assistant_call =
      std::get_if<AssistantTurnRecord>(&snapshot.records[1].record);
  REQUIRE(assistant_call != nullptr);
  REQUIRE(assistant_call->tool_calls.size() == 1);
  CHECK(assistant_call->tool_calls[0].id == "c_retry");
  const auto* tool_result =
      std::get_if<ToolExecutionRecord>(&snapshot.records[2].record);
  REQUIRE(tool_result != nullptr);
  CHECK(tool_result->tool_call_id == "c_retry");
  CHECK(snapshot.records[3].record ==
        ConversationRecord{AssistantTurnRecord{.text = "Retry answer."}});
  CHECK(snapshot.records[4].record ==
        ConversationRecord{UserPromptRecord{.text = "steer during retry"}});
  CHECK(snapshot.records[5].record == ConversationRecord{AssistantTurnRecord{
                                          .text = "Steered after retry."}});
  CHECK(snapshot.records[6].record ==
        ConversationRecord{UserPromptRecord{.text = "follow after retry"}});
  CHECK(snapshot.records[7].record ==
        ConversationRecord{AssistantTurnRecord{.text = "Follow after retry."}});
  CHECK(snapshot.records[8].record ==
        ConversationRecord{
            RunOutcomeRecord{.outcome = "completed", .finish_reason = "stop"}});
  CHECK(snapshot.active_cursor == snapshot.records.back().id);

  // The retry reused the tool result instead of rerunning the side effect.
  CHECK(ReadFile(workspace.Path() + "/side-effects.txt") == "x");
}

TEST_CASE(
    "QueueCompactionIntegration: queued messages wait for the compacted retry "
    "to finish") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  const std::string tool_output = LargeText(400);
  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "checking. "},
                          BashCall("c_overflow",
                                   "printf '" + tool_output +
                                       "'; printf x >> side-effects.txt"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.terminal_error =
                   pike::MakeError(pike::ErrorCode::kContextLengthExceeded,
                                   "maximum context length exceeded")},
      TextTurn("OVERFLOW SUMMARY"),
      TextTurn("recovered answer"),
      TextTurn("steered after compaction"),
      TextTurn("followed after compaction"),
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-compaction-boundary"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.recovery.max_retries = 0;
  config.recovery.max_compactions = 2;
  config.recovery.base_retry_delay = std::chrono::milliseconds{1};
  config.recovery.max_retry_delay = std::chrono::milliseconds{1};
  config.recovery.countdown_tick = std::chrono::milliseconds{1};
  // Retain the recent tool pair verbatim; the opening prompt is summarized.
  config.compaction.keep_recent_tokens = 20;
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  bool queued = false;
  std::size_t tool_started = 0;
  std::vector<std::vector<QueuedPrompt>> queue_states;

  [[maybe_unused]] auto live =
      coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        if (std::holds_alternative<ToolStarted>(patch->payload)) {
          ++tool_started;
        }
        if (const auto* change =
                std::get_if<QueuedPromptsChanged>(&patch->payload)) {
          queue_states.push_back(change->prompts);
        }
        if (queued || !std::holds_alternative<pike::session::CompactionStarted>(
                          patch->payload)) {
          return;
        }
        queued = coordinator
                     .Submit(SessionCommand{
                         SubmitPrompt{.prompt = "follow after compaction",
                                      .delivery = PromptDelivery::kFollowUp}})
                     .has_value() &&
                 coordinator
                     .Submit(SessionCommand{
                         SubmitPrompt{.prompt = "steer after compaction",
                                      .delivery = PromptDelivery::kSteer}})
                     .has_value();
      });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"run the tool"})
              .has_value());
  CHECK(queued);

  // Request 0 is the pre-overflow tool turn, request 1 the overflow, request
  // 2 the summarizer, request 3 the compacted retry. The queued messages only
  // join requests 4 and 5, after the retry answered.
  REQUIRE(adapter.Requests().size() == 6);
  CHECK(adapter.Requests()[1].messages.size() == 3);
  const InferenceRequest& summary_request = adapter.Requests()[2];
  CHECK(summary_request.tools.empty());
  REQUIRE(summary_request.messages.size() == 1);
  CHECK(summary_request.messages[0].content.find("run the tool") !=
        std::string::npos);
  CHECK(summary_request.messages[0].content.find(tool_output) ==
        std::string::npos);
  const InferenceRequest& compacted = adapter.Requests()[3];
  REQUIRE(compacted.messages.size() == 3);
  CHECK(compacted.messages[0].content ==
        "[Compaction summary] OVERFLOW SUMMARY");
  CheckToolPair(compacted.messages, 1, "c_overflow");
  CHECK(!HasUserText(compacted, "steer after compaction"));
  CHECK(!HasUserText(compacted, "follow after compaction"));

  const InferenceRequest& steered = adapter.Requests()[4];
  REQUIRE(steered.messages.size() == 5);
  CHECK(steered.messages[3].content == "recovered answer");
  CHECK(steered.messages[4].role == MessageRole::kUser);
  CHECK(steered.messages[4].content == "steer after compaction");

  const InferenceRequest& followed = adapter.Requests()[5];
  REQUIRE(followed.messages.size() == 7);
  CHECK(followed.messages[5].content == "steered after compaction");
  CHECK(followed.messages[6].role == MessageRole::kUser);
  CHECK(followed.messages[6].content == "follow after compaction");

  REQUIRE(queue_states.size() == 4);
  REQUIRE(queue_states[0].size() == 1);
  CHECK(queue_states[0][0].text == "follow after compaction");
  REQUIRE(queue_states[1].size() == 2);
  CHECK(queue_states[1][1].text == "steer after compaction");
  REQUIRE(queue_states[2].size() == 1);
  CHECK(queue_states[2][0].text == "follow after compaction");
  CHECK(queue_states[3].empty());

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  CHECK(snapshot.settled());
  CHECK(snapshot.recovery.compaction_count == 1);
  CHECK(snapshot.recovery.phase == RecoveryPhase::kIdle);
  REQUIRE(snapshot.records.size() == 10);
  CHECK(snapshot.records[0].record ==
        ConversationRecord{UserPromptRecord{.text = "run the tool"}});
  const auto* assistant_call =
      std::get_if<AssistantTurnRecord>(&snapshot.records[1].record);
  REQUIRE(assistant_call != nullptr);
  REQUIRE(assistant_call->tool_calls.size() == 1);
  CHECK(assistant_call->tool_calls[0].id == "c_overflow");
  const auto* tool_result =
      std::get_if<ToolExecutionRecord>(&snapshot.records[2].record);
  REQUIRE(tool_result != nullptr);
  CHECK(tool_result->tool_call_id == "c_overflow");
  const auto* boundary =
      std::get_if<CompactionBoundaryRecord>(&snapshot.records[3].record);
  REQUIRE(boundary != nullptr);
  CHECK(boundary->summary == "OVERFLOW SUMMARY");
  CHECK(boundary->compacted_record_count == 1);
  CHECK(boundary->kept_record_count == 2);
  CHECK(boundary->first_kept_record_id == snapshot.records[1].id);
  CHECK(snapshot.records[4].record ==
        ConversationRecord{AssistantTurnRecord{.text = "recovered answer"}});
  CHECK(snapshot.records[5].record ==
        ConversationRecord{UserPromptRecord{.text = "steer after compaction"}});
  CHECK(snapshot.records[6].record == ConversationRecord{AssistantTurnRecord{
                                          .text = "steered after compaction"}});
  CHECK(snapshot.records[7].record == ConversationRecord{UserPromptRecord{
                                          .text = "follow after compaction"}});
  CHECK(snapshot.records[8].record ==
        ConversationRecord{
            AssistantTurnRecord{.text = "followed after compaction"}});
  CHECK(snapshot.records[9].record ==
        ConversationRecord{
            RunOutcomeRecord{.outcome = "completed", .finish_reason = "stop"}});
  CHECK(snapshot.active_cursor == snapshot.records.back().id);

  // The failed and compacted attempts did not replay the completed tool.
  CHECK(tool_started == 1);
  CHECK(ReadFile(workspace.Path() + "/side-effects.txt") == "x");
}

TEST_CASE(
    "QueueCompactionIntegration: a failed run leaves both queue classes to the "
    "next run") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.terminal_error =
                   pike::MakeError(pike::ErrorCode::kUpstreamServerError,
                                   "upstream unavailable")},
      MockTurn{.events = {BashCall("c_second", "printf y >> side-effects.txt"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      TextTurn("answer after steer"),
      TextTurn("answer after follow"),
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-failed-queue"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  // The provider failure is terminal on the first attempt.
  config.recovery.max_retries = 0;
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  bool queued = false;
  std::vector<std::vector<QueuedPrompt>> queue_states;
  [[maybe_unused]] auto live =
      coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        if (const auto* change =
                std::get_if<QueuedPromptsChanged>(&patch->payload)) {
          queue_states.push_back(change->prompts);
        }
        if (queued || !std::holds_alternative<pike::session::PromptAdmitted>(
                          patch->payload)) {
          return;
        }
        queued = coordinator
                     .Submit(SessionCommand{
                         SubmitPrompt{.prompt = "follow in next run",
                                      .delivery = PromptDelivery::kFollowUp}})
                     .has_value() &&
                 coordinator
                     .Submit(SessionCommand{
                         SubmitPrompt{.prompt = "steer in next run",
                                      .delivery = PromptDelivery::kSteer}})
                     .has_value();
      });

  const auto failed = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"first prompt"});
  REQUIRE(!failed.has_value());
  CHECK(failed.error().code == pike::ErrorCode::kUpstreamServerError);
  CHECK(queued);
  // Run start is not an injection boundary: the failing request carried the
  // new prompt only, so neither queued class was consumed.
  REQUIRE(adapter.Requests()[0].messages.size() == 1);
  CHECK(adapter.Requests()[0].messages[0].content == "first prompt");

  ReadModelBase failed_state = coordinator.Snapshot();
  CHECK(failed_state.status == SessionStatus::kIdle);
  CHECK(!failed_state.settled());
  CHECK(failed_state.last_error_code == "UpstreamServerError");
  REQUIRE(failed_state.queued_prompts.size() == 2);
  CHECK(failed_state.queued_prompts[0].text == "follow in next run");
  CHECK(failed_state.queued_prompts[0].delivery == PromptDelivery::kFollowUp);
  CHECK(failed_state.queued_prompts[1].text == "steer in next run");
  CHECK(failed_state.queued_prompts[1].delivery == PromptDelivery::kSteer);
  // The failed request never reached a model turn, so no record was committed.
  CHECK(failed_state.records.empty());

  // A late joiner recovers the exact pending queue from Base alone.
  auto late = coordinator.Subscribe(64);
  const std::vector<ReadModelEvent> late_events = late.Drain();
  REQUIRE(late_events.size() == 1);
  const auto* late_base = std::get_if<ReadModelBase>(&late_events[0]);
  REQUIRE(late_base != nullptr);
  REQUIRE(late_base->queued_prompts.size() == 2);
  CHECK(late_base->queued_prompts[0].text == "follow in next run");
  CHECK(late_base->queued_prompts[1].text == "steer in next run");
  CHECK(!late_base->settled());

  // The next run starts with its own prompt, then drains steering at the tool
  // boundary and the earlier-submitted follow-up only at settle.
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"second prompt"})
              .has_value());

  REQUIRE(adapter.Requests().size() == 4);
  const InferenceRequest& next_start = adapter.Requests()[1];
  REQUIRE(next_start.messages.size() == 1);
  CHECK(next_start.messages[0].content == "second prompt");
  CHECK(!HasUserText(next_start, "steer in next run"));
  CHECK(!HasUserText(next_start, "follow in next run"));

  const InferenceRequest& steered = adapter.Requests()[2];
  REQUIRE(steered.messages.size() == 4);
  CHECK(steered.messages[0].content == "second prompt");
  CHECK(steered.messages[3].role == MessageRole::kUser);
  CHECK(steered.messages[3].content == "steer in next run");
  CHECK(!HasUserText(steered, "follow in next run"));

  const InferenceRequest& followed = adapter.Requests()[3];
  REQUIRE(followed.messages.size() == 6);
  CHECK(followed.messages[3].content == "steer in next run");
  CHECK(followed.messages[4].content == "answer after steer");
  CHECK(followed.messages[5].role == MessageRole::kUser);
  CHECK(followed.messages[5].content == "follow in next run");

  REQUIRE(queue_states.size() == 4);
  REQUIRE(queue_states[0].size() == 1);
  CHECK(queue_states[0][0].text == "follow in next run");
  REQUIRE(queue_states[1].size() == 2);
  CHECK(queue_states[1][1].text == "steer in next run");
  REQUIRE(queue_states[2].size() == 1);
  CHECK(queue_states[2][0].text == "follow in next run");
  CHECK(queue_states[3].empty());

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  CHECK(snapshot.settled());
  CHECK(snapshot.queued_prompts.empty());
  CHECK(snapshot.last_error_code.empty());
  CHECK(snapshot.prompt_runs == 2);
  REQUIRE(snapshot.records.size() == 8);
  CHECK(snapshot.records[0].record ==
        ConversationRecord{UserPromptRecord{.text = "second prompt"}});
  CHECK(snapshot.records[3].record ==
        ConversationRecord{UserPromptRecord{.text = "steer in next run"}});
  CHECK(snapshot.records[4].record ==
        ConversationRecord{AssistantTurnRecord{.text = "answer after steer"}});
  CHECK(snapshot.records[5].record ==
        ConversationRecord{UserPromptRecord{.text = "follow in next run"}});
  CHECK(snapshot.records[6].record ==
        ConversationRecord{AssistantTurnRecord{.text = "answer after follow"}});
  CHECK(snapshot.records[7].record ==
        ConversationRecord{
            RunOutcomeRecord{.outcome = "completed", .finish_reason = "stop"}});
  CHECK(snapshot.active_cursor == snapshot.records.back().id);

  // The second run's tool executed exactly once.
  CHECK(ReadFile(workspace.Path() + "/side-effects.txt") == "y");
}

TEST_CASE(
    "QueueCompactionIntegration: aborting during retry backoff preserves the "
    "queue") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {MockTurn{.terminal_error = pike::MakeError(
                               pike::ErrorCode::kRateLimited, "slow down")}};
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-abort-retry-queue"};

  SessionCoordinator::Config config;
  config.model = "mock-model";
  config.recovery.max_retries = 3;
  config.recovery.base_retry_delay = std::chrono::milliseconds{300};
  config.recovery.max_retry_delay = std::chrono::milliseconds{300};
  config.recovery.countdown_tick = std::chrono::milliseconds{10};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  bool queued = false;
  pike::OpId timer{};
  std::vector<std::vector<QueuedPrompt>> queue_states;
  [[maybe_unused]] auto live =
      coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        if (const auto* change =
                std::get_if<QueuedPromptsChanged>(&patch->payload)) {
          queue_states.push_back(change->prompts);
        }
        if (queued ||
            !std::holds_alternative<RecoveryRetryScheduled>(patch->payload)) {
          return;
        }
        queued = coordinator
                     .Submit(SessionCommand{
                         SubmitPrompt{.prompt = "follow pending abort",
                                      .delivery = PromptDelivery::kFollowUp}})
                     .has_value() &&
                 coordinator
                     .Submit(SessionCommand{
                         SubmitPrompt{.prompt = "steer pending abort",
                                      .delivery = PromptDelivery::kSteer}})
                     .has_value();
        // Expire before the 300ms retry even under heavy scheduler delay;
        // no wall-clock sleep or arbitrary interrupt deadline is needed.
        timer = loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0}, [&] {
          REQUIRE(
              coordinator.Submit(SessionCommand{InterruptRun{}}).has_value());
        });
      });

  const auto aborted =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});

  CHECK(!loop.CancelTimer(timer));
  REQUIRE(!aborted.has_value());
  // Cancellation wins over the in-flight RateLimited failure; the error is
  // preserved as the Aborted outcome's detail (ADR-0007).
  CHECK(aborted.error().code == pike::ErrorCode::kRateLimited);
  CHECK(aborted.error().message == "slow down");
  CHECK(queued);

  ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  CHECK(!snapshot.settled());
  CHECK(snapshot.last_outcome == pike::session::RunOutcome::kAborted);
  CHECK(snapshot.last_error_code.empty());
  CHECK(snapshot.records.empty());
  REQUIRE(snapshot.queued_prompts.size() == 2);
  CHECK(snapshot.queued_prompts[0].text == "follow pending abort");
  CHECK(snapshot.queued_prompts[0].delivery == PromptDelivery::kFollowUp);
  CHECK(snapshot.queued_prompts[1].text == "steer pending abort");
  CHECK(snapshot.queued_prompts[1].delivery == PromptDelivery::kSteer);

  // The interrupt ended the low-level run during backoff; no injection
  // boundary ran afterwards, so the queue only saw the two enqueues.
  REQUIRE(queue_states.size() == 2);
  REQUIRE(queue_states[0].size() == 1);
  CHECK(queue_states[0][0].text == "follow pending abort");
  REQUIRE(queue_states[1].size() == 2);
  CHECK(queue_states[1][1].text == "steer pending abort");

  REQUIRE(coordinator.Submit(SessionCommand{ClearQueuedPrompts{}}).has_value());
  CHECK(coordinator.Snapshot().queued_prompts.empty());
  CHECK(coordinator.Snapshot().settled());
}
