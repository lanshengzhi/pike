#include "PikeE2ERunner.hpp"
#include "PtyHarness.hpp"
#include "TestDsl.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <sys/stat.h>

#include <array>

namespace {

using namespace pike::test;
using namespace pike::test::sse;

std::vector<std::string> TuiEnv(const TempDir& cfg, std::string_view ws = {},
                                std::initializer_list<std::string> extra = {}) {
  std::vector<std::string> env{
      "PIKE_PROVIDER=mock",
      "TERM=xterm-256color",
      "PATH=/usr/local/bin:/usr/bin:/bin",
      "HOME=/tmp",
      "PIKE_CONFIG_DIR=" + cfg.Path(),
      "PIKE_DATA_DIR=" + cfg.Path() + "/data",
      "PIKE_WORKSPACE=" + (ws.empty() ? cfg.Path() : std::string{ws})};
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
  bool Write(std::string_view b) { return process.Write(b); }
  template <typename Pred>
  bool WaitUntil(Pred&& p, int ms = 5000) {
    return process.WaitUntil(
        [&](const std::string&) {
          Sync();
          return p(vt);
        },
        ms);
  }
  bool WaitReady(bool alt = true) {
    return WaitUntil([alt](const VirtualTerminal& v) {
      return (!alt || v.AltScreen()) && v.Contains("type a prompt");
    });
  }
  bool Resize(int c, int r) {
    Sync();
    vt.Resize(c, r);
    return process.Resize(c, r);
  }
  bool WaitExit(int ms = 5000) {
    const bool e = process.WaitExit(ms);
    Sync();
    return e;
  }
  void CloseCleanly(std::string_view keys = "\x04") {
    CHECK(Write(keys));
    REQUIRE(WaitExit(5000));
    CHECK(process.exit_code() == 0);
  }
};

std::string RepeatBoxRule(int n) {
  std::string r;
  r.reserve(static_cast<std::size_t>(n) * 3);
  for (int i = 0; i < n; ++i) r += "\xe2\x94\x80";
  return r;
}

}  // namespace

