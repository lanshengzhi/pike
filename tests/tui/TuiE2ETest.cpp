#include "PikeE2ERunner.hpp"
#include "PtyHarness.hpp"
#include "TestUtils.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <doctest/doctest.h>

#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace {

using pike::test::OpenPtySession;
using pike::test::RunPike;
using pike::test::RunResult;
using pike::test::TempDir;
using pike::test::WriteFile;

std::string JsonEscape(std::string_view value) {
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
        JsonEscape(text) + "\"},\"finish_reason\":null}]}\n\n";
  }
  for (std::size_t i = 0; i < calls.size(); ++i) {
    sse +=
        "data: {\"id\":\"chatcmpl-tui\",\"choices\":[{\"index\":0,\"delta\":{"
        "\"tool_calls\":[{\"index\":" +
        std::to_string(i) + ",\"id\":\"" + calls[i].id +
        "\",\"type\":\"function\",\"function\":{\"name\":\"" + calls[i].name +
        "\",\"arguments\":\"" + JsonEscape(calls[i].arguments) +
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

constexpr const char* kEnterAltScreen = "\x1b[?1049h";

}  // namespace

TEST_CASE("TUI E2E: fullscreen launch, exit transcript, and non-TTY fallback") {
  const RunResult non_tty = RunPike({}, {"PIKE_PROVIDER=mock"});
  CHECK(non_tty.exit_code == 0);
  CHECK(non_tty.stdout_text.find("Usage:") != std::string::npos);
  CHECK(non_tty.stdout_text.find("\x1b[?2026h") == std::string::npos);

  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process = OpenPtySession({}, TuiEnv(config));
  REQUIRE(process.WaitFor("type a prompt", 5000));
  CHECK(process.Write("hello pty\r"));
  CHECK(process.WaitFor("hello pty", 5000));
  CHECK(process.WaitFor("ready", 5000));
  CHECK(process.Write("\x04"));
  CHECK(process.WaitExit(5000));

  CHECK(process.exit_code() == 0);
  CHECK(process.output().find(kEnterAltScreen) != std::string::npos);
  const std::size_t exit_alt = process.output().find("\x1b[?1049l");
  REQUIRE(exit_alt != std::string::npos);
  CHECK(process.output().find("\x1b[?25h") != std::string::npos);
  CHECK(process.output().find("hello pty", exit_alt) != std::string::npos);
}

TEST_CASE(
    "TUI E2E: --tui-mode regular stays on main screen and clear-and-replays") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  auto process =
      OpenPtySession({"--tui-mode", "regular"}, TuiEnv(config), {}, 100, 30);
  REQUIRE(process.WaitFor("type a prompt", 5000));

  CHECK(process.Write("first turn\r"));
  CHECK(process.WaitFor("Hello from the pike mock adapter.", 5000));
  CHECK(process.WaitFor("ready", 5000));
  CHECK(process.output().find("\x1b]133;A\x07") != std::string::npos);

  CHECK(process.Write("\x0f"));  // Ctrl+O toggles tool folding.
  CHECK(process.WaitFor("tool outputs expanded", 5000));
  CHECK(process.output().find("\x1b[2J\x1b[H\x1b[3J") != std::string::npos);

  const std::size_t before_resize = process.output().size();
  REQUIRE(process.Resize(75, 24));
  CHECK(process.WaitForCount("\x1b[2J\x1b[H\x1b[3J", 2, 3000));
  CHECK(process.output().find("\x1b[2J\x1b[H\x1b[3J", before_resize) !=
        std::string::npos);

  CHECK(process.Write("\x04"));
  CHECK(process.WaitExit(5000));
  CHECK(process.exit_code() == 0);
  CHECK(process.output().find(kEnterAltScreen) == std::string::npos);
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
  auto process = OpenPtySession({}, env, workspace.Path());
  REQUIRE(process.WaitFor("type a prompt", 5000));

  CHECK(process.Write("run slow\r"));
  CHECK(process.WaitFor("sleep 10", 5000));
  CHECK(process.Write("\x1b"));
  CHECK(process.WaitFor("prompt run interrupted", 5000));
  CHECK(process.WaitFor("aborted", 5000));
  CHECK(process.output().find("Error:") == std::string::npos);

  CHECK(process.Write("\x15\x04"));
  CHECK(process.WaitExit(5000));
  CHECK(process.exit_code() == 0);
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
  REQUIRE(std::system(("mkdir -p '" + workspace.Path() + "/.pike'").c_str()) ==
          0);
  WriteFile(workspace.Path() + "/.pike/config.json",
            R"({"default_thinking":"medium"})");

  auto process =
      OpenPtySession({}, TuiEnv(config, workspace.Path()), workspace.Path());
  REQUIRE(process.WaitFor("Trust this project?", 5000));
  CHECK(process.Write("\r"));
  REQUIRE(process.WaitFor("reloaded resources (trust=trusted", 5000));
  REQUIRE(process.WaitFor("medium", 5000));

  CHECK(process.Write("\x04"));
  CHECK(process.WaitExit(5000));
  CHECK(process.exit_code() == 0);
}

