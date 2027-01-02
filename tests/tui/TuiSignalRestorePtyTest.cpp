#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <pty.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace pike::test;

// A Linux PTY child harness that keeps the master descriptor open after the
// child exits so real termios snapshots can be compared before and after exit.
// Child signal masks and dispositions are reset to SIG_DFL before exec so an
// inherited background-shell SIG_IGN cannot mask a regression.
class SignalPtyChild {
 public:
  SignalPtyChild(const std::vector<std::string>& args,
                 const std::vector<std::string>& env, const std::string& cwd,
                 int cols = 100, int rows = 30)
      : vt_(cols, rows) {
    termios tio{};
    ::cfmakeraw(&tio);
    tio.c_iflag |= ICRNL | IXON;
    tio.c_oflag |= OPOST | ONLCR;
    tio.c_lflag |= ISIG | ICANON | ECHO;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    tio.c_cc[VINTR] = 3;
    tio.c_cc[VEOF] = 4;
    tio.c_cc[VSUSP] = 26;
    winsize ws{};
    ws.ws_row = static_cast<unsigned short>(rows);
    ws.ws_col = static_cast<unsigned short>(cols);
    int master_fd = -1, slave_fd = -1;
    REQUIRE(::openpty(&master_fd, &slave_fd, nullptr, &tio, &ws) == 0);
    master_.Reset(master_fd);

    std::vector<std::string> storage{PikeBin()};
    storage.insert(storage.end(), args.begin(), args.end());
    std::vector<char*> argv;
    argv.reserve(storage.size() + 1);
    for (auto& a : storage) argv.push_back(a.data());
    argv.push_back(nullptr);
    std::vector<char*> envp;
    envp.reserve(env.size() + 1);
    for (const auto& e : env) envp.push_back(const_cast<char*>(e.c_str()));
    envp.push_back(nullptr);

    pid_ = ::fork();
    REQUIRE(pid_ >= 0);
    if (pid_ == 0) {
      (void)::close(master_fd);
      (void)::setsid();
      (void)::ioctl(slave_fd, TIOCSCTTY, 0);
      (void)::dup2(slave_fd, STDIN_FILENO);
      (void)::dup2(slave_fd, STDOUT_FILENO);
      (void)::dup2(slave_fd, STDERR_FILENO);
      if (slave_fd > STDERR_FILENO) (void)::close(slave_fd);
      (void)::tcsetpgrp(STDIN_FILENO, ::getpgrp());
      sigset_t empty{};
      sigemptyset(&empty);
      (void)::sigprocmask(SIG_SETMASK, &empty, nullptr);
      struct sigaction dfl{};
      dfl.sa_handler = SIG_DFL;
      sigemptyset(&dfl.sa_mask);
      for (const int s : {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP, SIGTTIN,
                          SIGTTOU, SIGPIPE, SIGCONT}) {
        (void)::sigaction(s, &dfl, nullptr);
      }
      (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
      if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) _exit(127);
      ::execve(PikeBin(), argv.data(), envp.data());
      _exit(127);
    }
    (void)::close(slave_fd);
    const int flags = ::fcntl(master_.Get(), F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(master_.Get(), F_SETFL, flags | O_NONBLOCK);
    REQUIRE(::tcgetattr(master_.Get(), &orig_termios_) == 0);
  }

  ~SignalPtyChild() { Cleanup(); }
  SignalPtyChild(const SignalPtyChild&) = delete;
  SignalPtyChild& operator=(const SignalPtyChild&) = delete;

  bool Write(std::string_view bytes) {
    for (std::size_t off = 0; off < bytes.size();) {
      const ssize_t n =
          ::write(master_.Get(), bytes.data() + off, bytes.size() - off);
      if (n < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      off += static_cast<std::size_t>(n);
    }
    return true;
  }

  bool Signal(int sig) const { return pid_ > 0 && ::kill(pid_, sig) == 0; }

  void CloseMaster() { master_.Reset(); }
  [[nodiscard]] pid_t pid() const noexcept { return pid_; }

  void Pump(int timeout_ms) {
    if (master_eof_ || master_.Get() < 0) return;
    pollfd pfd{master_.Get(), POLLIN, 0};
    const int ready = ::poll(&pfd, 1, timeout_ms);
    if (ready <= 0) return;
    char buf[8192];
    while (true) {
      const ssize_t n = ::read(master_.Get(), buf, sizeof(buf));
      if (n > 0) {
        output_.append(buf, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
        master_eof_ = true;
      }
      return;
    }
  }

  void ReapIfExited() {
    if (reaped_ || pid_ <= 0) return;
    int status = 0;
    const pid_t r = ::waitpid(pid_, &status, WNOHANG);
    if (r == pid_) {
      reaped_ = true;
      status_ = status;
      Pump(0);
      Pump(0);
    }
  }

  bool WaitExit(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{timeout_ms};
    while (true) {
      ReapIfExited();
      if (reaped_) {
        Pump(0);
        SyncVt();
        return true;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        ReapIfExited();
        SyncVt();
        return reaped_;
      }
      Pump(10);
    }
  }

  template <typename Pred>
  bool WaitUntil(Pred&& pred, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{timeout_ms};
    while (true) {
      ReapIfExited();
      SyncVt();
      if (pred()) return true;
      if (std::chrono::steady_clock::now() >= deadline) return false;
      Pump(10);
    }
  }

  bool WaitFor(std::string_view needle, int timeout_ms = 5000) {
    return WaitUntil([&] { return output_.find(needle) != std::string::npos; },
                     timeout_ms);
  }

  void WaitOutputQuiet(int quiet_ms = 120, int timeout_ms = 3000) {
    const auto start = std::chrono::steady_clock::now();
    auto last_change = start;
    std::size_t last_size = output_.size();
    while (std::chrono::steady_clock::now() - start <
           std::chrono::milliseconds{timeout_ms}) {
      Pump(20);
      ReapIfExited();
      if (output_.size() != last_size) {
        last_size = output_.size();
        last_change = std::chrono::steady_clock::now();
      } else if (std::chrono::steady_clock::now() - last_change >=
                 std::chrono::milliseconds{quiet_ms}) {
        SyncVt();
        return;
      }
    }
    SyncVt();
  }

  bool Ready(bool fullscreen) {
    return WaitUntil(
        [&] {
          termios t{};
          if (::tcgetattr(master_.Get(), &t) != 0) return false;
          const bool raw_on = (t.c_lflag & (ICANON | ECHO)) == 0;
          return raw_on && vt_.Contains("type a prompt") &&
                 (fullscreen ? vt_.AltScreen() : !vt_.AltScreen()) &&
                 output_.find("\x1b[?2004h") != std::string::npos;
        },
        5000);
  }

  termios CurrentTermios() const {
    termios t{};
    if (::tcgetattr(master_.Get(), &t) != 0) return termios{};
    return t;
  }

  void SyncVt() {
    if (output_.size() > vt_offset_) {
      vt_.WriteOutput(std::string_view{output_}.substr(vt_offset_));
      vt_offset_ = output_.size();
    }
  }

  [[nodiscard]] bool exited() {
    ReapIfExited();
    return reaped_;
  }
  [[nodiscard]] int exit_code() const {
    return WIFEXITED(status_) ? WEXITSTATUS(status_) : -1;
  }
  [[nodiscard]] int term_signal() const {
    return WIFSIGNALED(status_) ? WTERMSIG(status_) : 0;
  }
  [[nodiscard]] const termios& orig_termios() const { return orig_termios_; }
  [[nodiscard]] const std::string& output() const { return output_; }
  VirtualTerminal& vt() { return vt_; }
  const VirtualTerminal& vt() const { return vt_; }

 private:
  static std::string TermiosFieldDiff(const termios& a, const termios& b) {
    std::string diff;
    auto add = [&](std::string_view field) {
      if (!diff.empty()) diff += ", ";
      diff.append(field);
    };
    if (a.c_iflag != b.c_iflag) add("c_iflag");
    if (a.c_oflag != b.c_oflag) add("c_oflag");
    if (a.c_cflag != b.c_cflag) add("c_cflag");
    if (a.c_lflag != b.c_lflag) add("c_lflag");
    for (std::size_t i = 0; i < NCCS; ++i) {
      if (a.c_cc[i] != b.c_cc[i]) {
        add("c_cc[" + std::to_string(i) + "]");
      }
    }
    return diff;
  }

 public:
  static std::string CheckTermios(const termios& a, const termios& b) {
    return TermiosFieldDiff(a, b);
  }

 private:
  void Cleanup() {
    if (pid_ > 0 && !reaped_) {
      (void)::kill(pid_, SIGKILL);
      (void)::kill(-pid_, SIGKILL);
      int st = 0;
      while (::waitpid(pid_, &st, 0) < 0 && errno == EINTR) {
      }
      reaped_ = true;
    } else if (pid_ > 0) {
      // A signal may have left a stopped editor behind; never leave members
      // of the child's process group running past the test.
      (void)::kill(-pid_, SIGKILL);
    }
    master_.Reset();
  }

  pike::UniqueFd master_{};
  pid_t pid_{-1};
  bool reaped_{false};
  bool master_eof_{false};
  int status_{0};
  termios orig_termios_{};
  std::string output_{};
  VirtualTerminal vt_;
  std::size_t vt_offset_{0};
};

std::vector<std::string> SignalTuiEnv(
    const TempDir& cfg, std::string_view ws,
    std::initializer_list<std::string> extra = {}) {
  std::vector<std::string> env{
      "PIKE_PROVIDER=mock",
      "TERM=xterm-256color",
      "PATH=/usr/local/bin:/usr/bin:/bin",
      "HOME=" + cfg.Path(),
      "PIKE_CONFIG_DIR=" + cfg.Path(),
      "PIKE_DATA_DIR=" + cfg.Path() + "/data",
      "PIKE_SESSION_DIR=" + cfg.Path() + "/sessions",
      "PIKE_WORKSPACE=" + std::string{ws},
  };
  for (const auto& e : extra) env.push_back(e);
  return env;
}

void CheckSignalRestored(const SignalPtyChild& child, int sig,
                         const termios& after_exit, std::string_view tail) {
  CHECK(child.exit_code() == 128 + sig);
  CHECK(child.term_signal() == 0);
  const std::string diff =
      SignalPtyChild::CheckTermios(child.orig_termios(), after_exit);
  CHECK_MESSAGE(diff.empty(), "termios fields still changed: ", diff);
  CHECK(child.vt().CursorVisible());
  CHECK_FALSE(child.vt().AltScreen());
  CHECK(tail.find("\x1b[?2004l") != std::string_view::npos);
  CHECK(tail.find("\x1b[?1049l") != std::string_view::npos);
  CHECK(tail.find("\x1b[?25h") != std::string_view::npos);
  CHECK(tail.find("\x1b[?1049h") == std::string_view::npos);
  CHECK(tail.find("\x1b[?2004h") == std::string_view::npos);
  CHECK(tail.find("\x1b[>5u") == std::string_view::npos);
}

void CheckNoConversationReplay(std::string_view tail) {
  CHECK(tail.find("SIGNAL306_CONV_MARKER") == std::string_view::npos);
  CHECK(tail.find("REPLY_MARKER_306") == std::string_view::npos);
}

void SubmitConversationMarker(SignalPtyChild& child) {
  REQUIRE(child.Write("SIGNAL306_CONV_MARKER\r"));
  REQUIRE(child.WaitFor("REPLY_MARKER_306", 5000));
  CHECK(child.WaitUntil([&] { return child.vt().Contains("REPLY_MARKER_306"); },
                        3000));
}

}  // namespace

TEST_CASE(
    "TUI signal exit: INT, TERM and HUP restore terminal and act at once") {
  for (const char* mode : {"fullscreen", "regular"}) {
    const bool fullscreen = std::string_view{mode} == "fullscreen";
    const std::vector<std::string> args{"--tui-mode", mode, "--no-session",
                                        "--no-mcp"};

    SUBCASE("idle with submitted conversation") {
      for (const int sig : {SIGINT, SIGTERM, SIGHUP}) {
        CAPTURE(sig);
        INFO("mode: ", std::string{mode});
        TempDir cfg;
        const std::string sse = cfg.Path() + "/turn-0.sse";
        WriteFile(sse, sse::ChatTurn("REPLY_MARKER_306"));
        SignalPtyChild child{
            args, SignalTuiEnv(cfg, cfg.Path(), {"PIKE_MOCK_SSE=" + sse}),
            cfg.Path()};
        REQUIRE(child.Ready(fullscreen));
        SubmitConversationMarker(child);
        child.WaitOutputQuiet();
        const std::size_t tail_off = child.output().size();
        REQUIRE(child.Signal(sig));
        const bool exited_in_time = child.WaitExit(2000);
        const termios after_exit = child.CurrentTermios();
        child.SyncVt();
        const std::string_view tail{child.output().data() + tail_off,
                                    child.output().size() - tail_off};
        CHECK(exited_in_time);
        if (exited_in_time) {
          CheckSignalRestored(child, sig, after_exit, tail);
          CheckNoConversationReplay(tail);
        }
      }
    }

    SUBCASE("during active work (bash tool running)") {
      for (const int sig : {SIGINT, SIGTERM, SIGHUP}) {
        CAPTURE(sig);
        INFO("mode: ", std::string{mode});
        TempDir cfg, sdir;
        sse::WriteTurns(
            sdir.Path(),
            std::array{
                sse::ChatTurn("REPLY_MARKER_306"),
                sse::BashTurn(
                    "slow1",
                    R"({"command":"echo TOOL_BEGAN_306 && sleep 10"})"),
                sse::ChatTurn("SHOULD_NOT_ARRIVE_306"),
            });
        SignalPtyChild child{
            args,
            SignalTuiEnv(cfg, cfg.Path(), {"PIKE_MOCK_SSE_DIR=" + sdir.Path()}),
            cfg.Path()};
        REQUIRE(child.Ready(fullscreen));
        SubmitConversationMarker(child);
        REQUIRE(child.Write("run slow\r"));
        REQUIRE(child.WaitFor("TOOL_BEGAN_306", 5000));
        CHECK(child.WaitUntil([&] { return child.vt().Contains("sleep 10"); },
                              3000));
        child.WaitOutputQuiet();
        const std::size_t tail_off = child.output().size();
        REQUIRE(child.Signal(sig));
        const bool exited_in_time = child.WaitExit(2000);
        const termios after_exit = child.CurrentTermios();
        child.SyncVt();
        const std::string_view tail{child.output().data() + tail_off,
                                    child.output().size() - tail_off};
        CHECK(exited_in_time);
        if (exited_in_time) {
          CheckSignalRestored(child, sig, after_exit, tail);
          CheckNoConversationReplay(tail);
        }
      }
    }

    SUBCASE("while external editor is held open") {
      for (const int sig : {SIGINT, SIGTERM, SIGHUP}) {
        CAPTURE(sig);
        INFO("mode: ", std::string{mode});
        TempDir cfg;
        const std::string sse = cfg.Path() + "/turn-0.sse";
        WriteFile(sse, sse::ChatTurn("REPLY_MARKER_306"));
        const std::string rdy = cfg.Path() + "/editor-ready";
        const std::string rel = cfg.Path() + "/editor-release";
        const std::string draft_path_file = cfg.Path() + "/draft-file-path";
        const std::string ed = cfg.Path() + "/held-editor.sh";
        WriteFile(ed,
                  "#!/bin/sh\n"
                  "printf '%s' \"$1\" > '" +
                      draft_path_file +
                      "'\n"
                      "stty -icanon -echo 2>/dev/null || true\n"
                      "printf 'SHOULD_NOT_APPLY_306' > \"$1\"\n"
                      ": > '" +
                      rdy +
                      "'\n"
                      "i=0\n"
                      "while [ ! -e '" +
                      rel +
                      "' ] && [ \"$i\" -lt 300 ]; do\n"
                      "  sleep 0.02\n"
                      "  i=$((i + 1))\n"
                      "done\n"
                      "exit 0\n");
        REQUIRE(::chmod(ed.c_str(), 0700) == 0);
        SignalPtyChild child{
            args,
            SignalTuiEnv(cfg, cfg.Path(),
                         {"EDITOR=" + ed, "PIKE_MOCK_SSE=" + sse}),
            cfg.Path()};
        REQUIRE(child.Ready(fullscreen));
        SubmitConversationMarker(child);
        REQUIRE(child.Write("ORIGINAL_DRAFT_306"));
        REQUIRE(child.WaitUntil(
            [&] { return child.vt().Contains("ORIGINAL_DRAFT_306"); }, 3000));
        REQUIRE(child.Write("\x07"));
        REQUIRE(child.WaitUntil(
            [&] {
              std::error_code ec;
              const bool ready_file = std::filesystem::exists(rdy, ec);
              const termios t = child.CurrentTermios();
              const bool echo_off = (t.c_lflag & ECHO) == 0;
              return ready_file && echo_off &&
                     (fullscreen ? !child.vt().AltScreen() : true);
            },
            5000));

        child.WaitOutputQuiet();
        const std::size_t tail_off = child.output().size();
        REQUIRE(child.Signal(sig));
        // Hold the editor closed: Pike must exit before the editor ever
        // returns, not merely once the editor eventually exits.
        const bool exited_while_editor_held = child.WaitExit(1500);
        const termios after_exit = child.CurrentTermios();
        child.SyncVt();
        const std::string_view tail{child.output().data() + tail_off,
                                    child.output().size() - tail_off};
        CHECK(exited_while_editor_held);
        if (exited_while_editor_held) {
          CheckSignalRestored(child, sig, after_exit, tail);
          CheckNoConversationReplay(tail);
          CHECK(tail.find("SHOULD_NOT_APPLY_306") == std::string_view::npos);
          const std::string draft_path = ReadFile(draft_path_file);
          std::error_code ec;
          CHECK(!draft_path.empty());
          if (!draft_path.empty()) {
            const std::filesystem::path temp_dir =
                std::filesystem::path{draft_path}.parent_path();
            CHECK_FALSE(std::filesystem::exists(temp_dir, ec));
          }
        }

        // Release the editor only to let an unfixed process settle during
        // test cleanup; never required on the fixed path.
        WriteFile(rel, "go\n");
        (void)child.WaitExit(2000);
      }
    }
  }
}

TEST_CASE(
    "TUI signal startup and disconnect: signals and hangup stay managed") {
  SUBCASE("signal after mask setup before first loop pump exits 130/143/129") {
    for (const char* mode : {"fullscreen", "regular"}) {
      for (const int sig : {SIGINT, SIGTERM, SIGHUP}) {
        CAPTURE(sig);
        INFO("mode: ", std::string{mode});
        TempDir cfg;
        const std::string mcp = cfg.Path() + "/mcp.json";
        WriteFile(mcp, MakeFakeProjectMcpJson("slow", "slow-init", "direct"));
        const std::vector<std::string> args{"--tui-mode", mode, "--no-session"};
        SignalPtyChild child{
            args, SignalTuiEnv(cfg, cfg.Path(), {"PIKE_MCP_CONFIG=" + mcp}),
            cfg.Path()};
        const std::string status_path =
            "/proc/" + std::to_string(child.pid()) + "/status";
        const bool masked = child.WaitUntil(
            [&] {
              const std::string st = ReadFileOrEmpty(status_path);
              const auto pos = st.find("\nSigBlk:\t");
              if (pos == std::string::npos) return false;
              std::string_view hex{st.data() + pos + 9, st.size() - (pos + 9)};
              while (!hex.empty() &&
                     (hex.front() == ' ' || hex.front() == '\t'))
                hex.remove_prefix(1);
              const auto end = hex.find_first_not_of("0123456789abcdefABCDEF");
              if (end == std::string_view::npos || end == 0) return false;
              hex = hex.substr(0, end);
              unsigned long blk = 0;
              const auto [ptr, ec] =
                  std::from_chars(hex.data(), hex.data() + hex.size(), blk, 16);
              if (ec != std::errc{} || ptr != hex.data() + hex.size())
                return false;
              return (blk & (1UL << (sig - 1))) != 0;
            },
            5000);
        REQUIRE(masked);
        child.WaitOutputQuiet(60, 1000);
        const std::size_t tail_off = child.output().size();
        REQUIRE(child.Signal(sig));
        const bool exited = child.WaitExit(3000);
        const termios after_exit = child.CurrentTermios();
        child.SyncVt();
        CHECK(exited);
        if (exited) {
          CheckSignalRestored(
              child, sig, after_exit,
              std::string_view{child.output().data() + tail_off,
                               child.output().size() - tail_off});
        }
      }
    }
  }

  SUBCASE("terminal master close while editor held open exits promptly") {
    for (const char* mode : {"fullscreen", "regular"}) {
      CAPTURE(std::string{mode});
      TempDir cfg;
      const std::string rdy = cfg.Path() + "/editor-ready";
      const std::string ed = cfg.Path() + "/hangup-editor.sh";
      WriteFile(ed,
                "#!/bin/sh\n"
                ": > '" +
                    rdy +
                    "'\n"
                    "i=0\n"
                    "while [ \"$i\" -lt 400 ]; do\n"
                    "  sleep 0.05\n"
                    "  i=$((i + 1))\n"
                    "done\n");
      REQUIRE(::chmod(ed.c_str(), 0700) == 0);
      SignalPtyChild child{{"--tui-mode", mode, "--no-session", "--no-mcp"},
                           SignalTuiEnv(cfg, cfg.Path(), {"EDITOR=" + ed}),
                           cfg.Path()};
      REQUIRE(child.Ready(std::string_view{mode} == "fullscreen"));
      REQUIRE(child.Write("\x07"));
      std::error_code ec;
      REQUIRE(child.WaitUntil([&] { return std::filesystem::exists(rdy, ec); },
                              5000));
      child.CloseMaster();
      CHECK(child.WaitExit(2000));
      CHECK(child.exit_code() == 129);
    }
  }
}

TEST_CASE(
    "TUI keyboard Ctrl-C: keeps its meaning apart from external signals") {
  for (const char* mode : {"fullscreen", "regular"}) {
    const bool fullscreen = std::string_view{mode} == "fullscreen";
    const std::vector<std::string> args{"--tui-mode", mode, "--no-session",
                                        "--no-mcp"};

    SUBCASE("idle draft: first Ctrl-C clears draft, double Ctrl-C exits 0") {
      CAPTURE(std::string{mode});
      TempDir cfg;
      SignalPtyChild child{args, SignalTuiEnv(cfg, cfg.Path()), cfg.Path()};
      REQUIRE(child.Ready(fullscreen));
      REQUIRE(child.Write("draft-text"));
      REQUIRE(child.WaitUntil([&] { return child.vt().Contains("draft-text"); },
                              3000));
      REQUIRE(child.Write("\x03"));
      CHECK_FALSE(child.WaitExit(200));
      CHECK(child.vt().Contains("Press Ctrl+C again to exit"));
      REQUIRE(child.Write("\x03"));
      REQUIRE(child.WaitExit(3000));
      CHECK(child.exit_code() == 0);
    }

    SUBCASE("active run: Ctrl-C interrupts run without exiting") {
      CAPTURE(std::string{mode});
      TempDir cfg, sdir;
      sse::WriteTurns(
          sdir.Path(),
          std::array{
              sse::BashTurn("slow",
                            R"({"command":"echo TOOL_BEGAN_CC && sleep 10"})"),
              sse::ChatTurn("after"),
          });
      SignalPtyChild child{
          args,
          SignalTuiEnv(cfg, cfg.Path(), {"PIKE_MOCK_SSE_DIR=" + sdir.Path()}),
          cfg.Path()};
      REQUIRE(child.Ready(fullscreen));
      REQUIRE(child.Write("run slow\r"));
      REQUIRE(child.WaitFor("TOOL_BEGAN_CC", 5000));
      REQUIRE(child.Write("\x03"));
      REQUIRE(child.WaitFor("aborted", 5000));
      CHECK_FALSE(child.exited());
      REQUIRE(child.Write("/quit\r"));
      REQUIRE(child.WaitExit(3000));
      CHECK(child.exit_code() == 0);
    }

    SUBCASE("keyboard Ctrl-C goes to editor; external SIGINT still exits 130") {
      CAPTURE(std::string{mode});
      TempDir cfg;
      const std::string rdy = cfg.Path() + "/editor-ready";
      const std::string int_seen = cfg.Path() + "/editor-got-int";
      const std::string rel = cfg.Path() + "/editor-release";
      const std::string ed = cfg.Path() + "/sigint-editor.sh";
      WriteFile(ed,
                "#!/bin/sh\n"
                "trap ': > \"" +
                    int_seen +
                    "\"' INT\n"
                    "printf '%s' \"$1\" > '" +
                    (cfg.Path() + "/draft-file-path") +
                    "'\n"
                    ": > '" +
                    rdy +
                    "'\n"
                    "i=0\n"
                    "while [ ! -e '" +
                    rel +
                    "' ] && [ \"$i\" -lt 300 ]; do\n"
                    "  sleep 0.05\n"
                    "  i=$((i + 1))\n"
                    "done\n"
                    "printf 'after-int-edit' > \"$1\"\n"
                    "exit 0\n");
      REQUIRE(::chmod(ed.c_str(), 0700) == 0);
      SignalPtyChild child{
          args, SignalTuiEnv(cfg, cfg.Path(), {"EDITOR=" + ed}), cfg.Path()};
      REQUIRE(child.Ready(fullscreen));
      REQUIRE(child.Write("\x07"));
      REQUIRE(child.WaitUntil(
          [&] {
            std::error_code ec;
            return std::filesystem::exists(rdy, ec) &&
                   (child.CurrentTermios().c_lflag & ICANON) != 0;
          },
          5000));

      REQUIRE(child.Write("\x03"));
      std::error_code ec;
      REQUIRE(child.WaitUntil(
          [&] { return std::filesystem::exists(int_seen, ec); }, 2000));
      CHECK_FALSE(child.WaitExit(150));
      CHECK_FALSE(child.exited());

      child.WaitOutputQuiet();
      const std::size_t tail_off = child.output().size();
      REQUIRE(child.Signal(SIGINT));
      const bool exited = child.WaitExit(2000);
      const termios after_exit = child.CurrentTermios();
      child.SyncVt();
      const std::string_view tail{child.output().data() + tail_off,
                                  child.output().size() - tail_off};
      CHECK(exited);
      if (exited) {
        CheckSignalRestored(child, SIGINT, after_exit, tail);
        CHECK(tail.find("after-int-edit") == std::string_view::npos);
        const std::string draft_path =
            ReadFile(cfg.Path() + "/draft-file-path");
        if (!draft_path.empty()) {
          CHECK_FALSE(std::filesystem::exists(
              std::filesystem::path{draft_path}.parent_path(), ec));
        }
      }
      WriteFile(rel, "go\n");
      (void)child.WaitExit(2000);
    }
  }
}
