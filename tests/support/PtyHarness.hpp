#pragma once

#include "PikeE2ERunner.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <termios.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::test {

// Headless PTY/TUI harness: spawns the real pike binary attached to a pseudo
// terminal, feeds keystrokes, and captures the raw ANSI byte stream. This is
// the End-to-End Surface seam for Main-Screen Scrollback Flow.
class PtyProcess {
 public:
  static std::optional<PtyProcess> Spawn(const std::vector<std::string>& args,
                                         const std::vector<std::string>& env,
                                         const std::string& cwd = {},
                                         int columns = 100, int rows = 30) {
    std::vector<std::string> child_env = env;
    bool has_session_dir = false;
    for (const std::string& entry : child_env) {
      if (entry.starts_with("PIKE_SESSION_DIR=") ||
          entry.starts_with("PIKE_DATA_DIR=")) {
        has_session_dir = true;
        break;
      }
    }
    std::string auto_dir;
    if (!has_session_dir) {
      static std::atomic<unsigned> counter{0};
      auto_dir =
          "/tmp/pike-pty-sessions-" + std::to_string(::getpid()) + "-" +
          std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
      child_env.push_back("PIKE_SESSION_DIR=" + auto_dir);
    }

    winsize window{};
    window.ws_col = static_cast<unsigned short>(columns);
    window.ws_row = static_cast<unsigned short>(rows);
    int master = -1;
    const pid_t pid = ::forkpty(&master, nullptr, nullptr, &window);
    if (pid < 0) {
      return std::nullopt;
    }
    if (pid == 0) {
      ExecPike(args, child_env, cwd);
    }

    (void)::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL, 0) | O_NONBLOCK);
    PtyProcess process;
    process.pid_ = pid;
    process.master_ = master;
    process.session_dir_ = std::move(auto_dir);
    return process;
  }

  PtyProcess() = default;
  PtyProcess(PtyProcess&& other) noexcept { MoveFrom(std::move(other)); }
  PtyProcess& operator=(PtyProcess&& other) noexcept {
    if (this != &other) {
      Cleanup();
      MoveFrom(std::move(other));
    }
    return *this;
  }
  PtyProcess(const PtyProcess&) = delete;
  PtyProcess& operator=(const PtyProcess&) = delete;

  ~PtyProcess() { Cleanup(); }

  [[nodiscard]] bool Write(std::string_view bytes) {
    std::size_t written = 0;
    while (written < bytes.size()) {
      const ssize_t chunk =
          ::write(master_, bytes.data() + written, bytes.size() - written);
      if (chunk < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      written += static_cast<std::size_t>(chunk);
    }
    return true;
  }

  [[nodiscard]] bool DisableEcho() {
    termios settings{};
    if (::tcgetattr(master_, &settings) != 0) {
      return false;
    }
    settings.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    return ::tcsetattr(master_, TCSANOW, &settings) == 0;
  }

  // Resizes the pseudo terminal. The child's kernel-side window size changes,
  // its foreground process group receives SIGWINCH, and TerminalColumns() /
  // TerminalRows() observe the new size.
  [[nodiscard]] bool Resize(int columns, int rows) {
    if (master_ < 0) {
      return false;
    }
    winsize window{};
    window.ws_col = static_cast<unsigned short>(columns);
    window.ws_row = static_cast<unsigned short>(rows);
    return ::ioctl(master_, TIOCSWINSZ, &window) == 0;
  }

  [[nodiscard]] bool Signal(int sig) const {
    return pid_ > 0 && !reaped_ && ::kill(pid_, sig) == 0;
  }

  // Closes the PTY master end to simulate an abrupt terminal/SSH hangup
  // (triggers both PTY EOF/EPOLLHUP and SIGHUP to the foreground process
  // group).
  void CloseMaster() {
    if (master_ >= 0) {
      (void)::close(master_);
      master_ = -1;
    }
  }

  // Pump a loopback peer while waiting for an interactive prompt.
  [[nodiscard]] bool WaitForOnLoop(EventLoop& loop, std::string_view needle,
                                   EventLoop::Deadline deadline) {
    if (output_.contains(needle)) {
      return true;
    }
    const OpId done = loop.CreateOp();
    const auto watched = loop.RegisterFd(master_, EPOLLIN, [&](std::uint32_t) {
      if (!Pump(0) || output_.contains(needle)) {
        loop.Complete(done);
      }
    });
    if (!watched.has_value()) {
      loop.Complete(done);
      return false;
    }
    const auto waited = loop.RunUntil(done, deadline);
    (void)loop.RemoveFd(master_);
    if (!waited.has_value()) {
      loop.Complete(done);
    }
    return waited.has_value() && output_.contains(needle);
  }

  template <typename Predicate>
  [[nodiscard]] bool WaitUntil(Predicate&& predicate, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{timeout_ms};
    if (predicate(output_)) {
      return true;
    }
    while (std::chrono::steady_clock::now() < deadline) {
      (void)Pump(20);
      if (predicate(output_)) {
        return true;
      }
      (void)ReapIfExited();
      if (reaped_) {
        (void)Pump(20);
        return predicate(output_);
      }
    }
    (void)Pump(20);
    return predicate(output_);
  }

  [[nodiscard]] bool WaitFor(std::string_view needle, int timeout_ms) {
    return WaitForCount(needle, 1, timeout_ms);
  }

  [[nodiscard]] bool WaitForCount(std::string_view needle, std::size_t count,
                                  int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{timeout_ms};
    while (std::chrono::steady_clock::now() < deadline) {
      (void)Pump(20);
      if (CountOccurrences(output_, needle) >= count) {
        return true;
      }
      (void)ReapIfExited();
      if (reaped_ && output_.find(needle) == std::string::npos) {
        // Keep draining briefly so diagnostics are complete.
        (void)Pump(20);
        return CountOccurrences(output_, needle) >= count;
      }
    }
    (void)Pump(20);
    return CountOccurrences(output_, needle) >= count;
  }

  [[nodiscard]] bool WaitIdle(int timeout_ms) {
    return WaitForCount("idle", 1, timeout_ms);
  }

  [[nodiscard]] bool WaitExit(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{timeout_ms};
    while (std::chrono::steady_clock::now() < deadline) {
      (void)Pump(20);
      if (ReapIfExited()) {
        (void)Pump(20);
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] std::string ReadRemaining(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds{timeout_ms};
    while (std::chrono::steady_clock::now() < deadline) {
      if (!Pump(20)) {
        break;
      }
    }
    return output_;
  }

  [[nodiscard]] const std::string& output() const { return output_; }
  [[nodiscard]] int exit_code() const { return exit_code_; }
  [[nodiscard]] bool exited() const { return reaped_; }

 private:
  static std::size_t CountOccurrences(std::string_view haystack,
                                      std::string_view needle) {
    if (needle.empty()) {
      return 0;
    }
    std::size_t count = 0;
    std::size_t position = 0;
    while ((position = haystack.find(needle, position)) !=
           std::string_view::npos) {
      ++count;
      position += needle.size();
    }
    return count;
  }

  // Returns false once the PTY master reports EOF/EIO.
  bool Pump(int timeout_ms) {
    if (master_ < 0) {
      return false;
    }
    pollfd descriptor{master_, POLLIN, 0};
    const int ready = ::poll(&descriptor, 1, timeout_ms);
    if (ready < 0) {
      return errno == EINTR;
    }
    if (ready == 0) {
      return true;
    }
    bool open = true;
    while (true) {
      char buffer[8192];
      const ssize_t bytes = ::read(master_, buffer, sizeof(buffer));
      if (bytes > 0) {
        output_.append(buffer, static_cast<std::size_t>(bytes));
        continue;
      }
      if (bytes == 0) {
        open = false;
        break;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      }
      open = false;
      break;
    }
    return open;
  }

  bool ReapIfExited() {
    if (reaped_) {
      return true;
    }
    if (pid_ <= 0) {
      return true;
    }
    int status = 0;
    const pid_t result = ::waitpid(pid_, &status, WNOHANG);
    if (result != pid_) {
      return false;
    }
    exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    reaped_ = true;
    if (master_ >= 0) {
      (void)::close(master_);
      master_ = -1;
    }
    RemoveDatabase();
    return true;
  }

  void MoveFrom(PtyProcess&& other) {
    pid_ = other.pid_;
    master_ = other.master_;
    output_ = std::move(other.output_);
    session_dir_ = std::move(other.session_dir_);
    exit_code_ = other.exit_code_;
    reaped_ = other.reaped_;
    other.pid_ = -1;
    other.master_ = -1;
    other.reaped_ = true;
  }

  void RemoveDatabase() {
    if (session_dir_.empty()) {
      return;
    }
    std::error_code ec;
    std::filesystem::remove_all(session_dir_, ec);
    session_dir_.clear();
  }

  void Cleanup() {
    if (pid_ > 0 && !reaped_) {
      (void)::kill(pid_, SIGKILL);
      int status = 0;
      (void)::waitpid(pid_, &status, 0);
      reaped_ = true;
    }
    if (master_ >= 0) {
      (void)::close(master_);
      master_ = -1;
    }
    RemoveDatabase();
  }

  pid_t pid_{-1};
  int master_{-1};
  std::string output_{};
  std::string session_dir_{};
  int exit_code_{-1};
  bool reaped_{false};
};

inline PtyProcess OpenPtySession(const std::vector<std::string>& args,
                                 const std::vector<std::string>& env,
                                 const std::string& cwd = {}, int columns = 100,
                                 int rows = 30) {
  auto process = PtyProcess::Spawn(args, env, cwd, columns, rows);
  REQUIRE(process.has_value());
  return std::move(*process);
}

}  // namespace pike::test
