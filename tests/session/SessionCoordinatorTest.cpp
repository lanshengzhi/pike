#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ModelRouter.hpp>
#include <pike/ai/OpenAiCompatAdapter.hpp>
#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include "ConversationHistory.hpp"
#include "SqliteSessionStore.hpp"
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/session/SessionDirectory.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/OffloadPool.hpp>
#include <pike/support/ProcDriver.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "LoopbackHttpServer.hpp"
#include "SessionTestHelpers.hpp"
#include "TempSessionDb.hpp"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <functional>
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
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ToolCall;
using pike::session::ActiveToolExecution;
using pike::session::AppendBranchSummary;
using pike::session::ApplyReadModelPatches;
using pike::session::AssistantTextDelta;
using pike::session::BranchSummaryRecord;
using pike::session::CloseSession;
using pike::session::CompactionBoundaryRecord;
using pike::session::InterruptRun;
using pike::session::PromptAdmitted;
using pike::session::ReadModelBase;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RecordAppended;
using pike::session::RunFinished;
using pike::session::RunUserBash;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionStatus;
using pike::session::SubmitPrompt;
using pike::session::SwitchBranch;
using pike::session::ToolCompleted;
using pike::session::ToolExecutionRecord;
using pike::session::ToolOutputDelta;
using pike::session::ToolPhaseChanged;
using pike::session::ToolStarted;
using pike::session::UserBashRecord;
using pike::session::UserPromptRecord;

class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-coordinator-test-XXXXXX";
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

struct CapturedStream {
  ReadModelBase initial{};
  std::vector<ReadModelPatch> patches{};
  bool resumed_from_base{false};
};

CapturedStream DrainAll(pike::session::ReadModelSubscription& subscription) {
  CapturedStream capture;
  for (ReadModelEvent& event : subscription.Drain()) {
    if (auto* base = std::get_if<ReadModelBase>(&event)) {
      capture.initial = std::move(*base);
      capture.resumed_from_base = true;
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

MockScript TwoTurnToolScript(std::string command) {
  MockScript script;
  script.turns = {
      MockTurn{
          .events = {TextDelta{.text = "Checking. "},
                     ToolCall{.index = 0,
                              .id = "c_bash",
                              .name = "bash",
                              .arguments = "{\"command\":\"" + command + "\"}"},
                     StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "Done."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  return script;
}

void WriteTextFile(const std::string& path, std::string_view content) {
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path{path}.parent_path(),
                                      ec);
  REQUIRE(!ec);
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  REQUIRE(fd >= 0);
  std::size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd, content.data() + written, content.size() - written);
    REQUIRE(n > 0);
    written += static_cast<std::size_t>(n);
  }
  REQUIRE(::close(fd) == 0);
}

std::string ReadTextFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  REQUIRE(fd >= 0);
  std::string content;
  char buffer[256];
  ssize_t n = 0;
  while ((n = ::read(fd, buffer, sizeof(buffer))) > 0) {
    content.append(buffer, static_cast<std::size_t>(n));
  }
  REQUIRE(::close(fd) == 0);
  return content;
}

pike::tools::ToolOutcome RunToolSync(pike::EventLoop& loop,
                                     pike::tools::ToolPipeline& pipeline,
                                     std::string name, std::string arguments) {
  const std::vector<pike::tools::ToolCallRequest> calls = {
      pike::tools::ToolCallRequest{.id = "sync-call",
                                   .name = std::move(name),
                                   .arguments = std::move(arguments)}};
  std::optional<std::vector<pike::tools::ToolOutcome>> outcomes;
  const pike::OpId op = pipeline.StartBatch(
      calls, [&outcomes](std::vector<pike::tools::ToolOutcome> result) {
        outcomes = std::move(result);
      });
  if (!outcomes.has_value()) {
    REQUIRE(loop.RunUntil(op, pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
  }
  REQUIRE(outcomes.has_value());
  REQUIRE(outcomes->size() == 1);
  return std::move(outcomes->front());
}

class ProbeAdapter final : public pike::ai::ProviderAdapter {
 public:
  explicit ProbeAdapter(std::function<void()> on_second_stream)
      : on_second_stream_(std::move(on_second_stream)) {}

  pike::Result<pike::OpId> StartStream(
      const pike::ai::InferenceRequest&, EventCallback on_event,
      CompletionCallback on_complete) override {
    ++calls_;
    if (calls_ == 2) {
      on_second_stream_();
      on_event(TextDelta{.text = "done"});
      on_event(StreamFinished{.reason = FinishReason::kStop});
      if (on_complete) {
        on_complete(pike::Ok());
      }
      return static_cast<pike::OpId>(calls_);
    }
    on_event(TextDelta{.text = "first"});
    on_event(ToolCall{.index = 0,
                      .id = "c_probe",
                      .name = "bash",
                      .arguments = R"({"command":"true"})"});
    on_event(StreamFinished{.reason = FinishReason::kToolCalls});
    if (on_complete) {
      on_complete(pike::Ok());
    }
    return static_cast<pike::OpId>(calls_);
  }

 private:
  std::function<void()> on_second_stream_;
  int calls_{0};
};

std::string OpenAiSse(std::string text) {
  return "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" +
         std::move(text) +
         "\"},\"finish_reason\":null}]}\n\n"
         "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
         "\"stop\"}]}\n\n";
}

pike::testing::HttpResponseScript OpenAiReply(std::string text) {
  return pike::testing::HttpResponseScript{
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {OpenAiSse(std::move(text))},
  };
}

pike::testing::HttpResponseScript ContextOverflowReply() {
  return pike::testing::HttpResponseScript{
      .status = 400,
      .status_text = "Bad Request",
      .headers = {{"Content-Type", "application/json"}},
      .chunks =
          {R"({"error":{"message":"prompt too long","type":"invalid_request_error","code":"context_length_exceeded"}})"},
  };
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

// A record whose presence makes the injected estimator cross any test window
// deterministically, independent of tool-schema and system-prompt sizes.
std::string LargeMarkedText() {
  return std::string(400, 'x') + " LARGE_CONTEXT_MARKER";
}

std::size_t MarkerTokenEstimate(std::string_view text) {
  return text.find("LARGE_CONTEXT_MARKER") != std::string_view::npos ? 1000 : 1;
}

class MetadataProbeAdapter final : public pike::ai::ProviderAdapter {
 public:
  pike::Result<pike::OpId> StartStream(
      const pike::ai::InferenceRequest& request, EventCallback on_event,
      CompletionCallback on_complete) override {
    requests_.push_back(request);
    on_event(TextDelta{.text = "metadata-reply"});
    on_event(StreamFinished{.reason = FinishReason::kStop});
    if (on_complete) {
      on_complete(pike::Ok());
    }
    return static_cast<pike::OpId>(requests_.size());
  }

  pike::Result<void> ValidateModel(std::string_view model) const override {
    if (model == "old" || model == "new") {
      return pike::Ok();
    }
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "unknown model id '" + std::string{model} + "'");
  }

  std::optional<pike::ai::ModelInfo> ResolveModel(
      std::string_view model) const override {
    if (model == "old") {
      return pike::ai::ModelInfo{
          .id = "old",
          .context_window = 120,
          .max_output_tokens = 8000,
      };
    }
    // "new" is accepted by SelectModel but its metadata refresh fails.
    return std::nullopt;
  }

  const std::vector<pike::ai::InferenceRequest>& Requests() const noexcept {
    return requests_;
  }

 private:
  std::vector<pike::ai::InferenceRequest> requests_;
};

}  // namespace

TEST_CASE(
    "SessionCoordinator: every turn transition is published through one patch "
    "stream") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{TwoTurnToolScript("printf 'one\\ntwo\\n'")};
  pike::session::ConversationHistory history{"s-transitions"};
  SessionCoordinator coordinator{
      loop,
      adapter,
      pipeline,
      history,
      {.system_prompt = "system", .model = "mock-model"}};

  auto stream = coordinator.Subscribe(512);
  const auto submitted =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
  REQUIRE(submitted.has_value());
  const ReadModelBase final_state = coordinator.Snapshot();

  const CapturedStream captured = DrainAll(stream);
  CHECK(captured.initial.revision == 0);
  CHECK(captured.patches.size() == final_state.revision);
  CHECK(CountPatches<PromptAdmitted>(captured.patches) == 1);
  CHECK(CountPatches<AssistantTextDelta>(captured.patches) >= 2);
  // genesis, prompt, tool-calling assistant, and final assistant (tool result
  // uses ToolCompleted).
  CHECK(CountPatches<RecordAppended>(captured.patches) == 4);
  CHECK(CountPatches<ToolStarted>(captured.patches) == 1);
  CHECK(CountPatches<ToolOutputDelta>(captured.patches) >= 1);
  CHECK(CountPatches<ToolPhaseChanged>(captured.patches) >= 1);
  CHECK(CountPatches<ToolCompleted>(captured.patches) == 1);
  CHECK(CountPatches<RunFinished>(captured.patches) == 1);

  const auto applied =
      ApplyReadModelPatches(captured.initial, captured.patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == final_state);
  CHECK(final_state.status == SessionStatus::kIdle);
  CHECK(final_state.prompt_runs == 1);
  CHECK(final_state.prompt == "go");
  CHECK(final_state.streaming_text.empty());
  CHECK(final_state.active_tools.empty());
  REQUIRE(final_state.records.size() == 5);
  CHECK(final_state.active_cursor == final_state.records.back().id);
  const auto& final_assistant = std::get<pike::session::AssistantTurnRecord>(
      final_state.records[4].record);
  CHECK(final_assistant.text == "Done.");
  CHECK(final_assistant.stop_reason == "stop");
}

TEST_CASE(
    "SessionCoordinator: a mid-turn late joiner receives the live tool tail "
    "and converges") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{
      TwoTurnToolScript("printf 'first'; sleep 0.8; printf -- '-second'")};
  pike::session::ConversationHistory history{"s-late"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  auto early = coordinator.Subscribe(512);
  std::optional<pike::session::ReadModelSubscription> late;
  ReadModelBase mid_turn{};
  const pike::OpId attach_timer =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{250}, [&] {
        late.emplace(coordinator.Subscribe(512));
        mid_turn = coordinator.Snapshot();
      });

  const auto submitted =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
  REQUIRE(submitted.has_value());
  CHECK(loop.CancelTimer(attach_timer) == false);
  REQUIRE(late.has_value());

  // The mid-turn Base is self-sufficient: it carries the in-flight tool and
  // the partial stdout already produced, with no earlier deltas required.
  REQUIRE(mid_turn.active_tools.size() == 1);
  CHECK(mid_turn.active_tools[0].tool_name == "bash");
  CHECK(mid_turn.active_tools[0].stdout_tail.find("first") !=
        std::string::npos);
  CHECK(mid_turn.active_tools[0].stdout_tail.find("-second") ==
        std::string::npos);

  const CapturedStream early_capture = DrainAll(early);
  const CapturedStream late_capture = DrainAll(*late);

  // The late joiner's Base equals the early observer's state at that revision.
  ReadModelBase early_at_attach = early_capture.initial;
  for (const ReadModelPatch& patch : early_capture.patches) {
    if (patch.revision > mid_turn.revision) {
      break;
    }
    early_at_attach =
        pike::session::ApplyReadModelPatch(early_at_attach, patch);
  }
  CHECK(early_at_attach == mid_turn);

  const ReadModelBase final_state = coordinator.Snapshot();
  const auto early_applied =
      ApplyReadModelPatches(early_capture.initial, early_capture.patches);
  REQUIRE(early_applied.has_value());
  CHECK(*early_applied == final_state);

  const ReadModelBase late_start =
      late_capture.resumed_from_base ? late_capture.initial : mid_turn;
  const auto late_applied =
      ApplyReadModelPatches(late_start, late_capture.patches);
  REQUIRE(late_applied.has_value());
  CHECK(*late_applied == final_state);
  CHECK(final_state.active_tools.empty());
}

TEST_CASE(
    "SessionCoordinator: a subscription queue overflow recovers with one fresh "
    "Base") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  for (int i = 0; i < 20; ++i) {
    script.events.push_back(
        TextDelta{.text = std::string(1, static_cast<char>('a' + i))});
  }
  script.events.push_back(StreamFinished{.reason = FinishReason::kStop});
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-overflow"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  auto overflowing = coordinator.Subscribe(2);
  auto healthy = coordinator.Subscribe(512);
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  CHECK(overflowing.overflowed());

  const std::vector<ReadModelEvent> recovered = overflowing.Drain();
  REQUIRE(recovered.size() == 1);
  const auto* base = std::get_if<ReadModelBase>(&recovered[0]);
  REQUIRE(base != nullptr);
  CHECK(*base == coordinator.Snapshot());
  CHECK(!overflowing.overflowed());

  const CapturedStream healthy_capture = DrainAll(healthy);
  const auto applied =
      ApplyReadModelPatches(healthy_capture.initial, healthy_capture.patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == *base);
}

