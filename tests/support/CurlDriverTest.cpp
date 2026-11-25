#include <doctest/doctest.h>

#include "pike/support/HttpClient.hpp"

#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "LoopbackHttpServer.hpp"

namespace {

using namespace std::chrono_literals;
using pike::EventLoop;
using pike::HttpClient;
using pike::HttpHeader;
using pike::HttpRequest;
using pike::HttpTransferResult;
using pike::OpId;
using pike::testing::HttpResponseScript;
using pike::testing::LoopbackHttpServer;

struct TransferLog {
  long status{0};
  std::vector<HttpHeader> headers{};
  std::vector<std::string> chunks{};
  bool completed{false};
  OpId completed_op{0};
  HttpTransferResult outcome{};
};

HttpClient::Handlers LoggingHandlers(TransferLog& log) {
  return HttpClient::Handlers{
      .on_headers =
          [&log](long status, std::span<const HttpHeader> headers) {
            log.status = status;
            log.headers.assign(headers.begin(), headers.end());
          },
      .on_body =
          [&log](std::string_view chunk) { log.chunks.emplace_back(chunk); },
      .on_complete =
          [&log](OpId op, const HttpTransferResult& result) {
            log.completed = true;
            log.completed_op = op;
            log.outcome = result;
          },
  };
}

std::string JoinChunks(const std::vector<std::string>& chunks) {
  std::string out;
  for (const std::string& chunk : chunks) {
    out += chunk;
  }
  return out;
}

// Pumps the reactor until `predicate` holds or `budget` elapses. The peer's
// observation of a locally-closed socket is kernel-scheduled: loopback FIN
// delivery can lag a fixed sleep when the host is loaded, so teardown
// assertions must wait for the observable state (still bounded) instead of
// assuming one fixed-duration pump is enough. That scheduling race, not the
// driver, is what intermittently left ConnectionCount at 1.
template <typename Predicate>
bool PumpUntil(EventLoop& loop, Predicate predicate,
               std::chrono::milliseconds budget) {
  const EventLoop::Deadline deadline = EventLoop::Now() + budget;
  while (!predicate()) {
    if (EventLoop::Now() >= deadline) {
      break;
    }
    const OpId tick = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(5ms, [tick, &loop] { loop.Complete(tick); });
    if (!loop.RunUntil(tick, deadline).has_value()) {
      break;
    }
  }
  return predicate();
}

}  // namespace

TEST_CASE(
    "CurlDriver streams response headers and body incrementally over the "
    "reactor") {
  EventLoop loop;
  const auto main_thread = std::this_thread::get_id();
  std::thread::id callback_thread{};
  std::string seen_request;
  LoopbackHttpServer server{
      loop, [&](std::string_view request) {
        seen_request.assign(request.data(), request.size());
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"}};
        script.chunks = {"data: one\r\n\r\n", "data: two\r\n\r\n",
                         "data: three\r\n\r\n"};
        script.chunk_delays_ms = {0, 20, 20};
        return script;
      }};
  REQUIRE(server.ok());
  HttpClient driver = HttpClient::CreateUntraced(loop);

  TransferLog log;
  HttpClient::Handlers handlers = LoggingHandlers(log);
  handlers.on_body = [&log, &callback_thread](std::string_view chunk) {
    callback_thread = std::this_thread::get_id();
    log.chunks.emplace_back(chunk);
  };

  const auto op = driver.Start(
      HttpRequest{.method = "GET", .url = server.BaseUrl() + "/stream"},
      std::move(handlers));
  REQUIRE(op.has_value());
  REQUIRE(driver.InFlightCount() == 1);

  const pike::Status pump = loop.RunUntil(*op, EventLoop::Now() + 5s);
  REQUIRE(pump.has_value());

  CHECK(seen_request.starts_with("GET /stream HTTP/1.1\r\n"));
  CHECK(log.completed);
  CHECK(log.completed_op == *op);
  CHECK(log.outcome.ok());
  CHECK(log.outcome.http_status == 200);
  CHECK(log.status == 200);
  CHECK(driver.InFlightCount() == 0);

  const auto content_type = std::find_if(
      log.headers.begin(), log.headers.end(),
      [](const HttpHeader& h) { return h.name == "Content-Type"; });
  REQUIRE(content_type != log.headers.end());
  CHECK(content_type->value == "text/event-stream");

  // The scripted 20 ms gaps guarantee the body arrives in >1 chunk.
  REQUIRE(log.chunks.size() >= 2);
  CHECK(JoinChunks(log.chunks) ==
        "data: one\r\n\r\ndata: two\r\n\r\ndata: three\r\n\r\n");
  CHECK(callback_thread == main_thread);
}

