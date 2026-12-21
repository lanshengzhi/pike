#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike {

class EventLoop;
class HttpClient;

}  // namespace pike

namespace pike::tools {

class ToolPipeline;

enum class McpServerState : std::uint8_t {
  kConnected = 0,
  kConnecting,
  kDisabled,
  kFailed,
  kNeedsAuth,
};

[[nodiscard]] constexpr std::string_view McpServerStateToString(
    McpServerState state) noexcept {
  switch (state) {
    case McpServerState::kConnected:
      return "ready";
    case McpServerState::kConnecting:
      return "connecting";
    case McpServerState::kDisabled:
      return "disabled";
    case McpServerState::kFailed:
      return "error";
    case McpServerState::kNeedsAuth:
      return "auth_required";
  }
  return "error";
}

struct McpServerSnapshot {
  std::string name{};
  McpConfigScope scope{McpConfigScope::kUser};
  std::string source_path{};
  std::string override_path{};
  McpTransport transport{McpTransport::kStdio};
  bool enabled{true};
  ToolExposure exposure{ToolExposure::kCodemode};
  McpServerState state{McpServerState::kDisabled};
  std::size_t tool_count{0};
  std::vector<std::string> tool_names{};
  bool has_resources{false};
  std::string summary{};
  std::string error_message{};
  std::string authorization_url{};
  bool operator==(const McpServerSnapshot&) const = default;
};

enum class McpElicitationAction : std::uint8_t {
  kAccept = 0,
  kDecline,
  kCancel,
};

[[nodiscard]] constexpr std::string_view McpElicitationActionName(
    McpElicitationAction action) noexcept {
  switch (action) {
    case McpElicitationAction::kAccept:
      return "accept";
    case McpElicitationAction::kDecline:
      return "decline";
    case McpElicitationAction::kCancel:
      return "cancel";
  }
  return "cancel";
}

// Verbatim MCP `elicitation/create` server request forwarded to an attached
// interactive frontend or External Host (never auto-approved inside Pike).
struct McpElicitationRequest {
  std::string server_name{};
  // Associated active tool call id when the elicitation arrived during an
  // unambiguous in-flight `tools/call` on this server (empty otherwise).
  std::string tool_call_id{};
  // Parsed `params.message` from `elicitation/create`.
  std::string message{};
  // Verbatim JSON object of `params.requestedSchema` when present.
  std::string requested_schema_json{};
  // Verbatim raw JSON object of the entire `elicitation/create` `params`.
  std::string params_json{};

  bool operator==(const McpElicitationRequest&) const = default;
};

// Operator / External Host response returned to the MCP server for an
// `elicitation/create` request.
struct McpElicitationResponse {
  McpElicitationAction action{McpElicitationAction::kCancel};
  // Optional structured JSON object returned when `action == kAccept`.
  std::optional<std::string> content_json{};