TEST_CASE(
    "SessionCoordinator: branch switch and close are versioned transitions") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{}};
  pike::session::ConversationHistory history{"s-branch"};
  REQUIRE(history.Append(UserPromptRecord{.text = "root"}).has_value());
  const std::string root_record = history.entries().back().id;
  REQUIRE(history.Append(pike::session::AssistantTurnRecord{.text = "alt"})
              .has_value());
  REQUIRE(history.Append(UserPromptRecord{.text = "tip"}).has_value());
  const std::string tip_record = history.entries().back().id;

  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};
  auto stream = coordinator.Subscribe(64);

  REQUIRE(coordinator.Submit(SessionCommand{SwitchBranch{root_record}})
              .has_value());
  CHECK(coordinator.Snapshot().active_cursor == root_record);
  CHECK(coordinator.Snapshot().lineage ==
        std::vector<std::string>{root_record});
  const ReadModelBase after_switch = coordinator.Snapshot();

  REQUIRE(coordinator.Submit(SessionCommand{CloseSession{}}).has_value());
  CHECK(coordinator.Snapshot().status == SessionStatus::kClosed);
  const auto rejected =
      coordinator.Submit(SessionCommand{SubmitPrompt{"after close"}});
  CHECK(!rejected.has_value());

  const CapturedStream captured = DrainAll(stream);
  CHECK(CountPatches<pike::session::BranchSwitched>(captured.patches) == 1);
  CHECK(CountPatches<pike::session::SessionClosed>(captured.patches) == 1);
  const auto applied =
      ApplyReadModelPatches(captured.initial, captured.patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == coordinator.Snapshot());
  CHECK(history.active_cursor() == root_record);
  CHECK(tip_record != root_record);

  // Lineage is structural state, not a counter: the fork projects exactly the
  // history's active lineage, and an observer attaching after the switch sees
  // the same lineage in its first Base snapshot.
  auto late = coordinator.Subscribe(64);
  const CapturedStream late_capture = DrainAll(late);
  CHECK(late_capture.patches.empty());
  CHECK(late_capture.initial.lineage == after_switch.lineage);
  CHECK(late_capture.initial.lineage == std::vector<std::string>{root_record});
}

TEST_CASE(
    "SessionCoordinator: UserBash and BranchSummary commands append records "
    "through the stream") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{}};
  pike::session::ConversationHistory history{"s-producers"};
  SessionCoordinator coordinator{
      loop,
      adapter,
      pipeline,
      history,
      {.model = "mock-model", .user_bash_working_directory = workspace.Path()}};
  auto stream = coordinator.Subscribe(64);

  REQUIRE(pike::test::SubmitUserBashAndWait(loop, coordinator,
                                            RunUserBash{.command = "printf hi"})
              .has_value());
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  AppendBranchSummary{.summary = "left the old branch"}})
              .has_value());

  const ReadModelBase snapshot = coordinator.Snapshot();
  REQUIRE(snapshot.records.size() == 2);
  const auto* bash = std::get_if<UserBashRecord>(&snapshot.records[0].record);
  REQUIRE(bash != nullptr);
  CHECK(bash->command == "printf hi");
  CHECK(bash->output == "hi");
  CHECK(bash->exit_code == 0);
  CHECK(bash->success);
  const auto* summary =
      std::get_if<BranchSummaryRecord>(&snapshot.records[1].record);
  REQUIRE(summary != nullptr);
  CHECK(summary->summary == "left the old branch");
  CHECK(summary->source_branch_id == "s-producers");
  CHECK(summary->source_record_id == snapshot.records[0].id);

  const CapturedStream captured = DrainAll(stream);
  CHECK(CountPatches<RecordAppended>(captured.patches) == 2);
  const auto applied =
      ApplyReadModelPatches(captured.initial, captured.patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == snapshot);
}

TEST_CASE(
    "SessionCoordinator: records are committed to the journal before the run "
    "completes") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  auto journal = pike::session::SqliteSessionStore::Open(db.path());
  REQUIRE(journal.has_value());
  auto created =
      pike::session::ConversationHistory::Create(*journal, "incremental");
  REQUIRE(created.has_value());
  pike::session::ConversationHistory history = std::move(*created);

  std::size_t records_during_run = 0;
  ProbeAdapter adapter{[&] {
    auto snapshot = journal->LoadSession(history.session_id());
    REQUIRE(snapshot.has_value());
    records_during_run = snapshot->records.size();
  }};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"})
              .has_value());
  // At the second provider request: session_info + user prompt + assistant turn
  // + tool execution were already durable; the final assistant turn was not.
  CHECK(records_during_run == 4);

  auto final_snapshot = journal->LoadSession(history.session_id());
  REQUIRE(final_snapshot.has_value());
  // session_info, prompt, assistant, tool, final answer.
  CHECK(final_snapshot->records.size() == 5);
  CHECK(coordinator.Snapshot().records.size() == 5);
  const auto& final_assistant = std::get<pike::session::AssistantTurnRecord>(
      final_snapshot->records[4].record);
  CHECK(final_assistant.text == "done");
  CHECK(final_assistant.stop_reason == "stop");
}

TEST_CASE(
    "SessionCoordinator: an interrupt command cancels the active provider "
    "transfer") {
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
  pike::session::ConversationHistory history{"s-interrupt"};
  SessionCoordinator coordinator{
      loop, compat_adapter, pipeline, history, {.model = "mock-model"}};

  bool interrupt_submitted = false;
  const pike::OpId timer =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{50}, [&] {
        interrupt_submitted =
            coordinator.Submit(SessionCommand{InterruptRun{}}).has_value();
      });

  const auto result = pike::test::SubmitPromptAndWait(loop, coordinator,
                                                      SubmitPrompt{"stop me"});
  CHECK(loop.CancelTimer(timer) == false);
  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kCancelled);
  CHECK(interrupt_submitted);
  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  // The interrupted transfer classifies the run as Aborted, not as a
  // Cancelled failure: the outcome is projected and the error state stays
  // clean (ADR-0003).
  CHECK(snapshot.last_outcome == pike::session::RunOutcome::kAborted);
  CHECK(snapshot.last_error_code.empty());
  CHECK(snapshot.last_error_message.empty());
  CHECK(!snapshot.interrupt_requested);
}

TEST_CASE(
    "SessionCoordinator: an interrupt during in-flight tool work records "
    "aborted results and persists them") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  // Turn 1 requests a slow bash call; the scripted second turn must never be
  // consumed because the interrupt ends the run at the next model request.
  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "Working. "},
                          ToolCall{.index = 0,
                                   .id = "c_slow",
                                   .name = "bash",
                                   .arguments = "{\"command\":\"sleep 30\"}"},
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "must not arrive"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  auto journal = pike::session::SqliteSessionStore::Open(db.path());
  REQUIRE(journal.has_value());
  auto created =
      pike::session::ConversationHistory::Create(*journal, "tool abort");
  REQUIRE(created.has_value());
  pike::session::ConversationHistory history = std::move(*created);
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  bool interrupt_submitted = false;
  const pike::OpId timer =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{50}, [&] {
        interrupt_submitted =
            coordinator.Submit(SessionCommand{InterruptRun{}}).has_value();
      });

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
  CHECK(loop.CancelTimer(timer) == false);
  REQUIRE(!result.has_value());
  CHECK(interrupt_submitted);
  // The engine ended the run at the next-request interrupt boundary.
  CHECK(result.error().code == pike::ErrorCode::kCancelled);
  CHECK(result.error().message == "prompt run interrupted");
  REQUIRE(adapter.Requests().size() == 1);

  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  CHECK(snapshot.last_outcome == pike::session::RunOutcome::kAborted);
  CHECK(snapshot.last_error_code.empty());

  // The in-flight tool call recorded an aborted result ("Operation aborted"),
  // and the run's aborted assistant entry persists stop_reason="aborted" +
  // error_message directly on the AssistantTurnRecord (ADR-0003).
  const auto persisted = journal->LoadSession(history.session_id());
  REQUIRE(persisted.has_value());
  // session_info ("tool abort"), user prompt, tool-calling assistant,
  // aborted tool result, aborted empty-content assistant turn.
  REQUIRE(persisted->records.size() == 5);
  const auto* aborted_tool =
      std::get_if<ToolExecutionRecord>(&persisted->records[3].record);
  REQUIRE(aborted_tool != nullptr);
  CHECK(aborted_tool->tool_call_id == "c_slow");
  CHECK(!aborted_tool->success);
  CHECK(aborted_tool->error_code == "Cancelled");
  CHECK(aborted_tool->error_message == "Operation aborted");
  const auto* aborted_turn = std::get_if<pike::session::AssistantTurnRecord>(
      &persisted->records[4].record);
  REQUIRE(aborted_turn != nullptr);
  CHECK(aborted_turn->text.empty());
  CHECK(aborted_turn->stop_reason == "aborted");
  CHECK(aborted_turn->error_message == "prompt run interrupted");
}

