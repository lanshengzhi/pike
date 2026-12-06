#pragma once

#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace pike::cli {

// Resolves the default Unix domain socket path for `pike daemon` from
// `PIKE_DAEMON_SOCKET`, `XDG_RUNTIME_DIR`, or the Pike state directory.
[[nodiscard]] std::string ResolveDefaultDaemonSocketPath();

// Single-threaded, epoll-driven resident daemon hosting multiplexed warm
// SessionChannels over a Linux AF_UNIX stream socket.
class DaemonServer {
 public:
  struct Options {
    std::string socket_path{};
    pike::frontend::SessionChannel::Options runtime{};
    bool install_signal_handlers{false};
  };

  struct Stats {
    std::int64_t pid{0};
    std::uint64_t uptime_ms{0};
    std::size_t active_sessions{0};
    std::size_t connected_clients{0};
    std::uint64_t requests_handled{0};
  };

  DaemonServer(pike::EventLoop& loop, Options options);
  ~DaemonServer();

  DaemonServer(const DaemonServer&) = delete;
  DaemonServer& operator=(const DaemonServer&) = delete;
  DaemonServer(DaemonServer&&) = delete;
  DaemonServer& operator=(DaemonServer&&) = delete;

  // Binds and listens on the Unix domain socket and registers epoll watchers.
  [[nodiscard]] pike::Status Start();
  // Stops accepting clients, closes resident sessions, and unlinks the socket.
  void Stop();
  // Blocks the caller's EventLoop until `daemon_shutdown` or a termination
  // signal is received.
  [[nodiscard]] pike::Status RunUntilStopped();

  [[nodiscard]] bool IsRunning() const noexcept;
  [[nodiscard]] const std::string& SocketPath() const noexcept;
  [[nodiscard]] Stats CurrentStats() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Executes one synchronous NDJSON request against a running daemon socket and
// returns the single-line JSON response.
[[nodiscard]] pike::Result<std::string> SendDaemonRequest(
    std::string_view socket_path, std::string_view request_json,
    std::uint64_t timeout_ms = 60'000U);

[[nodiscard]] std::string FormatDaemonHelp();

// Entry point for `pike daemon <start|status|stop|sessions|exec> ...`.
int RunDaemonCommand(std::span<const std::string_view> args);

}  // namespace pike::cli
