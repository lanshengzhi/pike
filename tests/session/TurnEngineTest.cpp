#include <doctest/doctest.h>

#include <glaze/glaze.hpp>

#include <pike/ai/AnthropicAdapter.hpp>
#include <pike/ai/MockAdapter.hpp>
#include <pike/session/ConversationHistory.hpp>
#include <pike/session/TurnEngine.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <cstdlib>
#include <fcntl.h>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using pike::ai::FinishReason;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::MockTurn;
using pike::ai::ReasoningDelta;
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
using pike::ai::ThinkingSignature;
using pike::ai::ToolCall;
using pike::session::TurnEngine;

// RAII-owned unique temporary directory (mkdtemp + recursive removal).
class TempDir {
 public:
  TempDir() {
    char tmpl[] = "/tmp/pike-turn-test-XXXXXX";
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

void WriteFile(const std::string& dir, std::string_view name, std::string_view content) {
  const std::string path = dir + "/" + std::string{name};
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  REQUIRE(fd >= 0);
  std::size_t written = 0;
  while (written < content.size()) {
    const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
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
  return ToolCall{.index = 0, .id = std::move(id), .name = std::move(name),
                  .arguments = std::move(arguments)};
}

}  // namespace

TEST_CASE("TurnEngine: multi-turn loop reads, edits, and verifies a workspace file") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path(), "note.txt", "hello pike\n");
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events =
                   {TextDelta{.text = "Reading the note. "},
                    Call("c_read", "read_file", R"({"path":"note.txt"})"),
                    // An invalid batch-mate must not abort the turn.
                    Call("c_bogus", "frobnicate", "{}"),
                    StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events =
                   {TextDelta{.text = "Fixing the typo. "},
                    Call("c_edit", "edit_file",
                         R"({"path":"note.txt","old_text":"hello pike","new_text":"hello world"})"),
                    StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events =
                   {TextDelta{.text = "Verifying. "},
                    Call("c_verify", "bash", R"({"command":"grep -q 'hello world' note.txt"})"),
                    StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "All done."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  TurnEngine engine{loop, adapter, pipeline,
                    {.system_prompt = "system", .model = "mock-model"}};
  const auto result = engine.Run("please fix the note");

  REQUIRE(result.has_value());
  CHECK(result->turns == 4);
  CHECK(result->assistant_text == "All done.");
  CHECK(ReadFileText(workspace.Path(), "note.txt") == "hello world\n");

  // Transcript: user, then (assistant + tool messages) per tool turn, then
  // the final assistant answer.
  using pike::ai::MessageRole;
  const auto& transcript = result->transcript;
  REQUIRE(transcript.size() == 9);
  CHECK(transcript[0].role == MessageRole::kUser);
  CHECK(transcript[0].content == "please fix the note");
  CHECK(transcript[1].role == MessageRole::kAssistant);
  CHECK(transcript[1].content == "Reading the note. ");
  REQUIRE(transcript[1].tool_calls.size() == 2);
  CHECK(transcript[1].tool_calls[0].name == "read_file");
  CHECK(transcript[2].role == MessageRole::kTool);
  CHECK(transcript[2].tool_call_id == "c_read");
  CHECK(transcript[2].content == "hello pike\n");
  CHECK(transcript[3].role == MessageRole::kTool);
  CHECK(transcript[3].tool_call_id == "c_bogus");
  CHECK(transcript[3].content.find("Error[ToolValidationFailed]") != std::string::npos);
  CHECK(transcript[3].content.find("unknown tool") != std::string::npos);

  // Every subsequent request carried the full transcript and the tool catalog.
  REQUIRE(adapter.Requests().size() == 4);
  for (const auto& request : adapter.Requests()) {
    CHECK(request.model == "mock-model");
    CHECK(request.system == "system");
    CHECK(request.tools.size() == 5);
  }
  REQUIRE(adapter.Requests()[1].messages.size() == 4);
  CHECK(adapter.Requests()[1].messages[2].content == "hello pike\n");
  CHECK(adapter.Requests()[1].messages[3].content.find("unknown tool") !=
        std::string::npos);
}

TEST_CASE("TurnEngine: codemode is advertised and can call workspace tools mid-run") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path(), "greeting.txt", "alpha\n");
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events =
                   {Call("c_codemode", "codemode",
                         R"({"script":"const text = await tools.read_file({ path: 'greeting.txt' }); return text.trim().toUpperCase();"})"),
                    StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "Sandbox result received."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  TurnEngine engine{loop, adapter, pipeline, {}};
  const auto result = engine.Run("run codemode");

  REQUIRE(result.has_value());
  CHECK(result->turns == 2);
  REQUIRE(adapter.Requests().size() == 2);
  const auto& schemas = adapter.Requests()[0].tools;
  REQUIRE(schemas.size() == 5);
  bool saw_codemode = false;
  for (const auto& schema : schemas) {
    saw_codemode = saw_codemode || schema.name == "codemode";
  }
  CHECK(saw_codemode);

  using pike::ai::MessageRole;
  REQUIRE(result->transcript.size() == 4);
  CHECK(result->transcript[2].role == MessageRole::kTool);
  CHECK(result->transcript[2].tool_call_id == "c_codemode");
  CHECK(result->transcript[2].content == "ALPHA");
}

TEST_CASE("TurnEngine: tool failures are fed back without aborting the run") {
  pike::EventLoop loop;
  TempDir workspace;
  WriteFile(workspace.Path(), "doc.txt", "stable\n");
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events =
                   {Call("c_edit", "edit_file",
                         R"({"path":"doc.txt","old_text":"not-there","new_text":"x"})"),
                    StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "recovered"},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  TurnEngine engine{loop, adapter, pipeline, {}};
  const auto result = engine.Run("try an edit");

  REQUIRE(result.has_value());
  CHECK(result->turns == 2);
  using pike::ai::MessageRole;
  REQUIRE(result->transcript.size() == 4);
  CHECK(result->transcript[1].tool_calls.size() == 1);
  CHECK(result->transcript[2].role == MessageRole::kTool);
  CHECK(result->transcript[2].content.find("Error[ToolExecutionFailed]") !=
        std::string::npos);
  CHECK(result->transcript[2].content.find("matched 0 locations") != std::string::npos);
  // The failed edit left the file alone.
  CHECK(ReadFileText(workspace.Path(), "doc.txt") == "stable\n");
}

TEST_CASE("TurnEngine: a single-turn answer completes without tools") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  MockScript script;
  script.events = {TextDelta{.text = "plain answer"},
                   StreamFinished{.reason = FinishReason::kStop}};
  MockAdapter adapter{std::move(script)};

  TurnEngine engine{loop, adapter, pipeline, {}};
  const auto result = engine.Run("hi");

  REQUIRE(result.has_value());
  CHECK(result->turns == 1);
  CHECK(result->assistant_text == "plain answer");
  CHECK(result->transcript.size() == 2);
}

TEST_CASE("TurnEngine: adapter stream errors propagate as terminal failures") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  MockTurn failing;
  failing.events = {TextDelta{.text = "partial "}};
  failing.terminal_error = pike::MakeError(pike::ErrorCode::kRateLimited, "slow down");
  MockScript script;
  script.turns = {std::move(failing)};
  MockAdapter adapter{std::move(script)};

