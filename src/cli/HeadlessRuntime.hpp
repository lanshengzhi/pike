#pragma once

#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace pike::cli::detail {

inline void WriteStderrLine(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
}

// Ensures closed stdout pipes surface `EPIPE` via write() instead of killing
// the headless process with SIGPIPE.
inline void IgnoreSigpipe() noexcept { (void)::signal(SIGPIPE, SIG_IGN); }

// Non-blocking line writer registered on `EventLoop` for stdout JSON/RPC
// output. Buffers backpressured writes via `EPOLLOUT` (with direct write
// fallback for regular files) and fails closed on `fcntl`, `epoll`, or `write`
// errors.
class ReactorLineWriter {
 public:
  ReactorLineWriter(pike::EventLoop& loop, int fd,
                    std::function<void()> on_drained,
                    std::function<void(std::string_view)> on_error)
      : loop_(loop),
        fd_(fd),
        on_drained_(std::move(on_drained)),
        on_error_(std::move(on_error)) {
    IgnoreSigpipe();
    struct stat st{};
    if (::fstat(fd_, &st) != 0) {
      init_error_ = std::string{"fstat failed: "} + std::strerror(errno);
      return;
    }
    is_regular_file_ = S_ISREG(st.st_mode);
    if (!is_regular_file_) {
      const int flags = ::fcntl(fd_, F_GETFL, 0);
      if (flags < 0) {
        init_error_ =
            std::string{"fcntl(F_GETFL) failed: "} + std::strerror(errno);
        return;
      }
      if ((flags & O_NONBLOCK) == 0 &&
          ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK) != 0) {
        init_error_ =
            std::string{"fcntl(F_SETFL) failed: "} + std::strerror(errno);
      }
    }
  }

  ~ReactorLineWriter() { UnregisterWriteWatch(); }

  ReactorLineWriter(const ReactorLineWriter&) = delete;
  ReactorLineWriter& operator=(const ReactorLineWriter&) = delete;
  ReactorLineWriter(ReactorLineWriter&&) = delete;
  ReactorLineWriter& operator=(ReactorLineWriter&&) = delete;

  [[nodiscard]] bool HasPending() const noexcept { return !queue_.empty(); }
  [[nodiscard]] bool Failed() const noexcept {
    return failed_ || !init_error_.empty();
  }
  [[nodiscard]] const std::string& InitError() const noexcept {
    return init_error_;
  }

  void WriteLine(std::string_view line) {
    if (failed_) {
      return;
    }
    if (!init_error_.empty()) {
      ReportError(init_error_);
      return;
    }
    std::string framed;
    framed.reserve(line.size() + 1);
    framed.append(line);
    framed.push_back('\n');
    queue_.push_back(std::move(framed));
    Flush();
  }

 private:
  void Flush() {
    while (!queue_.empty()) {
      const std::string& front = queue_.front();
      const char* ptr = front.data() + front_offset_;
      const std::size_t rem = front.size() - front_offset_;
      const ssize_t n = ::write(fd_, ptr, rem);
      if (n > 0) {
        front_offset_ += static_cast<std::size_t>(n);
        if (front_offset_ == front.size()) {
          queue_.pop_front();
          front_offset_ = 0;
        }
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        RegisterWriteWatch();
        return;
      }
      const int err = n < 0 ? errno : EIO;
      ReportError(std::strerror(err));
      return;
    }
    UnregisterWriteWatch();
    if (on_drained_) {
      auto cb = on_drained_;
      cb();
    }
  }

  void RegisterWriteWatch() {
    if (watch_registered_ || failed_) {
      return;
    }
    const pike::Status reg = loop_.RegisterFd(
        fd_, EPOLLOUT | EPOLLERR | EPOLLHUP, [this](std::uint32_t events) {
          if ((events & EPOLLERR) != 0U) {
            ReportError("stdout stream error");
            return;
          }
          Flush();
        });
    if (!reg.has_value()) {
      ReportError("failed to register stdout EPOLLOUT watch: " +
                  reg.error().message);
      return;
    }
    watch_registered_ = true;
  }

  void UnregisterWriteWatch() {
    if (watch_registered_) {
      (void)loop_.RemoveFd(fd_);
      watch_registered_ = false;
    }
  }

  void ReportError(std::string_view msg) {
    failed_ = true;
    queue_.clear();
    front_offset_ = 0;
    UnregisterWriteWatch();
    if (on_error_) {
      auto cb = on_error_;
      cb(msg);
    }
  }

  pike::EventLoop& loop_;
  int fd_{-1};
  bool is_regular_file_{false};
  bool watch_registered_{false};
  bool failed_{false};
  std::string init_error_{};
  std::deque<std::string> queue_{};
  std::size_t front_offset_{0};
  std::function<void()> on_drained_{};
  std::function<void(std::string_view)> on_error_{};
};

// Shared startup helper for headless CLI modes (`-p`, `--mode json`,
// `--mode rpc`): exports agent environment markers, prepares the model catalog,
// opens `FrontendRuntime`, and routes OAuth/startup errors to stderr.
inline pike::Result<std::unique_ptr<pike::frontend::FrontendRuntime>>
OpenHeadlessRuntime(pike::frontend::FrontendRuntime::Options options) {
  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);

  options.prepare_exec_catalog = true;
  return pike::frontend::FrontendRuntime::Open(
      std::move(options),
      [](std::string_view server_name, std::string_view url) {
        WriteStderrLine("MCP server '" + std::string{server_name} +
                        "' requires OAuth authorization; open:\n" +
                        std::string{url});
      });
}

}  // namespace pike::cli::detail
