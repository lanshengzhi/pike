#include "TestUtils.hpp"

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
  (void)loop.ScheduleTimer(base + 30ms, [&fired, done, &loop] {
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
    (void)loop.ScheduleTimer(base + 30ms, [&fired, done, &loop] {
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
    (void)loop.ScheduleTimer(base + 10ms, [&fired, later, &loop] {
      fired.push_back(10);
      CHECK(loop.CancelTimer(later));
    });
    (void)loop.ScheduleTimer(base + 20ms, [&fired, done, &loop] {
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
    const pike::Status reg =
        loop.RegisterFd(pipe.read_fd, EPOLLIN, [&](std::uint32_t events) {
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

  SUBCASE("write readiness dispatches and interest updates take effect") {
    SocketPair socks;
    REQUIRE(socks.a >= 0);
    CHECK(send(socks.b, "pong", 4, MSG_NOSIGNAL) == 4);
    EventLoop loop;
    std::vector<const char*> steps;

    const pike::OpId done = loop.CreateOp();
    const pike::Status reg =
        loop.RegisterFd(socks.a, EPOLLOUT, [&](std::uint32_t events) {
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

  SUBCASE("peer close surfaces EPOLLHUP on the read end") {
    SocketPair socks;
    REQUIRE(socks.a >= 0);
    close(socks.b);
    socks.b = -1;
    EventLoop loop;
    std::uint32_t seen_events = 0;
    bool saw_eof = false;

    const pike::OpId done = loop.CreateOp();
    REQUIRE(loop.RegisterFd(socks.a, EPOLLIN,
                            [&](std::uint32_t events) {
                              seen_events = events;
                              char buf[8];
                              const ssize_t n =
                                  recv(socks.a, buf, sizeof(buf), 0);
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

TEST_CASE("EventLoop reports duplicate and missing descriptor registrations") {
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

TEST_CASE("EventLoop RunUntil is strictly non-reentrant") {
  SUBCASE("re-entrant RunUntil inside an active callback fails closed") {
    Pipe pipe;
    REQUIRE(pipe.read_fd >= 0);
    EventLoop loop;
    std::vector<const char*> steps;
    std::optional<pike::ErrorCode> inner_error;
    const auto base = EventLoop::Now();

    const pike::OpId inner = loop.CreateOp();
    const pike::OpId outer = loop.CreateOp();
    REQUIRE(loop.RegisterFd(pipe.read_fd, EPOLLIN,
                            [&](std::uint32_t) {
                              char buf[8];
                              CHECK(read(pipe.read_fd, buf, sizeof(buf)) == 4);
                              steps.push_back("inner-read");
                              loop.Complete(inner);
                              loop.Complete(outer);
                            })
                .has_value());
    (void)loop.ScheduleTimer(
        base + 25ms, [&] { CHECK(write(pipe.write_fd, "ping", 4) == 4); });
    (void)loop.ScheduleTimer(base + 10ms, [&] {
      steps.push_back("reentrant-attempt");
      const pike::Status pump = loop.RunUntil(inner, base + 5s);
      REQUIRE(!pump.has_value());
      inner_error = pump.error().code;
      steps.push_back("reentrant-rejected");
    });

    const pike::Status st = loop.RunUntil(outer, base + 5s);
    REQUIRE(st.has_value());
    REQUIRE(inner_error.has_value());
    CHECK(*inner_error == pike::ErrorCode::kRecursionLimitExceeded);
    CHECK(steps == std::vector<const char*>{"reentrant-attempt",
                                            "reentrant-rejected",
                                            "inner-read"});
    CHECK(loop.IsComplete(inner));
  }

  SUBCASE("re-entrant RunUntil fails closed even for a pre-completed op") {
    EventLoop loop;
    const auto base = EventLoop::Now();
    const pike::OpId already_done = loop.CreateOp();
    loop.Complete(already_done);
    const pike::OpId outer = loop.CreateOp();
    std::optional<pike::ErrorCode> inner_error;

    (void)loop.ScheduleTimer(base + 5ms, [&] {
      const pike::Status pump = loop.RunUntil(already_done, base + 5s);
      REQUIRE(!pump.has_value());
      inner_error = pump.error().code;
      loop.Complete(outer);
    });

    REQUIRE(loop.RunUntil(outer, base + 5s).has_value());
    REQUIRE(inner_error.has_value());
    CHECK(*inner_error == pike::ErrorCode::kRecursionLimitExceeded);
    // The pre-completed op was not consumed by the rejected re-entrant call.
    CHECK(loop.IsComplete(already_done));
    CHECK(loop.RunUntil(already_done, base + 5s).has_value());
  }

  SUBCASE("sequential top-level RunUntil calls succeed after pump exits") {
    EventLoop loop;
    const auto base = EventLoop::Now();
    const pike::OpId first = loop.CreateOp();
    const pike::OpId second = loop.CreateOp();
    (void)loop.ScheduleTimer(base + 5ms, [&] { loop.Complete(first); });
    REQUIRE(loop.RunUntil(first, base + 5s).has_value());

    (void)loop.ScheduleTimer(base + 10ms, [&] { loop.Complete(second); });
    REQUIRE(loop.RunUntil(second, base + 5s).has_value());
  }
}

TEST_CASE(
    "EventLoop overdue timers remain visible to callbacks for cancellation") {
  EventLoop loop;
  const auto at = EventLoop::Now();
  const auto outer = loop.CreateOp();
  std::vector<int> fired;
  pike::OpId cancelled = 0;

  (void)loop.ScheduleTimer(at, [&] {
    fired.push_back(1);
    CHECK(loop.CancelTimer(cancelled));
  });
  cancelled = loop.ScheduleTimer(at, [&] { fired.push_back(99); });
  (void)loop.ScheduleTimer(at, [&] {
    fired.push_back(2);
    loop.Complete(outer);
  });

  REQUIRE(loop.RunUntil(outer, EventLoop::Now() + 1s).has_value());
  CHECK(fired == std::vector<int>{1, 2});
}

namespace {

// Replaces relative wall-clock millisecond counts (`<digits>ms`) with `<ms>`
// so determinism assertions across separate reactors cannot flake across a
// millisecond boundary.
std::string NormalizePendingDurations(std::string_view dump) {
  std::string out;
  out.reserve(dump.size());
  for (std::size_t i = 0; i < dump.size();) {
    if (dump[i] >= '0' && dump[i] <= '9') {
      std::size_t j = i;
      while (j < dump.size() && dump[j] >= '0' && dump[j] <= '9') {
        ++j;
      }
      if (j + 1 < dump.size() && dump[j] == 'm' && dump[j + 1] == 's') {
        out += "<ms>";
        i = j + 2;
        continue;
      }
    }
    out.push_back(dump[i]);
    ++i;
  }
  return out;
}

}  // namespace

TEST_CASE("EventLoop DescribePending lists exactly the live reactor state") {
  Pipe pipe;
  SocketPair socks;
  REQUIRE(pipe.read_fd >= 0);
  REQUIRE(socks.a >= 0);
  EventLoop loop;
  const auto base = EventLoop::Now();

  // A consumed operation and a fired timer never show up as pending.
  const pike::OpId consumed = loop.CreateOp();
  const auto fired = loop.ScheduleTimer(
      base + 10ms, [&loop, consumed] { loop.Complete(consumed); });
  REQUIRE(loop.RunUntil(consumed, base + 5s).has_value());

  const auto first_op = loop.CreateOp();
  const auto second_op = loop.CreateOp();
  const auto completed = loop.CreateOp();
  loop.Complete(completed);

  const auto later = loop.ScheduleTimer(base + 5s, [] {});
  const auto cancelled = loop.ScheduleTimer(base + 1s, [] {});
  CHECK(loop.CancelTimer(cancelled));
  const auto first_timer = loop.ScheduleTimer(base + 1s, [] {});
  const auto second_timer = loop.ScheduleTimer(base + 1s, [] {});

  auto noop = [](std::uint32_t) {};
  REQUIRE(loop.RegisterFd(pipe.read_fd, EPOLLIN, noop).has_value());
  REQUIRE(loop.RegisterFd(socks.a, EPOLLOUT, noop).has_value());
  REQUIRE(loop.ModifyFd(socks.a, EPOLLIN | EPOLLOUT).has_value());

  const std::string dump = loop.DescribePending();
  CHECK(dump.find("2 pending ops, 3 timers, 2 watched fds") !=
        std::string::npos);
  CHECK(dump.find("pending ops (2): " + std::to_string(first_op) + " " +
                  std::to_string(second_op)) != std::string::npos);
  CHECK(dump.find("timer " + std::to_string(fired) + ":") == std::string::npos);
  CHECK(dump.find("timer " + std::to_string(cancelled) + ":") ==
        std::string::npos);
  CHECK(dump.find("timers (3): next deadline due in ") != std::string::npos);
  const auto first_pos =
      dump.find("timer " + std::to_string(first_timer) + ": due in ");
  const auto second_pos =
      dump.find("timer " + std::to_string(second_timer) + ": due in ");
  const auto later_pos =
      dump.find("timer " + std::to_string(later) + ": due in ");
  REQUIRE(first_pos != std::string::npos);
  REQUIRE(second_pos != std::string::npos);
  REQUIRE(later_pos != std::string::npos);
  CHECK(dump.find("overdue") == std::string::npos);
  // Equal deadlines list in schedule order.
  CHECK(first_pos < second_pos);
  CHECK(second_pos < later_pos);
  const auto pipe_pos =
      dump.find("fd " + std::to_string(pipe.read_fd) + ": EPOLLIN");
  const auto sock_pos =
      dump.find("fd " + std::to_string(socks.a) + ": EPOLLIN|EPOLLOUT");
  REQUIRE(pipe_pos != std::string::npos);
  REQUIRE(sock_pos != std::string::npos);
  CHECK((pipe.read_fd < socks.a) == (pipe_pos < sock_pos));
}

TEST_CASE(
    "EventLoop DescribePending reports identical reactor state "
    "deterministically") {
  Pipe pipe;
  SocketPair socks;
  REQUIRE(pipe.read_fd >= 0);
  REQUIRE(socks.a >= 0);

  SUBCASE("reactors without timers render byte-identically") {
    const auto build = [&] {
      EventLoop loop;
      const auto first_op = loop.CreateOp();
      const auto second_op = loop.CreateOp();
      const auto done = loop.CreateOp();
      loop.Complete(done);
      auto noop = [](std::uint32_t) {};
      REQUIRE(loop.RegisterFd(pipe.read_fd, EPOLLIN, noop).has_value());
      REQUIRE(loop.RegisterFd(socks.a, EPOLLIN | EPOLLOUT, noop).has_value());
      const std::string dump = loop.DescribePending();
      CHECK(dump.find("pending ops (2): " + std::to_string(first_op) + " " +
                      std::to_string(second_op)) != std::string::npos);
      return dump;
    };

    const std::string first = build();
    const std::string second = build();
    CHECK(first == second);
    CHECK(first.find("2 pending ops, 0 timers, 2 watched fds") !=
          std::string::npos);
  }

  SUBCASE("reactors with overdue and future timers render deterministically") {
    const auto build = [&] {
      EventLoop loop;
      const auto base = EventLoop::Now();
      const auto first_op = loop.CreateOp();
      const auto second_op = loop.CreateOp();
      const auto done = loop.CreateOp();
      loop.Complete(done);
      const auto first_timer = loop.ScheduleTimer(base - 500ms, [] {});
      const auto second_timer = loop.ScheduleTimer(base - 500ms, [] {});
      const auto later = loop.ScheduleTimer(base + 250ms, [] {});
      auto noop = [](std::uint32_t) {};
      REQUIRE(loop.RegisterFd(pipe.read_fd, EPOLLIN, noop).has_value());
      REQUIRE(loop.RegisterFd(socks.a, EPOLLIN | EPOLLOUT, noop).has_value());
      auto dump = loop.DescribePending();
      CHECK(dump.find("pending ops (2): " + std::to_string(first_op) + " " +
                      std::to_string(second_op)) != std::string::npos);
      const auto first =
          dump.find("timer " + std::to_string(first_timer) + ": overdue by ");
      const auto second =
          dump.find("timer " + std::to_string(second_timer) + ": overdue by ");
      const auto future =
          dump.find("timer " + std::to_string(later) + ": due in ");
      REQUIRE(first != std::string::npos);
      REQUIRE(second != std::string::npos);
      REQUIRE(future != std::string::npos);
      CHECK(first < second);
      CHECK(second < future);
      return dump;
    };

    const std::string first = build();
    const std::string second = build();
    CHECK(NormalizePendingDurations(first) ==
          NormalizePendingDurations(second));
    CHECK(first.find("2 pending ops, 3 timers, 2 watched fds") !=
          std::string::npos);
    CHECK(first.find("(2 overdue)") != std::string::npos);
  }
}

TEST_CASE("EventLoop DescribePending summarizes an idle reactor") {
  EventLoop loop;
  const std::string dump = loop.DescribePending();
  CHECK(dump.find("0 pending ops") != std::string::npos);
  CHECK(dump.find("0 timers") != std::string::npos);
  CHECK(dump.find("0 watched fds") != std::string::npos);
  CHECK(dump == EventLoop{}.DescribePending());
}

TEST_CASE("EventLoop RunUntil timeout reports pending reactor state") {
  Pipe pipe;
  REQUIRE(pipe.read_fd >= 0);
  EventLoop loop;

  const pike::OpId never = loop.CreateOp();
  const pike::OpId done = loop.CreateOp();
  loop.Complete(done);
  const auto timer = loop.ScheduleTimer(EventLoop::Now() + 5s, [] {});
  auto noop = [](std::uint32_t) {};
  REQUIRE(loop.RegisterFd(pipe.read_fd, EPOLLIN, noop).has_value());

  // Already-expired deadline: the pump times out without waiting.
  const pike::Status st = loop.RunUntil(never, EventLoop::Now() - 1s);
  REQUIRE(!st.has_value());
  CHECK(st.error().code == pike::ErrorCode::kTimeout);
  const std::string& message = st.error().message;
  CHECK(message.find("1 pending ops, 1 timers, 1 watched fds") !=
        std::string::npos);
  CHECK(message.find("pending ops (1): " + std::to_string(never)) !=
        std::string::npos);
  CHECK(message.find("timers (1): next deadline due in ") != std::string::npos);
  CHECK(message.find("timer " + std::to_string(timer) + ": due in ") !=
        std::string::npos);
  CHECK(message.find("fd " + std::to_string(pipe.read_fd) + ": EPOLLIN") !=
        std::string::npos);
}

TEST_CASE("EventLoop retires large bursts and remembers recent completions") {
  EventLoop loop;

  SUBCASE("sequential completions retire operations without a waiter") {
    for (int i = 0; i < 10'000; ++i) {
      const pike::OpId op = loop.CreateOp();
      CHECK(!loop.IsComplete(op));
      loop.Complete(op);
      CHECK(loop.IsComplete(op));
    }
    CHECK(pike::test::IsEventLoopIdle(loop));
  }

  SUBCASE(
      "completing a burst retires the pending set and evicts old completions") {
    const auto last_op = loop.CreateOp();
    loop.Complete(last_op);
    std::vector<pike::OpId> burst;
    burst.reserve(10'000);
    for (int i = 0; i < 10'000; ++i) {
      burst.push_back(loop.CreateOp());
    }
    CHECK_FALSE(pike::test::IsEventLoopIdle(loop));
    for (const pike::OpId op : burst) {
      CHECK_FALSE(loop.IsComplete(op));
      loop.Complete(op);
      CHECK(loop.IsComplete(op));
    }
    CHECK_FALSE(loop.IsComplete(last_op));
    CHECK(loop.IsComplete(burst.back()));
    CHECK(pike::test::IsEventLoopIdle(loop));
  }
}

TEST_CASE(
    "EventLoop can await an operation again after its first wait times out") {
  EventLoop loop;
  const pike::OpId slow_op = loop.CreateOp();
  const pike::Status timed_out = loop.RunUntil(slow_op, EventLoop::Now() - 1ms);
  REQUIRE(!timed_out.has_value());
  CHECK(timed_out.error().code == pike::ErrorCode::kTimeout);
  CHECK(!loop.IsComplete(slow_op));
  (void)loop.ScheduleTimerAfter(0ms, [&] {
    loop.Complete(slow_op);
    CHECK(loop.IsComplete(slow_op));
  });
  REQUIRE(loop.RunUntil(slow_op, EventLoop::Now() + 1s).has_value());
  CHECK_FALSE(loop.IsComplete(slow_op));
  CHECK(pike::test::IsEventLoopIdle(loop));
}
