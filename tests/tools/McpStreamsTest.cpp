#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/tools/internal/McpSseParser.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

struct StreamServer {
  ToolHarness h{{.selection = {.cli_tools = std::vector<std::string>{
                                   "+codemode", "+tool_call"}}}};
  std::string get_body{};
  std::vector<std::string> get_ids{};
  std::string tail{};
  bool hold_open{false};
  std::chrono::milliseconds request_timeout{2s};
  int calls{0};
  int sessions{0};
  int listings{0};
  bool withdraw_on_reconnect{false};
  bool expire_get{false};
  bool expire_second_page{false};
  bool delay_reconnect{false};
  bool reject_reconnect{false};
  int call_status{200};
  std::string received_id{};
  std::vector<std::pair<std::string, std::string>> cancellations{};
  testing::LoopbackHttpServer server{
      h.loop, [this](std::string_view raw) {
        const auto req = testing::ParseRecordedRequest(raw);
        if (req.method == "GET") {
          get_ids.emplace_back(req.Header("last-event-id"));
          if (expire_get && get_ids.size() == 1U)
            return testing::HttpResponseScript{.status = 404};
          if (get_ids.size() == 1U && !get_body.empty())
            return sse::SseResponse({get_body});
          return testing::HttpResponseScript{
              .status = 405, .status_text = "Method Not Allowed"};
        }
        if (req.method == "DELETE") return testing::HttpResponseScript{};
        const auto rpc = ParseJson(req.body);
        const auto method = rpc.GetString("method").value_or("");
        if (method == "notifications/cancelled") {
          const auto* params = rpc.Find("params");
          cancellations.emplace_back(req.Header("mcp-session-id"),
                                     json::Write(*params->Find("requestId")));
        }
        if (method.starts_with("notifications/")) {
          return testing::HttpResponseScript{.status = 202,
                                             .status_text = "Accepted"};
        }
        const std::string id = json::Write(*rpc.Find("id"));
        const std::string prefix = R"({"jsonrpc":"2.0","id":)" + id;
        if (method == "initialize") {
          auto response = sse::JsonResponse(
              prefix +
              R"(,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"demo","version":"1"}}})");
          response.headers.emplace_back("Mcp-Session-Id",
                                        std::to_string(++sessions));
          if (sessions == 2 && delay_reconnect)
            response.chunk_delays_ms = {100};
          if (sessions == 2 && reject_reconnect)
            return sse::JsonResponse(
                prefix + R"(,"error":{"code":-32603,"message":"rejected"}})");
          return response;
        }
        if (method == "tools/list") {
          ++listings;
          if (expire_second_page && sessions == 1 && listings == 2)
            return sse::JsonResponse(
                prefix +
                R"(,"result":{"tools":[{"name":"old","inputSchema":{"type":"object"}}],"nextCursor":"old-page"}})");
          if (expire_second_page && sessions == 1 && listings == 3)
            return testing::HttpResponseScript{.status = 404};
          if (withdraw_on_reconnect && sessions > 1)
            return sse::JsonResponse(prefix + R"(,"result":{"tools":[]}})");
          return sse::JsonResponse(
              prefix +
              R"(,"result":{"tools":[{"name":"echo","inputSchema":{"type":"object"}}]}})");
        }
        ++calls;
        received_id = id;
        if (const int status = std::exchange(call_status, 200); status != 200)
          return testing::HttpResponseScript{.status = status};
        const std::string answer =
            "data: " + prefix +
            R"(,"result":{"content":[{"type":"text","text":"answer"}]}})" +
            "\n\n";
        std::string body = answer + tail;
        if (tail == "pending") body = ": waiting\n\n";
        if (tail == "duplicate") body = answer + answer;
        if (tail == "conflict")
          body = answer + "data: " + prefix +
                 R"(,"error":{"code":-32603,"message":"failed"}})" + "\n\n";
        auto response = sse::SseResponse({std::move(body)});
        response.keep_open_after_chunks = hold_open;
        return response;
      }};
  Result<McpHost> Start(McpAuthRefreshCallback refresh = {}) {
    auto def = MakeHttpMcpServer("demo", server.BaseUrl() + "/mcp");
    def.http.request_timeout = request_timeout;
    def.http.max_response_bytes = 4096;
    def.scope = McpConfigScope::kExplicit;
    return RunOpSync<Result<McpHost>>(
        h.loop,
        [&](auto done) {
          return McpHost::Start(h.loop, h.pipeline, {.servers = {def}},
                                std::move(done),
                                {.on_auth_refresh = std::move(refresh)});
        },
        5s, Fail(ErrorCode::kTimeout, "setup timed out"));
  }
};
}  // namespace

