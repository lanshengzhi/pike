#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "pike/tools/internal/McpSseParser.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace pike;
using namespace pike::test;
using namespace pike::tools;
using namespace std::chrono_literals;

struct StreamServer {
  ToolHarness h{};
  std::string get_body{};
  std::vector<std::string> get_ids{};
  std::string tail{};
  bool hold_open{false};
  std::chrono::milliseconds request_timeout{2s};
  int calls{0};
  testing::LoopbackHttpServer server{
      h.loop, [this](std::string_view raw) {
        const auto req = testing::ParseRecordedRequest(raw);
        if (req.method == "GET") {
          get_ids.emplace_back(req.Header("last-event-id"));
          if (get_ids.size() == 1U && !get_body.empty())
            return sse::SseResponse({get_body});
          return testing::HttpResponseScript{
              .status = 405, .status_text = "Method Not Allowed"};
        }
        if (req.method == "DELETE") return testing::HttpResponseScript{};
        const auto rpc = ParseJson(req.body);
        const auto method = rpc.GetString("method").value_or("");
        if (method.starts_with("notifications/")) {
          return testing::HttpResponseScript{.status = 202,
                                             .status_text = "Accepted"};
        }
        const std::string id = json::Write(*rpc.Find("id"));
        const std::string prefix = R"({"jsonrpc":"2.0","id":)" + id;
        if (method == "initialize") {
          return sse::JsonResponse(
              prefix +
              R"(,"result":{"protocolVersion":"2025-06-18","capabilities":{"tools":{}},"serverInfo":{"name":"demo","version":"1"}}})");
        }
        if (method == "tools/list") {
          return sse::JsonResponse(
              prefix +
              R"(,"result":{"tools":[{"name":"echo","inputSchema":{"type":"object"}}]}})");
        }
        ++calls;
        const std::string answer =
            "data: " + prefix +
            R"(,"result":{"content":[{"type":"text","text":"answer"}]}})" +
            "\n\n";
        std::string body = answer + tail;
        if (tail == "duplicate") body = answer + answer;
        if (tail == "conflict")
          body = answer + "data: " + prefix +
                 R"(,"error":{"code":-32603,"message":"failed"}})" + "\n\n";
        auto response = sse::SseResponse({std::move(body)});
        response.keep_open_after_chunks = hold_open;
        return response;
      }};
  Result<McpHost> Start() {
    auto def = MakeHttpMcpServer("demo", server.BaseUrl() + "/mcp");
    def.http.request_timeout = request_timeout;
    def.http.max_response_bytes = 4096;
    return StartMcpHostSync(h.loop, h.pipeline, {.servers = {def}});
  }
};
}  // namespace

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
