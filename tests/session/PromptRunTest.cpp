#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include <pike/ai/MockAdapter.hpp>
#include <pike/config/ResourceLoader.hpp>
#include "ConversationHistory.hpp"
#include <pike/session/ReadModel.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/ImageUtils.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include "SessionTestHelpers.hpp"

#include <cstdlib>
#include <fcntl.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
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
using pike::session::SessionGenesisRecord;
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
                   R"({"path":"note.txt","edits":[{"old_text":"hello pike","new_text":"hello world"}]})"),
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
    CHECK(request.tools.size() == pipeline.ToolSchemas().size());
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
  CHECK(second_messages[2].content ==
        "File: note.txt (lines 1-1 of 1)\n"
        "1\xE2\x86\x92"
        "hello pike\n");
  CHECK(second_messages[3].role == MessageRole::kTool);
  CHECK(second_messages[3].tool_call_id == "c_bogus");
  CHECK(second_messages[3].content.find("Error[ToolValidationFailed]") !=
        std::string::npos);
  CHECK(second_messages[3].content.find("unknown tool") != std::string::npos);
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
                   R"({"path":"doc.txt","edits":[{"old_text":"not-there","new_text":"x"}]})"),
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
  CHECK(second_messages[2].content.find("Could not find the exact text") !=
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
  // SessionGenesis + UserPrompt + AssistantTurn (stopReason rides on the
  // assistant entry).
  const auto records = history.ActiveRecords();
  REQUIRE(records.size() == 3);
  CHECK(std::holds_alternative<SessionGenesisRecord>(records[0]));
  const auto* assistant = std::get_if<AssistantTurnRecord>(&records[2]);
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
  REQUIRE(records.size() >= 3);
  const auto* assistant_record = std::get_if<AssistantTurnRecord>(&records[2]);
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
  REQUIRE(records.size() == 7);
  CHECK(std::holds_alternative<ToolExecutionRecord>(records[4]));
  const auto* injected_record = std::get_if<UserPromptRecord>(&records[5]);
  REQUIRE(injected_record != nullptr);
  CHECK(injected_record->text == "also check the logs");
  const auto* final_assistant = std::get_if<AssistantTurnRecord>(&records[6]);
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
    "PromptRun: tool_search commits RuntimeContextDeltaRecord and activates "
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

  // A RuntimeContextDeltaRecord with added_tools was committed to history.
  bool saw_tools_added = false;
  for (const ConversationRecord& rec : history.ActiveRecords()) {
    if (const auto* delta =
            std::get_if<pike::session::RuntimeContextDeltaRecord>(&rec)) {
      if (has_tool(delta->added_tools, "mcp__crm__lookup_order")) {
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
    "PromptRun: read image fails closed for text-only and unresolved models") {
  pike::EventLoop loop;
  TempDir workspace;
  const std::string png_bytes{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x00\x02\x00\x00\x00\x02\x08\x02\x00\x00\x00"
      "\x00\x00\x00\x00"
      "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
      "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
  WriteFile(workspace.Path(), "pic.png", png_bytes);

  auto run_and_check_gated = [&](std::string model_id,
                                 std::vector<pike::ai::ModelInfo> models) {
    pike::tools::ToolPipeline pipeline{loop,
                                       {.workspace_root = workspace.Path()}};
    MockScript script;
    script.models = std::move(models);
    script.turns = {
        MockTurn{
            .events = {Call("img_1", "read", R"({"path":"pic.png"})"),
                       StreamFinished{.reason = FinishReason::kToolCalls}}},
        MockTurn{.events = {TextDelta{.text = "done"},
                            StreamFinished{.reason = FinishReason::kStop}}},
    };
    MockAdapter adapter{std::move(script)};
    ConversationHistory history{"s-img-gated"};
    SessionCoordinator coordinator{
        loop, adapter, pipeline, history, {.model = std::move(model_id)}};

    REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                            SubmitPrompt{"inspect"})
                .has_value());
    REQUIRE(adapter.Requests().size() == 2);
    const auto& msgs = adapter.Requests()[1].messages;
    REQUIRE(msgs.size() >= 3);
    for (const auto& blk : msgs[2].content_blocks) {
      CHECK_FALSE(std::holds_alternative<pike::ai::ImageBlock>(blk));
    }
    CHECK(msgs[2].content.find("image/png") != std::string::npos);
    CHECK(msgs[2].content.find("2x2") != std::string::npos);
    CHECK(msgs[2].content.find("does not support image input") !=
          std::string::npos);
  };

  SUBCASE("text-only ModelInfo fails image read") {
    run_and_check_gated(
        "text-only-model",
        {pike::ai::ModelInfo{
            .id = "text-only-model",
            .provider = "mock",
            .input_modalities = {pike::ai::InputModality::kText},
        }});
  }

  SUBCASE("unresolved model defaults fail-closed to false") {
    run_and_check_gated("unknown-model", {});
  }
}

TEST_CASE(
    "PromptRun: read image propagates ImageBlock and user bash strips PIKE_* "
    "session env vars") {
  pike::EventLoop loop;
  TempDir workspace;
  const std::string png_bytes{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x00\x02\x00\x00\x00\x02\x08\x02\x00\x00\x00"
      "\x00\x00\x00\x00"
      "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
      "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
  WriteFile(workspace.Path(), "pic.png", png_bytes);

  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.models = {pike::ai::ModelInfo{
      .id = "test-model",
      .provider = "mock",
      .input_modalities = {pike::ai::InputModality::kText,
                           pike::ai::InputModality::kImage},
  }};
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

TEST_CASE(
    "PromptRun: preserves interleaved thinking, text, and tool_use blocks plus "
    "ToolCallRecord thought_signature") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {ReasoningDelta{.text = "Think 1. "},
                          ThinkingSignature{.signature = "sig_thought_1"},
                          TextDelta{.text = "Plan A. "},
                          pike::ai::ToolCallDelta{
                              .index = 0,
                              .id = "call_1",
                              .name = "bash",
                              .arguments_fragment = R"({"command":"true"})"},
                          ReasoningDelta{.text = "Think 2. "},
                          ThinkingSignature{.signature = "sig_thought_2"},
                          TextDelta{.text = "Plan B. "},
                          pike::ai::ToolCallDelta{
                              .index = 1,
                              .id = "call_2",
                              .name = "bash",
                              .arguments_fragment = R"({"command":"true"})"},
                          ToolCall{.index = 0,
                                   .id = "call_1",
                                   .name = "bash",
                                   .arguments = R"({"command":"true"})"},
                          ToolCall{.index = 0,
                                   .id = "call_2",
                                   .name = "bash",
                                   .arguments = R"({"command":"true"})"},
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "Interleaved complete."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-interleaved-blocks"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "gemini-mock"}};

  const auto res = pike::test::SubmitPromptAndWait(
      loop, coordinator, SubmitPrompt{"run interleaved"});
  REQUIRE(res.has_value());

  const auto records = history.ActiveRecords();
  const AssistantTurnRecord* first_turn = nullptr;
  for (const ConversationRecord& rec : records) {
    if (const auto* at = std::get_if<AssistantTurnRecord>(&rec)) {
      first_turn = at;
      break;
    }
  }
  REQUIRE(first_turn != nullptr);
  REQUIRE(first_turn->blocks.size() == 6);

  const auto* b0 = std::get_if<pike::ai::ThinkingBlock>(&first_turn->blocks[0]);
  const auto* b1 = std::get_if<pike::ai::TextBlock>(&first_turn->blocks[1]);
  const auto* b2 = std::get_if<pike::ai::ToolUseBlock>(&first_turn->blocks[2]);
  const auto* b3 = std::get_if<pike::ai::ThinkingBlock>(&first_turn->blocks[3]);
  const auto* b4 = std::get_if<pike::ai::TextBlock>(&first_turn->blocks[4]);
  const auto* b5 = std::get_if<pike::ai::ToolUseBlock>(&first_turn->blocks[5]);
  REQUIRE(b0 != nullptr);
  REQUIRE(b1 != nullptr);
  REQUIRE(b2 != nullptr);
  REQUIRE(b3 != nullptr);
  REQUIRE(b4 != nullptr);
  REQUIRE(b5 != nullptr);
  CHECK(b0->thinking == "Think 1. ");
  CHECK(b0->signature == "sig_thought_1");
  CHECK(b1->text == "Plan A. ");
  CHECK(b2->id == "call_1");
  CHECK(b3->thinking == "Think 2. ");
  CHECK(b3->signature == "sig_thought_2");
  CHECK(b4->text == "Plan B. ");
  CHECK(b5->id == "call_2");

  REQUIRE(first_turn->tool_calls.size() == 2);
  CHECK(first_turn->tool_calls[0].id == "call_1");
  CHECK(first_turn->tool_calls[0].thought_signature == "sig_thought_1");
  CHECK(first_turn->tool_calls[1].id == "call_2");
  CHECK(first_turn->tool_calls[1].thought_signature == "sig_thought_2");

  // Replayed InferenceRequest preserves the exact 6-block interleaved order.
  REQUIRE(adapter.Requests().size() == 2);
  REQUIRE(adapter.Requests()[1].messages.size() >= 2);
  CHECK(adapter.Requests()[1].messages[1].blocks == first_turn->blocks);
}

TEST_CASE(
    "PromptRun: tracks removed_tools and emits compact section diffs on reload "
    "without re-dumping unchanged sections") {
  pike::EventLoop loop;
  TempDir workspace;
  TempDir config_dir;
  REQUIRE(::mkdir((workspace.Path() + "/.pike").c_str(), 0755) == 0);
  WriteFile(workspace.Path(), "AGENTS.md",
            "STABLE_PROJECT_RULES_DO_NOT_REDUMP\n");
  WriteFile(workspace.Path() + "/.pike", "APPEND_SYSTEM.md",
            "DYNAMIC_APPEND_V1\n");

  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  REQUIRE(pipeline
              .RegisterTool(pike::tools::DynamicTool{
                  .schema = {.name = "mcp__demo__ephemeral",
                             .description = "Temporary MCP tool",
                             .parameters_json = R"({"type":"object"})"},
                  .start = [](const pike::tools::ToolCallRequest&,
                              pike::tools::DynamicTool::CompletionCallback done)
                      -> pike::AsyncOp {
                    done(pike::tools::DynamicToolResult{.content = "ok"});
                    return {};
                  },
              })
              .has_value());
  pipeline.SetActiveTools({"read", "bash", "mcp__demo__ephemeral"});

  MockScript script;
  script.turns = {
      MockTurn{.events = {TextDelta{.text = "t1"},
                          StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "t2"},
                          StreamFinished{.reason = FinishReason::kStop}}},
      MockTurn{.events = {TextDelta{.text = "t3"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-compact-reload"};

  SessionCoordinator::Config cfg;
  cfg.model = "mock-model";
  cfg.resources = pike::config::ResourceLoaderOptions{
      .cwd = workspace.Path(),
      .config_dir = config_dir.Path(),
      .project_trust_override = true,
  };
  SessionCoordinator coordinator{loop, adapter, pipeline, history,
                                 std::move(cfg)};

  // Turn 1: commits SessionGenesisRecord with mcp__demo__ephemeral and V1
  // addendum.
  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"turn 1"})
          .has_value());

  // Deactivate mcp__demo__ephemeral and update APPEND_SYSTEM.md -> V2 while
  // keeping AGENTS.md unchanged.
  pipeline.SetActiveTools({"read", "bash"});
  WriteFile(workspace.Path() + "/.pike", "APPEND_SYSTEM.md",
            "DYNAMIC_APPEND_V2\n");
  REQUIRE(coordinator.Submit(SessionCommand{pike::session::ReloadResources{}})
              .has_value());

  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"turn 2"})
          .has_value());

  std::vector<pike::session::RuntimeContextDeltaRecord> deltas;
  for (const ConversationRecord& rec : history.ActiveRecords()) {
    if (const auto* d =
            std::get_if<pike::session::RuntimeContextDeltaRecord>(&rec)) {
      deltas.push_back(*d);
    }
  }
  REQUIRE(!deltas.empty());
  bool saw_removed_tool = false;
  bool saw_compact_v2 = false;
  for (const auto& d : deltas) {
    for (const std::string& r : d.removed_tools) {
      if (r == "mcp__demo__ephemeral") {
        saw_removed_tool = true;
      }
    }
    if (d.kind == "resources_reload") {
      saw_compact_v2 = true;
      CHECK(d.content.find("DYNAMIC_APPEND_V2") != std::string::npos);
      CHECK(d.content.find("STABLE_PROJECT_RULES_DO_NOT_REDUMP") ==
            std::string::npos);
      CHECK(d.content.find("You are a coding assistant") == std::string::npos);
    }
  }
  CHECK(saw_removed_tool);
  CHECK(saw_compact_v2);

  // Remove APPEND_SYSTEM.md completely -> compact reload delta lists removed
  // section ID without re-dumping unchanged project_context!
  REQUIRE(::unlink((workspace.Path() + "/.pike/APPEND_SYSTEM.md").c_str()) ==
          0);
  REQUIRE(coordinator.Submit(SessionCommand{pike::session::ReloadResources{}})
              .has_value());
  REQUIRE(
      pike::test::SubmitPromptAndWait(loop, coordinator, SubmitPrompt{"turn 3"})
          .has_value());

  const auto records_after_t3 = history.ActiveRecords();
  const pike::session::RuntimeContextDeltaRecord* last_reload_delta = nullptr;
  for (const ConversationRecord& rec : records_after_t3) {
    if (const auto* d =
            std::get_if<pike::session::RuntimeContextDeltaRecord>(&rec)) {
      if (d->kind == "resources_reload") {
        last_reload_delta = d;
      }
    }
  }
  REQUIRE(last_reload_delta != nullptr);
  CHECK(last_reload_delta->content.find("Removed system prompt sections:") !=
        std::string::npos);
  CHECK(last_reload_delta->content.find("addendum") != std::string::npos);
  CHECK(last_reload_delta->content.find("STABLE_PROJECT_RULES_DO_NOT_REDUMP") ==
        std::string::npos);
}

TEST_CASE(
    "PromptRun: read text and image persist body-free details_json into "
    "ConversationRecord and ReadModel") {
  pike::EventLoop loop;
  TempDir workspace;

  const std::string text_body =
      "alpha-unique-body-token\nbeta-line\ngamma-line\ndelta-line\n";
  WriteFile(workspace.Path(), "sample.txt", text_body);

  const std::string png_bytes{
      "\x89PNG\r\n\x1a\n"
      "\x00\x00\x00\x0dIHDR"
      "\x00\x00\x00\x02\x00\x00\x00\x02\x08\x02\x00\x00\x00"
      "\x00\x00\x00\x00"
      "\x00\x00\x00\x01IDAT\x00\x00\x00\x00\x00"
      "\x00\x00\x00\x00IEND\xAE\x42\x60\x82",
      58};
  WriteFile(workspace.Path(), "pixel.png", png_bytes);
  const std::string png_b64 = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(png_bytes.data()),
      png_bytes.size()});

  WriteFile(workspace.Path(), "editable.txt", "hello old\n");

  struct stat text_st{};
  REQUIRE(::stat((workspace.Path() + "/sample.txt").c_str(), &text_st) == 0);
  const std::int64_t expected_text_mtime_ns =
      static_cast<std::int64_t>(text_st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(text_st.st_mtim.tv_nsec);

  struct stat png_st{};
  REQUIRE(::stat((workspace.Path() + "/pixel.png").c_str(), &png_st) == 0);
  const std::int64_t expected_png_mtime_ns =
      static_cast<std::int64_t>(png_st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(png_st.st_mtim.tv_nsec);

  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.models = {pike::ai::ModelInfo{
      .id = "vision-model",
      .provider = "mock",
      .input_modalities = {pike::ai::InputModality::kText,
                           pike::ai::InputModality::kImage},
  }};
  script.turns = {
      MockTurn{
          .events =
              {Call("rd_text", "read", R"({"path":"sample.txt","limit":2})"),
               Call("rd_img", "read", R"({"path":"pixel.png"})"),
               Call("sh_1", "bash", R"({"command":"printf 'bash-ok'"})"),
               Call(
                   "ed_1", "edit",
                   R"({"path":"editable.txt","edits":[{"old_text":"old","new_text":"new"}]})"),
               StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "all done"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-read-details"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "vision-model"}};

  std::unordered_map<std::string, ToolExecutionRecord> patched_tools;
  [[maybe_unused]] auto sub =
      coordinator.Subscribe(0, [&](const ReadModelEvent& ev) {
        if (const auto* patch = std::get_if<ReadModelPatch>(&ev)) {
          if (const auto* tc =
                  std::get_if<pike::session::ToolCompleted>(&patch->payload)) {
            if (const auto* rec =
                    std::get_if<ToolExecutionRecord>(&tc->record)) {
              patched_tools[rec->tool_call_id] = *rec;
            }
          }
        }
      });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"inspect all"})
              .has_value());

  auto verify_tool_map =
      [&](const std::unordered_map<std::string, ToolExecutionRecord>& tools) {
        REQUIRE(tools.contains("rd_text"));
        REQUIRE(tools.contains("rd_img"));
        REQUIRE(tools.contains("sh_1"));
        REQUIRE(tools.contains("ed_1"));

        // 1. Text read: compact body-free structured metadata.
        const ToolExecutionRecord& rd_text = tools.at("rd_text");
        CHECK(rd_text.success);
        REQUIRE_FALSE(rd_text.details_json.empty());
        CHECK(rd_text.details_json.find("alpha-unique-body-token") ==
              std::string::npos);
        CHECK(rd_text.details_json.find("beta-line") == std::string::npos);

        glz::generic_u64 text_det{};
        REQUIRE(!glz::read_json(text_det, rd_text.details_json));
        REQUIRE(text_det.is_object());
        CHECK(text_det["file_kind"].get_string() == "regular");
        CHECK(text_det["page_stop"].get_string() == "line_limit_reached");
        CHECK(text_det["mutated_during_read"].get_boolean() == false);
        CHECK(text_det["page_hash"].get_string().size() == 16U);
        const auto& tid = text_det["file_identity"];
        CHECK(tid["dev"].as<std::uint64_t>() ==
              static_cast<std::uint64_t>(text_st.st_dev));
        CHECK(tid["ino"].as<std::uint64_t>() ==
              static_cast<std::uint64_t>(text_st.st_ino));
        CHECK(tid["size"].as<std::uint64_t>() ==
              static_cast<std::uint64_t>(text_st.st_size));
        CHECK(tid["mtime_ns"].as<std::int64_t>() == expected_text_mtime_ns);
        const auto& next_read = text_det["next_read"];
        CHECK(next_read["path"].get_string() == "sample.txt");
        CHECK(next_read["offset"].as<std::int64_t>() == 3);
        CHECK(next_read["limit"].as<std::uint64_t>() == 2U);

        // 2. Image read: body-free image_meta + file_identity, zero base64.
        const ToolExecutionRecord& rd_img = tools.at("rd_img");
        CHECK(rd_img.success);
        REQUIRE_FALSE(rd_img.details_json.empty());
        CHECK(rd_img.details_json.find(png_b64) == std::string::npos);

        glz::generic_u64 img_det{};
        REQUIRE(!glz::read_json(img_det, rd_img.details_json));
        REQUIRE(img_det.is_object());
        CHECK_FALSE(img_det.contains("data"));
        CHECK(img_det["file_kind"].get_string() == "regular");
        CHECK(img_det["mutated_during_read"].get_boolean() == false);
        const auto& iid = img_det["file_identity"];
        CHECK(iid["dev"].as<std::uint64_t>() ==
              static_cast<std::uint64_t>(png_st.st_dev));
        CHECK(iid["ino"].as<std::uint64_t>() ==
              static_cast<std::uint64_t>(png_st.st_ino));
        CHECK(iid["size"].as<std::uint64_t>() ==
              static_cast<std::uint64_t>(png_st.st_size));
        CHECK(iid["mtime_ns"].as<std::int64_t>() == expected_png_mtime_ns);
        const auto& meta = img_det["image_meta"];
        CHECK(meta["mime_type"].get_string() == "image/png");
        CHECK(meta["width"].as<std::uint64_t>() == 2U);
        CHECK(meta["height"].as<std::uint64_t>() == 2U);
        CHECK(meta["byte_size"].as<std::uint64_t>() == png_bytes.size());
        CHECK(img_det["page_hash"].get_string().size() == 16U);

        // 3. Bash: body-free structured_json wired cleanly without output dup.
        const ToolExecutionRecord& sh = tools.at("sh_1");
        CHECK(sh.success);
        CHECK(sh.details_json.find("bash-ok") == std::string::npos);
        glz::generic_u64 sh_det{};
        REQUIRE(!glz::read_json(sh_det, sh.details_json));
        CHECK(sh_det["execution_stop"].get_string() == "exited");
        CHECK(sh_det["exit_code"].as<std::int64_t>() == 0);
        CHECK_FALSE(sh_det.contains("output"));
        CHECK(sh_det["truncated"].get_boolean() == false);

        // 4. Edit: succeeds with empty details_json.
        const ToolExecutionRecord& ed = tools.at("ed_1");
        CHECK(ed.success);
        CHECK(ed.details_json.empty());
      };

  // Verify ReadModel ToolCompleted patches.
  verify_tool_map(patched_tools);

  // Verify ConversationHistory active records.
  std::unordered_map<std::string, ToolExecutionRecord> history_tools;
  for (const ConversationRecord& rec : history.ActiveRecords()) {
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&rec)) {
      history_tools[tool->tool_call_id] = *tool;
    }
  }
  verify_tool_map(history_tools);

  // Verify ReadModel snapshot.
  std::unordered_map<std::string, ToolExecutionRecord> snap_tools;
  for (const pike::session::ReadRecord& rec : coordinator.Snapshot().records) {
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&rec.record)) {
      snap_tools[tool->tool_call_id] = *tool;
    }
  }
  verify_tool_map(snap_tools);
}

