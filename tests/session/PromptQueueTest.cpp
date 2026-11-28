#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/OpenAiCompatAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include "ConversationHistory.hpp"
#include "JsonlSessionStore.hpp"
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "LoopbackHttpServer.hpp"
#include "SessionTestHelpers.hpp"
#include "TempSessionDir.hpp"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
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
using pike::session::ClearQueuedPrompts;
using pike::session::InterruptRun;
using pike::session::PromptDelivery;
using pike::session::QueuedPromptsChanged;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-queue-test-XXXXXX";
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

ToolCall Call(std::string id, std::string command) {
  return ToolCall{.index = 0,
                  .id = std::move(id),
                  .name = "bash",
                  .arguments = "{\"command\":\"" + command + "\"}"};
}

// Every user message content that reached the provider, in request order.
std::vector<std::string> UserMessages(const MockAdapter& adapter) {
  std::vector<std::string> texts;
  for (const auto& request : adapter.Requests()) {
    for (const auto& message : request.messages) {
      if (message.role == pike::ai::MessageRole::kUser) {
        texts.push_back(message.content);
      }
    }
  }
  return texts;
}

std::vector<ReadModelPatch> DrainPatches(
    pike::session::ReadModelSubscription& subscription,
    ReadModelBase* initial = nullptr) {
  std::vector<ReadModelPatch> patches;
  for (ReadModelEvent& event : subscription.Drain()) {
    if (auto* base = std::get_if<ReadModelBase>(&event)) {
      if (initial != nullptr) {
        *initial = std::move(*base);
      }
      continue;
    }
    patches.push_back(std::get<ReadModelPatch>(std::move(event)));
  }
  return patches;
}

template <typename T>
std::size_t CountPatches(const std::vector<ReadModelPatch>& patches) {
  return static_cast<std::size_t>(std::count_if(
      patches.begin(), patches.end(), [](const ReadModelPatch& patch) {
        return std::holds_alternative<T>(patch.payload);
      }));
}

std::vector<std::vector<pike::session::QueuedPrompt>> QueueStates(
    const std::vector<ReadModelPatch>& patches) {
  std::vector<std::vector<pike::session::QueuedPrompt>> states;
  for (const ReadModelPatch& patch : patches) {
    if (const auto* change =
            std::get_if<QueuedPromptsChanged>(&patch.payload)) {
      states.push_back(change->prompts);
    }
  }
  return states;
}

}  // namespace

TEST_CASE("PromptQueue: a message submitted mid-run steers the active run") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "Checking. "}, Call("c1", "true"),
                          Call("c2", "true"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "Steered answer."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-steer"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  // A frontend-shaped observer: it queues a steering message the moment the
  // tool batch is in flight, i.e. while the run is still active.
  bool queued = false;
  auto live = coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr || queued) {
      return;
    }
    if (!std::holds_alternative<ToolStarted>(patch->payload)) {
      return;
    }
    const auto submitted = coordinator.Submit(
        SessionCommand{SubmitPrompt{.prompt = "also check the logs"}});
    queued = submitted.has_value();
  });

  const auto run =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
  REQUIRE(run.has_value());
  CHECK(queued);

  // Two model requests: the steering message landed before the second one.
  REQUIRE(adapter.Requests().size() == 2);
  const auto& steered = adapter.Requests()[1].messages;
  REQUIRE(steered.size() == 5);
  CHECK(steered[2].role == pike::ai::MessageRole::kTool);
  CHECK(steered[3].role == pike::ai::MessageRole::kTool);
  CHECK(steered[4].role == pike::ai::MessageRole::kUser);
  CHECK(steered[4].content == "also check the logs");

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  CHECK(snapshot.settled());
  CHECK(snapshot.queued_prompts.empty());
  CHECK(snapshot.prompt_runs == 1);
  REQUIRE(snapshot.records.size() == 7);
  const auto* injected =
      std::get_if<UserPromptRecord>(&snapshot.records[5].record);
  REQUIRE(injected != nullptr);
  CHECK(injected->text == "also check the logs");
  const auto& final_turn =
      std::get<pike::session::AssistantTurnRecord>(snapshot.records[6].record);
  CHECK(final_turn.text == "Steered answer.");
  CHECK(final_turn.stop_reason == "stop");

  ReadModelBase initial{};
  const std::vector<ReadModelPatch> patches = DrainPatches(live, &initial);
  const auto applied = ApplyReadModelPatches(initial, patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snapshot);

  // Two queue transitions: the enqueue and the injection that consumed it.
  const auto queue_states = QueueStates(patches);
  REQUIRE(queue_states.size() == 2);
  REQUIRE(queue_states[0].size() == 1);
  CHECK(queue_states[0][0].text == "also check the logs");
  CHECK(queue_states[0][0].delivery == PromptDelivery::kSteer);
  CHECK(queue_states[1].empty());
}

