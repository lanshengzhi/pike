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
  // When shell_controller is true, a controller process holds the session
  // and controlling terminal (like an interactive shell) and runs Pike in a
  // separate foreground process group. That way session-leader exit does not
  // hang up the tty and mask surviving editor grandchildren.
  SignalPtyChild(const std::vector<std::string>& args,
                 const std::vector<std::string>& env, const std::string& cwd,
                 int cols = 100, int rows = 30, bool shell_controller = false)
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
    // Sample baseline termios before any child can enable raw mode.
    REQUIRE(::tcgetattr(master_.Get(), &orig_termios_) == 0);
    const int master_flags = ::fcntl(master_.Get(), F_GETFL, 0);
    if (master_flags >= 0) {
      (void)::fcntl(master_.Get(), F_SETFL, master_flags | O_NONBLOCK);
    }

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

    if (!shell_controller) {
      pid_ = ::fork();
      REQUIRE(pid_ >= 0);
      if (pid_ == 0) {
        (void)::close(master_fd);
        (void)::setsid();
        (void)::ioctl(slave_fd, TIOCSCTTY, 0);
        ExecPikeJob(slave_fd, cwd, argv, envp, true);
      }
    } else {
      int pipe_fds[2]{-1, -1};
      REQUIRE(::pipe(pipe_fds) == 0);
      ctrl_pid_ = ::fork();
      REQUIRE(ctrl_pid_ >= 0);
      if (ctrl_pid_ == 0) {
        (void)::close(master_fd);
        (void)::close(pipe_fds[0]);
        (void)::setsid();
        (void)::ioctl(slave_fd, TIOCSCTTY, 0);
        struct sigaction ign{};
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        (void)::sigaction(SIGTTOU, &ign, nullptr);
        (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
        const pid_t job = ::fork();
        if (job == 0) {
          (void)::close(pipe_fds[1]);
          (void)::setpgid(0, 0);
          ExecPikeJob(slave_fd, cwd, argv, envp, false);
        }
        (void)::setpgid(job, job);
        (void)::tcsetpgrp(slave_fd, job);
        int out_pid = static_cast<int>(job);
        if (::write(pipe_fds[1], &out_pid, sizeof(out_pid)) !=
            static_cast<ssize_t>(sizeof(out_pid))) {
          _exit(126);
        }
        int st = 0;
        while (::waitpid(job, &st, 0) < 0 && errno == EINTR) {
        }
        if (::write(pipe_fds[1], &st, sizeof(st)) !=
            static_cast<ssize_t>(sizeof(st))) {
          _exit(126);
        }
        for (;;) (void)::pause();
      }
      (void)::close(pipe_fds[1]);
      status_read_.Reset(pipe_fds[0]);
      const int sflags = ::fcntl(status_read_.Get(), F_GETFL, 0);
      if (sflags >= 0) {
        (void)::fcntl(status_read_.Get(), F_SETFL, sflags | O_NONBLOCK);
      }
      int job_pid = -1;
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds{5};
      while (std::chrono::steady_clock::now() < deadline) {
        const ssize_t n = ::read(status_read_.Get(), &job_pid, sizeof(job_pid));
        if (n == static_cast<ssize_t>(sizeof(job_pid))) break;
        Pump(10);
      }
      REQUIRE(job_pid > 1);
      pid_ = static_cast<pid_t>(job_pid);
    }
    (void)::close(slave_fd);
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

  bool InjectTtySignal(int sig) const {
    return ::ioctl(master_.Get(), TIOCSIG, sig) == 0;
  }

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
    if (ctrl_pid_ > 0) {
      int status = 0;
      const ssize_t n = ::read(status_read_.Get(), &status, sizeof(status));
      if (n == static_cast<ssize_t>(sizeof(status))) {
        reaped_ = true;
        status_ = status;
        Pump(0);
        Pump(0);
      }
      return;
    }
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
  [[noreturn]] static void ExecPikeJob(int slave_fd, const std::string& cwd,
                                       const std::vector<char*>& argv,
                                       const std::vector<char*>& envp,
                                       bool set_fg) {
    (void)::dup2(slave_fd, STDIN_FILENO);
    (void)::dup2(slave_fd, STDOUT_FILENO);
    (void)::dup2(slave_fd, STDERR_FILENO);
    if (slave_fd > STDERR_FILENO) (void)::close(slave_fd);
    if (set_fg) (void)::tcsetpgrp(STDIN_FILENO, ::getpgrp());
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
    ::execve(PikeBin(), const_cast<char* const*>(argv.data()),
             const_cast<char* const*>(envp.data()));
    _exit(127);
  }

 public:
  static std::string TermiosFieldDiff(const termios& a, const termios& b) {
    std::string diff;
    auto hex = [](unsigned long v) {
      char buf[24];
      const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v, 16);
      return std::string{buf, ptr};
    };
    auto add_pair = [&](std::string_view field, unsigned long va,
                        unsigned long vb) {
      if (!diff.empty()) diff += ", ";
      diff.append(field).append("=0x").append(hex(va)).append("!=0x").append(
          hex(vb));
    };
    if (a.c_iflag != b.c_iflag) add_pair("c_iflag", a.c_iflag, b.c_iflag);
    if (a.c_oflag != b.c_oflag) add_pair("c_oflag", a.c_oflag, b.c_oflag);
    if (a.c_cflag != b.c_cflag) add_pair("c_cflag", a.c_cflag, b.c_cflag);
    if (a.c_lflag != b.c_lflag) add_pair("c_lflag", a.c_lflag, b.c_lflag);
    for (std::size_t i = 0; i < NCCS; ++i) {
      if (a.c_cc[i] != b.c_cc[i]) {
        if (!diff.empty()) diff += ", ";
        diff.append("c_cc[").append(std::to_string(i)).append("]");
      }
    }
    return diff;
  }

 private:
  void Cleanup() {
    if (ctrl_pid_ > 0) {
      if (pid_ > 0) (void)::kill(-pid_, SIGKILL);
      (void)::kill(ctrl_pid_, SIGKILL);
      int st = 0;
      while (::waitpid(ctrl_pid_, &st, 0) < 0 && errno == EINTR) {
      }
      ctrl_pid_ = -1;
      status_read_.Reset();
      master_.Reset();
      return;
    }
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
  pike::UniqueFd status_read_{};
  pid_t pid_{-1};
  pid_t ctrl_pid_{-1};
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
      SignalPtyChild::TermiosFieldDiff(child.orig_termios(), after_exit);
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

struct SignalExitObservation {
  bool exited{false};
  termios after_termios{};
  std::string tail{};
};

SignalExitObservation SendSignalAndObserve(SignalPtyChild& child, int sig,
                                           int timeout_ms = 2000) {
  child.WaitOutputQuiet();
  const std::size_t tail_off = child.output().size();
  REQUIRE(child.Signal(sig));
  SignalExitObservation obs;
  obs.exited = child.WaitExit(timeout_ms);
  obs.after_termios = child.CurrentTermios();
  child.SyncVt();
  obs.tail.assign(child.output().data() + tail_off,
                  child.output().size() - tail_off);
  return obs;
}

void SubmitConversationMarker(SignalPtyChild& child) {
  REQUIRE(child.Write("SIGNAL306_CONV_MARKER\r"));
  REQUIRE(child.WaitFor("REPLY_MARKER_306", 5000));
  CHECK(child.WaitUntil([&] { return child.vt().Contains("REPLY_MARKER_306"); },
                        3000));
}

// True only while /proc shows a live (non-zombie) process with this pid.
bool ProcessRunning(pid_t pid) {
  if (pid <= 1) return false;
  const std::string stat =
      ReadFileOrEmpty("/proc/" + std::to_string(pid) + "/stat");
  const auto close = stat.rfind(')');
  if (close == std::string::npos || close + 2 >= stat.size()) return false;
  const char state = stat[close + 2];
  return state != 'Z' && state != 'X';
}

std::vector<pid_t> EditorGrandchildPids(std::string_view path) {
  std::vector<pid_t> out;
  const std::string content = ReadFile(std::string{path});
  std::size_t start = 0;
  while (start < content.size()) {
    const auto nl = content.find('\n', start);
    const std::size_t len =
        (nl == std::string::npos ? content.size() : nl) - start;
    if (len > 0) {
      pid_t pid = 0;
      const std::string_view tok{content.data() + start, len};
      if (std::from_chars(tok.data(), tok.data() + tok.size(), pid).ec ==
          std::errc{}) {
        if (pid > 1) out.push_back(pid);
      }
    }
    if (nl == std::string::npos) break;
    start = nl + 1;
  }
  return out;
}

}  // namespace

