#include "AsyncTestHelpers.hpp"
#include "LoopbackHttpServer.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/MockAdapter.hpp"
#include "pike/ai/OpenAiStreamDecoder.hpp"
#include "pike/ai/SseParser.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::FindHttpHeader;
using pike::HttpClient;
using pike::HttpHeader;
using pike::HttpRequest;
using pike::OpId;
using pike::ReadFileToString;
using pike::ai::MockAdapter;
using pike::ai::MockScript;
using pike::ai::OpenAiStreamDecoder;
using pike::ai::SseParser;
using pike::ai::StreamEvent;
using pike::test::ScopedEnv;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

std::string TempTracePath(std::string_view suffix) {
  return "/tmp/pike_http_client_" + std::to_string(::getpid()) + "_" +
         std::string{suffix} + ".sse";
}

pike::Result<pike::HttpResponse> RunBufferedSync(pike::EventLoop& loop,
                                                 HttpClient& client,
                                                 HttpRequest req,
                                                 std::size_t max_bytes = 0) {
  std::optional<pike::Result<pike::HttpResponse>> out;
  auto op = client.StartBuffered(std::move(req), max_bytes,
                                 [&](auto r) { out = std::move(r); });
  if (!op.has_value()) {
    return std::unexpected(op.error());
  }
  if (auto st = loop.RunUntil(*op, pike::EventLoop::Now() + 5s);
      !st.has_value()) {
    (void)client.Cancel(*op);
    return std::unexpected(st.error());
  }
  REQUIRE(out.has_value());
  return std::move(*out);
}

}  // namespace

TEST_CASE(
    "HttpClient: header lookup, StartBuffered truncation, and CreateUntraced") {
  const std::vector<HttpHeader> hdrs{{"Content-Type", "application/json"},
                                     {"Mcp-Session-Id", "s42"}};
  CHECK(FindHttpHeader(hdrs, "content-type") == "application/json");
  CHECK(FindHttpHeader(hdrs, "MCP-SESSION-ID") == "s42");
  CHECK_FALSE(FindHttpHeader(hdrs, "x-missing").has_value());

  ScopedEnv guard("PIKE_TRACE");
  pike::EventLoop loop;
  LoopbackHttpServer server{loop, [](std::string_view) {
                              return HttpResponseScript{
                                  .headers = {{"X-Custom", "v1"}},
                                  .chunks = {"hello ", "buffered world"}};
                            }};
  REQUIRE(server.ok());

  auto client = HttpClient::Create(loop);
  REQUIRE(client.has_value());
  CHECK_FALSE(client->Tracing());

  const auto full = RunBufferedSync(
      loop, *client, {.method = "GET", .url = server.BaseUrl() + "/full"});
  REQUIRE(full.has_value());
  CHECK(full->http_status == 200);
  CHECK_FALSE(full->truncated);
  CHECK(full->body == "hello buffered world");
  CHECK(FindHttpHeader(full->headers, "x-custom") == "v1");

  const auto capped = RunBufferedSync(
      loop, *client, {.method = "GET", .url = server.BaseUrl() + "/cap"}, 8);
  REQUIRE(capped.has_value());
  CHECK(capped->truncated);
  CHECK(capped->body == "hello bu");

  // CreateUntraced ignores PIKE_TRACE and creates no trace file.
  const std::string untraced_path = TempTracePath("untraced");
  std::remove(untraced_path.c_str());
  ::setenv("PIKE_TRACE", untraced_path.c_str(), 1);
  HttpClient untraced = HttpClient::CreateUntraced(loop);
  CHECK_FALSE(untraced.Tracing());
  REQUIRE(RunBufferedSync(loop, untraced,
                          {.method = "POST",
                           .url = server.BaseUrl() + "/tok",
                           .body = "secret"})
              .has_value());
  CHECK_FALSE(ReadFileToString(untraced_path).has_value());
}