TEST_CASE("CurlDriver retains POST body until the transfer completes") {
  EventLoop loop;
  std::string received;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              received.assign(request);
                              return HttpResponseScript{};
                            }};
  REQUIRE(server.ok());
  HttpClient driver = HttpClient::CreateUntraced(loop);
  TransferLog log;
  const std::string body(8192, 'x');
  const auto op = driver.Start(
      HttpRequest{.method = "POST", .url = server.BaseUrl(), .body = body},
      LoggingHandlers(log));
  REQUIRE(op.has_value());
  // Reuse freed heap storage before libcurl sends the request.
  std::vector<std::string> churn(16, std::string(body.size(), 'z'));
  REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());
  CHECK(log.completed);
  CHECK(log.outcome.ok());
  CHECK(received.ends_with(body));
}

TEST_CASE("CurlDriver multiplexes concurrent transfers on one reactor") {
  EventLoop loop;
  std::vector<std::string> arrival;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              const bool is_a = request.starts_with("GET /a ");
                              HttpResponseScript script;
                              script.headers = {{"Content-Type", "text/plain"}};
                              const std::string tag = is_a ? "a" : "b";
                              script.chunks = {tag + "-0", tag + "-1",
                                               tag + "-2"};
                              // a: 0,15,30 ms; b: 5,20,35 ms -> interleaved
                              // arrival order.
                              script.chunk_delays_ms = {is_a ? 0 : 5, 15, 15};
                              return script;
                            }};
  REQUIRE(server.ok());
  HttpClient driver = HttpClient::CreateUntraced(loop);

  TransferLog log_a;
  TransferLog log_b;
  HttpClient::Handlers handlers_a = LoggingHandlers(log_a);
  HttpClient::Handlers handlers_b = LoggingHandlers(log_b);
  handlers_a.on_body = [&arrival, &log_a](std::string_view chunk) {
    arrival.emplace_back(chunk);
    log_a.chunks.emplace_back(chunk);
  };
  handlers_b.on_body = [&arrival, &log_b](std::string_view chunk) {
    arrival.emplace_back(chunk);
    log_b.chunks.emplace_back(chunk);
  };

  const auto op_a =
      driver.Start(HttpRequest{.method = "GET", .url = server.BaseUrl() + "/a"},
                   std::move(handlers_a));
  const auto op_b =
      driver.Start(HttpRequest{.method = "GET", .url = server.BaseUrl() + "/b"},
                   std::move(handlers_b));
  REQUIRE(op_a.has_value());
  REQUIRE(op_b.has_value());
  CHECK(driver.InFlightCount() == 2);

  const pike::Status pump_a = loop.RunUntil(*op_a, EventLoop::Now() + 5s);
  REQUIRE(pump_a.has_value());
  const pike::Status pump_b = loop.RunUntil(*op_b, EventLoop::Now() + 5s);
  REQUIRE(pump_b.has_value());

  CHECK(log_a.outcome.ok());
  CHECK(log_b.outcome.ok());
  CHECK(JoinChunks(log_a.chunks) == "a-0a-1a-2");
  CHECK(JoinChunks(log_b.chunks) == "b-0b-1b-2");
  // One reactor interleaved the two chunked transfers. Assert the property,
  // not a global order: each transfer kept its own chunk order, and the two
  // streams interleaved rather than one draining to completion before the
  // other made progress. The exact global interleaving depends on loopback
  // timing (a-0 at 0 ms vs b-0 at 5 ms) that libcurl's poll cadence cannot
  // guarantee under load (issue #19).
  std::vector<std::string> a_arrival;
  std::vector<std::string> b_arrival;
  for (const std::string& chunk : arrival) {
    (chunk.starts_with("a-") ? a_arrival : b_arrival).push_back(chunk);
  }
  CHECK(a_arrival == std::vector<std::string>{"a-0", "a-1", "a-2"});
  CHECK(b_arrival == std::vector<std::string>{"b-0", "b-1", "b-2"});
  CHECK(arrival !=
        std::vector<std::string>{"a-0", "a-1", "a-2", "b-0", "b-1", "b-2"});
  CHECK(arrival !=
        std::vector<std::string>{"b-0", "b-1", "b-2", "a-0", "a-1", "a-2"});
  CHECK(driver.InFlightCount() == 0);
}