  bool operator==(const McpElicitationResponse&) const = default;
};

using McpElicitationCallback =
    std::move_only_function<void(Result<McpElicitationResponse>)>;

// Async handler invoked on every incoming MCP `elicitation/create` request.
// Returns an AsyncOp whose cancel hook withdraws the pending interaction if
// the MCP call or transport stops before the operator replies.
using McpElicitationHandler =
    std::function<pike::AsyncOp(McpElicitationRequest, McpElicitationCallback)>;

using McpOAuthPromptCallback =
    std::function<void(std::string_view server_name, std::string_view url)>;

// Optional async provider that supplies a pasted OAuth callback redirect URL
// (e.g., from stdin in headless/SSH environments), racing against the local
// loopback callback listener.
using McpOAuthRedirectUrlProvider = std::function<pike::AsyncOp(
    std::string_view expected_redirect_uri,
    std::move_only_function<void(Result<std::string>)> on_url)>;

// Host-request payload issued when a non-OAuth host-injected HTTP MCP server
// returns HTTP 401 or 403.
struct McpAuthRefreshRequest {
  std::string server_name{};
  long http_status{0};
  bool operator==(const McpAuthRefreshRequest&) const = default;
};

// Host response to an `mcp_auth_refresh` request.
struct McpAuthRefreshResponse {
  // When true, replaces the server's custom HTTP headers with `headers` and
  // retries the failed HTTP request once transparently. When false (declined /
  // sign-in required), projects `auth_required` without retrying.
  bool refreshed{false};
  std::vector<std::pair<std::string, std::string>> headers{};
  std::string error_message{};
  bool operator==(const McpAuthRefreshResponse&) const = default;
};

using McpAuthRefreshCallback = std::function<pike::AsyncOp(
    const McpAuthRefreshRequest&,
    std::move_only_function<void(Result<McpAuthRefreshResponse>)>)>;

struct McpHostStartOptions {
  pike::HttpClient* shared_http{nullptr};
  McpOAuthPromptCallback on_oauth{};
  // Optional cancellable callback invoked when a non-OAuth host-injected HTTP
  // MCP server returns HTTP 401/403.
  McpAuthRefreshCallback on_auth_refresh{};
  // Invoked whenever any server's projected snapshot transitions
  // (`connecting` | `ready` | `auth_required` | `error` | `disabled`) or its
  // discovered tool set changes dynamically.
  std::function<void()> on_state_changed{};
  // Optional diagnostic callback for server log notifications
  // (`notifications/message`) and non-fatal runtime warnings.
  std::function<void(std::string)> on_diagnostic{};
  // Optional handler for incoming MCP `elicitation/create` server requests.
  // When attached, McpPeer advertises client `elicitation` capability and
  // forwards every `elicitation/create` verbatim; when empty (non-interactive
  // runs), `elicitation` capability is omitted.
  McpElicitationHandler on_elicitation{};
  // Optional config-discovery options (used by StartFromEnv).
  const LoadMcpConfigOptions* config_options{nullptr};
  // Optional workspace root advertised via MCP `capabilities.roots` and served
  // by `roots/list`. When `std::nullopt`, defaults to
  // `pipeline.WorkspaceRoot()`; when set to empty string, `capabilities.roots`
  // is omitted.
  std::optional<std::string> workspace_root{};
  // Optional directory where oversized MCP tool/resource text outputs and
  // non-image binary resource blobs are saved. When empty, falls back to
  // `<state_dir>/artifacts` and then the system temp directory.
  std::string artifacts_dir{};
  // When true (default), any server startup failure aborts Start() and rolls
  // back all started servers. When false (interactive/CLI/host runtime), failed
  // or needs-auth servers are recorded in ServerSnapshots() while healthy
  // servers remain connected.
  bool fail_fast{true};
};

// One server-keyed incremental MCP reconciliation operation.
enum class McpReconcileOpKind : std::uint8_t {
  kUpsert = 0,
  kRemove,
  kReconnect,
};

struct McpReconcileOp {
  McpReconcileOpKind kind{McpReconcileOpKind::kUpsert};
  // Target server name for kRemove and kReconnect (for kUpsert, defaults to
  // `server.Name()` when empty).
  std::string server_name{};
  // Full server definition for kUpsert (treated as memory-only kExplicit).
  McpServerDefinition server{};
};

struct McpReconcileResult {
  // True iff model-visible MCP topology changed (servers added/removed,
  // exposure/summary changed, or a server's registered tool names/schemas/
  // resources changed). False for pure bearer-token or URL rotation where the
  // reconnected server exposes the identical model-visible topology.
  bool topology_changed{false};
  std::vector<std::string> updated_servers{};
  std::vector<std::string> removed_servers{};
  std::vector<std::string> unchanged_servers{};
  // Secret-free model-readable summary when `topology_changed` is true.
  std::string topology_summary{};
};

// Owns all configured MCP server clients (stdio and Streamable-HTTP) and
// their dynamic tool + resource tool registrations on a ToolPipeline.
//
// Start() takes the target ToolPipeline by reference so lexical and member
// destruction order guarantees McpHost destroys before ToolPipeline; on
// Stop() or destruction, every registered MCP tool and resource tool is
// unregistered from the pipeline before any client stops, so dynamic tool
// handlers never outlive their backing MCP client.
class McpHost {
 public:
  using OAuthPromptCallback = McpOAuthPromptCallback;
  using StartOptions = McpHostStartOptions;

  McpHost() noexcept;
  ~McpHost();
  McpHost(McpHost&&) noexcept;
  McpHost& operator=(McpHost&&) noexcept;
  McpHost(const McpHost&) = delete;
  McpHost& operator=(const McpHost&) = delete;

  using StartCallback = std::move_only_function<void(Result<McpHost>)>;

