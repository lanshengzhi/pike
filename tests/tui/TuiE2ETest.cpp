#include "PikeE2ERunner.hpp"
#include "PtyHarness.hpp"
#include "TestDsl.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <doctest/doctest.h>

#include <sys/stat.h>

#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using pike::test::CreateDirectories;
using pike::test::MakeFakeProjectMcpJson;
using pike::test::OpenPtySession;
using pike::test::PtyProcess;
using pike::test::RunPike;
using pike::test::TempDir;
using pike::test::VirtualTerminal;
using pike::test::WriteFile;
using pike::test::sse::BashTurn;
using pike::test::sse::ChatTurn;
using pike::test::sse::ToolCallTurn;
using pike::test::sse::WriteTurns;

std::vector<std::string> TuiEnv(const TempDir& cfg,
                                std::string_view workspace = {},
                                std::initializer_list<std::string> extra = {}) {
  std::vector<std::string> env{
      "PIKE_PROVIDER=mock",
      "TERM=xterm-256color",
      "PATH=/usr/local/bin:/usr/bin:/bin",
      "HOME=/tmp",
      "PIKE_CONFIG_DIR=" + cfg.Path(),
      "PIKE_DATA_DIR=" + cfg.Path() + "/data",
      "PIKE_WORKSPACE=" +
          (workspace.empty() ? cfg.Path() : std::string{workspace}),
  };
  for (const auto& e : extra) env.push_back(e);
  return env;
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
  bool Write(std::string_view bytes) { return process.Write(bytes); }
  template <typename Pred>
  bool WaitUntil(Pred&& pred, int timeout_ms = 5000) {
    return process.WaitUntil(
        [&](const std::string&) {
          Sync();
          return pred(vt);
        },
        timeout_ms);
  }
  bool Resize(int cols, int rows) {
    Sync();
    vt.Resize(cols, rows);
    return process.Resize(cols, rows);
  }
  bool WaitExit(int timeout_ms = 5000) {
    const bool exited = process.WaitExit(timeout_ms);
    Sync();
    return exited;
  }
  void CloseCleanly(std::string_view keys = "\x04") {
    CHECK(Write(keys));
    REQUIRE(WaitExit(5000));
    CHECK(process.exit_code() == 0);
  }
};

std::string RepeatBoxRule(int count) {
  std::string rule;
  rule.reserve(static_cast<std::size_t>(count) * 3);
  for (int i = 0; i < count; ++i) rule += "\xe2\x94\x80";
  return rule;
}

}  // namespace

TEST_CASE(
    "TUI E2E: non-TTY invocation displays usage without terminal controls") {
  const auto non_tty = RunPike({}, {"PIKE_PROVIDER=mock"});
  CHECK(non_tty.exit_code == 0);
  CHECK(non_tty.stdout_text.find("Usage:") != std::string::npos);
  CHECK(non_tty.stdout_text.find('\x1b') == std::string::npos);
}

TEST_CASE(
    "TUI E2E: fullscreen exit restores the main screen and prints the "
    "transcript") {
  TempDir config;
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

  screen.CloseCleanly();
  CHECK_FALSE(screen.vt.AltScreen());
  CHECK(screen.vt.CursorVisible());
  CHECK(screen.vt.Contains("hello pty"));
}

TEST_CASE(
    "TUI E2E: --tui-mode regular stays on main screen and clear-and-replays") {
  TempDir config, workspace, script_dir;
  std::string file_body;
  for (int i = 1; i <= 12; ++i) {
    file_body += "REG-" + (i < 10 ? std::string{"0"} : std::string{}) +
                 std::to_string(i) + "\\n";
  }
  WriteTurns(
      script_dir.Path(),
      std::array{
          ToolCallTurn({{.id = "call_reg_write",
                         .name = "write",
                         .arguments = R"({"path":"reg.txt","content":")" +
                                      file_body + R"("})"}}),
          ChatTurn("done regular"),
      });

  PtyScreen screen{{"--tui-mode", "regular"},
                   TuiEnv(config, workspace.Path(),
                          {"PIKE_MOCK_SSE_DIR=" + script_dir.Path()}),
                   workspace.Path(),
                   100,
                   30};
  REQUIRE(screen.WaitUntil(
      [](const VirtualTerminal& vt) { return vt.Contains("type a prompt"); }));
  CHECK_FALSE(screen.vt.AltScreen());

  CHECK(screen.Write("first turn\r"));
  REQUIRE(screen.WaitUntil([](const VirtualTerminal& vt) {
    return vt.Contains("REG-01") && vt.Contains("done regular");
  }));
  CHECK_FALSE(screen.vt.AltScreen());
  CHECK_FALSE(screen.vt.Contains("REG-12"));
  CHECK(screen.vt.HasOsc("133;A"));

  CHECK(screen.Write("\x0f"));
  REQUIRE(screen.WaitUntil([](const VirtualTerminal& vt) {
    return vt.Contains("REG-12") && vt.Contains("done regular");
  }));
  CHECK_FALSE(screen.vt.AltScreen());

  const std::string wide_rule = RepeatBoxRule(110);
  REQUIRE_FALSE(screen.vt.Contains(wide_rule));
  REQUIRE(screen.Resize(120, 30));
  REQUIRE_FALSE(screen.vt.Contains(wide_rule));
  REQUIRE(screen.WaitUntil([&](const VirtualTerminal& vt) {
    return vt.Contains(wide_rule) && vt.Contains("REG-12") &&
           vt.Contains("done regular");
  }));
  CHECK_FALSE(screen.vt.AltScreen());

  screen.CloseCleanly();
  CHECK_FALSE(screen.vt.AltScreen());
}

