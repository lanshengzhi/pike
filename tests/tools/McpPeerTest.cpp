// Targeted tests for the shared MCP peer core: the conversation drivers
// are exercised with lambda exchanges (no process, no socket), pinning the
// transport-independent behavior both real transports inherit -- request
// numbering, handshake bytes, pagination, violation policy, and response
// matching.

#include <doctest/doctest.h>

#include "McpPeer.hpp"
#include "McpProtocol.hpp"
#include "pike/support/Version.hpp"

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

using pike::tools::McpErrorKind;
using pike::tools::McpExchange;
using pike::tools::McpIdKind;
using pike::tools::McpIncoming;
using pike::tools::McpNotify;
using pike::tools::McpPeer;
using pike::tools::McpProtocolError;
using pike::tools::McpRequestKind;
using pike::tools::McpResult;
using pike::tools::McpToolDescriptor;
using pike::tools::McpViolationPolicy;

// One recorded exchange: what the peer sent, and the reply it was handed.
struct Sent {
  std::int64_t id{0};
  McpRequestKind kind{McpRequestKind::kNormal};
  std::string method{};
  std::string frame{};
};

// A scripted transport: replies are produced in order; the script can also
// reject an exchange outright.
class ScriptedExchange {
 public:
  // The script maps the Nth request (0-based) to its reply.
  using Responder = std::function<McpResult<McpIncoming>(const Sent& sent)>;

  explicit ScriptedExchange(Responder responder)
      : responder_(std::move(responder)) {}

  [[nodiscard]] McpExchange Bind() {
    return
        [this](std::int64_t id, McpRequestKind kind, std::string_view method,
               std::string_view frame, std::chrono::milliseconds,
               pike::tools::McpExchangeCallback on_complete) -> pike::AsyncOp {
          sent_.push_back(Sent{.id = id,
                               .kind = kind,
                               .method = std::string{method},
                               .frame = std::string{frame}});
          if (on_complete) {
            on_complete(responder_(sent_.back()));
          }
          return {};
        };
  }

  [[nodiscard]] const std::vector<Sent>& sent() const { return sent_; }

 private:
  Responder responder_{};
  std::vector<Sent> sent_{};
};

McpIncoming Response(std::int64_t id, std::string result_json) {
  McpIncoming frame;
  frame.kind = McpIncoming::Kind::kResponse;
  frame.id_kind = McpIdKind::kNumber;
  frame.id = std::to_string(id);
  frame.result_json = std::move(result_json);
  return frame;
}

constexpr std::string_view kInitializeResult =
    R"({"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"fake","version":"1.0"}})";
constexpr std::string_view kToolsPageOne =
    R"({"tools":[{"name":"echo","description":"Echo."},{"name":"echo","description":"Duplicate dropped."}],"nextCursor":"page-2"})";
constexpr std::string_view kToolsPageTwo =
    R"({"tools":[{"name":"add"}],"nextCursor":""})";

// The no-op notification transport: notifications need no reply.
McpNotify OkNotify() {
  return [](std::string_view,
            pike::tools::McpNotifyCallback on_complete) -> pike::AsyncOp {
    if (on_complete) {
      on_complete({});
    }
    return {};
  };
}

McpResult<void> RunHandshake(McpPeer& peer, McpExchange exchange,
                             McpNotify notify,
                             std::chrono::milliseconds timeout) {
  pike::EventLoop loop;
  McpResult<void> result;
  const pike::AsyncOp op = peer.StartInitializeHandshake(
      loop, std::move(exchange), std::move(notify), timeout,
      [&result](McpResult<void> res) { result = std::move(res); });
  CHECK(op.op != 0);
  CHECK(loop.IsComplete(op.op));
  return result;
}

McpResult<void> RunDiscover(McpPeer& peer, McpExchange exchange,
                            std::chrono::milliseconds timeout) {
  pike::EventLoop loop;
  McpResult<void> result;
  const pike::AsyncOp op = peer.StartDiscoverTools(
      loop, std::move(exchange), timeout,
      [&result](McpResult<void> res) { result = std::move(res); });
  CHECK(op.op != 0);
  CHECK(loop.IsComplete(op.op));
  return result;
}