TEST_CASE("PromptQueue: a follow-up waits until the run would settle") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("c1", "true"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "First answer."},
                          StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "Follow-up answer."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-follow-up"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  bool queued = false;
  auto live = coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr || queued) {
      return;
    }
    if (!std::holds_alternative<ToolStarted>(patch->payload)) {
      return;
    }
    queued = coordinator
                 .Submit(SessionCommand{
                     SubmitPrompt{.prompt = "then write the summary",
                                  .delivery = PromptDelivery::kFollowUp}})
                 .has_value();
  });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  CHECK(queued);

  // The tool-call boundary does not accept follow-ups: request 2 is unchanged,
  // and the follow-up only joins after the tool-free answer of turn 2.
  REQUIRE(adapter.Requests().size() == 3);
  CHECK(adapter.Requests()[1].messages.size() == 3);
  const auto& settled_request = adapter.Requests()[2].messages;
  REQUIRE(settled_request.size() == 5);
  CHECK(settled_request.back().role == pike::ai::MessageRole::kUser);
  CHECK(settled_request.back().content == "then write the summary");

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.settled());
  CHECK(snapshot.queued_prompts.empty());
  REQUIRE(snapshot.records.size() == 7);
  const auto& final_turn =
      std::get<pike::session::AssistantTurnRecord>(snapshot.records[6].record);
  CHECK(final_turn.text == "Follow-up answer.");
  CHECK(final_turn.stop_reason == "stop");

  ReadModelBase initial{};
  const std::vector<ReadModelPatch> patches = DrainPatches(live, &initial);
  const auto applied = ApplyReadModelPatches(initial, patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snapshot);
}

TEST_CASE("PromptQueue: mixed steering and follow-up drain one at a time") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("c1", "true"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "answer one"},
                          StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "answer two"},
                          StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "answer three"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-mixed"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  bool queued = false;
  auto live = coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr || queued) {
      return;
    }
    if (!std::holds_alternative<ToolStarted>(patch->payload)) {
      return;
    }
    queued =
        coordinator
            .Submit(SessionCommand{SubmitPrompt{
                .prompt = "steer-one", .delivery = PromptDelivery::kSteer}})
            .has_value() &&
        coordinator
            .Submit(SessionCommand{SubmitPrompt{
                .prompt = "steer-two", .delivery = PromptDelivery::kSteer}})
            .has_value() &&
        coordinator
            .Submit(SessionCommand{SubmitPrompt{
                .prompt = "follow-one", .delivery = PromptDelivery::kFollowUp}})
            .has_value();
  });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  CHECK(queued);

  REQUIRE(adapter.Requests().size() == 4);
  CHECK(adapter.Requests()[1].messages.back().content == "steer-one");
  CHECK(adapter.Requests()[2].messages.back().content == "steer-two");
  CHECK(adapter.Requests()[3].messages.back().content == "follow-one");

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.settled());
  CHECK(snapshot.queued_prompts.empty());
  REQUIRE(snapshot.records.size() == 10);
  CHECK(std::get<UserPromptRecord>(snapshot.records[4].record).text ==
        "steer-one");
  CHECK(std::get<UserPromptRecord>(snapshot.records[6].record).text ==
        "steer-two");
  CHECK(std::get<UserPromptRecord>(snapshot.records[8].record).text ==
        "follow-one");

  ReadModelBase initial{};
  const std::vector<ReadModelPatch> patches = DrainPatches(live, &initial);
  const auto applied = ApplyReadModelPatches(initial, patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snapshot);
  // Three enqueues and three injections.
  CHECK(CountPatches<QueuedPromptsChanged>(patches) == 6);
}