  TurnEngine engine{loop, adapter, pipeline, {}};
  const auto result = engine.Run("go");

  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kRateLimited);
  CHECK(result.error().partial_output_emitted == true);
}

TEST_CASE("TurnEngine: exceeding max_turns fails deterministically") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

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

  TurnEngine engine{loop, adapter, pipeline, {.max_turns = 2}};
  const auto result = engine.Run("loop forever");

  REQUIRE(!result.has_value());
  CHECK(result.error().code == pike::ErrorCode::kInternal);
  CHECK(result.error().message.find("max_turns") != std::string::npos);
}

TEST_CASE("TurnEngine: the observer sees streamed text deltas in order") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  MockScript script;
  script.events = {TextDelta{.text = "a"}, TextDelta{.text = "b"},
                   StreamFinished{.reason = FinishReason::kStop}};
  MockAdapter adapter{std::move(script)};

  TurnEngine engine{loop, adapter, pipeline, {}};
  std::string observed;
  const auto result = engine.Run("hi", [&observed](const StreamEvent& event) {
    if (const auto* delta = std::get_if<TextDelta>(&event)) {
      observed += delta->text;
    }
  });

  REQUIRE(result.has_value());
  CHECK(observed == "ab");
}

TEST_CASE("TurnEngine: extended-thinking tool history retains signature for Anthropic replay") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  MockScript script;
  script.turns = {
      MockTurn{.events =
                   {ReasoningDelta{.text = "Let me check. "},
                    ThinkingSignature{.signature = "SigMock123"},
                    TextDelta{.text = "Checking. "},
                    Call("toolu_01Mock", "bash", R"({"command":"true"})"),
                    StreamFinished{.reason = FinishReason::kToolCalls}}},
      MockTurn{.events = {TextDelta{.text = "Done."},
                          StreamFinished{.reason = FinishReason::kStop}}},
  };
  MockAdapter adapter{std::move(script)};

  TurnEngine engine{loop, adapter, pipeline,
                    {.model = "claude-mock-1"}};
  const auto result = engine.Run("check the workspace");

  REQUIRE(result.has_value());
  REQUIRE(result->transcript.size() == 4);

  const auto& assistant = result->transcript[1];
  REQUIRE(assistant.blocks.size() == 3);
  const auto* thinking = std::get_if<pike::ai::ThinkingBlock>(&assistant.blocks[0]);
  REQUIRE(thinking != nullptr);
  CHECK(thinking->thinking == "Let me check. ");
  CHECK(thinking->signature == "SigMock123");
  const auto* text = std::get_if<pike::ai::TextBlock>(&assistant.blocks[1]);
  REQUIRE(text != nullptr);
  CHECK(text->text == "Checking. ");
  const auto* tool_use = std::get_if<pike::ai::ToolUseBlock>(&assistant.blocks[2]);
  REQUIRE(tool_use != nullptr);
  CHECK(tool_use->id == "toolu_01Mock");
  CHECK(tool_use->name == "bash");
  CHECK(tool_use->input_json == R"({"command":"true"})");

  const auto& tool_result = result->transcript[2];
  CHECK(tool_result.tool_use_id == "toolu_01Mock");
  CHECK(tool_result.tool_call_id == "toolu_01Mock");

  // The next Anthropic request replays the signed thinking block verbatim and
  // answers the tool_use with a tool_result block in the same round trip.
  REQUIRE(adapter.Requests().size() == 2);
  const auto payload = pike::ai::SerializeAnthropicRequest(adapter.Requests()[1]);
  REQUIRE(payload.has_value());
  glz::generic wire{};
  REQUIRE(!static_cast<bool>(glz::read_json(wire, *payload)));
  const auto& messages = wire["messages"].get_array();
  REQUIRE(messages.size() == 3);
  const auto& wire_blocks = messages[1]["content"].get_array();
  REQUIRE(wire_blocks.size() == 3);
  CHECK(wire_blocks[0]["type"].get_string() == "thinking");
  CHECK(wire_blocks[0]["thinking"].get_string() == "Let me check. ");
  CHECK(wire_blocks[0]["signature"].get_string() == "SigMock123");
  CHECK(wire_blocks[1]["type"].get_string() == "text");
  CHECK(wire_blocks[1]["text"].get_string() == "Checking. ");
  CHECK(wire_blocks[2]["type"].get_string() == "tool_use");
  CHECK(wire_blocks[2]["id"].get_string() == "toolu_01Mock");
  CHECK(wire_blocks[2]["name"].get_string() == "bash");
  const auto& wire_result = messages[2]["content"].get_array();
  REQUIRE(wire_result.size() == 1);
  CHECK(wire_result[0]["type"].get_string() == "tool_result");
  CHECK(wire_result[0]["tool_use_id"].get_string() == "toolu_01Mock");
}