TEST_CASE(
    "PromptRun: truncated, UTF-16 BOM CRLF, and lossy non-UTF-8 reads persist "
    "next_read and encoding metadata in details_json") {
  pike::EventLoop loop;
  TempDir workspace;

  const std::string long_line =
      "LONGSECRET-" + std::string(60U, 'x') + "\nsecond-line\n";
  WriteFile(workspace.Path(), "long_line.txt", long_line);

  // UTF-16LE with BOM + CRLF lines.
  const std::string u16_ascii = "U16SECRET\r\nline2\r\nline3\r\n";
  std::string u16_bytes;
  u16_bytes.reserve(2U + u16_ascii.size() * 2U);
  u16_bytes.push_back(static_cast<char>(0xFFU));
  u16_bytes.push_back(static_cast<char>(0xFEU));
  for (const char ch : u16_ascii) {
    u16_bytes.push_back(ch);
    u16_bytes.push_back('\0');
  }
  WriteFile(workspace.Path(), "win_u16.txt", u16_bytes);

  // UTF-8 BOM + invalid Latin-1 byte (0xE9) + mixed CRLF/LF endings.
  std::string lossy_bytes =
      "\xEF\xBB\xBF"
      "LOSSYSECRET caf";
  lossy_bytes.push_back(static_cast<char>(0xE9U));
  lossy_bytes += "\r\nline-two\n";
  WriteFile(workspace.Path(), "lossy_mixed.txt", lossy_bytes);

  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  MockScript script;
  script.turns = {
      MockTurn{
          .events = {Call("rd_trunc", "read",
                          R"({"path":"long_line.txt","offset":1,"limit":1})"),
                     Call("rd_u16", "read",
                          R"({"path":"win_u16.txt","limit":2})"),
                     Call("rd_lossy", "read", R"({"path":"lossy_mixed.txt"})"),
                     StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "done"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-read-encoding-meta"};
  SessionCoordinator coordinator{loop, adapter, pipeline, history, {}};

  std::unordered_map<std::string, ToolExecutionRecord> patched_tools;
  [[maybe_unused]] auto sub =
      coordinator.Subscribe(0, [&](const ReadModelEvent& ev) {
        if (const auto* patch = std::get_if<ReadModelPatch>(&ev)) {
          if (const auto* tc =
                  std::get_if<pike::session::ToolCompleted>(&patch->payload)) {
            if (const auto* rec =
                    std::get_if<ToolExecutionRecord>(&tc->record)) {
              patched_tools[rec->tool_call_id] = *rec;
            }
          }
        }
      });

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"inspect encodings"})
              .has_value());

  auto verify_tools =
      [&](const std::unordered_map<std::string, ToolExecutionRecord>& tools) {
        REQUIRE(tools.contains("rd_trunc"));
        REQUIRE(tools.contains("rd_u16"));
        REQUIRE(tools.contains("rd_lossy"));

        {
          const ToolExecutionRecord& rec = tools.at("rd_trunc");
          CHECK(rec.success);
          CHECK(rec.details_json.find("LONGSECRET-") == std::string::npos);
          glz::generic_u64 det{};
          REQUIRE(!glz::read_json(det, rec.details_json));
          CHECK(det["page_stop"].get_string() == "line_limit_reached");
          CHECK(det["encoding"].get_string() == "utf-8");
          CHECK(det["line_endings"].get_string() == "lf");
          CHECK(det["bom"].get_boolean() == false);
          CHECK(det["lossy"].get_boolean() == false);
          REQUIRE(det.contains("next_read"));
          CHECK(det["next_read"]["path"].get_string() == "long_line.txt");
          CHECK(det["next_read"]["offset"].as<std::int64_t>() == 2);
          CHECK(det["next_read"]["limit"].as<std::uint64_t>() == 1U);
        }
        {
          const ToolExecutionRecord& rec = tools.at("rd_u16");
          CHECK(rec.success);
          CHECK(rec.details_json.find("U16SECRET") == std::string::npos);
          glz::generic_u64 det{};
          REQUIRE(!glz::read_json(det, rec.details_json));
          CHECK(det["page_stop"].get_string() == "line_limit_reached");
          CHECK(det["encoding"].get_string() == "utf-16le");
          CHECK(det["line_endings"].get_string() == "crlf");
          CHECK(det["bom"].get_boolean() == true);
          CHECK(det["lossy"].get_boolean() == false);
          REQUIRE(det.contains("next_read"));
          CHECK(det["next_read"]["path"].get_string() == "win_u16.txt");
          CHECK(det["next_read"]["offset"].as<std::int64_t>() == 3);
          CHECK(det["next_read"]["limit"].as<std::uint64_t>() == 2U);
        }
        {
          const ToolExecutionRecord& rec = tools.at("rd_lossy");
          CHECK(rec.success);
          CHECK(rec.content.find("\xEF\xBF\xBD") != std::string::npos);
          CHECK(rec.details_json.find("LOSSYSECRET") == std::string::npos);
          glz::generic_u64 det{};
          REQUIRE(!glz::read_json(det, rec.details_json));
          CHECK(det["page_stop"].get_string() == "end_of_file");
          CHECK(det["encoding"].get_string() == "utf-8");
          CHECK(det["line_endings"].get_string() == "mixed");
          CHECK(det["bom"].get_boolean() == true);
          CHECK(det["lossy"].get_boolean() == true);
          CHECK_FALSE(det.contains("next_read"));
        }
      };

  verify_tools(patched_tools);

  std::unordered_map<std::string, ToolExecutionRecord> history_tools;
  for (const ConversationRecord& rec : history.ActiveRecords()) {
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&rec)) {
      history_tools[tool->tool_call_id] = *tool;
    }
  }
  verify_tools(history_tools);
}

