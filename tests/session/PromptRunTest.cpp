#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include "ConversationHistory.hpp"
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "SessionTestHelpers.hpp"

#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MessageRole;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ReasoningDelta;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ThinkingSignature;
using pike::ai::ToolCall;
using pike::session::AssistantTextDelta;
using pike::session::AssistantTurnRecord;
using pike::session::ConversationHistory;
using pike::session::ConversationRecord;
using pike::session::PromptDelivery;
using pike::session::ReadModelEvent;
using pike::session::ReadModelPatch;
using pike::session::RunOutcome;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SubmitPrompt;
using pike::session::ToolExecutionRecord;
using pike::session::ToolStarted;
using pike::session::UserPromptRecord;

// RAII-owned unique temporary directory (mkdtemp + recursive removal).
class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-prompt-run-test-XXXXXX";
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

void WriteFile(const std::string& dir, std::string_view name,
               std::string_view content) {
  const std::string path = dir + "/" + std::string{name};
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

ToolCall Call(std::string id, std::string name, std::string arguments) {
  return ToolCall{.index = 0,
                  .id = std::move(id),
                  .name = std::move(name),
                  .arguments = std::move(arguments)};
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

}  // namespace

TEST_CASE(
    "PromptRun: multi-turn loop reads, edits, and verifies a workspace file") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path(), "note.txt", "hello pike\n");
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "Reading the note. "},
                          Call("c_read", "read", R"({"path":"note.txt"})"),
                          // An invalid batch-mate must not abort the turn.
                          Call("c_bogus", "frobnicate", "{}"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{
          .events =
              {TextDelta{.text = "Fixing the typo. "},
               Call(
                   "c_edit", "edit",
                   R"({"path":"note.txt","edits":[{"oldText":"hello pike","newText":"hello world"}]})"),
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{
          .events = {TextDelta{.text = "Verifying. "},
                     Call("c_verify", "bash",
                          R"({"command":"grep -q 'hello world' note.txt"})"),
                     StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "All done."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-multi-turn"};
  SessionCoordinator coordinator{
      loop,
      adapter,
      pipeline,
      history,
      {.system_prompt = "system", .model = "mock-model"}};

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"please fix the note"});

  REQUIRE(result.has_value());
  CHECK(coordinator.Snapshot().last_outcome == RunOutcome::kCompleted);
  CHECK(LastAssistantText(history) == "All done.");
  CHECK(ReadFileText(workspace.Path(), "note.txt") == "hello world\n");

  // Every subsequent request carried the full transcript and the tool catalog.
  REQUIRE(adapter.Requests().size() == 4);
  for (const auto& request : adapter.Requests()) {
    CHECK(request.model == "mock-model");
    CHECK(request.system == "system");
    CHECK(request.tools.size() == 4);
  }
  const auto& second_messages = adapter.Requests()[1].messages;
  REQUIRE(second_messages.size() == 4);
  CHECK(second_messages[0].role == MessageRole::kUser);
  CHECK(second_messages[0].content == "please fix the note");
  CHECK(second_messages[1].role == MessageRole::kAssistant);
  CHECK(second_messages[1].content == "Reading the note. ");
  std::vector<const pike::ai::ToolUseBlock*> first_turn_calls;
  for (const auto& block : second_messages[1].blocks) {
    if (const auto* tu = std::get_if<pike::ai::ToolUseBlock>(&block)) {
      first_turn_calls.push_back(tu);
    }
  }
  REQUIRE(first_turn_calls.size() == 2);
  if (!first_turn_calls.empty()) {
    CHECK(first_turn_calls[0]->name == "read");
  }
  CHECK(second_messages[2].role == MessageRole::kTool);
  CHECK(second_messages[2].tool_call_id == "c_read");
  CHECK(second_messages[2].content == "hello pike\n");
  CHECK(second_messages[3].role == MessageRole::kTool);
  CHECK(second_messages[3].tool_call_id == "c_bogus");
  CHECK(second_messages[3].content.find("Error[ToolValidationFailed]") !=
        std::string::npos);
  CHECK(second_messages[3].content.find("unknown tool") != std::string::npos);
}

TEST_CASE(
    "PromptRun: codemode is advertised and can call workspace tools mid-run") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path(), "greeting.txt", "alpha\n");
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  pipeline.SetActiveTools({"read", "bash", "edit", "write", "codemode"});

  MockScript script;
  script.turns = {
      MockTurn{
          .events =
              {Call(
                   "c_codemode", "codemode",
                   R"({"code":"const text = await tools.read({ path: 'greeting.txt' }); return text.trim().toUpperCase();"})"),
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "Sandbox result received."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-codemode"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"run codemode"});

  REQUIRE(result.has_value());
  REQUIRE(adapter.Requests().size() == 2);
  const auto& schemas = adapter.Requests()[0].tools;
  REQUIRE(schemas.size() == 5);
  bool saw_codemode = false;
  for (const auto& schema : schemas) {
    saw_codemode = saw_codemode || schema.name == "codemode";
  }
  CHECK(saw_codemode);

  const auto& second_messages = adapter.Requests()[1].messages;
  REQUIRE(second_messages.size() == 3);
  CHECK(second_messages[2].role == MessageRole::kTool);
  CHECK(second_messages[2].tool_call_id == "c_codemode");
  CHECK(second_messages[2].content.find("Script completed") !=
        std::string::npos);
  CHECK(second_messages[2].content.find("ALPHA") != std::string::npos);
}

TEST_CASE("PromptRun: tool failures are fed back without aborting the run") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path(), "doc.txt", "stable\n");
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{
          .events =
              {Call(
                   "c_edit", "edit",
                   R"({"path":"doc.txt","edits":[{"oldText":"not-there","newText":"x"}]})"),
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "recovered"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-tool-fail"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"try an edit"});

  REQUIRE(result.has_value());
  REQUIRE(adapter.Requests().size() == 2);
  const auto& second_messages = adapter.Requests()[1].messages;
  REQUIRE(second_messages.size() == 3);
  std::size_t tool_use_count = 0;
  for (const auto& block : second_messages[1].blocks) {
    if (std::holds_alternative<pike::ai::ToolUseBlock>(block)) {
      ++tool_use_count;
    }
  }
  CHECK(tool_use_count == 1);
  CHECK(second_messages[2].role == MessageRole::kTool);
  CHECK(second_messages[2].content.find("Error[ToolExecutionFailed]") !=
        std::string::npos);
  CHECK(second_messages[2].content.find("matched 0 locations") !=
        std::string::npos);
  // The failed edit left the file alone.
  CHECK(ReadFileText(workspace.Path(), "doc.txt") == "stable\n");
}

TEST_CASE("PromptRun: a single-turn answer completes without tools") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.events = {TextDelta{.text = "plain answer"},
                   StreamFinished{.reason = FinishReason::kStop}};
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-single-turn"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"hi"});

  REQUIRE(result.has_value());
  CHECK(adapter.Requests().size() == 1);
  CHECK(LastAssistantText(history) == "plain answer");
  // UserPrompt + AssistantTurn (stopReason rides on the assistant entry).
  const auto records = history.ActiveRecords();
  REQUIRE(records.size() == 2);
  const auto* assistant = std::get_if<AssistantTurnRecord>(&records[1]);
  REQUIRE(assistant != nullptr);
  CHECK(assistant->stop_reason == "stop");
}

TEST_CASE("PromptRun: adapter stream errors propagate as terminal failures") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockTurn failing;
  failing.events = {TextDelta{.text = "partial "}};
  failing.terminal_error =
      pike::MakeError(pike::ErrorCode::kRateLimited, "slow down");
  MockScript script;
  script.turns = {std::move(failing)};
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-stream-err"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});

  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kRateLimited);
  CHECK(result.error().partial_output_emitted == true);
  CHECK(adapter.Requests().size() == 1);
  CHECK(coordinator.Snapshot().last_outcome == RunOutcome::kError);
  CHECK(coordinator.Snapshot().last_error_code == "RateLimited");
}