TEST_CASE("TurnEngine: structural history runs compile only the active branch lineage") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  pike::session::ConversationHistory history{"s-structural"};
  REQUIRE(history.Append(pike::session::UserPromptRecord{.text = "root"})
              .has_value());
  const std::string root_id{history.active_cursor()};
  REQUIRE(history.Append(
                     pike::session::AssistantTurnRecord{.text = "abandoned"})
              .has_value());
  REQUIRE(history.Fork(root_id).has_value());

  MockScript script;
  script.events = {TextDelta{.text = "branch answer"},
                   StreamFinished{.reason = FinishReason::kStop}};
  MockAdapter adapter{std::move(script)};

  TurnEngine engine{loop, adapter, pipeline, {}};
  const auto result = engine.RunWithHistory(history, "branch prompt");
  REQUIRE(result.has_value());
  CHECK(history.ActiveRecords().size() == 1);

  REQUIRE(adapter.Requests().size() == 1);
  const auto& messages = adapter.Requests()[0].messages;
  REQUIRE(messages.size() == 2);
  CHECK(messages[0].content == "root");
  CHECK(messages[1].content == "branch prompt");
  for (const auto& message : messages) {
    CHECK(message.content != "abandoned");
  }
}

TEST_CASE("TurnEngine: steering is injected after the whole tool batch, before the next request") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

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

  // Every intake poll records the delivery class it asked for and how many
  // model requests had already been issued, so the boundary protocol itself is
  // pinned by the test.
  std::vector<std::pair<pike::session::PromptDelivery, std::size_t>> asks;
  int steer_available = 1;
  TurnEngine engine{
      loop, adapter, pipeline,
      {.model = "mock-model",
       .prompt_intake =
           [&](pike::session::PromptDelivery delivery)
           -> std::optional<pike::session::QueuedPrompt> {
         asks.emplace_back(delivery, adapter.Requests().size());
         if (delivery != pike::session::PromptDelivery::kSteer ||
             steer_available == 0) {
           return std::nullopt;
         }
         --steer_available;
         return pike::session::QueuedPrompt{
             .id = 7,
             .delivery = pike::session::PromptDelivery::kSteer,
             .text = "also check the logs",
         };
       }}};

  const auto result = engine.Run("go");

  REQUIRE(result.has_value());
  CHECK(result->turns == 2);
  REQUIRE(result->injected.size() == 1);
  CHECK(result->injected[0].text == "also check the logs");
  CHECK(result->injected[0].delivery == pike::session::PromptDelivery::kSteer);
  CHECK(result->injected[0].turn == 2);
  CHECK(asks == std::vector<std::pair<pike::session::PromptDelivery,
                                      std::size_t>>{
                    {pike::session::PromptDelivery::kSteer, 1},
                    {pike::session::PromptDelivery::kSteer, 2},
                    {pike::session::PromptDelivery::kFollowUp, 2},
                });

  // The steered request carries both tool results and then the user message:
  // steering lands after all tool calls of the turn, never in the middle.
  REQUIRE(adapter.Requests().size() == 2);
  using pike::ai::MessageRole;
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
  REQUIRE(result->new_records.size() == 6);
  const auto* injected_record =
      std::get_if<pike::session::UserPromptRecord>(&result->new_records[4]);
  REQUIRE(injected_record != nullptr);
  CHECK(injected_record->text == "also check the logs");
  CHECK(std::holds_alternative<pike::session::ToolExecutionRecord>(
      result->new_records[3]));
  CHECK(std::get<pike::session::AssistantTurnRecord>(result->new_records[5])
            .text == "Done.");
}

