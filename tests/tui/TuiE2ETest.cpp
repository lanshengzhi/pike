#include <doctest/doctest.h>

#include "PtyHarness.hpp"
#include "PikeE2ERunner.hpp"

#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using pike::test::PtyProcess;
using pike::test::RunPike;
using pike::test::RunResult;

namespace {

class TempDir {
 public:
  explicit TempDir(const char* tmpl) {
    std::vector<char> buffer(tmpl, tmpl + std::strlen(tmpl) + 1);
    if (::mkdtemp(buffer.data()) != nullptr) {
      path_ = buffer.data();
    }
  }
  ~TempDir() {
    if (!path_.empty()) {
      const std::string command = "rm -rf '" + path_ + "'";
      (void)std::system(command.c_str());
    }
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  [[nodiscard]] const std::string& Path() const { return path_; }

 private:
  std::string path_{};
};

void WriteFile(const std::string& path, const std::string& content) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  REQUIRE(file != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), file) ==
          content.size());
  REQUIRE(std::fclose(file) == 0);
}

std::string JsonEscape(std::string_view value) {
  std::string out;
  for (const char c : value) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      default:
        out += c;
    }
  }
  return out;
}

struct ScriptedToolCall {
  std::string id{};
  std::string name{};
  std::string arguments{};
};

std::string MakeTurnSse(const std::string& text,
                        const std::vector<ScriptedToolCall>& calls,
                        const std::string& finish_reason) {
  std::string sse =
      "data: {\"id\":\"chatcmpl-tui\",\"object\":\"chat.completion.chunk\","
      "\"created\":1737000000,\"model\":\"mock-model\",\"choices\":[{\"index\":"
      "0,"
      "\"delta\":{\"role\":\"assistant\",\"content\":null},\"finish_reason\":"
      "null}]}\n\n";
  if (!text.empty()) {
    sse +=
        "data: "
        "{\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"content\":\"" +
        JsonEscape(text) + "\"},\"finish_reason\":null}]}\n\n";
  }
  for (std::size_t i = 0; i < calls.size(); ++i) {
    const ScriptedToolCall& call = calls[i];
    sse +=
        "data: "
        "{\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{\"tool_"
        "calls\":[{" +
        std::string{"\"index\":"} + std::to_string(i) + ",\"id\":\"" + call.id +
        "\",\"type\":\"function\",\"function\":{\"name\":\"" + call.name +
        "\",\"arguments\":\"" + JsonEscape(call.arguments) +
        "\"}}]},\"finish_reason\":null}]}\n\n";
  }
  sse += "data: [DONE]\n\n";
  sse +=
      "data: "
      "{\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{},"
      "\"finish_reason\":\"" +
      finish_reason + "\"}]}\n\n";
  return sse;
}

std::vector<std::string> TuiEnv(const TempDir& config_dir,
                                std::string_view workspace = {}) {
  return {
      "PIKE_PROVIDER=mock",
      "TERM=xterm-256color",
      "PATH=/usr/local/bin:/usr/bin:/bin",
      "HOME=/tmp",
      "PIKE_AGENT_DIR=" + config_dir.Path(),
      "PIKE_WORKSPACE=" +
          (workspace.empty() ? config_dir.Path() : std::string{workspace}),
  };
}

constexpr const char* kNoAltScreen = "\x1b[?1049h";

}  // namespace

TEST_CASE(
    "TUI E2E: a PTY launches the main-screen UI and restores the terminal") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());

  CHECK(process->WaitFor("pike", 5000));
  CHECK(process->WaitFor("idle", 5000));
  CHECK(process->Write("\x04"));  // Ctrl+D on the empty editor.
  CHECK(process->WaitExit(5000));

  CHECK(process->exit_code() == 0);
  CHECK(process->output().find(kNoAltScreen) == std::string::npos);
  CHECK(process->output().find("\x1b[?25h") != std::string::npos);
  CHECK(process->output().find("\x1b[0m") != std::string::npos);
}

TEST_CASE(
    "TUI E2E: multi-turn prompts commit prompt and assistant blocks once") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("first turn\r"));
  CHECK(process->WaitForCount("you> ", 1, 5000));
  CHECK(process->WaitForCount("assistant> ", 1, 5000));
  CHECK(process->WaitForCount("idle", 2, 5000));

  CHECK(process->Write("second turn\r"));
  CHECK(process->WaitForCount("you> ", 2, 5000));
  CHECK(process->WaitForCount("assistant> ", 2, 5000));
  CHECK(process->WaitForCount("idle", 3, 5000));

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
  CHECK(process->output().find(kNoAltScreen) == std::string::npos);
}