TEST_CASE("PromptRun: exceeding max_turns fails deterministically") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("c1", "bash", R"({"command":"true"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {Call("c2", "bash", R"({"command":"true"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {Call("c3", "bash", R"({"command":"true"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-max-turns"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.max_turns = 2}};

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"loop forever"});

  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kInternal);
  CHECK(result.error().message.find("max_turns") != std::string::npos);
  CHECK(adapter.Requests().size() == 2);
}

TEST_CASE("PromptRun: live ReadModel subscriber sees streamed text in order") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.events = {TextDelta{.text = "a"}, TextDelta{.text = "b"},
                   StreamFinished{.reason = FinishReason::kStop}};
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-stream-order"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  std::string observed;
  [[maybe_unused]] auto stream =
      coordinator.Subscribe(64, [&observed](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr) {
          return;
        }
        if (const auto* delta =
                std::get_if<AssistantTextDelta>(&patch->payload)) {
          observed += delta->text;
        }
      });

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"hi"});

  REQUIRE(result.has_value());
  CHECK(observed == "ab");
}

TEST_CASE(
    "PromptRun: extended-thinking tool history retains signature for replay") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {ReasoningDelta{.text = "Let me check. "},
                          ThinkingSignature{.signature = "SigMock123"},
                          TextDelta{.text = "Checking. "},
                          pike::ai::TextSignature{.signature = "TextSig456"},
                          Call("toolu_01Mock", "bash", R"({"command":"true"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "Done."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-thinking-sig"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "claude-mock-1"}};

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"check the workspace"});

  REQUIRE(result.has_value());
  REQUIRE(adapter.Requests().size() == 2);
  const auto& messages = adapter.Requests()[1].messages;
  REQUIRE(messages.size() == 3);
  REQUIRE(messages[1].blocks.size() == 3);
  if (messages[1].blocks.size() == 3) {
    const auto* thinking =
        std::get_if<pike::ai::ThinkingBlock>(&messages[1].blocks[0]);
    REQUIRE(thinking != nullptr);
    if (thinking != nullptr) {
      CHECK(thinking->thinking == "Let me check. ");
      CHECK(thinking->signature == "SigMock123");
    }
    const auto* text = std::get_if<pike::ai::TextBlock>(&messages[1].blocks[1]);
    REQUIRE(text != nullptr);
    if (text != nullptr) {
      CHECK(text->text == "Checking. ");
      CHECK(text->signature == "TextSig456");
    }
    const auto* tool_use =
        std::get_if<pike::ai::ToolUseBlock>(&messages[1].blocks[2]);
    REQUIRE(tool_use != nullptr);
    if (tool_use != nullptr) {
      CHECK(tool_use->id == "toolu_01Mock");
      CHECK(tool_use->name == "bash");
      CHECK(tool_use->input_json == R"({"command":"true"})");
    }
  }
  CHECK(messages[2].tool_call_id == "toolu_01Mock");

  const auto records = history.ActiveRecords();
  REQUIRE(records.size() >= 2);
  const auto* assistant_record = std::get_if<AssistantTurnRecord>(&records[1]);
  REQUIRE(assistant_record != nullptr);
  CHECK(assistant_record->text_signature == "TextSig456");
  CHECK(assistant_record->reasoning == "Let me check. ");
  CHECK(assistant_record->reasoning_signature == "SigMock123");
}

