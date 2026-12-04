#include "LoopbackHttpServer.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/support/HttpClient.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

struct Log {
  long status{0};
  std::vector<HttpHeader> headers{};
  std::vector<std::string> chunks{};
  bool done{false};
  OpId op{0};
  HttpTransferResult res{};
  std::string Joined() const {
    std::string out;
    for (const auto& c : chunks) out += c;
    return out;
  }
};

HttpClient::Handlers HandlersFor(Log& log) {
  return {.on_headers =
              [&log](long st, std::span<const HttpHeader> hs) {
                log.status = st;
                log.headers.assign(hs.begin(), hs.end());
              },
          .on_body = [&](std::string_view c) { log.chunks.emplace_back(c); },
          .on_complete =
              [&log](OpId op, const HttpTransferResult& r) {
                log.done = true;
                log.op = op;
                log.res = r;
              }};
}

}  // namespace

TEST_CASE("HttpClient: streaming, POST body, multiplexing, and 100-Continue") {
  EventLoop loop;

  SUBCASE("streams incremental headers/body on reactor and retains POST body") {
    const auto main_tid = std::this_thread::get_id();
    std::thread::id cb_tid{};
    std::string seen;
    LoopbackHttpServer srv{
        loop, [&](std::string_view req) {
          seen.assign(req);
          if (req.starts_with("POST ")) return HttpResponseScript{};
          return HttpResponseScript{
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks = {"data: one\r\n\r\n", "data: two\r\n\r\n",
                         "data: three\r\n\r\n"},
              .chunk_delays_ms = {0, 20, 20}};
        }};
    REQUIRE(srv.ok());
    HttpClient drv = HttpClient::CreateUntraced(loop);

    Log log;
    auto h = HandlersFor(log);
    h.on_body = [&](std::string_view c) {
      cb_tid = std::this_thread::get_id();
      log.chunks.emplace_back(c);
    };
    const auto op = drv.Start(
        {.method = "GET", .url = srv.BaseUrl() + "/stream"}, std::move(h));
    REQUIRE(op.has_value());
    REQUIRE(drv.InFlightCount() == 1);
    REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());
    CHECK(seen.starts_with("GET /stream HTTP/1.1\r\n"));
    CHECK(log.done);
    CHECK(log.op == *op);
    CHECK(log.res.ok());
    CHECK(log.res.http_status == 200);
    CHECK(log.status == 200);
    CHECK(drv.InFlightCount() == 0);
    CHECK(FindHttpHeader(log.headers, "Content-Type") == "text/event-stream");
    REQUIRE(log.chunks.size() >= 2);
    CHECK(log.Joined() ==
          "data: one\r\n\r\ndata: two\r\n\r\ndata: three\r\n\r\n");
    CHECK(cb_tid == main_tid);

    Log plog;
    const std::string body(8192, 'x');
    const auto pop =
        drv.Start({.method = "POST", .url = srv.BaseUrl(), .body = body},
                  HandlersFor(plog));
    REQUIRE(pop.has_value());
    std::vector<std::string> churn(16, std::string(body.size(), 'z'));
    REQUIRE(loop.RunUntil(*pop, EventLoop::Now() + 5s).has_value());
    CHECK(plog.done);
    CHECK(plog.res.ok());
    CHECK(seen.ends_with(body));
  }

  SUBCASE("multiplexes concurrent transfers and skips interim 100-Continue") {
    std::vector<std::string> arrival;
    LoopbackHttpServer srv{loop, [&](std::string_view req) {
                             const bool a = req.starts_with("GET /a ");
                             const std::string t = a ? "a" : "b";
                             return HttpResponseScript{
                                 .headers = {{"Content-Type", "text/plain"}},
                                 .chunks = {t + "-0", t + "-1", t + "-2"},
                                 .chunk_delays_ms = {a ? 0 : 5, 15, 15}};
                           }};
    REQUIRE(srv.ok());
    HttpClient drv = HttpClient::CreateUntraced(loop);
    Log la, lb;
    auto ha = HandlersFor(la), hb = HandlersFor(lb);
    ha.on_body = [&](std::string_view c) {
      arrival.emplace_back(c);
      la.chunks.emplace_back(c);
    };
    hb.on_body = [&](std::string_view c) {
      arrival.emplace_back(c);
      lb.chunks.emplace_back(c);
    };
    const auto oa = drv.Start({.method = "GET", .url = srv.BaseUrl() + "/a"},
                              std::move(ha));
    const auto ob = drv.Start({.method = "GET", .url = srv.BaseUrl() + "/b"},
                              std::move(hb));
    REQUIRE(oa.has_value());
    REQUIRE(ob.has_value());
    CHECK(drv.InFlightCount() == 2);
    REQUIRE(loop.RunUntil(*oa, EventLoop::Now() + 5s).has_value());
    REQUIRE(loop.RunUntil(*ob, EventLoop::Now() + 5s).has_value());
    CHECK(la.res.ok());
    CHECK(lb.res.ok());
    CHECK(la.Joined() == "a-0a-1a-2");
    CHECK(lb.Joined() == "b-0b-1b-2");
    std::vector<std::string> aa, ba;
    for (const auto& c : arrival) (c.starts_with("a-") ? aa : ba).push_back(c);
    CHECK(aa == std::vector<std::string>{"a-0", "a-1", "a-2"});
    CHECK(ba == std::vector<std::string>{"b-0", "b-1", "b-2"});
    CHECK(arrival !=
          std::vector<std::string>{"a-0", "a-1", "a-2", "b-0", "b-1", "b-2"});
    CHECK(arrival !=
          std::vector<std::string>{"b-0", "b-1", "b-2", "a-0", "a-1", "a-2"});
    CHECK(drv.InFlightCount() == 0);

    LoopbackHttpServer c100{
        loop, [](std::string_view) {
          return HttpResponseScript{
              .headers = {{"Content-Type", "text/event-stream"}},
              .chunks = {"data: after-continue\r\n\r\n"},
              .send_100_continue_first = true};
        }};
    REQUIRE(c100.ok());
    Log l100;
    int hcb = 0;
    auto h100 = HandlersFor(l100);
    h100.on_headers = [&](long st, std::span<const HttpHeader> hs) {
      ++hcb;
      l100.status = st;
      l100.headers.assign(hs.begin(), hs.end());
    };
    const auto o100 = drv.Start({.method = "POST",
                                 .url = c100.BaseUrl(),
                                 .body = std::string(2048, 'q')},
                                std::move(h100));
    REQUIRE(o100.has_value());
    REQUIRE(loop.RunUntil(*o100, EventLoop::Now() + 5s).has_value());
    REQUIRE(l100.done);
    CHECK(l100.res.ok());
    CHECK(l100.res.http_status == 200);
    CHECK(hcb == 1);
    CHECK(l100.status == 200);
    CHECK(FindHttpHeader(l100.headers, "Content-Type") == "text/event-stream");
    CHECK(l100.Joined() == "data: after-continue\r\n\r\n");
  }
}