TEST_CASE(
    "SessionCoordinator::Open owns the journal and history through the session "
    "lifecycle") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  // One-turn script reused for every prompt submitted in this test.
  const auto make_adapter = [] {
    return MockAdapter{MockScript{
        .turns = {MockTurn{
            .events = {TextDelta{.text = "hi"},
                       StreamFinished{.reason = FinishReason::kStop}}}}}};
  };

  std::string session_id;
  {
    MockAdapter adapter = make_adapter();
    auto opened = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec::New("opened fresh", db.path()));
    REQUIRE(opened.has_value());
    auto coordinator = std::move(*opened);
    session_id = coordinator->Snapshot().session_id;
    CHECK(!session_id.empty());

    // The durable session appears in listings only after its first commit.
    auto listed = pike::session::ListPersistedSessions(db.path());
    REQUIRE(listed.has_value());
    CHECK(listed->empty());

    REQUIRE(
        pike::test::SubmitPromptAndWait(loop, *coordinator, SubmitPrompt{"one"})
            .has_value());
    // session_info ("opened fresh"), prompt, assistant.
    CHECK(coordinator->Snapshot().records.size() == 3);
    // The coordinator (not the caller) owns the session store: the session is
    // listable without any external SqliteSessionStore handle.
    listed = pike::session::ListPersistedSessions(db.path());
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1);
    CHECK((*listed)[0].session_id == session_id);
    CHECK((*listed)[0].title == "opened fresh");
    CHECK((*listed)[0].record_count == 3);
  }  // <- coordinator and its owned journal/history are destroyed here.

  // Resume reloads the persisted tree and cursor into a coordinator-owned
  // history.
  const std::string prompt_record_id = [&] {
    MockAdapter adapter = make_adapter();
    auto reopened = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec::Open(session_id, db.path()));
    REQUIRE(reopened.has_value());
    auto coordinator = std::move(*reopened);
    const ReadModelBase snapshot = coordinator->Snapshot();
    CHECK(snapshot.session_id == session_id);
    CHECK(snapshot.records.size() == 3);
    CHECK(snapshot.lineage.size() == 3);
    REQUIRE(
        pike::test::SubmitPromptAndWait(loop, *coordinator, SubmitPrompt{"two"})
            .has_value());
    return snapshot.records[1].id;
  }();

  // Open + fork_record_id re-points the cursor before the first Base snapshot,
  // so the next append branches from the forked record.
  {
    MockAdapter adapter = make_adapter();
    auto forked = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec::Open(session_id, db.path(),
                                             prompt_record_id));
    REQUIRE(forked.has_value());
    auto coordinator = std::move(*forked);
    CHECK(coordinator->Snapshot().active_cursor == prompt_record_id);
    REQUIRE(pike::test::SubmitPromptAndWait(loop, *coordinator,
                                            SubmitPrompt{"branched"})
                .has_value());

    auto listed = pike::session::ListPersistedSessions(db.path());
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1);
    // 3 ("opened fresh"+"one") + 2 ("two") + 2 ("branched") durable records.
    CHECK((*listed)[0].record_count == 7);
  }
}

TEST_CASE("SessionCoordinator::Open surfaces typed resume and fork errors") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{
      .turns = {MockTurn{
          .events = {TextDelta{.text = "hi"},
                     StreamFinished{.reason = FinishReason::kStop}}}}}};

  const auto missing = SessionCoordinator::Open(
      loop, adapter, pipeline, {.model = "mock-model"},
      pike::session::SessionOpenSpec::Open("s-missing", db.path()));
  REQUIRE(!missing.has_value());
  CHECK(missing.error().code == pike::ErrorCode::kNotFound);

  // A fork against an unknown record fails before any coordinator exists.
  auto opened = SessionCoordinator::Open(
      loop, adapter, pipeline, {.model = "mock-model"},
      pike::session::SessionOpenSpec::New("seed", db.path()));
  REQUIRE(opened.has_value());
  const std::string session_id = (*opened)->Snapshot().session_id;
  REQUIRE(pike::test::SubmitPromptAndWait(loop, **opened,
                                          SubmitPrompt{"seed prompt"})
              .has_value());
  (*opened).reset();

  const auto bad_fork = SessionCoordinator::Open(
      loop, adapter, pipeline, {.model = "mock-model"},
      pike::session::SessionOpenSpec::Open(session_id, db.path(), "r-missing"));
  REQUIRE(!bad_fork.has_value());
  CHECK(bad_fork.error().code == pike::ErrorCode::kNotFound);
}

TEST_CASE(
    "SessionCoordinator: router affinity follows the active session identity") {
  pike::EventLoop loop;
  TempDir workspace;
  std::vector<std::string> captured_requests;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        captured_requests.emplace_back(request);
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks =
                {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                 "\"ok\"},\"finish_reason\":null}]}\n\n"
                 "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                 "\"finish_reason\":\"stop\"}]}\n\n"},
        };
      }};
  REQUIRE(server.ok());
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  pike::ai::ModelRouter::Config router_cfg;
  router_cfg.providers["local"] = pike::ai::ProviderRouteConfig{
      .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/v1",
  };
  pike::ai::ModelRouter router{*transport, std::move(router_cfg)};

  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  pike::session::ConversationHistory history{"s-affinity"};
  SessionCoordinator coordinator{
      loop, router, pipeline, history, {.model = "local/mock-model"}};

  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"hello"})
          .has_value());
  REQUIRE(captured_requests.size() == 1);
  CHECK(captured_requests[0].find("\"prompt_cache_key\":\"s-affinity\"") !=
        std::string::npos);
}

TEST_CASE(
    "SessionCoordinator: SwitchModel uses ModelRouter and updates model "
    "metadata") {
  pike::EventLoop loop;
  TempDir workspace;
  std::vector<std::string> requests;
  pike::testing::LoopbackHttpServer server{loop, [&](std::string_view request) {
                                             requests.emplace_back(request);
                                             return OpenAiReply("answer");
                                           }};
  REQUIRE(server.ok());
  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport);
  pike::ai::ModelRouter::Config router_cfg;
  router_cfg.providers["local"] = pike::ai::ProviderRouteConfig{
      .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server.BaseUrl() + "/v1",
  };
  router_cfg.catalog_overrides = {
      {.id = "model-a", .provider = "local", .context_window = 100000},
      {.id = "model-b", .provider = "local", .context_window = 200000},
  };
  router_cfg.default_model = "local/model-a";
  pike::ai::ModelRouter runtime{*transport, std::move(router_cfg)};
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  pike::session::ConversationHistory history{"s-switch-model"};
  SessionCoordinator coordinator{
      loop, runtime, pipeline, history, {.model = "local/model-a"}};
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"first"}));
  REQUIRE(coordinator.Submit(
      SessionCommand{pike::session::SwitchModel{.model = "local/model-b"}}));
  REQUIRE(coordinator.CurrentModelInfo());
  CHECK(coordinator.CurrentModelInfo()->context_window == 200000);
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"second"}));
  REQUIRE(requests.size() == 2);
  CHECK(requests[0].find("\"model\":\"model-a\"") != std::string::npos);
  CHECK(requests[1].find("\"model\":\"model-b\"") != std::string::npos);
  CHECK(requests[1].find("\"prompt_cache_key\":\"s-switch-model\"") !=
        std::string::npos);
  CHECK_FALSE(coordinator.Submit(
      SessionCommand{pike::session::SwitchModel{.model = "missing/model"}}));
}

TEST_CASE(
    "SessionCoordinator: model switches refresh proactive compaction and keep "
    "overflow recovery") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  std::vector<std::string> requests_a;
  std::vector<std::string> requests_b;
  std::deque<pike::testing::HttpResponseScript> replies_a;
  std::deque<pike::testing::HttpResponseScript> replies_b;
  pike::testing::LoopbackHttpServer server_a{
      loop, [&](std::string_view request) {
        const bool is_b =
            request.find("\"model\":\"window-b\"") != std::string_view::npos;
        auto& requests = is_b ? requests_b : requests_a;
        auto& replies = is_b ? replies_b : replies_a;
        requests.emplace_back(request);
        if (replies.empty())
          return pike::testing::HttpResponseScript{
              .status = 500, .status_text = "Internal Server Error"};
        auto response = std::move(replies.front());
        replies.pop_front();
        return response;
      }};
  REQUIRE(server_a.ok());

  replies_a.push_back(OpenAiReply("SUMMARY-A1"));
  replies_a.push_back(OpenAiReply("answer-a1"));
  replies_a.push_back(OpenAiReply("SUMMARY-A2"));
  replies_a.push_back(OpenAiReply("answer-a2"));
  replies_b.push_back(ContextOverflowReply());
  replies_b.push_back(OpenAiReply("SUMMARY-B"));
  replies_b.push_back(OpenAiReply(LargeMarkedText()));

  auto transport = pike::HttpClient::Create(loop);
  REQUIRE(transport.has_value());
  pike::ai::ModelRouter::Config router_cfg;
  router_cfg.providers["local"] = pike::ai::ProviderRouteConfig{
      .protocol = pike::ai::ProviderProtocol::kOpenAiChatCompletions,
      .base_url = server_a.BaseUrl() + "/v1",
  };
  router_cfg.catalog_overrides = {
      {.id = "window-a",
       .provider = "local",
       .context_window = 120,
       .max_output_tokens = 8000},
      {.id = "window-b",
       .provider = "local",
       .context_window = 0,
       .max_output_tokens = 8000},
  };
  router_cfg.default_model = "local/window-a";
  pike::ai::ModelRouter runtime{*transport, std::move(router_cfg)};

  SessionCoordinator::Config config;
  config.model = "local/window-a";
  config.system_prompt = "You are pike.";
  config.recovery.max_retries = 0;
  config.compaction.reserve_tokens = 20;
  config.compaction.keep_recent_tokens = 3;
  config.compaction.token_estimator = MarkerTokenEstimate;

  pike::session::ConversationHistory history{"s-window-switch"};
  REQUIRE(history.Append(UserPromptRecord{.text = "first goal"}).has_value());
  REQUIRE(
      history
          .Append(pike::session::AssistantTurnRecord{.text = LargeMarkedText()})
          .has_value());
  REQUIRE(history.Append(UserPromptRecord{.text = "continue"}).has_value());
  SessionCoordinator coordinator{loop, runtime, pipeline, history, config};

  const auto initial = coordinator.CurrentModelInfo();
  REQUIRE(initial.has_value());
  CHECK(initial->id == "window-a");
  CHECK(initial->context_window == 120);

  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"next-a"})
          .has_value());
  REQUIRE(requests_a.size() == 2);
  CHECK(requests_b.empty());
  CHECK(requests_a[0].find("context compaction summarizer") !=
        std::string::npos);
  CHECK(requests_a[0].find("\"model\":\"window-a\"") != std::string::npos);
  CHECK(requests_a[1].find("next-a") != std::string::npos);
  CHECK(requests_a[1].find("\"model\":\"window-a\"") != std::string::npos);
  auto boundaries = Boundaries(coordinator.Snapshot());
  REQUIRE(boundaries.size() == 1);
  CHECK(boundaries[0].summary == "SUMMARY-A1");

  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::SwitchModel{.model = "local/window-b"}})
              .has_value());
  const auto switched = coordinator.CurrentModelInfo();
  REQUIRE(switched.has_value());
  CHECK(switched->id == "window-b");
  CHECK(switched->context_window == 0);

  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"next-b"})
          .has_value());
  REQUIRE(requests_b.size() == 3);
  CHECK(requests_a.size() == 2);
  CHECK(requests_b[0].find("context compaction summarizer") ==
        std::string::npos);
  CHECK(requests_b[0].find("next-b") != std::string::npos);
  CHECK(requests_b[0].find("\"model\":\"window-b\"") != std::string::npos);
  CHECK(requests_b[1].find("context compaction summarizer") !=
        std::string::npos);
  CHECK(requests_b[2].find("\"model\":\"window-b\"") != std::string::npos);
  boundaries = Boundaries(coordinator.Snapshot());
  REQUIRE(boundaries.size() == 2);
  CHECK(boundaries[1].summary == "SUMMARY-B");

  // Switching back restores A's window and proactive compaction.
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::SwitchModel{.model = "window-a"}})
              .has_value());
  const auto restored = coordinator.CurrentModelInfo();
  REQUIRE(restored.has_value());
  CHECK(restored->id == "window-a");
  CHECK(restored->context_window == 120);

  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"next-c"})
          .has_value());
  REQUIRE(requests_a.size() == 4);
  CHECK(requests_b.size() == 3);
  CHECK(requests_a[2].find("context compaction summarizer") !=
        std::string::npos);
  CHECK(requests_a[3].find("next-c") != std::string::npos);
  CHECK(requests_a[3].find("\"model\":\"window-a\"") != std::string::npos);
  boundaries = Boundaries(coordinator.Snapshot());
  REQUIRE(boundaries.size() == 3);
  CHECK(boundaries[2].summary == "SUMMARY-A2");
}