TEST_CASE(
    "CurlDriver reports final headers when the server sends an interim 100 "
    "Continue") {
  EventLoop loop;
  LoopbackHttpServer server{
      loop, [](std::string_view) {
        HttpResponseScript script;
        script.send_100_continue_first = true;
        script.headers = {{"Content-Type", "text/event-stream"}};
        script.chunks = {"data: after-continue\r\n\r\n"};
        return script;
      }};
  REQUIRE(server.ok());
  HttpClient driver = HttpClient::CreateUntraced(loop);

  TransferLog log;
  int header_callbacks = 0;
  HttpClient::Handlers handlers = LoggingHandlers(log);
  handlers.on_headers = [&log, &header_callbacks](
                            long status, std::span<const HttpHeader> headers) {
    ++header_callbacks;
    log.status = status;
    log.headers.assign(headers.begin(), headers.end());
  };

  // A POST body over libcurl's 1 KiB threshold also makes the real client
  // advertise Expect: 100-continue; the scripted interim block exercises the
  // header-callback path either way.
  const auto op = driver.Start(HttpRequest{.method = "POST",
                                           .url = server.BaseUrl(),
                                           .body = std::string(2048, 'q')},
                               std::move(handlers));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());

  REQUIRE(log.completed);
  CHECK(log.outcome.ok());
  CHECK(log.outcome.http_status == 200);
  // The interim 1xx block must not mask the final response: on_headers fires
  // exactly once, with the 200 status and the final header set.
  CHECK(header_callbacks == 1);
  CHECK(log.status == 200);
  const auto content_type = std::find_if(
      log.headers.begin(), log.headers.end(),
      [](const HttpHeader& h) { return h.name == "Content-Type"; });
  REQUIRE(content_type != log.headers.end());
  CHECK(content_type->value == "text/event-stream");
  CHECK(JoinChunks(log.chunks) == "data: after-continue\r\n\r\n");
}

TEST_CASE("CurlDriver per-request timeout aborts promptly and cleans up") {
  EventLoop loop;
  bool handler_called = false;
  LoopbackHttpServer server{
      loop, [&](std::string_view) {
        handler_called = true;
        HttpResponseScript script;
        script.hang = true;  // Accept the request, then stay silent.
        return script;
      }};
  REQUIRE(server.ok());
  HttpClient driver = HttpClient::CreateUntraced(loop);

  TransferLog log;
  const auto start = EventLoop::Now();
  const auto op = driver.Start(HttpRequest{.method = "GET",
                                           .url = server.BaseUrl() + "/hang",
                                           .total_timeout = 80ms},
                               LoggingHandlers(log));
  REQUIRE(op.has_value());

  const pike::Status pump = loop.RunUntil(*op, EventLoop::Now() + 5s);
  const auto elapsed = EventLoop::Now() - start;
  REQUIRE(pump.has_value());
  REQUIRE(log.completed);
  CHECK(log.outcome.error.code == pike::ErrorCode::kTimeout);
  CHECK(elapsed >= 80ms);
  CHECK(elapsed < 2s);  // Prompt abort, well inside the pump deadline.
  CHECK(driver.InFlightCount() == 0);
  CHECK(handler_called);

  // The peer observes the aborted connection close once we pump again, and
  // the driver keeps working afterwards.
  CHECK(PumpUntil(loop, [&] { return server.ConnectionCount() == 0; }, 5s));

  LoopbackHttpServer server2{loop, [](std::string_view) {
                               HttpResponseScript script;
                               script.chunks = {"after-timeout"};
                               return script;
                             }};
  REQUIRE(server2.ok());
  TransferLog second;
  const auto op2 = driver.Start(
      HttpRequest{.method = "GET", .url = server2.BaseUrl() + "/again"},
      LoggingHandlers(second));
  REQUIRE(op2.has_value());
  REQUIRE(loop.RunUntil(*op2, EventLoop::Now() + 5s).has_value());
  CHECK(second.outcome.ok());
  CHECK(JoinChunks(second.chunks) == "after-timeout");
}

