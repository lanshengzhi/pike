#include "PikeE2ERunner.hpp"
#include "PtyHarness.hpp"
#include "TestUtils.hpp"
#include "VirtualTerminal.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <sys/stat.h>
#include <system_error>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::OpenPtySession;
using pike::test::PtyProcess;
using pike::test::RunPike;
using pike::test::RunResult;
using pike::test::TempDir;
using pike::test::VirtualTerminal;
using pike::test::WriteFile;

std::string TuiE2eJsonEscape(std::string_view value) {
  std::string out;
  for (const char c : value) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out += "\\n";
    } else {
      out.push_back(c);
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
      "0,\"delta\":{\"role\":\"assistant\",\"content\":null},\"finish_reason\":"
      "null}]}\n\n";
  if (!text.empty()) {
    sse +=
        "data: {\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"content\":\"" +
        TuiE2eJsonEscape(text) + "\"},\"finish_reason\":null}]}\n\n";
  }
  for (std::size_t i = 0; i < calls.size(); ++i) {
    sse +=
        "data: {\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"tool_calls\":[{\"index\":" +
        std::to_string(i) + ",\"id\":\"" + calls[i].id +
        "\",\"type\":\"function\",\"function\":{\"name\":\"" + calls[i].name +
        "\",\"arguments\":\"" + TuiE2eJsonEscape(calls[i].arguments) +
        "\"}}]},\"finish_reason\":null}]}\n\n";
  }
  sse +=
      "data: [DONE]\n\n"
      "data: {\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{},"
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

struct PtyScreen {
  PtyProcess process;
  VirtualTerminal vt;
  std::size_t consumed{0};

  PtyScreen(const std::vector<std::string>& args,
            const std::vector<std::string>& env, const std::string& cwd = {},
            int cols = 100, int rows = 30)
      : process(OpenPtySession(args, env, cwd, cols, rows)), vt(cols, rows) {}

  void Sync() {
    const std::string& out = process.output();
    if (out.size() > consumed) {
      vt.WriteOutput(std::string_view{out}.substr(consumed));
      consumed = out.size();
    }
  }

  [[nodiscard]] bool Write(std::string_view bytes) {
    return process.Write(bytes);
  }

  template <typename Predicate>
  [[nodiscard]] bool WaitUntil(Predicate&& predicate, int timeout_ms = 5000) {
    return process.WaitUntil(
        [&](const std::string&) {
          Sync();
          return predicate(vt);
        },
        timeout_ms);
  }

  [[nodiscard]] bool Resize(int cols, int rows) {
    Sync();
    vt.Resize(cols, rows);
    return process.Resize(cols, rows);
  }

  [[nodiscard]] bool WaitExit(int timeout_ms = 5000) {
    const bool exited = process.WaitExit(timeout_ms);
    Sync();
    return exited;
  }

  [[nodiscard]] bool HasOsc(std::string_view payload) const {
    for (const std::string& osc : vt.OscPayloads()) {
      if (osc == payload) {
        return true;
      }
    }
    return false;
  }
};

std::string RepeatBoxRule(int count) {
  std::string rule;
  rule.reserve(static_cast<std::size_t>(count) * 3);
  for (int i = 0; i < count; ++i) {
    rule += "\xe2\x94\x80";
  }
  return rule;
}

}  // namespace

TEST_CASE(
    "TUI E2E: non-TTY invocation displays usage without terminal controls") {
  const RunResult non_tty = RunPike({}, {"PIKE_PROVIDER=mock"});
  CHECK(non_tty.exit_code == 0);
  CHECK(non_tty.stdout_text.find("Usage:") != std::string::npos);
  CHECK(non_tty.stdout_text.find('\x1b') == std::string::npos);
}

TEST_CASE(
    "TUI E2E: fullscreen exit restores the main screen and prints the "
    "transcript") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  PtyScreen screen{{}, TuiEnv(config)};
  REQUIRE(screen.WaitUntil([](const VirtualTerminal& vt) {
    return vt.AltScreen() && vt.Contains("type a prompt");
  }));
  CHECK(screen.Write("hello pty\r"));
  REQUIRE(screen.WaitUntil([](const VirtualTerminal& vt) {
    return vt.Contains("hello pty") &&
           vt.Contains("Hello from the pike mock adapter.");
  }));
  CHECK(screen.vt.AltScreen());

  CHECK(screen.Write("\x04"));
  REQUIRE(screen.WaitExit(5000));
  CHECK(screen.process.exit_code() == 0);
  CHECK_FALSE(screen.vt.AltScreen());
  CHECK(screen.vt.CursorVisible());
  CHECK(screen.vt.Contains("hello pty"));
}

