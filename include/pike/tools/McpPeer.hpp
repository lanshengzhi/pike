#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpProtocol.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tools {

// Cancellable handle for one non-blocking MCP operation on the reactor
// (ADR-0012). Calling `cancel` (when set) aborts the in-flight operation on
// the current reactor tick and resolves its completion callback with
// McpErrorKind::kCancelled.
struct McpOperation {
  pike::OpId op{0};
  std::move_only_function<void()> cancel{};
};

// What an MCP peer does at a message from its server that the JSON-RPC
// conversation cannot take as an answer, a request, or a notification: a
// frame that cannot be decoded, or a response that names no pending
// request. pi's client reports such messages and reads on -- only the
// transport ending the connection ends the conversation -- so a peer's
// policy is a statement about how far one broken message is allowed to
// reach, and both pike policies stay within pi's observable behavior:
// kTolerate is pi's own client behavior, and kEnd is pi's
// transport-closed transition, taken early.
enum class McpViolationPolicy : std::uint8_t {
  // The message concerns one exchange: that exchange fails with the
  // violation and the conversation continues. The Streamable-HTTP
  // transport takes this policy -- every exchange is its own POST, so a
  // broken reply says nothing about the next one.
  kTolerate = 0,
  // The message ends the conversation: it is recorded as the terminal
  // failure, no later call is admitted, and the transport tears the
  // connection down. The stdio transport takes this policy -- one pipe
  // carries every frame, so a frame that breaks the protocol leaves no
  // reason to trust any byte after it, and the server process is torn
  // down with the conversation.
  kEnd,
};

// Which conversation step one peer-issued request belongs to. The
// handshake request carries no session binding yet, so the transport
// decides binding details from it (stdio ignores it; HTTP omits the
// session header and captures the session the reply establishes).
enum class McpRequestKind : std::uint8_t {
  kInitialize = 0,
  kNormal,
};

// The non-blocking transport half of one MCP conversation, everything the peer
// cannot know. Starts one request/response exchange -- sends `frame`, the
// peer-encoded JSON-RPC request line carrying `id`, and invokes `on_complete`
// exactly once with the server's matching response (already validated through
// McpPeer::MatchResponse) or a structured error. `timeout` bounds the whole
// wait; `method` is for transport diagnostics.
using McpExchangeCallback =
    std::move_only_function<void(McpResult<McpIncoming>)>;
using McpExchange = std::function<McpOperation(
    std::int64_t id, McpRequestKind kind, std::string_view method,
    std::string_view frame, std::chrono::milliseconds timeout,
    McpExchangeCallback on_complete)>;

// One non-blocking notification delivery, as the transport performs it.
using McpNotifyCallback = std::move_only_function<void(McpResult<void>)>;
using McpNotify =
    std::function<McpOperation(std::string_view frame, McpNotifyCallback)>;

// [A-Za-z0-9_-]{1,64}: a server name scopes its discovered tools as
// mcp__<name>__<tool>, whose alphabet must stay portable.
[[nodiscard]] bool IsPortableMcpServerName(std::string_view name) noexcept;

// Both transports share the request deadlines; neither admits a
// non-positive one.
[[nodiscard]] McpResult<void> ValidateMcpTimeouts(
    std::chrono::milliseconds initialize_timeout,
    std::chrono::milliseconds request_timeout);

// The client half of one MCP server JSON-RPC conversation, written once
// for every transport. The peer owns the request-id space, matches
// responses to the request that awaits them, applies the violation policy,
// and drives the initialize -> notifications/initialized -> tools/list
// handshake and discovery pagination that every transport performs
// identically. A transport provides the exchange seam per driver call and
// keeps only its genuine differences: process spawn/stderr/lifecycle for
// stdio, HTTP posting and OAuth for Streamable-HTTP.
//
// Reactor-native non-blocking design (ADR-0012): every conversation driver
// returns an McpOperation handle immediately and delivers its result through
// a completion callback without pumping RunUntil. The peer knows nothing about
// processes, sockets, or sessions, and nothing about pike_session or the
// frontends.
class McpPeer {
 public:
  using VoidCallback = std::move_only_function<void(McpResult<void>)>;
  using CallToolCallback =
      std::move_only_function<void(McpResult<McpCallResult>)>;
  using ListResourcesCallback =
      std::move_only_function<void(McpResult<McpResourcesPage>)>;
  using ListResourceTemplatesCallback =
      std::move_only_function<void(McpResult<McpResourceTemplatesPage>)>;
  using ReadResourceCallback =
      std::move_only_function<void(McpResult<McpReadResourceResult>)>;

  // `server_name` scopes every error the conversation raises;
  // `policy` decides how far a protocol violation reaches (see the enum).
  McpPeer(std::string server_name, McpViolationPolicy policy);

  McpPeer(const McpPeer&) = delete;
  McpPeer& operator=(const McpPeer&) = delete;
  McpPeer(McpPeer&&) = default;
  McpPeer& operator=(McpPeer&&) = default;
  ~McpPeer() = default;