TEST_CASE("TUI E2E: live tool cards render tail previews into scrollback") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-tui-script-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!script_dir.Path().empty());
  WriteFile(workspace.Path() + "/note.txt", "hello from the tool\n");
  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse("Reading the note.",
                  {ScriptedToolCall{.id = "call_read",
                                    .name = "read",
                                    .arguments = R"({"path":"note.txt"})"}},
                  "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("Tool result received.", {}, "stop"));

  std::vector<std::string> env = TuiEnv(config, workspace.Path());
  env.push_back("PIKE_MOCK_SSE_DIR=" + script_dir.Path());
  auto process = PtyProcess::Spawn({}, env, workspace.Path());
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("read the note\r"));
  CHECK(process->WaitFor("tool> read", 5000));
  CHECK(process->WaitFor("hello from the tool", 5000));
  CHECK(process->WaitFor("Tool result received.", 5000));
  CHECK(process->WaitForCount("idle", 2, 5000));

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: slash commands and !bash dispatch without blocking the reactor") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("/model\r"));
  CHECK(process->WaitFor("Select model", 5000));
  CHECK(process->Write("\x1b"));
  CHECK(process->WaitFor("model=mock", 5000));

  CHECK(process->Write("/resume\r"));
  CHECK(process->WaitFor("Select session", 5000));
  CHECK(process->WaitFor("+ new session", 5000));
  CHECK(process->Write("\x1b"));

  CHECK(process->Write("/session\r"));
  CHECK(process->WaitFor("session ", 5000));

  // An empty session has no record to replace: the command reports the clear
  // boundary error instead of inventing a summary.
  CHECK(process->Write("/compact\r"));
  CHECK(process->WaitFor("cannot compact an empty conversation", 5000));

  CHECK(process->Write("/new\r"));
  CHECK(process->WaitFor("new session", 5000));

  CHECK(process->Write("!echo shell-output\r"));
  CHECK(process->WaitForCount("shell> ", 1, 5000));
  CHECK(process->WaitFor("echo shell-output", 5000));
  CHECK(process->WaitForCount("shell-output", 2, 5000));

  CHECK(process->Write("/exit\r"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: Enter steers and Alt+Enter queues follow-up work") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-tui-script-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!script_dir.Path().empty());
  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse("running tools",
                  {ScriptedToolCall{.id = "call_wait",
                                    .name = "bash",
                                    .arguments = R"({"command":"sleep 1"})"}},
                  "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("steered answer", {}, "stop"));
  WriteFile(script_dir.Path() + "/turn-2.sse",
            MakeTurnSse("follow-up answer", {}, "stop"));

  std::vector<std::string> env = TuiEnv(config, workspace.Path());
  env.push_back("PIKE_MOCK_SSE_DIR=" + script_dir.Path());
  auto process = PtyProcess::Spawn({}, env, workspace.Path());
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("start the task\r"));
  CHECK(process->WaitFor("tool bash", 5000));
  CHECK(process->Write("steer now\r"));
  CHECK(process->WaitFor("steering queued", 5000));
  CHECK(process->Write("follow later\x1b[13;3u"));
  CHECK(process->WaitFor("follow-up queued", 5000));
  CHECK(process->WaitFor("steered answer", 5000));
  CHECK(process->WaitFor("follow-up answer", 5000));
  CHECK(process->WaitFor("ready", 5000));
  CHECK(process->output().find("a run is active") == std::string::npos);
  CHECK(process->output().find("not available in this build") ==
        std::string::npos);

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: Escape interrupts an in-flight tool run") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-tui-script-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!script_dir.Path().empty());
  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse("",
                  {ScriptedToolCall{.id = "call_slow",
                                    .name = "bash",
                                    .arguments = R"({"command":"sleep 10"})"}},
                  "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("should not arrive", {}, "stop"));

  std::vector<std::string> env = TuiEnv(config, workspace.Path());
  env.push_back("PIKE_MOCK_SSE_DIR=" + script_dir.Path());
  auto process = PtyProcess::Spawn({}, env, workspace.Path());
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("run the slow tool\r"));
  CHECK(process->WaitFor("sleep 10", 5000));
  CHECK(process->Write("\x1b"));  // Escape interrupts the active Prompt Run.
  CHECK(process->WaitFor("stopping", 5000));
  // The aborted run renders as its own dim line with the preserved detail,
  // never as an Error[..] failure status (ADR-0007).
  CHECK(process->WaitFor("aborted> ", 5000));
  CHECK(process->WaitForCount("idle", 2, 5000));
  CHECK(process->output().find("error> ") == std::string::npos);

  // The interrupted prompt is restored into the editor; clear it, then exit.
  CHECK(process->Write("\x15\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: a failed run still commits its finalized prompt and error") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  std::vector<std::string> env = TuiEnv(config);
  env.push_back("PIKE_MOCK_ERROR=RateLimited:mock rate limit");
  env.push_back("PIKE_RECOVERY_MAX_RETRIES=0");
  auto process = PtyProcess::Spawn({}, env);
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("please fail\r"));
  CHECK(process->WaitForCount("you> ", 1, 5000));
  CHECK(process->WaitFor("error> ", 5000));
  CHECK(process->WaitForCount("idle", 2, 5000));

  CHECK(process->Write("\x15\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: --session restores committed history into scrollback") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir data{"/tmp/pike-tui-data-XXXXXX"};
  const std::string session_dir = data.Path() + "/sessions";
  std::vector<std::string> base_env = TuiEnv(config);
  base_env.push_back("PIKE_SESSION_DIR=" + session_dir);

  const RunResult printed = RunPike({"--print", "remember this"}, base_env);
  REQUIRE(printed.exit_code == 0);

  const RunResult sessions = RunPike({"sessions"}, base_env);
  REQUIRE(sessions.exit_code == 0);
  const std::size_t header_end = sessions.stdout_text.find('\n');
  REQUIRE(header_end != std::string::npos);
  const std::string first_row = sessions.stdout_text.substr(header_end + 1);
  const std::size_t id_end = first_row.find(' ');
  REQUIRE(id_end != std::string::npos);
  const std::string session_id = first_row.substr(0, id_end);
  REQUIRE(!session_id.empty());

  auto process = PtyProcess::Spawn({"--session", session_id}, base_env);
  REQUIRE(process.has_value());
  CHECK(process->WaitFor("you> ", 5000));
  CHECK(process->WaitFor("assistant> ", 5000));
  CHECK(process->WaitFor("Hello from the pike mock adapter.", 5000));

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: -r / --resume opens the interactive session picker") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir data{"/tmp/pike-tui-data-XXXXXX"};
  const std::string session_dir = data.Path() + "/sessions";
  std::vector<std::string> base_env = TuiEnv(config);
  base_env.push_back("PIKE_SESSION_DIR=" + session_dir);

  const RunResult printed = RunPike({"--print", "picker target"}, base_env);
  REQUIRE(printed.exit_code == 0);

  auto process = PtyProcess::Spawn({"-r"}, base_env);
  REQUIRE(process.has_value());
  CHECK(process->WaitFor("Select session", 5000));
  CHECK(process->WaitFor("picker target", 5000));
  CHECK(process->Write("\x1b"));  // Dismiss picker.
  CHECK(process->Write("\x04"));  // Exit cleanly.
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: Ctrl+J and Shift+Enter insert newlines and Enter submits once") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  // Ctrl+J (0x0A) inserts a line break instead of submitting.
  CHECK(process->Write("line one\nline two"));
  CHECK_FALSE(process->WaitForCount("you> ", 1, 300));
  // Shift+Enter as a Kitty CSI-u sequence does the same.
  CHECK(process->Write("\x1b[13;2uline three"));
  CHECK(process->Write("\r"));
  CHECK(process->WaitForCount("you> ", 1, 5000));
  CHECK(process->WaitForCount("assistant> ", 1, 5000));
  CHECK(process->WaitFor("ready", 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: UTF-8 prompts survive editing and commit intact") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("h\xC3\xA9llo \xE4\xB8\x96\xE7\x95\x8C\r"));
  CHECK(process->WaitForCount("you> ", 1, 5000));
  CHECK(process->WaitForCount("assistant> ", 1, 5000));
  CHECK(process->output().find("\xE4\xB8\x96\xE7\x95\x8C") !=
        std::string::npos);
  CHECK(process->WaitFor("ready", 5000));

  // One Backspace removes a whole three-byte glyph, never a partial one.
  CHECK(process->Write("\xE4\xB8\x96\xE7\x95\x8C\x7f\xE5\xA5\xBD\r"));
  CHECK(process->WaitForCount("you> ", 2, 5000));
  CHECK(process->output().find("\xE4\xB8\x96\xE5\xA5\xBD") !=
        std::string::npos);
  CHECK(process->WaitFor("ready", 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: Up recalls history and Down restores the draft") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("alpha prompt\r"));
  CHECK(process->WaitForCount("you> ", 1, 5000));
  CHECK(process->WaitForCount("assistant> ", 1, 5000));
  CHECK(process->WaitFor("ready", 5000));

  // A draft survives a round trip through history.
  CHECK(process->Write("draft-marker"));
  CHECK(process->Write("\x1b[A"));  // Up: recall the previous prompt.
  CHECK(process->Write("\x1b[B"));  // Down: back to the saved draft.
  CHECK(process->Write("\r"));
  CHECK(process->WaitForCount("you> ", 2, 5000));
  CHECK(process->WaitForCount("assistant> ", 2, 5000));
  CHECK(process->output().find("draft-marker") != std::string::npos);
  CHECK(process->WaitFor("ready", 5000));

  // Two Ups reach the oldest entry, which is then submitted again.
  CHECK(process->Write("\x1b[A\x1b[A\r"));
  CHECK(process->WaitForCount("you> ", 3, 5000));
  CHECK(process->WaitForCount("assistant> ", 3, 5000));
  CHECK(process->WaitFor("ready", 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: slash and @path completion accept with Enter without "
    "submitting") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  WriteFile(workspace.Path() + "/note.txt", "hello from the completion file\n");

  std::vector<std::string> env = TuiEnv(config, workspace.Path());
  auto process = PtyProcess::Spawn({}, env, workspace.Path());
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  // Typing '/' opens the command list; typing narrows it.
  CHECK(process->Write("/"));
  CHECK(process->WaitFor("commands", 5000));
  CHECK(process->Write("mo"));
  CHECK(process->WaitFor("/model", 5000));

  // Enter accepts the completion and must not submit the prompt.
  CHECK(process->Write("\r"));
  CHECK_FALSE(process->WaitForCount("you> ", 1, 300));
  // A second Enter submits the completed command.
  CHECK(process->Write("\r"));
  CHECK(process->WaitFor("Select model", 5000));
  CHECK(process->Write("\x1b"));
  CHECK(process->WaitFor("model=mock", 5000));
  CHECK(process->Write("\x15"));  // Clear the completed command.

  // @path completion lists workspace files and completes without submitting.
  CHECK(process->Write("read @not"));
  CHECK(process->WaitFor("paths", 5000));
  CHECK(process->WaitFor("note.txt", 5000));
  CHECK(process->Write("\r"));
  CHECK_FALSE(process->WaitForCount("you> ", 1, 300));
  CHECK(process->Write("\r"));
  CHECK(process->WaitForCount("you> ", 1, 5000));
  CHECK(process->WaitForCount("assistant> ", 1, 5000));
  CHECK(process->WaitFor("ready", 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: resize keeps the caret line visible in a long prompt") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config), {}, 100, 30);
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  // Ten visual lines exceed the editor window, so it scrolls with the caret.
  for (int i = 1; i <= 9; ++i) {
    CHECK(process->Write("line-" + std::to_string(i) + "\n"));
  }
  CHECK(process->Write("tail-marker"));
  CHECK(process->WaitFor("tail-marker", 5000));

  std::size_t frames = 0;
  for (std::size_t at = process->output().find("\x1b[?2026h");
       at != std::string::npos;
       at = process->output().find("\x1b[?2026h", at + 1)) {
    ++frames;
  }
  const std::size_t before = process->output().size();
  REQUIRE(process->Resize(70, 14));
  // A width change first erases the active region and then repaints it, so
  // two synchronized frames follow the resize.
  CHECK(process->WaitForCount("\x1b[?2026h", frames + 2, 3000));

  // The frame drawn after the resize still shows the caret line.
  const std::string fresh = process->output().substr(before);
  CHECK(fresh.find("tail-marker") != std::string::npos);
  CHECK(fresh.find("\x1b[?25h") != std::string::npos);

  // The whole multi-line prompt is still submitted as one prompt.
  CHECK(process->Write("\r"));
  CHECK(process->WaitForCount("you> ", 1, 5000));
  CHECK(process->WaitForCount("assistant> ", 1, 5000));
  CHECK(process->WaitFor("ready", 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: a non-TTY default invocation keeps the print/help surface") {
  const RunResult result = RunPike({}, {"PIKE_PROVIDER=mock"});
  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text.find("Usage:") != std::string::npos);
  CHECK(result.stdout_text.find("\x1b[?2026h") == std::string::npos);
}

TEST_CASE(
    "TUI E2E: interactive startup Project Trust prompt unlocks .pike "
    "resources") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  REQUIRE(!config.Path().empty());
  REQUIRE(!workspace.Path().empty());
  REQUIRE(std::system(("mkdir -p '" + workspace.Path() + "/.pike'").c_str()) ==
          0);
  WriteFile(workspace.Path() + "/.pike/settings.json",
            R"({"defaultThinkingLevel":"medium"})");

  auto process =
      PtyProcess::Spawn({}, TuiEnv(config, workspace.Path()), workspace.Path());
  REQUIRE(process.has_value());

  // Startup prompts interactively on TTY when untrusted .pike resources exist.
  REQUIRE(process->WaitFor("Trust this project?", 5000));
  CHECK(process->Write("1\r"));
  REQUIRE(process->WaitFor("idle", 5000));

  // /trust with no args opens the selector overlay showing "(trusted)".
  CHECK(process->Write("/trust\r"));
  CHECK(process->WaitFor("Project trust (trusted)", 5000));
  CHECK(process->Write("\x1b"));

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}