TEST_CASE("TUI signal in wrapper editor: editor descendants do not survive") {
  for (const char* mode : {"fullscreen", "regular"}) {
    for (const int sig : {SIGINT, SIGTERM, SIGHUP}) {
      CAPTURE(sig);
      INFO("mode: ", std::string{mode});
      TempDir cfg;
      const std::string sse = cfg.Path() + "/turn-0.sse";
      WriteFile(sse, sse::ChatTurn("REPLY_MARKER_306"));
      const std::string rdy = cfg.Path() + "/editor-ready";
      const std::string child_file = cfg.Path() + "/grandchild-pid";
      const std::string ed = cfg.Path() + "/wrapper-editor.sh";
      // A wrapper that does NOT exec its real editor: a long-lived child
      // stands in for vim/nvim still running after the wrapper dies.
      WriteFile(ed,
                "#!/bin/sh\n"
                "sleep 600 &\n"
                "child=$!\n"
                "printf '%s\\n' \"$child\" > '" +
                    child_file +
                    "'\n"
                    "printf 'WRAPPER_PARTIAL_EDIT' > \"$1\"\n"
                    ": > '" +
                    rdy +
                    "'\n"
                    "wait \"$child\"\n");
      REQUIRE(::chmod(ed.c_str(), 0700) == 0);
      const std::vector<std::string> args{"--tui-mode", mode, "--no-session",
                                          "--no-mcp"};
      SignalPtyChild child{
          args,
          SignalTuiEnv(cfg, cfg.Path(),
                       {"EDITOR=" + ed, "PIKE_MOCK_SSE=" + sse}),
          cfg.Path(),
          100,
          30,
          true};
      REQUIRE(child.Ready(std::string_view{mode} == "fullscreen"));
      REQUIRE(child.Write("\x07"));
      std::error_code ec;
      REQUIRE(child.WaitUntil(
          [&] {
            return std::filesystem::exists(rdy, ec) &&
                   std::filesystem::exists(child_file, ec);
          },
          5000));
      REQUIRE(child.WaitUntil(
          [&] { return !EditorGrandchildPids(child_file).empty(); }, 2000));
      const pid_t grandchild = EditorGrandchildPids(child_file).front();
      REQUIRE(grandchild > 1);
      REQUIRE(
          child.WaitUntil([&] { return ProcessRunning(grandchild); }, 2000));

      child.WaitOutputQuiet();
      const std::size_t tail_off = child.output().size();
      REQUIRE(child.Signal(sig));
      const bool exited = child.WaitExit(2000);
      CHECK(exited);
      // Give an unfixed orphan a brief settle window before checking death.
      const bool grandchild_gone =
          child.WaitUntil([&] { return !ProcessRunning(grandchild); }, 1200);
      const termios after_exit = child.CurrentTermios();
      child.SyncVt();
      CHECK_MESSAGE(grandchild_gone,
                    "editor grandchild still running after Pike signal exit: ",
                    grandchild);
      if (!grandchild_gone) {
        (void)::kill(grandchild, SIGKILL);
      }
      if (exited) {
        CheckSignalRestored(child, sig, after_exit,
                            std::string_view{child.output().data() + tail_off,
                                             child.output().size() - tail_off});
      }
    }
  }
}