TEST_CASE(
    "PromptRun: ToolErrorPresentation omits Error prefix for tool-rendered "
    "bash failures while keeping it for framework errors") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events = {Call("sh_fail", "bash",
                               R"({"command":"echo oops; exit 3"})"),
                          Call("sh_bad", "bash", R"({"command":"   "})"),
                          StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "handled"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};
  ConversationHistory history{"s-bash-err-pres"};
  SessionCoordinator coordinator{
      loop, adapter, pipeline, history, {.model = "mock-model"}};

  REQUIRE(pike::test::SubmitPromptAndWait(loop, coordinator,
                                          SubmitPrompt{"run bash"})
              .has_value());

  std::unordered_map<std::string, ToolExecutionRecord> tools;
  for (const ConversationRecord& rec : history.ActiveRecords()) {
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&rec)) {
      tools[tool->tool_call_id] = *tool;
    }
  }
  REQUIRE(tools.contains("sh_fail"));
  REQUIRE(tools.contains("sh_bad"));

  // kToolRenderedBody: zero "Error[...]:" prefix; natural bottom-anchored text.
  const ToolExecutionRecord& fail = tools.at("sh_fail");
  CHECK(fail.success == false);
  CHECK(fail.content == "oops\nCommand exited with code 3");
  CHECK(fail.content.find("Error[") == std::string::npos);
  CHECK(fail.error_code == "SubprocessFailed");
  CHECK(fail.details_json.find("oops") == std::string::npos);
  glz::generic_u64 fail_det{};
  REQUIRE(!glz::read_json(fail_det, fail.details_json));
  CHECK_FALSE(fail_det.contains("output"));
  CHECK(fail_det["execution_stop"].get_string() == "exited");
  CHECK(fail_det["exit_code"].as<std::int64_t>() == 3);

  // kFrameworkPrefix: pre-spawn InvalidArgument still gets Error[...] prefix.
  const ToolExecutionRecord& bad = tools.at("sh_bad");
  CHECK(bad.success == false);
  CHECK(bad.content.starts_with("Error[InvalidArgument]: "));
  CHECK(bad.error_code == "InvalidArgument");
}