TEST_CASE("HttpClient: timeout, cancel, destruction, and 64 KiB header cap") {
  EventLoop loop;

  SUBCASE("timeout aborts cleanly and driver keeps working; dtor cancels all") {
    bool called = false;
    LoopbackHttpServer hang{loop, [&](std::string_view) {
                              called = true;
                              return HttpResponseScript{.hang = true};
                            }};
    REQUIRE(hang.ok());
    HttpClient drv = HttpClient::CreateUntraced(loop);
    Log log;
    const auto t0 = EventLoop::Now();
    const auto op = drv.Start({.method = "GET",
                               .url = hang.BaseUrl() + "/hang",
                               .total_timeout = 80ms},
                              HandlersFor(log));
    REQUIRE(op.has_value());
    REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());
    const auto el = EventLoop::Now() - t0;
    REQUIRE(log.done);
    CHECK(log.res.error.code == ErrorCode::kTimeout);
    CHECK(el >= 80ms);
    CHECK(el < 2s);
    CHECK(drv.InFlightCount() == 0);
    CHECK(called);
    CHECK(PumpUntil(loop, [&] { return hang.ConnectionCount() == 0; }, 5s));

    LoopbackHttpServer ok_srv{
        loop, [](std::string_view) {
          return HttpResponseScript{.chunks = {"after-timeout"}};
        }};
    REQUIRE(ok_srv.ok());
    Log l2;
    const auto op2 = drv.Start(
        {.method = "GET", .url = ok_srv.BaseUrl() + "/again"}, HandlersFor(l2));
    REQUIRE(op2.has_value());
    REQUIRE(loop.RunUntil(*op2, EventLoop::Now() + 5s).has_value());
    CHECK(l2.res.ok());
    CHECK(l2.Joined() == "after-timeout");

    Log da, db;
    int comps = 0;
    OpId oa = 0, ob = 0;
    {
      HttpClient d2 = HttpClient::CreateUntraced(loop);
      auto mk = [&](Log& l) {
        auto h = HandlersFor(l);
        h.on_complete = [&](OpId o, const HttpTransferResult& r) {
          ++comps;
          l.done = true;
          l.op = o;
          l.res = r;
        };
        return h;
      };
      const auto sa =
          d2.Start({.method = "GET", .url = hang.BaseUrl() + "/a"}, mk(da));
      const auto sb =
          d2.Start({.method = "GET", .url = hang.BaseUrl() + "/b"}, mk(db));
      REQUIRE(sa.has_value());
      REQUIRE(sb.has_value());
      oa = *sa;
      ob = *sb;
      REQUIRE(PumpLoopFor(loop, 50ms).has_value());
      CHECK(!da.done);
      CHECK(!db.done);
      CHECK(d2.InFlightCount() == 2);
    }
    CHECK(comps == 2);
    CHECK(da.done);
    CHECK(da.op == oa);
    CHECK(da.res.error.code == ErrorCode::kCancelled);
    CHECK(db.done);
    CHECK(db.op == ob);
    CHECK(db.res.error.code == ErrorCode::kCancelled);
    REQUIRE(loop.RunUntil(oa, EventLoop::Now() + 1s).has_value());
    REQUIRE(loop.RunUntil(ob, EventLoop::Now() + 1s).has_value());
  }

  SUBCASE("explicit cancel aborts drip stream; >64 KiB headers fail protocol") {
    LoopbackHttpServer drip{
        loop, [](std::string_view) {
          HttpResponseScript s{
              .headers = {{"Content-Type", "text/event-stream"}}};
          for (int i = 0; i < 100; ++i) {
            s.chunks.push_back("data: drip\r\n\r\n");
            s.chunk_delays_ms.push_back(25);
          }
          return s;
        }};
    REQUIRE(drip.ok());
    HttpClient drv = HttpClient::CreateUntraced(loop);
    Log log;
    const auto op = drv.Start(
        {.method = "GET", .url = drip.BaseUrl() + "/drip"}, HandlersFor(log));
    REQUIRE(op.has_value());
    const OpId cop = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(60ms, [&] {
      CHECK(drv.Cancel(*op));
      loop.Complete(cop);
    });
    REQUIRE(loop.RunUntil(cop, EventLoop::Now() + 5s).has_value());
    REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());
    REQUIRE(log.done);
    CHECK(log.res.error.code == ErrorCode::kCancelled);
    CHECK(log.res.bytes_received > 0);
    CHECK(log.chunks.size() < 100);
    CHECK(drv.InFlightCount() == 0);
    CHECK(!drv.Cancel(*op));
    CHECK(PumpUntil(loop, [&] { return drip.ConnectionCount() == 0; }, 5s));

    LoopbackHttpServer giant{
        loop, [](std::string_view) {
          HttpResponseScript s{.chunks = {"never-delivered"}};
          const std::string val(1024, 'h');
          for (int i = 0; i < 80; ++i)
            s.headers.emplace_back("X-Endless-" + std::to_string(i), val);
          return s;
        }};
    REQUIRE(giant.ok());
    Log gl;
    bool saw_h = false;
    auto gh = HandlersFor(gl);
    gh.on_headers = [&](long, std::span<const HttpHeader>) { saw_h = true; };
    const auto gop = drv.Start(
        {.method = "GET", .url = giant.BaseUrl() + "/giant"}, std::move(gh));
    REQUIRE(gop.has_value());
    REQUIRE(loop.RunUntil(*gop, EventLoop::Now() + 5s).has_value());
    CHECK(gl.done);
    CHECK_FALSE(saw_h);
    CHECK(gl.chunks.empty());
    REQUIRE_FALSE(gl.res.ok());
    CHECK(gl.res.error.code == ErrorCode::kProtocolError);
    CHECK(drv.InFlightCount() == 0);
  }
}