TEST_CASE(
    "TUI E2E: --tui-mode regular stays on main screen and clear-and-replays") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-regular-ws-XXXXXX"};
  TempDir script_dir{"/tmp/pike-tui-regular-script-XXXXXX"};
  std::string file_body;
  for (int i = 1; i <= 12; ++i) {
    file_body += "REG-" + (i < 10 ? std::string{"0"} : std::string{}) +
                 std::to_string(i) + "\\n";
  }
  WriteFile(script_dir.Path() + "/turn-0.sse",
            MakeTurnSse("",
                        {ScriptedToolCall{
                            .id = "call_reg_write",
                            .name = "write",
                            .arguments = R"({"path":"reg.txt","content":")" +
                                         file_body + R"("})"}},
                        "tool_calls"));
  WriteFile(script_dir.Path() + "/turn-1.sse",
            MakeTurnSse("done regular", {}, "stop"));

  std::vector<std::string> env = TuiEnv(config, workspace.Path());
  env.push_back("PIKE_MOCK_SSE_DIR=" + script_dir.Path());
  PtyScreen screen{{"--tui-mode", "regular"}, env, workspace.Path(), 100, 30};
  REQUIRE(screen.WaitUntil(
      [](const VirtualTerminal& vt) { return vt.Contains("type a prompt"); }));
  CHECK_FALSE(screen.vt.AltScreen());

  CHECK(screen.Write("first turn\r"));
  REQUIRE(screen.WaitUntil([](const VirtualTerminal& vt) {
    return vt.Contains("REG-01") && vt.Contains("done regular");
  }));
  CHECK_FALSE(screen.vt.AltScreen());
  CHECK_FALSE(screen.vt.Contains("REG-12"));
  CHECK(screen.HasOsc("133;A"));

  // Ctrl+O expands collapsed tool output and replays visibly on main screen.
  CHECK(screen.Write("\x0f"));
  REQUIRE(screen.WaitUntil([](const VirtualTerminal& vt) {
    return vt.Contains("REG-12") && vt.Contains("done regular");
  }));
  CHECK_FALSE(screen.vt.AltScreen());

  // Resizing the PTY triggers SIGWINCH and clear-and-replays the main screen
  // at the new width without entering the alternate screen.
  const std::string wide_rule = RepeatBoxRule(110);
  REQUIRE_FALSE(screen.vt.Contains(wide_rule));
  REQUIRE(screen.Resize(120, 30));
  REQUIRE_FALSE(screen.vt.Contains(wide_rule));
  REQUIRE(screen.WaitUntil([&](const VirtualTerminal& vt) {
    return vt.Contains(wide_rule) && vt.Contains("REG-12") &&
           vt.Contains("done regular");
  }));
  CHECK_FALSE(screen.vt.AltScreen());

  CHECK(screen.Write("\x04"));
  REQUIRE(screen.WaitExit(5000));
  CHECK(screen.process.exit_code() == 0);
  CHECK_FALSE(screen.vt.AltScreen());
}

TEST_CASE("TUI E2E: Escape interrupts an in-flight tool run") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  TempDir script_dir{"/tmp/pike-tui-script-XXXXXX"};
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
  PtyScreen screen{{}, env, workspace.Path()};
  REQUIRE(screen.WaitUntil(
      [](const VirtualTerminal& vt) { return vt.Contains("type a prompt"); }));

  CHECK(screen.Write("run slow\r"));
  REQUIRE(screen.WaitUntil(
      [](const VirtualTerminal& vt) { return vt.Contains("sleep 10"); }));
  CHECK(screen.Write("\x1b"));
  REQUIRE(screen.WaitUntil(
      [](const VirtualTerminal& vt) { return vt.Contains("aborted"); }));
  CHECK_FALSE(screen.vt.Contains("Error:"));
  CHECK_FALSE(screen.vt.Contains("should not arrive"));

  CHECK(screen.Write("\x15\x04"));
  REQUIRE(screen.WaitExit(5000));
  CHECK(screen.process.exit_code() == 0);
}

