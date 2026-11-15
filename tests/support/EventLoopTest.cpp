#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <fcntl.h>
#include <string>
#include <thread>
#include <vector>

namespace {

using pike::EventLoop;
using namespace std::chrono_literals;

}  // namespace

TEST_CASE("EventLoop timers fire in deterministic deadline order") {
  EventLoop loop;
  std::vector<int> fired;
  const auto base = EventLoop::Now();

  const pike::OpId done = loop.CreateOp();
  (void)loop.ScheduleTimer(base + 30ms, [&fired] { fired.push_back(30); });
  (void)loop.ScheduleTimer(base + 10ms, [&fired] { fired.push_back(10); });
  (void)loop.ScheduleTimer(base + 20ms, [&fired] { fired.push_back(20); });
  (void)loop.ScheduleTimer(base + 10ms, [&fired] { fired.push_back(11); });
  (void)loop.ScheduleTimer(base + 30ms,
                           [&fired, done, &loop] {
                             fired.push_back(31);
                             loop.Complete(done);
                           });

  const pike::Status st = loop.RunUntil(done, base + 5s);
  REQUIRE(st.has_value());
  CHECK(fired == std::vector<int>{10, 11, 20, 30, 31});
}

TEST_CASE("EventLoop cancelled timers never invoke their callbacks") {
  SUBCASE("cancel before pumping") {
    EventLoop loop;
    std::vector<int> fired;
    const auto base = EventLoop::Now();

    const pike::OpId done = loop.CreateOp();
    const pike::OpId cancelled =
        loop.ScheduleTimer(base + 10ms, [&fired] { fired.push_back(10); });
    CHECK(loop.CancelTimer(cancelled));
    (void)loop.ScheduleTimer(base + 20ms, [&fired] { fired.push_back(20); });
    (void)loop.ScheduleTimer(base + 30ms,
                             [&fired, done, &loop] {
                               fired.push_back(30);
                               loop.Complete(done);
                             });

    const pike::Status st = loop.RunUntil(done, base + 5s);
    REQUIRE(st.has_value());
    CHECK(fired == std::vector<int>{20, 30});
    CHECK(!loop.CancelTimer(cancelled));
  }

  SUBCASE("cancel from inside a running callback") {
    EventLoop loop;
    std::vector<int> fired;
    const auto base = EventLoop::Now();

    const pike::OpId done = loop.CreateOp();
    const pike::OpId later =
        loop.ScheduleTimer(base + 30ms, [&fired] { fired.push_back(30); });
    (void)loop.ScheduleTimer(base + 10ms,
                             [&fired, later, &loop] {
                               fired.push_back(10);
                               CHECK(loop.CancelTimer(later));
                             });
    (void)loop.ScheduleTimer(base + 20ms,
                             [&fired, done, &loop] {
                               fired.push_back(20);
                               loop.Complete(done);
                             });

    const pike::Status st = loop.RunUntil(done, base + 5s);
    REQUIRE(st.has_value());
    CHECK(fired == std::vector<int>{10, 20});
  }
}

namespace {

struct Pipe {
  int read_fd{-1};
  int write_fd{-1};
  Pipe() {
    int fds[2];
    if (pipe2(fds, O_NONBLOCK | O_CLOEXEC) == 0) {
      read_fd = fds[0];
      write_fd = fds[1];
    }
  }
  ~Pipe() {
    if (read_fd >= 0) {
      close(read_fd);
    }
    if (write_fd >= 0) {
      close(write_fd);
    }
  }
  Pipe(const Pipe&) = delete;
  Pipe& operator=(const Pipe&) = delete;
};

struct SocketPair {
  int a{-1};
  int b{-1};
  SocketPair() {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                   fds) == 0) {
      a = fds[0];
      b = fds[1];
    }
  }
  ~SocketPair() {
    if (a >= 0) {
      close(a);
    }
    if (b >= 0) {
      close(b);
    }
  }
  SocketPair(const SocketPair&) = delete;
  SocketPair& operator=(const SocketPair&) = delete;
};

}  // namespace

