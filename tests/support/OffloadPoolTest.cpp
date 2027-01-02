#include "PropertyTest.hpp"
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
#include <deque>
#include <memory>
#include <optional>
#include <semaphore>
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

struct WorkerGate {
  std::atomic<unsigned> started{0};
  std::atomic<unsigned> finished{0};
  std::counting_semaphore<4> releases{0};
};

Task<Status> HoldWorker(OffloadPool& pool, std::shared_ptr<WorkerGate> gate,
                        bool search, CancelToken token = {}) {
  auto work = [gate] {
    gate->started.fetch_add(1);
    gate->releases.acquire();
    gate->finished.fetch_add(1);
    return Ok();
  };
  if (search) co_return co_await pool.RunSearch(std::move(work), token);
  co_return co_await pool.Run(std::move(work), token);
}

}  // namespace

TEST_CASE(
    "OffloadPool reserves capacity until a cancelled search physically "
    "returns") {
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2, 50ms);
  REQUIRE(pool.has_value());
  auto gate = std::make_shared<WorkerGate>();
  CancelSource stop;
  auto first = StartTask(loop, HoldWorker(**pool, gate, true, stop.Token()));
  REQUIRE(PumpUntil(loop, [&] { return gate->started.load() == 1; }, 2s));
  stop.Cancel();
  REQUIRE(loop.RunUntil(first.op, EventLoop::Now() + 2s).has_value());
  auto second = StartTask(loop, HoldWorker(**pool, gate, true));
  CHECK(RunTaskSync(loop, (*pool)->Run([] { return Ok(); })).has_value());
  REQUIRE(loop.RunUntil(second.op, EventLoop::Now() + 2s).has_value());
  CHECK(gate->started.load() == 1);
  gate->releases.release(2);
}

TEST_CASE("OffloadPool queue expiry prevents late publication") {
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2, 20ms);
  REQUIRE(pool.has_value());
  auto gate = std::make_shared<WorkerGate>();
  auto one = StartTask(loop, HoldWorker(**pool, gate, false));
  auto two = StartTask(loop, HoldWorker(**pool, gate, false));
  REQUIRE(PumpUntil(loop, [&] { return gate->started.load() == 2; }, 2s));
  auto published = std::make_shared<std::atomic<bool>>(false);
  const auto result = RunTaskSync(loop, (*pool)->RunSettled(
                                            [published] {
                                              published->store(true);
                                              return Ok();
                                            },
                                            {}, 1s));
  CheckErr(result, ErrorCode::kBusy);
  CHECK(result.error().message.find("did not run") != std::string::npos);
  gate->releases.release(2);
  REQUIRE(loop.RunUntil(one.op, EventLoop::Now() + 2s).has_value());
  REQUIRE(loop.RunUntil(two.op, EventLoop::Now() + 2s).has_value());
  CHECK_FALSE(published->load());
}

TEST_CASE(
    "OffloadPool cancellation withdraws a queued write before settlement") {
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 1);
  REQUIRE(pool.has_value());
  auto gate = std::make_shared<WorkerGate>();
  auto blocker = StartTask(loop, HoldWorker(**pool, gate, false));
  REQUIRE(PumpUntil(loop, [&] { return gate->started.load() == 1; }, 2s));
  auto published = std::make_shared<std::atomic<bool>>(false);
  CancelSource stop;
  (void)loop.ScheduleTimerAfter(0ms, [&] { stop.Cancel(); });
  const auto result = RunTaskSync(loop, (*pool)->RunSettled(
                                            [published] {
                                              published->store(true);
                                              return Ok();
                                            },
                                            stop.Token(), 1s));
  CheckErr(result, ErrorCode::kCancelled);
  gate->releases.release();
  REQUIRE(loop.RunUntil(blocker.op, EventLoop::Now() + 2s).has_value());
  CHECK_FALSE(published->load());
}

TEST_CASE("OffloadPool admits at most 64 jobs through physical release") {
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2);
  REQUIRE(pool.has_value());
  auto gate = std::make_shared<WorkerGate>();
  std::vector<AsyncOp> jobs;
  jobs.push_back(StartTask(loop, HoldWorker(**pool, gate, false)));
  jobs.push_back(StartTask(loop, HoldWorker(**pool, gate, false)));
  REQUIRE(PumpUntil(loop, [&] { return gate->started.load() == 2; }, 2s));
  for (int i = 0; i < 62; ++i) {
    jobs.push_back(StartTask(loop, (*pool)->Run([] { return Ok(); })));
  }
  const auto refused = RunTaskSync(loop, (*pool)->Run([] { return Ok(); }));
  CheckErr(refused, ErrorCode::kBusy);
  gate->releases.release(2);
  for (const auto& job : jobs)
    REQUIRE(loop.RunUntil(job.op, EventLoop::Now() + 2s).has_value());
  CHECK(RunTaskSync(loop, (*pool)->Run([] { return Ok(); })).has_value());
}

