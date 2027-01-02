#include "pike/cli/HostProtocol.hpp"

#include "CliUtils.hpp"
#include "StdoutLineWriter.hpp"
#include "pike/support/PipeFramer.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace pike::cli {

// ---- `pike --mode host` stdio runner ----

namespace host_detail {

class StdioHostRunner {
 public:
  explicit StdioHostRunner(pike::frontend::SessionChannel& ch)
      : channel_(ch),
        loop_(ch.Loop()),
        done_op_(loop_.CreateOp()),
        writer_(
            loop_, STDOUT_FILENO,
            [this]() {
              if (stdin_eof_ && endpoint_ && endpoint_->IsIdle()) {
                loop_.Complete(done_op_);
              }
            },
            [this](std::string_view msg) {
              write_failed_ = true;
              detail::EmitErr("Error: failed to write stdout: " +
                              std::string{msg});
              loop_.BeginCleanup();
              if (endpoint_) endpoint_->RequestShutdown();
              loop_.Complete(done_op_);
            }),
        endpoint_(std::make_unique<HostSessionEndpoint>(
            channel_, [this](std::string_view line) {
              if (!write_failed_) writer_.WriteLine(line);
            })) {
    endpoint_->SetOnIdle([this]() {
      if (stdin_eof_ && !writer_.HasPending()) {
        loop_.Complete(done_op_);
      }
    });
  }

  ~StdioHostRunner() {
    if (stdin_registered_) {
      (void)loop_.RemoveFd(STDIN_FILENO);
      stdin_registered_ = false;
    }
    endpoint_.reset();
  }
  StdioHostRunner(const StdioHostRunner&) = delete;
  StdioHostRunner& operator=(const StdioHostRunner&) = delete;
  StdioHostRunner(StdioHostRunner&&) = delete;
  StdioHostRunner& operator=(StdioHostRunner&&) = delete;

  [[nodiscard]] HostSessionEndpoint* Endpoint() noexcept {
    return endpoint_.get();
  }

  int Run() {
    if (writer_.Failed()) {
      detail::EmitErr("Error: failed to initialize stdout: " +
                      writer_.InitError());
      return 1;
    }
    if (!SetupStdin()) {
      return 1;
    }
    if (!stdin_registered_) {
      ScheduleBufferedStdin();
    }
    const auto status = loop_.RunUntil(
        done_op_, pike::EventLoop::Now() + std::chrono::hours{24});
    if (!status) {
      pike::EventLoop::WriteCleanupOutput(
          STDERR_FILENO, pike::FormatError(status.error()) + "\n");
      return 1;
    }
    return write_failed_ ? 1 : 0;
  }

 private:
  void FlushTrailing() {
    std::string_view pending = stdin_framer_.PendingInboundView();
    if (!pending.empty() && pending.back() == '\r') pending.remove_suffix(1);
    if (!pending.empty()) {
      const std::string line{pending};
      stdin_framer_.ClearInbound();
      if (!write_failed_) endpoint_->HandleLine(line);
    }
  }

  void OnStdinEof() {
    if (stdin_eof_) return;
    stdin_eof_ = true;
    loop_.BeginCleanup();
    if (stdin_registered_) {
      (void)loop_.RemoveFd(STDIN_FILENO);
      stdin_registered_ = false;
    }
    endpoint_->RequestShutdown();
    if (endpoint_->IsIdle() && !writer_.HasPending()) {
      loop_.Complete(done_op_);
    }
  }

  void PumpStdin() {
    std::array<char, 16384> buf{};
    for (;;) {
      const ssize_t n = ::read(STDIN_FILENO, buf.data(), buf.size());
      if (n > 0) {
        const auto st = stdin_framer_.Feed(
            std::string_view{buf.data(), static_cast<std::size_t>(n)},
            [this](std::string_view line) {
              if (!write_failed_) endpoint_->HandleLine(line);
            });
        if (!st.has_value()) {
          write_failed_ = true;
          detail::EmitErr("Error: stdin framing failed: " + st.error().message);
          loop_.BeginCleanup();
          endpoint_->RequestShutdown();
          loop_.Complete(done_op_);
          return;
        }
        if (write_failed_) return;
        continue;
      }
      if (n == 0) {
        FlushTrailing();
        OnStdinEof();
        return;
      }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      OnStdinEof();
      return;
    }
  }

