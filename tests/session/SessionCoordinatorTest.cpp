#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/ai/ModelRuntime.hpp>
#include <pike/ai/OpenAiCompatAdapter.hpp>
#include <pike/ai/ProviderAdapter.hpp>
#include <pike/ai/StreamEvent.hpp>
#include <pike/session/ConversationHistory.hpp>
#include <pike/session/JournalWriter.hpp>
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/session/SessionDirectory.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "LoopbackHttpServer.hpp"
#include "TempSessionDb.hpp"

#include <algorithm>
#include <cstdlib>
#include <fcntl.h>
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
      patches.begin(), patches.end(),
      [](const ReadModelPatch& patch) {
        return std::holds_alternative<T>(patch.payload);
      }));
}

MockScript TwoTurnToolScript(std::string command) {
  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "Checking. "},
                          ToolCall{.index = 0,
                                   .id = "c_bash",
                                   .name = "bash",
                                   .arguments =
                                       "{\"command\":\"" + command + "\"}"},
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "Done."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  return script;
}

class ProbeAdapter final : public pike::ai::ProviderAdapter {
 public:
  explicit ProbeAdapter(std::function<void()> on_second_stream)
      : on_second_stream_(std::move(on_second_stream)) {}

  pike::Result<void> Stream(const pike::ai::InferenceRequest&,
                            EventCallback on_event) override {
    ++calls_;
    if (calls_ == 2) {
      on_second_stream_();
      on_event(TextDelta{.text = "done"});
      on_event(StreamFinished{.reason = FinishReason::kStop});
      return pike::Ok();
    }
    on_event(TextDelta{.text = "first"});
    on_event(ToolCall{.index = 0,
                      .id = "c_probe",
                      .name = "bash",
                      .arguments = R"({"command":"true"})"});
    on_event(StreamFinished{.reason = FinishReason::kToolCalls});
    return pike::Ok();
  }

 private:
  std::function<void()> on_second_stream_;
  int calls_{0};
};

}  // namespace

TEST_CASE("SessionCoordinator: every turn transition is published through one patch stream") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
  MockAdapter adapter{
      TwoTurnToolScript("printf 'one\\ntwo\\n'")};
  pike::session::ConversationHistory history{"s-transitions"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history,
      {.system_prompt = "system", .model = "mock-model"}};

  auto stream = coordinator.Subscribe(512);
  const auto submitted = coordinator.Submit(SessionCommand{SubmitPrompt{"go"}});
  REQUIRE(submitted.has_value());
  const ReadModelBase final_state = coordinator.Snapshot();

  const CapturedStream captured = DrainAll(stream);
  CHECK(captured.initial.revision == 0);
  CHECK(captured.patches.size() == final_state.revision);
  CHECK(CountPatches<PromptAdmitted>(captured.patches) == 1);
  CHECK(CountPatches<AssistantTextDelta>(captured.patches) >= 2);
  CHECK(CountPatches<RecordAppended>(captured.patches) == 3);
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
  REQUIRE(final_state.records.size() == 4);
  CHECK(final_state.active_cursor == final_state.records.back().id);
  CHECK(std::get<pike::session::AssistantTurnRecord>(
            final_state.records.back().record)
            .text == "Done.");
}

TEST_CASE("SessionCoordinator: a mid-turn late joiner receives the live tool tail and converges") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
  MockAdapter adapter{
      TwoTurnToolScript("printf 'first'; sleep 0.8; printf -- '-second'")};
  pike::session::ConversationHistory history{"s-late"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  auto early = coordinator.Subscribe(512);
  std::optional<pike::session::ReadModelSubscription> late;
  ReadModelBase mid_turn{};
  const pike::OpId attach_timer = loop.ScheduleTimerAfter(
      pike::EventLoop::Milliseconds{250}, [&] {
        late.emplace(coordinator.Subscribe(512));
        mid_turn = coordinator.Snapshot();
      });

  const auto submitted = coordinator.Submit(SessionCommand{SubmitPrompt{"go"}});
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
    early_at_attach = pike::session::ApplyReadModelPatch(early_at_attach, patch);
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

TEST_CASE("SessionCoordinator: a subscription queue overflow recovers with one fresh Base") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
  MockScript script;
  for (int i = 0; i < 20; ++i) {
    script.events.push_back(TextDelta{.text = std::string(1, static_cast<char>('a' + i))});
  }
  script.events.push_back(StreamFinished{.reason = FinishReason::kStop});
  MockAdapter adapter{std::move(script)};
  pike::session::ConversationHistory history{"s-overflow"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  auto overflowing = coordinator.Subscribe(2);
  auto healthy = coordinator.Subscribe(512);
  REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"go"}}).has_value());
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