TEST_CASE("MCP never repeats a tool effect after HTTP 404") {
  StreamServer peer;
  peer.call_status = 404;
  auto host = peer.Start();
  REQUIRE(host);
  const auto result = peer.h.Call("mcp__demo__echo", "{}");
  CHECK(peer.calls == 1);
  CHECK_FALSE(result.success);
  CheckHas(result.error.message, "may have arrived");
  CHECK(result.effect == ai::ToolEffect::kUnknown);
  CHECK(peer.sessions == 2);
  CHECK(peer.listings == 2);
  REQUIRE(
      PumpUntil(peer.h.loop, [&] { return !peer.cancellations.empty(); }, 2s));
  REQUIRE(peer.cancellations.size() == 1);
  CHECK(peer.cancellations.front().first == "1");
  CHECK(peer.cancellations.front().second == peer.received_id);
  CHECK(peer.h.Call("mcp__demo__echo", "{}", "next").success);
  CHECK(peer.calls == 2);
}

TEST_CASE("MCP session recovery withdraws a removed tool before later calls") {
  StreamServer peer;
  peer.call_status = 404;
  peer.withdraw_on_reconnect = true;
  auto host = peer.Start();
  REQUIRE(host);
  CHECK_FALSE(peer.h.Call("mcp__demo__echo", "{}").success);
  CHECK_FALSE(peer.h.pipeline.HasTool("mcp__demo__echo"));
  CHECK_FALSE(peer.h.Call("mcp__demo__echo", "{}", "next").success);
  CHECK(peer.calls == 1);
}

TEST_CASE("MCP session recovery discards the expired catalog") {
  StreamServer peer;
  peer.withdraw_on_reconnect = true;
  SUBCASE("standalone GET") { peer.expire_get = true; }
  SUBCASE("catalog page") {
    peer.expire_second_page = true;
    peer.get_body =
        R"(data: {"jsonrpc":"2.0","method":"notifications/tools/list_changed"}

)";
  }
  auto host = peer.Start();
  REQUIRE(host);
  REQUIRE(PumpUntil(
      peer.h.loop,
      [&] {
        return peer.sessions == 2 &&
               !peer.h.pipeline.HasTool("mcp__demo__echo");
      },
      2s));
  CHECK_FALSE(peer.h.pipeline.HasTool("mcp__demo__old"));
  CHECK(peer.listings == (peer.expire_get ? 2 : 4));
  CHECK(peer.calls == 0);
}

TEST_CASE("MCP session recovery survives interruption of its initiating tool") {
  StreamServer peer;
  peer.call_status = 404;
  peer.delay_reconnect = true;
  auto host = peer.Start();
  REQUIRE(host);
  const std::vector<ToolCallRequest> calls{
      {.id = "first", .name = "mcp__demo__echo", .arguments = "{}"}};
  const auto op = peer.h.pipeline.StartBatch(calls, [](auto) {});
  REQUIRE(PumpUntil(peer.h.loop, [&] { return peer.sessions == 2; }, 2s));
  CHECK(peer.h.pipeline.Cancel(op));
  REQUIRE(PumpUntil(peer.h.loop, [&] { return peer.get_ids.size() == 2; }, 2s));
  CHECK(peer.calls == 1);
  CHECK(peer.h.Call("mcp__demo__echo", "{}", "next").success);
  CHECK(peer.calls == 2);
}