TEST_CASE(
    "HttpClient: PIKE_TRACE redaction, MockAdapter replay, collision, and "
    "unwritable path") {
  ScopedEnv guard("PIKE_TRACE");
  pike::EventLoop loop;

  // Unwritable trace path fails Create with kIoError.
  ::setenv("PIKE_TRACE", "/nonexistent-dir/pike/trace.sse", 1);
  auto bad = HttpClient::Create(loop);
  REQUIRE_FALSE(bad.has_value());
  CHECK(bad.error().code == pike::ErrorCode::kIoError);

  // Live trace redacts request/response secrets, rejects duplicate client, and
  // replays via MockAdapter.
  const std::string path = TempTracePath("replay");
  std::remove(path.c_str());
  ::setenv("PIKE_TRACE", path.c_str(), 1);

  const std::string payload =
      "data: "
      "{\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":"
      "\"trace\"},\"finish_reason\":null}]}\r\n\r\n"
      "data: "
      "{\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\" "
      "ok\"},\"finish_reason\":null}]}\r\n\r\n"
      "data: [DONE]\r\n\r\n"
      "data: "
      "{\"id\":\"c1\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":"
      "\"stop\"}]}\r\n\r\n";

  LoopbackHttpServer server{
      loop, [&](std::string_view) {
        return HttpResponseScript{
            .headers = {{"Content-Type", "text/event-stream"},
                        {"Set-Cookie", "secret-set-cookie"},
                        {"X-Api-Key", "secret-resp-key"},
                        {"X-Request-Id", "req-1"}},
            .chunks = {payload.substr(0, 40), payload.substr(40)}};
      }};
  REQUIRE(server.ok());

  std::vector<StreamEvent> live_events;
  {
    auto client = HttpClient::Create(loop);
    REQUIRE(client.has_value());
    CHECK(client->Tracing());

    // Second live client on same path fails with kAlreadyExists.
    auto dup = HttpClient::Create(loop);
    REQUIRE_FALSE(dup.has_value());
    CHECK(dup.error().code == pike::ErrorCode::kAlreadyExists);

    OpenAiStreamDecoder dec{
        [&](const StreamEvent& e) { live_events.push_back(e); }};
    SseParser parser{[&](const SseParser::Event& e) {
      REQUIRE(dec.FeedSseEvent(e).has_value());
    }};
    HttpRequest req{.method = "POST",
                    .url = server.BaseUrl() + "/v1/chat/completions"};
    req.headers = {{"Authorization", "Bearer secret-tok"},
                   {"X-Api-Key", "secret-req-key"},
                   {"Cookie", "secret-cookie"}};
    req.body = R"({"model":"m"})";
    auto op = client->Start(
        std::move(req), {.on_body = [&](std::string_view c) { parser.Feed(c); },
                         .on_complete =
                             [&](OpId, const pike::HttpTransferResult& r) {
                               CHECK(r.ok());
                               parser.Complete();
                             }});
    REQUIRE(op.has_value());
    REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());
  }

  const auto contents = ReadFileToString(path);
  REQUIRE(contents.has_value());
  CHECK(contents->starts_with(": PIKE_TRACE v1\n"));
  for (std::string_view leaked :
       {"secret-tok", "secret-req-key", "secret-cookie", "secret-set-cookie",
        "secret-resp-key"}) {
    CHECK(contents->find(leaked) == std::string::npos);
  }
  CHECK(contents->find(": PIKE_TRACE response-header X-Request-Id: req-1\n") !=
        std::string::npos);

  MockAdapter adapter{MockScript{.sse_replay = *contents}};
  std::vector<StreamEvent> replayed;
  REQUIRE(pike::test::StreamSync(adapter, {}, [&](const StreamEvent& e) {
            replayed.push_back(e);
          }).has_value());
  CHECK(replayed == live_events);

  // Path becomes claimable again after first client teardown.
  CHECK(HttpClient::Create(loop).has_value());
  std::remove(path.c_str());
}