TEST_CASE("SessionCoordinator: branch switch and close are versioned transitions") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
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

TEST_CASE("SessionCoordinator: UserBash and BranchSummary commands append records through the stream") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{}};
  pike::session::ConversationHistory history{"s-producers"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history,
      {.model = "mock-model",
       .user_bash_working_directory = workspace.Path()}};
  auto stream = coordinator.Subscribe(64);

  REQUIRE(coordinator.Submit(SessionCommand{
              RunUserBash{.command = "printf hi"}})
              .has_value());
  REQUIRE(coordinator.Submit(SessionCommand{
              AppendBranchSummary{.summary = "left the old branch"}})
              .has_value());

  const ReadModelBase snapshot = coordinator.Snapshot();
  REQUIRE(snapshot.records.size() == 2);
  const auto* bash = std::get_if<UserBashRecord>(
      &snapshot.records[0].record);
  REQUIRE(bash != nullptr);
  CHECK(bash->command == "printf hi");
  CHECK(bash->output == "hi");
  CHECK(bash->exit_code == 0);
  CHECK(bash->success);
  const auto* summary = std::get_if<BranchSummaryRecord>(
      &snapshot.records[1].record);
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

TEST_CASE("SessionCoordinator: records are committed to the journal before the run completes") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  auto journal = pike::session::JournalWriter::Open(db.path());
  REQUIRE(journal.has_value());
  auto created = pike::session::ConversationHistory::Create(
      *journal, "incremental");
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

  REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"go"}}).has_value());
  // At the second provider request: user prompt + assistant turn + tool
  // execution were already durable; the final assistant turn was not.
  CHECK(records_during_run == 3);

  auto final_snapshot = journal->LoadSession(history.session_id());
  REQUIRE(final_snapshot.has_value());
  CHECK(final_snapshot->records.size() == 4);
  CHECK(coordinator.Snapshot().records.size() == 4);
}

TEST_CASE("SessionCoordinator: an interrupt command cancels the active provider transfer") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::testing::LoopbackHttpServer server{
      loop, [](std::string_view) {
        return pike::testing::HttpResponseScript{.status = 200, .hang = true};
      }};
  REQUIRE(server.ok());

  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1"});
  REQUIRE(created.has_value());
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
  pike::session::ConversationHistory history{"s-interrupt"};
  SessionCoordinator coordinator{
      loop, *created, pipeline, history, {.model = "mock-model"}};

  bool interrupt_submitted = false;
  const pike::OpId timer = loop.ScheduleTimerAfter(
      pike::EventLoop::Milliseconds{50}, [&] {
        interrupt_submitted =
            coordinator.Submit(SessionCommand{InterruptRun{}}).has_value();
      });

  const auto result =
      coordinator.Submit(SessionCommand{SubmitPrompt{"stop me"}});
  CHECK(loop.CancelTimer(timer) == false);
  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kCancelled);
  CHECK(interrupt_submitted);
  const ReadModelBase snapshot = coordinator.Snapshot();
  CHECK(snapshot.status == SessionStatus::kIdle);
  CHECK(snapshot.last_error_code == "Cancelled");
  CHECK(!snapshot.interrupt_requested);
}

