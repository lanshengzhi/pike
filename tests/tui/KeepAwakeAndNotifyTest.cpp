#include <doctest/doctest.h>

#include "KeepAwake.hpp"
#include "TerminalCapabilities.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ImageUtils.hpp"

#include <cerrno>
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <vector>

namespace {

using pike::EventLoop;
using pike::tui::EnvLookup;
using pike::tui::FormatCompletionNotification;
using pike::tui::KeepAwake;
using pike::tui::KeepAwakeConfig;
using namespace std::chrono_literals;

EnvLookup MakeEnvLookup(const std::map<std::string, std::string>& env) {
  return [&env](std::string_view key) -> std::optional<std::string> {
    if (const auto it = env.find(std::string{key}); it != env.end()) {
      return it->second;
    }
    return std::nullopt;
  };
}

void PumpUntilChildrenReaped(EventLoop& loop) {
  int status = 0;
  for (int beat = 0; beat < 100; ++beat) {
    errno = 0;
    const pid_t reaped = ::waitpid(-1, &status, WNOHANG);
    if (reaped == -1 && errno == ECHILD) {
      break;
    }
    const pike::OpId done = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(5ms,
                                  [&loop, done]() { loop.Complete(done); });
    (void)loop.RunUntil(done, EventLoop::Now() + 1s);
  }
  const pike::OpId done = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(5ms, [&loop, done]() { loop.Complete(done); });
  (void)loop.RunUntil(done, EventLoop::Now() + 1s);
}

}  // namespace

TEST_CASE("TerminalNotify: PIKE_NOTIFY selection matrix") {
  constexpr std::string_view kBel = "\x07";
  constexpr std::string_view kOsc9 = "\x1b]9;pike: ready\x07";
  constexpr std::string_view kTmuxOsc9 =
      "\x1bPtmux;\x1b\x1b]9;pike: ready\x07\x1b\\";

  // Non-TTY always disables notifications.
  {
    const std::map<std::string, std::string> env = {
        {"TERM", "xterm-256color"},
        {"TERM_PROGRAM", "ghostty"},
        {"PIKE_NOTIFY", "osc9"},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/false, MakeEnvLookup(env))
              .empty());
  }

  // TERM=dumb disables notifications.
  {
    const std::map<std::string, std::string> env = {
        {"TERM", "dumb"},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(env))
              .empty());
  }

  // PIKE_NOTIFY=off disables notifications (case-insensitive).
  {
    const std::map<std::string, std::string> env = {
        {"TERM", "xterm-256color"},
        {"TERM_PROGRAM", "ghostty"},
        {"PIKE_NOTIFY", "OFF"},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(env))
              .empty());
  }

  // Explicit bel overrides OSC 9 terminals.
  {
    const std::map<std::string, std::string> env = {
        {"TERM", "xterm-256color"},
        {"TERM_PROGRAM", "WezTerm"},
        {"PIKE_NOTIFY", "bel"},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(env)) ==
          kBel);
  }

  // Explicit osc9 without TMUX emits raw OSC 9; with TMUX wraps in DCS.
  {
    std::map<std::string, std::string> env = {
        {"TERM", "xterm-256color"},
        {"PIKE_NOTIFY", "osc9"},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(env)) ==
          kOsc9);

    env["TMUX"] = "/tmp/tmux-1000/default,1234,0";
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(env)) ==
          kTmuxOsc9);
  }

  // Auto mode under TMUX selects BEL even if outer terminal supports OSC 9.
  {
    const std::map<std::string, std::string> env = {
        {"TERM", "tmux-256color"},
        {"TERM_PROGRAM", "ghostty"},
        {"TMUX", "/tmp/tmux-1000/default,1234,0"},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(env)) ==
          kBel);
  }

  // Auto mode positive detection for OSC 9 terminals.
  for (const char* prog : {"iTerm.app", "ghostty", "WezTerm", "WarpTerminal"}) {
    const std::map<std::string, std::string> env = {
        {"TERM", "xterm-256color"},
        {"TERM_PROGRAM", prog},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(env)) ==
          kOsc9);
  }
  for (const char* var : {"GHOSTTY_RESOURCES_DIR", "GHOSTTY_BIN_DIR",
                          "WEZTERM_EXECUTABLE", "WEZTERM_PANE"}) {
    const std::map<std::string, std::string> env = {
        {"TERM", "xterm-256color"},
        {var, "/some/value"},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(env)) ==
          kOsc9);
  }

  // Kitty and generic xterm fall back to BEL so Kitty does not swallow OSC 9.
  {
    const std::map<std::string, std::string> kitty = {
        {"TERM", "xterm-kitty"},
        {"TERM_PROGRAM", "kitty"},
        {"KITTY_WINDOW_ID", "1"},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(kitty)) ==
          kBel);

    const std::map<std::string, std::string> xterm = {
        {"TERM", "xterm-256color"},
        {"PIKE_NOTIFY", "auto"},
    };
    CHECK(FormatCompletionNotification(/*is_tty=*/true, MakeEnvLookup(xterm)) ==
          kBel);
  }
}

