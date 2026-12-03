#include "LoopbackHttpServer.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::FindHttpHeader;
using pike::HttpClient;
using pike::HttpHeader;
using pike::HttpRequest;
using pike::OpId;
using pike::ReadFileToString;
using pike::ai::MockScript;
using pike::ai::ModelRuntime;
using pike::ai::StreamEvent;
using pike::test::ScopedEnv;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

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

TEST_CASE("HttpClient finds headers without regard to case") {
  const std::vector<HttpHeader> hdrs{{"Content-Type", "application/json"},
                                     {"Mcp-Session-Id", "s42"}};
  CHECK(FindHttpHeader(hdrs, "content-type") == "application/json");
  CHECK(FindHttpHeader(hdrs, "MCP-SESSION-ID") == "s42");
  CHECK_FALSE(FindHttpHeader(hdrs, "x-missing").has_value());
}

TEST_CASE("HttpClient buffers responses up to the requested byte limit") {
  const ScopedEnv trace("PIKE_TRACE");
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

  SUBCASE("complete response includes body, status, and headers") {
    const auto full = RunBufferedSync(
        loop, *client, {.method = "GET", .url = server.BaseUrl() + "/full"});
    REQUIRE(full.has_value());
    CHECK(full->http_status == 200);
    CHECK_FALSE(full->truncated);
    CHECK(full->body == "hello buffered world");
    CHECK(FindHttpHeader(full->headers, "x-custom") == "v1");
  }

  SUBCASE("oversized response returns a truncated prefix") {
    const auto capped = RunBufferedSync(
        loop, *client, {.method = "GET", .url = server.BaseUrl() + "/cap"}, 8);
    REQUIRE(capped.has_value());
    CHECK(capped->truncated);
    CHECK(capped->body == "hello bu");
  }
}

TEST_CASE("HttpClient can opt out of configured tracing") {
  pike::test::TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string untraced_path = dir.Path() + "/untraced.sse";
  const ScopedEnv trace("PIKE_TRACE", untraced_path);
  pike::EventLoop loop;
  LoopbackHttpServer server{loop, [](std::string_view) {
                              return HttpResponseScript{.chunks = {"response"}};
                            }};
  REQUIRE(server.ok());
  HttpClient untraced = HttpClient::CreateUntraced(loop);
  CHECK_FALSE(untraced.Tracing());
  REQUIRE(RunBufferedSync(loop, untraced,
                          {.method = "POST",
                           .url = server.BaseUrl() + "/tok",
                           .body = "secret"})
              .has_value());
  CHECK_FALSE(ReadFileToString(untraced_path).has_value());
}

TEST_CASE("HttpClient reports a trace path it cannot open") {
  pike::test::TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const ScopedEnv trace("PIKE_TRACE", dir.Path() + "/missing/trace.sse");
  pike::EventLoop loop;
  auto client = HttpClient::Create(loop);
  REQUIRE_FALSE(client.has_value());
  CHECK(client.error().code == pike::ErrorCode::kIoError);
}

TEST_CASE("HttpClient gives each active trace path a single owner") {
  pike::test::TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const ScopedEnv trace("PIKE_TRACE", dir.Path() + "/trace.sse");
  pike::EventLoop loop;
  {
    auto client = HttpClient::Create(loop);
    REQUIRE(client.has_value());
    CHECK(client->Tracing());
    auto duplicate = HttpClient::Create(loop);
    REQUIRE_FALSE(duplicate.has_value());
    CHECK(duplicate.error().code == pike::ErrorCode::kAlreadyExists);
  }
  CHECK(HttpClient::Create(loop).has_value());
}