TEST_CASE("TUI tty signal injection: TIOCSIG SIGINT outside editor exits 130") {
  for (const char* mode : {"fullscreen", "regular"}) {
    CAPTURE(std::string{mode});
    TempDir cfg;
    const std::vector<std::string> args{"--tui-mode", mode, "--no-session",
                                        "--no-mcp"};
    SignalPtyChild child{
        args, SignalTuiEnv(cfg, cfg.Path()), cfg.Path(), 100, 30, true};
    REQUIRE(child.Ready(std::string_view{mode} == "fullscreen"));
    child.WaitOutputQuiet();
    const std::size_t tail_off = child.output().size();
    REQUIRE(child.InjectTtySignal(SIGINT));
    const bool exited = child.WaitExit(1500);
    const termios after_exit = child.CurrentTermios();
    child.SyncVt();
    CHECK(exited);
    if (exited) {
      CheckSignalRestored(child, SIGINT, after_exit,
                          std::string_view{child.output().data() + tail_off,
                                           child.output().size() - tail_off});
    }
  }
}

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
        const auto obs = SendSignalAndObserve(child, sig);
        CHECK(obs.exited);
        if (obs.exited) {
          CheckSignalRestored(child, sig, obs.after_termios, obs.tail);
          CheckNoConversationReplay(obs.tail);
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
        const auto obs = SendSignalAndObserve(child, sig);
        CHECK(obs.exited);
        if (obs.exited) {
          CheckSignalRestored(child, sig, obs.after_termios, obs.tail);
          CheckNoConversationReplay(obs.tail);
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
        const std::string reqs = cfg.Path() + "/reqs";
        CreateDirectories(reqs);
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
                         {"EDITOR=" + ed, "PIKE_MOCK_SSE=" + sse,
                          "PIKE_MOCK_CAPTURE_DIR=" + reqs}),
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

        // Hold the editor closed: Pike must exit before the editor ever
        // returns, not merely once the editor eventually exits.
        const auto obs = SendSignalAndObserve(child, sig, 1500);
        CHECK(obs.exited);
        if (obs.exited) {
          CheckSignalRestored(child, sig, obs.after_termios, obs.tail);
          CheckNoConversationReplay(obs.tail);
          // Non-tautological non-submission proof: capture directory recorded
          // seed request 0, and no follow-up turn carried editor text.
          std::error_code ec;
          CHECK(std::filesystem::exists(reqs + "/request-0.json", ec));
          CHECK_FALSE(std::filesystem::exists(reqs + "/request-1.json", ec));
          const std::string draft_path = ReadFile(draft_path_file);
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

TEST_CASE("TUI signal during startup: masked INT, TERM and HUP exit cleanly") {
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
            while (!hex.empty() && (hex.front() == ' ' || hex.front() == '\t'))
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
      const auto obs = SendSignalAndObserve(child, sig, 3000);
      CHECK(obs.exited);
      if (obs.exited) {
        CheckSignalRestored(child, sig, obs.after_termios, obs.tail);
      }
    }
  }
}

