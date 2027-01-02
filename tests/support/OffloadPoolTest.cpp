#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/UniqueFd.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;

}  // namespace

TEST_CASE(
    "OffloadPool reserves capacity for general work across limited jobs") {
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2U);
  REQUIRE(pool.has_value());
  std::atomic<unsigned> started{0};
  std::atomic<bool> release{false};
  auto limited = [&] {
    started.fetch_add(1U);
    while (!release.load()) release.wait(false);
  };
  auto first = StartTask(
      loop, (*pool)->Run(limited, {}, OffloadAdmission::kReserveWorker));
  auto second = StartTask(
      loop, (*pool)->Run(limited, {}, OffloadAdmission::kReserveWorker));
  const auto observed = RunTaskSync(loop, (*pool)->Run([&] {
    const auto before = started.load();
    release.store(true);
    release.notify_all();
    return before;
  }));
  CHECK(observed <= 1U);
  RunTaskSync(loop, (*pool)->Run([] {}, {}, OffloadAdmission::kReserveWorker));
  CHECK(started.load() == 2U);
}

TEST_CASE("OffloadPool: worker threads, inline mode, cancel, dtor, signals") {
  EventLoop loop;

  SUBCASE(
      "off-reactor execution, fan-out ordering, void work, and inline mode") {
    auto pr = OffloadPool::Create(loop, 2);
    REQUIRE(pr.has_value());
    auto pool = std::move(*pr);
    CHECK_FALSE(pool->IsInline());
    CHECK(pool->ThreadCount() == 2);

    const auto rtid = std::this_thread::get_id();
    auto hop = [](OffloadPool& p)
        -> Task<std::tuple<std::thread::id, std::thread::id, int>> {
      const auto [wt, sum] = co_await p.Run(
          [] { return std::pair{std::this_thread::get_id(), 42}; });
      co_return std::tuple{wt, std::this_thread::get_id(), sum};
    };
    const auto [wt, res_t, sum] = RunTaskSync(loop, hop(*pool));
    CHECK(wt != rtid);
    CHECK(res_t == rtid);
    CHECK(sum == 42);

    std::vector<Task<int>> fan;
    for (int i = 0; i < 16; ++i)
      fan.push_back(pool->Run([i] { return i * i; }));
    const auto sq = RunTaskSync(loop, WhenAll(std::move(fan)));
    REQUIRE(sq.size() == 16);
    for (int i = 0; i < 16; ++i) {
      CAPTURE(i);
      CHECK(sq[static_cast<std::size_t>(i)] == i * i);
    }

    std::atomic<int> vr{0};
    RunTaskSync(loop,
                pool->Run([&] { vr.fetch_add(1, std::memory_order_relaxed); }));
    CHECK(vr.load() == 1);

    auto ir = OffloadPool::CreateInline(loop);
    REQUIRE(ir.has_value());
    CHECK((*ir)->IsInline());
    CHECK((*ir)->ThreadCount() == 0);
    const auto [itid, iv] = RunTaskSync(loop, (*ir)->Run([] {
      return std::pair{std::this_thread::get_id(), std::string{"inline-ok"}};
    }));
    CHECK(itid == rtid);
    CHECK(iv == "inline-ok");
  }

  SUBCASE("pre/mid-queue cancellation, dtor discard, and SIGWINCH delivery") {
    auto pr = OffloadPool::Create(loop, 1);
    REQUIRE(pr.has_value());
    auto pool = std::move(*pr);

    CancelSource pre;
    pre.Cancel();
    std::atomic<bool> ran{false};
    CheckErr(RunTaskSync(loop, pool->Run(
                                   [&]() -> Result<int> {
                                     ran.store(true, std::memory_order_relaxed);
                                     return 7;
                                   },
                                   pre.Token())),
             ErrorCode::kCancelled);
    CHECK_FALSE(ran.load());

    struct Gate {
      std::mutex mu{};
      std::condition_variable cv{};
      bool started{false}, release{false};
    };
    auto g = std::make_shared<Gate>();
    AsyncOp blk = StartTask(loop, pool->Run([g] {
      std::unique_lock lk(g->mu);
      g->started = true;
      g->cv.notify_all();
      g->cv.wait(lk, [&] { return g->release; });
      return 1;
    }),
                            [](int) {});
    {
      std::unique_lock lk(g->mu);
      g->cv.wait(lk, [&] { return g->started; });
    }
    CancelSource cq;
    std::atomic<bool> qran{false};
    (void)loop.ScheduleTimerAfter(5ms, [&] { cq.Cancel(); });
    CheckErr(RunTaskSync(loop, pool->Run(
                                   [&]() -> Status {
                                     qran.store(true,
                                                std::memory_order_relaxed);
                                     return Ok();
                                   },
                                   cq.Token())),
             ErrorCode::kCancelled);
    {
      std::lock_guard lk(g->mu);
      g->release = true;
    }
    g->cv.notify_all();
    REQUIRE(loop.RunUntil(blk.op, EventLoop::Now() + 5s).has_value());
    CHECK_FALSE(qran.load());

    // Inline dtor discards unfinished work.
    EventLoop iloop;
    auto ir = OffloadPool::CreateInline(iloop);
    REQUIRE(ir.has_value());
    bool iran = false, icomp = false;
    auto iop = StartTask(iloop, (*ir)->Run([&] { iran = true; }),
                         [&] { icomp = true; });
    const auto tid = iop.op;
    CHECK_FALSE(iloop.IsComplete(tid));
    ir->reset();
    const auto pumped = PumpTick(iloop, EventLoop::Now() + 1s, 0ms);
    CHECK_FALSE(iran);
    CHECK_FALSE(icomp);
    CHECK_FALSE(iloop.IsComplete(tid));
    iop.Cancel();
    CHECK(pumped.has_value());
    CHECK(iloop.IsComplete(tid));
    CHECK(IsEventLoopIdle(iloop));

    // Workers block SIGWINCH/SIGTSTP so reactor receives process-directed
    // signals.
    CHECK(RunTaskSync(loop, pool->Run([] {
      sigset_t cur{};
      return ::pthread_sigmask(SIG_SETMASK, nullptr, &cur) == 0 &&
             sigismember(&cur, SIGWINCH) == 1 &&
             sigismember(&cur, SIGTSTP) == 1;
    })));
    sigset_t wm{}, saved{};
    sigemptyset(&wm);
    sigaddset(&wm, SIGWINCH);
    REQUIRE(::pthread_sigmask(SIG_BLOCK, &wm, &saved) == 0);
    struct Guard {
      sigset_t m;
      explicit Guard(sigset_t mask) : m(mask) {}
      Guard(const Guard&) = delete;
      Guard& operator=(const Guard&) = delete;
      Guard(Guard&&) = delete;
      Guard& operator=(Guard&&) = delete;
      ~Guard() { (void)::pthread_sigmask(SIG_SETMASK, &m, nullptr); }
    } rest{saved};
    UniqueFd sfd{::signalfd(-1, &wm, SFD_NONBLOCK | SFD_CLOEXEC)};
    REQUIRE(sfd.Valid());
    const OpId wop = loop.CreateOp();
    bool got = false;
    const int raw = sfd.Get();
    REQUIRE(loop.RegisterFd(raw, EPOLLIN,
                            [&](std::uint32_t) {
                              signalfd_siginfo info{};
                              while (::read(raw, &info, sizeof(info)) ==
                                     static_cast<ssize_t>(sizeof(info)))
                                if (info.ssi_signo == SIGWINCH) {
                                  got = true;
                                  loop.Complete(wop);
                                }
                            })
                .has_value());
    REQUIRE(::kill(::getpid(), SIGWINCH) == 0);
    const Status st = loop.RunUntil(wop, EventLoop::Now() + 2s);
    (void)loop.RemoveFd(raw);
    CHECK(st.has_value());
    CHECK(got);
  }
}