TEST_CASE(
    "PromptQueue: clearing drops pending messages without disturbing the run") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("c1", "true"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "unsteered answer"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-clear"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  bool handled = false;
  auto live = coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr || handled) {
      return;
    }
    if (!std::holds_alternative<ToolStarted>(patch->payload)) {
      return;
    }
    handled =
        coordinator.Submit(SessionCommand{SubmitPrompt{.prompt = "drop me"}})
            .has_value() &&
        coordinator.Submit(SessionCommand{ClearQueuedPrompts{}}).has_value();
  });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  CHECK(handled);

  // The cleared message never reaches the model and the run completes as if
  // nothing had been queued.
  REQUIRE(adapter.Requests().size() == 2);
  CHECK(adapter.Requests()[1].messages.size() == 3);
  const std::vector<std::string> users = UserMessages(adapter);
  CHECK(std::find(users.begin(), users.end(), "drop me") == users.end());

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.settled());
  CHECK(snapshot.queued_prompts.empty());

  ReadModelBase initial{};
  const std::vector<ReadModelPatch> patches = DrainPatches(live, &initial);
  const auto queue_states = QueueStates(patches);
  REQUIRE(queue_states.size() == 2);
  CHECK(queue_states[0].size() == 1);
  CHECK(queue_states[1].empty());
  const auto applied = ApplyReadModelPatches(initial, patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snapshot);
}

TEST_CASE("PromptQueue: the queue is bounded and rejects overflow") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("c1", "true"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "done"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-bounded"};
  SessionCoordinator coordinator{
      loop,
      adapter,
      pipeline,
      history,
      {.model = "mock-model", .max_queued_prompts = 1}};

  std::optional<pike::Error> overflow;
  bool queued = false;
  auto live = coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr || queued) {
      return;
    }
    if (!std::holds_alternative<ToolStarted>(patch->payload)) {
      return;
    }
    queued = coordinator.Submit(SessionCommand{SubmitPrompt{.prompt = "kept"}})
                 .has_value();
    const auto rejected = coordinator.Submit(SessionCommand{SubmitPrompt{
        .prompt = "rejected", .delivery = PromptDelivery::kFollowUp}});
    if (!rejected.has_value()) {
      overflow = rejected.error();
    }
  });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  CHECK(queued);
  REQUIRE(overflow.has_value());
  CHECK(overflow->code == pike::ErrorCode::kInvalidArgument);
  CHECK(overflow->message.find("prompt queue is full") != std::string::npos);

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.settled());
  CHECK(snapshot.queued_prompts.empty());
  const std::vector<std::string> users = UserMessages(adapter);
  CHECK(std::find(users.begin(), users.end(), "rejected") == users.end());
  CHECK(std::find(users.begin(), users.end(), "kept") != users.end());

  ReadModelBase initial{};
  const std::vector<ReadModelPatch> patches = DrainPatches(live, &initial);
  // One enqueue and one injection: the rejected message never entered the
  // queue, so the observed queue never grows past the configured bound.
  const auto queue_states = QueueStates(patches);
  REQUIRE(queue_states.size() == 2);
  REQUIRE(queue_states[0].size() == 1);
  CHECK(queue_states[0][0].text == "kept");
  CHECK(queue_states[1].empty());
  const auto applied = ApplyReadModelPatches(initial, patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snapshot);
}