  bool SetupStdin() {
    struct stat stdin_st{};
    if (::fstat(STDIN_FILENO, &stdin_st) != 0) {
      detail::EmitErr(std::string{"Error: fstat(stdin) failed: "} +
                      std::strerror(errno));
      return false;
    }
    if (S_ISREG(stdin_st.st_mode)) return true;
    if (const auto nb = detail::EnableNonBlockingFd(STDIN_FILENO, "stdin");
        !nb.has_value()) {
      detail::EmitErr("Error: failed to initialize stdin: " +
                      nb.error().message);
      return false;
    }
    const auto reg = loop_.RegisterFd(
        STDIN_FILENO, EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR,
        [this](std::uint32_t ev) {
          if ((ev & EPOLLIN) != 0U) {
            PumpStdin();
            if (stdin_eof_ || write_failed_) return;
          }
          if ((ev & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) != 0U) {
            OnStdinEof();
          }
        });
    if (reg.has_value()) {
      stdin_registered_ = true;
      return true;
    }
    if (reg.error().sys_or_http_code == EPERM) return true;
    detail::EmitErr("Error: failed to monitor stdin: " + reg.error().message);
    return false;
  }

  void ScheduleBufferedStdin() {
    if (auto all = detail::ReadAllFromFd(STDIN_FILENO, "stdin");
        all.has_value()) {
      buffered_stdin_ = std::move(*all);
    } else {
      detail::EmitErr("Error: " + all.error().message);
      write_failed_ = true;
    }
    (void)loop_.ScheduleTimer(pike::EventLoop::Now(), [this]() {
      if (!write_failed_) {
        (void)stdin_framer_.Feed(buffered_stdin_,
                                 [this](std::string_view line) {
                                   if (!write_failed_) {
                                     endpoint_->HandleLine(line);
                                   }
                                 });
        FlushTrailing();
        OnStdinEof();
      } else {
        loop_.Complete(done_op_);
      }
    });
  }

  pike::frontend::SessionChannel& channel_;
  pike::EventLoop& loop_;
  pike::OpId done_op_{0};
  bool stdin_eof_{false};
  bool write_failed_{false};
  bool stdin_registered_{false};
  std::string buffered_stdin_{};
  pike::PipeFramer stdin_framer_{pike::PipeFramerLimits{
      .max_inbound_line_bytes = std::numeric_limits<std::size_t>::max(),
      .max_outbound_bytes = std::numeric_limits<std::size_t>::max(),
      .skip_empty_lines = true,
  }};
  detail::StdoutLineWriter writer_;
  std::unique_ptr<HostSessionEndpoint> endpoint_;
};

}  // namespace host_detail

int RunHostMode(const HostOptions& options) {
  detail::IgnoreSigpipe();

  struct AuthRouter {
    HostSessionEndpoint* endpoint{nullptr};
  };
  auto router = std::make_shared<AuthRouter>();
  pike::tools::McpAuthRefreshCallback auth_cb =
      [router](const pike::tools::McpAuthRefreshRequest& req,
               std::move_only_function<void(
                   pike::Result<pike::tools::McpAuthRefreshResponse>)>
                   cb) -> pike::AsyncOp {
    if (router->endpoint == nullptr) {
      if (cb) {
        cb(pike::Fail(pike::ErrorCode::kCancelled,
                      "host endpoint not initialized"));
      }
      return {};
    }
    return router->endpoint->RequestMcpAuthRefresh(req, std::move(cb));
  };

  pike::frontend::SessionChannel::Options open_opts{
      .spec = options.spec,
      .async_mcp_startup = true,
      .strict_mcp_config = true,
      .prepare_exec_catalog = false,
      .on_mcp_auth_refresh = std::move(auth_cb),
  };
  auto ch_res = pike::frontend::SessionChannel::Open(std::move(open_opts));
  if (!ch_res.has_value()) {
    detail::EmitErr(pike::FormatError(ch_res.error()));
    return 2;
  }
  host_detail::StdioHostRunner runner{**ch_res};
  router->endpoint = runner.Endpoint();
  const int rc = runner.Run();
  router->endpoint = nullptr;
  return rc;
}

}  // namespace pike::cli