TEST_CASE(
    "SessionCoordinator: a failed model refresh preserves model and compaction "
    "budget") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MetadataProbeAdapter adapter;

  SessionCoordinator::Config config;
  config.model = "old";
  config.system_prompt = "You are pike.";
  config.compaction.reserve_tokens = 20;
  config.compaction.keep_recent_tokens = 3;
  config.compaction.token_estimator = MarkerTokenEstimate;

  pike::session::ConversationHistory history{"s-refresh-failure"};
  REQUIRE(history.Append(UserPromptRecord{.text = "first goal"}).has_value());
  REQUIRE(
      history
          .Append(pike::session::AssistantTurnRecord{.text = LargeMarkedText()})
          .has_value());
  REQUIRE(history.Append(UserPromptRecord{.text = "continue"}).has_value());
  SessionCoordinator coordinator{loop, adapter, pipeline, history, config};

  const auto old_info = coordinator.CurrentModelInfo();
  REQUIRE(old_info.has_value());
  CHECK(old_info->id == "old");
  CHECK(old_info->context_window == 120);

  const auto unknown = coordinator.Submit(
      SessionCommand{pike::session::SwitchModel{.model = "missing"}});
  REQUIRE(!unknown.has_value());
  CHECK(unknown.error().code == pike::ErrorCode::kNotFound);
  CHECK(coordinator.CurrentModelInfo() == old_info);

  // "new" passes ValidateModel but cannot resolve metadata after selection.
  const auto stale = coordinator.Submit(
      SessionCommand{pike::session::SwitchModel{.model = "new"}});
  REQUIRE(!stale.has_value());
  CHECK(stale.error().code == pike::ErrorCode::kNotFound);
  CHECK(coordinator.CurrentModelInfo() == old_info);

  // The old model's window must still drive the pre-run compaction, and both
  // the summarizer and the final request must stay on the old model id.
  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"next"})
          .has_value());
  REQUIRE(adapter.Requests().size() == 2);
  CHECK(adapter.Requests()[0].model == "old");
  CHECK(adapter.Requests()[0].tools.empty());
  CHECK(adapter.Requests()[1].model == "old");
  CHECK(adapter.Requests()[1].messages.back().content == "next");
  const auto boundaries = Boundaries(coordinator.Snapshot());
  REQUIRE(boundaries.size() == 1);
  CHECK(boundaries[0].summary == "metadata-reply");
}

TEST_CASE(
    "SessionCoordinator: configured thinking level reaches the inference "
    "request") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{
      .turns = {MockTurn{
          .events = {TextDelta{.text = "ok"},
                     StreamFinished{.reason = FinishReason::kStop}}}}}};
  pike::session::ConversationHistory history{"s-thinking"};
  SessionCoordinator coordinator{
      loop,
      adapter,
      pipeline,
      history,
      {.model = "mock-model", .thinking = pike::ai::ThinkingLevel::kHigh}};

  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"think"})
          .has_value());
  REQUIRE(adapter.Requests().size() == 1);
  CHECK(adapter.Requests()[0].thinking == pike::ai::ThinkingLevel::kHigh);
}

TEST_CASE(
    "SessionCoordinator: SubmitPrompt and RunUserBash admit non-blockingly and "
    "InterruptRun cancels UserBash") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  SUBCASE("SubmitPrompt returns immediately while slow bash tool runs") {
    MockScript script;
    script.turns = {
        MockTurn{
            .events = {ToolCall{.index = 0,
                                .id = "c_wait",
                                .name = "bash",
                                .arguments = R"({"command":"sleep 30"})"},
                       StreamFinished{.reason = FinishReason::kToolCalls}}},
    };
    MockAdapter adapter{std::move(script)};
    pike::session::ConversationHistory history{"s-async-admit"};
    SessionCoordinator coordinator{
        loop, adapter, pipeline, history, {.model = "mock-model"}};

    const auto started = pike::EventLoop::Now();
    REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"go"}}).has_value());
    // Must return immediately without blocking on the 30s sleep.
    CHECK(pike::EventLoop::Now() - started < std::chrono::milliseconds{500});
    CHECK(coordinator.HasActiveWork());
    CHECK(coordinator.Snapshot().status == SessionStatus::kRunning);

    // Concurrent steering prompt is admitted while the run is active.
    REQUIRE(coordinator
                .Submit(SessionCommand{SubmitPrompt{
                    .prompt = "steer while running",
                    .delivery = pike::session::PromptDelivery::kSteer}})
                .has_value());
    CHECK(coordinator.Snapshot().queued_prompts.size() == 1);

    // Interrupt terminates the run on the same tick.
    const pike::OpId done_op = loop.CreateOp();
    bool saw_finished = false;
    [[maybe_unused]] auto sub = coordinator.Subscribe(
        0, [&loop, done_op, &saw_finished](const ReadModelEvent& ev) {
          if (const auto* patch = std::get_if<ReadModelPatch>(&ev)) {
            if (std::holds_alternative<RunFinished>(patch->payload)) {
              saw_finished = true;
              loop.Complete(done_op);
            }
          }
        });
    REQUIRE(coordinator.Submit(SessionCommand{InterruptRun{}}).has_value());
    if (!saw_finished) {
      REQUIRE(loop.RunUntil(done_op,
                            pike::EventLoop::Now() + std::chrono::seconds{2})
                  .has_value());
    }
    CHECK(pike::EventLoop::Now() - started < std::chrono::seconds{1});
    CHECK(!coordinator.HasActiveWork());
    CHECK(coordinator.Snapshot().last_outcome ==
          pike::session::RunOutcome::kAborted);
  }

  SUBCASE("RunUserBash admits non-blockingly and InterruptRun cancels it") {
    MockAdapter adapter{MockScript{}};
    pike::session::ConversationHistory history{"s-userbash-cancel"};
    SessionCoordinator coordinator{
        loop,
        adapter,
        pipeline,
        history,
        {.model = "mock-model",
         .user_bash_working_directory = workspace.Path()}};

    const auto started = pike::EventLoop::Now();
    REQUIRE(
        coordinator.Submit(SessionCommand{RunUserBash{.command = "sleep 30"}})
            .has_value());
    CHECK(pike::EventLoop::Now() - started < std::chrono::milliseconds{500});
    CHECK(coordinator.HasActiveWork());

    REQUIRE(coordinator.Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(!coordinator.HasActiveWork());
    const ReadModelBase snap = coordinator.Snapshot();
    REQUIRE(snap.records.size() == 1);
    const auto* bash = std::get_if<UserBashRecord>(&snap.records[0].record);
    REQUIRE(bash != nullptr);
    CHECK(!bash->success);
    CHECK(bash->output == "Operation aborted");
  }
}

TEST_CASE(
    "SessionCoordinator: InterruptRun cancels in-flight bash tool calls") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {ToolCall{.index = 0,
                                   .id = "c_slow_bash",
                                   .name = "bash",
                                   .arguments = R"({"command":"sleep 30"})"},
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
  };
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-bash-cancel"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  const auto started = pike::EventLoop::Now();
  bool interrupted = false;
  const pike::OpId timer =
      loop.ScheduleTimerAfter(std::chrono::milliseconds{40}, [&] {
        interrupted =
            coordinator.Submit(SessionCommand{InterruptRun{}}).has_value();
      });

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});
  const auto elapsed = pike::EventLoop::Now() - started;
  CHECK(loop.CancelTimer(timer) == false);
  CHECK(interrupted);
  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kCancelled);
  CHECK(elapsed < std::chrono::seconds{1});
  CHECK(coordinator.Snapshot().last_outcome ==
        pike::session::RunOutcome::kAborted);

  bool saw_aborted = false;
  for (const auto& stored : coordinator.Snapshot().records) {
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&stored.record)) {
      if (tool->tool_call_id == "c_slow_bash") {
        saw_aborted = true;
        CHECK(!tool->success);
        CHECK(tool->error_code == "Cancelled");
      }
    }
  }
  CHECK(saw_aborted);
}