TEST_CASE("KeepAwake: opt-out via PIKE_KEEP_AWAKE and non-TTY") {
  EventLoop loop;

  // Non-TTY disables keep-awake.
  {
    KeepAwakeConfig cfg;
    cfg.is_tty = false;
    cfg.inhibit_candidates = {"/bin/sh"};
    cfg.argv_builder = [](std::string_view, std::string_view sleep_path, bool) {
      return std::vector<std::string>{std::string{sleep_path}, "60"};
    };
    KeepAwake ka{loop, cfg};
    CHECK_FALSE(ka.IsEnabled());
    ka.Acquire();
    CHECK_FALSE(ka.held());
    CHECK_FALSE(ka.active());
    CHECK(ka.spawn_count() == 0);
  }

  // PIKE_KEEP_AWAKE=0 / false / off opt out cleanly.
  for (const char* val : {"0", "false", "off", "OFF", "False"}) {
    const std::map<std::string, std::string> env = {
        {"PIKE_KEEP_AWAKE", val},
    };
    KeepAwakeConfig cfg;
    cfg.is_tty = true;
    cfg.env_lookup = MakeEnvLookup(env);
    cfg.inhibit_candidates = {"/bin/sh"};
    cfg.argv_builder = [](std::string_view, std::string_view sleep_path, bool) {
      return std::vector<std::string>{std::string{sleep_path}, "60"};
    };
    KeepAwake ka{loop, cfg};
    CHECK_FALSE(ka.IsEnabled());
    ka.Acquire();
    CHECK_FALSE(ka.held());
    CHECK_FALSE(ka.active());
    CHECK(ka.spawn_count() == 0);
  }
}

TEST_CASE("KeepAwake: idempotent acquire/release and destruction cleanup") {
  EventLoop loop;
  const std::map<std::string, std::string> env;

  KeepAwakeConfig cfg;
  cfg.is_tty = true;
  cfg.env_lookup = MakeEnvLookup(env);
  cfg.inhibit_candidates = {"/bin/sh", "/usr/bin/sh"};
  cfg.argv_builder = [](std::string_view, std::string_view sleep_path, bool) {
    return std::vector<std::string>{std::string{sleep_path}, "60"};
  };

  {
    KeepAwake ka{loop, cfg};
    CHECK(ka.IsEnabled());
    CHECK_FALSE(ka.held());
    CHECK_FALSE(ka.active());

    // Acquire is idempotent.
    ka.Acquire();
    REQUIRE(ka.held());
    REQUIRE(ka.active());
    const pike::OpId first_op = ka.active_op();
    CHECK(ka.spawn_count() == 1);

    ka.Acquire();
    CHECK(ka.active_op() == first_op);
    CHECK(ka.spawn_count() == 1);

    // Release is idempotent and cancels the running child.
    ka.Release();
    CHECK_FALSE(ka.held());
    CHECK_FALSE(ka.active());
    ka.Release();
    CHECK_FALSE(ka.active());
    REQUIRE(loop.RunUntil(first_op, EventLoop::Now() + 2s).has_value());

    // Subsequent turn acquires a fresh inhibitor; destruction cleans it up.
    ka.Acquire();
    REQUIRE(ka.active());
    CHECK(ka.spawn_count() == 2);
  }

  // Pump deterministically until the reactor finishes reaping the child
  // cancelled by ~KeepAwake().
  PumpUntilChildrenReaped(loop);
  int status = 0;
  errno = 0;
  CHECK(::waitpid(-1, &status, WNOHANG) == -1);
  CHECK(errno == ECHILD);
}