TEST_CASE(
    "TUI terminal disconnect during editor: master close exits 129 promptly") {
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

TEST_CASE(
    "TUI external editor non-zero exit: keeps and submits original draft") {
  for (const char* mode : {"fullscreen", "regular"}) {
    CAPTURE(std::string{mode});
    const bool fullscreen = std::string_view{mode} == "fullscreen";
    TempDir cfg, sdir;
    WriteFile(sdir.Path() + "/turn-0.sse", sse::ChatTurn("REPLY_ONE_306"));
    const std::string reqs = cfg.Path() + "/reqs";
    CreateDirectories(reqs);
    const std::string ed = cfg.Path() + "/failing-editor.sh";
    WriteFile(ed,
              "#!/bin/sh\n"
              "printf 'PARTIAL_EDIT_MUST_NOT_LOAD' > \"$1\"\n"
              "exit 2\n");
    REQUIRE(::chmod(ed.c_str(), 0700) == 0);
    const std::vector<std::string> args{"--tui-mode", mode, "--no-session",
                                        "--no-mcp"};
    SignalPtyChild child{
        args,
        SignalTuiEnv(cfg, cfg.Path(),
                     {"PIKE_MOCK_SSE_DIR=" + sdir.Path(), "EDITOR=" + ed,
                      "PIKE_MOCK_CAPTURE_DIR=" + reqs}),
        cfg.Path()};
    REQUIRE(child.Ready(fullscreen));
    REQUIRE(child.Write("ORIGINAL_DRAFT_306"));
    REQUIRE(child.WaitUntil(
        [&] { return child.vt().Contains("ORIGINAL_DRAFT_306"); }, 3000));
    child.WaitOutputQuiet();
    REQUIRE(child.Write("\x07"));
    REQUIRE(child.WaitUntil(
        [&] {
          return child.vt().Contains("external editor exited with code 2") &&
                 (fullscreen ? child.vt().AltScreen() : true) &&
                 (child.CurrentTermios().c_lflag & ICANON) == 0;
        },
        5000));
    child.WaitOutputQuiet();
    child.SyncVt();
    CHECK_FALSE(child.exited());
    CHECK(child.vt().Contains("ORIGINAL_DRAFT_306"));
    CHECK_FALSE(child.vt().Contains("PARTIAL_EDIT_MUST_NOT_LOAD"));
    CHECK_FALSE(child.vt().Contains("loaded prompt from external editor"));

    // Submitting the draft must send the original draft, never editor text.
    REQUIRE(child.Write("\r"));
    REQUIRE(child.WaitFor("REPLY_ONE_306", 5000));
    std::error_code ec;
    REQUIRE(std::filesystem::exists(reqs + "/request-0.json", ec));
    CHECK_FALSE(std::filesystem::exists(reqs + "/request-1.json", ec));
    const std::string req0 = ReadFile(reqs + "/request-0.json");
    CHECK(req0.find("ORIGINAL_DRAFT_306") != std::string::npos);
    CHECK(req0.find("PARTIAL_EDIT_MUST_NOT_LOAD") == std::string::npos);

    REQUIRE(child.Write("/quit\r"));
    REQUIRE(child.WaitExit(3000));
    CHECK(child.exit_code() == 0);
  }
}