TEST_CASE("EventLoop fd readiness dispatches without busy-waiting") {
  SUBCASE("pipe read readiness wakes a blocked reactor") {
    Pipe pipe;
    REQUIRE(pipe.read_fd >= 0);
    EventLoop loop;
    const auto main_thread = std::this_thread::get_id();
    std::thread::id callback_thread;
    std::string received;
    const auto base = EventLoop::Now();

    const pike::OpId done = loop.CreateOp();
    const pike::Status reg = loop.RegisterFd(
        pipe.read_fd, EPOLLIN,
        [&](std::uint32_t events) {
          callback_thread = std::this_thread::get_id();
          CHECK((events & EPOLLIN) != 0);
          char buf[16];
          const ssize_t n = read(pipe.read_fd, buf, sizeof(buf));
          REQUIRE(n > 0);
          received.assign(buf, static_cast<std::size_t>(n));
          loop.Complete(done);
        });
    REQUIRE(reg.has_value());
    (void)loop.ScheduleTimer(base + 20ms, [&] {
      const char msg[] = "hello";
      CHECK(write(pipe.write_fd, msg, sizeof(msg) - 1) ==
            static_cast<ssize_t>(sizeof(msg) - 1));
    });

    const pike::Status st = loop.RunUntil(done, base + 5s);
    REQUIRE(st.has_value());
    CHECK(received == "hello");
    CHECK(callback_thread == main_thread);
  }

  SUBCASE("write readiness dispatches and ModifyFd switches interest") {
    SocketPair socks;
    REQUIRE(socks.a >= 0);
    CHECK(send(socks.b, "pong", 4, MSG_NOSIGNAL) == 4);
    EventLoop loop;
    std::vector<const char*> steps;

    const pike::OpId done = loop.CreateOp();
    const pike::Status reg = loop.RegisterFd(
        socks.a, EPOLLOUT,
        [&](std::uint32_t events) {
          if ((events & EPOLLOUT) != 0) {
            CHECK(send(socks.a, "ping", 4, MSG_NOSIGNAL) == 4);
            steps.push_back("wrote-ping");
            REQUIRE(loop.ModifyFd(socks.a, EPOLLIN).has_value());
            return;
          }
          if ((events & EPOLLIN) != 0) {
            char buf[8];
            const ssize_t n = recv(socks.a, buf, sizeof(buf), 0);
            REQUIRE(n == 4);
            CHECK(std::string_view(buf, 4) == "pong");
            steps.push_back("read-pong");
            loop.Complete(done);
          }
        });
    REQUIRE(reg.has_value());

    const pike::Status st = loop.RunUntil(done, EventLoop::Now() + 5s);
    REQUIRE(st.has_value());
    CHECK(steps == std::vector<const char*>{"wrote-ping", "read-pong"});
    char buf[8];
    CHECK(recv(socks.b, buf, sizeof(buf), 0) == 4);
  }

  SUBCASE("registration errors are structured") {
    Pipe pipe;
    REQUIRE(pipe.read_fd >= 0);
    EventLoop loop;
    auto noop = [](std::uint32_t) {};

    REQUIRE(loop.RegisterFd(pipe.read_fd, EPOLLIN, noop).has_value());
    const auto dup = loop.RegisterFd(pipe.read_fd, EPOLLIN, noop);
    REQUIRE(!dup.has_value());
    CHECK(dup.error().code == pike::ErrorCode::kAlreadyExists);

    const auto missing_mod = loop.ModifyFd(pipe.write_fd, EPOLLIN);
    REQUIRE(!missing_mod.has_value());
    CHECK(missing_mod.error().code == pike::ErrorCode::kNotFound);

    REQUIRE(loop.RemoveFd(pipe.read_fd).has_value());
    const auto double_remove = loop.RemoveFd(pipe.read_fd);
    REQUIRE(!double_remove.has_value());
    CHECK(double_remove.error().code == pike::ErrorCode::kNotFound);
  }

  SUBCASE("peer close surfaces EPOLLHUP on the read end") {
    SocketPair socks;
    REQUIRE(socks.a >= 0);
    close(socks.b);
    socks.b = -1;
    EventLoop loop;
    std::uint32_t seen_events = 0;
    bool saw_eof = false;

    const pike::OpId done = loop.CreateOp();
    REQUIRE(loop
                .RegisterFd(socks.a, EPOLLIN,
                            [&](std::uint32_t events) {
                              seen_events = events;
                              char buf[8];
                              const ssize_t n = recv(socks.a, buf, sizeof(buf), 0);
                              saw_eof = (n == 0);
                              loop.Complete(done);
                            })
                .has_value());

    const pike::Status st = loop.RunUntil(done, EventLoop::Now() + 5s);
    REQUIRE(st.has_value());
    CHECK((seen_events & EPOLLHUP) != 0);
    CHECK(saw_eof);
  }
}