TEST_CASE("PromptQueue: an interrupted run keeps its queued messages") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::testing::LoopbackHttpServer server{
      loop, [](std::string_view) {
        return pike::testing::HttpResponseScript{.status = 200, .hang = true};
      }};
  REQUIRE(server.ok());

  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  pike::ai::OpenAiCompatAdapter compat_adapter{
      *transport,
      {.base_url = server.BaseUrl() + "/v1", .require_api_key = false}};
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  pike::session::ConversationHistory history{"s-abort-queue"};
  SessionCoordinator coordinator{
      loop, compat_adapter, pipeline, history, {.model = "mock-model"}};

  const pike::OpId steer_timer =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{20}, [&] {
        // While the provider transfer is in flight the message is queued
        // rather than rejected.
        REQUIRE(coordinator
                    .Submit(SessionCommand{SubmitPrompt{
                        .prompt = "wait, check the other branch instead"}})
                    .has_value());
      });
  const pike::OpId interrupt_timer =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{60}, [&] {
        REQUIRE(coordinator.Submit(SessionCommand{InterruptRun{}}).has_value());
      });

  const auto run =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
  CHECK(loop.CancelTimer(steer_timer) == false);
  CHECK(loop.CancelTimer(interrupt_timer) == false);
  REQUIRE(!run.has_value());
  CHECK(run.error().code == pike::ErrorCode::kCancelled);

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  // The interrupted run is Aborted, not a failure: the outcome is projected,
  // and no error code rides the error state (ADR-0003).
  CHECK(snapshot.last_outcome == pike::session::RunOutcome::kAborted);
  CHECK(snapshot.last_error_code.empty());
  CHECK(snapshot.last_error_message.empty());
  // The run ended, but the queued message was not injected: idle yet not
  // settled, and the queue is still exactly what the frontend submitted.
  REQUIRE(snapshot.queued_prompts.size() == 1);
  CHECK(snapshot.queued_prompts[0].text ==
        "wait, check the other branch instead");
  CHECK(snapshot.queued_prompts[0].delivery == PromptDelivery::kSteer);
  CHECK(!snapshot.settled());

  // A late joiner can pick the pending message back up from a fresh Base.
  auto late = coordinator.Subscribe(64);
  ReadModelBase late_base{};
  const std::vector<ReadModelPatch> late_patches =
      DrainPatches(late, &late_base);
  CHECK(late_patches.empty());
  REQUIRE(late_base.queued_prompts.size() == 1);
  CHECK(late_base.queued_prompts[0].text ==
        "wait, check the other branch instead");

  REQUIRE(coordinator.Submit(SessionCommand{ClearQueuedPrompts{}}).has_value());
  CHECK(coordinator.Snapshot().queued_prompts.empty());
  CHECK(coordinator.Snapshot().settled());
}