TEST_CASE(
    "KeepAwake: falls back once without --no-ask-password when first attempt "
    "exits non-zero") {
  EventLoop loop;
  const std::map<std::string, std::string> env;
  std::vector<bool> requested_flags;

  KeepAwakeConfig cfg;
  cfg.is_tty = true;
  cfg.env_lookup = MakeEnvLookup(env);
  cfg.inhibit_candidates = {"/bin/sh", "/usr/bin/sh"};
  cfg.argv_builder = [&requested_flags](std::string_view inhibit_path,
                                        std::string_view sleep_path,
                                        bool use_no_ask_password) {
    requested_flags.push_back(use_no_ask_password);
    if (use_no_ask_password) {
      // Simulate systemd-inhibit < v257 rejecting --no-ask-password.
      return std::vector<std::string>{std::string{inhibit_path}, "-c",
                                      "exit 1"};
    }
    return std::vector<std::string>{std::string{sleep_path}, "60"};
  };

  KeepAwake ka{loop, cfg};
  ka.Acquire();
  REQUIRE(ka.held());
  REQUIRE(ka.active());
  const pike::OpId first_op = ka.active_op();
  CHECK(ka.spawn_count() == 1);
  CHECK_FALSE(ka.fallback_used());

  // Wait for the first attempt to exit non-zero; OnChildExit immediately
  // spawns the fallback without --no-ask-password.
  REQUIRE(loop.RunUntil(first_op, EventLoop::Now() + 2s).has_value());
  CHECK(ka.fallback_used());
  CHECK(ka.spawn_count() == 2);
  REQUIRE(ka.active());
  CHECK(ka.active_op() != first_op);
  REQUIRE(requested_flags.size() == 2);
  CHECK(requested_flags[0] == true);
  CHECK(requested_flags[1] == false);

  const pike::OpId fallback_op = ka.active_op();
  ka.Release();
  REQUIRE(loop.RunUntil(fallback_op, EventLoop::Now() + 2s).has_value());

  // Next turn remembers fallback and spawns directly without --no-ask-password.
  ka.Acquire();
  REQUIRE(ka.active());
  CHECK(ka.spawn_count() == 3);
  REQUIRE(requested_flags.size() == 3);
  CHECK(requested_flags[2] == false);

  const pike::OpId third_op = ka.active_op();
  ka.Release();
  REQUIRE(loop.RunUntil(third_op, EventLoop::Now() + 2s).has_value());
}