McpResult<pike::tools::McpCallResult> RunCall(McpPeer& peer,
                                              std::string_view tool,
                                              std::string_view args,
                                              std::chrono::milliseconds timeout,
                                              McpExchange exchange) {
  McpResult<pike::tools::McpCallResult> result;
  (void)peer.StartCallTool(
      tool, args, timeout, std::move(exchange),
      [&result](McpResult<pike::tools::McpCallResult> res) {
        result = std::move(res);
      });
  return result;
}

std::vector<std::string> FramesOf(const ScriptedExchange& exchange) {
  std::vector<std::string> frames;
  for (const Sent& sent : exchange.sent()) {
    frames.push_back(sent.frame);
  }
  return frames;
}

}  // namespace

TEST_CASE(
    "McpPeer drives initialize -> notifications/initialized -> tools/list over "
    "the seam") {
  ScriptedExchange exchange([](const Sent& sent) -> McpResult<McpIncoming> {
    if (sent.method == "initialize") {
      return Response(sent.id, std::string{kInitializeResult});
    }
    if (sent.method == "tools/list") {
      if (sent.frame.find(R"("cursor":"page-2")") != std::string::npos) {
        return Response(sent.id, std::string{kToolsPageTwo});
      }
      return Response(sent.id, std::string{kToolsPageOne});
    }
    return std::unexpected(
        McpProtocolError{.kind = McpErrorKind::kProtocolError,
                         .message = "unexpected method '" + sent.method + "'"});
  });

  McpPeer peer{"scripted", McpViolationPolicy::kTolerate};

  // The handshake needs no running conversation yet (the initialize
  // admission exemption both transports rely on during Start).
  CHECK(!peer.Running());
  REQUIRE(RunHandshake(peer, exchange.Bind(), OkNotify(), 5000ms).has_value());
  CHECK(peer.Info().name == "fake");
  CHECK(peer.Info().protocol_version == "2025-06-18");

  peer.MarkRunning();
  REQUIRE(RunDiscover(peer, exchange.Bind(), 5000ms).has_value());
  REQUIRE(peer.Tools().size() == 2);  // The duplicated name kept its first.
  CHECK(peer.Tools()[0].name == "echo");
  CHECK(peer.Tools()[0].description == "Echo.");
  CHECK(peer.Tools()[1].name == "add");

  // The peer numbered every request and put the shared bytes on the seam:
  // initialize carries the pinned params, the first tools/list carries no
  // params member, and the cursor page escapes its cursor.
  const std::vector<std::string> frames = FramesOf(exchange);
  REQUIRE(frames.size() == 3);
  CHECK(
      frames[0] ==
      std::string{
          R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{"roots":{"listChanged":true}},"clientInfo":{"name":"pike","version":")"} +
          std::string{pike::kVersion} + R"("}}})");
  CHECK(frames[1] == R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
  CHECK(
      frames[2] ==
      R"({"jsonrpc":"2.0","id":3,"method":"tools/list","params":{"cursor":"page-2"}})");
  CHECK(exchange.sent()[0].kind == McpRequestKind::kInitialize);
  CHECK(exchange.sent()[1].kind == McpRequestKind::kNormal);

  // A tool call reuses the seam with validated params and a parsed result.
  ScriptedExchange call([](const Sent& sent) -> McpResult<McpIncoming> {
    return Response(
        sent.id,
        R"({"content":[{"type":"text","text":"ok"}],"isError":false})");
  });
  const auto called =
      RunCall(peer, "echo", R"({"text":"hi"})", 5000ms, call.Bind());
  REQUIRE(called.has_value());
  CHECK(!called->is_error);
  CHECK(called->content_text == "ok");
  REQUIRE(call.sent().size() == 1);
  CHECK(call.sent()[0].id == 4);
  CHECK(
      call.sent()[0].frame ==
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"echo","arguments":{"text":"hi"}}})");
}