TEST_CASE(
    "PromptRun: structural history runs compile only the active branch "
    "lineage") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  ConversationHistory history{"s-structural"};
  REQUIRE(history.Append(UserPromptRecord{.text = "root"}).has_value());
  const std::string root_id{history.active_cursor()};
  REQUIRE(history.Append(AssistantTurnRecord{.text = "abandoned"}).has_value());
  REQUIRE(history.Fork(root_id).has_value());

  MockScript script;
  script.events = {TextDelta{.text = "branch answer"},
                   StreamFinished{.reason = FinishReason::kStop}};
  MockAdapter adapter{std::move(script)};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"branch prompt"});
  REQUIRE(result.has_value());

  REQUIRE(adapter.Requests().size() == 1);
  const auto& messages = adapter.Requests()[0].messages;
  REQUIRE(messages.size() == 2);
  CHECK(messages[0].content == "root");
  CHECK(messages[1].content == "branch prompt");
  for (const auto& message : messages) {
    CHECK(message.content != "abandoned");
  }
}

TEST_CASE(
    "PromptRun: steering is injected after the whole tool batch, before the "
    "next request") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "Checking. "},
                          Call("c1", "bash", R"({"command":"true"})"),
                          Call("c2", "bash", R"({"command":"true"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "Done."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-steer"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  bool submitted_steer = false;
  [[maybe_unused]] auto stream =
      coordinator.Subscribe(128, [&](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr || submitted_steer) {
          return;
        }
        if (std::holds_alternative<ToolStarted>(patch->payload)) {
          submitted_steer = true;
          CHECK(coordinator
                    .Submit(SessionCommand{SubmitPrompt{
                        .prompt = "also check the logs",
                        .delivery = PromptDelivery::kSteer,
                    }})
                    .has_value());
        }
      });

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});

  REQUIRE(result.has_value());
  REQUIRE(submitted_steer);
  CHECK(coordinator.Snapshot().queued_prompts.empty());

  // The steered request carries both tool results and then the user message:
  // steering lands after all tool calls of the turn, never in the middle.
  REQUIRE(adapter.Requests().size() == 2);
  const auto& messages = adapter.Requests()[1].messages;
  REQUIRE(messages.size() == 5);
  CHECK(messages[0].role == MessageRole::kUser);
  CHECK(messages[0].content == "go");
  CHECK(messages[1].role == MessageRole::kAssistant);
  CHECK(messages[2].role == MessageRole::kTool);
  CHECK(messages[2].tool_call_id == "c1");
  CHECK(messages[3].role == MessageRole::kTool);
  CHECK(messages[3].tool_call_id == "c2");
  CHECK(messages[4].role == MessageRole::kUser);
  CHECK(messages[4].content == "also check the logs");

  // The injected message is a durable Conversation Record between the tool
  // results and the answering assistant turn, so a resume sees it too.
  const auto records = history.ActiveRecords();
  REQUIRE(records.size() == 6);
  CHECK(std::holds_alternative<ToolExecutionRecord>(records[3]));
  const auto* injected_record = std::get_if<UserPromptRecord>(&records[4]);
  REQUIRE(injected_record != nullptr);
  CHECK(injected_record->text == "also check the logs");
  const auto* final_assistant = std::get_if<AssistantTurnRecord>(&records[5]);
  REQUIRE(final_assistant != nullptr);
  CHECK(final_assistant->text == "Done.");
  CHECK(final_assistant->stop_reason == "stop");
}