TEST_CASE("TUI E2E: Ctrl+G external editor suspends/resumes RawTerminal") {
  TempDir config{"/tmp/pike-tui-config-XXXXXX"};
  const std::string editor_script = config.Path() + "/fake-editor.sh";
  WriteFile(editor_script, "#!/bin/sh\nprintf 'edited-by-external' > \"$1\"\n");
  REQUIRE(std::system(("chmod +x '" + editor_script + "'").c_str()) == 0);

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

TEST_CASE(
    "TUI E2E: slow MCP startup and SIGWINCH resize with threaded OffloadPool") {
  SUBCASE(
      "slow MCP startup does not block initial frame render or clean exit") {
    TempDir config{"/tmp/pike-tui-async-mcp-XXXXXX"};
    const std::string mcp_path = config.Path() + "/mcp.json";
    WriteFile(mcp_path, std::string{R"({"mcp_servers":{"slow":{"command":")"} +
                            PIKE_FAKE_MCP_SERVER_BIN +
                            R"(","args":["slow-init"],"exposure":"direct"}}})");
    std::vector<std::string> env = TuiEnv(config);
    env.push_back("PIKE_MCP_CONFIG=" + mcp_path);
    auto process = OpenPtySession({}, env);
    CHECK(process.WaitFor("type a prompt", 2500));
    CHECK(process.Write("\x04"));
    CHECK(process.WaitExit(5000));
    CHECK(process.exit_code() == 0);
  }

  SUBCASE(
      "widening terminal repaints to full width with threaded OffloadPool") {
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
    auto process = OpenPtySession({}, env, workspace.Path(), 80, 24);
    REQUIRE(process.WaitFor("\x1b[?2026l", 5000));
    std::size_t frames = 0;
    for (std::size_t at = process.output().find("\x1b[?2026h");
         at != std::string::npos;
         at = process.output().find("\x1b[?2026h", at + 1)) {
      ++frames;
    }
    const std::size_t before = process.output().size();
    REQUIRE(process.Resize(160, 24));
    REQUIRE(process.WaitForCount("\x1b[?2026l", frames + 1, 3000));
    std::string wide_rule;
    for (int i = 0; i < 140; ++i) wide_rule += "\xe2\x94\x80";
    auto strip_ansi = [](std::string_view input) {
      std::string out;
      out.reserve(input.size());
      for (std::size_t i = 0; i < input.size();) {
        if (input[i] == '\x1b' && i + 1 < input.size() && input[i + 1] == '[') {
          i += 2;
          while (i < input.size() &&
                 !(static_cast<unsigned char>(input[i]) >= 0x40 &&
                   static_cast<unsigned char>(input[i]) <= 0x7e)) {
            ++i;
          }
          if (i < input.size()) ++i;
          continue;
        }
        out.push_back(input[i++]);
      }
      return out;
    };
    CHECK(strip_ansi(process.output().substr(before)).find(wide_rule) !=
          std::string::npos);
    CHECK(process.Write("\x03\x04"));
    CHECK(process.WaitExit(5000));
    CHECK(process.exit_code() == 0);
  }
}