TEST_CASE("TUI E2E: --session restores history and -r opens session picker") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir data{"/tmp/pike-tui-data-XXXXXX"};
  const std::string session_dir = data.Path() + "/sessions";
  std::vector<std::string> env = TuiEnv(config);
  env.push_back("PIKE_SESSION_DIR=" + session_dir);

  REQUIRE(RunPike({"-p", "remember this"}, env).exit_code == 0);
  const auto listed = pike::session::ListPersistedSessions(session_dir);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);

  {
    auto p = OpenPtySession({"--session", (*listed)[0].session_id}, env);
    CHECK(p.WaitFor("remember this", 5000));
    CHECK(p.WaitFor("Hello from the pike mock adapter.", 5000));
    CHECK(p.Write("\x04"));
    CHECK(p.WaitExit(5000));
    CHECK(p.exit_code() == 0);
  }
  {
    auto p = OpenPtySession({"-r"}, env);
    CHECK(p.WaitFor("Select session", 5000));
    CHECK(p.WaitFor("remember this", 5000));
    CHECK(p.Write("\x1b\x04"));
    CHECK(p.WaitExit(5000));
    CHECK(p.exit_code() == 0);
  }
}

TEST_CASE("TUI E2E: Project Trust prompt unlocks .pike resources") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-workspace-XXXXXX"};
  std::error_code ec;
  REQUIRE(std::filesystem::create_directories(workspace.Path() + "/.pike", ec));
  REQUIRE_FALSE(ec);
  WriteFile(workspace.Path() + "/.pike/config.json",
            R"({"default_thinking":"medium"})");

  auto process =
      OpenPtySession({}, TuiEnv(config, workspace.Path()), workspace.Path());
  REQUIRE(process.WaitFor("Trust this project?", 5000));
  CHECK(process.Write("\r"));
  REQUIRE(process.WaitFor("medium", 5000));

  CHECK(process.Write("\x04"));
  CHECK(process.WaitExit(5000));
  CHECK(process.exit_code() == 0);
}

TEST_CASE("TUI E2E: Ctrl+G returns external editor changes to the prompt") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  const std::string editor_script = config.Path() + "/fake-editor.sh";
  WriteFile(editor_script, "#!/bin/sh\nprintf 'edited-by-external' > \"$1\"\n");
  REQUIRE(::chmod(editor_script.c_str(), 0700) == 0);

  std::vector<std::string> env = TuiEnv(config);
  env.push_back("EDITOR=" + editor_script);
  auto process = OpenPtySession({}, env);
  REQUIRE(process.WaitFor("type a prompt", 5000));

  CHECK(process.Write("\x07"));
  CHECK(process.WaitFor("edited-by-external", 5000));
  CHECK(process.Write("\x15\x04"));
  CHECK(process.WaitExit(5000));
  CHECK(process.exit_code() == 0);
}

TEST_CASE("TUI E2E: slow MCP startup leaves the terminal responsive to exit") {
  TempDir config{"/tmp/pike-tui-async-mcp-XXXXXX"};
  const std::string mcp_path = config.Path() + "/mcp.json";
  WriteFile(mcp_path, std::string{R"({"mcp_servers":{"slow":{"command":")"} +
                          pike::test::FakeMcpServerBin() +
                          R"(","args":["slow-init"],"exposure":"direct"}}})");
  std::vector<std::string> env = TuiEnv(config);
  env.push_back("PIKE_MCP_CONFIG=" + mcp_path);
  auto process = OpenPtySession({}, env);
  CHECK(process.WaitFor("type a prompt", 2500));
  CHECK(process.Write("\x04"));
  CHECK(process.WaitExit(5000));
  CHECK(process.exit_code() == 0);
}

TEST_CASE("TUI E2E: widening the terminal repaints the full viewport") {
  TempDir config{"/tmp/pike-tui-resize-threaded-XXXXXX"};
  TempDir workspace{"/tmp/pike-tui-resize-ws-XXXXXX"};
  const std::vector<std::string> env = {
      "TERM=xterm-256color",
      "HOME=" + config.Path(),
      "PIKE_AGENT_DIR=" + config.Path(),
      "PIKE_CONFIG_DIR=" + config.Path(),
      "PIKE_DATA_DIR=" + config.Path(),
      "PIKE_STATE_DIR=" + config.Path(),
      "PIKE_WORKSPACE=" + workspace.Path(),
  };
  PtyScreen screen{{}, env, workspace.Path(), 80, 24};
  const std::string initial_rule = RepeatBoxRule(60);
  const std::string wide_rule = RepeatBoxRule(140);
  REQUIRE(screen.WaitUntil([&](const VirtualTerminal& vt) {
    return vt.AltScreen() && vt.Contains(initial_rule);
  }));
  REQUIRE_FALSE(screen.vt.Contains(wide_rule));

  REQUIRE(screen.Resize(160, 24));
  REQUIRE(screen.WaitUntil(
      [&](const VirtualTerminal& vt) { return vt.Contains(wide_rule); }, 3000));

  CHECK(screen.Write("\x03\x04"));
  REQUIRE(screen.WaitExit(5000));
  CHECK(screen.process.exit_code() == 0);
}

