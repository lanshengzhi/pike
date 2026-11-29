#include <doctest/doctest.h>

#include "PtyHarness.hpp"
#include "PikeE2ERunner.hpp"
#include "TextLayout.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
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
      std::error_code ec;
      std::filesystem::remove_all(path_, ec);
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
      "PIKE_CONFIG_DIR=" + config_dir.Path(),
      "PIKE_DATA_DIR=" + config_dir.Path() + "/data",
      "PIKE_WORKSPACE=" +
          (workspace.empty() ? config_dir.Path() : std::string{workspace}),
  };
}

constexpr const char* kEnterAltScreen = "\x1b[?1049h";

}  // namespace

TEST_CASE(
    "TUI E2E: a PTY launches fullscreen mode by default and restores the "
    "terminal") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());

  CHECK(process->WaitFor("mock", 5000));
  CHECK(process->WaitFor("type a prompt", 5000));
  CHECK(process->Write("\x04"));  // Ctrl+D on the empty editor.
  CHECK(process->WaitExit(5000));

  CHECK(process->exit_code() == 0);
  CHECK(process->output().find(kEnterAltScreen) != std::string::npos);
  CHECK(process->output().find("\x1b[?1049l") != std::string::npos);
  CHECK(process->output().find("\x1b[?25h") != std::string::npos);
  CHECK(process->output().find("\x1b[0m") != std::string::npos);
}

TEST_CASE(
    "TUI E2E: --tui-mode regular stays on main screen and clear-and-replays on "
    "session switch, visibility toggles, and resize") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process =
      PtyProcess::Spawn({"--tui-mode", "regular"}, TuiEnv(config), {}, 100, 30);
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("first turn\r"));
  CHECK(process->WaitFor("first turn", 5000));
  CHECK(process->WaitFor("Hello from the pike mock adapter.", 5000));
  CHECK(process->WaitFor("ready", 5000));
  CHECK(process->output().find("\x1b]133;A\x07") != std::string::npos);
  CHECK(process->output().find("\x1b]133;B\x07\x1b]133;C\x07") !=
        std::string::npos);
  CHECK(process->output().find("you> ") == std::string::npos);
  CHECK(process->output().find("assistant> ") == std::string::npos);

  // Ctrl+O toggles tool output folding with deterministic clear-and-replay.
  CHECK(process->Write("\x0f"));
  CHECK(process->WaitFor("tool outputs expanded", 5000));
  CHECK(process->output().find("\x1b[2J\x1b[H\x1b[3J") != std::string::npos);

  // Ctrl+T toggles thinking folding with clear-and-replay.
  const std::size_t before_t = process->output().size();
  CHECK(process->Write("\x14"));
  CHECK(process->WaitFor("thinking blocks hidden", 5000));
  CHECK(process->output().find("\x1b[2J\x1b[H\x1b[3J", before_t) !=
        std::string::npos);

  // Width resize triggers clear-and-replay.
  const std::size_t before_resize = process->output().size();
  REQUIRE(process->Resize(75, 24));
  CHECK(process->WaitForCount("\x1b[2J\x1b[H\x1b[3J", 3, 3000));
  CHECK(process->output().find("\x1b[2J\x1b[H\x1b[3J", before_resize) !=
        std::string::npos);

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
  CHECK(process->output().find(kEnterAltScreen) == std::string::npos);
}