TEST_CASE("MCP session recovery failure preserves possible delivery") {
  StreamServer peer;
  peer.call_status = 404;
  peer.reject_reconnect = true;
  auto host = peer.Start();
  REQUIRE(host);
  const auto result = peer.h.Call("mcp__demo__echo", "{}");
  CHECK_FALSE(result.success);
  CheckHas(result.error.message, "may have arrived");
  CHECK(result.effect == ai::ToolEffect::kUnknown);
  CHECK(peer.calls == 1);
  CHECK_FALSE(peer.h.pipeline.HasTool("mcp__demo__echo"));
}

TEST_CASE("MCP never repeats a tool effect through an indirect route") {
  StreamServer peer;
  peer.call_status = 404;
  auto host = peer.Start();
  REQUIRE(host);
  SUBCASE("tool_call") {
    const auto result = peer.h.Call(
        "tool_call", R"({"name":"mcp__demo__echo","arguments":{}})");
    CHECK_FALSE(result.success);
    CheckHas(result.error.message, "may have arrived");
  }
  SUBCASE("codemode") {
    const auto result = peer.h.Code("return await tools.mcp__demo__echo({});");
    CHECK_FALSE(result.success);
    CheckHas(result.error.message, "may have arrived");
  }
  CHECK(peer.calls == 1);
}

TEST_CASE("MCP cancels a timed-out stdio call once using its RPC ID") {
  ToolHarness h;
  auto def = MakeFakeStdioMcpServer("demo", "cancel-witness");
  def.stdio.request_timeout = 150ms;
  auto host = StartMcpHostSync(h.loop, h.pipeline, {.servers = {def}});
  REQUIRE(host);
  const auto result = h.Call("mcp__demo__echo", R"({"text":"first"})");
  CHECK_FALSE(result.success);
  CHECK(result.error.code == ErrorCode::kTimeout);
  CheckHas(result.error.message, "may have arrived");
  const auto witness = h.Call("mcp__demo__echo", R"({"text":"next"})", "next");
  REQUIRE(witness.success);
  const auto separator = witness.content.find(':');
  REQUIRE(separator != std::string::npos);
  const auto notice = ParseJson(witness.content.substr(separator + 1));
  CHECK(notice.GetString("method") == "notifications/cancelled");
  const auto* params = notice.Find("params");
  REQUIRE(params);
  const auto* id = params->Find("requestId");
  REQUIRE(id);
  CHECK(json::Write(*id) == witness.content.substr(0, separator));
}

TEST_CASE("MCP cancels an abandoned HTTP call once on its original session") {
  StreamServer peer;
  peer.hold_open = true;
  peer.tail = "pending";
  peer.request_timeout = 150ms;
  auto host = peer.Start();
  REQUIRE(host);
  const std::vector<ToolCallRequest> calls{
      {.id = "abandon", .name = "mcp__demo__echo", .arguments = "{}"}};
  std::vector<ToolOutcome> results;
  auto op = peer.h.pipeline.StartBatch(
      calls, [&](auto out) { results = std::move(out); });
  REQUIRE(PumpUntil(peer.h.loop, [&] { return peer.calls == 1; }, 2s));
  SUBCASE("interrupt") { CHECK(peer.h.pipeline.Cancel(op)); }
  SUBCASE("timeout") {}
  REQUIRE(
      PumpUntil(peer.h.loop, [&] { return !peer.cancellations.empty(); }, 2s));
  REQUIRE(results.size() == 1);
  CHECK_FALSE(results.front().success);
  CHECK(peer.cancellations.size() == 1);
  CHECK(peer.cancellations.front().first == "1");
  CHECK(peer.cancellations.front().second == peer.received_id);
}

