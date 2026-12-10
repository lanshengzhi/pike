#pragma once

#include "pike/ai/StreamEvent.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpHost.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace pike::cli {

// Canonical Host Protocol major version negotiated by `initialize` and
// `daemon_attach` (ADR-0003).
inline constexpr std::uint32_t kHostProtocolVersion = 1U;

// Honest Milestone 1 capability set advertised by `initialize`,
// `daemon_attach`, and `daemon_ping` (M2–M4 flags remain intentionally
// unadvertised until implemented).
inline constexpr std::array<std::string_view, 15> kM1HostCapabilities = {{
    "host_protocol_v1",
    "scoped_history_projection",
    "execution_policy",
    "tool_approval",
    "mcp_elicitation",
    "ephemeral_mcp",
    "reconcile_mcp_servers",
    "mcp_auth_refresh",
    "native_turn_id",
    "native_resume",
    "active_steering",
    "live_tool_call_delta",
    "cache_policy",
    "dual_scope_telemetry",
    "project_trust",
}};

// Additive Milestone 2 capability flags advertised alongside
// `kM1HostCapabilities` by `initialize`, `daemon_attach`, `daemon_ping`, and
// `pike probe --json` on `protocol_version: 1`.
inline constexpr std::array<std::string_view, 5> kM2HostCapabilities = {{
    "fork_session",
    "plan_mode",
    "branch_rollback",
    "context_handoff",
    "structured_questions",
}};

inline constexpr std::size_t kHostCapabilityCount =
    kM1HostCapabilities.size() + kM2HostCapabilities.size();

template <typename Fn>
constexpr void ForEachHostCapability(const Fn& fn) {
  for (std::string_view cap : kM1HostCapabilities) {
    fn(cap);
  }
  for (std::string_view cap : kM2HostCapabilities) {
    fn(cap);
  }
}

// Canonical snake_case error code name for Host Protocol error responses.
[[nodiscard]] std::string_view ErrorCodeSnakeName(
    pike::ErrorCode code) noexcept;

// Writes a snake_case TokenUsage JSON object into `writer`.
void WriteHostTokenUsageJson(pike::json::Writer& writer,
                             const pike::ai::TokenUsage& usage);

// Encodes a scoped ReadModel snapshot as a Host Protocol `event` NDJSON frame.
[[nodiscard]] std::string EncodeHostSnapshotEvent(
    const pike::session::ReadModelBase& snapshot,
    pike::frontend::HistoryProjection projection =
        pike::frontend::HistoryProjection::kFull);

// Encodes one monotonically numbered ReadModelPatch as a Host Protocol `event`
// NDJSON frame.
[[nodiscard]] std::string EncodeHostPatchEvent(
    const pike::session::ReadModelPatch& patch);

struct HostOptions {
  pike::frontend::SessionSpec spec{};
};

// Host Protocol `fork_session` request delegated to an optional Resident
// Daemon handler when hosted inside `pike daemon`.
struct HostForkSessionRequest {
  std::optional<std::string> source_locator{};
  std::optional<std::string> source_key{};
  pike::session::ForkSnapshotRequest snapshot{};
};

// Transport-agnostic snake_case Host Protocol endpoint over one
// `SessionChannel`. Shared identically by stdio (`pike --mode host`) and
// Resident Daemon `AF_UNIX` (`daemon_attach`).
class HostSessionEndpoint {
 public:
  using OutputLineFn = std::function<void(std::string_view)>;
  using ForkSessionFn =
      std::function<pike::Result<pike::session::ForkSnapshotResult>(
          const HostForkSessionRequest&)>;

  HostSessionEndpoint(pike::frontend::SessionChannel& channel,
                      OutputLineFn write_line);
  ~HostSessionEndpoint();

  HostSessionEndpoint(const HostSessionEndpoint&) = delete;
  HostSessionEndpoint& operator=(const HostSessionEndpoint&) = delete;
  HostSessionEndpoint(HostSessionEndpoint&&) = delete;
  HostSessionEndpoint& operator=(HostSessionEndpoint&&) = delete;

  // Subscribes to the SessionChannel, emits the initial scoped ReadModel
  // snapshot (and any open host_requests), and streams ordered patches.
  // Called directly after `daemon_attach` or triggered automatically by
  // `initialize` in stdio `--mode host`.
  void Start(pike::frontend::HistoryProjection projection =
                 pike::frontend::HistoryProjection::kFull);

  // Parses and dispatches one inbound NDJSON Host Protocol frame (`request` or
  // `host_response`).
  void HandleLine(std::string_view line);

  // Issues a cancellable bidirectional `host_request(mcp_auth_refresh)` to the
  // attached External Host when a non-OAuth host-injected HTTP MCP server
  // returns HTTP 401/403.
  [[nodiscard]] pike::AsyncOp RequestMcpAuthRefresh(
      const pike::tools::McpAuthRefreshRequest& request,
      std::move_only_function<
          void(pike::Result<pike::tools::McpAuthRefreshResponse>)> on_complete);

  // Requests orderly shutdown (cancels pending host_requests, interrupts any
  // active Prompt Run clearing user queue, and aborts active user bash) while
  // keeping detached Background Jobs alive.
  void RequestShutdown();

  // True when no prompt run, user bash, compaction, or in-flight emit is
  // active.
  [[nodiscard]] bool IsIdle() const noexcept;

  // Registers a callback invoked whenever the endpoint transitions to idle.
  void SetOnIdle(std::function<void()> cb);

  // Registers an optional handler for `fork_session` (wired by Resident Daemon
  // so attached sessions can fork by `source_key` or any hosted/disk
  // `source_locator`).
  void SetForkSessionHandler(ForkSessionFn handler);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Headless `pike --mode host` runner over stdin/stdout speaking the single
// versioned snake_case Host Protocol.
int RunHostMode(const HostOptions& options);

}  // namespace pike::cli
