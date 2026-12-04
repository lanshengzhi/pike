#pragma once

#include "CliUtils.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/Result.hpp"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace pike::cli::detail {

inline void WriteStderrLine(std::string_view text) { EmitErr(text); }
inline void IgnoreSigpipe() noexcept { (void)::signal(SIGPIPE, SIG_IGN); }

[[nodiscard]] inline pike::Status EnableNonBlockingFd(int fd,
                                                      std::string_view label) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      pike::StrCat({"fcntl(", label, ", F_GETFL) failed: ",
                                    std::strerror(errno)}));
  }
  if ((flags & O_NONBLOCK) == 0 &&
      ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      pike::StrCat({"fcntl(", label, ", F_SETFL) failed: ",
                                    std::strerror(errno)}));
  }
  return pike::Ok();
}

[[nodiscard]] inline pike::Result<std::string> ReadAllFromFd(
    int fd, std::string_view label = "stdin") {
  std::string content;
  std::array<char, 8192> buf{};
  while (true) {
    const ssize_t n = ::read(fd, buf.data(), buf.size());
    if (n > 0) {
      content.append(buf.data(), static_cast<std::size_t>(n));
    } else if (n == 0) {
      return content;
    } else if (errno != EINTR) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          pike::StrCat({"failed to read ", label, ": ", std::strerror(errno)}));
    }
  }
}

// Non-blocking EventLoop stdout line writer backed by `pike::PipeFramer`.
class ReactorLineWriter {
 public:
  ReactorLineWriter(pike::EventLoop& loop, int fd,
                    std::function<void()> on_drained,
                    std::function<void(std::string_view)> on_error)
      : loop_(loop),
        fd_(fd),
        framer_(
            {.max_outbound_bytes = std::numeric_limits<std::size_t>::max()}),
        on_drained_(std::move(on_drained)),
        on_error_(std::move(on_error)) {
    IgnoreSigpipe();
    struct stat st{};
    if (::fstat(fd_, &st) != 0) {
      init_error_ = std::string{"fstat failed: "} + std::strerror(errno);
    } else if (!S_ISREG(st.st_mode)) {
      if (const pike::Status nb = EnableNonBlockingFd(fd_, "stdout");
          !nb.has_value()) {
        init_error_ = nb.error().message;
      }
    }
  }
  ~ReactorLineWriter() { UnregisterWriteWatch(); }
  ReactorLineWriter(const ReactorLineWriter&) = delete;
  ReactorLineWriter& operator=(const ReactorLineWriter&) = delete;
  ReactorLineWriter(ReactorLineWriter&&) = delete;
  ReactorLineWriter& operator=(ReactorLineWriter&&) = delete;

  [[nodiscard]] bool HasPending() const noexcept {
    return framer_.HasPendingWrite();
  }
  [[nodiscard]] bool Failed() const noexcept {
    return failed_ || !init_error_.empty();
  }
  [[nodiscard]] const std::string& InitError() const noexcept {
    return init_error_;
  }

  void WriteLine(std::string_view line) {
    if (failed_) return;
    if (!init_error_.empty()) return ReportError(init_error_);
    if (const pike::Status enq = framer_.EnqueueLine(line); !enq.has_value()) {
      return ReportError(enq.error().message);
    }
    Flush();
  }

 private:
  void Flush() {
    const auto res = framer_.FlushToFd(fd_);
    if (!res.has_value()) return ReportError(res.error().message);
    if (!*res) {
      if (!watch_registered_ && !failed_) {
        const pike::Status reg = loop_.RegisterFd(
            fd_, EPOLLOUT | EPOLLERR | EPOLLHUP, [this](std::uint32_t ev) {
              if ((ev & EPOLLERR) != 0U)
                return ReportError("stdout stream error");
              Flush();
            });
        if (!reg.has_value()) {
          return ReportError("failed to register stdout EPOLLOUT watch: " +
                             reg.error().message);
        }
        watch_registered_ = true;
      }
      return;
    }
    UnregisterWriteWatch();
    if (on_drained_) {
      auto cb = on_drained_;
      cb();
    }
  }

  void UnregisterWriteWatch() {
    if (watch_registered_) {
      (void)loop_.RemoveFd(fd_);
      watch_registered_ = false;
    }
  }

  void ReportError(std::string_view msg) {
    failed_ = true;
    framer_.ClearOutbound();
    UnregisterWriteWatch();
    if (on_error_) {
      auto cb = on_error_;
      cb(msg);
    }
  }

  pike::EventLoop& loop_;
  int fd_{-1};
  pike::PipeFramer framer_{};
  bool watch_registered_{false};
  bool failed_{false};
  std::string init_error_{};
  std::function<void()> on_drained_{};
  std::function<void(std::string_view)> on_error_{};
};

inline pike::Result<std::unique_ptr<pike::frontend::SessionChannel>>
OpenHeadlessRuntime(pike::frontend::SessionChannel::Options options) {
  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);
  options.prepare_exec_catalog = true;
  return pike::frontend::SessionChannel::Open(
      std::move(options),
      [](std::string_view server_name, std::string_view url) {
        WriteStderrLine(
            pike::StrCat({"MCP server '", server_name,
                          "' requires OAuth authorization; open:\n", url}));
      });
}

}  // namespace pike::cli::detail
