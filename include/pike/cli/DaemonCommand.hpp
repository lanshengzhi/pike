#pragma once

#include "pike/cli/PrintMode.hpp"
#include "pike/cli/RpcMode.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike::cli {

enum class DaemonRoutingMode : std::uint8_t {
  kOff = 0,
  kAuto,
  kRequire,
};

struct DaemonRouteOptions {
  DaemonRoutingMode mode{DaemonRoutingMode::kOff};
  std::string socket_path{};
  std::string session_key{};
};

// Resolves the default Unix domain socket path for `pike daemon` from
// `PIKE_DAEMON_SOCKET`, `XDG_RUNTIME_DIR`, or the Pike state directory.
[[nodiscard]] std::string ResolveDefaultDaemonSocketPath();

// Single-threaded, epoll-driven resident daemon hosting multiplexed warm
// SessionChannels over a Linux AF_UNIX stream socket.
class DaemonServer {
 public:
  struct Options {
    static constexpr std::chrono::milliseconds kDefaultIdleTtl{
        std::chrono::minutes{30}};
    static constexpr std::size_t kDefaultMaxSessions{16U};

    std::string socket_path{};
    pike::frontend::SessionChannel::Options runtime{};
    bool install_signal_handlers{false};
    // Idle expiration timeout for detached, Quiescent keyed Resident Sessions.
    // Zero disables TTL expiration.
    std::chrono::milliseconds idle_ttl{kDefaultIdleTtl};
    // Maximum total hosted Resident Sessions concurrently (must be >= 1).
    std::size_t max_sessions{kDefaultMaxSessions};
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

// Attempts to route a `-p` / `--mode json` invocation through an
// already-running Resident Daemon according to `route.mode` and ADR-0001 bypass
// rules. Returns an exit code when the daemon handled the run (or when
// `kRequire` failed fast), or `std::nullopt` when execution should fall back
// in-process.
[[nodiscard]] std::optional<int> TryRunPrintViaDaemon(
    const PrintOptions& options, const DaemonRouteOptions& route);

// Attempts to route a `--mode rpc` invocation through an already-running
// Resident Daemon via `daemon_attach_rpc` according to `route.mode` and
// ADR-0001 bypass rules. Returns an exit code when the daemon handled the
// session (or when `kRequire` failed fast), or `std::nullopt` when execution
// should fall back in-process.
[[nodiscard]] std::optional<int> TryRunRpcViaDaemon(
    const RpcOptions& options, const DaemonRouteOptions& route);

struct DaemonStartPlan {
  bool help_requested{false};
  DaemonServer::Options options{};
};

[[nodiscard]] pike::Result<DaemonStartPlan> ParseDaemonStartArgs(
    std::span<const std::string_view> args, bool env_offline = false);

[[nodiscard]] std::string FormatDaemonHelp();

// Entry point for `pike daemon <start|status|stop|sessions|exec> ...`.
int RunDaemonCommand(std::span<const std::string_view> args);

}  // namespace pike::cli