TEST_CASE("EventLoop nested RunUntil pumps events inside an active callback") {
  SUBCASE("pump resolves the target operation on the same thread") {
    Pipe pipe;
    REQUIRE(pipe.read_fd >= 0);
    EventLoop loop;
    const auto main_thread = std::this_thread::get_id();
    std::vector<const char*> steps;
    std::thread::id inner_thread;
    const auto base = EventLoop::Now();

    const pike::OpId inner = loop.CreateOp();
    const pike::OpId outer = loop.CreateOp();
    REQUIRE(loop
                .RegisterFd(pipe.read_fd, EPOLLIN,
                            [&](std::uint32_t) {
                              inner_thread = std::this_thread::get_id();
                              char buf[8];
                              CHECK(read(pipe.read_fd, buf, sizeof(buf)) == 4);
                              steps.push_back("inner-read");
                              loop.Complete(inner);
                            })
                .has_value());
    (void)loop.ScheduleTimer(base + 30ms, [&] {
      CHECK(write(pipe.write_fd, "ping", 4) == 4);
    });
    (void)loop.ScheduleTimer(base + 10ms, [&] {
      steps.push_back("outer-enter");
      const pike::Status pump = loop.RunUntil(inner, base + 5s);
      steps.push_back(pump.has_value() ? "outer-exit-ok" : "outer-exit-err");
      loop.Complete(outer);
    });

    const pike::Status st = loop.RunUntil(outer, base + 5s);
    REQUIRE(st.has_value());
    CHECK(steps == std::vector<const char*>{"outer-enter", "inner-read",
                                            "outer-exit-ok"});
    CHECK(inner_thread == main_thread);
  }

  SUBCASE("pump expires with kTimeout when the deadline passes first") {
    EventLoop loop;
    pike::ErrorCode pump_error = pike::ErrorCode::kUnknown;
    const auto base = EventLoop::Now();
    auto elapsed = EventLoop::Clock::duration::zero();

    const pike::OpId never = loop.CreateOp();
    const pike::OpId done = loop.CreateOp();
    (void)loop.ScheduleTimer(base + 10ms, [&] {
      const auto start = EventLoop::Now();
      const pike::Status pump = loop.RunUntil(never, base + 40ms);
      elapsed = EventLoop::Now() - start;
      pump_error = pump.has_value() ? pike::ErrorCode::kUnknown
                                    : pump.error().code;
      loop.Complete(done);
    });

    const pike::Status st = loop.RunUntil(done, base + 5s);
    REQUIRE(st.has_value());
    CHECK(pump_error == pike::ErrorCode::kTimeout);
    CHECK(elapsed >= 25ms);
    CHECK(!loop.IsComplete(never));
  }
}

TEST_CASE("EventLoop overdue timers remain visible to callbacks and nested pumps") {
  EventLoop loop;
  const auto at = EventLoop::Now();
  const auto inner = loop.CreateOp();
  const auto outer = loop.CreateOp();
  std::vector<int> fired;
  pike::OpId cancelled = 0;

  (void)loop.ScheduleTimer(at, [&] {
    fired.push_back(1);
    CHECK(loop.CancelTimer(cancelled));
    CHECK(loop.RunUntil(inner, EventLoop::Now() + 200ms).has_value());
    fired.push_back(3);
    loop.Complete(outer);
  });
  cancelled = loop.ScheduleTimer(at, [&] { fired.push_back(99); });
  (void)loop.ScheduleTimer(at, [&] {
    fired.push_back(2);
    loop.Complete(inner);
  });

  REQUIRE(loop.RunUntil(outer, EventLoop::Now() + 1s).has_value());
  CHECK(fired == std::vector<int>{1, 2, 3});
}

TEST_CASE("EventLoop nested pump exceeds maximum recursion depth") {
  EventLoop loop;
  const auto base = EventLoop::Now();
  std::optional<pike::ErrorCode> depth_error;
  std::uint32_t ok_pumps = 0;

  std::vector<pike::OpId> ops(EventLoop::kMaxPumpDepth + 1);
  for (pike::OpId& op : ops) {
    op = loop.CreateOp();
  }
  for (std::uint32_t k = 0; k < EventLoop::kMaxPumpDepth; ++k) {
    (void)loop.ScheduleTimer(base + std::chrono::milliseconds(2 * (k + 1)),
                             [&, k] {
                               const pike::Status pump =
                                   loop.RunUntil(ops[k + 1], base + 30s);
                               if (pump.has_value()) {
                                 ++ok_pumps;
                               } else if (!depth_error.has_value()) {
                                 depth_error = pump.error().code;
                               }
                               loop.Complete(ops[k]);
                             });
  }

  const pike::Status st = loop.RunUntil(ops[0], base + 30s);
  REQUIRE(st.has_value());
  REQUIRE(depth_error.has_value());
  CHECK(*depth_error == pike::ErrorCode::kRecursionLimitExceeded);
  CHECK(ok_pumps == EventLoop::kMaxPumpDepth - 1);
}