TEST_CASE("TUI E2E: SIGTERM and SIGHUP cleanly restore terminal modes") {
  for (const int signo : {SIGTERM, SIGHUP}) {
    CAPTURE(signo);
    TempDir config{"/tmp/pike-tui-sig-config-XXXXXX"};
    PtyScreen screen{{}, TuiEnv(config)};
    REQUIRE(screen.WaitUntil([](const VirtualTerminal& vt) {
      return vt.AltScreen() && vt.Contains("type a prompt");
    }));
    CHECK(screen.process.output().find("\x1b[>5u\x1b[?u") != std::string::npos);
    CHECK(screen.process.output().find("\x1b[>7u") == std::string::npos);

    REQUIRE(screen.process.Signal(signo));
    REQUIRE(screen.WaitExit(5000));
    CHECK(screen.process.exit_code() == 128 + signo);
    CHECK_FALSE(screen.vt.AltScreen());
    CHECK(screen.vt.CursorVisible());
    CHECK(screen.process.output().find("\x1b[<u") != std::string::npos);
  }
}

TEST_CASE("TUI E2E: closing the PTY master exits with SIGHUP status") {
  for (int attempt = 0; attempt < 4; ++attempt) {
    CAPTURE(attempt);
    TempDir config{"/tmp/pike-tui-hangup-config-XXXXXX"};
    PtyScreen screen{{}, TuiEnv(config)};
    REQUIRE(screen.WaitUntil([](const VirtualTerminal& vt) {
      return vt.AltScreen() && vt.Contains("type a prompt");
    }));

    screen.process.CloseMaster();
    REQUIRE(screen.WaitExit(5000));
    CHECK(screen.process.exit_code() == 128 + SIGHUP);
  }
}

TEST_CASE(
    "TUI E2E: SIGTERM during external editor handoff still triggers clean "
    "exit") {
  TempDir config{"/tmp/pike-tui-ed-sig-config-XXXXXX"};
  const std::string ready_path = config.Path() + "/editor-ready";
  const std::string release_path = config.Path() + "/editor-release";
  const std::string editor_script = config.Path() + "/blocking-editor.sh";
  WriteFile(editor_script,
            "#!/bin/sh\n"
            ": > \"" +
                ready_path +
                "\"\n"
                "i=0\n"
                "while [ ! -e \"" +
                release_path +
                "\" ] && [ \"$i\" -lt 200 ]; do\n"
                "  sleep 0.02\n"
                "  i=$((i + 1))\n"
                "done\n");
  REQUIRE(::chmod(editor_script.c_str(), 0700) == 0);

  std::vector<std::string> env = TuiEnv(config);
  env.push_back("EDITOR=" + editor_script);
  PtyScreen screen{{}, env};
  REQUIRE(screen.WaitUntil([](const VirtualTerminal& vt) {
    return vt.AltScreen() && vt.Contains("type a prompt");
  }));

  REQUIRE(screen.Write("\x07"));
  REQUIRE(screen.WaitUntil(
      [&](const VirtualTerminal& vt) {
        std::error_code ec;
        return !vt.AltScreen() && std::filesystem::exists(ready_path, ec);
      },
      5000));
  const std::size_t output_before_release = screen.process.output().size();

  REQUIRE(screen.process.Signal(SIGTERM));
  WriteFile(release_path, "go\n");

  REQUIRE(screen.WaitExit(5000));
  CHECK(screen.process.exit_code() == 128 + SIGTERM);
  CHECK_FALSE(screen.vt.AltScreen());
  CHECK(screen.vt.CursorVisible());
  CHECK(screen.process.output().find("\x1b[<u") != std::string::npos);
  const std::string_view after_release =
      std::string_view{screen.process.output()}.substr(output_before_release);
  CHECK(after_release.find("\x1b[?1049h") == std::string_view::npos);
  CHECK(after_release.find("\x1b[>5u") == std::string_view::npos);
}