TEST_CASE(
    "CurlDriver destruction delivers on_complete exactly once for every "
    "in-flight transfer") {
  EventLoop loop;
  LoopbackHttpServer server{
      loop, [](std::string_view) {
        HttpResponseScript script;
        script.hang =
            true;  // Accept, then stay silent: transfers never finish.
        return script;
      }};
  REQUIRE(server.ok());

  TransferLog log_a;
  TransferLog log_b;
  int completions = 0;
  OpId op_a = 0;
  OpId op_b = 0;
  {
    HttpClient driver = HttpClient::CreateUntraced(loop);
    HttpClient::Handlers handlers_a = LoggingHandlers(log_a);
    HttpClient::Handlers handlers_b = LoggingHandlers(log_b);
    handlers_a.on_complete = [&log_a, &completions](
                                 OpId op, const HttpTransferResult& result) {
      ++completions;
      log_a.completed = true;
      log_a.completed_op = op;
      log_a.outcome = result;
    };
    handlers_b.on_complete = [&log_b, &completions](
                                 OpId op, const HttpTransferResult& result) {
      ++completions;
      log_b.completed = true;
      log_b.completed_op = op;
      log_b.outcome = result;
    };
    const auto started_a = driver.Start(
        HttpRequest{.method = "GET", .url = server.BaseUrl() + "/a"},
        std::move(handlers_a));
    const auto started_b = driver.Start(
        HttpRequest{.method = "GET", .url = server.BaseUrl() + "/b"},
        std::move(handlers_b));
    REQUIRE(started_a.has_value());
    REQUIRE(started_b.has_value());
    op_a = *started_a;
    op_b = *started_b;

    // Let both connections establish so the transfers are genuinely in
    // flight, then destroy the driver before any terminal outcome.
    const pike::OpId warmup = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(50ms, [&] { loop.Complete(warmup); });
    REQUIRE(loop.RunUntil(warmup, EventLoop::Now() + 5s).has_value());
    CHECK(!log_a.completed);
    CHECK(!log_b.completed);
    CHECK(driver.InFlightCount() == 2);
  }  // <- destruction must resolve both transfers

  // The documented contract holds: on_complete fired exactly once per
  // started transfer, with kCancelled as the terminal outcome.
  CHECK(completions == 2);
  CHECK(log_a.completed);
  CHECK(log_a.completed_op == op_a);
  CHECK(log_a.outcome.error.code == pike::ErrorCode::kCancelled);
  CHECK(log_b.completed);
  CHECK(log_b.completed_op == op_b);
  CHECK(log_b.outcome.error.code == pike::ErrorCode::kCancelled);

  // The RunUntil pumps were released: both ops already complete.
  REQUIRE(loop.RunUntil(op_a, EventLoop::Now() + 1s).has_value());
  REQUIRE(loop.RunUntil(op_b, EventLoop::Now() + 1s).has_value());
}

TEST_CASE("CurlDriver explicit cancellation aborts an in-flight transfer") {
  EventLoop loop;
  LoopbackHttpServer server{
      loop, [](std::string_view) {
        HttpResponseScript script;
        script.headers = {{"Content-Type", "text/event-stream"}};
        for (int i = 0; i < 100; ++i) {
          script.chunks.push_back("data: drip\r\n\r\n");
          script.chunk_delays_ms.push_back(25);
        }
        return script;
      }};
  REQUIRE(server.ok());
  HttpClient driver = HttpClient::CreateUntraced(loop);

  TransferLog log;
  const auto op = driver.Start(
      HttpRequest{.method = "GET", .url = server.BaseUrl() + "/drip"},
      LoggingHandlers(log));
  REQUIRE(op.has_value());

  // Cancel from a reactor timer (outside the transfer's own callbacks).
  const OpId cancel_op = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(60ms, [&] {
    CHECK(driver.Cancel(*op));
    loop.Complete(cancel_op);
  });
  REQUIRE(loop.RunUntil(cancel_op, EventLoop::Now() + 5s).has_value());
  REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());

  REQUIRE(log.completed);
  CHECK(log.outcome.error.code == pike::ErrorCode::kCancelled);
  CHECK(log.outcome.bytes_received > 0);  // Some drips arrived first.
  CHECK(log.chunks.size() < 100);         // The stream did not complete.
  CHECK(driver.InFlightCount() == 0);

  // A duplicate cancel reports false: the transfer is already gone.
  CHECK(!driver.Cancel(*op));

  CHECK(PumpUntil(loop, [&] { return server.ConnectionCount() == 0; }, 5s));
}