TEST_CASE("TurnEngine: a follow-up is injected only when the run would settle") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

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

  int follow_ups = 1;
  TurnEngine engine{
      loop, adapter, pipeline,
      {.model = "mock-model",
       .prompt_intake =
           [&](pike::session::PromptDelivery delivery)
           -> std::optional<pike::session::QueuedPrompt> {
         if (delivery != pike::session::PromptDelivery::kFollowUp ||
             follow_ups == 0) {
           return std::nullopt;
         }
         --follow_ups;
         return pike::session::QueuedPrompt{
             .id = 1,
             .delivery = pike::session::PromptDelivery::kFollowUp,
             .text = "and then write the summary",
         };
       }}};

  const auto result = engine.Run("check the build");

  REQUIRE(result.has_value());
  // Three model requests: the follow-up only joins after the model answered
  // without tool calls, never at the tool-call boundary.
  CHECK(result->turns == 3);
  REQUIRE(result->injected.size() == 1);
  CHECK(result->injected[0].delivery ==
        pike::session::PromptDelivery::kFollowUp);
  CHECK(result->injected[0].turn == 3);

  REQUIRE(adapter.Requests().size() == 3);
  CHECK(adapter.Requests()[1].messages.size() == 3);
  const auto& settled_request = adapter.Requests()[2].messages;
  REQUIRE(settled_request.size() == 5);
  CHECK(settled_request.back().content == "and then write the summary");
  CHECK(result->assistant_text == "Second answer.");
}