  // Creates an attached live McpHost bound to `loop` and `pipeline` so callers
  // (such as SessionCoordinator) can observe live `connecting` snapshots
  // while StartInitialServers() runs asynchronously and later apply incremental
  // server reconciliations.
  [[nodiscard]] static McpHost Create(pike::EventLoop& loop,
                                      ToolPipeline& pipeline,
                                      StartOptions options = {});

  // Starts all configured servers concurrently (each bounded by its own
  // `initialize_timeout`), projecting `connecting` immediately and firing
  // `on_state_changed` as individual servers settle.
  [[nodiscard]] pike::AsyncOp StartInitialServers(
      const McpConfig& config,
      std::move_only_function<void(Status)> on_complete);

  [[nodiscard]] static pike::AsyncOp Start(pike::EventLoop& loop,
                                           ToolPipeline& pipeline,
                                           const McpConfig& config,
                                           StartCallback on_complete,
                                           StartOptions options = {});

  [[nodiscard]] static pike::AsyncOp StartFromEnv(pike::EventLoop& loop,
                                                  ToolPipeline& pipeline,
                                                  StartCallback on_complete,
                                                  StartOptions options = {});

  // Runs a one-shot Streamable-HTTP MCP OAuth login handshake for `config`,
  // stops the temporary client once authenticated, and delivers Status.
  [[nodiscard]] static pike::AsyncOp StartAuthenticateHttpServer(
      pike::EventLoop& loop, pike::HttpClient& transport,
      McpHttpServerConfig config,
      std::move_only_function<void(Status)> on_complete,
      std::function<void(std::string_view)> authorization_presenter = {},
      McpOAuthRedirectUrlProvider redirect_url_provider = {});

  // Removes any stored OAuth credential for `server_url` from the credential
  // store. Returns true if removed, false if none was stored.
  [[nodiscard]] static Result<bool> RemoveOAuthCredential(
      std::string_view server_url, std::string credential_store_path = {});

  // Unregisters every MCP tool from the attached ToolPipeline and stops all
  // running MCP clients. Safe to call repeatedly.
  void Stop() noexcept;

  [[nodiscard]] bool HasPendingDeclarations() const;
  [[nodiscard]] std::size_t ServerCount() const noexcept;
  [[nodiscard]] std::size_t ToolCount() const noexcept;
  [[nodiscard]] bool HasTools() const noexcept { return ToolCount() > 0; }

  // Per-server status snapshots (connected, disabled, failed, needs-auth).
  [[nodiscard]] std::vector<McpServerSnapshot> ServerSnapshots() const;

  // Renders the system-prompt MCP Servers section for connected non-hidden
  // servers (empty when none are visible).
  [[nodiscard]] std::string RenderMcpServersSection() const;

  // Returns the configured HTTP URL for a named HTTP server, if any.
  [[nodiscard]] std::optional<std::string> ServerHttpUrl(
      std::string_view server_name) const;

  // Updates exposure mode live for one server's already-registered tools and
  // re-evaluates MCP auto-activation on the pipeline.
  [[nodiscard]] Status SetServerExposure(std::string_view server_name,
                                         ToolExposure exposure);

  // Disables and disconnects a single server live, unregistering its tools.
  [[nodiscard]] Status DisableServer(std::string_view server_name);

  // Reconnects one named server (or all enabled servers when `server_name` is
  // empty) using the stored config (updating `enabled = true` if enabling a
  // single server).
  [[nodiscard]] pike::AsyncOp StartReconnect(
      pike::EventLoop& loop, std::string_view server_name,
      std::move_only_function<void(Status)> on_complete,
      bool enable_if_disabled = false);

  // Applies server-keyed incremental reconciliation (`Upsert` / `Remove` /
  // `Reconnect`), touching only changed servers and computing whether the
  // model-visible topology changed.
  [[nodiscard]] pike::AsyncOp StartReconcile(
      std::vector<McpReconcileOp> operations,
      std::move_only_function<void(Result<McpReconcileResult>)> on_complete);

  // Incrementally reconciles the live server set against a complete desired
  // `McpConfig` (removing servers absent from `config`, upserting changed or
  // disconnected servers while preserving scope/source metadata, and leaving
  // unchanged connected servers untouched).
  [[nodiscard]] pike::AsyncOp StartReconcileConfig(
      const McpConfig& config,
      std::move_only_function<void(Result<McpReconcileResult>)> on_complete);

 private:
  struct Impl;
  explicit McpHost(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