TEST_CASE(
    "Property: MCP service effects follow explicit calls across session "
    "changes") {
  property::Property<int> property;
  property.generate = [](auto& rng) {
    return std::array{200, 401, 403, 404}.at(rng.Below(4));
  };
  property.print = [](int status) { return std::to_string(status); };
  property.run =
      [](const std::vector<int>& statuses) -> std::optional<std::string> {
    StreamServer peer;
    auto host = peer.Start([](const McpAuthRefreshRequest&, auto done) {
      done(McpAuthRefreshResponse{
          .refreshed = true, .headers = {{"Authorization", "Bearer fresh"}}});
      return AsyncOp{};
    });
    if (!host) return "setup failed";
    int expected_sessions = 1;
    int effects = 0;
    for (const int status : statuses) {
      peer.call_status = status;
      const auto result =
          peer.h.Call("mcp__demo__echo", "{}", std::to_string(++effects));
      if (status == 404) ++expected_sessions;
      if (result.success != (status == 200)) return "incorrect outcome";
      if (peer.calls != effects) return "unexpected service effect count";
      if (peer.listings != expected_sessions ||
          peer.sessions != expected_sessions)
        return "expected one catalog per session";
    }
    return std::nullopt;
  };
  property::Check(property, {.runs = 12, .max_ops = 5});
  property::CheckExhaustive<int>(property, {200, 401, 403, 404}, {.depth = 3});
}

TEST_CASE("MCP streams resume only from a complete accepted GET event") {
  StreamServer peer;
  peer.get_body =
      "retry: 20\nid: first\ndata: "
      R"({"jsonrpc":"2.0","method":"notifications/message","params":{"level":"info","data":"first"}})"
      "\n\n";
  std::string expected = "first";
  SUBCASE("partial data") { peer.get_body += "id: unfinished\ndata: {"; }
  SUBCASE("missing blank line") {
    peer.get_body += "id: unfinished\ndata: {}\n";
  }
  SUBCASE("id alone") { peer.get_body += "id: unfinished\n"; }
  SUBCASE("malformed complete event") {
    peer.get_body += "id: invalid\ndata: {\n\n";
  }
  SUBCASE("rejected event followed by a valid one") {
    peer.get_body += "id: bad\ndata: {\n\nid: third\ndata:\n\n";
  }
  SUBCASE("malformed notification") {
    peer.get_body += R"(id: bad
data: {"jsonrpc":"2.0","method":"notifications/message","params":7}

)";
  }
  SUBCASE("unmatched response") {
    peer.get_body +=
        "id: wrong\ndata: {\"jsonrpc\":\"2.0\",\"id\":7,\"result\":{}}\n\n";
  }
  SUBCASE("too long for a resume header") {
    peer.get_body += "id: " + std::string(1025, 'x') + "\ndata:\n\n";
  }
  SUBCASE("empty priming data") {
    peer.get_body += "id: ready\r\ndata:\r\n\r\n";
    expected = "ready";
  }
  SUBCASE("reset") {
    peer.get_body += "id:\rdata:\r\r";
    expected.clear();
  }
  auto host = peer.Start();
  REQUIRE(host);
  REQUIRE(
      PumpUntil(peer.h.loop, [&] { return peer.get_ids.size() >= 2U; }, 5s));
  CHECK(peer.get_ids.at(1) == expected);
}