TEST_CASE("SessionCoordinator::Open owns the journal and history through the session lifecycle") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  // One-turn script reused for every prompt submitted in this test.
  const auto make_adapter = [] {
    return MockAdapter{MockScript{
        .turns = {MockTurn{.events =
                               {TextDelta{.text = "hi"},
                                StreamFinished{.reason = FinishReason::kStop}}}}}};
  };

  std::string session_id;
  {
    MockAdapter adapter = make_adapter();
    auto opened = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec{.title = "opened fresh",
                                         .journal_path = db.path()});
    REQUIRE(opened.has_value());
    auto coordinator = std::move(*opened);
    session_id = coordinator->Snapshot().session_id;
    CHECK(!session_id.empty());

    // The durable session appears in listings only after its first commit.
    auto listed = pike::session::ListPersistedSessions(db.path());
    REQUIRE(listed.has_value());
    CHECK(listed->empty());

    REQUIRE(coordinator->Submit(SessionCommand{SubmitPrompt{"one"}})
                .has_value());
    CHECK(coordinator->Snapshot().records.size() == 2);
    // The coordinator (not the caller) owns the journal: the session is
    // listable without any external JournalWriter handle.
    listed = pike::session::ListPersistedSessions(db.path());
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1);
    CHECK((*listed)[0].session_id == session_id);
    CHECK((*listed)[0].title == "opened fresh");
    CHECK((*listed)[0].record_count == 2);
  }  // <- coordinator and its owned journal/history are destroyed here.

  // Resume reloads the persisted tree and cursor into a coordinator-owned
  // history.
  const std::string prompt_record_id = [&] {
    MockAdapter adapter = make_adapter();
    auto reopened = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec{.resume_session_id = session_id,
                                         .journal_path = db.path()});
    REQUIRE(reopened.has_value());
    auto coordinator = std::move(*reopened);
    const ReadModelBase snapshot = coordinator->Snapshot();
    CHECK(snapshot.session_id == session_id);
    CHECK(snapshot.records.size() == 2);
    CHECK(snapshot.lineage.size() == 2);
    REQUIRE(coordinator->Submit(SessionCommand{SubmitPrompt{"two"}})
                .has_value());
    return snapshot.records[0].id;
  }();

  // Resume + fork re-points the cursor before the first Base snapshot, so the
  // next append branches from the forked record.
  {
    MockAdapter adapter = make_adapter();
    auto forked = SessionCoordinator::Open(
        loop, adapter, pipeline, {.model = "mock-model"},
        pike::session::SessionOpenSpec{.resume_session_id = session_id,
                                         .fork_record_id = prompt_record_id,
                                         .journal_path = db.path()});
    REQUIRE(forked.has_value());
    auto coordinator = std::move(*forked);
    CHECK(coordinator->Snapshot().active_cursor == prompt_record_id);
    REQUIRE(coordinator->Submit(SessionCommand{SubmitPrompt{"branched"}})
                .has_value());

    auto listed = pike::session::ListPersistedSessions(db.path());
    REQUIRE(listed.has_value());
    REQUIRE(listed->size() == 1);
    // 2 ("one") + 2 ("two") + 2 ("branched") durable records.
    CHECK((*listed)[0].record_count == 6);
  }
}

TEST_CASE("SessionCoordinator::Open surfaces typed resume and fork errors") {
  pike::test::TempSessionDb db;
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{
      .turns = {MockTurn{.events =
                             {TextDelta{.text = "hi"},
                              StreamFinished{.reason = FinishReason::kStop}}}}}};

  const auto missing = SessionCoordinator::Open(
      loop, adapter, pipeline, {.model = "mock-model"},
      pike::session::SessionOpenSpec{.resume_session_id = "s-missing",
                                       .journal_path = db.path()});
  REQUIRE(!missing.has_value());
  CHECK(missing.error().code == pike::ErrorCode::kNotFound);

  // A fork against an unknown record fails before any coordinator exists.
  auto opened = SessionCoordinator::Open(
      loop, adapter, pipeline, {.model = "mock-model"},
      pike::session::SessionOpenSpec{.title = "seed",
                                       .journal_path = db.path()});
  REQUIRE(opened.has_value());
  const std::string session_id = (*opened)->Snapshot().session_id;
  REQUIRE((*opened)->Submit(SessionCommand{SubmitPrompt{"seed prompt"}})
              .has_value());
  (*opened).reset();

  const auto bad_fork = SessionCoordinator::Open(
      loop, adapter, pipeline, {.model = "mock-model"},
      pike::session::SessionOpenSpec{.resume_session_id = session_id,
                                       .fork_record_id = "r-missing",
                                       .journal_path = db.path()});
  REQUIRE(!bad_fork.has_value());
  CHECK(bad_fork.error().code == pike::ErrorCode::kNotFound);
}