TEST_CASE("PromptRun: a follow-up is injected only when the run would settle") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("c1", "bash", R"({"command":"true"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "First answer."},
                          StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "Second answer."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-followup"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  bool submitted_followup = false;
  [[maybe_unused]] auto stream =
      coordinator.Subscribe(128, [&](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr || submitted_followup) {
          return;
        }
        if (std::holds_alternative<ToolStarted>(patch->payload)) {
          submitted_followup = true;
          CHECK(coordinator
                    .Submit(SessionCommand{SubmitPrompt{
                        .prompt = "and then write the summary",
                        .delivery = PromptDelivery::kFollowUp,
                    }})
                    .has_value());
        }
      });

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"check the build"});

  REQUIRE(result.has_value());
  REQUIRE(submitted_followup);
  // Three model requests: the follow-up only joins after the model answered
  // without tool calls, never at the tool-call boundary.
  REQUIRE(adapter.Requests().size() == 3);
  CHECK(adapter.Requests()[1].messages.size() == 3);
  const auto& settled_request = adapter.Requests()[2].messages;
  REQUIRE(settled_request.size() == 5);
  CHECK(settled_request.back().content == "and then write the summary");
  CHECK(LastAssistantText(history) == "Second answer.");
}

TEST_CASE(
    "PromptRun: one queued message is delivered per boundary, steering before "
    "follow-up") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("c1", "bash", R"({"command":"true"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "answer one"},
                          StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "answer two"},
                          StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "answer three"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-queue-order"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  bool queued_all = false;
  [[maybe_unused]] auto stream =
      coordinator.Subscribe(128, [&](const ReadModelEvent& event) {
        const auto* patch = std::get_if<ReadModelPatch>(&event);
        if (patch == nullptr || queued_all) {
          return;
        }
        if (std::holds_alternative<ToolStarted>(patch->payload)) {
          queued_all = true;
          CHECK(coordinator
                    .Submit(SessionCommand{SubmitPrompt{
                        .prompt = "follow-1",
                        .delivery = PromptDelivery::kFollowUp,
                    }})
                    .has_value());
          CHECK(coordinator
                    .Submit(SessionCommand{SubmitPrompt{
                        .prompt = "steer-1",
                        .delivery = PromptDelivery::kSteer,
                    }})
                    .has_value());
          CHECK(coordinator
                    .Submit(SessionCommand{SubmitPrompt{
                        .prompt = "steer-2",
                        .delivery = PromptDelivery::kSteer,
                    }})
                    .has_value());
        }
      });

  const auto result =
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"go"});

  REQUIRE(result.has_value());
  REQUIRE(queued_all);
  CHECK(coordinator.Snapshot().queued_prompts.empty());
  REQUIRE(adapter.Requests().size() == 4);
  CHECK(adapter.Requests()[1].messages.back().content == "steer-1");
  CHECK(adapter.Requests()[2].messages.back().content == "steer-2");
  CHECK(adapter.Requests()[3].messages.back().content == "follow-1");
}