TEST_CASE("TUI E2E: Escape interrupts an in-flight tool run") {
  TempDir config, workspace, script_dir;
  WriteTurns(script_dir.Path(),
             std::array{BashTurn("call_slow", R"({"command":"sleep 10"})"),
                        ChatTurn("should not arrive")});

  PtyScreen screen{{},
                   TuiEnv(config, workspace.Path(),
                          {"PIKE_MOCK_SSE_DIR=" + script_dir.Path()}),
                   workspace.Path()};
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
  screen.CloseCleanly("\x15\x04");
}

TEST_CASE("TUI E2E: --session restores history and -r opens session picker") {
  TempDir config, data;
  const std::string session_dir = data.Path() + "/sessions";
  const auto env = TuiEnv(config, {}, {"PIKE_SESSION_DIR=" + session_dir});

  REQUIRE(RunPike({"-p", "remember this"}, env).exit_code == 0);
  const auto listed = pike::session::ListPersistedSessions(session_dir);
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);

  auto verify_pty = [&](const std::vector<std::string>& args,
                        std::string_view w1, std::string_view w2,
                        std::string_view close_keys) {
    auto p = OpenPtySession(args, env);
    CHECK(p.WaitFor(w1, 5000));
    CHECK(p.WaitFor(w2, 5000));
    CHECK(p.Write(close_keys));
    CHECK(p.WaitExit(5000));
    CHECK(p.exit_code() == 0);
  };
  verify_pty({"--session", (*listed)[0].session_id}, "remember this",
             "Hello from the pike mock adapter.", "\x04");
  verify_pty({"-r"}, "Select session", "remember this", "\x1b\x04");
}

TEST_CASE("TUI E2E: Project Trust prompt unlocks .pike resources") {
  TempDir config, workspace;
  CreateDirectories(workspace.Path() + "/.pike");
  WriteFile(workspace.Path() + "/.pike/config.json",
            R"({"default_thinking":"medium"})");

  auto p =
      OpenPtySession({}, TuiEnv(config, workspace.Path()), workspace.Path());
  REQUIRE(p.WaitFor("Trust this project?", 5000));
  CHECK(p.Write("\r"));
  REQUIRE(p.WaitFor("medium", 5000));
  CHECK(p.Write("\x04"));
  CHECK(p.WaitExit(5000));
  CHECK(p.exit_code() == 0);
}

TEST_CASE("TUI E2E: Ctrl+G returns external editor changes to the prompt") {
  TempDir config;
  const std::string editor_script = config.Path() + "/fake-editor.sh";
  WriteFile(editor_script, "#!/bin/sh\nprintf 'edited-by-external' > \"$1\"\n");
  REQUIRE(::chmod(editor_script.c_str(), 0700) == 0);

  auto p = OpenPtySession({}, TuiEnv(config, {}, {"EDITOR=" + editor_script}));
  REQUIRE(p.WaitFor("type a prompt", 5000));
  CHECK(p.Write("\x07"));
  CHECK(p.WaitFor("edited-by-external", 5000));
  CHECK(p.Write("\x15\x04"));
  CHECK(p.WaitExit(5000));
  CHECK(p.exit_code() == 0);
}

TEST_CASE("TUI E2E: slow MCP startup leaves the terminal responsive to exit") {
  TempDir config;
  const std::string mcp_path = config.Path() + "/mcp.json";
  WriteFile(mcp_path, MakeFakeProjectMcpJson("slow", "slow-init", "direct"));
  auto p =
      OpenPtySession({}, TuiEnv(config, {}, {"PIKE_MCP_CONFIG=" + mcp_path}));
  CHECK(p.WaitFor("type a prompt", 2500));
  CHECK(p.Write("\x04"));
  CHECK(p.WaitExit(5000));
  CHECK(p.exit_code() == 0);
}

TEST_CASE("TUI E2E: widening the terminal repaints the full viewport") {
  TempDir config, workspace;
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
  screen.CloseCleanly("\x03\x04");
}

TEST_CASE("TUI E2E: SIGTERM and SIGHUP cleanly restore terminal modes") {
  for (const int signo : {SIGTERM, SIGHUP}) {
    CAPTURE(signo);
    TempDir config;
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
    TempDir config;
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
  TempDir config;
  const std::string ready_path = config.Path() + "/editor-ready";
  const std::string release_path = config.Path() + "/editor-release";
  const std::string editor_script = config.Path() + "/blocking-editor.sh";
  WriteFile(editor_script,
            "#!/bin/sh\n: > \"" + ready_path + "\"\ni=0\nwhile [ ! -e \"" +
                release_path +
                "\" ] && [ \"$i\" -lt 200 ]; do\n  sleep 0.02\n  i=$((i + "
                "1))\ndone\n");
  REQUIRE(::chmod(editor_script.c_str(), 0700) == 0);

  PtyScreen screen{{}, TuiEnv(config, {}, {"EDITOR=" + editor_script})};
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
