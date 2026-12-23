#include "JsonTestHelpers.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/UniqueFd.hpp"

#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <memory>
#include <fcntl.h>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;

struct FdPair {
  UniqueFd a{}, b{};
  static FdPair Pipe() {
    int f[2] = {-1, -1};
    REQUIRE(::pipe2(f, O_NONBLOCK | O_CLOEXEC) == 0);
    return {UniqueFd{f[0]}, UniqueFd{f[1]}};
  }
  static FdPair Sock() {
    int f[2] = {-1, -1};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0,
                         f) == 0);
    return {UniqueFd{f[0]}, UniqueFd{f[1]}};
  }
};

std::string NormMs(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size();) {
    if (s[i] >= '0' && s[i] <= '9') {
      std::size_t j = i;
      while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j;
      if (j + 1 < s.size() && s[j] == 'm' && s[j + 1] == 's') {
        out += "<ms>";
        i = j + 2;
        continue;
      }
    }
    out.push_back(s[i++]);
  }
  return out;
}

}  // namespace

TEST_CASE("EventLoop: timers, fd readiness, errors, and non-reentrancy") {
  SUBCASE("timer ordering, cancellation, and overdue visibility") {
    EventLoop loop;
    std::vector<int> fired;
    const auto base = EventLoop::Now();
    const OpId done = loop.CreateOp();
    (void)loop.ScheduleTimer(base + 30ms, [&] { fired.push_back(30); });
    (void)loop.ScheduleTimer(base + 10ms, [&] { fired.push_back(10); });
    (void)loop.ScheduleTimer(base + 20ms, [&] { fired.push_back(20); });
    (void)loop.ScheduleTimer(base + 10ms, [&] { fired.push_back(11); });
    (void)loop.ScheduleTimer(base + 30ms, [&] {
      fired.push_back(31);
      loop.Complete(done);
    });
    REQUIRE(loop.RunUntil(done, base + 5s).has_value());
    CHECK(fired == std::vector<int>{10, 11, 20, 30, 31});

    fired.clear();
    const OpId d2 = loop.CreateOp();
    const OpId can =
        loop.ScheduleTimer(base + 10ms, [&] { fired.push_back(10); });
    CHECK(loop.CancelTimer(can));
    (void)loop.ScheduleTimer(base + 20ms, [&] { fired.push_back(20); });
    (void)loop.ScheduleTimer(base + 30ms, [&] {
      fired.push_back(30);
      loop.Complete(d2);
    });
    REQUIRE(loop.RunUntil(d2, base + 5s).has_value());
    CHECK(fired == std::vector<int>{20, 30});
    CHECK(!loop.CancelTimer(can));

    fired.clear();
    const OpId d3 = loop.CreateOp();
    const OpId later =
        loop.ScheduleTimer(base + 50ms, [&] { fired.push_back(30); });
    (void)loop.ScheduleTimer(base + 10ms, [&] {
      fired.push_back(10);
      CHECK(loop.CancelTimer(later));
    });
    (void)loop.ScheduleTimer(base + 20ms, [&] {
      fired.push_back(20);
      loop.Complete(d3);
    });
    REQUIRE(loop.RunUntil(d3, base + 5s).has_value());
    CHECK(fired == std::vector<int>{10, 20});

    fired.clear();
    const auto at = EventLoop::Now();
    const auto d4 = loop.CreateOp();
    OpId ovc = 0;
    (void)loop.ScheduleTimer(at, [&] {
      fired.push_back(1);
      CHECK(loop.CancelTimer(ovc));
    });
    ovc = loop.ScheduleTimer(at, [&] { fired.push_back(99); });
    (void)loop.ScheduleTimer(at, [&] {
      fired.push_back(2);
      loop.Complete(d4);
    });
    REQUIRE(loop.RunUntil(d4, EventLoop::Now() + 1s).has_value());
    CHECK(fired == std::vector<int>{1, 2});
  }

  SUBCASE("fd read/write/HUP readiness and registration error handling") {
    auto p = FdPair::Pipe();
    EventLoop loop;
    const auto main_tid = std::this_thread::get_id();
    std::thread::id cb_tid;
    std::string recv_s;
    const auto base = EventLoop::Now();
    const OpId d1 = loop.CreateOp();
    REQUIRE(loop.RegisterFd(p.a.Get(), EPOLLIN,
                            [&](std::uint32_t ev) {
                              cb_tid = std::this_thread::get_id();
                              CHECK((ev & EPOLLIN) != 0);
                              char b[16];
                              const ssize_t n = ::read(p.a.Get(), b, sizeof(b));
                              REQUIRE(n > 0);
                              recv_s.assign(b, static_cast<std::size_t>(n));
                              loop.Complete(d1);
                            })
                .has_value());
    (void)loop.ScheduleTimer(
        base + 20ms, [&] { CHECK(::write(p.b.Get(), "hello", 5) == 5); });
    REQUIRE(loop.RunUntil(d1, base + 5s).has_value());
    CHECK(recv_s == "hello");
    CHECK(cb_tid == main_tid);

    auto noop = [](std::uint32_t) {};
    CheckErr(loop.RegisterFd(p.a.Get(), EPOLLIN, noop),
             ErrorCode::kAlreadyExists);
    CheckErr(loop.ModifyFd(p.b.Get(), EPOLLIN), ErrorCode::kNotFound);
    REQUIRE(loop.RemoveFd(p.a.Get()).has_value());
    CheckErr(loop.RemoveFd(p.a.Get()), ErrorCode::kNotFound);

    auto s = FdPair::Sock();
    CHECK(::send(s.b.Get(), "pong", 4, MSG_NOSIGNAL) == 4);
    std::vector<const char*> steps;
    const OpId d2 = loop.CreateOp();
    REQUIRE(loop.RegisterFd(
                    s.a.Get(), EPOLLOUT,
                    [&](std::uint32_t ev) {
                      if (ev & EPOLLOUT) {
                        CHECK(::send(s.a.Get(), "ping", 4, MSG_NOSIGNAL) == 4);
                        steps.push_back("wrote-ping");
                        REQUIRE(loop.ModifyFd(s.a.Get(), EPOLLIN).has_value());
                        return;
                      }
                      if (ev & EPOLLIN) {
                        char b[8];
                        REQUIRE(::recv(s.a.Get(), b, sizeof(b), 0) == 4);
                        CHECK(std::string_view(b, 4) == "pong");
                        steps.push_back("read-pong");
                        loop.Complete(d2);
                      }
                    })
                .has_value());
    REQUIRE(loop.RunUntil(d2, EventLoop::Now() + 5s).has_value());
    CHECK(steps == std::vector<const char*>{"wrote-ping", "read-pong"});
    char b[8];
    CHECK(::recv(s.b.Get(), b, sizeof(b), 0) == 4);
    REQUIRE(loop.RemoveFd(s.a.Get()).has_value());

    auto h = FdPair::Sock();
    h.b.Reset();
    std::uint32_t seen_ev = 0;
    bool eof = false;
    const OpId d3 = loop.CreateOp();
    REQUIRE(loop.RegisterFd(h.a.Get(), EPOLLIN,
                            [&](std::uint32_t ev) {
                              seen_ev = ev;
                              char buf[8];
                              eof =
                                  (::recv(h.a.Get(), buf, sizeof(buf), 0) == 0);
                              loop.Complete(d3);
                            })
                .has_value());
    REQUIRE(loop.RunUntil(d3, EventLoop::Now() + 5s).has_value());
    CHECK((seen_ev & EPOLLHUP) != 0);
    CHECK(eof);
  }

  SUBCASE(
      "RunUntil non-reentrancy, sequential calls, and retry after timeout") {
    auto p = FdPair::Pipe();
    EventLoop loop;
    std::vector<const char*> steps;
    std::optional<ErrorCode> err;
    const auto base = EventLoop::Now();
    const OpId inner = loop.CreateOp(), outer = loop.CreateOp();
    REQUIRE(loop.RegisterFd(p.a.Get(), EPOLLIN,
                            [&](std::uint32_t) {
                              char b[8];
                              CHECK(::read(p.a.Get(), b, sizeof(b)) == 4);
                              steps.push_back("inner-read");
                              loop.Complete(inner);
                              loop.Complete(outer);
                            })
                .has_value());
    (void)loop.ScheduleTimer(
        base + 25ms, [&] { CHECK(::write(p.b.Get(), "ping", 4) == 4); });
    (void)loop.ScheduleTimer(base + 10ms, [&] {
      steps.push_back("reentrant-attempt");
      const Status r = loop.RunUntil(inner, base + 5s);
      REQUIRE(!r.has_value());
      err = r.error().code;
      steps.push_back("reentrant-rejected");
    });
    REQUIRE(loop.RunUntil(outer, base + 5s).has_value());
    CHECK(err == ErrorCode::kRecursionLimitExceeded);
    CHECK(steps == std::vector<const char*>{"reentrant-attempt",
                                            "reentrant-rejected",
                                            "inner-read"});
    CHECK(loop.IsComplete(inner));

    const OpId done = loop.CreateOp(), o2 = loop.CreateOp();
    loop.Complete(done);
    err.reset();
    (void)loop.ScheduleTimer(base + 5ms, [&] {
      const Status r = loop.RunUntil(done, base + 5s);
      REQUIRE(!r.has_value());
      err = r.error().code;
      loop.Complete(o2);
    });
    REQUIRE(loop.RunUntil(o2, base + 5s).has_value());
    CHECK(err == ErrorCode::kRecursionLimitExceeded);
    CHECK(loop.IsComplete(done));
    CHECK(loop.RunUntil(done, base + 5s).has_value());

    EventLoop l2;
    const OpId slow = l2.CreateOp();
    CheckErr(l2.RunUntil(slow, EventLoop::Now() - 1ms), ErrorCode::kTimeout);
    CHECK(!l2.IsComplete(slow));
    (void)l2.ScheduleTimerAfter(0ms, [&] {
      l2.Complete(slow);
      CHECK(l2.IsComplete(slow));
    });
    REQUIRE(l2.RunUntil(slow, EventLoop::Now() + 1s).has_value());
    CHECK_FALSE(l2.IsComplete(slow));
    CHECK(IsEventLoopIdle(l2));
  }
}