TEST_CASE(
    "PromptRun: no turn bound is imposed by default, so long tool chains "
    "complete") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  constexpr std::size_t kToolTurns = 40;
  MockScript script;
  for (std::size_t i = 0; i < kToolTurns; ++i) {
    script.turns.push_back(MockTurn{
        .events = {
            Call("c" + std::to_string(i), "bash", R"({"command":"true"})"),
            StreamFinished{.reason = FinishReason::kToolCalls}}});
  }
  script.turns.push_back(
      MockTurn{.events = {TextDelta{.text = "chain complete"},
                          StreamFinished{.reason = FinishReason::kStop}}});
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-long-chain"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"walk a long tool chain"});

  REQUIRE(result.has_value());
  CHECK(adapter.Requests().size() == kToolTurns + 1);
  CHECK(LastAssistantText(history) == "chain complete");
}

TEST_CASE(
    "PromptRun: tool_search commits JSONL v3 toolsAdded delta and activates "
    "tools on next turn and resume") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  REQUIRE(pipeline
              .RegisterTool(pike::tools::DynamicTool{
                  .schema = {.name = "mcp__crm__lookup_order",
                             .description = "Look up a customer order by ID",
                             .parameters_json = R"({"type":"object"})"},
                  .exposure = pike::tools::ToolExposure::kDeferred,
                  .start = [](const pike::tools::ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
                      -> pike::AsyncOp {
                    done(
                        pike::tools::DynamicToolResult{.content = "order #42"});
                    return {};
                  },
              })
              .has_value());
  pipeline.SetActiveTools({"read", "bash", "edit", "write", "tool_search"});

  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("ts_1", "tool_search",
                               R"({"query":"customer order"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {Call("ord_1", "mcp__crm__lookup_order", "{}"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "found order #42"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-tool-search"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  const auto result = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"find order"});
  REQUIRE(result.has_value());
  REQUIRE(adapter.Requests().size() == 3);

  auto has_tool = [](const std::vector<pike::ai::ToolSchema>& tools,
                     std::string_view name) {
    for (const auto& t : tools) {
      if (t.name == name) return true;
    }
    return false;
  };
  CHECK_FALSE(has_tool(adapter.Requests()[0].tools, "mcp__crm__lookup_order"));
  CHECK(has_tool(adapter.Requests()[1].tools, "mcp__crm__lookup_order"));

  // A SystemMessageRecord with tools_added was committed to history.
  bool saw_tools_added = false;
  for (const ConversationRecord& rec : history.ActiveRecords()) {
    if (const auto* sys =
            std::get_if<pike::session::SystemMessageRecord>(&rec)) {
      if (has_tool(sys->tools_added, "mcp__crm__lookup_order")) {
        saw_tools_added = true;
      }
    }
  }
  CHECK(saw_tools_added);

  // Reopening a fresh pipeline against the same history restores the
  // discovered tool into active declared tools automatically.
  pike::tools::ToolPipeline resumed_pipeline{
      loop, {.workspace_root = workspace.Path()}};
  REQUIRE(resumed_pipeline
              .RegisterTool(pike::tools::DynamicTool{
                  .schema = {.name = "mcp__crm__lookup_order",
                             .description = "Look up a customer order by ID",
                             .parameters_json = R"({"type":"object"})"},
                  .exposure = pike::tools::ToolExposure::kDeferred,
                  .start = [](const pike::tools::ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
                      -> pike::AsyncOp {
                    done(
                        pike::tools::DynamicToolResult{.content = "order #42"});
                    return {};
                  },
              })
              .has_value());
  CHECK_FALSE(
      has_tool(resumed_pipeline.ToolSchemas(), "mcp__crm__lookup_order"));
  MockAdapter adapter2{MockScript{}};
  SessionCoordinator resumed_coord{
      loop, adapter2, resumed_pipeline, history, {}};
  CHECK(has_tool(resumed_pipeline.ToolSchemas(), "mcp__crm__lookup_order"));

  // Switching to root branch clears promoted tools so they don't leak across
  // branches; switching back restores them.
  const std::string promoted_tip{history.active_cursor()};
  REQUIRE(
      resumed_coord
          .Submit(SessionCommand{pike::session::SwitchBranch{.record_id = ""}})
          .has_value());
  CHECK_FALSE(
      has_tool(resumed_pipeline.ToolSchemas(), "mcp__crm__lookup_order"));
  REQUIRE(resumed_coord
              .Submit(SessionCommand{
                  pike::session::SwitchBranch{.record_id = promoted_tip}})
              .has_value());
  CHECK(has_tool(resumed_pipeline.ToolSchemas(), "mcp__crm__lookup_order"));
}

TEST_CASE(
    "PromptRun: branch-scoped codemode-store persists across turns and "
    "isolates branches") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  pipeline.SetActiveTools({"read", "bash", "edit", "write", "codemode"});

  MockScript script;
  script.turns = {
      // Run 1: store("counter", 7)
      MockTurn{
          .events = {Call("cm1", "codemode",
                          R"({"code":"store('counter', 7); return 'saved';"})"),
                     StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "stored"},
                          StreamFinished{.reason = FinishReason::kStop}}},
      // Run 2: load("counter") on same branch -> 7
      MockTurn{.events = {Call("cm2", "codemode",
                               R"({"code":"return String(load('counter'));"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "loaded"},
                          StreamFinished{.reason = FinishReason::kStop}}},
      // Run 3: after switching branch to root, load("counter") -> undefined
      MockTurn{.events = {Call("cm3", "codemode",
                               R"({"code":"return String(load('counter'));"})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "isolated"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-cm-store"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"r1"})
              .has_value());
  // CustomEntryRecord("codemode-store") was committed.
  bool saw_store_entry = false;
  for (const ConversationRecord& rec : history.ActiveRecords()) {
    if (const auto* custom =
            std::get_if<pike::session::CustomEntryRecord>(&rec)) {
      if (custom->custom_type == "codemode-store" &&
          custom->data_json.find("counter") != std::string::npos) {
        saw_store_entry = true;
      }
    }
  }
  CHECK(saw_store_entry);

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"r2"})
              .has_value());
  CHECK(adapter.Requests()[3].messages.back().content.find("Output:\n7") !=
        std::string::npos);

  // Switch branch back to root: store must be empty on the new branch.
  REQUIRE(
      coordinator
          .Submit(SessionCommand{pike::session::SwitchBranch{.record_id = ""}})
          .has_value());
  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"r3"})
              .has_value());
  CHECK(adapter.Requests()[5].messages.back().content.find(
            "Output:\nundefined") != std::string::npos);
}