TEST_CASE("McpPeer bounds tools/list pagination at 64 pages") {
  ScriptedExchange exchange([](const Sent& sent) -> McpResult<McpIncoming> {
    return Response(sent.id, R"({"tools":[],"nextCursor":"more"})");
  });
  McpPeer peer{"paged", McpViolationPolicy::kTolerate};
  peer.MarkRunning();

  const auto discovered = RunDiscover(peer, exchange.Bind(), 5000ms);
  REQUIRE(!discovered.has_value());
  CHECK(discovered.error().kind == McpErrorKind::kProtocolError);
  CHECK(discovered.error().message ==
        "tools/list pagination exceeded 64 pages");
  CHECK(discovered.error().server == "paged");
  CHECK(exchange.sent().size() == 64);
}

TEST_CASE(
    "McpPeer CallTool admits only a running conversation with valid "
    "arguments") {
  McpPeer stopped{"stopped", McpViolationPolicy::kTolerate};
  const auto before =
      RunCall(stopped, "echo", "{}", 5000ms, ScriptedExchange(nullptr).Bind());
  REQUIRE(!before.has_value());
  CHECK(before.error().kind == McpErrorKind::kTransportClosed);
  CHECK(before.error().message == "server is not running");

  McpPeer peer{"live", McpViolationPolicy::kTolerate};
  peer.MarkRunning();

  const auto no_name =
      RunCall(peer, "", "{}", 5000ms, ScriptedExchange(nullptr).Bind());
  REQUIRE(!no_name.has_value());
  CHECK(no_name.error().kind == McpErrorKind::kProtocolError);
  CHECK(no_name.error().message == "tool name must be non-empty");

  const auto bad_arguments =
      RunCall(peer, "echo", "[1,2]", 5000ms, ScriptedExchange(nullptr).Bind());
  REQUIRE(!bad_arguments.has_value());
  CHECK(bad_arguments.error().kind == McpErrorKind::kProtocolError);

  // Rejected calls never reach the seam.
  CHECK(peer.Running());

  // An empty arguments payload is normalized to "{}" on the wire.
  ScriptedExchange call([](const Sent& sent) -> McpResult<McpIncoming> {
    return Response(sent.id, R"({"content":[],"isError":false})");
  });
  REQUIRE(RunCall(peer, "echo", "", 5000ms, call.Bind()).has_value());
  CHECK(
      call.sent()[0].frame ==
      R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"echo","arguments":{}}})");
}

TEST_CASE(
    "McpPeer MatchResponse rejects null ids, mismatches, and extracts remote "
    "errors") {
  McpPeer peer{"matched", McpViolationPolicy::kTolerate};
  peer.MarkRunning();

  // A null id names no request, even when the frame carries an error:
  // JSON-RPC 2.0 response matching rejects it, so it must never resolve a
  // request.
  McpIncoming null_id_error;
  null_id_error.kind = McpIncoming::Kind::kResponse;
  null_id_error.id_is_null = true;
  null_id_error.has_error = true;
  null_id_error.error_code = -32700;
  null_id_error.error_message = "could not read the request";
  const auto rejected = peer.MatchResponse(5, std::move(null_id_error));
  REQUIRE(!rejected.has_value());
  CHECK(rejected.error().kind == McpErrorKind::kProtocolError);
  CHECK(rejected.error().server == "matched");
  CHECK(!peer.Ended());

  McpIncoming mismatch = Response(6, "{}");
  const auto wrong_id = peer.MatchResponse(5, std::move(mismatch));
  REQUIRE(!wrong_id.has_value());
  CHECK(wrong_id.error().kind == McpErrorKind::kProtocolError);
  CHECK(wrong_id.error().message ==
        "response id '6' does not match the pending request id '5'");
  CHECK(!peer.Ended());  // kTolerate: the conversation continues.

  McpIncoming remote = Response(5, "{}");
  remote.has_error = true;
  remote.error_code = -32602;
  remote.error_message = "Invalid params";
  remote.error_data_json = R"({"detail":"missing text"})";
  const auto failed = peer.MatchResponse(5, std::move(remote));
  REQUIRE(!failed.has_value());
  CHECK(failed.error().kind == McpErrorKind::kRemoteError);
  CHECK(failed.error().message == "Invalid params");
  CHECK(failed.error().json_rpc_code == -32602);
  CHECK(failed.error().json_rpc_data == R"({"detail":"missing text"})");
  CHECK(!peer.Ended());  // A remote error answers one request only.

  const auto ok = peer.MatchResponse(5, Response(5, R"({"value":7})"));
  REQUIRE(ok.has_value());
  CHECK(ok->result_json == R"({"value":7})");
  CHECK(!peer.Ended());
}