TEST_CASE("TUI E2E: non-TTY usage, fullscreen, regular mode, resize, abort") {
  SUBCASE("non-TTY usage and fullscreen exit restores main screen") {
    const auto non_tty = RunPike({}, {"PIKE_PROVIDER=mock"});
    CHECK(non_tty.exit_code == 0);
    CheckHas(non_tty.stdout_text, "Usage:");
    CHECK(non_tty.stdout_text.find('\x1b') == std::string::npos);

    TempDir cfg;
    PtyScreen scr{{}, TuiEnv(cfg)};
    REQUIRE(scr.WaitReady());
    CHECK(scr.Write("hello pty\r"));
    REQUIRE(scr.WaitUntil([](const auto& vt) {
      return vt.Contains("hello pty") &&
             vt.Contains("Hello from the pike mock adapter.");
    }));
    CHECK(scr.vt.AltScreen());
    scr.CloseCleanly();
    CHECK_FALSE(scr.vt.AltScreen());
    CHECK(scr.vt.CursorVisible());
    CHECK(scr.vt.Contains("hello pty"));
  }

  SUBCASE("--tui-mode regular stays on main screen, expands, and resizes") {
    TempDir cfg, ws, sdir;
    std::string body;
    for (int i = 1; i <= 12; ++i)
      body += "REG-" + (i < 10 ? std::string{"0"} : std::string{}) +
              std::to_string(i) + "\\n";
    WriteTurns(
        sdir.Path(),
        std::array{
            ToolCallTurn({{.id = "w",
                           .name = "write",
                           .arguments = R"({"path":"reg.txt","content":")" +
                                        body + R"("})"}}),
            ChatTurn("done regular")});
    PtyScreen scr{{"--tui-mode", "regular"},
                  TuiEnv(cfg, ws.Path(), {"PIKE_MOCK_SSE_DIR=" + sdir.Path()}),
                  ws.Path(),
                  100,
                  30};
    REQUIRE(scr.WaitReady(false));
    CHECK_FALSE(scr.vt.AltScreen());
    CHECK(scr.Write("first turn\r"));
    REQUIRE(scr.WaitUntil([](const auto& vt) {
      return vt.Contains("write reg.txt") && vt.Contains("done regular");
    }));
    CHECK_FALSE(scr.vt.AltScreen());
    CHECK_FALSE(scr.vt.Contains("REG-01"));
    CHECK_FALSE(scr.vt.Contains("REG-12"));
    CHECK(scr.vt.HasOsc("133;A"));

    CHECK(scr.Write("\x0f"));
    REQUIRE(scr.WaitUntil([](const auto& vt) {
      return vt.Contains("REG-01") && vt.Contains("REG-12") &&
             vt.Contains("done regular");
    }));
    CHECK_FALSE(scr.vt.AltScreen());

    const std::string wide = RepeatBoxRule(110);
    REQUIRE_FALSE(scr.vt.Contains(wide));
    REQUIRE(scr.Resize(120, 30));
    REQUIRE_FALSE(scr.vt.Contains(wide));
    REQUIRE(scr.WaitUntil([&](const auto& vt) {
      return vt.Contains(wide) && vt.Contains("REG-12") &&
             vt.Contains("done regular");
    }));
    CHECK_FALSE(scr.vt.AltScreen());
    scr.CloseCleanly();
    CHECK_FALSE(scr.vt.AltScreen());
  }

  SUBCASE("Escape interrupts slow tool and widening repaints full viewport") {
    TempDir cfg, ws, sdir;
    WriteTurns(sdir.Path(),
               std::array{BashTurn("s", R"({"command":"sleep 10"})"),
                          ChatTurn("should not arrive")});
    PtyScreen scr{{},
                  TuiEnv(cfg, ws.Path(), {"PIKE_MOCK_SSE_DIR=" + sdir.Path()}),
                  ws.Path()};
    REQUIRE(scr.WaitReady(false));
    CHECK(scr.Write("run slow\r"));
    REQUIRE(
        scr.WaitUntil([](const auto& vt) { return vt.Contains("sleep 10"); }));
    CHECK(scr.Write("\x1b"));
    REQUIRE(
        scr.WaitUntil([](const auto& vt) { return vt.Contains("aborted"); }));
    CHECK_FALSE(scr.vt.Contains("Error:"));
    CHECK_FALSE(scr.vt.Contains("should not arrive"));
    scr.CloseCleanly("\x15\x04");

    const std::vector<std::string> env = {
        "TERM=xterm-256color",          "HOME=" + cfg.Path(),
        "PIKE_AGENT_DIR=" + cfg.Path(), "PIKE_CONFIG_DIR=" + cfg.Path(),
        "PIKE_DATA_DIR=" + cfg.Path(),  "PIKE_STATE_DIR=" + cfg.Path(),
        "PIKE_WORKSPACE=" + ws.Path()};
    PtyScreen wscr{{}, env, ws.Path(), 80, 24};
    const std::string r60 = RepeatBoxRule(60), r140 = RepeatBoxRule(140);
    REQUIRE(wscr.WaitUntil(
        [&](const auto& vt) { return vt.AltScreen() && vt.Contains(r60); }));
    REQUIRE_FALSE(wscr.vt.Contains(r140));
    REQUIRE(wscr.Resize(160, 24));
    REQUIRE(wscr.WaitUntil([&](const auto& vt) { return vt.Contains(r140); },
                           3000));
    wscr.CloseCleanly("\x03\x04");
  }
}