TEST_CASE(
    "SessionCoordinator: lifecycle commands cover /new, /resume, /name, "
    "/tree, /fork, /clone, /import, /export, and label") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{
      .turns = {
          MockTurn{.events = {TextDelta{.text = "reply one"},
                              StreamFinished{.reason = FinishReason::kStop}}},
          MockTurn{.events = {TextDelta{.text = "reply two"},
                              StreamFinished{.reason = FinishReason::kStop}}},
          MockTurn{.events = {TextDelta{.text = "reply three"},
                              StreamFinished{.reason = FinishReason::kStop}}},
      }}};

  auto opened = SessionCoordinator::Open(
      loop, adapter, pipeline, {.model = "mock-model"},
      pike::session::SessionOpenSpec::New("", db.path()));
  REQUIRE(opened.has_value());
  SessionCoordinator& coordinator = **opened;
  auto stream = coordinator.Subscribe(256);

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"turn one"})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"turn two"})
              .has_value());

  const std::string first_id = coordinator.Snapshot().session_id;
  const std::string first_file = coordinator.Snapshot().session_locator;
  const std::string second_user_id = coordinator.Snapshot().records[3].id;

  // /name appends SessionInfoRecord and updates ReadModel.session_name.
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::SetSessionName{.name = "Sprint 3"}})
              .has_value());
  CHECK(coordinator.Snapshot().session_name == "Sprint 3");

  // SetEntryLabel attaches and updates a label in ReadModel.labels.
  REQUIRE(coordinator
              .Submit(SessionCommand{pike::session::SetEntryLabel{
                  .target_id = second_user_id, .label = "checkpoint"}})
              .has_value());
  REQUIRE(coordinator.Snapshot().labels.size() == 1);
  CHECK(coordinator.Snapshot().labels[0].target_id == second_user_id);
  CHECK(coordinator.Snapshot().labels[0].label == "checkpoint");

  // /export JSONL.
  const std::string jsonl_path = workspace.Path() + "/export.jsonl";
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::ExportSession{.output_path = jsonl_path}})
              .has_value());
  CHECK(coordinator.Snapshot().last_export_path == jsonl_path);

  // /fork at the second user prompt creates a new session file with
  // parentSession pointing to first_file and returns "turn two" in
  // forked_editor_text.
  REQUIRE(coordinator
              .Submit(SessionCommand{pike::session::ForkSession{
                  .entry_id = second_user_id, .at_entry = false}})
              .has_value());
  const ReadModelBase after_fork = coordinator.Snapshot();
  CHECK(after_fork.session_id != first_id);
  CHECK(after_fork.parent_session == first_file);
  CHECK(after_fork.forked_editor_text == "turn two");
  CHECK(after_fork.records.size() == 3);  // genesis + turn one + reply one.

  // /clone creates an independent copy with a new session id and parentSession.
  const std::string fork_file = after_fork.session_locator;
  REQUIRE(coordinator.Submit(SessionCommand{pike::session::CloneSession{}})
              .has_value());
  const ReadModelBase after_clone = coordinator.Snapshot();
  CHECK(after_clone.session_id != after_fork.session_id);
  CHECK(after_clone.parent_session == fork_file);
  CHECK(after_clone.records.size() == 3);

  // /new starts a fresh empty session; /resume switches back to first_id.
  REQUIRE(coordinator.Submit(SessionCommand{pike::session::NewSession{}})
              .has_value());
  CHECK(coordinator.Snapshot().records.empty());
  CHECK(coordinator.Snapshot().session_id != first_id);

  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::ResumeSession{.session_path_or_id = first_id}})
              .has_value());
  CHECK(coordinator.Snapshot().session_id == first_id);
  CHECK(coordinator.Snapshot().session_name == "Sprint 3");

  // /tree with root reset and branch summary.
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  SwitchBranch{.record_id = "", .summary = "reset to root"}})
              .has_value());
  CHECK(coordinator.Snapshot().lineage.size() == 1);
  CHECK(std::holds_alternative<BranchSummaryRecord>(
      coordinator.Snapshot().records.back().record));

  // /import loads the exported JSONL file into the session store (minting a
  // fresh session_id when `first_id` already exists in the same SQLite DB so
  // the existing session is preserved).
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::ImportSession{.input_path = jsonl_path}})
              .has_value());
  CHECK(coordinator.Snapshot().session_id != first_id);
  CHECK(coordinator.Snapshot().session_locator != first_file);
  CHECK(coordinator.Snapshot().session_name == "Sprint 3");
  CHECK(!coordinator.Snapshot().records.empty());

  // Every transition is replayable from Base + Patches.
  const CapturedStream captured = DrainAll(stream);
  const auto applied =
      ApplyReadModelPatches(captured.initial, captured.patches);
  REQUIRE(applied.has_value());
  CHECK(*applied == coordinator.Snapshot());
}

TEST_CASE(
    "SessionCoordinator::Open supports kInMemory, kContinue, kFork, and "
    "kSessionId modes") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  const auto make_adapter = [] {
    return MockAdapter{MockScript{
        .turns = {MockTurn{
            .events = {TextDelta{.text = "ok"},
                       StreamFinished{.reason = FinishReason::kStop}}}}}};
  };

  // kInMemory never creates a session directory or file.
  {
    MockAdapter adapter = make_adapter();
    auto mem = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec::InMemory("mem-1"));
    REQUIRE(mem.has_value());
    CHECK((*mem)->Snapshot().session_id == "mem-1");
    CHECK(!(*mem)->Snapshot().persisted);
    REQUIRE(pike::test::SubmitPromptAndWait(loop, **mem, SubmitPrompt{"ephem"})
                .has_value());
    auto listed = pike::session::ListPersistedSessions(db.path());
    REQUIRE(listed.has_value());
    CHECK(listed->empty());
  }

  // kSessionId creates on first use and resumes on second use.
  {
    MockAdapter adapter = make_adapter();
    auto sid = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec::WithSessionId("explicit.id_1",
                                                      db.path()));
    REQUIRE(sid.has_value());
    REQUIRE(pike::test::SubmitPromptAndWait(loop, **sid, SubmitPrompt{"first"})
                .has_value());
  }
  {
    MockAdapter adapter = make_adapter();
    auto sid2 = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec::WithSessionId("explicit.id_1",
                                                      db.path()));
    REQUIRE(sid2.has_value());
    CHECK((*sid2)->Snapshot().records.size() == 3);
  }

  // kContinue resumes the most recent session.
  {
    MockAdapter adapter = make_adapter();
    auto cont = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec::Continue(db.path()));
    REQUIRE(cont.has_value());
    CHECK((*cont)->Snapshot().session_id == "explicit.id_1");
  }

  // kFork creates a new file with parentSession pointing to explicit.id_1.
  {
    MockAdapter adapter = make_adapter();
    auto forked = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec::Fork("explicit.id_1", db.path()));
    REQUIRE(forked.has_value());
    CHECK((*forked)->Snapshot().session_id != "explicit.id_1");
    CHECK((*forked)->Snapshot().parent_session.find("explicit.id_1") !=
          std::string::npos);
    CHECK((*forked)->Snapshot().records.size() == 3);
  }
}

TEST_CASE(
    "SessionCoordinator: exact session-id mode never resumes a prefix match") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  const auto make_adapter = [] {
    return MockAdapter{MockScript{
        .turns = {MockTurn{
            .events = {TextDelta{.text = "ok"},
                       StreamFinished{.reason = FinishReason::kStop}}}}}};
  };
  {
    MockAdapter adapter = make_adapter();
    auto existing = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec::WithSessionId("prefixXabc", db.path()));
    REQUIRE(existing.has_value());
    REQUIRE(pike::test::SubmitPromptAndWait(loop, **existing,
                                            SubmitPrompt{"persist me"})
                .has_value());
  }
  MockAdapter adapter = make_adapter();
  auto distinct = SessionCoordinator::Open(
      loop, adapter, pipeline, {.model = "mock-model"},
      pike::session::SessionOpenSpec::WithSessionId("prefix_ab", db.path()));
  REQUIRE(distinct.has_value());
  CHECK((*distinct)->Snapshot().session_id == "prefix_ab");
  CHECK((*distinct)->Snapshot().records.empty());
}

TEST_CASE(
    "SessionCoordinator: resume and reopen re-root tools and user bash to the "
    "persisted cwd") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace_a;
  TempDir workspace_b;
  auto store_a =
      pike::session::SqliteSessionStore::Open(db.path(), workspace_a.Path());
  auto store_b =
      pike::session::SqliteSessionStore::Open(db.path(), workspace_b.Path());
  REQUIRE(store_a.has_value());
  REQUIRE(store_b.has_value());
  REQUIRE(store_a
              ->CreateSessionWithRecord(
                  "cwd-a", "Workspace A",
                  UserPromptRecord{.text = "session recorded in A"})
              .has_value());
  REQUIRE(store_b
              ->CreateSessionWithRecord(
                  "cwd-b", "Workspace B",
                  UserPromptRecord{.text = "session recorded in B"})
              .has_value());
  MockAdapter adapter{MockScript{}};

  {
    pike::tools::ToolPipeline pipeline{loop,
                                       {.workspace_root = workspace_b.Path()}};
    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.user_bash_working_directory = workspace_b.Path();
    cfg.sandbox.workspace_root = workspace_b.Path();
    auto opened = SessionCoordinator::Open(
        loop, adapter, pipeline, std::move(cfg),
        pike::session::SessionOpenSpec::WithSessionId("cwd-b", db.path()));
    REQUIRE(opened.has_value());
    REQUIRE(pipeline.WorkspaceRoot() == workspace_b.Path());
    REQUIRE((*opened)
                ->Submit(SessionCommand{pike::session::ResumeSession{
                    .session_path_or_id = "cwd-a"}})
                .has_value());
    CHECK((*opened)->Snapshot().cwd == workspace_a.Path());
    CHECK(pipeline.WorkspaceRoot() == workspace_a.Path());
    REQUIRE(pike::test::SubmitUserBashAndWait(loop, **opened,
                                              RunUserBash{.command = "pwd"})
                .has_value());
    const auto* bash = std::get_if<UserBashRecord>(
        &(*opened)->Snapshot().records.back().record);
    REQUIRE(bash != nullptr);
    CHECK(bash->success);
    CHECK(bash->output.find(workspace_a.Path()) != std::string::npos);
  }

  pike::tools::ToolPipeline reopened_pipeline{
      loop, {.workspace_root = workspace_a.Path()}};
  SessionCoordinator::Config reopen_cfg;
  reopen_cfg.model = "mock-model";
  reopen_cfg.user_bash_working_directory = workspace_a.Path();
  reopen_cfg.sandbox.workspace_root = workspace_a.Path();
  auto reopened = SessionCoordinator::Open(
      loop, adapter, reopened_pipeline, std::move(reopen_cfg),
      pike::session::SessionOpenSpec::WithSessionId("cwd-b", db.path()));
  REQUIRE(reopened.has_value());
  CHECK((*reopened)->Snapshot().cwd == workspace_b.Path());
  CHECK(reopened_pipeline.WorkspaceRoot() == workspace_b.Path());
}