TEST_CASE(
    "OffloadPool search slots follow physical completion across cancellation") {
  enum class Action { kQueue, kCancel, kRelease, kStop };
  const property::Property<Action> model{
      .generate =
          [](property::Rng& rng) { return static_cast<Action>(rng.Below(4)); },
      .run =
          [](const std::vector<Action>& actions) -> std::optional<std::string> {
        EventLoop loop;
        auto pool = OffloadPool::Create(loop, 2);
        if (!pool) return "pool creation failed";
        auto gate = std::make_shared<WorkerGate>();
        struct Search {
          CancelSource source;
          AsyncOp op;
        };
        std::deque<Search> searches;
        unsigned expected_starts = 0;
        unsigned expected_returns = 0;
        bool stopped = false;
        std::optional<std::string> failure;
        for (const auto action : actions) {
          if (stopped) break;
          if (action == Action::kQueue) {
            auto& next = searches.emplace_back();
            next.op = StartTask(
                loop, HoldWorker(**pool, gate, true, next.source.Token()));
            if (searches.size() == 1) ++expected_starts;
          } else if (action == Action::kCancel && !searches.empty()) {
            searches.front().source.Cancel();
          } else if (action == Action::kRelease && !searches.empty()) {
            gate->releases.release();
            searches.pop_front();
            ++expected_returns;
            if (!searches.empty()) ++expected_starts;
          } else if (action == Action::kStop) {
            stopped = true;
          }
          if (!PumpUntil(
                  loop,
                  [&] {
                    return gate->started.load() >= expected_starts &&
                           gate->finished.load() >= expected_returns;
                  },
                  2s)) {
            failure = "missing search start or return";
            break;
          }
          if (gate->started.load() != expected_starts) {
            failure = "concurrent searches consumed the reservation";
            break;
          }
        }
        for (auto& job : searches) job.op.Cancel();
        const auto shutdown = (*pool)->BeginShutdown();
        gate->releases.release();
        if (shutdown != 0 && !loop.RunUntil(shutdown, EventLoop::Now() + 2s))
          return "shutdown did not complete";
        if (gate->started.load() != expected_starts)
          return "queued search started during shutdown";
        return failure;
      },
      .print =
          [](Action action) {
            switch (action) {
              case Action::kQueue:
                return "queue";
              case Action::kCancel:
                return "cancel";
              case Action::kRelease:
                return "release";
              case Action::kStop:
                return "stop";
            }
            return "invalid";
          }};
  property::Check(model);
  property::CheckExhaustive(
      model, {Action::kQueue, Action::kCancel, Action::kRelease, Action::kStop},
      {.depth = 3});
}

TEST_CASE("OffloadPool expired and abandoned jobs never execute") {
  enum class Action { kQueue, kCancel, kAbandon, kDrain };
  const property::Property<Action> model{
      .generate =
          [](property::Rng& rng) { return static_cast<Action>(rng.Below(4)); },
      .run =
          [](const std::vector<Action>& actions) -> std::optional<std::string> {
        EventLoop loop;
        auto pool = OffloadPool::Create(loop, 2, 0ms);
        if (!pool) return "pool creation failed";
        auto calls = std::make_shared<std::atomic<unsigned>>(0);
        struct Request {
          CancelSource stop;
          AsyncOp op;
          std::vector<std::optional<ErrorCode>> replies;
          std::optional<ErrorCode> expected{ErrorCode::kBusy};
        };
        std::vector<std::unique_ptr<Request>> requests;
        const auto drain = [&] {
          for (auto& item : requests) {
            if (!item->expected || !item->replies.empty()) continue;
            if (!loop.RunUntil(item->op.op, EventLoop::Now() + 2s))
              return false;
          }
          return true;
        };
        for (const Action action : actions) {
          if (action == Action::kQueue) {
            auto request = std::make_unique<Request>();
            request->op =
                StartTask(loop,
                          (*pool)->Run(
                              [calls] {
                                calls->fetch_add(1);
                                return Ok();
                              },
                              request->stop.Token()),
                          [item = request.get()](Status result) {
                            item->replies.push_back(
                                result ? std::nullopt
                                       : std::optional{result.error().code});
                          });
            requests.push_back(std::move(request));
          } else if (action == Action::kDrain) {
            if (!drain()) return "missing reply";
          } else if (!requests.empty()) {
            auto& last = *requests.back();
            if (!last.expected || !last.replies.empty()) continue;
            if (action == Action::kCancel) {
              last.stop.Cancel();
              // The zero-length wait has already expired before cancellation.
            } else {
              last.op.Cancel();
              last.expected.reset();
            }
          }
        }
        if (!drain()) return "missing final reply";
        pool->reset();
        if (calls->load() != 0) return "expired work ran";
        for (const auto& item : requests) {
          if (!item->expected && !item->replies.empty())
            return "abandoned work replied";
          if (item->expected && (item->replies.size() != 1 ||
                                 item->replies.front() != item->expected))
            return "incorrect reply";
        }
        return std::nullopt;
      },
      .print =
          [](Action action) {
            switch (action) {
              case Action::kQueue:
                return "queue";
              case Action::kCancel:
                return "cancel";
              case Action::kAbandon:
                return "abandon";
              case Action::kDrain:
                return "drain";
            }
            return "invalid";
          }};
  property::Check(model);
  property::CheckExhaustive(
      model,
      {Action::kQueue, Action::kCancel, Action::kAbandon, Action::kDrain},
      {.depth = 3});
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
