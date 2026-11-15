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
  REQUIRE(std::fwrite(content.data(), 1, content.size(), file) == content.size());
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
      "\"created\":1737000000,\"model\":\"mock-model\",\"choices\":[{\"index\":0,"
      "\"delta\":{\"role\":\"assistant\",\"content\":null},\"finish_reason\":null}]}\n\n";
  if (!text.empty()) {
    sse += "data: {\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"" +
           JsonEscape(text) + "\"},\"finish_reason\":null}]}\n\n";
  }
  for (std::size_t i = 0; i < calls.size(); ++i) {
    const ScriptedToolCall& call = calls[i];
    sse += "data: {\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{" +
           std::string{"\"index\":"} + std::to_string(i) +
           ",\"id\":\"" + call.id +
           "\",\"type\":\"function\",\"function\":{\"name\":\"" + call.name +
           "\",\"arguments\":\"" + JsonEscape(call.arguments) + "\"}}]},\"finish_reason\":null}]}\n\n";
  }
  sse += "data: [DONE]\n\n";
  sse += "data: {\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"" +
         finish_reason + "\"}]}\n\n";
  return sse;
}

std::vector<std::string> TuiEnv(const TempDir& config_dir) {
  return {
      "PIKE_PROVIDER=mock",
      "TERM=xterm-256color",
      "PATH=/usr/local/bin:/usr/bin:/bin",
      "HOME=/tmp",
      "XDG_CONFIG_HOME=" + config_dir.Path(),
  };
}

constexpr const char* kNoAltScreen = "\x1b[?1049h";

}  // namespace

TEST_CASE("TUI E2E: a PTY launches the main-screen UI and restores the terminal") {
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

TEST_CASE("TUI E2E: multi-turn prompts commit prompt and assistant blocks once") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("first turn\n"));
  CHECK(process->WaitForCount("you> ", 1, 5000));
  CHECK(process->WaitForCount("assistant> ", 1, 5000));
  CHECK(process->WaitForCount("idle", 2, 5000));

  CHECK(process->Write("second turn\n"));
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
  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("Reading the note.",
                        {ScriptedToolCall{.id = "call_read",
                                          .name = "read_file",
                                          .arguments = R"({"path":"note.txt"})"}},
                        "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("Tool result received.", {}, "stop"));

  std::vector<std::string> env = TuiEnv(config);
  env.push_back("PIKE_WORKSPACE=" + workspace.Path());
  env.push_back("PIKE_MOCK_SSE_DIR=" + script_dir.Path());
  auto process = PtyProcess::Spawn({}, env, workspace.Path());
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("read the note\n"));
  CHECK(process->WaitFor("read_file", 5000));
  CHECK(process->WaitFor("tool> read_file", 5000));
  CHECK(process->WaitFor("hello from the tool", 5000));
  CHECK(process->WaitFor("Tool result received.", 5000));
  CHECK(process->WaitForCount("idle", 2, 5000));

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: slash commands and !bash dispatch without blocking the reactor") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn({}, TuiEnv(config));
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("/model\n"));
  CHECK(process->WaitFor("Select model", 5000));
  CHECK(process->Write("\x1b"));
  CHECK(process->WaitFor("model=mock", 5000));

  CHECK(process->Write("/session\n"));
  CHECK(process->WaitFor("Select session", 5000));
  CHECK(process->WaitFor("+ new session", 5000));
  CHECK(process->Write("\x1b"));

  // An empty session has no record to replace: the command reports the clear
  // boundary error instead of inventing a summary.
  CHECK(process->Write("/compact\n"));
  CHECK(process->WaitFor("cannot compact an empty conversation", 5000));

  CHECK(process->Write("/clear\n"));
  CHECK(process->WaitFor("new session", 5000));

  CHECK(process->Write("!echo shell-output\n"));
  CHECK(process->WaitForCount("shell> ", 1, 5000));
  CHECK(process->WaitFor("echo shell-output", 5000));
  CHECK(process->WaitForCount("shell-output", 2, 5000));

  CHECK(process->Write("/exit\n"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: Escape interrupts an in-flight tool run") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-tui-script-XXXXXX"};
  REQUIRE(!workspace.Path().empty());
  REQUIRE(!script_dir.Path().empty());
  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("",
                        {ScriptedToolCall{.id = "call_slow",
                                          .name = "bash",
                                          .arguments = R"({"command":"sleep 10"})"}},
                        "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("should not arrive", {}, "stop"));

  std::vector<std::string> env = TuiEnv(config);
  env.push_back("PIKE_WORKSPACE=" + workspace.Path());
  env.push_back("PIKE_MOCK_SSE_DIR=" + script_dir.Path());
  auto process = PtyProcess::Spawn({}, env, workspace.Path());
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("run the slow tool\n"));
  CHECK(process->WaitFor("sleep 10", 5000));
  CHECK(process->Write("\x1b"));  // Escape interrupts the active Prompt Run.
  CHECK(process->WaitFor("stopping", 5000));
  CHECK(process->WaitForCount("idle", 2, 5000));

  // The interrupted prompt is restored into the editor; clear it, then exit.
  CHECK(process->Write("\x15\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}


TEST_CASE("TUI E2E: a failed run still commits its finalized prompt and error") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = PtyProcess::Spawn(
      {}, {"PIKE_PROVIDER=mock", "PIKE_MOCK_ERROR=RateLimited:mock rate limit",
           "TERM=xterm-256color", "PATH=/usr/local/bin:/usr/bin:/bin",
           "HOME=/tmp", "XDG_CONFIG_HOME=" + config.Path()});
  REQUIRE(process.has_value());
  REQUIRE(process->WaitFor("idle", 5000));

  CHECK(process->Write("please fail\n"));
  CHECK(process->WaitForCount("you> ", 1, 5000));
  CHECK(process->WaitFor("error> ", 5000));
  CHECK(process->WaitForCount("idle", 2, 5000));

  CHECK(process->Write("\x15\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}


TEST_CASE("TUI E2E: --resume restores committed history into scrollback") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir data{"/tmp/pike-tui-data-XXXXXX"};
  const std::string db = data.Path() + "/sessions.db";
  std::vector<std::string> base_env = TuiEnv(config);
  base_env.push_back("PIKE_SESSION_DB=" + db);

  const RunResult printed =
      RunPike({"--print", "remember this"}, base_env);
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

  auto process =
      PtyProcess::Spawn({"--resume", session_id}, base_env);
  REQUIRE(process.has_value());
  CHECK(process->WaitFor("you> ", 5000));
  CHECK(process->WaitFor("assistant> ", 5000));
  CHECK(process->WaitFor("Hello from the pike mock adapter.", 5000));

  CHECK(process->Write("\x04"));
  CHECK(process->WaitExit(5000));
  CHECK(process->exit_code() == 0);
}

TEST_CASE("TUI E2E: a non-TTY default invocation keeps the print/help surface") {
  const RunResult result = RunPike({}, {"PIKE_PROVIDER=mock"});
  CHECK(result.exit_code == 0);
  CHECK(result.stdout_text.find("Usage:") != std::string::npos);
  CHECK(result.stdout_text.find("\x1b[?2026h") == std::string::npos);
}