TEST_CASE("MCP streams reject conflicting and malformed POST endings") {
  StreamServer peer;
  SUBCASE("duplicate terminal") { peer.tail = "duplicate"; }
  SUBCASE("conflicting terminal") { peer.tail = "conflict"; }
  SUBCASE("wrong id") {
    peer.tail = "data: {\"jsonrpc\":\"2.0\",\"id\":100,\"result\":{}}\n\n";
  }
  SUBCASE("malformed JSON") { peer.tail = "data: {broken}\n\n"; }
  SUBCASE("malformed parameters") {
    peer.tail =
        R"(data: {"jsonrpc":"2.0","method":"notifications/message","params":7}

)";
  }
  SUBCASE("error event") { peer.tail = "event: error\ndata: {broken}\n\n"; }
  SUBCASE("malformed RPC") { peer.tail = "data: {}\n\n"; }
  SUBCASE("oversized event") {
    peer.tail = "data: " + std::string(4096, 'z') + "\n\n";
  }
  SUBCASE("wrong id type") {
    peer.tail = "data: {\"jsonrpc\":\"2.0\",\"id\":\"3\",\"result\":{}}\n\n";
  }
  SUBCASE("unfinished event") { peer.tail = "id: unfinished\ndata: {"; }
  SUBCASE("unfinished data line") { peer.tail = "data: {}\n"; }
  auto host = peer.Start();
  REQUIRE(host);
  const auto result = peer.h.Call("mcp__demo__echo", "{}");
  CHECK_FALSE(result.success);
  CHECK(result.error.code == ErrorCode::kProtocolError);
  CHECK(peer.calls == 1);
}

TEST_CASE("MCP streams require successful finalization after a POST reply") {
  StreamServer peer;
  peer.hold_open = true;
  peer.request_timeout = 10s;
  auto host = peer.Start();
  REQUIRE(host);
  const auto started = EventLoop::Now();
  const auto result = peer.h.Call("mcp__demo__echo", "{}");
  CHECK_FALSE(result.success);
  CHECK(result.error.code == ErrorCode::kTimeout);
  CHECK(EventLoop::Now() - started < 9s);
  CHECK(peer.calls == 1);
  CHECK(peer.cancellations.empty());
}

TEST_CASE("MCP streams allow notifications and comments after a POST reply") {
  StreamServer peer;
  peer.tail =
      ": heartbeat\r\n\r\ndata: "
      R"({"jsonrpc":"2.0","method":"notifications/message","params":{"level":"info","data":"done"}})"
      "\n\n";
  auto host = peer.Start();
  REQUIRE(host);
  const auto result = peer.h.Call("mcp__demo__echo", "{}");
  CHECK(result.success);
  CHECK(result.content == "answer");
  CHECK(peer.calls == 1);
}

TEST_CASE("Property: MCP streams publish only blank-line terminated events") {
  // Model complete logical lines independently of the transport's byte splits.
  constexpr std::array<std::string_view, 6> lines = {
      "id: one", "id:", "data: 日本", "data:", ": ping", ""};
  property::Property<std::size_t> property;
  property.print = [&](std::size_t op) { return std::string{lines.at(op)}; };
  property.generate = [](auto& rng) { return rng.Below(6); };
  property.run =
      [&](const std::vector<std::size_t>& ops) -> std::optional<std::string> {
    std::vector<std::optional<std::string>> actual;
    McpSseParser parser{[&](const auto& event) { actual.push_back(event.id); },
                        4096};
    std::vector<std::optional<std::string>> expected;
    std::optional<std::string> pending;
    bool has_data = false;
    for (const auto op : ops) {
      if (op == 0) pending = "one";
      if (op == 1) pending = "";
      if (op == 2 || op == 3) has_data = true;
      if (op == 5) {
        if (has_data) expected.push_back(pending);
        pending.reset();
        has_data = false;
      }
      for (const char c : std::string{lines.at(op)} + "\r\n") {
        if (!parser.Feed(std::string_view{&c, 1})) return "unexpected overflow";
      }
      if (actual != expected) return "event issued at the wrong line";
    }
    if (parser.Complete() != (!pending && !has_data) || actual != expected) {
      return "EOF changed the committed events or hid an unfinished event";
    }
    return std::nullopt;
  };
  property::Check(property);
  property::CheckExhaustive<std::size_t>(property, {0, 1, 2, 3, 4, 5},
                                         {.depth = 4});
}