TEST_CASE(
    "TerminalStatus: OSC 0 title, OSC 9;4 progress, and PIKE_PROGRAM_STATUS") {
  using pike::tui::FormatProgramStatus;
  using pike::tui::FormatTerminalProgress;
  using pike::tui::FormatWindowTitle;
  using pike::tui::IsProgramStatusReply;
  using pike::tui::ParseProgramStatusOverride;
  using pike::tui::ProgramStatus;
  using pike::tui::ProgramStatusBlockedKind;
  using pike::tui::ProgramStatusOverride;
  using pike::tui::ProgramStatusState;

  // OSC 0 sanitizes C0/DEL/C1 control sequences while preserving UTF-8.
  CHECK(FormatWindowTitle("pike - demo") == "\x1b]0;pike - demo\x07");
  CHECK(FormatWindowTitle("evil\x1b]52;c;xx\x07\r\n\t\x7f"
                          "ok") == "\x1b]0;evil ]52;c;xx ok\x07");
  CHECK(FormatWindowTitle("a\xC2\x9B"
                          "b\x9B"
                          "c") == "\x1b]0;a b c\x07");
  // "世界" (U+4E16 U+754C) contains continuation bytes in 0x80..0x9F; must
  // survive intact.
  CHECK(FormatWindowTitle("pike - \xE4\xB8\x96\xE7\x95\x8C\x07!") ==
        "\x1b]0;pike - \xE4\xB8\x96\xE7\x95\x8C !\x07");

  // OSC 9;4 progress sequences.
  CHECK(FormatTerminalProgress(true) == "\x1b]9;4;3\x07");
  CHECK(FormatTerminalProgress(false) == "\x1b]9;4;0\x07");

  // PIKE_PROGRAM_STATUS override parsing.
  CHECK(ParseProgramStatusOverride(MakeEnvLookup({})) ==
        ProgramStatusOverride::kAuto);
  CHECK(ParseProgramStatusOverride(
            MakeEnvLookup({{"PIKE_PROGRAM_STATUS", "1"}})) ==
        ProgramStatusOverride::kForceEnable);
  CHECK(ParseProgramStatusOverride(
            MakeEnvLookup({{"PIKE_PROGRAM_STATUS", "0"}})) ==
        ProgramStatusOverride::kForceDisable);
  CHECK(ParseProgramStatusOverride(
            MakeEnvLookup({{"PIKE_PROGRAM_STATUS", "auto"}})) ==
        ProgramStatusOverride::kAuto);

  // OSC 7501 reply matcher.
  CHECK(IsProgramStatusReply("\x1b]7501;?\x07"));
  CHECK(IsProgramStatusReply("\x1b]7501;?\x1b\\"));
  CHECK(IsProgramStatusReply("\x1b]7501;?v=2:caps=ok\x1b\\"));
  CHECK_FALSE(IsProgramStatusReply("\x1b]7501;state=idle\x1b\\"));
  CHECK_FALSE(IsProgramStatusReply("\x1b]7501;?\x1b"));
  CHECK_FALSE(
      IsProgramStatusReply("\x1b]7501;?bad\x1b"
                           "x\x07"));

  // OSC 7501 formatting: app validation, kind gating, control sanitization,
  // UTF-8 byte boundary truncation (<= 2048 bytes), and base64 msg=.
  CHECK(FormatProgramStatus({.state = ProgramStatusState::kIdle,
                             .app = "pike",
                             .kind = ProgramStatusBlockedKind::kAuth}) ==
        "\x1b]7501;state=idle:app=pike\x1b\\");
  CHECK(FormatProgramStatus({.state = ProgramStatusState::kWorking,
                             .app = "bad app!",
                             .message = "  \x1b[31mhello\n\tworld\x7f  "}) ==
        "\x1b]7501;state=working:msg=WzMxbWhlbGxvIHdvcmxk\x1b\\");
  CHECK(FormatProgramStatus({.state = ProgramStatusState::kBlocked,
                             .app = "pike_1.0+dev-a",
                             .kind = ProgramStatusBlockedKind::kAuth,
                             .message = "Auth needed"}) ==
        "\x1b]7501;state=blocked:app=pike_1.0+dev-a:kind=auth:"
        "msg=QXV0aCBuZWVkZWQ=\x1b\\");
  CHECK(FormatProgramStatus({.state = ProgramStatusState::kClear}) ==
        "\x1b]7501;state=clear\x1b\\");

  // 683 x 3-byte CJK chars = 2049 bytes -> truncates cleanly to 682 chars
  // (2046 bytes) without splitting the 683rd UTF-8 codepoint.
  std::string long_utf8;
  for (int i = 0; i < 683; ++i) {
    long_utf8 += "\xE4\xB8\x96";
  }
  const std::string encoded =
      FormatProgramStatus({.state = ProgramStatusState::kError,
                           .app = "pike",
                           .message = long_utf8});
  const std::size_t msg_pos = encoded.find(":msg=");
  REQUIRE(msg_pos != std::string::npos);
  const std::string b64 =
      encoded.substr(msg_pos + 5, encoded.size() - (msg_pos + 5) - 2);
  const auto decoded = pike::Base64Decode(b64);
  REQUIRE(decoded.has_value());
  CHECK(decoded->size() == 2046);
  CHECK(decoded->size() % 3 == 0);
}