TEST_CASE("TUI E2E: resume, trust, external editor, slow MCP, signals, HUP") {
  SUBCASE("--session/-r, Project Trust, Ctrl+G editor, and slow MCP startup") {
    TempDir cfg, data, ws;
    const std::string sdir = data.Path() + "/sessions";
    const auto env = TuiEnv(cfg, {}, {"PIKE_SESSION_DIR=" + sdir});
    REQUIRE(RunPike({"-p", "remember this"}, env).exit_code == 0);
    const auto ls = pike::session::ListPersistedSessions(sdir);
    REQUIRE(ls.has_value());
    REQUIRE(ls->size() == 1);
    auto check_pty = [&](const std::vector<std::string>& args,
                         const std::vector<std::string>& e,
                         const std::string& cwd, std::string_view w1,
                         std::string_view send, std::string_view w2,
                         std::string_view close, int t1 = 5000) {
      auto p = OpenPtySession(args, e, cwd);
      CHECK(p.WaitFor(w1, t1));
      if (!send.empty()) CHECK(p.Write(send));
      if (!w2.empty()) CHECK(p.WaitFor(w2, 5000));
      CHECK(p.Write(close));
      CHECK(p.WaitExit(5000));
      CHECK(p.exit_code() == 0);
    };
    check_pty({"--session", (*ls)[0].session_id}, env, "", "remember this", "",
              "Hello from the pike mock adapter.", "\x04");
    check_pty({"-r"}, env, "", "Select session", "", "remember this",
              "\x1b\x04");

    CreateDirectories(ws.Path() + "/.pike");
    WriteFile(ws.Path() + "/.pike/config.json",
              R"({"default_thinking":"medium"})");
    auto trust = OpenPtySession({}, TuiEnv(cfg, ws.Path()), ws.Path());
    REQUIRE(trust.WaitFor("Trust this project?", 5000));
    REQUIRE(trust.Write("\r"));
    CHECK_FALSE(trust.WaitFor("medium", 550));
    REQUIRE(trust.Write("\r"));
    REQUIRE(trust.WaitFor("medium", 5000));
    REQUIRE(trust.Write("\x03\x04"));
    CHECK(trust.WaitExit(5000));
    CHECK(trust.exit_code() == 0);

    const std::string ed = cfg.Path() + "/fake-editor.sh";
    WriteFile(ed, "#!/bin/sh\nprintf 'edited-by-external' > \"$1\"\n");
    REQUIRE(::chmod(ed.c_str(), 0700) == 0);
    check_pty({}, TuiEnv(cfg, {}, {"EDITOR=" + ed}), "", "type a prompt",
              "\x07", "edited-by-external", "\x15\x04");

    const std::string mcp = cfg.Path() + "/mcp.json";
    WriteFile(mcp, MakeFakeProjectMcpJson("slow", "slow-init", "direct"));
    check_pty({}, TuiEnv(cfg, {}, {"PIKE_MCP_CONFIG=" + mcp}), "",
              "type a prompt", "", "", "\x04", 2500);
  }

  SUBCASE("SIGTERM/SIGHUP, PTY master close, and SIGTERM during editor") {
    for (const int sig : {SIGTERM, SIGHUP}) {
      CAPTURE(sig);
      TempDir cfg;
      PtyScreen scr{{}, TuiEnv(cfg)};
      REQUIRE(scr.WaitReady());
      CheckHas(scr.process.output(), "\x1b[>5u\x1b[?u");
      CheckLacks(scr.process.output(), "\x1b[>7u");
      REQUIRE(scr.process.Signal(sig));
      REQUIRE(scr.WaitExit(5000));
      CHECK(scr.process.exit_code() == 128 + sig);
      CHECK_FALSE(scr.vt.AltScreen());
      CHECK(scr.vt.CursorVisible());
      CheckHas(scr.process.output(), "\x1b[<u");
    }

    for (int attempt = 0; attempt < 4; ++attempt) {
      CAPTURE(attempt);
      TempDir cfg;
      PtyScreen scr{{}, TuiEnv(cfg)};
      REQUIRE(scr.WaitReady());
      scr.process.CloseMaster();
      REQUIRE(scr.WaitExit(5000));
      CHECK(scr.process.exit_code() == 128 + SIGHUP);
    }

    TempDir cfg;
    const std::string rdy = cfg.Path() + "/editor-ready",
                      rel = cfg.Path() + "/editor-release",
                      ed = cfg.Path() + "/blocking-editor.sh";
    WriteFile(ed, "#!/bin/sh\n: > \"" + rdy + "\"\ni=0\nwhile [ ! -e \"" + rel +
                      "\" ] && [ \"$i\" -lt 200 ]; do\n  sleep 0.02\n  i=$((i "
                      "+ 1))\ndone\n");
    REQUIRE(::chmod(ed.c_str(), 0700) == 0);
    PtyScreen scr{{}, TuiEnv(cfg, {}, {"EDITOR=" + ed})};
    REQUIRE(scr.WaitReady());
    REQUIRE(scr.Write("\x07"));
    REQUIRE(scr.WaitUntil([&](const auto& vt) {
      std::error_code ec;
      return !vt.AltScreen() && std::filesystem::exists(rdy, ec);
    }));
    const std::size_t off = scr.process.output().size();
    REQUIRE(scr.process.Signal(SIGTERM));
    WriteFile(rel, "go\n");
    REQUIRE(scr.WaitExit(5000));
    CHECK(scr.process.exit_code() == 128 + SIGTERM);
    CHECK_FALSE(scr.vt.AltScreen());
    CHECK(scr.vt.CursorVisible());
    CheckHas(scr.process.output(), "\x1b[<u");
    const std::string_view tail =
        std::string_view{scr.process.output()}.substr(off);
    CheckLacks(tail, "\x1b[?1049h");
    CheckLacks(tail, "\x1b[>5u");
  }

  SUBCASE("native Linux wl-copy and xsel clipboard writes work end-to-end") {
    auto make_clip_env = [](const TempDir& cfg, const std::string& bin_path,
                            const std::string& sdir_path,
                            std::initializer_list<std::string> extra) {
      std::vector<std::string> env{
          "PIKE_PROVIDER=mock",
          "TERM=xterm-256color",
          "PATH=" + bin_path + ":/usr/local/bin:/usr/bin:/bin",
          "HOME=/tmp",
          "PIKE_CONFIG_DIR=" + cfg.Path(),
          "PIKE_DATA_DIR=" + cfg.Path() + "/data",
          "PIKE_WORKSPACE=" + cfg.Path(),
          "PIKE_CLIPBOARD_OSC52=0",
          "PIKE_MOCK_SSE_DIR=" + sdir_path};
      for (const auto& e : extra) env.push_back(e);
      return env;
    };

    // 1. Wayland: fake wl-copy receives >100KB payload and spawns a lingering
    // background child to prove stdout/stderr redirection avoids hanging.
    {
      TempDir cfg, bin, sdir;
      const std::string big(110000, 'K');
      const std::string dump = cfg.Path() + "/wl-clip.txt";
      const std::string wl_copy = bin.Path() + "/wl-copy";
      WriteFile(wl_copy,
                "#!/bin/sh\ncat > \"" + dump + "\"\n(sleep 2) &\nexit 0\n");
      REQUIRE(::chmod(wl_copy.c_str(), 0700) == 0);
      WriteTurns(sdir.Path(), std::array{ChatTurn(big)});

      PtyScreen scr{{},
                    make_clip_env(cfg, bin.Path(), sdir.Path(),
                                  {"WAYLAND_DISPLAY=wayland-test"}),
                    cfg.Path()};
      REQUIRE(scr.WaitReady());
      CHECK(scr.Write("emit big\r"));
      REQUIRE(
          scr.WaitUntil([](const auto& vt) { return vt.Contains("KKKKKK"); }));
      CHECK(scr.Write("/copy\r"));
      REQUIRE(scr.WaitUntil([](const auto& vt) {
        return vt.Contains("copied last assistant message (110000 bytes)");
      }));
      CHECK(ReadFile(dump) == big);
      CHECK(scr.vt.CountOscPrefix("52;c;") == 0U);
      scr.CloseCleanly();
    }

    // 2. X11 fallback: when xclip fails/unavailable, xsel --clipboard --input
    // is used.
    {
      TempDir cfg, bin, sdir;
      const std::string dump = cfg.Path() + "/xsel-clip.txt";
      const std::string args_dump = cfg.Path() + "/xsel-args.txt";
      const std::string xclip = bin.Path() + "/xclip";
      WriteFile(xclip, "#!/bin/sh\nexit 127\n");
      REQUIRE(::chmod(xclip.c_str(), 0700) == 0);
      const std::string xsel = bin.Path() + "/xsel";
      WriteFile(xsel, "#!/bin/sh\nprintf '%s\\n' \"$*\" > \"" + args_dump +
                          "\"\ncat > \"" + dump + "\"\nexit 0\n");
      REQUIRE(::chmod(xsel.c_str(), 0700) == 0);
      WriteTurns(sdir.Path(), std::array{ChatTurn("hello xsel clipboard")});

      PtyScreen scr{
          {},
          make_clip_env(cfg, bin.Path(), sdir.Path(), {"DISPLAY=:99"}),
          cfg.Path()};
      REQUIRE(scr.WaitReady());
      CHECK(scr.Write("say xsel\r"));
      REQUIRE(scr.WaitUntil(
          [](const auto& vt) { return vt.Contains("hello xsel clipboard"); }));
      CHECK(scr.Write("/copy\r"));
      REQUIRE(scr.WaitUntil([](const auto& vt) {
        return vt.Contains("copied last assistant message (20 bytes)");
      }));
      CHECK(ReadFile(dump) == "hello xsel clipboard");
      CHECK(ReadFile(args_dump) == "--clipboard --input\n");
      scr.CloseCleanly();
    }
  }
}