TEST_CASE(
    "PromptQueue: a failed run leaves queued work that the next run delivers") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockTurn failing;
  failing.events = {TextDelta{.text = "partial "}};
  failing.terminal_error =
      pike::MakeError(pike::ErrorCode::kUpstreamServerError, "mock 500");
  MockScript script;
  script.turns = {
      std::move(failing),
      MockTurn{.events = {Call("c1", "true"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "delivered"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-carry-over"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  bool queued = false;
  auto live = coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr || queued) {
      return;
    }
    if (!std::holds_alternative<pike::session::AssistantTextDelta>(
            patch->payload)) {
      return;
    }
    queued =
        coordinator
            .Submit(SessionCommand{SubmitPrompt{.prompt = "carry this over"}})
            .has_value();
  });

  const auto failed =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"first"});
  REQUIRE(!failed.has_value());
  CHECK(queued);
  REQUIRE(coordinator.Snapshot().queued_prompts.size() == 1);
  CHECK(!coordinator.Snapshot().settled());

  // The next prompt starts a fresh run and delivers the leftover at its first
  // injection boundary.
  const auto second = pike::test::SubmitPromptAndWait(loop, coordinator,
                                                      SubmitPrompt{"second"});
  REQUIRE(second.has_value());

  REQUIRE(adapter.Requests().size() == 3);
  const auto& delivered = adapter.Requests()[2].messages;
  // The failed turn's assistant entry (stop_reason="error") is omitted from LLM
  // context and the adjacent user prompts ("first", "second") are coalesced so
  // strict alternating-role providers never see consecutive user turns.
  REQUIRE(delivered.size() == 4);
  CHECK(delivered[0].role == pike::ai::MessageRole::kUser);
  CHECK(delivered[0].content == "first\n\nsecond");
  CHECK(delivered[1].role == pike::ai::MessageRole::kAssistant);
  CHECK(delivered[2].role == pike::ai::MessageRole::kTool);
  CHECK(delivered[3].role == pike::ai::MessageRole::kUser);
  CHECK(delivered[3].content == "carry this over");

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.settled());
  CHECK(snapshot.queued_prompts.empty());
  REQUIRE(snapshot.records.size() == 8);
  const auto& failed_turn =
      std::get<pike::session::AssistantTurnRecord>(snapshot.records[2].record);
  CHECK(failed_turn.text == "partial ");
  CHECK(failed_turn.stop_reason == "error");
  CHECK(failed_turn.error_message == "mock 500");
  CHECK(std::get<UserPromptRecord>(snapshot.records[6].record).text ==
        "carry this over");
  const auto& delivered_turn =
      std::get<pike::session::AssistantTurnRecord>(snapshot.records[7].record);
  CHECK(delivered_turn.text == "delivered");
  CHECK(delivered_turn.stop_reason == "stop");
  CHECK(snapshot.last_outcome == pike::session::RunOutcome::kCompleted);

  ReadModelBase initial{};
  const std::vector<ReadModelPatch> patches = DrainPatches(live, &initial);
  const auto applied = ApplyReadModelPatches(initial, patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snapshot);
}

TEST_CASE(
    "PromptQueue: an injected message is journaled and replays on resume") {
  pike::test::TempSessionDir db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("c1", "true"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "steered answer"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  auto journal = pike::session::JsonlSessionStore::Open(db.path());
  REQUIRE(journal.has_value());
  auto created = pike::session::ConversationHistory::Create(*journal, "queued");
  REQUIRE(created.has_value());
  pike::session::ConversationHistory history = std::move(*created);
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  bool queued = false;
  auto live = coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr || queued) {
      return;
    }
    if (!std::holds_alternative<ToolStarted>(patch->payload)) {
      return;
    }
    queued =
        coordinator
            .Submit(SessionCommand{SubmitPrompt{.prompt = "journaled steer"}})
            .has_value();
  });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  CHECK(queued);

  // The injected message is durable in commit order, before the answer that
  // consumed it, exactly like the prompt the run was admitted with.
  auto snapshot = journal->LoadSession(history.session_id());
  REQUIRE(snapshot.has_value());
  // session_info ("queued"), session_genesis, prompt ("go"), tool assistant,
  // tool result, steered user prompt, final assistant answer.
  REQUIRE(snapshot->records.size() == 7);
  const auto* injected =
      std::get_if<UserPromptRecord>(&snapshot->records[5].record);
  REQUIRE(injected != nullptr);
  CHECK(injected->text == "journaled steer");
  CHECK(snapshot->records[5].parent_id == snapshot->records[4].id);
  CHECK(snapshot->records[6].parent_id == snapshot->records[5].id);
  CHECK(
      std::get<pike::session::AssistantTurnRecord>(snapshot->records[6].record)
          .text == "steered answer");

  // A resumed history replays the same model-visible context.
  auto resumed =
      pike::session::ConversationHistory::Load(*journal, history.session_id());
  REQUIRE(resumed.has_value());
  const std::vector<pike::session::ConversationRecord> active =
      resumed->ActiveRecords();
  REQUIRE(active.size() == 7);
  const auto* active_injected = std::get_if<UserPromptRecord>(&active[5]);
  REQUIRE(active_injected != nullptr);
  CHECK(active_injected->text == "journaled steer");

  DrainPatches(live);
}

