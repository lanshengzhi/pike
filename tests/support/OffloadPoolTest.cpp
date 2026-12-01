#include "TestUtils.hpp"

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
#include <optional>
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

using pike::CancelSource;
using pike::CancelToken;
using pike::ErrorCode;
using pike::EventLoop;
using pike::OffloadPool;
using pike::Result;
using pike::Status;
using pike::Task;
using namespace std::chrono_literals;

template <typename T>
T RunTaskSync(EventLoop& loop, Task<T> task,
              EventLoop::Milliseconds timeout = 5s) {
  std::optional<T> out;
  pike::AsyncOp op = pike::StartTask(
      loop, std::move(task), [&out](T value) { out = std::move(value); });
  if (!out.has_value()) {
    const Status pumped = loop.RunUntil(op.op, EventLoop::Now() + timeout);
    REQUIRE(pumped.has_value());
  }
  REQUIRE(out.has_value());
  return std::move(*out);
}

void RunVoidTaskSync(EventLoop& loop, Task<void> task,
                     EventLoop::Milliseconds timeout = 5s) {
  bool done = false;
  pike::AsyncOp op =
      pike::StartTask(loop, std::move(task), [&done]() { done = true; });
  if (!done) {
    const Status pumped = loop.RunUntil(op.op, EventLoop::Now() + timeout);
    REQUIRE(pumped.has_value());
  }
  REQUIRE(done);
}

}  // namespace

TEST_CASE("OffloadPool executes work and delivers completion on the reactor") {
  EventLoop loop;
  auto pool_res = OffloadPool::Create(loop, 2);
  REQUIRE(pool_res.has_value());
  std::unique_ptr<OffloadPool> pool = std::move(*pool_res);
  CHECK_FALSE(pool->IsInline());
  CHECK(pool->ThreadCount() == 2);

  SUBCASE("value work runs off the reactor and completion resumes on it") {
    const std::thread::id reactor_tid = std::this_thread::get_id();

    auto check_thread_hop = [](OffloadPool& p)
        -> Task<std::tuple<std::thread::id, std::thread::id, int>> {
      const auto [worker_tid, sum] = co_await p.Run([]() {
        return std::pair<std::thread::id, int>{std::this_thread::get_id(),
                                               40 + 2};
      });
      const std::thread::id resumed_tid = std::this_thread::get_id();
      co_return std::tuple{worker_tid, resumed_tid, sum};
    };

    const auto [worker_tid, resumed_tid, sum] =
        RunTaskSync(loop, check_thread_hop(*pool));
    CHECK(worker_tid != reactor_tid);
    CHECK(resumed_tid == reactor_tid);
    CHECK(sum == 42);
  }

  SUBCASE("concurrent computations return results in submission order") {
    std::vector<Task<int>> fanout;
    fanout.reserve(16);
    for (int i = 0; i < 16; ++i) {
      fanout.push_back(pool->Run([i]() { return i * i; }));
    }
    const std::vector<int> squares =
        RunTaskSync(loop, pike::WhenAll(std::move(fanout)));
    REQUIRE(squares.size() == 16);
    for (int i = 0; i < 16; ++i) {
      CHECK(squares[static_cast<std::size_t>(i)] == i * i);
    }
  }

  SUBCASE("work without a result still completes") {
    std::atomic<int> void_runs{0};
    RunVoidTaskSync(loop, pool->Run([&void_runs]() {
      void_runs.fetch_add(1, std::memory_order_relaxed);
    }));
    CHECK(void_runs.load(std::memory_order_relaxed) == 1);
  }
}

TEST_CASE(
    "OffloadPool: CreateInline executes deterministically with zero background "
    "threads") {
  EventLoop loop;
  auto pool_res = OffloadPool::CreateInline(loop);
  REQUIRE(pool_res.has_value());
  std::unique_ptr<OffloadPool> pool = std::move(*pool_res);
  CHECK(pool->IsInline());
  CHECK(pool->ThreadCount() == 0);

  const std::thread::id reactor_tid = std::this_thread::get_id();
  const auto [worker_tid, value] = RunTaskSync(loop, pool->Run([]() {
    return std::pair<std::thread::id, std::string>{std::this_thread::get_id(),
                                                   "inline-ok"};
  }));
  CHECK(worker_tid == reactor_tid);
  CHECK(value == "inline-ok");
}