TEST_CASE(
    "EventLoop: DescribePending, timeout diagnostics, and burst eviction") {
  SUBCASE(
      "DescribePending exact state, determinism, idle, and timeout message") {
    auto p = FdPair::Pipe();
    auto s = FdPair::Sock();
    EventLoop loop;
    const auto base = EventLoop::Now();
    const OpId consumed = loop.CreateOp();
    const auto fired =
        loop.ScheduleTimer(base + 10ms, [&] { loop.Complete(consumed); });
    REQUIRE(loop.RunUntil(consumed, base + 5s).has_value());

    const auto op1 = loop.CreateOp(), op2 = loop.CreateOp(),
               comp = loop.CreateOp();
    loop.Complete(comp);
    const auto later = loop.ScheduleTimer(base + 5s, [] {});
    const auto can = loop.ScheduleTimer(base + 1s, [] {});
    CHECK(loop.CancelTimer(can));
    const auto t1 = loop.ScheduleTimer(base + 1s, [] {}),
               t2 = loop.ScheduleTimer(base + 1s, [] {});
    auto noop = [](std::uint32_t) {};
    REQUIRE(loop.RegisterFd(p.a.Get(), EPOLLIN, noop).has_value());
    REQUIRE(loop.RegisterFd(s.a.Get(), EPOLLOUT, noop).has_value());
    REQUIRE(loop.ModifyFd(s.a.Get(), EPOLLIN | EPOLLOUT).has_value());

    const std::string d = loop.DescribePending();
    CheckHas(d, "2 pending ops, 3 timers, 2 watched fds");
    CheckHas(d, "pending ops (2): " + std::to_string(op1) + " " +
                    std::to_string(op2));
    CheckLacks(d, "timer " + std::to_string(fired) + ":");
    CheckLacks(d, "timer " + std::to_string(can) + ":");
    CheckHas(d, "timers (3): next deadline due in ");
    const auto p1 = d.find("timer " + std::to_string(t1) + ": due in "),
               p2 = d.find("timer " + std::to_string(t2) + ": due in "),
               pl = d.find("timer " + std::to_string(later) + ": due in ");
    REQUIRE(p1 != std::string::npos);
    REQUIRE(p2 != std::string::npos);
    REQUIRE(pl != std::string::npos);
    CheckLacks(d, "overdue");
    CHECK(p1 < p2);
    CHECK(p2 < pl);
    const auto pp = d.find("fd " + std::to_string(p.a.Get()) + ": EPOLLIN"),
               sp = d.find("fd " + std::to_string(s.a.Get()) +
                           ": EPOLLIN|EPOLLOUT");
    REQUIRE(pp != std::string::npos);
    REQUIRE(sp != std::string::npos);
    CHECK((p.a.Get() < s.a.Get()) == (pp < sp));

    auto build = [&](bool with_timers) {
      EventLoop l;
      const auto b = EventLoop::Now();
      const auto a = l.CreateOp(), c = l.CreateOp(), dn = l.CreateOp();
      l.Complete(dn);
      OpId o1 = 0, o2 = 0, fu = 0;
      if (with_timers) {
        o1 = l.ScheduleTimer(b - 500ms, [] {});
        o2 = l.ScheduleTimer(b - 500ms, [] {});
        fu = l.ScheduleTimer(b + 250ms, [] {});
      }
      REQUIRE(l.RegisterFd(p.a.Get(), EPOLLIN, noop).has_value());
      REQUIRE(l.RegisterFd(s.a.Get(), EPOLLIN | EPOLLOUT, noop).has_value());
      auto out = l.DescribePending();
      CheckHas(out, "pending ops (2): " + std::to_string(a) + " " +
                        std::to_string(c));
      if (with_timers) {
        const auto i1 = out.find("timer " + std::to_string(o1) +
                                 ": overdue by "),
                   i2 = out.find("timer " + std::to_string(o2) +
                                 ": overdue by "),
                   i3 = out.find("timer " + std::to_string(fu) + ": due in ");
        REQUIRE(i1 != std::string::npos);
        REQUIRE(i2 != std::string::npos);
        REQUIRE(i3 != std::string::npos);
        CHECK(i1 < i2);
        CHECK(i2 < i3);
      }
      return out;
    };
    const std::string nt1 = build(false), nt2 = build(false);
    CHECK(nt1 == nt2);
    CheckHas(nt1, "2 pending ops, 0 timers, 2 watched fds");
    const std::string wt1 = build(true), wt2 = build(true);
    CHECK(NormMs(wt1) == NormMs(wt2));
    CheckHas(wt1, "2 pending ops, 3 timers, 2 watched fds");
    CheckHas(wt1, "(2 overdue)");

    const std::string idle = EventLoop{}.DescribePending();
    CheckHas(idle, "0 pending ops");
    CheckHas(idle, "0 timers");
    CheckHas(idle, "0 watched fds");
    CHECK(idle == EventLoop{}.DescribePending());

    EventLoop tl;
    const OpId nev = tl.CreateOp(), dn = tl.CreateOp();
    tl.Complete(dn);
    const auto tm = tl.ScheduleTimer(EventLoop::Now() + 5s, [] {});
    REQUIRE(tl.RegisterFd(p.a.Get(), EPOLLIN, noop).has_value());
    const Status st = tl.RunUntil(nev, EventLoop::Now() - 1s);
    CheckErr(st, ErrorCode::kTimeout);
    const auto& msg = st.error().message;
    CheckHas(msg, "1 pending ops, 1 timers, 1 watched fds");
    CheckHas(msg, "pending ops (1): " + std::to_string(nev));
    CheckHas(msg, "timers (1): next deadline due in ");
    CheckHas(msg, "timer " + std::to_string(tm) + ": due in ");
    CheckHas(msg, "fd " + std::to_string(p.a.Get()) + ": EPOLLIN");
  }

  SUBCASE("retires large 10k bursts and evicts old completions") {
    EventLoop loop;
    for (int i = 0; i < 10'000; ++i) {
      const OpId op = loop.CreateOp();
      CHECK(!loop.IsComplete(op));
      loop.Complete(op);
      CHECK(loop.IsComplete(op));
    }
    CHECK(IsEventLoopIdle(loop));

    const auto old_op = loop.CreateOp();
    loop.Complete(old_op);
    std::vector<OpId> burst;
    burst.reserve(10'000);
    for (int i = 0; i < 10'000; ++i) burst.push_back(loop.CreateOp());
    CHECK_FALSE(IsEventLoopIdle(loop));
    for (const OpId op : burst) {
      CHECK_FALSE(loop.IsComplete(op));
      loop.Complete(op);
      CHECK(loop.IsComplete(op));
    }
    CHECK_FALSE(loop.IsComplete(old_op));
    CHECK(loop.IsComplete(burst.back()));
    CHECK(IsEventLoopIdle(loop));
  }
}

TEST_CASE("EventLoop: ReleaseAfterFrames runs immediately outside any frame") {
  pike::EventLoop loop;
  bool released = false;
  CHECK_FALSE(loop.InCallFrame());
  loop.ReleaseAfterFrames([&] { released = true; });
  CHECK(released);
}

TEST_CASE(
    "EventLoop: ReleaseAfterFrames waits for the outermost CallFrame to "
    "close") {
  pike::EventLoop loop;
  std::vector<std::string> order;
  {
    const pike::EventLoop::CallFrame outer{loop};
    {
      const pike::EventLoop::CallFrame inner{loop};
      loop.ReleaseAfterFrames([&] { order.emplace_back("first"); });
    }
    CHECK(loop.InCallFrame());
    loop.ReleaseAfterFrames([&] {
      order.emplace_back("second");
      // Runs at depth 0, so a release requested here is not parked.
      loop.ReleaseAfterFrames([&] { order.emplace_back("nested"); });
    });
    CHECK(order.empty());
  }
  CHECK_FALSE(loop.InCallFrame());
  CHECK(order == std::vector<std::string>{"first", "second", "nested"});
}

TEST_CASE(
    "EventLoop: an object released from its own timer callback outlives the "
    "callback") {
  // The callback keeps touching its owner after asking to release it; under
  // ASan this is a use-after-free unless the reactor's frame defers the free.
  struct Owner {
    std::string payload{"still-alive"};
  };
  pike::EventLoop loop;
  auto owner = std::make_unique<Owner>();
  Owner* raw = owner.get();
  std::string seen;
  bool in_frame = false;
  const pike::OpId done = loop.CreateOp();
  (void)loop.ScheduleTimerAfter(std::chrono::milliseconds{0}, [&] {
    in_frame = loop.InCallFrame();
    loop.ReleaseAfterFrames(
        [doomed = std::move(owner)]() mutable { doomed.reset(); });
    seen = raw->payload;
    loop.Complete(done);
  });
  REQUIRE(loop.RunUntil(done, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  CHECK(in_frame);
  CHECK(seen == "still-alive");
  CHECK_FALSE(loop.InCallFrame());
}

TEST_CASE("EventLoop: fd readiness callbacks run inside a CallFrame") {
  pike::EventLoop loop;
  std::array<int, 2> fds{};
  REQUIRE(::pipe2(fds.data(), O_NONBLOCK | O_CLOEXEC) == 0);
  pike::UniqueFd read_end{fds[0]};
  pike::UniqueFd write_end{fds[1]};
  bool in_frame = false;
  bool released_during_callback = false;
  bool released = false;
  const pike::OpId done = loop.CreateOp();
  REQUIRE(loop.RegisterFd(read_end.Get(), EPOLLIN,
                          [&](std::uint32_t) {
                            in_frame = loop.InCallFrame();
                            loop.ReleaseAfterFrames([&] { released = true; });
                            released_during_callback = released;
                            (void)loop.RemoveFd(read_end.Get());
                            loop.Complete(done);
                          })
              .has_value());
  REQUIRE(::write(write_end.Get(), "x", 1) == 1);
  REQUIRE(loop.RunUntil(done, pike::EventLoop::Now() + std::chrono::seconds{5})
              .has_value());
  CHECK(in_frame);
  CHECK_FALSE(released_during_callback);
  CHECK(released);
}
