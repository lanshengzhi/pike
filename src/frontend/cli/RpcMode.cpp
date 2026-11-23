#include "pike/cli/RpcMode.hpp"

#include "RpcSessionDriver.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <unistd.h>
#include <utility>

namespace pike::cli {
namespace {

void WriteStderrLine(std::string_view text) {
  std::fwrite(text.data(), 1, text.size(), stderr);
  std::fputc('\n', stderr);
  std::fflush(stderr);
}

void WriteStdoutJsonLine(std::string_view json_line) {
  std::fwrite(json_line.data(), 1, json_line.size(), stdout);
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

struct RpcStdinPump {
  pike::frontend::FrontendRuntime& runtime;
  RpcSessionDriver& driver;
  pike::EventLoop& loop;
  pike::OpId shutdown_op{0};
  std::string read_buffer{};
  bool fd_registered{false};
  bool closed{false};

  void FlushLines() {
    while (true) {
      const std::size_t nl = read_buffer.find('\n');
      if (nl == std::string::npos) {
        break;
      }
      std::string line = read_buffer.substr(0, nl);
      read_buffer.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      driver.HandleLine(line);
    }
  }

  void HandleEof() {
    if (closed) {
      return;
    }
    closed = true;
    if (!read_buffer.empty()) {
      if (read_buffer.back() == '\r') {
        read_buffer.pop_back();
      }
      std::string trailing = std::move(read_buffer);
      read_buffer.clear();
      if (!trailing.empty()) {
        driver.HandleLine(trailing);
      }
    }
    if (fd_registered) {
      (void)loop.RemoveFd(STDIN_FILENO);
      fd_registered = false;
    }
    if (runtime.Session().HasActiveWork()) {
      (void)runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::InterruptRun{}});
    }
    loop.Complete(shutdown_op);
  }

  void DrainStdin() {
    char chunk[8192];
    while (!closed) {
      const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
      if (n > 0) {
        read_buffer.append(chunk, static_cast<std::size_t>(n));
        FlushLines();
        continue;
      }
      if (n == 0) {
        HandleEof();
        return;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return;
      }
      HandleEof();
      return;
    }
  }
};

}  // namespace

int RunRpcMode(const pike::frontend::FrontendRuntime::Options& options) {
  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);

  pike::frontend::FrontendRuntime::Options runtime_options = options;
  runtime_options.async_mcp_startup = true;

  auto runtime = pike::frontend::FrontendRuntime::Open(
      std::move(runtime_options),
      [](std::string_view server_name, std::string_view url) {
        WriteStderrLine("MCP server '" + std::string{server_name} +
                        "' requires OAuth authorization; open:\n" +
                        std::string{url});
      });
  if (!runtime.has_value()) {
    WriteStderrLine(pike::FormatError(runtime.error()));
    return 2;
  }

  for (const std::string& diag : (*runtime)->StartupDiagnostics()) {
    WriteStderrLine("Warning: " + diag);
  }

  RpcSessionDriver driver{**runtime, WriteStdoutJsonLine};
  pike::EventLoop& loop = (*runtime)->Loop();
  RpcStdinPump pump{
      .runtime = **runtime,
      .driver = driver,
      .loop = loop,
      .shutdown_op = loop.CreateOp(),
  };

  // Configure stdin non-blocking so the single-threaded EventLoop drives
  // incoming JSONL commands concurrently with active streams and tool calls.
  const int orig_flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
  if (orig_flags >= 0) {
    (void)::fcntl(STDIN_FILENO, F_SETFL, orig_flags | O_NONBLOCK);
  }

  const pike::Status reg = loop.RegisterFd(
      STDIN_FILENO, EPOLLIN | EPOLLRDHUP | EPOLLHUP,
      [&pump](std::uint32_t events) {
        if ((events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP | EPOLLERR)) != 0U) {
          pump.DrainStdin();
          if ((events & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) != 0U) {
            pump.HandleEof();
          }
        }
      });

  if (reg.has_value()) {
    pump.fd_registered = true;
  } else {
    // Regular files and /dev/null return EPERM from epoll_ctl; drain them on
    // the reactor's first tick instead.
    (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{0}, [&pump]() {
      pump.DrainStdin();
      pump.HandleEof();
    });
  }

  // Top-level CLI driver pump (permitted outer boundary per ADR-0012).
  int exit_code = 0;
  while (!pump.closed) {
    const pike::Status st = loop.RunUntil(
        pump.shutdown_op, pike::EventLoop::Now() + std::chrono::hours{24});
    if (st.has_value()) {
      break;
    }
    if (st.error().code != pike::ErrorCode::kTimeout) {
      WriteStderrLine(pike::FormatError(st.error()));
      exit_code = 1;
      break;
    }
  }

  if (pump.fd_registered) {
    (void)loop.RemoveFd(STDIN_FILENO);
  }
  if (orig_flags >= 0) {
    (void)::fcntl(STDIN_FILENO, F_SETFL, orig_flags);
  }
  return exit_code;
}

}  // namespace pike::cli
