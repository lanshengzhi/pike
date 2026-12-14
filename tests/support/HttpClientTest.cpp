#include "LoopbackHttpServer.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::ai;
using namespace pike::test;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

}  // namespace

TEST_CASE("HttpClient: header lookup, buffering, tracing, and redaction") {
  SUBCASE("case-insensitive header lookup and bounded response buffering") {
    const std::vector<HttpHeader> hdrs{{"Content-Type", "application/json"},
                                       {"Mcp-Session-Id", "s42"}};
    CHECK(FindHttpHeader(hdrs, "content-type") == "application/json");
    CHECK(FindHttpHeader(hdrs, "MCP-SESSION-ID") == "s42");
    CHECK_FALSE(FindHttpHeader(hdrs, "x-missing").has_value());

    const ScopedEnv tr("PIKE_TRACE");
    EventLoop loop;
    LoopbackHttpServer srv{loop, [](std::string_view) {
                             return HttpResponseScript{
                                 .headers = {{"X-Custom", "v1"}},
                                 .chunks = {"hello ", "buffered world"}};
                           }};
    REQUIRE(srv.ok());
    auto cli = HttpClient::Create(loop);
    REQUIRE(cli.has_value());
    CHECK_FALSE(cli->Tracing());

    const auto full = RunBufferedHttpSync(
        loop, *cli, {.method = "GET", .url = srv.BaseUrl() + "/full"});
    REQUIRE(full.has_value());
    CHECK(full->http_status == 200);
    CHECK_FALSE(full->truncated);
    CHECK(full->body == "hello buffered world");
    CHECK(FindHttpHeader(full->headers, "x-custom") == "v1");

    const auto cap = RunBufferedHttpSync(
        loop, *cli, {.method = "GET", .url = srv.BaseUrl() + "/cap"}, 8);
    REQUIRE(cap.has_value());
    CHECK(cap->truncated);
    CHECK(cap->body == "hello bu");
  }

  SUBCASE(
      "CreateUntraced, bad trace path, single-owner lock, and replayable "
      "trace") {
    TempDir dir;
    EventLoop loop;
    {
      const std::string up = dir.Path() + "/untraced.sse";
      const ScopedEnv tr("PIKE_TRACE", up);
      LoopbackHttpServer srv{
          loop, [](std::string_view) {
            return HttpResponseScript{.chunks = {"response"}};
          }};
      REQUIRE(srv.ok());
      HttpClient u = HttpClient::CreateUntraced(loop);
      CHECK_FALSE(u.Tracing());
      REQUIRE(
          RunBufferedHttpSync(
              loop, u,
              {.method = "POST", .url = srv.BaseUrl() + "/tok", .body = "s"})
              .has_value());
      CHECK_FALSE(ReadFileToString(up).has_value());
    }
    {
      const ScopedEnv tr("PIKE_TRACE", dir.Path() + "/missing/trace.sse");
      CheckErr(HttpClient::Create(loop), ErrorCode::kIoError);
    }
    {
      const ScopedEnv tr("PIKE_TRACE", dir.Path() + "/lock.sse");
      {
        auto c = HttpClient::Create(loop);
        REQUIRE(c.has_value());
        CHECK(c->Tracing());
        CheckErr(HttpClient::Create(loop), ErrorCode::kAlreadyExists);
      }
      CHECK(HttpClient::Create(loop).has_value());
    }

    const std::string path = dir.Path() + "/trace.sse";
    const ScopedEnv tr("PIKE_TRACE", path);
    const std::string pay = sse::StreamBuilder{}
                                .ChatDelta("trace")
                                .ChatDelta(" ok")
                                .ChatDone()
                                .ChatDelta({}, {}, "stop")
                                .Build();
    LoopbackHttpServer srv{
        loop, [&](std::string_view) {
          return HttpResponseScript{
              .headers = {{"Content-Type", "text/event-stream"},
                          {"Set-Cookie", "secret-set-cookie"},
                          {"X-Api-Key", "secret-resp-key"},
                          {"X-Request-Id", "req-1"}},
              .chunks = {pay.substr(0, 40), pay.substr(40)}};
        }};
    REQUIRE(srv.ok());
    {
      auto cli = HttpClient::Create(loop);
      REQUIRE(cli.has_value());
      CHECK(cli->Tracing());
      HttpRequest req{.method = "POST",
                      .url = srv.BaseUrl() + "/v1/chat/completions",
                      .headers = {{"Authorization", "Bearer secret-tok"},
                                  {"X-Api-Key", "secret-req-key"},
                                  {"Cookie", "secret-cookie"}},
                      .body = R"({"model":"m"})"};
      auto op =
          cli->Start(std::move(req),
                     {.on_complete = [](OpId, const HttpTransferResult& r) {
                       CHECK(r.ok());
                     }});
      REQUIRE(op.has_value());
      REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());
    }
    const auto raw = ReadFileToString(path);
    REQUIRE(raw.has_value());
    CHECK(raw->starts_with(": PIKE_TRACE v1\n"));
    CheckContainsNone(*raw, {"secret-tok", "secret-req-key", "secret-cookie",
                             "secret-set-cookie", "secret-resp-key"});
    CheckHas(*raw, ": PIKE_TRACE response-header X-Request-Id: req-1\n");
    ModelRuntime rt = ModelRuntime::CreateMock(MockScript{.sse_replay = *raw});
    StreamEventCollector col;
    REQUIRE(RunTaskSync(loop, rt.Inference().Stream({}, col.Callback()))
                .has_value());
    CHECK(col.text == "trace ok");
    CHECK(col.finish == FinishReason::kStop);
  }

  SUBCASE("record_trace=false omits requests without creating .reqN gaps") {
    TempDir dir;
    EventLoop loop;
    const std::string path = dir.Path() + "/rt.sse";
    const ScopedEnv tr("PIKE_TRACE", path);
    LoopbackHttpServer srv{
        loop, [](std::string_view req) {
          if (req.find("/probe") != std::string_view::npos)
            return HttpResponseScript{
                .headers = {{"X-Kind", "probe"}},
                .chunks = {R"({"models":["probe-secret-model"]})"}};
          return HttpResponseScript{.headers = {{"X-Kind", "inference"}},
                                    .chunks = {"data: {\"ok\":true}\n\n"}};
        }};
    REQUIRE(srv.ok());
    CHECK(HttpRequest{}.record_trace);
    auto cli = HttpClient::Create(loop);
    REQUIRE(cli.has_value());
    REQUIRE(cli->Tracing());

    const auto p1 = RunBufferedHttpSync(loop, *cli,
                                        {.method = "GET",
                                         .url = srv.BaseUrl() + "/probe?step=1",
                                         .record_trace = false});
    REQUIRE(p1.has_value());
    CHECK(p1->http_status == 200);
    CHECK(p1->body == R"({"models":["probe-secret-model"]})");
    CHECK_FALSE(ReadFileToString(path + ".req1").has_value());

    auto stream_req = [&](HttpRequest req, std::string_view expect) {
      std::string body;
      auto op = cli->Start(
          std::move(req),
          {.on_body = [&](std::string_view c) { body.append(c); },
           .on_complete = [](OpId,
                             const HttpTransferResult& r) { CHECK(r.ok()); }});
      REQUIRE(op.has_value());
      REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());
      CHECK(body == expect);
    };
    stream_req({.method = "POST",
                .url = srv.BaseUrl() + "/v1/messages",
                .body = R"({"step":1})",
                .record_trace = true},
               "data: {\"ok\":true}\n\n");
    const auto f1 = ReadFileToString(path);
    REQUIRE(f1.has_value());
    CHECK(f1->starts_with(": PIKE_TRACE v1\n"));
    CheckHas(*f1, "/v1/messages");
    CheckContainsNone(*f1, {"probe-secret-model", "/probe"});
    CHECK_FALSE(ReadFileToString(path + ".req1").has_value());

    stream_req({.method = "GET",
                .url = srv.BaseUrl() + "/probe?step=2",
                .record_trace = false},
               R"({"models":["probe-secret-model"]})");
    CHECK(ReadFileToString(path).value_or("") == *f1);
    CHECK_FALSE(ReadFileToString(path + ".req1").has_value());

    const auto t2 =
        RunBufferedHttpSync(loop, *cli,
                            {.method = "POST",
                             .url = srv.BaseUrl() + "/v1/messages?step=2",
                             .body = R"({"step":2})"});
    REQUIRE(t2.has_value());
    CHECK(t2->http_status == 200);
    const auto r1 = ReadFileToString(path + ".req1");
    REQUIRE(r1.has_value());
    CHECK(r1->starts_with(": PIKE_TRACE v1\n"));
    CheckHas(*r1, "/v1/messages?step=2");
    CheckLacks(*r1, "/probe");
    CHECK_FALSE(ReadFileToString(path + ".req2").has_value());

    // Traced client with only record_trace=false writes only the header.
    const std::string opath = dir.Path() + "/only-untraced.sse";
    const ScopedEnv tr2("PIKE_TRACE", opath);
    {
      auto c2 = HttpClient::Create(loop);
      REQUIRE(c2.has_value());
      const auto resp = RunBufferedHttpSync(loop, *c2,
                                            {.method = "GET",
                                             .url = srv.BaseUrl() + "/probe",
                                             .record_trace = false});
      REQUIRE(resp.has_value());
      CHECK(resp->http_status == 200);
      CHECK(resp->body == R"({"models":["probe-secret-model"]})");
    }
    CHECK(ReadFileToString(opath).value_or("") == ": PIKE_TRACE v1\n");
    CHECK_FALSE(ReadFileToString(opath + ".req1").has_value());
  }

  SUBCASE("destroying HttpClient inside on_complete settles safely") {
    EventLoop loop;
    LoopbackHttpServer srv{loop, [](std::string_view) {
                             return HttpResponseScript{.chunks = {"ok"}};
                           }};
    REQUIRE(srv.ok());
    auto cli = std::make_unique<HttpClient>(HttpClient::CreateUntraced(loop));
    int ok_count = 0;
    int cancel_count = 0;
    auto on_done = [&](OpId, const HttpTransferResult& r) {
      if (r.ok()) {
        ++ok_count;
      } else if (r.error.code == ErrorCode::kCancelled) {
        ++cancel_count;
      }
      cli.reset();
    };
    auto op1 = cli->Start({.method = "GET", .url = srv.BaseUrl() + "/a"},
                          {.on_complete = on_done});
    auto op2 = cli->Start({.method = "GET", .url = srv.BaseUrl() + "/b"},
                          {.on_complete = on_done});
    REQUIRE(op1.has_value());
    REQUIRE(op2.has_value());
    REQUIRE(loop.RunUntil(*op1, EventLoop::Now() + 5s).has_value());
    REQUIRE(loop.RunUntil(*op2, EventLoop::Now() + 5s).has_value());
    CHECK(cli == nullptr);
    CHECK(ok_count >= 1);
    CHECK(ok_count + cancel_count == 2);
  }

  SUBCASE("reuses keep-alive connections and shares CURLSH across clients") {
    EventLoop loop;
    int req_count = 0;
    LoopbackHttpServer srv{loop, [&](std::string_view) {
                             ++req_count;
                             return HttpResponseScript{
                                 .chunks = {"ok-" + std::to_string(req_count)},
                                 .keep_alive = true};
                           }};
    REQUIRE(srv.ok());

    auto c1 = HttpClient::CreateUntraced(loop);
    for (int i = 1; i <= 5; ++i) {
      const auto resp = RunBufferedHttpSync(
          loop, c1,
          {.method = "GET",
           .url = srv.BaseUrl() + "/turn/" + std::to_string(i)});
      REQUIRE(resp.has_value());
      CHECK(resp->http_status == 200);
      CHECK(resp->body == "ok-" + std::to_string(i));
    }
    CHECK(srv.TotalAcceptCount() == 1U);

    // Second independent HttpClient shares process-wide CURLSH and tears down
    // cleanly without affecting the first client.
    {
      auto c2 = HttpClient::CreateUntraced(loop);
      const auto resp = RunBufferedHttpSync(
          loop, c2, {.method = "GET", .url = srv.BaseUrl() + "/client2"});
      REQUIRE(resp.has_value());
      CHECK(resp->http_status == 200);
      CHECK(resp->body == "ok-6");
    }
    const auto after = RunBufferedHttpSync(
        loop, c1, {.method = "GET", .url = srv.BaseUrl() + "/after"});
    REQUIRE(after.has_value());
    CHECK(after->http_status == 200);
    CHECK(after->body == "ok-7");
  }

  SUBCASE("large POST suppresses Expect: 100-continue by default") {
    EventLoop loop;
    std::string captured_headers;
    LoopbackHttpServer srv{
        loop, [&](std::string_view raw_req) {
          const auto end = raw_req.find("\r\n\r\n");
          captured_headers.assign(raw_req.substr(
              0, end == std::string_view::npos ? raw_req.size() : end));
          return HttpResponseScript{.chunks = {"ok"}};
        }};
    REQUIRE(srv.ok());

    auto cli = HttpClient::CreateUntraced(loop);
    const std::string large_body(4096U, 'x');
    const auto resp =
        RunBufferedHttpSync(loop, cli,
                            {.method = "POST",
                             .url = srv.BaseUrl() + "/v1/messages",
                             .headers = {{"Content-Type", "application/json"}},
                             .body = large_body});
    REQUIRE(resp.has_value());
    CHECK(resp->http_status == 200);
    CHECK(captured_headers.find("Expect:") == std::string::npos);
    CHECK(captured_headers.find("expect:") == std::string::npos);
  }
}