TEST_CASE("HttpClient records replayable traces with credentials redacted") {
  pike::test::TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string path = dir.Path() + "/trace.sse";
  const ScopedEnv trace("PIKE_TRACE", path);
  pike::EventLoop loop;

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

  {
    auto client = HttpClient::Create(loop);
    REQUIRE(client.has_value());
    CHECK(client->Tracing());

    HttpRequest req{.method = "POST",
                    .url = server.BaseUrl() + "/v1/chat/completions"};
    req.headers = {{"Authorization", "Bearer secret-tok"},
                   {"X-Api-Key", "secret-req-key"},
                   {"Cookie", "secret-cookie"}};
    req.body = R"({"model":"m"})";
    auto op = client->Start(
        std::move(req),
        {.on_complete = [&](OpId, const pike::HttpTransferResult& r) {
          CHECK(r.ok());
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

  ModelRuntime runtime =
      ModelRuntime::CreateMock(MockScript{.sse_replay = *contents});
  std::string replayed_text;
  bool saw_stop = false;
  std::optional<pike::Status> replay_status;
  auto replay_op = pike::StartTask(
      loop,
      runtime.Inference().Stream(
          {},
          [&](const StreamEvent& e) {
            if (const auto* td = std::get_if<pike::ai::TextDelta>(&e)) {
              replayed_text += td->text;
            } else if (const auto* fin =
                           std::get_if<pike::ai::StreamFinished>(&e)) {
              saw_stop = (fin->reason == pike::ai::FinishReason::kStop);
            }
          }),
      [&](pike::Status st) { replay_status = std::move(st); });
  if (!replay_status.has_value() && replay_op.op != 0) {
    REQUIRE(
        loop.RunUntil(replay_op.op, pike::EventLoop::Now() + 5s).has_value());
  }
  REQUIRE(replay_status.has_value());
  REQUIRE(replay_status->has_value());
  CHECK(replayed_text == "trace ok");
  CHECK(saw_stop);
}

TEST_CASE("HttpClient omits requests with record_trace=false from PIKE_TRACE") {
  pike::test::TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string path = dir.Path() + "/trace.sse";
  const ScopedEnv trace("PIKE_TRACE", path);
  pike::EventLoop loop;

  LoopbackHttpServer server{
      loop, [](std::string_view req) {
        if (req.find("/probe") != std::string_view::npos) {
          return HttpResponseScript{
              .headers = {{"X-Kind", "probe"}},
              .chunks = {R"({"models":["probe-secret-model"]})"}};
        }
        return HttpResponseScript{.headers = {{"X-Kind", "inference"}},
                                  .chunks = {"data: {\"ok\":true}\n\n"}};
      }};
  REQUIRE(server.ok());

  CHECK(HttpRequest{}.record_trace);

  auto client = HttpClient::Create(loop);
  REQUIRE(client.has_value());
  REQUIRE(client->Tracing());

  // 1. An untraced buffered request before any traced transfer completes
  //    normally without writing request/response bytes or opening .reqN files.
  const auto probe1 =
      RunBufferedSync(loop, *client,
                      {.method = "GET",
                       .url = server.BaseUrl() + "/probe?step=1",
                       .record_trace = false});
  REQUIRE(probe1.has_value());
  CHECK(probe1->http_status == 200);
  CHECK(probe1->body == R"({"models":["probe-secret-model"]})");
  CHECK_FALSE(ReadFileToString(path + ".req1").has_value());

  // 2. The first record_trace=true request lands in the primary trace path
  //    (index 0), identical to a client that never ran the probe.
  {
    std::string body;
    auto op = client->Start(
        {.method = "POST",
         .url = server.BaseUrl() + "/v1/messages",
         .body = R"({"step":1})",
         .record_trace = true},
        {.on_body = [&](std::string_view chunk) { body.append(chunk); },
         .on_complete =
             [&](OpId, const pike::HttpTransferResult& r) { CHECK(r.ok()); }});
    REQUIRE(op.has_value());
    REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());
    CHECK(body == "data: {\"ok\":true}\n\n");
  }

  const auto primary_after_first = ReadFileToString(path);
  REQUIRE(primary_after_first.has_value());
  CHECK(primary_after_first->starts_with(": PIKE_TRACE v1\n"));
  CHECK(primary_after_first->find("/v1/messages") != std::string::npos);
  CHECK(primary_after_first->find("probe-secret-model") == std::string::npos);
  CHECK(primary_after_first->find("/probe") == std::string::npos);
  CHECK_FALSE(ReadFileToString(path + ".req1").has_value());

  // 3. Another record_trace=false streaming request does not mutate the
  //    primary trace file or create a .req1 sibling.
  {
    std::string body;
    auto op = client->Start(
        {.method = "GET",
         .url = server.BaseUrl() + "/probe?step=2",
         .record_trace = false},
        {.on_body = [&](std::string_view chunk) { body.append(chunk); },
         .on_complete =
             [&](OpId, const pike::HttpTransferResult& r) { CHECK(r.ok()); }});
    REQUIRE(op.has_value());
    REQUIRE(loop.RunUntil(*op, pike::EventLoop::Now() + 5s).has_value());
    CHECK(body == R"({"models":["probe-secret-model"]})");
  }

  const auto primary_after_probe2 = ReadFileToString(path);
  REQUIRE(primary_after_probe2.has_value());
  CHECK(*primary_after_probe2 == *primary_after_first);
  CHECK_FALSE(ReadFileToString(path + ".req1").has_value());

  // 4. A subsequent record_trace=true request takes .req1 without index gaps.
  const auto traced2 =
      RunBufferedSync(loop, *client,
                      {.method = "POST",
                       .url = server.BaseUrl() + "/v1/messages?step=2",
                       .body = R"({"step":2})"});
  REQUIRE(traced2.has_value());
  CHECK(traced2->http_status == 200);

  const auto req1 = ReadFileToString(path + ".req1");
  REQUIRE(req1.has_value());
  CHECK(req1->starts_with(": PIKE_TRACE v1\n"));
  CHECK(req1->find("/v1/messages?step=2") != std::string::npos);
  CHECK(req1->find("/probe") == std::string::npos);
  CHECK_FALSE(ReadFileToString(path + ".req2").has_value());
}

TEST_CASE(
    "HttpClient traced client running only record_trace=false writes no "
    "transfer records") {
  pike::test::TempDir dir;
  REQUIRE_FALSE(dir.Path().empty());
  const std::string path = dir.Path() + "/only-untraced.sse";
  const ScopedEnv trace("PIKE_TRACE", path);
  pike::EventLoop loop;

  LoopbackHttpServer server{loop, [](std::string_view) {
                              return HttpResponseScript{
                                  .headers = {{"X-Probe", "probe-hdr"}},
                                  .chunks = {"probe-body-payload"}};
                            }};
  REQUIRE(server.ok());

  {
    auto client = HttpClient::Create(loop);
    REQUIRE(client.has_value());
    REQUIRE(client->Tracing());

    const auto resp = RunBufferedSync(loop, *client,
                                      {.method = "GET",
                                       .url = server.BaseUrl() + "/models",
                                       .record_trace = false});
    REQUIRE(resp.has_value());
    CHECK(resp->http_status == 200);
    CHECK(resp->body == "probe-body-payload");
  }

  const auto contents = ReadFileToString(path);
  REQUIRE(contents.has_value());
  CHECK(*contents == ": PIKE_TRACE v1\n");
  CHECK_FALSE(ReadFileToString(path + ".req1").has_value());
}