  // ---- conversation state ----

  [[nodiscard]] const std::string& ServerName() const noexcept;
  [[nodiscard]] bool Running() const noexcept;
  // True once the conversation has ended, by failure or by choice: no
  // message from the server is taken anymore.
  [[nodiscard]] bool Ended() const noexcept;
  [[nodiscard]] const McpServerInfo& Info() const noexcept;
  [[nodiscard]] bool HasResources() const noexcept {
    return info_.has_resources;
  }
  [[nodiscard]] const std::string& Instructions() const noexcept {
    return info_.instructions;
  }
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools() const noexcept;
  // The first terminal failure, once one ended the conversation.
  [[nodiscard]] const std::optional<McpProtocolError>& TerminalError()
      const noexcept;

  // ---- lifecycle (transport-driven) ----

  // The conversation may serve requests from here until it ends.
  void MarkRunning();
  // Ends the conversation by choice: no failure is recorded and no later
  // call is admitted.
  void MarkEnded();
  // Ends the conversation with `error` as its first terminal failure; a
  // later request fails with that same error.
  void Fail(McpProtocolError error);

  // ---- non-blocking conversation drivers (the transport provides the seam) --

  // initialize -> parse and validate the negotiated version ->
  // notifications/initialized. Satisfying the initialize admission rule
  // needs no running conversation yet.
  [[nodiscard]] McpOperation StartInitializeHandshake(
      McpExchange exchange, McpNotify notify,
      std::chrono::milliseconds initialize_timeout, VoidCallback on_complete);

  // Every tools/list page: cursor pagination bounded at 64 pages, a
  // duplicated name keeping its first occurrence.
  [[nodiscard]] McpOperation StartDiscoverTools(
      McpExchange exchange, std::chrono::milliseconds timeout,
      VoidCallback on_complete);

  // One tools/call against a discovered tool. `arguments_json` must be a
  // JSON object (empty text means "{}").
  [[nodiscard]] McpOperation StartCallTool(std::string_view tool_name,
                                           std::string_view arguments_json,
                                           std::chrono::milliseconds timeout,
                                           McpExchange exchange,
                                           CallToolCallback on_complete);

  [[nodiscard]] McpOperation StartListResources(
      std::string_view cursor, std::chrono::milliseconds timeout,
      McpExchange exchange, ListResourcesCallback on_complete);

  [[nodiscard]] McpOperation StartListResourceTemplates(
      std::string_view cursor, std::chrono::milliseconds timeout,
      McpExchange exchange, ListResourceTemplatesCallback on_complete);

  [[nodiscard]] McpOperation StartReadResource(
      std::string_view uri, std::chrono::milliseconds timeout,
      McpExchange exchange, ReadResourceCallback on_complete);

  // ---- ingest (the transport feeds the conversation here) ----

  // Matches one decoded response frame against the request id that awaits
  // it. A null id names no request (pi's isJsonRpcResponse rejects it the
  // same way), a non-null id must equal the awaited one, and an error
  // object projects onto kRemoteError with its code and data intact. A
  // violation is answered per the peer's policy: under kEnd the
  // conversation ends with it, and the caller tears its transport down;
  // under kTolerate it is only the caller's exchange failure.
  [[nodiscard]] McpResult<McpIncoming> MatchResponse(std::int64_t pending_id,
                                                     McpIncoming frame);

  // Reports one protocol violation observed outside MatchResponse (a
  // frame that could not be decoded at all): attributed to the peer's
  // server and returned either way, so the caller fails the exchange the
  // message belonged to; under kEnd it is additionally recorded as the
  // conversation's terminal failure, and the caller tears its transport
  // down with it.
  [[nodiscard]] McpProtocolError RejectIncoming(McpProtocolError error);

  // A server-stamped error of `kind`: every error the conversation raises
  // names its server.
  [[nodiscard]] McpProtocolError Error(McpErrorKind kind,
                                       std::string message) const;

 private:
  // One non-blocking request on the seam: admission (a failed conversation
  // replays its terminal error; a non-handshake request needs a running one),
  // id allocation, encoding, and the exchange call.
  [[nodiscard]] McpOperation StartRequest(std::string_view method,
                                          std::string_view params,
                                          McpRequestKind kind,
                                          std::chrono::milliseconds timeout,
                                          const McpExchange& exchange,
                                          McpExchangeCallback on_complete);

  // Stamps `error` with the peer's server name when it has none.
  [[nodiscard]] McpProtocolError Attribute(McpProtocolError error) const;

  std::string server_name_{};
  McpViolationPolicy policy_{McpViolationPolicy::kTolerate};
  McpServerInfo info_{};
  std::vector<McpToolDescriptor> tools_{};
  std::int64_t next_id_{1};
  bool running_{false};
  bool ended_{false};
  std::optional<McpProtocolError> terminal_error_{};
};

}  // namespace pike::tools