TEST_CASE(
    "TUI E2E: multi-turn prompts render and emit exit transcript cleanly") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("first turn\r"));
  CHECK(process->WaitFor("first turn", 5000));
  CHECK(process->WaitFor("ready", 5000));

  CHECK(process->Write("second turn\r"));
  CHECK(process->WaitFor("second turn", 5000));
  CHECK(process->WaitForCount("ready", 2, 5000));

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
  // Default fullscreenExitOutput=transcript writes the conversation after
  // exiting the alternate screen buffer.
  const std::size_t exit_alt = process->output().find("\x1b[?1049l");
  REQUIRE(exit_alt != std::string::npos);
  const std::string after_exit = process->output().substr(exit_alt);
  CHECK(after_exit.find("first turn") != std::string::npos);
  CHECK(after_exit.find("second turn") != std::string::npos);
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
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("read the note\r"));
  CHECK(process->WaitFor("note.txt", 5000));
  CHECK(process->WaitFor("hello from the tool", 5000));
  CHECK(process->WaitFor("Tool result received.", 5000));
  CHECK(process->WaitFor("ready", 5000));
  CHECK(process->output().find("tool> ") == std::string::npos);
  CHECK(pike::tui::StripAnsi(process->output()).find("read note.txt") !=
        std::string::npos);

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: slash commands and !bash dispatch without blocking the reactor") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("/model\r"));
  CHECK(process->WaitFor("Select model", 5000));
  CHECK(process->Write("\x1b"));
  CHECK(process->WaitFor("mock", 5000));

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
  CHECK(process->WaitFor("$ echo shell-output", 5000));
  CHECK(process->WaitFor("shell command finished", 5000));
  CHECK(process->WaitForCount("shell-output", 2, 5000));
  CHECK(process->output().find("shell> ") == std::string::npos);

  CHECK(process->Write("/quit\r"));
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
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("start the task\r"));
  CHECK(process->WaitFor("$ sleep 1", 5000));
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
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("run the slow tool\r"));
  CHECK(process->WaitFor("sleep 10", 5000));
  CHECK(process->Write("\x1b"));  // Escape interrupts the active Prompt Run.
  CHECK(process->WaitFor("stopping", 5000));
  // The aborted run renders its preserved detail without an Error: prefix
  // (ADR-0003).
  CHECK(process->WaitFor("prompt run interrupted", 5000));
  CHECK(process->WaitFor("aborted", 5000));
  CHECK(process->output().find("Error:") == std::string::npos);
  CHECK(process->output().find("aborted> ") == std::string::npos);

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
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("please fail\r"));
  CHECK(process->WaitFor("Error: RateLimited: mock rate limit", 5000));
  CHECK(process->WaitForCount("RateLimited: mock rate limit", 2, 5000));
  CHECK(process->output().find("please fail") != std::string::npos);
  CHECK(process->output().find("you> ") == std::string::npos);
  CHECK(process->output().find("error> ") == std::string::npos);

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

  const RunResult printed = RunPike({"-p", "remember this"}, base_env);
  REQUIRE(printed.exit_code == 0);

  const auto listed = pike::session::ListPersistedSessions(session_dir);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  const std::string session_id = (*listed)[0].session_id;
  REQUIRE(!session_id.empty());

  auto process = PtyProcess::Spawn({"--session", session_id}, base_env);
  REQUIRE(process.has_value());
  CHECK(process->WaitFor("remember this", 5000));
  CHECK(process->WaitFor("Hello from the pike mock adapter.", 5000));
  CHECK(process->output().find("\x1b]133;A\x07") != std::string::npos);
  CHECK(process->output().find("you> ") == std::string::npos);
  CHECK(process->output().find("assistant> ") == std::string::npos);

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

  const RunResult printed = RunPike({"-p", "picker target"}, base_env);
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
  REQUIRE(process->WaitFor("type a prompt", 5000));

  // Ctrl+J (0x0A) inserts a line break instead of submitting.
  CHECK(process->Write("line one\nline two"));
  CHECK_FALSE(process->WaitFor("Hello from the pike mock adapter.", 300));
  // Shift+Enter as a Kitty CSI-u sequence does the same.
  CHECK(process->Write("\x1b[13;2uline three"));
  CHECK(process->Write("\r"));
  CHECK(process->WaitFor("Hello from the pike mock adapter.", 5000));
  CHECK(process->WaitFor("ready", 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: UTF-8 prompts survive editing and commit intact") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("h\xC3\xA9llo \xE4\xB8\x96\xE7\x95\x8C\r"));
  CHECK(process->WaitFor("\xE4\xB8\x96\xE7\x95\x8C", 5000));
  CHECK(process->WaitFor("Hello from the pike mock adapter.", 5000));
  CHECK(process->WaitForCount("ready", 1, 5000));

  // One Backspace removes a whole three-byte glyph, never a partial one.
  CHECK(process->Write("\xE4\xB8\x96\xE7\x95\x8C\x7f\xE5\xA5\xBD\r"));
  CHECK(process->WaitFor("\xE4\xB8\x96\xE5\xA5\xBD", 5000));
  CHECK(process->WaitForCount("ready", 2, 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: Up recalls history and Down restores the draft") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("alpha prompt\r"));
  CHECK(process->WaitFor("alpha prompt", 5000));
  CHECK(process->WaitFor("Hello from the pike mock adapter.", 5000));
  CHECK(process->WaitForCount("ready", 1, 5000));

  // A draft survives a round trip through history.
  CHECK(process->Write("draft-marker"));
  CHECK(process->Write("\x1b[A"));  // Up: recall the previous prompt.
  CHECK(process->Write("\x1b[B"));  // Down: back to the saved draft.
  CHECK(process->Write("\r"));
  CHECK(process->WaitFor("draft-marker", 5000));
  CHECK(process->WaitForCount("ready", 2, 5000));

  // Two Ups reach the oldest entry, which is then submitted again.
  CHECK(process->Write("\x1b[A\x1b[A\r"));
  CHECK(process->WaitForCount("alpha prompt", 2, 5000));
  CHECK(process->WaitForCount("ready", 3, 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: Tab accepts a completion without submitting; Enter runs the "
    "completed slash command") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  WriteFile(workspace.Path() + "/note.txt", "hello from the completion file\n");

  std::vector<std::string> env = TuiEnv(config, workspace.Path());
  auto process = PtyProcess::Spawn({}, env, workspace.Path());
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  // Typing '/' opens the command list; typing narrows it.
  CHECK(process->Write("/"));
  CHECK(process->WaitFor("commands", 5000));
  CHECK(process->Write("mo"));
  CHECK(process->WaitFor("/model", 5000));

  // Tab accepts the completion without submitting the command.
  CHECK(process->Write("\t"));
  CHECK_FALSE(process->WaitFor("Select model", 300));
  // A following Enter submits the completed command.
  CHECK(process->Write("\r"));
  CHECK(process->WaitFor("Select model", 5000));
  CHECK(process->Write("\x1b"));
  CHECK(process->WaitFor("mock", 5000));
  CHECK(process->Write("\x15"));  // Clear the completed command.

  // Enter on the open command menu accepts and submits in one step.
  CHECK(process->Write("/mo"));
  CHECK(process->WaitFor("commands", 5000));
  CHECK(process->Write("\r"));
  CHECK(process->WaitFor("Select model", 5000));
  CHECK(process->Write("\x1b"));
  CHECK(process->WaitFor("mock", 5000));
  CHECK(process->Write("\x15"));

  // @path completion lists workspace files and completes without submitting.
  CHECK(process->Write("read @not"));
  CHECK(process->WaitFor("paths", 5000));
  CHECK(process->WaitFor("note.txt", 5000));
  CHECK(process->Write("\r"));
  CHECK_FALSE(process->WaitFor("Hello from the pike mock adapter.", 300));
  CHECK(process->Write("\r"));
  CHECK(process->WaitFor("Hello from the pike mock adapter.", 5000));
  CHECK(process->WaitFor("ready", 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: resize keeps the caret line visible in a long prompt") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  std::vector<std::string> env = TuiEnv(config);
  env.push_back("PIKE_HARDWARE_CURSOR=1");
  auto process = PtyProcess::Spawn({}, env, {}, 100, 30);
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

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
  // One atomic synchronized frame repaints after SIGWINCH.
  CHECK(process->WaitForCount("\x1b[?2026h", frames + 1, 3000));

  // The frame drawn after the resize still shows the caret line.
  const std::string fresh = process->output().substr(before);
  CHECK(fresh.find("tail-marker") != std::string::npos);
  CHECK(fresh.find("\x1b[?25h") != std::string::npos);

  // The whole multi-line prompt is still submitted as one prompt.
  CHECK(process->Write("\r"));
  CHECK(process->WaitFor("Hello from the pike mock adapter.", 5000));
  CHECK(process->WaitFor("ready", 5000));

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
  // Exit transcript includes the entire multi-line prompt wrapped in OSC 133.
  const std::size_t exit_alt = process->output().find("\x1b[?1049l");
  REQUIRE(exit_alt != std::string::npos);
  CHECK(process->output().find("line-1", exit_alt) != std::string::npos);
  CHECK(process->output().find("tail-marker", exit_alt) != std::string::npos);
  CHECK(process->output().find("\x1b]133;A\x07", exit_alt) !=
        std::string::npos);
  CHECK(process->output().find("you> ", exit_alt) == std::string::npos);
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
  WriteFile(workspace.Path() + "/.pike/config.json",
            R"({"default_thinking":"medium"})");

  auto process =
      PtyProcess::Spawn({}, TuiEnv(config, workspace.Path()), workspace.Path());
  REQUIRE(process.has_value());

  // Startup opens the in-TUI Project Trust selector when untrusted .pike
  // resources exist (without blocking pre-TUI stdin).
  REQUIRE(process->WaitFor("Project trust", 5000));
  REQUIRE(process->WaitFor("Trust this project?", 5000));
  REQUIRE(process->WaitFor("Current session: untrusted", 5000));
  const std::string modal_plain = pike::tui::StripAnsi(process->output());
  CHECK(process->output().find(kEnterAltScreen) != std::string::npos);
  CHECK(modal_plain.find("↑↓ navigate  enter save  esc cancel") !=
        std::string::npos);

  // Confirm default option ("Trust (save to trust.json)") inside the TUI.
  CHECK(process->Write("\r"));
  REQUIRE(process->WaitFor("reloaded resources (trust=trusted", 5000));
  REQUIRE(process->WaitFor("medium", 5000));

  const std::string after_trust_plain = pike::tui::StripAnsi(process->output());
  CHECK(after_trust_plain.find("pike v") != std::string::npos);
  CHECK(after_trust_plain.find("type a prompt") != std::string::npos);

  // /trust with no args reopens the selector showing saved decision and ✓.
  const std::size_t before_reopen = process->output().size();
  CHECK(process->Write("/trust\r"));
  CHECK(process->WaitFor("Saved decision: trusted", 5000));
  CHECK(process->WaitFor("Current session: trusted", 5000));
  CHECK(pike::tui::StripAnsi(process->output().substr(before_reopen))
            .find("✓ ") != std::string::npos);
  CHECK(process->Write("\x1b"));

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: /thinking, Shift+Tab, /scoped-models, /settings, /hotkeys, "
    "/copy (OSC 52), and /quit work end-to-end") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  WriteFile(config.Path() + "/keybindings.json",
            R"({"app.thinking.cycle": "shift+tab"})");
  WriteFile(config.Path() + "/config.json",
            R"({"tui":{"fullscreen_exit_output": "resume_hint"}})");

  std::vector<std::string> env = TuiEnv(config);
  env.push_back("PIKE_CLIPBOARD_OSC52=1");
  auto process = PtyProcess::Spawn({"--use-theme", "dark"}, env);
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  // Submit one turn so /copy and /session have real content.
  CHECK(process->Write("hello copy\r"));
  CHECK(process->WaitFor("ready", 5000));

  // /copy emits OSC 52 clipboard sequence.
  CHECK(process->Write("/copy\r"));
  CHECK(process->WaitFor("\x1b]52;c;", 5000));
  CHECK(process->WaitFor("copied last assistant message", 5000));

  // /thinking sets level directly and Shift+Tab cycles it.
  CHECK(process->Write("/thinking low\r"));
  CHECK(process->WaitFor("thinking=low", 5000));
  CHECK(process->Write("\x1b[Z"));  // Shift+Tab
  CHECK(process->WaitFor("thinking=medium", 5000));

  // /scoped-models opens modal and saves with Ctrl+S.
  CHECK(process->Write("/scoped-models\r"));
  CHECK(process->WaitFor("Scoped models", 5000));
  CHECK(process->Write("\x1b"));

  // /settings opens interactive settings modal and applies a theme via the
  // live Theme submenu without triggering a full resource/MCP reload.
  CHECK(process->Write("/settings\r"));
  CHECK(process->WaitFor("Settings", 5000));
  CHECK(process->Write("\r"));
  CHECK(process->WaitFor("Theme", 5000));
  CHECK(process->Write("light\r"));
  CHECK(process->WaitFor("theme=light", 5000));
  CHECK(process->Write("\x1b"));

  // /hotkeys opens keybindings reference modal; PageDown scrolls to app.*.
  CHECK(process->Write("/hotkeys\r"));
  CHECK(process->WaitFor("Hotkeys", 5000));
  CHECK(process->Write("\x1b[6~\x1b[6~\x1b[6~\x1b[6~"));
  CHECK(process->WaitFor("shift+tab", 5000));
  CHECK(process->Write("\x1b"));

  // /session prints detailed session statistics.
  CHECK(process->Write("/session\r"));
  CHECK(process->WaitFor("Session statistics", 5000));

  // /quit exits cleanly and prints resume-hint per settings.json.
  CHECK(process->Write("/quit\r"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
  const std::size_t exit_alt = process->output().find("\x1b[?1049l");
  REQUIRE(exit_alt != std::string::npos);
  CHECK(process->output().find("pike --session ", exit_alt) !=
        std::string::npos);
}

TEST_CASE("TUI E2E: Alt+Up restores queued prompts into the editor") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-tui-script-XXXXXX"};
  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse("",
                  {ScriptedToolCall{.id = "call_slow",
                                    .name = "bash",
                                    .arguments = R"({"command":"sleep 5"})"}},
                  "tool_calls"));

  std::vector<std::string> env = TuiEnv(config, workspace.Path());
  env.push_back("PIKE_MOCK_SSE_DIR=" + script_dir.Path());
  auto process = PtyProcess::Spawn({}, env, workspace.Path());
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("launch slow\r"));
  CHECK(process->WaitFor("$ sleep 5", 5000));
  CHECK(process->Write("queued-restore-text\r"));
  CHECK(process->WaitFor("steering queued", 5000));

  // Alt+Up pops the queued message back into the editor.
  CHECK(process->Write("\x1b[1;3A"));
  CHECK(process->WaitFor("restored queued prompts to editor", 5000));

  // Interrupt the running sleep tool and exit cleanly.
  CHECK(process->Write("\x1b"));
  CHECK(process->WaitFor("prompt run interrupted", 5000));
  CHECK(process->Write("\x15\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: Ctrl+G invokes external editor and reloads prompt") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  const std::string editor_script = config.Path() + "/fake-editor.sh";
  WriteFile(editor_script, "#!/bin/sh\nprintf 'edited-by-external' > \"$1\"\n");
  REQUIRE(std::system(("chmod +x '" + editor_script + "'").c_str()) == 0);

  std::vector<std::string> env = TuiEnv(config);
  env.push_back("EDITOR=" + editor_script);
  auto process = PtyProcess::Spawn({}, env);
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("\x07"));  // Ctrl+G
  CHECK(process->WaitFor("loaded prompt from external editor", 5000));
  CHECK(process->WaitFor("edited-by-external", 5000));

  CHECK(process->Write("\x15\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: /resume Tab toggles all directories and Ctrl+D deletes") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir dir_a{"/tmp/pike-tui-dira-XXXXXX"};
  TempDir dir_b{"/tmp/pike-tui-dirb-XXXXXX"};

  const RunResult r1 =
      RunPike({"-p", "alpha-session-msg"}, TuiEnv(config, dir_a.Path()));
  REQUIRE(r1.exit_code == 0);
  const RunResult r2 =
      RunPike({"-p", "beta-session-msg"}, TuiEnv(config, dir_b.Path()));
  REQUIRE(r2.exit_code == 0);

  auto process =
      PtyProcess::Spawn({"-r"}, TuiEnv(config, dir_a.Path()), dir_a.Path());
  REQUIRE(process.has_value());
  CHECK(process->WaitFor("Select session", 5000));
  CHECK(process->WaitFor("alpha-session-msg", 5000));

  // Tab switches to all directories and surfaces dir_b's session too.
  CHECK(process->Write("\t"));
  CHECK(process->WaitFor("Select session (all directories)", 5000));
  CHECK(process->WaitFor("beta-session-msg", 5000));

  // Select first real session (down past "+ new session"), press Ctrl+D twice
  // to confirm deletion.
  CHECK(process->Write("\x1b[B"));
  CHECK(process->Write("\x04"));
  CHECK(process->WaitFor("press Ctrl+D again to delete session", 5000));
  CHECK(process->Write("\x04"));
  CHECK(process->WaitFor("deleted session", 5000));

  CHECK(process->Write("\x1b"));
  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: custom --theme, OSC 8 hyperlinks, and Kitty inline image "
    "rendering + overlay clipping") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-tui-script-XXXXXX"};
  REQUIRE(!workspace.Path().empty());

  const std::string custom_theme = config.Path() + "/custom-solar.json";
  WriteFile(custom_theme, R"({
    "name": "custom-solar",
    "colors": {
      "accent": "#123456",
      "md_link": "#654321",
      "text": "#abcdef"
    }
  })");

  // Minimal valid 160x80 PNG file (~18x5 terminal cells) in the workspace so
  // its placement intersects the centered floating overlay.
  static constexpr unsigned char kPng160x80[] = {
      0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
      0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0xA0, 0x00, 0x00, 0x00, 0x50,
      0x08, 0x02, 0x00, 0x00, 0x00, 0x11, 0x3F, 0xE9, 0x63, 0x00, 0x00, 0x00,
      0x92, 0x49, 0x44, 0x41, 0x54, 0x78, 0xDA, 0xED, 0xD1, 0x41, 0x0D, 0x00,
      0x00, 0x08, 0x03, 0xB1, 0x49, 0xC7, 0x39, 0x33, 0xC1, 0x8B, 0x34, 0x39,
      0x05, 0xD7, 0x64, 0x56, 0x9F, 0xB3, 0x00, 0xB0, 0x00, 0x0B, 0xB0, 0x00,
      0x0B, 0xB0, 0x00, 0x0B, 0x30, 0x60, 0x01, 0x16, 0x60, 0x01, 0x16, 0x60,
      0x01, 0x16, 0x60, 0xC0, 0x02, 0x2C, 0xC0, 0x02, 0x2C, 0xC0, 0x02, 0x2C,
      0xC0, 0x02, 0x0C, 0x58, 0x80, 0x05, 0x58, 0x80, 0x05, 0x58, 0x80, 0x05,
      0x18, 0xB0, 0x00, 0x0B, 0xB0, 0x00, 0x0B, 0xB0, 0x00, 0x0B, 0x30, 0x60,
      0x01, 0x16, 0x60, 0x01, 0x16, 0x60, 0x01, 0x16, 0x60, 0x01, 0x06, 0x2C,
      0xC0, 0x02, 0x2C, 0xC0, 0x02, 0x2C, 0xC0, 0x02, 0x0C, 0x58, 0x80, 0x05,
      0x58, 0x80, 0x05, 0x58, 0x80, 0x05, 0x18, 0xB0, 0x05, 0x80, 0x05, 0x58,
      0x80, 0x05, 0x58, 0x80, 0x05, 0x58, 0x80, 0x01, 0x0B, 0xB0, 0x00, 0x0B,
      0xB0, 0x00, 0x0B, 0xB0, 0x00, 0x03, 0x16, 0x60, 0x01, 0x16, 0x60, 0x01,
      0xD6, 0x55, 0x05, 0x73, 0x4E, 0xD2, 0x57, 0xA1, 0x00, 0xE3, 0x32, 0x00,
      0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
  {
    std::FILE* f = std::fopen((workspace.Path() + "/dot.png").c_str(), "wb");
    REQUIRE(f != nullptr);
    REQUIRE(std::fwrite(kPng160x80, 1, sizeof(kPng160x80), f) ==
            sizeof(kPng160x80));
    REQUIRE(std::fclose(f) == 0);
  }

  WriteFile(
      script_dir.Path() + "/turn-0.sse",
      MakeTurnSse("Inspecting image.",
                  {ScriptedToolCall{.id = "call_img",
                                    .name = "read",
                                    .arguments = R"({"path":"dot.png"})"}},
                  "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("See [docs](https://example.com/pike) for details.", {},
                        "stop"));

  std::vector<std::string> env = TuiEnv(config, workspace.Path());
  env.push_back(
      R"(PIKE_MOCK_MODELS=[{"id":"mock","provider":"mock","input_modalities":["text","image"]}])");
  env.push_back("PIKE_MOCK_SSE_DIR=" + script_dir.Path());
  env.push_back("PIKE_IMAGE_PROTOCOL=kitty");
  env.push_back("PIKE_TRUE_COLOR=1");
  env.push_back("PIKE_HYPERLINKS=1");

  auto process = PtyProcess::Spawn(
      {"--theme", custom_theme, "--use-theme", "custom-solar"}, env,
      workspace.Path(), 100, 30);
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("type a prompt", 5000));

  CHECK(process->Write("show dot\r"));
  CHECK(process->WaitFor("dot.png", 5000));
  CHECK(process->WaitFor("for details.", 5000));
  CHECK(process->WaitFor("ready", 5000));
  // Custom theme truecolor accent (#123456 -> 18;52;86) is applied.
  CHECK(process->output().find("38;2;18;52;86") != std::string::npos);
  CHECK(process->output().find("tool> ") == std::string::npos);
  CHECK(pike::tui::StripAnsi(process->output()).find("read dot.png") !=
        std::string::npos);

  // OSC 8 hyperlink sequence emitted for markdown link.
  CHECK(process->output().find("\x1b]8;;https://example.com/pike\x07") !=
        std::string::npos);

  // Expand tool output with Ctrl+O so the inline Kitty image renders.
  CHECK(process->Write("\x0f"));
  CHECK(process->WaitFor("\x1b_G", 5000));

  // Open floating overlay (/hotkeys) over the image — must emit Kitty delete
  // sequence (\x1b_Ga=d,d=I) so the image never paints over the modal.
  const std::size_t before_overlay = process->output().size();
  CHECK(process->Write("/hotkeys\r"));
  CHECK(process->WaitFor("Hotkeys", 5000));
  CHECK(process->output().find("\x1b_Ga=d,d=I", before_overlay) !=
        std::string::npos);
  CHECK(process->Write("\x1b"));

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: slow MCP startup does not block initial frame render or clean "
    "exit") {
  TempDir config{"/tmp/pike-tui-async-mcp-XXXXXX"};
  REQUIRE(!config.Path().empty());
  const std::string mcp_path = config.Path() + "/mcp.json";
  const std::string mcp_json =
      std::string{R"({"mcp_servers":{"slow":{"command":")"} +
      PIKE_FAKE_MCP_SERVER_BIN +
      R"(","args":["slow-init"],"exposure":"direct"}}})";
  WriteFile(mcp_path, mcp_json);

  std::vector<std::string> env = TuiEnv(config);
  env.push_back("PIKE_MCP_CONFIG=" + mcp_path);

  auto process = PtyProcess::Spawn({}, env);
  REQUIRE(process.has_value());
  CHECK(process->WaitFor("mock", 2500));
  CHECK(process->WaitFor("type a prompt", 2500));
  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE(
    "TUI E2E: widening terminal repaints to full width with threaded "
    "OffloadPool") {
  TempDir config{"/tmp/pike-tui-resize-threaded-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-resize-ws-XXXXXX"};
  REQUIRE(!config.Path().empty());
  REQUIRE(!workspace.Path().empty());

  // Omit PIKE_PROVIDER=mock and PIKE_OFFLINE so FrontendRuntime::Open()
  // creates the threaded OffloadPool(2) before TerminalSignalWatcher starts,
  // while empty credentials keep startup completely offline.
  const std::vector<std::string> env = {
      "TERM=xterm-256color",
      "HOME=" + config.Path(),
      "PIKE_AGENT_DIR=" + config.Path(),
      "PIKE_CONFIG_DIR=" + config.Path(),
      "PIKE_DATA_DIR=" + config.Path(),
      "PIKE_STATE_DIR=" + config.Path(),
      "PIKE_WORKSPACE=" + workspace.Path(),
  };

  auto process = PtyProcess::Spawn({}, env, workspace.Path(), 80, 24);
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("\x1b[?2026l", 5000));

  std::size_t frames = 0;
  for (std::size_t at = process->output().find("\x1b[?2026h");
       at != std::string::npos;
       at = process->output().find("\x1b[?2026h", at + 1)) {
    ++frames;
  }
  const std::size_t before_resize = process->output().size();

  // Widen from half-screen (80 cols) to full-screen (160 cols).
  REQUIRE(process->Resize(160, 24));
  REQUIRE(process->WaitForCount("\x1b[?2026h", frames + 1, 3000));
  REQUIRE(process->WaitForCount("\x1b[?2026l", frames + 1, 3000));

  const std::string fresh_plain =
      pike::tui::StripAnsi(process->output().substr(before_resize));
  // Bottom composer rule is drawn at full terminal width (160 horizontal box
  // drawing chars), proving the frame expanded past the original 80 columns.
  std::string wide_rule;
  wide_rule.reserve(140 * 3);
  for (int i = 0; i < 140; ++i) {
    wide_rule += "\xe2\x94\x80";  // U+2500 '─'
  }
  CHECK(fresh_plain.find(wide_rule) != std::string::npos);

  CHECK(process->Write("\x03\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}