TEST_CASE("SessionCoordinator: router affinity follows the active session identity") {
  pike::EventLoop loop;
  TempDir workspace;
  std::vector<std::string> captured_requests;
  pike::testing::LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        captured_requests.emplace_back(request);
        return pike::testing::HttpResponseScript{
            .status = 200,
            .headers = {{"Content-Type", "text/event-stream"}},
            .chunks = {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                       "\"ok\"},\"finish_reason\":null}]}\n\n"
                       "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                       "\"finish_reason\":\"stop\"}]}\n\n"},
        };
      }};
  REQUIRE(server.ok());
  auto created = pike::ai::OpenAiCompatAdapter::Create(
      loop, {.base_url = server.BaseUrl() + "/v1",
             .router = true,
             .session_affinity = "stale-process-id"});
  REQUIRE(created.has_value());

  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
  pike::session::ConversationHistory history{"s-affinity"};
  SessionCoordinator coordinator{
      loop, *created, pipeline, history, {.model = "mock-model"}};

  REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"hello"}}).has_value());
  REQUIRE(captured_requests.size() == 1);
  CHECK(captured_requests[0].find("X-Magpie-Session: s-affinity") !=
        std::string::npos);
  CHECK(captured_requests[0].find("X-Magpie-Session: stale-process-id") ==
        std::string::npos);
}


