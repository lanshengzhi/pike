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
#include <system_error>
#include <termios.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::test {

class PtyProcess {
 public:
  static std::optional<PtyProcess> Spawn(const std::vector<std::string>& args,
                                         const std::vector<std::string>& env,
                                         const std::string& cwd = {},
                                         int cols = 100, int rows = 30) {
    std::vector<std::string> cenv = env;
    bool has_dir = false;
    for (const auto& e : cenv)
      if (e.starts_with("PIKE_SESSION_DIR=") ||
          e.starts_with("PIKE_DATA_DIR=")) {
        has_dir = true;
        break;
      }
    std::string auto_dir;
    if (!has_dir) {
      static std::atomic<unsigned> seq{0};
      auto_dir = "/tmp/pike-pty-sessions-" + std::to_string(::getpid()) + "-" +
                 std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
      cenv.push_back("PIKE_SESSION_DIR=" + auto_dir);
    }
    winsize ws{};
    ws.ws_row = static_cast<unsigned short>(rows);
    ws.ws_col = static_cast<unsigned short>(cols);
    int master = -1;
    const pid_t pid = ::forkpty(&master, nullptr, nullptr, &ws);
    if (pid < 0) return std::nullopt;
    if (pid == 0) ExecPike(args, cenv, cwd);
    (void)::fcntl(master, F_SETFL, ::fcntl(master, F_GETFL, 0) | O_NONBLOCK);
    PtyProcess p;
    p.pid_ = pid;
    p.master_ = master;
    p.session_dir_ = std::move(auto_dir);
    return p;
  }

  PtyProcess() = default;
  PtyProcess(PtyProcess&& o) noexcept { MoveFrom(std::move(o)); }
  PtyProcess& operator=(PtyProcess&& o) noexcept {
    if (this != &o) {
      Cleanup();
      MoveFrom(std::move(o));
    }
    return *this;
  }
  PtyProcess(const PtyProcess&) = delete;
  PtyProcess& operator=(const PtyProcess&) = delete;
  ~PtyProcess() { Cleanup(); }

  [[nodiscard]] bool Write(std::string_view b) {
    for (std::size_t off = 0; off < b.size();) {
      const ssize_t n = ::write(master_, b.data() + off, b.size() - off);
      if (n < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      off += static_cast<std::size_t>(n);
    }
    return true;
  }
  [[nodiscard]] bool DisableEcho() {
    termios s{};
    if (::tcgetattr(master_, &s) != 0) return false;
    s.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    return ::tcsetattr(master_, TCSANOW, &s) == 0;
  }
  [[nodiscard]] bool Resize(int cols, int rows) {
    if (master_ < 0) return false;
    winsize ws{};
    ws.ws_row = static_cast<unsigned short>(rows);
    ws.ws_col = static_cast<unsigned short>(cols);
    return ::ioctl(master_, TIOCSWINSZ, &ws) == 0;
  }
  [[nodiscard]] bool Signal(int sig) const {
    return pid_ > 0 && !reaped_ && ::kill(pid_, sig) == 0;
  }
  void CloseMaster() {
    if (master_ >= 0) {
      (void)::close(master_);
      master_ = -1;
    }
  }

  [[nodiscard]] bool WaitForOnLoop(EventLoop& loop, std::string_view needle,
                                   EventLoop::Deadline deadline) {
    if (output_.contains(needle)) return true;
    const OpId done = loop.CreateOp();
    if (!loop.RegisterFd(master_, EPOLLIN,
                         [&](std::uint32_t) {
                           if (!Pump(0) || output_.contains(needle))
                             loop.Complete(done);
                         })
             .has_value()) {
      loop.Complete(done);
      return false;
    }
    const auto st = loop.RunUntil(done, deadline);
    (void)loop.RemoveFd(master_);
    if (!st.has_value()) loop.Complete(done);
    return st.has_value() && output_.contains(needle);
  }

  template <typename Pred>
  [[nodiscard]] bool WaitUntil(Pred&& pred, int timeout_ms) {
    const auto dl = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds{timeout_ms};
    if (pred(output_)) return true;
    while (std::chrono::steady_clock::now() < dl) {
      (void)Pump(20);
      if (pred(output_)) return true;
      if (ReapIfExited()) {
        (void)Pump(20);
        return pred(output_);
      }
    }
    (void)Pump(20);
    return pred(output_);
  }

  [[nodiscard]] bool WaitFor(std::string_view needle, int timeout_ms) {
    return WaitForCount(needle, 1, timeout_ms);
  }
  [[nodiscard]] bool WaitForCount(std::string_view needle, std::size_t count,
                                  int timeout_ms) {
    return WaitUntil(
        [needle, count](const std::string& out) {
          return CountOccurrences(out, needle) >= count;
        },
        timeout_ms);
  }
  [[nodiscard]] bool WaitIdle(int timeout_ms) {
    return WaitForCount("idle", 1, timeout_ms);
  }
  [[nodiscard]] bool WaitExit(int timeout_ms) {
    const auto dl = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds{timeout_ms};
    while (std::chrono::steady_clock::now() < dl) {
      (void)Pump(20);
      if (ReapIfExited()) {
        (void)Pump(20);
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] std::string ReadRemaining(int timeout_ms) {
    const auto dl = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds{timeout_ms};
    while (std::chrono::steady_clock::now() < dl && Pump(20)) {
    }
    return output_;
  }

  [[nodiscard]] const std::string& output() const { return output_; }
  [[nodiscard]] int exit_code() const { return exit_code_; }
  [[nodiscard]] bool exited() const { return reaped_; }

 private:
  static std::size_t CountOccurrences(std::string_view hay,
                                      std::string_view needle) {
    if (needle.empty()) return 0;
    std::size_t n = 0;
    for (std::size_t pos = 0;
         (pos = hay.find(needle, pos)) != std::string_view::npos;
         pos += needle.size())
      ++n;
    return n;
  }

  bool Pump(int timeout_ms) {
    if (master_ < 0) return false;
    pollfd pfd{master_, POLLIN, 0};
    const int ready = ::poll(&pfd, 1, timeout_ms);
    if (ready <= 0) return ready == 0 || errno == EINTR;
    char buf[8192];
    while (true) {
      const ssize_t n = ::read(master_, buf, sizeof(buf));
      if (n > 0) {
        output_.append(buf, static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
    }
  }

  bool ReapIfExited() {
    if (reaped_ || pid_ <= 0) return true;
    int status = 0;
    if (::waitpid(pid_, &status, WNOHANG) != pid_) return false;
    exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    reaped_ = true;
    CloseMaster();
    RemoveDatabase();
    return true;
  }

  void MoveFrom(PtyProcess&& o) {
    pid_ = std::exchange(o.pid_, -1);
    master_ = std::exchange(o.master_, -1);
    output_ = std::move(o.output_);
    session_dir_ = std::move(o.session_dir_);
    exit_code_ = o.exit_code_;
    reaped_ = std::exchange(o.reaped_, true);
  }
  void RemoveDatabase() {
    if (session_dir_.empty()) return;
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
    CloseMaster();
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
                                 const std::string& cwd = {}, int cols = 100,
                                 int rows = 30) {
  auto p = PtyProcess::Spawn(args, env, cwd, cols, rows);
  REQUIRE(p.has_value());
  return std::move(*p);
}

}  // namespace pike::test