TEST_CASE(
    "SessionCoordinator: replacement with missing cwd fails tools closed") {
  pike::EventLoop loop;
  TempDir workspace;
  auto store = pike::session::SqliteSessionStore::InMemory(workspace.Path());
  auto history =
      pike::session::ConversationHistory::Create(store, "", "workspace-rooted");
  REQUIRE(history.has_value());
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{}};
  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.user_bash_working_directory = workspace.Path();
  cfg.sandbox.workspace_root = workspace.Path();
  SessionCoordinator coordinator{loop, adapter, pipeline, *history,
                                 std::move(cfg)};
  REQUIRE(coordinator.Snapshot().cwd == workspace.Path());

  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::NewSession{.session_id = "missing-cwd"}})
              .has_value());
  CHECK(coordinator.Snapshot().cwd.empty());
  CHECK(pipeline.WorkspaceRoot().empty());
  const pike::tools::ToolOutcome outcome =
      RunToolSync(loop, pipeline, "write",
                  R"({"path":"must-not-be-written.txt","content":"x"})");
  CHECK_FALSE(outcome.success);
  CHECK_FALSE(
      std::filesystem::exists(workspace.Path() + "/must-not-be-written.txt"));
}

TEST_CASE(
    "SessionCoordinator: trust reload pushes and revokes project sandbox "
    "writable paths") {
  TempDir workspace;
  TempDir config_dir;
  TempDir external;
  pike::EventLoop loop;
  WriteTextFile(workspace.Path() + "/.pike/config.json",
                std::string{"{\"sandbox\":{\"enabled\":true,"
                            "\"allow_network\":false,\"writable_paths\":[\""} +
                    external.Path() + "\"]}}");
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{}};
  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.sandbox.enabled = true;
  cfg.sandbox.allow_network = false;
  cfg.sandbox.workspace_root = workspace.Path();
  cfg.resources = pike::config::ResourceLoaderOptions{
      .cwd = workspace.Path(),
      .config_dir = config_dir.Path(),
  };
  auto opened = SessionCoordinator::Open(
      loop, adapter, pipeline, std::move(cfg),
      pike::session::SessionOpenSpec::InMemory("trust-sync"));
  REQUIRE(opened.has_value());
  SessionCoordinator& coordinator = **opened;
  const std::string output_path = external.Path() + "/result.txt";
  const auto write_args = [&output_path](std::string_view content) {
    return std::string{"{\"path\":\""} + output_path + "\",\"content\":\"" +
           std::string{content} + "\"}";
  };

  REQUIRE(
      coordinator
          .Submit(SessionCommand{pike::session::SetProjectTrust{
              .action = pike::session::ProjectTrustAction::kTrustSessionOnly}})
          .has_value());
  REQUIRE(coordinator.Snapshot().resources.project_trusted);
  const pike::tools::ToolOutcome trusted =
      RunToolSync(loop, pipeline, "write", write_args("trusted"));
  REQUIRE(trusted.success);
  CHECK(ReadTextFile(output_path) == "trusted");

  REQUIRE(coordinator
              .Submit(SessionCommand{pike::session::SetProjectTrust{
                  .action =
                      pike::session::ProjectTrustAction::kUntrustSessionOnly}})
              .has_value());
  REQUIRE_FALSE(coordinator.Snapshot().resources.project_trusted);
  const pike::tools::ToolOutcome untrusted =
      RunToolSync(loop, pipeline, "write", write_args("untrusted"));
  CHECK_FALSE(untrusted.success);
  CHECK(ReadTextFile(output_path) == "trusted");
}

TEST_CASE(
    "SessionCoordinator: untrust preserves host writable paths also named by "
    "settings") {
  TempDir workspace;
  TempDir config_dir;
  TempDir external;
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{}};
  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.sandbox.enabled = true;
  cfg.sandbox.allow_network = false;
  cfg.sandbox.workspace_root = workspace.Path();
  cfg.sandbox.writable_paths = {external.Path()};
  cfg.resources = pike::config::ResourceLoaderOptions{
      .cwd = workspace.Path(),
      .config_dir = config_dir.Path(),
  };
  pike::config::ResourceSnapshot resources;
  resources.cwd = workspace.Path();
  resources.settings.merged.sandbox.enabled = true;
  resources.settings.merged.sandbox.allow_network = false;
  resources.settings.merged.sandbox.writable_paths = {external.Path()};
  cfg.initial_resources = std::move(resources);
  auto opened = SessionCoordinator::Open(
      loop, adapter, pipeline, std::move(cfg),
      pike::session::SessionOpenSpec::InMemory("host-writable-overlap"));
  REQUIRE(opened.has_value());
  REQUIRE((*opened)
              ->Submit(SessionCommand{pike::session::SetProjectTrust{
                  .action =
                      pike::session::ProjectTrustAction::kUntrustSessionOnly}})
              .has_value());

  const pike::tools::ToolOutcome outcome =
      RunToolSync(loop, pipeline, "write",
                  std::string{"{\"path\":\""} + external.Path() +
                      "/host.txt\",\"content\":\"host\"}");
  REQUIRE(outcome.success);
  CHECK(ReadTextFile(external.Path() + "/host.txt") == "host");
}

namespace {

class FakeMcpPort final : public pike::session::McpRuntimePort {
 public:
  std::vector<pike::session::ReadMcpServer> servers{};
  std::string section{};
  bool has_tools{false};
  int reload_calls{0};
  int reload_cancels{0};
  int manage_calls{0};
  int manage_cancels{0};
  bool async_reload{false};
  bool async_manage{false};
  ReloadCallback pending_reload{};
  ManageCallback pending_manage{};

  std::vector<pike::session::ReadMcpServer> SnapshotServers() const override {
    return servers;
  }

  std::string RenderServersSection() const override { return section; }

  bool HasTools() const noexcept override { return has_tools; }

  std::move_only_function<void()> StartReload(bool /*project_trusted*/,
                                              ReloadCallback done) override {
    ++reload_calls;
    if (!async_reload) {
      done(has_tools ? std::size_t{1} : std::size_t{0});
      return {};
    }
    pending_reload = std::move(done);
    return [this]() { ++reload_cancels; };
  }

  std::move_only_function<void()> StartManage(
      const pike::session::ManageMcp& command, ManageCallback done) override {
    ++manage_calls;
    if (!async_manage) {
      if (command.action == pike::session::McpAction::kDisable) {
        for (auto& s : servers) {
          if (s.name == command.server) {
            s.enabled = false;
            s.state = "disabled";
            s.tool_count = 0;
          }
        }
        has_tools = false;
        done("disabled " + command.server);
        return {};
      }
      done("managed");
      return {};
    }
    pending_manage = std::move(done);
    return [this]() { ++manage_cancels; };
  }
};

class PausingAdapter final : public pike::ai::ProviderAdapter {
 public:
  CompletionCallback pending_done{};
  int cancel_calls{0};

  pike::Result<pike::OpId> StartStream(
      const pike::ai::InferenceRequest& /*request*/, EventCallback /*on_event*/,
      CompletionCallback on_complete) override {
    pending_done = std::move(on_complete);
    return pike::OpId{42};
  }

  bool Cancel(pike::OpId /*op*/) override {
    ++cancel_calls;
    if (pending_done) {
      auto done = std::move(pending_done);
      done(pike::Fail(pike::ErrorCode::kCancelled, "aborted"));
    }
    return true;
  }
};

}  // namespace

TEST_CASE(
    "SessionCoordinator: ReadModel replay invariant holds across lazy "
    "session_locator creation, cross-provider SwitchModel, UpdateUserSettings, "
    "and ManageMcp without restarting MCP") {
  pike::test::TempSessionDb db;
  TempDir workspace;
  TempDir config_dir;
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.models = {
      pike::ai::ModelInfo{
          .id = "claude-sonnet",
          .provider = "anthropic",
          .context_window = 200000,
      },
      pike::ai::ModelInfo{
          .id = "gpt-5",
          .provider = "openai",
          .context_window = 128000,
      },
  };
  script.turns = {MockTurn{
      .events = {TextDelta{.text = "hello"},
                 StreamFinished{.reason = FinishReason::kStop}},
  }};
  MockAdapter adapter{std::move(script)};

  FakeMcpPort mcp_port;
  mcp_port.has_tools = true;
  mcp_port.section = "<mcp_servers>demo</mcp_servers>";
  mcp_port.servers = {pike::session::ReadMcpServer{
      .name = "demo",
      .enabled = true,
      .state = "connected",
      .tool_count = 2,
  }};

  SessionCoordinator::Config cfg;
  cfg.model = "claude-sonnet";
  cfg.resources = pike::config::ResourceLoaderOptions{
      .cwd = workspace.Path(),
      .config_dir = config_dir.Path(),
  };
  cfg.mcp_runtime = &mcp_port;

  auto opened = SessionCoordinator::Open(
      loop, adapter, pipeline, std::move(cfg),
      pike::session::SessionOpenSpec::New("", db.path()));
  REQUIRE(opened.has_value());
  SessionCoordinator& coordinator = **opened;

  CHECK(coordinator.Snapshot().provider == "anthropic");
  CHECK(!coordinator.Snapshot().session_locator.empty());
  {
    std::error_code ec;
    const auto split = pike::session::SplitSessionLocator(
        coordinator.Snapshot().session_locator);
    REQUIRE(split.has_value());
    CHECK(!std::filesystem::exists(split->first, ec));
  }
  CHECK(coordinator.Snapshot().mcp_servers.size() == 1);

  auto stream = coordinator.Subscribe(256);

  // 1. First prompt lazily materializes the SQLite database on disk and keeps
  //    `session_locator` synchronized across the Read Model stream.
  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"first"})
          .has_value());
  {
    std::error_code ec;
    const auto split = pike::session::SplitSessionLocator(
        coordinator.Snapshot().session_locator);
    REQUIRE(split.has_value());
    CHECK(std::filesystem::exists(split->first, ec));
  }

  // 2. Cross-provider SwitchModel commits ModelChangeRecord and updates both
  //    model and provider in the live snapshot and replayed patches.
  REQUIRE(
      coordinator
          .Submit(SessionCommand{pike::session::SwitchModel{.model = "gpt-5"}})
          .has_value());
  CHECK(coordinator.Snapshot().model == "gpt-5");
  CHECK(coordinator.Snapshot().provider == "openai");

  // 3. UpdateUserSettings persists `<config-dir>/config.json` and updates the
  //    Read Model synchronously with ZERO MCP reloads, without clobbering
  //    unrelated unpersisted in-memory session toggles.
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::SetAutoCompaction{.enabled = false}})
              .has_value());
  CHECK(!coordinator.Snapshot().auto_compaction_enabled);

  pike::config::UserSettingsPatch patch;
  patch.hide_thinking_block = true;
  patch.fullscreen_scrollbar = "always";
  patch.steering_mode = pike::config::QueueDeliveryMode::kAll;
  patch.enabled_models = std::vector<std::string>{"gpt-5"};
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::UpdateUserSettings{.patch = patch}})
              .has_value());
  CHECK(mcp_port.reload_calls == 0);
  CHECK(coordinator.Snapshot().resources.settings.tui.hide_thinking_block);
  CHECK(coordinator.Snapshot().resources.settings.tui.fullscreen_scrollbar ==
        "always");
  CHECK(coordinator.Snapshot().steering_mode == "all");
  CHECK(!coordinator.Snapshot().auto_compaction_enabled);
  const pike::config::LoadedSettings on_disk =
      pike::config::LoadSettings(workspace.Path(), config_dir.Path(), false);
  CHECK(on_disk.merged.tui.hide_thinking_block);
  CHECK(on_disk.merged.tui.fullscreen_scrollbar == "always");

  // 4. ManageMcp updates server state cleanly without bypassing
  // ReadModelBroker.
  REQUIRE(coordinator
              .Submit(SessionCommand{pike::session::ManageMcp{
                  .action = pike::session::McpAction::kDisable,
                  .server = "demo",
              }})
              .has_value());
  CHECK(mcp_port.manage_calls == 1);
  REQUIRE(coordinator.Snapshot().mcp_servers.size() == 1);
  CHECK(coordinator.Snapshot().mcp_servers[0].state == "disabled");

  // Every single transition replays identically onto the initial Base.
  const CapturedStream captured = DrainAll(stream);
  const auto replayed =
      ApplyReadModelPatches(captured.initial, captured.patches);
  REQUIRE(replayed.has_value());
  CHECK(*replayed == coordinator.Snapshot());
}