TEST_CASE(
    "McpPeer violation policies: kEnd ends the conversation, kTolerate fails "
    "only the exchange") {
  // kEnd (the stdio transport's policy): a violation is recorded as the
  // terminal failure and no later call is admitted.
  McpPeer ended{"stdio-like", McpViolationPolicy::kEnd};
  ended.MarkRunning();
  const auto violation = ended.MatchResponse(1, Response(2, "{}"));
  REQUIRE(!violation.has_value());
  CHECK(ended.Ended());
  CHECK(!ended.Running());
  REQUIRE(ended.TerminalError().has_value());
  CHECK(ended.TerminalError()->kind == McpErrorKind::kProtocolError);
  CHECK(ended.TerminalError()->server == "stdio-like");

  // A later call is not admitted: CallTool answers with the running rule,
  // and a driver that reaches the seam replays the recorded terminal error.
  ScriptedExchange never(nullptr);
  const auto after = RunCall(ended, "echo", "{}", 5000ms, never.Bind());
  REQUIRE(!after.has_value());
  CHECK(after.error().kind == McpErrorKind::kTransportClosed);
  CHECK(after.error().message == "server is not running");

  const auto replay = RunDiscover(ended, never.Bind(), 5000ms);
  REQUIRE(!replay.has_value());
  CHECK(replay.error().kind == McpErrorKind::kProtocolError);
  CHECK(replay.error().message == ended.TerminalError()->message);
  CHECK(never.sent().empty());

  // kTolerate (the HTTP transport's policy): the same violation fails only
  // the exchange it belonged to; the next exchange is served.
  McpPeer tolerated{"http-like", McpViolationPolicy::kTolerate};
  tolerated.MarkRunning();
  const auto tolerated_reply = tolerated.MatchResponse(1, Response(2, "{}"));
  REQUIRE(!tolerated_reply.has_value());
  CHECK(!tolerated.Ended());
  CHECK(!tolerated.TerminalError().has_value());
  CHECK(tolerated.Running());

  // The first terminal failure wins once the conversation does end.
  tolerated.Fail(McpProtocolError{.kind = McpErrorKind::kTransportClosed,
                                  .message = "first"});
  tolerated.Fail(McpProtocolError{.kind = McpErrorKind::kTransportClosed,
                                  .message = "second"});
  CHECK(tolerated.TerminalError()->message == "first");
  CHECK(!tolerated.Running());
  CHECK(tolerated.Ended());
}

TEST_CASE(
    "McpPeer validates server names and deadlines both transports share") {
  CHECK(pike::tools::IsPortableMcpServerName("demo_server-1"));
  CHECK(pike::tools::IsPortableMcpServerName("A"));
  CHECK(!pike::tools::IsPortableMcpServerName(""));
  CHECK(!pike::tools::IsPortableMcpServerName("bad name"));
  CHECK(!pike::tools::IsPortableMcpServerName(std::string(65, 'a')));

  const auto bad = pike::tools::ValidateMcpTimeouts(0ms, 5000ms);
  REQUIRE(!bad.has_value());
  CHECK(bad.error().kind == McpErrorKind::kProtocolError);
  CHECK(bad.error().message == "MCP server timeouts must be positive");
  CHECK(!pike::tools::ValidateMcpTimeouts(5000ms, 0ms).has_value());
  CHECK(pike::tools::ValidateMcpTimeouts(5000ms, 30000ms).has_value());
}

