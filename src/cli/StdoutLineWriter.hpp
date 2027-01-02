#pragma once

#include "pike/frontend/TerminalText.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StrFormat.hpp"

#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace pike::cli::detail {

inline void IgnoreSigpipe() noexcept { (void)::signal(SIGPIPE, SIG_IGN); }

inline pike::Status EnableNonBlockingFd(int fd, std::string_view label) {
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

class StdoutLineWriter {
 public:
  StdoutLineWriter(pike::EventLoop& loop, int fd,
                   std::function<void()> on_drained,
                   std::function<void(std::string_view)> on_error)
      : loop_(loop),
        fd_(fd),
        on_drained_(std::move(on_drained)),
        on_error_(std::move(on_error)) {
    struct stat st{};
    if (::fstat(fd_, &st) != 0) {
      failed_ = true;
      init_error_ =
          std::string{"fstat(stdout) failed: "} + std::strerror(errno);
      return;
    }
    if (!S_ISREG(st.st_mode)) {
      if (const auto nb = EnableNonBlockingFd(fd_, "stdout"); !nb.has_value()) {
        failed_ = true;
        init_error_ = nb.error().message;
      }
    }
  }

  ~StdoutLineWriter() { Disarm(); }
  StdoutLineWriter(const StdoutLineWriter&) = delete;
  StdoutLineWriter& operator=(const StdoutLineWriter&) = delete;
  StdoutLineWriter(StdoutLineWriter&&) = delete;
  StdoutLineWriter& operator=(StdoutLineWriter&&) = delete;

  [[nodiscard]] bool Failed() const noexcept { return failed_; }
  [[nodiscard]] const std::string& InitError() const noexcept {
    return init_error_;
  }
  [[nodiscard]] bool HasPending() const noexcept {
    return framer_.HasPendingWrite();
  }

  void WriteLine(std::string_view line) {
    if (failed_) return;
    const auto st =
        ::isatty(fd_) != 0
            ? framer_.EnqueueLine(frontend::TerminalText::Show(line).View())
            : framer_.EnqueueLine(line);
    if (!st.has_value()) {
      Fail(st.error().message);
      return;
    }
    Flush();
  }

  void Flush() {
    if (failed_ || !framer_.HasPendingWrite()) return;
    const auto res = framer_.FlushToFd(fd_);
    if (!res.has_value()) {
      Fail(res.error().message);
      return;
    }
    if (*res) {
      Disarm();
      if (on_drained_) {
        auto cb = on_drained_;
        cb();
      }
      return;
    }
    if (!armed_) {
      const auto reg = loop_.RegisterFd(fd_, EPOLLOUT | EPOLLERR | EPOLLHUP,
                                        [this](std::uint32_t ev) {
                                          if ((ev & EPOLLERR) != 0U) {
                                            Fail("stdout stream error");
                                            return;
                                          }
                                          Flush();
                                        });
      if (!reg.has_value()) {
        Fail(reg.error().message);
        return;
      }
      armed_ = true;
    }
  }

 private:
  void Disarm() noexcept {
    if (armed_) {
      (void)loop_.RemoveFd(fd_);
      armed_ = false;
    }
  }

  void Fail(std::string_view msg) {
    failed_ = true;
    framer_.ClearOutbound();
    Disarm();
    if (on_error_) {
      auto cb = on_error_;
      cb(msg);
    }
  }

  pike::EventLoop& loop_;
  int fd_{-1};
  pike::PipeFramer framer_{pike::PipeFramerLimits{
      .max_outbound_bytes = std::numeric_limits<std::size_t>::max(),
  }};
  bool armed_{false};
  bool failed_{false};
  std::string init_error_{};
  std::function<void()> on_drained_{};
  std::function<void(std::string_view)> on_error_{};
};

}  // namespace pike::cli::detail