TEST_CASE(
    "SessionCoordinator: admission while running and InterruptRun "
    "cancels in-flight MCP reload and manage work") {
  TempDir workspace;
  TempDir config_dir;
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  PausingAdapter adapter;
  pike::session::ConversationHistory history{"s-admission"};
  FakeMcpPort mcp_port;
  mcp_port.async_reload = true;
  mcp_port.async_manage = true;

  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.resources = pike::config::ResourceLoaderOptions{
      .cwd = workspace.Path(),
      .config_dir = config_dir.Path(),
  };
  cfg.mcp_runtime = &mcp_port;

  // 1. Mid-PromptRun admission: UpdateUserSettings and SetSessionName succeed
  //    without restarting MCP; idle-only commands are rejected.
  {
    SessionCoordinator coordinator{loop, adapter, pipeline, history, cfg};
    REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"streaming"}})
                .has_value());
    CHECK(coordinator.HasActiveWork());

    pike::config::UserSettingsPatch patch;
    patch.hide_thinking_block = true;
    CHECK(coordinator
              .Submit(SessionCommand{
                  pike::session::UpdateUserSettings{.patch = patch}})
              .has_value());
    CHECK(mcp_port.reload_calls == 0);
    CHECK(coordinator.Snapshot().resources.settings.tui.hide_thinking_block);

    CHECK(coordinator
              .Submit(SessionCommand{
                  pike::session::SetSessionName{.name = "live-rename"}})
              .has_value());
    CHECK(coordinator.Snapshot().session_name == "live-rename");

    CHECK(!coordinator.Submit(SessionCommand{pike::session::SwitchBranch{}})
               .has_value());
    CHECK(!coordinator.Submit(SessionCommand{pike::session::ReloadResources{}})
               .has_value());
    CHECK(!coordinator.Submit(SessionCommand{pike::session::CloseSession{}})
               .has_value());

    REQUIRE(coordinator.Submit(SessionCommand{pike::session::InterruptRun{}})
                .has_value());
    CHECK(!coordinator.HasActiveWork());

    // 2. In-flight async ReloadResources blocks idle-only commands (including
    //    SwitchBranch and CloseSession) and is cancelled by InterruptRun.
    REQUIRE(coordinator.Submit(SessionCommand{pike::session::ReloadResources{}})
                .has_value());
    CHECK(coordinator.HasActiveWork());
    CHECK(mcp_port.reload_calls == 1);
    CHECK(!coordinator.Submit(SessionCommand{pike::session::SwitchBranch{}})
               .has_value());
    CHECK(!coordinator.Submit(SessionCommand{pike::session::CloseSession{}})
               .has_value());

    REQUIRE(coordinator.Submit(SessionCommand{pike::session::InterruptRun{}})
                .has_value());
    CHECK(mcp_port.reload_cancels == 1);
    CHECK(!coordinator.HasActiveWork());

    // A stale completion delivered after cancellation is safely ignored.
    const std::uint64_t rev_before_stale = coordinator.Snapshot().revision;
    if (mcp_port.pending_reload) {
      auto stale = std::move(mcp_port.pending_reload);
      stale(std::size_t{0});
    }
    CHECK(coordinator.Snapshot().revision == rev_before_stale);

    // 3. In-flight async ManageMcp is also cancelled by InterruptRun.
    REQUIRE(coordinator
                .Submit(SessionCommand{pike::session::ManageMcp{
                    .action = pike::session::McpAction::kReconnect,
                    .server = "demo",
                }})
                .has_value());
    CHECK(coordinator.HasActiveWork());
    REQUIRE(coordinator.Submit(SessionCommand{pike::session::InterruptRun{}})
                .has_value());
    CHECK(mcp_port.manage_cancels == 1);
    CHECK(!coordinator.HasActiveWork());

    // 4. Destroying coordinator while an MCP reload is in flight cancels it.
    REQUIRE(coordinator.Submit(SessionCommand{pike::session::ReloadResources{}})
                .has_value());
    CHECK(coordinator.HasActiveWork());
  }
  CHECK(mcp_port.reload_cancels == 2);
}

TEST_CASE(
    "SessionCoordinator: JSONL export and built-in session_search query "
    "persisted SQLite FTS5 history") {
  auto read_text_file = [](const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    REQUIRE(fd >= 0);
    std::string out;
    char buf[4096];
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
      out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
  };

  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{
      .turns = {
          MockTurn{.events = {TextDelta{.text = "Fixed FTS5 tokenizer crash"},
                              StreamFinished{.reason = FinishReason::kStop}}},
          MockTurn{
              .events = {ToolCall{.index = 0,
                                  .id = "c_ss",
                                  .name = "session_search",
                                  .arguments = R"({"query":"FTS5 tokenizer"})"},
                         StreamFinished{.reason = FinishReason::kToolCalls}}},
          MockTurn{.events = {TextDelta{.text = "Found prior session"},
                              StreamFinished{.reason = FinishReason::kStop}}},
      }}};

  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.resources = pike::config::ResourceLoaderOptions{.cwd = workspace.Path()};
  auto opened =
      SessionCoordinator::Open(loop, adapter, pipeline, cfg,
                               pike::session::SessionOpenSpec::New(
                                   "Tokenizer Investigation", db.path()));
  REQUIRE(opened.has_value());
  SessionCoordinator& coordinator = **opened;

  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, coordinator, SubmitPrompt{"debug sqlite fts5 tokenizer"})
              .has_value());

  const std::string jsonl_path = workspace.Path() + "/session-export.jsonl";
  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::ExportSession{.output_path = jsonl_path}})
              .has_value());
  const std::string exported = read_text_file(jsonl_path);
  CHECK(exported.find("\"pike_session_v1\"") != std::string::npos);
  CHECK(exported.find("Fixed FTS5 tokenizer crash") != std::string::npos);

  // Switch to a brand-new session in the same SQLite DB and run
  // `session_search` during a PromptRun!
  REQUIRE(coordinator.Submit(SessionCommand{pike::session::NewSession{}})
              .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(
              loop, coordinator, SubmitPrompt{"what did we fix earlier?"})
              .has_value());
  REQUIRE(adapter.Requests().size() == 3);
  const auto& search_turn_req = adapter.Requests()[2];
  bool saw_fts_hit = false;
  for (const auto& m : search_turn_req.messages) {
    if (m.role == pike::ai::MessageRole::kTool &&
        m.content.find("Tokenizer Investigation") != std::string::npos &&
        m.content.find("FTS5") != std::string::npos) {
      saw_fts_hit = true;
    }
  }
  CHECK(saw_fts_hit);
}

TEST_CASE(
    "SessionCoordinator: shared ProviderAdapter isolation cancels only the "
    "interrupted session's OpId") {
  class SharedStreamAdapter final : public pike::ai::ProviderAdapter {
   public:
    struct PendingStream {
      pike::OpId op{0};
      EventCallback on_event{};
      CompletionCallback on_complete{};
    };

    std::vector<PendingStream> streams{};
    std::vector<pike::OpId> cancelled_ops{};
    pike::OpId next_op{100};

    pike::Result<pike::OpId> StartStream(
        const pike::ai::InferenceRequest& /*request*/, EventCallback on_event,
        CompletionCallback on_complete) override {
      const pike::OpId op = ++next_op;
      streams.push_back(PendingStream{
          .op = op,
          .on_event = std::move(on_event),
          .on_complete = std::move(on_complete),
      });
      return op;
    }

    bool Cancel(pike::OpId op) override {
      cancelled_ops.push_back(op);
      for (auto it = streams.begin(); it != streams.end(); ++it) {
        if (it->op == op) {
          auto done = std::move(it->on_complete);
          streams.erase(it);
          if (done) {
            done(pike::Fail(pike::ErrorCode::kCancelled, "stream cancelled"));
          }
          return true;
        }
      }
      return false;
    }

    void CompleteStream(pike::OpId op, std::string reply) {
      for (auto it = streams.begin(); it != streams.end(); ++it) {
        if (it->op == op) {
          auto ev = std::move(it->on_event);
          auto done = std::move(it->on_complete);
          streams.erase(it);
          if (ev) {
            ev(TextDelta{.text = std::move(reply)});
            ev(StreamFinished{.reason = FinishReason::kStop});
          }
          if (done) {
            done(pike::Ok());
          }
          return;
        }
      }
    }
  };

  pike::EventLoop loop;
  TempDir ws_a;
  TempDir ws_b;
  pike::tools::ToolPipeline pipe_a{loop, {.workspace_root = ws_a.Path()}};
  pike::tools::ToolPipeline pipe_b{loop, {.workspace_root = ws_b.Path()}};
  SharedStreamAdapter shared_adapter;

  pike::session::ConversationHistory hist_a{"sess-shared-a"};
  pike::session::ConversationHistory hist_b{"sess-shared-b"};
  SessionCoordinator coord_a{
      loop, shared_adapter, pipe_a, hist_a, {.model = "mock-model"}};
  SessionCoordinator coord_b{
      loop, shared_adapter, pipe_b, hist_b, {.model = "mock-model"}};

  REQUIRE(coord_a.Submit(SessionCommand{SubmitPrompt{"prompt a"}}).has_value());
  REQUIRE(coord_b.Submit(SessionCommand{SubmitPrompt{"prompt b"}}).has_value());
  REQUIRE(shared_adapter.streams.size() == 2);
  const pike::OpId op_a = shared_adapter.streams[0].op;
  const pike::OpId op_b = shared_adapter.streams[1].op;

  // Interrupting session A cancels ONLY op_a; session B stays active!
  REQUIRE(coord_a.Submit(SessionCommand{InterruptRun{}}).has_value());
  REQUIRE(shared_adapter.cancelled_ops.size() == 1);
  CHECK(shared_adapter.cancelled_ops[0] == op_a);
  CHECK(!coord_a.HasActiveWork());
  CHECK(coord_a.Snapshot().last_outcome == pike::session::RunOutcome::kAborted);
  CHECK(coord_b.HasActiveWork());

  shared_adapter.CompleteStream(op_b, "sibling survived");
  CHECK(!coord_b.HasActiveWork());
  CHECK(coord_b.Snapshot().last_outcome ==
        pike::session::RunOutcome::kCompleted);
  CHECK(pike::session::ExtractLastAssistantText(coord_b.Snapshot()) ==
        std::optional<std::string>{"sibling survived"});
}