TEST_CASE(
    "PromptRun: read image propagates ImageBlock and user bash strips PIKE_* "
    "session env vars") {
  pike::EventLoop loop;
  TempDir workspace;
  const std::string png_bytes{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x00\x02\x00\x00\x00\x02\x08\x02\x00\x00\x00",
      29};
  WriteFile(workspace.Path(), "pic.png", png_bytes);

  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.turns = {
      MockTurn{
          .events =
              {Call("img_1", "read", R"({"path":"pic.png"})"),
               Call(
                   "env_1", "bash",
                   R"({"command":"printf '%s|%s' \"$PIKE_SESSION_ID\" \"$PIKE_MODEL\""})"),
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "ok"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-img-env"};
  SessionCoordinator coordinator{
      loop,
      adapter,
      pipeline,
      history,
      {.model = "test-model", .user_bash_working_directory = workspace.Path()}};

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"inspect"})
              .has_value());
  REQUIRE(adapter.Requests().size() == 2);
  const auto& msgs = adapter.Requests()[1].messages;
  REQUIRE(msgs.size() >= 4);
  // First tool result (read on pic.png) carries ImageBlock.
  bool saw_img = false;
  for (const auto& blk : msgs[2].content_blocks) {
    if (const auto* img = std::get_if<pike::ai::ImageBlock>(&blk)) {
      saw_img = (img->mime_type == "image/png" && !img->data.empty());
    }
  }
  CHECK(saw_img);
  // Second tool result (LLM bash) received PIKE_SESSION_ID and PIKE_MODEL.
  CHECK(msgs[3].content.find("s-img-env|test-model") != std::string::npos);

  // Operator user bash (`!` / `!!`) must NEVER receive PIKE_SESSION_ID /
  // PIKE_MODEL even if present in parent environment.
  ::setenv("PIKE_SESSION_ID", "leaked-parent", 1);
  ::setenv("PIKE_MODEL", "leaked-model", 1);
  const pike::OpId done_op = loop.CreateOp();
  std::string user_bash_out;
  bool user_bash_excluded = false;
  [[maybe_unused]] auto sub =
      coordinator.Subscribe(0, [&](const pike::session::ReadModelEvent& ev) {
        if (const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&ev)) {
          if (const auto* app =
                  std::get_if<pike::session::RecordAppended>(&patch->payload)) {
            if (const auto* ub =
                    std::get_if<pike::session::UserBashRecord>(&app->record)) {
              user_bash_out = ub->output;
              user_bash_excluded = ub->exclude_from_context;
              loop.Complete(done_op);
            }
          }
        }
      });
  REQUIRE(
      coordinator
          .Submit(SessionCommand{pike::session::RunUserBash{
              .command = R"(printf '[%s|%s]' "$PIKE_SESSION_ID" "$PIKE_MODEL")",
              .exclude_from_context = true}})
          .has_value());
  REQUIRE(
      loop.RunUntil(done_op, pike::EventLoop::Now() + std::chrono::seconds{5})
          .has_value());
  ::unsetenv("PIKE_SESSION_ID");
  ::unsetenv("PIKE_MODEL");
  CHECK(user_bash_out == "[|]");
  CHECK(user_bash_excluded == true);
}