TEST_CASE("SessionCoordinator: SwitchModel validates and routes to a new endpoint") {
  pike::EventLoop loop;
  TempDir workspace;
  std::vector<std::string> requests_a;
  std::vector<std::string> requests_b;
  const auto reply = [](std::string text) {
    return pike::testing::HttpResponseScript{
        .status = 200,
        .headers = {{"Content-Type", "text/event-stream"}},
        .chunks = {"data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                   "\"" + text + "\"},\"finish_reason\":null}]}\n\n"
                   "data: {\"choices\":[{\"index\":0,\"delta\":{},"
                   "\"finish_reason\":\"stop\"}]}\n\n"},
    };
  };
  const pike::testing::HttpResponseScript anthropic_reply{
      .status = 200,
      .headers = {{"Content-Type", "text/event-stream"}},
      .chunks = {"event: message_start\n"
                 "data: {\"type\":\"message_start\",\"message\":{\"id\":"
                 "\"msg_01\",\"type\":\"message\",\"role\":\"assistant\","
                 "\"model\":\"model-b\",\"content\":[],\"stop_reason\":null,"
                 "\"stop_sequence\":null,\"usage\":{\"input_tokens\":1,"
                 "\"output_tokens\":1}}}\n\n"
                 "event: content_block_start\n"
                 "data: {\"type\":\"content_block_start\",\"index\":0,"
                 "\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
                 "event: content_block_delta\n"
                 "data: {\"type\":\"content_block_delta\",\"index\":0,"
                 "\"delta\":{\"type\":\"text_delta\",\"text\":\"from-b\"}}"
                 "\n\n"
                 "event: content_block_stop\n"
                 "data: {\"type\":\"content_block_stop\",\"index\":0}\n\n"
                 "event: message_delta\n"
                 "data: {\"type\":\"message_delta\",\"delta\":{"
                 "\"stop_reason\":\"end_turn\",\"stop_sequence\":null},"
                 "\"usage\":{\"output_tokens\":1}}\n\n"
                 "event: message_stop\n"
                 "data: {\"type\":\"message_stop\"}\n\n"},
  };
  pike::testing::LoopbackHttpServer server_a{
      loop, [&](std::string_view request) {
        requests_a.emplace_back(request);
        return reply("from-a");
      }};
  pike::testing::LoopbackHttpServer server_b{
      loop, [&](std::string_view request) {
        requests_b.emplace_back(request);
        return anthropic_reply;
      }};
  REQUIRE(server_a.ok());
  REQUIRE(server_b.ok());

  auto transport = pike::ai::HttpTransport::Create(loop);
  REQUIRE(transport.has_value());
  pike::ai::ModelRuntimeConfig runtime_config;
  runtime_config.default_model = "model-a";
  runtime_config.routes = {
      pike::ai::ModelRouteConfig{
          .model = pike::ai::ModelInfo{
              .id = "model-a",
              .endpoint = server_a.BaseUrl() + "/v1",
              .context_window = 100000,
              .max_output = 8000,
          },
          .api_key = "sk-a",
      },
      pike::ai::ModelRouteConfig{
          .model = pike::ai::ModelInfo{
              .id = "model-b",
              .api = pike::ai::ModelApi::kAnthropic,
              .endpoint = server_b.BaseUrl(),
              .context_window = 200000,
              .max_output = 16000,
          },
          .api_key = "sk-b",
      },
  };
  auto runtime =
      pike::ai::ModelRuntime::Create(loop, *transport, runtime_config);
  REQUIRE(runtime.has_value());

  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
  pike::session::ConversationHistory history{"s-switch-model"};
  SessionCoordinator coordinator{
      loop, *runtime, pipeline, history, {.model = "model-a"}};

  const auto initial = coordinator.CurrentModelInfo();
  REQUIRE(initial.has_value());
  CHECK(initial->id == "model-a");
  CHECK(initial->context_window == 100000);
  CHECK(initial->max_output == 8000);

  REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"first"}}).has_value());
  REQUIRE(requests_a.size() == 1);
  CHECK(requests_b.empty());
  CHECK(requests_a[0].find("\"model\":\"model-a\"") != std::string::npos);
  CHECK(std::get<pike::session::AssistantTurnRecord>(
            coordinator.Snapshot().records.back().record)
            .text == "from-a");

  REQUIRE(coordinator
              .Submit(SessionCommand{
                  pike::session::SwitchModel{.model = "model-b"}})
              .has_value());
  const auto switched = coordinator.CurrentModelInfo();
  REQUIRE(switched.has_value());
  CHECK(switched->id == "model-b");
  CHECK(switched->context_window == 200000);
  CHECK(switched->max_output == 16000);

  REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"second"}}).has_value());
  REQUIRE(requests_b.size() == 1);
  CHECK(requests_a.size() == 1);
  CHECK(requests_b[0].starts_with("POST /v1/messages HTTP/1.1"));
  CHECK(requests_b[0].find("x-api-key: sk-b") != std::string::npos);
  CHECK(requests_b[0].find("\"model\":\"model-b\"") != std::string::npos);
  CHECK(coordinator.Snapshot().prompt_runs == 2);

  // An unknown id is rejected before the session model changes, so the next
  // prompt still routes to the previously selected endpoint.
  const auto rejected = coordinator.Submit(
      SessionCommand{pike::session::SwitchModel{.model = "missing"}});
  REQUIRE(!rejected.has_value());
  CHECK(rejected.error().code == pike::ErrorCode::kNotFound);
  REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"third"}}).has_value());
  CHECK(requests_b.size() == 2);
  CHECK(requests_a.size() == 1);
}

TEST_CASE("SessionCoordinator: configured thinking level reaches the inference request") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};
  MockAdapter adapter{MockScript{
      .turns = {MockTurn{.events =
                             {TextDelta{.text = "ok"},
                              StreamFinished{.reason = FinishReason::kStop}}}}}};
  pike::session::ConversationHistory history{"s-thinking"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history,
      {.model = "mock-model",
       .thinking = pike::ai::ThinkingLevel::kHigh}};

  REQUIRE(coordinator.Submit(SessionCommand{SubmitPrompt{"think"}}).has_value());
  REQUIRE(adapter.Requests().size() == 1);
  CHECK(adapter.Requests()[0].thinking == pike::ai::ThinkingLevel::kHigh);
}
