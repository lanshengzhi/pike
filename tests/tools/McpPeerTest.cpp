#include <doctest/doctest.h>

#include "McpPeer.hpp"
#include "McpProtocol.hpp"
#include "pike/support/Version.hpp"

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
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
using pike::tools::McpViolationPolicy;

struct Sent {
  std::int64_t id{0};
  McpRequestKind kind{McpRequestKind::kNormal};
  std::string method{};
  std::string frame{};
};

class ScriptedExchange {
 public:
  using Responder = std::function<McpResult<McpIncoming>(const Sent&)>;
  explicit ScriptedExchange(Responder r) : responder_(std::move(r)) {}
  McpExchange Bind() {
    return [this](std::int64_t id, McpRequestKind kind, std::string_view method,
                  std::string_view frame, std::chrono::milliseconds,
                  pike::tools::McpExchangeCallback cb) -> pike::AsyncOp {
      sent_.push_back({id, kind, std::string{method}, std::string{frame}});
      if (cb) cb(responder_(sent_.back()));
      return {};
    };
  }
  const std::vector<Sent>& sent() const { return sent_; }

 private:
  Responder responder_{};
  std::vector<Sent> sent_{};
};

McpIncoming Response(std::int64_t id, std::string json) {
  McpIncoming f;
  f.kind = McpIncoming::Kind::kResponse;
  f.id_kind = McpIdKind::kNumber;
  f.id = std::to_string(id);
  f.result_json = std::move(json);
  return f;
}

constexpr std::string_view kInitRes =
    R"({"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"fake","version":"1.0"}})";
constexpr std::string_view kPage1 =
    R"({"tools":[{"name":"echo","description":"Echo."},{"name":"echo","description":"Dup"}],"nextCursor":"page-2"})";
constexpr std::string_view kPage2 =
    R"({"tools":[{"name":"add"}],"nextCursor":""})";

McpNotify OkNotify() {
  return
      [](std::string_view, pike::tools::McpNotifyCallback cb) -> pike::AsyncOp {
        if (cb) cb({});
        return {};
      };
}

}  // namespace

TEST_CASE(
    "McpPeer: handshake, pagination, 64-page cap, CallTool admission, and "
    "validation") {
  pike::EventLoop loop;

  // Handshake + paginated discovery + deduplication + CallTool wire bytes.
  ScriptedExchange ex([](const Sent& s) -> McpResult<McpIncoming> {
    if (s.method == "initialize") return Response(s.id, std::string{kInitRes});
    if (s.method == "tools/list") {
      return Response(s.id, s.frame.find("page-2") != std::string::npos
                                ? std::string{kPage2}
                                : std::string{kPage1});
    }
    return Response(
        s.id, R"({"content":[{"type":"text","text":"ok"}],"isError":false})");
  });

  McpPeer peer{"scripted", McpViolationPolicy::kTolerate};
  McpResult<void> hs_res, disc_res;
  (void)peer.StartInitializeHandshake(loop, ex.Bind(), OkNotify(), 5000ms,
                                      [&](auto r) { hs_res = std::move(r); });
  REQUIRE(hs_res.has_value());
  CHECK(peer.Info().protocol_version == "2025-06-18");

  peer.MarkRunning();
  (void)peer.StartDiscoverTools(loop, ex.Bind(), 5000ms,
                                [&](auto r) { disc_res = std::move(r); });
  REQUIRE(disc_res.has_value());
  REQUIRE(peer.Tools().size() == 2);
  CHECK(peer.Tools()[0].description == "Echo.");
  CHECK(ex.sent()[0].frame.find(std::string{pike::kVersion}) !=
        std::string::npos);
  CHECK(
      ex.sent()[2].frame ==
      R"({"jsonrpc":"2.0","id":3,"method":"tools/list","params":{"cursor":"page-2"}})");

  McpResult<pike::tools::McpCallResult> call_res;
  (void)peer.StartCallTool("echo", "", 5000ms, ex.Bind(),
                           [&](auto r) { call_res = std::move(r); });
  REQUIRE(call_res.has_value());
  CHECK(
      ex.sent().back().frame ==
      R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"echo","arguments":{}}})");

  // Invalid CallTool arguments rejected before reaching seam.
  McpResult<pike::tools::McpCallResult> bad;
  (void)peer.StartCallTool("", "{}", 5000ms, ScriptedExchange(nullptr).Bind(),
                           [&](auto r) { bad = std::move(r); });
  CHECK(bad.error().kind == McpErrorKind::kProtocolError);
  (void)peer.StartCallTool("echo", "[1]", 5000ms,
                           ScriptedExchange(nullptr).Bind(),
                           [&](auto r) { bad = std::move(r); });
  CHECK(bad.error().kind == McpErrorKind::kProtocolError);

  // 64-page pagination cap.
  ScriptedExchange inf([](const Sent& s) {
    return Response(s.id, R"({"tools":[],"nextCursor":"more"})");
  });
  McpPeer paged{"paged", McpViolationPolicy::kTolerate};
  paged.MarkRunning();
  McpResult<void> cap_res;
  (void)paged.StartDiscoverTools(loop, inf.Bind(), 5000ms,
                                 [&](auto r) { cap_res = std::move(r); });
  CHECK(cap_res.error().kind == McpErrorKind::kProtocolError);
  CHECK(inf.sent().size() == 64);

  // Server name & timeout validators.
  CHECK(pike::tools::IsPortableMcpServerName("demo_server-1"));
  CHECK_FALSE(pike::tools::IsPortableMcpServerName(""));
  CHECK_FALSE(pike::tools::IsPortableMcpServerName("bad name"));
  CHECK_FALSE(pike::tools::IsPortableMcpServerName(std::string(65, 'a')));
  CHECK_FALSE(pike::tools::ValidateMcpTimeouts(0ms, 5000ms).has_value());
  CHECK_FALSE(pike::tools::ValidateMcpTimeouts(5000ms, 0ms).has_value());
  CHECK(pike::tools::ValidateMcpTimeouts(5000ms, 30000ms).has_value());
}