TEST_CASE(
    "PromptQueue: reentrant subscriptions do not replay a revision twice") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "first"},
                          StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "second"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-reentrant-subscribe"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  std::optional<pike::session::ReadModelSubscription> late;
  bool subscribed = false;
  [[maybe_unused]] auto existing =
      coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr || subscribed ||
            !std::holds_alternative<pike::session::PromptAdmitted>(
                patch->payload)) {
          return;
        }
        subscribed = true;
        // PromptAdmitted is rev1. This nested queue patch is rev2, and the
        // late subscriber's Base already contains rev2. The outbox must not
        // subsequently deliver rev2 to that subscriber a second time.
        REQUIRE(
            coordinator.Submit(SessionCommand{SubmitPrompt{.prompt = "queued"}})
                .has_value());
        late.emplace(coordinator.Subscribe(512));
      });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  REQUIRE(subscribed);
  REQUIRE(late.has_value());

  ReadModelBase initial;
  const std::vector<ReadModelPatch> patches = DrainPatches(*late, &initial);
  CHECK(initial.revision == 2);
  REQUIRE(!patches.empty());
  CHECK(patches.front().revision == initial.revision + 1);
  const auto applied = ApplyReadModelPatches(initial, patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == coordinator.Snapshot());
}

TEST_CASE(
    "PromptQueue: SubmitPrompt with reject_if_busy fails with kBusy when work "
    "or queued prompts exist") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockTurn failing;
  failing.events = {TextDelta{.text = "partial"}};
  failing.terminal_error =
      pike::MakeError(pike::ErrorCode::kUpstreamServerError, "mock 500");
  MockScript script;
  script.turns = {
      std::move(failing),
      MockTurn{.events = {TextDelta{.text = "fresh"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-reject-busy"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  std::optional<pike::ErrorCode> mid_run_err;
  bool queued_normal = false;
  auto live = coordinator.Subscribe(512, [&](const ReadModelEvent& event) {
    const auto* patch = std::get_if<ReadModelPatch>(&event);
    if (patch == nullptr || mid_run_err.has_value()) {
      return;
    }
    if (!std::holds_alternative<pike::session::AssistantTextDelta>(
            patch->payload)) {
      return;
    }
    const auto busy = coordinator.Submit(SessionCommand{
        SubmitPrompt{.prompt = "blocked", .reject_if_busy = true}});
    REQUIRE(!busy.has_value());
    mid_run_err = busy.error().code;
    queued_normal =
        coordinator.Submit(SessionCommand{SubmitPrompt{.prompt = "queued"}})
            .has_value();
  });

  const auto first =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"first"});
  REQUIRE(!first.has_value());
  CHECK(mid_run_err == pike::ErrorCode::kBusy);
  CHECK(queued_normal);
  REQUIRE(coordinator.Snapshot().queued_prompts.size() == 1);

  // Even after the run stops, a leftover queued prompt still rejects
  // `reject_if_busy` callers so foreign queued work is never silently absorbed.
  const auto leftover_busy = coordinator.Submit(SessionCommand{
      SubmitPrompt{.prompt = "still blocked", .reject_if_busy = true}});
  REQUIRE(!leftover_busy.has_value());
  CHECK(leftover_busy.error().code == pike::ErrorCode::kBusy);

  REQUIRE(coordinator.Submit(SessionCommand{ClearQueuedPrompts{}}).has_value());
  const auto second = pike::test::SubmitPromptAndWait(
      loop, coordinator,
      SubmitPrompt{.prompt = "clean", .reject_if_busy = true});
  REQUIRE(second.has_value());
  DrainPatches(live);
}