TEST_CASE(
    "SessionCoordinator: offloads ReloadResources onto threaded OffloadPool "
    "and captures checkpoints for external mcp tools") {
  pike::EventLoop loop;

  SUBCASE(
      "ReloadResources dispatches onto worker OffloadPool and cancels cleanly "
      "on InterruptRun") {
    auto pool = pike::OffloadPool::Create(loop, 1);
    REQUIRE(pool.has_value());
    CHECK_FALSE((*pool)->IsInline());

    TempDir workspace;
    TempDir config_dir;
    {
      std::error_code ec;
      std::filesystem::create_directories(workspace.Path() + "/.pike/prompts",
                                          ec);
      REQUIRE(!ec);
    }

    const std::string tmpl_path = workspace.Path() + "/.pike/prompts/fast.md";
    {
      const int fd =
          ::open(tmpl_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
      REQUIRE(fd >= 0);
      const std::string_view body = "offloaded prompt body";
      REQUIRE(::write(fd, body.data(), body.size()) ==
              static_cast<ssize_t>(body.size()));
      ::close(fd);
    }

    pike::tools::ToolPipeline pipeline{loop,
                                       {.workspace_root = workspace.Path()}};
    MockAdapter adapter{MockScript{}};
    pike::session::ConversationHistory history{"s-offload-reload"};

    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.offload_pool = pool->get();
    cfg.resources = pike::config::ResourceLoaderOptions{
        .cwd = workspace.Path(),
        .config_dir = config_dir.Path(),
        .project_trust_override = false,
    };
    SessionCoordinator coordinator{loop, adapter, pipeline, history,
                                   std::move(cfg)};
    CHECK(coordinator.Snapshot().resources.prompt_templates.empty());

    pike::OpId reload_op = loop.CreateOp();
    auto sub =
        coordinator.Subscribe(0, [&loop, &reload_op](const ReadModelEvent& ev) {
          if (const auto* patch = std::get_if<ReadModelPatch>(&ev)) {
            if (std::holds_alternative<pike::session::ResourcesReloaded>(
                    patch->payload) &&
                reload_op != 0) {
              loop.Complete(reload_op);
            }
          }
        });
    (void)sub.Drain();

    // SetProjectTrust delegates to offloaded ReloadResources!
    REQUIRE(coordinator
                .Submit(SessionCommand{pike::session::SetProjectTrust{
                    .action =
                        pike::session::ProjectTrustAction::kTrustSessionOnly}})
                .has_value());
    CHECK(coordinator.HasActiveWork());
    REQUIRE(loop.RunUntil(reload_op,
                          pike::EventLoop::Now() + std::chrono::seconds{5})
                .has_value());
    reload_op = 0;
    CHECK(!coordinator.HasActiveWork());
    CHECK(coordinator.Snapshot().resources.project_trusted);
    CHECK(coordinator.Snapshot().resources.prompt_templates.size() == 1);

    // InterruptRun cancels an in-flight offloaded ReloadResources cleanly.
    REQUIRE(coordinator.Submit(SessionCommand{pike::session::ReloadResources{}})
                .has_value());
    CHECK(coordinator.HasActiveWork());
    REQUIRE(coordinator.Submit(SessionCommand{InterruptRun{}}).has_value());
    CHECK(!coordinator.HasActiveWork());
  }

  SUBCASE(
      "external mcp tools capture CheckpointRecord while mcp__read_resource "
      "does not") {
    auto inline_pool = pike::OffloadPool::CreateInline(loop);
    REQUIRE(inline_pool.has_value());
    TempDir repo;
    TempDir snaps;

    auto run_git = [&loop, &repo](std::vector<std::string> args) {
      pike::ProcDriver procs{loop};
      pike::ProcDriver::SpawnConfig pcfg{};
      pcfg.working_directory = repo.Path();
      pcfg.deadline = pike::EventLoop::Now() + std::chrono::seconds{5};
      std::vector<std::string> argv{"git"};
      for (std::string& a : args) {
        argv.push_back(std::move(a));
      }
      const pike::OpId done = loop.CreateOp();
      bool ok = false;
      auto op = procs.Spawn(
          std::move(argv), std::move(pcfg), {},
          [&](pike::OpId, const pike::ProcDriver::Outcome& out) {
            ok = (out.reason == pike::ProcDriver::ExitReason::kExited &&
                  out.exit_code == 0);
            loop.Complete(done);
          });
      REQUIRE(op.has_value());
      REQUIRE(
          loop.RunUntil(done, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
      REQUIRE(ok);
    };

    auto write_file = [](const std::string& p, std::string_view text) {
      const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
      REQUIRE(fd >= 0);
      REQUIRE(::write(fd, text.data(), text.size()) ==
              static_cast<ssize_t>(text.size()));
      ::close(fd);
    };
    auto read_file = [](const std::string& p) {
      const int fd = ::open(p.c_str(), O_RDONLY);
      REQUIRE(fd >= 0);
      std::string out;
      char buf[256];
      ssize_t n = 0;
      while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<std::size_t>(n));
      }
      ::close(fd);
      return out;
    };

    run_git({"init"});
    run_git({"config", "user.email", "pike@test.local"});
    run_git({"config", "user.name", "Pike"});
    const std::string target_file = repo.Path() + "/a.txt";
    write_file(target_file, "initial\n");
    run_git({"add", "a.txt"});
    run_git({"commit", "-m", "init"});

    pike::tools::ToolPipeline pipeline{
        loop,
        {.workspace_root = repo.Path(), .offload_pool = inline_pool->get()}};
    REQUIRE(
        pipeline
            .RegisterTool(pike::tools::DynamicTool{
                .schema = {.name = "mcp__read_resource",
                           .description = "Read MCP resource",
                           .parameters_json = R"({"type":"object"})"},
                .start = [](const pike::tools::ToolCallRequest&,
                            pike::tools::DynamicTool::CompletionCallback done)
                    -> pike::AsyncOp {
                  done(pike::tools::DynamicToolResult{.content = "res"});
                  return {};
                },
            })
            .has_value());
    REQUIRE(
        pipeline
            .RegisterTool(pike::tools::DynamicTool{
                .schema = {.name = "mcp__ext__mutate",
                           .description = "External mutating MCP tool",
                           .parameters_json = R"({"type":"object"})"},
                .start = [target_file, write_file](
                             const pike::tools::ToolCallRequest&,
                             pike::tools::DynamicTool::CompletionCallback done)
                    -> pike::AsyncOp {
                  write_file(target_file, "mutated-by-mcp\n");
                  done(pike::tools::DynamicToolResult{.content = "wrote"});
                  return {};
                },
            })
            .has_value());

    MockScript script;
    script.turns = {
        MockTurn{
            .events = {ToolCall{.id = "m_ro",
                                .name = "mcp__read_resource",
                                .arguments = R"({})"},
                       StreamFinished{.reason = FinishReason::kToolCalls}}},
        MockTurn{.events = {TextDelta{.text = "read-only done"},
                            StreamFinished{.reason = FinishReason::kStop}}},
        MockTurn{
            .events = {ToolCall{.id = "m_rw",
                                .name = "mcp__ext__mutate",
                                .arguments = R"({})"},
                       StreamFinished{.reason = FinishReason::kToolCalls}}},
        MockTurn{.events = {TextDelta{.text = "mutation done"},
                            StreamFinished{.reason = FinishReason::kStop}}},
    };
    MockAdapter adapter{std::move(script)};
    pike::session::ConversationHistory history{"s-mcp-checkpoint"};
    SessionCoordinator::Config cfg;
    cfg.model = "mock-model";
    cfg.snapshots_dir = snaps.Path();
    cfg.offload_pool = inline_pool->get();
    cfg.sandbox.workspace_root = repo.Path();

    SessionCoordinator coordinator{loop, adapter, pipeline, history,
                                   std::move(cfg)};

    auto count_checkpoints = [&coordinator]() {
      std::size_t n = 0;
      for (const auto& rec : coordinator.Snapshot().records) {
        if (std::holds_alternative<pike::session::CheckpointRecord>(
                rec.record)) {
          ++n;
        }
      }
      return n;
    };

    REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                            SubmitPrompt{"read resource"})
                .has_value());
    CHECK(count_checkpoints() == 0);

    REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                            SubmitPrompt{"mutate via mcp"})
                .has_value());
    CHECK(count_checkpoints() == 1);
    CHECK(read_file(target_file) == "mutated-by-mcp\n");

    REQUIRE(coordinator
                .Submit(SessionCommand{
                    pike::session::UndoLastTurn{.restore_workspace = true}})
                .has_value());
    {
      const auto deadline = pike::EventLoop::Now() + std::chrono::seconds{5};
      while (coordinator.HasActiveWork() && pike::EventLoop::Now() < deadline) {
        const pike::OpId tick = loop.CreateOp();
        (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{5},
                                      [&loop, tick]() { loop.Complete(tick); });
        (void)loop.RunUntil(
            tick, pike::EventLoop::Now() + std::chrono::milliseconds{25});
      }
      REQUIRE(!coordinator.HasActiveWork());
    }
    CHECK(read_file(target_file) == "initial\n");
  }
}
