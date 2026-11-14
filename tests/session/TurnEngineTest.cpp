#include <doctest/doctest.h>

#include <pike/ai/MockAdapter.hpp>
#include <pike/session/TurnEngine.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <cstdlib>
#include <fcntl.h>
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
using pike::ai::StreamEvent;
using pike::ai::StreamFinished;
using pike::ai::TextDelta;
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
    CHECK(request.tools.size() == 4);
  }
  REQUIRE(adapter.Requests()[1].messages.size() == 4);
  CHECK(adapter.Requests()[1].messages[2].content == "hello pike\n");
  CHECK(adapter.Requests()[1].messages[3].content.find("unknown tool") !=
        std::string::npos);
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