TEST_CASE(
    "McpPeer outer OpId completes only after multi-step handshake and final "
    "pagination page") {
  pike::EventLoop loop;
  McpPeer peer{"async-ops", McpViolationPolicy::kTolerate};

  pike::tools::McpExchangeCallback pending_init{};
  pike::tools::McpNotifyCallback pending_notify{};
  bool handshake_done = false;

  const pike::AsyncOp hs_op = peer.StartInitializeHandshake(
      loop,
      [&](std::int64_t id, McpRequestKind, std::string_view, std::string_view,
          std::chrono::milliseconds,
          pike::tools::McpExchangeCallback cb) -> pike::AsyncOp {
        const pike::OpId inner = loop.CreateOp();
        pending_init = [&, id, inner,
                        cb = std::move(cb)](McpResult<McpIncoming> r) mutable {
          cb(std::move(r));
          loop.Complete(inner);
        };
        (void)id;
        return pike::AsyncOp{.op = inner};
      },
      [&](std::string_view,
          pike::tools::McpNotifyCallback cb) -> pike::AsyncOp {
        const pike::OpId inner = loop.CreateOp();
        pending_notify = [&, inner,
                          cb = std::move(cb)](McpResult<void> r) mutable {
          cb(std::move(r));
          loop.Complete(inner);
        };
        return pike::AsyncOp{.op = inner};
      },
      5000ms,
      [&](McpResult<void> res) {
        REQUIRE(res.has_value());
        handshake_done = true;
      });

  REQUIRE(hs_op.op != 0);
  CHECK_FALSE(loop.IsComplete(hs_op.op));
  REQUIRE(static_cast<bool>(pending_init));

  // Completing step 1 (`initialize` RPC) must NOT prematurely complete hs_op!
  pending_init(Response(1, std::string{kInitializeResult}));
  CHECK_FALSE(handshake_done);
  CHECK_FALSE(loop.IsComplete(hs_op.op));
  REQUIRE(static_cast<bool>(pending_notify));

  // Completing step 2 (`notifications/initialized`) completes hs_op.
  pending_notify({});
  CHECK(handshake_done);
  CHECK(loop.IsComplete(hs_op.op));

  peer.MarkRunning();

  pike::tools::McpExchangeCallback pending_page{};
  std::int64_t last_page_id = 0;
  bool discover_done = false;
  const pike::AsyncOp disc_op = peer.StartDiscoverTools(
      loop,
      [&](std::int64_t id, McpRequestKind, std::string_view, std::string_view,
          std::chrono::milliseconds,
          pike::tools::McpExchangeCallback cb) -> pike::AsyncOp {
        const pike::OpId inner = loop.CreateOp();
        last_page_id = id;
        pending_page = [&, inner,
                        cb = std::move(cb)](McpResult<McpIncoming> r) mutable {
          cb(std::move(r));
          loop.Complete(inner);
        };
        return pike::AsyncOp{.op = inner};
      },
      5000ms,
      [&](McpResult<void> res) {
        REQUIRE(res.has_value());
        discover_done = true;
      });

  REQUIRE(disc_op.op != 0);
  CHECK_FALSE(loop.IsComplete(disc_op.op));

  // Completing page 1 (`nextCursor: "page-2"`) must NOT complete disc_op!
  auto page1_cb = std::move(pending_page);
  page1_cb(Response(last_page_id, std::string{kToolsPageOne}));
  CHECK_FALSE(discover_done);
  CHECK_FALSE(loop.IsComplete(disc_op.op));
  REQUIRE(static_cast<bool>(pending_page));

  // Completing final page 2 (`nextCursor: ""`) completes disc_op.
  auto page2_cb = std::move(pending_page);
  page2_cb(Response(last_page_id, std::string{kToolsPageTwo}));
  CHECK(discover_done);
  CHECK(loop.IsComplete(disc_op.op));
  CHECK(peer.Tools().size() == 2);
}