TEST_CASE(
    "OffloadPool: CancelToken skips queued work and resumes early with "
    "kCancelled") {
  EventLoop loop;
  auto pool_res = OffloadPool::Create(loop, 1);
  REQUIRE(pool_res.has_value());
  std::unique_ptr<OffloadPool> pool = std::move(*pool_res);

  SUBCASE("pre-cancelled token skips work immediately") {
    CancelSource src;
    src.Cancel();
    std::atomic<bool> executed{false};
    const Result<int> res =
        RunTaskSync(loop, pool->Run(
                              [&executed]() -> Result<int> {
                                executed.store(true, std::memory_order_relaxed);
                                return 7;
                              },
                              src.Token()));
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == ErrorCode::kCancelled);
    CHECK_FALSE(executed.load(std::memory_order_relaxed));
  }

  SUBCASE("mid-queue cancellation resumes awaiting coroutine early") {
    struct Gate {
      std::mutex mu{};
      std::condition_variable cv{};
      bool started{false};
      bool release{false};
    };
    auto gate = std::make_shared<Gate>();

    // Occupy the lone worker thread so the second job sits in the queue.
    pike::AsyncOp blocker_op = pike::StartTask(loop, pool->Run([gate]() {
      std::unique_lock<std::mutex> lock(gate->mu);
      gate->started = true;
      gate->cv.notify_all();
      gate->cv.wait(lock, [&gate]() { return gate->release; });
      return 1;
    }),
                                               [](int) {});

    {
      std::unique_lock<std::mutex> lock(gate->mu);
      gate->cv.wait(lock, [&gate]() { return gate->started; });
    }

    CancelSource cancel_queued;
    std::atomic<bool> queued_ran{false};
    (void)loop.ScheduleTimerAfter(
        5ms, [&cancel_queued]() { cancel_queued.Cancel(); });

    const Status cancelled_st = RunTaskSync(
        loop, pool->Run(
                  [&queued_ran]() -> Status {
                    queued_ran.store(true, std::memory_order_relaxed);
                    return pike::Ok();
                  },
                  cancel_queued.Token()));
    REQUIRE_FALSE(cancelled_st.has_value());
    CHECK(cancelled_st.error().code == ErrorCode::kCancelled);

    // Release the blocker and drain cleanly.
    {
      std::lock_guard<std::mutex> lock(gate->mu);
      gate->release = true;
    }
    gate->cv.notify_all();
    REQUIRE(loop.RunUntil(blocker_op.op, EventLoop::Now() + 5s).has_value());
    CHECK_FALSE(queued_ran.load(std::memory_order_relaxed));
  }
}

TEST_CASE("OffloadPool discards unfinished work when destroyed") {
  EventLoop loop;
  auto pool_res = OffloadPool::CreateInline(loop);
  REQUIRE(pool_res.has_value());
  auto pool = std::move(*pool_res);

  bool ran = false;
  bool completed = false;
  auto op = pike::StartTask(loop, pool->Run([&] { ran = true; }),
                            [&] { completed = true; });
  const auto task_id = op.op;
  CHECK_FALSE(loop.IsComplete(task_id));
  pool.reset();

  const auto pumped = pike::test::PumpTick(loop, EventLoop::Now() + 1s, 0ms);
  CHECK_FALSE(ran);
  CHECK_FALSE(completed);
  CHECK_FALSE(loop.IsComplete(task_id));
  // The caller still owns the suspended operation after the pool discards it.
  op.Cancel();
  CHECK(pumped.has_value());
  CHECK(loop.IsComplete(task_id));
  CHECK(pike::test::IsEventLoopIdle(loop));
}

TEST_CASE(
    "OffloadPool: worker threads block asynchronous signals so reactor "
    "signalfd receives process-directed SIGWINCH") {
  EventLoop loop;
  // Spawn worker threads BEFORE blocking SIGWINCH on the reactor thread,
  // matching SessionChannel::Open() followed by TerminalSignalWatcher.
  auto pool_res = OffloadPool::Create(loop, 2);
  REQUIRE(pool_res.has_value());
  std::unique_ptr<OffloadPool> pool = std::move(*pool_res);

  // Confirm workers themselves observe SIGWINCH as blocked.
  const bool worker_blocked_winch = RunTaskSync(loop, pool->Run([]() {
    sigset_t current{};
    if (::pthread_sigmask(SIG_SETMASK, nullptr, &current) != 0) {
      return false;
    }
    return sigismember(&current, SIGWINCH) == 1 &&
           sigismember(&current, SIGTSTP) == 1;
  }));
  CHECK(worker_blocked_winch);

  sigset_t winch_mask{};
  sigemptyset(&winch_mask);
  sigaddset(&winch_mask, SIGWINCH);
  sigset_t saved_mask{};
  REQUIRE(::pthread_sigmask(SIG_BLOCK, &winch_mask, &saved_mask) == 0);
  struct MaskRestorer {
    sigset_t mask;
    ~MaskRestorer() { (void)::pthread_sigmask(SIG_SETMASK, &mask, nullptr); }
  } restore{saved_mask};

  pike::UniqueFd sfd{::signalfd(-1, &winch_mask, SFD_NONBLOCK | SFD_CLOEXEC)};
  REQUIRE(sfd.Valid());

  const pike::OpId winch_op = loop.CreateOp();
  bool received_winch = false;
  const int raw_sfd = sfd.Get();
  REQUIRE(loop.RegisterFd(
                  raw_sfd, EPOLLIN,
                  [raw_sfd, winch_op, &loop, &received_winch](std::uint32_t) {
                    signalfd_siginfo info{};
                    while (::read(raw_sfd, &info, sizeof(info)) ==
                           static_cast<ssize_t>(sizeof(info))) {
                      if (info.ssi_signo == SIGWINCH) {
                        received_winch = true;
                        loop.Complete(winch_op);
                      }
                    }
                  })
              .has_value());

  REQUIRE(::kill(::getpid(), SIGWINCH) == 0);
  const Status pumped = loop.RunUntil(winch_op, EventLoop::Now() + 2s);
  (void)loop.RemoveFd(raw_sfd);
  CHECK(pumped.has_value());
  CHECK(received_winch);
}