TEST_CASE("TurnEngine: one queued message is delivered per boundary, steering before follow-up") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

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

  std::vector<std::string> steering{"steer-1", "steer-2"};
  std::vector<std::string> follow_ups{"follow-1"};
  TurnEngine engine{
      loop, adapter, pipeline,
      {.model = "mock-model",
       .prompt_intake =
           [&](pike::session::PromptDelivery delivery)
           -> std::optional<pike::session::QueuedPrompt> {
         std::vector<std::string>& source =
             delivery == pike::session::PromptDelivery::kSteer ? steering
                                                               : follow_ups;
         pike::session::QueuedPrompt queued{
             .delivery = delivery,
         };
         if (source.empty()) {
           return std::nullopt;
         }
         queued.text = source.front();
         source.erase(source.begin());
         return queued;
       }}};

  const auto result = engine.Run("go");

  REQUIRE(result.has_value());
  CHECK(result->turns == 4);
  REQUIRE(result->injected.size() == 3);
  CHECK(result->injected[0].text == "steer-1");
  CHECK(result->injected[1].text == "steer-2");
  CHECK(result->injected[2].text == "follow-1");
  CHECK(result->injected[2].delivery ==
        pike::session::PromptDelivery::kFollowUp);
  CHECK(result->injected[2].turn == 4);
  CHECK(steering.empty());
  CHECK(follow_ups.empty());

  REQUIRE(adapter.Requests().size() == 4);
  CHECK(adapter.Requests()[1].messages.back().content == "steer-1");
  CHECK(adapter.Requests()[2].messages.back().content == "steer-2");
  CHECK(adapter.Requests()[3].messages.back().content == "follow-1");
}

TEST_CASE("TurnEngine: no turn bound is imposed by default, so long tool chains complete") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::tools::ToolPipeline pipeline{
      loop, {.workspace_root = workspace.Path()}};

  constexpr std::size_t kToolTurns = 40;
  MockScript script;
  for (std::size_t i = 0; i < kToolTurns; ++i) {
    script.turns.push_back(MockTurn{
        .events = {Call("c" + std::to_string(i), "bash", R"({"command":"true"})"),
                   StreamFinished{.reason = FinishReason::kToolCalls}}});
  }
  script.turns.push_back(MockTurn{
      .events = {TextDelta{.text = "chain complete"},
                 StreamFinished{.reason = FinishReason::kStop}}});
  MockAdapter adapter{std::move(script)};

  TurnEngine engine{loop, adapter, pipeline, {}};
  const auto result = engine.Run("walk a long tool chain");

  REQUIRE(result.has_value());
  CHECK(result->turns == kToolTurns + 1);
  CHECK(result->assistant_text == "chain complete");
  CHECK(result->injected.empty());
}
