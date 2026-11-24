#include <doctest/doctest.h>

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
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

TEST_CASE(
    "OffloadPool: worker threads execute value closures off-reactor and resume "
    "coroutines on EventLoop thread") {
  EventLoop loop;
  auto pool_res = OffloadPool::Create(loop, 2);
  REQUIRE(pool_res.has_value());
  std::unique_ptr<OffloadPool> pool = std::move(*pool_res);
  CHECK_FALSE(pool->IsInline());
  CHECK(pool->ThreadCount() == 2);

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

  // Concurrent fan-out over 16 offloaded computations.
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

  // Void closure support.
  std::atomic<int> void_runs{0};
  RunVoidTaskSync(loop, pool->Run([&void_runs]() {
    void_runs.fetch_add(1, std::memory_order_relaxed);
  }));
  CHECK(void_runs.load(std::memory_order_relaxed) == 1);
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

TEST_CASE(
    "OffloadPool: destroying unfinished Run task or pool tears down cleanly") {
  EventLoop loop;
  auto pool_res = OffloadPool::Create(loop, 2);
  REQUIRE(pool_res.has_value());
  std::unique_ptr<OffloadPool> pool = std::move(*pool_res);

  bool completed = false;
  pike::AsyncOp op = pike::StartTask(loop, pool->Run([]() { return 123; }),
                                     [&completed](int) { completed = true; });
  op.Cancel();
  CHECK_FALSE(completed);

  pool.reset();
  CHECK(loop.DescribePending().starts_with(
      "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
}

TEST_CASE("Sqlite3 amalgamation: in-memory JSON1 and FTS5 smoke test") {
  sqlite3* db = nullptr;
  REQUIRE(::sqlite3_open(":memory:", &db) == SQLITE_OK);
  REQUIRE(db != nullptr);

  char* err_msg = nullptr;
  const char* schema_sql =
      "CREATE VIRTUAL TABLE docs USING fts5(title, body);"
      "INSERT INTO docs(title, body) VALUES "
      "('pike', 'deterministic single-threaded C++23 coding engine'),"
      "('other', 'unrelated document text');";
  REQUIRE(::sqlite3_exec(db, schema_sql, nullptr, nullptr, &err_msg) ==
          SQLITE_OK);

  sqlite3_stmt* stmt = nullptr;
  const char* query_sql =
      "SELECT title, json_extract('{\"engine\":\"pike\",\"phase\":0}', "
      "'$.engine') FROM docs WHERE docs MATCH 'deterministic';";
  REQUIRE(::sqlite3_prepare_v2(db, query_sql, -1, &stmt, nullptr) == SQLITE_OK);
  REQUIRE(::sqlite3_step(stmt) == SQLITE_ROW);
  CHECK(std::string{reinterpret_cast<const char*>(
            ::sqlite3_column_text(stmt, 0))} == "pike");
  CHECK(std::string{reinterpret_cast<const char*>(
            ::sqlite3_column_text(stmt, 1))} == "pike");
  CHECK(::sqlite3_step(stmt) == SQLITE_DONE);
  ::sqlite3_finalize(stmt);
  ::sqlite3_close(db);
}