TEST_CASE(
    "McpPeer: MatchResponse, violation policies, and multi-step AsyncOp "
    "completion") {
  // MatchResponse: null id, mismatched id, remote error, ok.
  McpPeer tol{"tol", McpViolationPolicy::kTolerate};
  tol.MarkRunning();
  McpIncoming null_err;
  null_err.kind = McpIncoming::Kind::kResponse;
  null_err.id_is_null = true;
  null_err.has_error = true;
  CHECK(tol.MatchResponse(5, std::move(null_err)).error().kind ==
        McpErrorKind::kProtocolError);
  CHECK(tol.MatchResponse(5, Response(6, "{}")).error().kind ==
        McpErrorKind::kProtocolError);
  CHECK_FALSE(tol.Ended());
  McpIncoming rem = Response(5, "{}");
  rem.has_error = true;
  rem.error_code = -32602;
  rem.error_message = "Invalid params";
  const auto rem_res = tol.MatchResponse(5, std::move(rem));
  CHECK(rem_res.error().kind == McpErrorKind::kRemoteError);
  CHECK(rem_res.error().json_rpc_code == -32602);
  CHECK(tol.MatchResponse(5, Response(5, R"({"v":7})"))->result_json ==
        R"({"v":7})");

  // kEnd poisons conversation and first Fail() wins.
  McpPeer ended{"end", McpViolationPolicy::kEnd};
  ended.MarkRunning();
  CHECK_FALSE(ended.MatchResponse(1, Response(2, "{}")).has_value());
  CHECK(ended.Ended());
  CHECK_FALSE(ended.Running());
  tol.Fail({.kind = McpErrorKind::kTransportClosed, .message = "first"});
  tol.Fail({.kind = McpErrorKind::kTransportClosed, .message = "second"});
  CHECK(tol.TerminalError()->message == "first");

  // Multi-step AsyncOp completes only after final step (initialize + notify,
  // page1 + page2).
  pike::EventLoop loop;
  McpPeer async_peer{"async", McpViolationPolicy::kTolerate};
  pike::tools::McpExchangeCallback pending_ex;
  pike::tools::McpNotifyCallback pending_nt;
  std::int64_t last_id = 0;
  bool hs_done = false, disc_done = false;
  auto ex_fn = [&](std::int64_t id, McpRequestKind, std::string_view,
                   std::string_view, std::chrono::milliseconds,
                   pike::tools::McpExchangeCallback cb) -> pike::AsyncOp {
    const pike::OpId inner = loop.CreateOp();
    last_id = id;
    pending_ex = [&, inner,
                  cb = std::move(cb)](McpResult<McpIncoming> r) mutable {
      cb(std::move(r));
      loop.Complete(inner);
    };
    return {.op = inner};
  };
  const auto hs_op = async_peer.StartInitializeHandshake(
      loop, ex_fn,
      [&](std::string_view,
          pike::tools::McpNotifyCallback cb) -> pike::AsyncOp {
        const pike::OpId inner = loop.CreateOp();
        pending_nt = [&, inner, cb = std::move(cb)](McpResult<void> r) mutable {
          cb(std::move(r));
          loop.Complete(inner);
        };
        return {.op = inner};
      },
      5000ms,
      [&](McpResult<void> r) {
        REQUIRE(r.has_value());
        hs_done = true;
      });
  auto step1 = std::move(pending_ex);
  step1(Response(last_id, std::string{kInitRes}));
  CHECK_FALSE(hs_done);
  CHECK_FALSE(loop.IsComplete(hs_op.op));
  pending_nt({});
  CHECK(hs_done);
  CHECK(loop.IsComplete(hs_op.op));

  async_peer.MarkRunning();
  const auto d_op = async_peer.StartDiscoverTools(loop, ex_fn, 5000ms,
                                                  [&](McpResult<void> r) {
                                                    REQUIRE(r.has_value());
                                                    disc_done = true;
                                                  });
  auto p1 = std::move(pending_ex);
  p1(Response(last_id, std::string{kPage1}));
  CHECK_FALSE(disc_done);
  CHECK_FALSE(loop.IsComplete(d_op.op));
  auto p2 = std::move(pending_ex);
  p2(Response(last_id, std::string{kPage2}));
  CHECK(disc_done);
  CHECK(loop.IsComplete(d_op.op));
}