TEST_CASE(
    "LoopbackHttpServer waits for split HTTP requests without prematurely "
    "closing") {
  EventLoop loop;
  std::string seen_request;
  LoopbackHttpServer server{loop, [&](std::string_view request) {
                              seen_request.assign(request.data(),
                                                  request.size());
                              HttpResponseScript script;
                              script.chunks = {"split-ok"};
                              return script;
                            }};
  REQUIRE(server.ok());

  const int client_fd =
      ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  REQUIRE(client_fd >= 0);

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(server.port());
  const int rc =
      ::connect(client_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  REQUIRE((rc == 0 || errno == EINPROGRESS));

  std::string response;
  const OpId done = loop.CreateOp();
  REQUIRE(loop.RegisterFd(
                  client_fd, EPOLLIN,
                  [&](std::uint32_t) {
                    char buf[1024];
                    while (true) {
                      const ssize_t n = ::recv(client_fd, buf, sizeof(buf), 0);
                      if (n > 0) {
                        response.append(buf, static_cast<std::size_t>(n));
                        continue;
                      }
                      if (n == 0) {
                        loop.Complete(done);
                      }
                      break;
                    }
                  })
              .has_value());

  // Send only the request-line prefix first; the server must not close the
  // socket before the terminating CRLFCRLF arrives.
  const std::string_view part1 = "GET /stream ";
  const std::string_view part2 = "HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
  REQUIRE(::send(client_fd, part1.data(), part1.size(), MSG_NOSIGNAL) ==
          static_cast<ssize_t>(part1.size()));

  const OpId pause = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(15ms, [&] { loop.Complete(pause); });
  REQUIRE(loop.RunUntil(pause, EventLoop::Now() + 2s).has_value());
  CHECK(!loop.IsComplete(done));
  CHECK(seen_request.empty());

  REQUIRE(::send(client_fd, part2.data(), part2.size(), MSG_NOSIGNAL) ==
          static_cast<ssize_t>(part2.size()));
  REQUIRE(loop.RunUntil(done, EventLoop::Now() + 2s).has_value());

  (void)loop.RemoveFd(client_fd);
  ::close(client_fd);

  CHECK(seen_request.starts_with("GET /stream HTTP/1.1\r\n"));
  CHECK(response.find("split-ok") != std::string::npos);
}

TEST_CASE("CurlDriver aborts cleanly when response headers exceed 64 KiB") {
  EventLoop loop;
  LoopbackHttpServer server{loop, [](std::string_view) {
                              HttpResponseScript script;
                              // 80 headers x 1024 bytes > 64 KiB before the
                              // terminating CRLFCRLF.
                              const std::string val(1024, 'h');
                              for (int i = 0; i < 80; ++i) {
                                script.headers.emplace_back(
                                    "X-Endless-" + std::to_string(i), val);
                              }
                              script.chunks = {"never-delivered"};
                              return script;
                            }};
  REQUIRE(server.ok());

  HttpClient driver = HttpClient::CreateUntraced(loop);
  TransferLog log;
  bool saw_headers = false;
  HttpClient::Handlers handlers = LoggingHandlers(log);
  handlers.on_headers = [&saw_headers](long, std::span<const HttpHeader>) {
    saw_headers = true;
  };

  const auto op = driver.Start(
      HttpRequest{.method = "GET", .url = server.BaseUrl() + "/giant-headers"},
      std::move(handlers));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());

  CHECK(log.completed);
  CHECK_FALSE(saw_headers);
  CHECK(log.chunks.empty());
  REQUIRE_FALSE(log.outcome.ok());
  CHECK(log.outcome.error.code == pike::ErrorCode::kProtocolError);
  CHECK(driver.InFlightCount() == 0);
}
