#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include "pike/support/ActiveTaskSlot.hpp"
#include "pike/support/AsyncOpAwaiter.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using pike::ActiveTaskSlot;
using pike::AsyncAbortReason;
using pike::AsyncCancelMode;
using pike::AsyncOp;
using pike::AwaitAsyncOp;
using pike::CancelSource;
using pike::CancelToken;
using pike::ErrorCode;
using pike::EventLoop;
using pike::LifetimeOwner;
using pike::PipeFramer;
using pike::PipeFramerLimits;
using pike::Result;
using pike::ScopedLoopTimer;
using pike::Status;
using pike::Task;
using pike::WeakHandle;
using namespace std::chrono_literals;

template <typename T>
T PumpTaskResult(EventLoop& loop, Task<T> task,
                 EventLoop::Milliseconds timeout = 5s) {
  std::optional<T> out;
  AsyncOp op = pike::StartTask(loop, std::move(task), [&out](T value) {
    out.emplace(std::move(value));
  });
  if (!out.has_value()) {
    const Status pumped = loop.RunUntil(op.op, EventLoop::Now() + timeout);
    REQUIRE(pumped.has_value());
  }
  REQUIRE(out.has_value());
  return std::move(*out);
}

Task<int> ImmediateIntTask(int value) { co_return value; }

Task<std::string> DelayedStringTask(EventLoop& loop,
                                    EventLoop::Milliseconds delay,
                                    CancelToken tok, std::string value,
                                    bool* on_cancel_flag = nullptr) {
  CancelToken::Registration reg{};
  if (on_cancel_flag != nullptr) {
    reg = tok.OnCancel([on_cancel_flag]() { *on_cancel_flag = true; });
  }
  const Status st = co_await pike::Sleep(loop, delay, tok);
  if (!st.has_value()) {
    co_return std::string{"cancelled"};
  }
  co_return value;
}

Task<int> DelayedIntTask(EventLoop& loop, EventLoop::Milliseconds delay,
                         CancelToken tok, int value,
                         bool* on_cancel_flag = nullptr) {
  CancelToken::Registration reg{};
  if (on_cancel_flag != nullptr) {
    reg = tok.OnCancel([on_cancel_flag]() { *on_cancel_flag = true; });
  }
  (void)co_await pike::Sleep(loop, delay, tok);
  co_return value;
}

Task<void> DelayedVoidTask(EventLoop& loop, EventLoop::Milliseconds delay,
                           CancelToken tok) {
  (void)co_await pike::Sleep(loop, delay, tok);
  co_return;
}

}  // namespace

TEST_CASE("ScopedLoopTimer fires scheduled callback and clears active state") {
  EventLoop loop;
  ScopedLoopTimer timer{loop};
  CHECK_FALSE(timer.Active());
  CHECK_FALSE(static_cast<bool>(timer));
  CHECK(timer.Id() == 0U);
  CHECK_FALSE(timer.Cancel());

  const pike::OpId done = loop.CreateOp();
  bool fired = false;
  bool active_inside_cb = true;
  timer.ScheduleAfter(5ms, [&]() {
    fired = true;
    active_inside_cb = timer.Active();
    loop.Complete(done);
  });

  CHECK(timer.Active());
  CHECK(static_cast<bool>(timer));
  CHECK(timer.Id() != 0U);

  const Status st = loop.RunUntil(done, EventLoop::Now() + 2s);
  REQUIRE(st.has_value());
  CHECK(fired);
  CHECK_FALSE(active_inside_cb);
  CHECK_FALSE(timer.Active());
  CHECK(timer.Id() == 0U);
  CHECK_FALSE(timer.Cancel());
}

TEST_CASE(
    "ScopedLoopTimer cancels pending timer on Reset, re-arm, and destruction") {
  EventLoop loop;
  int old_fires = 0;
  int new_fires = 0;
  int destroyed_fires = 0;

  const pike::OpId sentinel = loop.CreateOp();
  ScopedLoopTimer sentinel_timer{loop};
  sentinel_timer.ScheduleAfter(30ms, [&]() { loop.Complete(sentinel); });

  // Reset cancels pending timer before it can fire.
  {
    ScopedLoopTimer timer{loop};
    timer.ScheduleAfter(5ms, [&]() { ++old_fires; });
    CHECK(timer.Active());
    timer.Reset();
    CHECK_FALSE(timer.Active());
    CHECK_FALSE(timer.Cancel());
  }

  // Re-arming cancels the prior callback and fires only the replacement.
  ScopedLoopTimer rearmed;
  rearmed.ScheduleAfter(loop, 5ms, [&]() { ++old_fires; });
  rearmed.Schedule(EventLoop::Now() + 10ms, [&]() { ++new_fires; });
  CHECK(rearmed.Active());

  // Destruction cancels a pending timer automatically.
  {
    ScopedLoopTimer ephemeral{loop};
    ephemeral.ScheduleAfter(5ms, [&]() { ++destroyed_fires; });
    CHECK(ephemeral.Active());
  }

  const Status st = loop.RunUntil(sentinel, EventLoop::Now() + 2s);
  REQUIRE(st.has_value());
  CHECK(old_fires == 0);
  CHECK(new_fires == 1);
  CHECK(destroyed_fires == 0);
  CHECK_FALSE(rearmed.Active());
}

TEST_CASE(
    "ScopedLoopTimer supports move semantics, re-arm inside callback, and "
    "owner destruction inside callback") {
  EventLoop loop;
  const pike::OpId done = loop.CreateOp();

  // Moving an armed timer preserves firing and cancellation semantics without
  // dangling pointers.
  int ticks = 0;
  std::optional<ScopedLoopTimer> moved_slot;
  {
    ScopedLoopTimer original{loop};
    original.ScheduleAfter(5ms, [&]() {
      ++ticks;
      if (ticks == 1) {
        moved_slot->ScheduleAfter(5ms, [&]() {
          ++ticks;
          // Destroy the timer itself from inside its own callback.
          moved_slot.reset();
          loop.Complete(done);
        });
      }
    });
    moved_slot.emplace(std::move(original));
    CHECK_FALSE(original.Active());
    CHECK(moved_slot->Active());
  }

  const Status st = loop.RunUntil(done, EventLoop::Now() + 2s);
  REQUIRE(st.has_value());
  CHECK(ticks == 2);
  CHECK_FALSE(moved_slot.has_value());
}

TEST_CASE(
    "AsyncOpAwaiter handles synchronous completion fast path and move-only "
    "values") {
  EventLoop loop;
  int cancel_calls = 0;

  auto task = [](int& cancels) -> Task<std::unique_ptr<int>> {
    auto ptr = co_await AwaitAsyncOp<std::unique_ptr<int>>(
        [&cancels](std::move_only_function<void(std::unique_ptr<int>)> done)
            -> AsyncOp {
          done(std::make_unique<int>(42));
          return AsyncOp{.cancel = [&cancels]() { ++cancels; }};
        });
    co_return ptr;
  }(cancel_calls);

  std::unique_ptr<int> out = PumpTaskResult(loop, std::move(task));
  REQUIRE(out != nullptr);
  CHECK(*out == 42);
  CHECK(cancel_calls == 0);
}

TEST_CASE(
    "AsyncOpAwaiter resumes asynchronously and ignores duplicate callbacks") {
  EventLoop loop;
  std::move_only_function<void(int)> saved_done;
  int resume_count = 0;

  auto task = [](EventLoop& ev, std::move_only_function<void(int)>& saved,
                 int& resumes) -> Task<int> {
    const int value = co_await AwaitAsyncOp<int>(
        [&ev, &saved](std::move_only_function<void(int)> done) -> AsyncOp {
          auto shared = std::make_shared<std::move_only_function<void(int)>>(
              std::move(done));
          saved = [shared](int v) { (*shared)(v); };
          const pike::OpId tid = ev.ScheduleTimerAfter(5ms, [shared]() {
            (*shared)(99);
            (*shared)(123);  // Duplicate completion must be ignored.
          });
          return AsyncOp{.cancel = [&ev, tid]() { (void)ev.CancelTimer(tid); }};
        });
    ++resumes;
    co_return value;
  }(loop, saved_done, resume_count);

  const int value = PumpTaskResult(loop, std::move(task));
  CHECK(value == 99);
  CHECK(resume_count == 1);
  // Late invocation after coroutine completion must be a safe no-op.
  REQUIRE(static_cast<bool>(saved_done));
  saved_done(777);
  CHECK(resume_count == 1);
}

TEST_CASE(
    "AsyncOpAwaiter handles pre-cancelled and synchronous CancelToken firing "
    "without double-resume") {
  EventLoop loop;

  SUBCASE("pre-cancelled token skips start_fn and reports kCancelled") {
    CancelSource src;
    src.Cancel();
    bool started = false;
    std::optional<AsyncAbortReason> reason;

    auto task = [](CancelToken tok, bool& was_started,
                   std::optional<AsyncAbortReason>& why) -> Task<Result<int>> {
      co_return co_await AwaitAsyncOp<Result<int>>(
          [&was_started](auto) -> AsyncOp {
            was_started = true;
            return {};
          },
          [&why](AsyncAbortReason r) -> Result<int> {
            why = r;
            return pike::Fail(ErrorCode::kCancelled, "pre-cancelled");
          },
          std::move(tok));
    }(src.Token(), started, reason);

    const Result<int> res = PumpTaskResult(loop, std::move(task));
    CHECK_FALSE(started);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == ErrorCode::kCancelled);
    CHECK(reason == AsyncAbortReason::kCancelled);
  }

  SUBCASE(
      "synchronous cancellation during start_fn in kImmediate cancels once "
      "without double-resume") {
    CancelSource src;
    int cancel_calls = 0;
    int resumes = 0;

    auto task = [](CancelSource& cancel_src, int& cancels,
                   int& resume_cnt) -> Task<Result<int>> {
      Result<int> r = co_await AwaitAsyncOp<Result<int>>(
          [&cancel_src, &cancels](auto done) -> AsyncOp {
            cancel_src.Cancel();
            return AsyncOp{
                .cancel = [&cancels, done = std::move(done)]() mutable {
                  ++cancels;
                  // Even if cancel synchronously fires done, no double-resume
                  // may occur.
                  done(77);
                }};
          },
          []() -> Result<int> {
            return pike::Fail(ErrorCode::kCancelled, "sync-cancel");
          },
          cancel_src.Token(), AsyncCancelMode::kImmediate);
      ++resume_cnt;
      co_return r;
    }(src, cancel_calls, resumes);

    const Result<int> res = PumpTaskResult(loop, std::move(task));
    CHECK(cancel_calls == 1);
    CHECK(resumes == 1);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == ErrorCode::kCancelled);
  }

  SUBCASE(
      "synchronous cancellation during start_fn in kGracefulSettle accepts "
      "sync settle") {
    CancelSource src;
    int cancel_calls = 0;
    int resumes = 0;

    auto task = [](CancelSource& cancel_src, int& cancels,
                   int& resume_cnt) -> Task<Result<std::string>> {
      Result<std::string> r = co_await AwaitAsyncOp<Result<std::string>>(
          [&cancel_src, &cancels](auto done) -> AsyncOp {
            cancel_src.Cancel();
            return AsyncOp{
                .cancel = [&cancels, done = std::move(done)]() mutable {
                  ++cancels;
                  done(Result<std::string>{"settled-sync"});
                }};
          },
          []() -> Result<std::string> {
            return pike::Fail(ErrorCode::kCancelled, "fallback");
          },
          cancel_src.Token(), AsyncCancelMode::kGracefulSettle);
      ++resume_cnt;
      co_return r;
    }(src, cancel_calls, resumes);

    const Result<std::string> res = PumpTaskResult(loop, std::move(task));
    CHECK(cancel_calls == 1);
    CHECK(resumes == 1);
    REQUIRE(res.has_value());
    CHECK(*res == "settled-sync");
  }
}

TEST_CASE(
    "AsyncOpAwaiter handles async cancellation in kImmediate and "
    "kGracefulSettle modes") {
  EventLoop loop;

  SUBCASE("kImmediate cancels underlying op and resumes immediately") {
    CancelSource src;
    int cancel_calls = 0;
    std::move_only_function<void(Result<int>)> leaked_done;

    auto task = [](CancelToken tok, int& cancels,
                   std::move_only_function<void(Result<int>)>& saved)
        -> Task<Result<int>> {
      co_return co_await AwaitAsyncOp<Result<int>>(
          [&cancels,
           &saved](std::move_only_function<void(Result<int>)> done) -> AsyncOp {
            saved = std::move(done);
            return AsyncOp{.cancel = [&cancels]() { ++cancels; }};
          },
          []() -> Result<int> {
            return pike::Fail(ErrorCode::kCancelled, "aborted-immediately");
          },
          std::move(tok), AsyncCancelMode::kImmediate);
    }(src.Token(), cancel_calls, leaked_done);

    std::optional<Result<int>> outcome;
    AsyncOp op = pike::StartTask(loop, std::move(task), [&](Result<int> r) {
      outcome.emplace(std::move(r));
    });
    CHECK_FALSE(outcome.has_value());
    CHECK(cancel_calls == 0);

    src.Cancel();
    REQUIRE(outcome.has_value());
    CHECK(cancel_calls == 1);
    REQUIRE_FALSE(outcome->has_value());
    CHECK(outcome->error().code == ErrorCode::kCancelled);
    CHECK(loop.IsComplete(op.op));

    // Late completion after cancellation must be ignored safely.
    if (leaked_done) {
      leaked_done(123);
    }
  }

  SUBCASE(
      "kGracefulSettle cancels underlying op and awaits its settled result") {
    CancelSource src;
    int cancel_calls = 0;

    auto task = [](EventLoop& ev, CancelToken tok,
                   int& cancels) -> Task<Result<std::string>> {
      co_return co_await AwaitAsyncOp<Result<std::string>>(
          [&ev,
           &cancels](std::move_only_function<void(Result<std::string>)> done)
              -> AsyncOp {
            auto shared = std::make_shared<
                std::move_only_function<void(Result<std::string>)>>(
                std::move(done));
            return AsyncOp{.cancel = [&ev, &cancels, shared]() {
              ++cancels;
              (void)ev.ScheduleTimerAfter(5ms, [shared]() {
                (*shared)(Result<std::string>{"partial-aborted-output"});
              });
            }};
          },
          []() -> Result<std::string> {
            return pike::Fail(ErrorCode::kCancelled, "unexpected-immediate");
          },
          std::move(tok), AsyncCancelMode::kGracefulSettle);
    }(loop, src.Token(), cancel_calls);

    std::optional<Result<std::string>> outcome;
    AsyncOp op = pike::StartTask(
        loop, std::move(task),
        [&](Result<std::string> r) { outcome.emplace(std::move(r)); });
    CHECK_FALSE(outcome.has_value());

    src.Cancel();
    CHECK(cancel_calls == 1);
    // Must still wait for the async graceful settlement timer.
    CHECK_FALSE(outcome.has_value());

    const Status pumped = loop.RunUntil(op.op, EventLoop::Now() + 2s);
    REQUIRE(pumped.has_value());
    REQUIRE(outcome.has_value());
    REQUIRE(outcome->has_value());
    CHECK(**outcome == "partial-aborted-output");
  }
}

TEST_CASE(
    "AsyncOpAwaiter guards WeakHandle owner lifetime and detaches safely on "
    "coroutine teardown") {
  EventLoop loop;

  struct Owner {
    int multiplier{3};
    LifetimeOwner<Owner> lifetime{this};
  };

  SUBCASE("destroyed owner skips start_fn and reports kOwnerDestroyed") {
    WeakHandle<Owner> dead_weak;
    {
      Owner owner{};
      dead_weak = owner.lifetime.Weak();
    }
    bool started = false;
    std::optional<AsyncAbortReason> reason;

    auto task = [](WeakHandle<Owner> weak, bool& was_started,
                   std::optional<AsyncAbortReason>& why) -> Task<Result<int>> {
      co_return co_await AwaitAsyncOp<Result<int>>(
          std::move(weak),
          [&was_started](Owner&, auto) -> AsyncOp {
            was_started = true;
            return {};
          },
          [&why](AsyncAbortReason r) -> Result<int> {
            why = r;
            return pike::Fail(ErrorCode::kCancelled, "owner destroyed");
          });
    }(dead_weak, started, reason);

    const Result<int> res = PumpTaskResult(loop, std::move(task));
    CHECK_FALSE(started);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == ErrorCode::kCancelled);
    CHECK(reason == AsyncAbortReason::kOwnerDestroyed);
  }

  SUBCASE("live owner passes Owner reference to start_fn") {
    Owner owner{.multiplier = 7};
    auto task = [](EventLoop& ev, WeakHandle<Owner> weak) -> Task<Result<int>> {
      co_return co_await AwaitAsyncOp<Result<int>>(
          std::move(weak),
          [&ev](Owner& live,
                std::move_only_function<void(Result<int>)> done) -> AsyncOp {
            const int computed = live.multiplier * 6;
            auto shared =
                std::make_shared<std::move_only_function<void(Result<int>)>>(
                    std::move(done));
            const pike::OpId tid = ev.ScheduleTimerAfter(
                5ms, [shared, computed]() { (*shared)(computed); });
            return AsyncOp{
                .cancel = [&ev, tid]() { (void)ev.CancelTimer(tid); }};
          },
          []() -> Result<int> {
            return pike::Fail(ErrorCode::kCancelled, "cancelled");
          });
    }(loop, owner.lifetime.Weak());

    const Result<int> res = PumpTaskResult(loop, std::move(task));
    REQUIRE(res.has_value());
    CHECK(*res == 42);
  }

  SUBCASE(
      "destroying suspended coroutine detaches, cancels inner op, and ignores "
      "late callbacks") {
    CancelSource src;
    int cancel_calls = 0;
    bool completed = false;
    std::move_only_function<void(Result<int>)> late_done;

    auto task = [](CancelToken tok, int& cancels,
                   std::move_only_function<void(Result<int>)>& saved)
        -> Task<Result<int>> {
      co_return co_await AwaitAsyncOp<Result<int>>(
          [&cancels,
           &saved](std::move_only_function<void(Result<int>)> done) -> AsyncOp {
            saved = std::move(done);
            return AsyncOp{.cancel = [&cancels]() { ++cancels; }};
          },
          []() -> Result<int> {
            return pike::Fail(ErrorCode::kCancelled, "cancelled");
          },
          std::move(tok));
    }(src.Token(), cancel_calls, late_done);

    AsyncOp op = pike::StartTask(
        loop, std::move(task), [&completed](Result<int>) { completed = true; });
    CHECK(cancel_calls == 0);
    CHECK_FALSE(completed);

    // Tear down the suspended coroutine frame.
    op.Cancel();
    CHECK(cancel_calls == 1);
    CHECK_FALSE(completed);

    // Firing the cancel token AND invoking the late callback after coroutine
    // destruction must both be safe no-ops with zero dangling handle access.
    src.Cancel();
    if (late_done) {
      late_done(555);
    }
    CHECK(cancel_calls == 1);
    CHECK_FALSE(completed);
  }
}

TEST_CASE(
    "ActiveTaskSlot manages manual generation lifecycle, Clear, Cancel, and "
    "Replace") {
  ActiveTaskSlot slot;
  CHECK_FALSE(slot.Active());
  CHECK_FALSE(static_cast<bool>(slot));
  CHECK_FALSE(slot.Token().CanBeCancelled());

  const std::uint64_t g1 = slot.Begin();
  CHECK(slot.Active());
  CHECK(slot.IsCurrent(g1));
  CHECK(slot.Generation() == g1);
  CancelToken tok1 = slot.Token();
  CHECK(tok1.CanBeCancelled());
  CHECK_FALSE(tok1.IsCancelled());

  int op1_cancels = 0;
  int hook1_cancels = 0;
  slot.AttachOp(g1, AsyncOp{.cancel = [&op1_cancels]() { ++op1_cancels; }});
  slot.AttachCancel(g1, [&hook1_cancels]() { ++hook1_cancels; });

  // Beginning a second generation replaces and cancels generation 1.
  const std::uint64_t g2 = slot.Begin();
  CHECK(g2 > g1);
  CHECK_FALSE(slot.IsCurrent(g1));
  CHECK(slot.IsCurrent(g2));
  CHECK(tok1.IsCancelled());
  CHECK(op1_cancels == 1);
  CHECK(hook1_cancels == 1);

  int op2_cancels = 0;
  slot.AttachOp(g2, AsyncOp{.cancel = [&op2_cancels]() { ++op2_cancels; }});

  // Stale Clear(g1) must not disturb g2.
  slot.Clear(g1);
  CHECK(slot.Active());
  CHECK(slot.IsCurrent(g2));
  CHECK(op2_cancels == 0);

  // Clear(g2) disarms the slot without invoking cancel callbacks.
  slot.Clear(g2);
  CHECK_FALSE(slot.Active());
  CHECK(op2_cancels == 0);

  // Replace(AsyncOp) installs a new op and cancels the previous one on replace.
  int r1_cancels = 0;
  int r2_cancels = 0;
  slot.Replace(AsyncOp{.cancel = [&r1_cancels]() { ++r1_cancels; }});
  CHECK(slot.Active());
  slot.Replace(AsyncOp{.cancel = [&r2_cancels]() { ++r2_cancels; }});
  CHECK(r1_cancels == 1);
  CHECK(r2_cancels == 0);
  CHECK(slot.Active());

  // Replace with empty AsyncOp cancels and leaves slot inactive.
  slot.Replace(AsyncOp{});
  CHECK(r2_cancels == 1);
  CHECK_FALSE(slot.Active());

  // ReplaceCancel installs a cancel hook and cancels on Clear/Cancel semantics.
  int rc_cancels = 0;
  slot.ReplaceCancel([&rc_cancels]() { ++rc_cancels; });
  CHECK(slot.Active());
  slot.Cancel();
  CHECK(rc_cancels == 1);
  CHECK_FALSE(slot.Active());
}

TEST_CASE(
    "ActiveTaskSlot Start handles sync completion, async replace, chaining, "
    "and void tasks") {
  EventLoop loop;

  SUBCASE("synchronous Task<T> clears slot immediately before returning") {
    ActiveTaskSlot slot;
    std::optional<int> result;
    bool active_in_cb = true;

    (void)slot.Start(
        loop, [](CancelToken) { return ImmediateIntTask(17); },
        [&](int v) {
          active_in_cb = slot.Active();
          result = v;
        });

    REQUIRE(result.has_value());
    CHECK(*result == 17);
    CHECK_FALSE(active_in_cb);
    CHECK_FALSE(slot.Active());
  }

  SUBCASE(
      "replacing an in-flight Task cancels the superseded task and delivers "
      "only the replacement") {
    ActiveTaskSlot slot;
    bool first_token_cancelled = false;
    bool first_completed = false;
    std::optional<std::string> second_result;
    const pike::OpId done = loop.CreateOp();

    (void)slot.Start(
        loop,
        [&loop, &first_token_cancelled](CancelToken tok) {
          return DelayedStringTask(loop, 500ms, std::move(tok), "first",
                                   &first_token_cancelled);
        },
        [&](std::string) { first_completed = true; });
    CHECK(slot.Active());

    (void)slot.Start(
        loop,
        [&loop](CancelToken tok) {
          return DelayedStringTask(loop, 5ms, std::move(tok), "second");
        },
        [&](std::string value) {
          CHECK_FALSE(slot.Active());
          second_result = std::move(value);
          loop.Complete(done);
        });

    CHECK(first_token_cancelled);
    CHECK(slot.Active());

    const Status pumped = loop.RunUntil(done, EventLoop::Now() + 2s);
    REQUIRE(pumped.has_value());
    CHECK_FALSE(first_completed);
    REQUIRE(second_result.has_value());
    CHECK(*second_result == "second");
    CHECK_FALSE(slot.Active());
  }

  SUBCASE("Task<void> supports re-entrant chaining inside on_complete") {
    ActiveTaskSlot slot;
    std::vector<int> steps;
    const pike::OpId done = loop.CreateOp();

    (void)slot.Start(
        loop,
        [&loop](CancelToken tok) {
          return DelayedVoidTask(loop, 5ms, std::move(tok));
        },
        [&]() {
          steps.push_back(1);
          CHECK_FALSE(slot.Active());
          (void)slot.Start(
              loop,
              [&loop](CancelToken tok) {
                return DelayedVoidTask(loop, 5ms, std::move(tok));
              },
              [&]() {
                steps.push_back(2);
                loop.Complete(done);
              });
          CHECK(slot.Active());
        });

    const Status pumped = loop.RunUntil(done, EventLoop::Now() + 2s);
    REQUIRE(pumped.has_value());
    CHECK(steps == std::vector<int>{1, 2});
    CHECK_FALSE(slot.Active());
  }
}

TEST_CASE(
    "ActiveTaskSlot cancels on destruction and tolerates re-entrant "
    "destruction or replacement") {
  EventLoop loop;

  SUBCASE("destruction automatically cancels in-flight task") {
    bool cancelled = false;
    bool completed = false;
    {
      ActiveTaskSlot slot;
      (void)slot.Start(
          loop,
          [&loop, &cancelled](CancelToken tok) {
            return DelayedIntTask(loop, 500ms, std::move(tok), 1, &cancelled);
          },
          [&](int) { completed = true; });
      CHECK(slot.Active());
    }
    CHECK(cancelled);
    CHECK_FALSE(completed);
  }

  SUBCASE(
      "re-entrant owner destruction inside Cancel hook and on_complete is "
      "safe") {
    auto slot = std::make_unique<ActiveTaskSlot>();
    bool cancel_ran = false;
    slot->ReplaceCancel([&]() {
      cancel_ran = true;
      slot.reset();
    });
    slot->Cancel();
    CHECK(cancel_ran);
    CHECK(slot == nullptr);

    auto slot2 = std::make_unique<ActiveTaskSlot>();
    const pike::OpId done = loop.CreateOp();
    bool finished = false;
    (void)slot2->Start(
        loop,
        [&loop](CancelToken tok) {
          return DelayedIntTask(loop, 5ms, std::move(tok), 9);
        },
        [&](int v) {
          CHECK(v == 9);
          finished = true;
          slot2.reset();
          loop.Complete(done);
        });
    const Status pumped = loop.RunUntil(done, EventLoop::Now() + 2s);
    REQUIRE(pumped.has_value());
    CHECK(finished);
    CHECK(slot2 == nullptr);
  }

  SUBCASE(
      "re-entrant replacement inside Cancel hook preserves the replacement") {
    ActiveTaskSlot slot;
    int replacement_cancels = 0;
    slot.ReplaceCancel(
        [&]() { slot.ReplaceCancel([&]() { ++replacement_cancels; }); });
    slot.Cancel();
    CHECK(slot.Active());
    CHECK(replacement_cancels == 0);
    slot.Cancel();
    CHECK(replacement_cancels == 1);
    CHECK_FALSE(slot.Active());
  }
}

TEST_CASE(
    "PipeFramer frames split chunks, CRLF boundaries, and bounded lines") {
  SUBCASE(
      "handles split CRLF, empty line skipping, and multi-line chunks "
      "exceeding single-line cap") {
    PipeFramer framer{PipeFramerLimits{
        .max_inbound_line_bytes = 8U,
        .max_outbound_bytes = 64U,
        .skip_empty_lines = true,
    }};
    std::vector<std::string> lines;
    auto collect = [&lines](std::string_view line) {
      lines.emplace_back(line);
    };

    // Split CRLF across chunk boundaries, with an exact-cap 8-byte line.
    REQUIRE(framer.Feed("12345678\r", collect).has_value());
    CHECK(lines.empty());
    CHECK(framer.PendingInboundBytes() == 9U);

    REQUIRE(framer.Feed("\n\n\r\nhello", collect).has_value());
    CHECK(lines == std::vector<std::string>{"12345678"});
    CHECK(framer.PendingInboundView() == "hello");

    // Combined chunk exceeds 8 bytes, but each individual line is <= 8 bytes.
    REQUIRE(framer.Feed("!\nalpha\r\nbeta\ngamma\n", collect).has_value());
    CHECK(lines == std::vector<std::string>{"12345678", "hello!", "alpha",
                                            "beta", "gamma"});
    CHECK(framer.PendingInboundBytes() == 0U);
  }

  SUBCASE("preserves empty lines when skip_empty_lines is false") {
    PipeFramer framer{PipeFramerLimits{
        .max_inbound_line_bytes = 32U,
        .max_outbound_bytes = 32U,
        .skip_empty_lines = false,
    }};
    std::vector<std::string> lines;
    REQUIRE(framer
                .Feed("a\n\r\nb\n",
                      [&](std::string_view line) { lines.emplace_back(line); })
                .has_value());
    CHECK(lines == std::vector<std::string>{"a", "", "b"});
  }

  SUBCASE(
      "rejects oversized complete or unterminated lines with kProtocolError") {
    PipeFramer framer{PipeFramerLimits{
        .max_inbound_line_bytes = 6U,
        .max_outbound_bytes = 64U,
    }};
    std::vector<std::string> lines;

    // Unterminated prefix > 6 bytes fails and clears pending buffer.
    Status st = framer.Feed("1234567",
                            [&](std::string_view l) { lines.emplace_back(l); });
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kProtocolError);
    CHECK(framer.PendingInboundBytes() == 0U);

    // Complete line > 6 bytes in a single chunk fails after delivering valid
    // prior line.
    st = framer.Feed("ok\n1234567\nafter\n",
                     [&](std::string_view l) { lines.emplace_back(l); });
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kProtocolError);
    CHECK(lines == std::vector<std::string>{"ok"});
    CHECK(framer.PendingInboundBytes() == 0U);
  }

  SUBCASE(
      "propagates handler error immediately and tolerates owner destruction") {
    auto framer = std::make_unique<PipeFramer>();
    int calls = 0;
    const Status st = framer->Feed(
        "first\nsecond\nthird\n", [&](std::string_view line) -> Status {
          ++calls;
          if (line == "second") {
            framer.reset();
            return pike::Fail(ErrorCode::kParseError, "stop now");
          }
          return pike::Ok();
        });
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kParseError);
    CHECK(calls == 2);
    CHECK(framer == nullptr);
  }
}

TEST_CASE(
    "PipeFramer buffers outbound lines with capacity limits and non-blocking "
    "flushing") {
  SUBCASE(
      "enforces newline-free lines, outbound cap, partial writes, and cursor "
      "compaction") {
    PipeFramer framer{PipeFramerLimits{
        .max_inbound_line_bytes = 64U,
        .max_outbound_bytes = 12U,
    }};

    const Status bad_nl = framer.EnqueueLine("bad\nline");
    REQUIRE_FALSE(bad_nl.has_value());
    CHECK(bad_nl.error().code == ErrorCode::kInvalidArgument);
    CHECK_FALSE(framer.HasPendingWrite());

    REQUIRE(framer.EnqueueLine("hello").has_value());  // 6 bytes ("hello\n")
    REQUIRE(framer.EnqueueLine("world").has_value());  // 6 bytes ("world\n")
    CHECK(framer.PendingWriteBytes() == 12U);
    CHECK(framer.PendingWriteView() == "hello\nworld\n");

    // Overflow must fail closed without mutating buffered data.
    const Status overflow = framer.EnqueueLine("!");
    REQUIRE_FALSE(overflow.has_value());
    CHECK(overflow.error().code == ErrorCode::kIoError);
    CHECK(framer.PendingWriteView() == "hello\nworld\n");

    // Partial write followed by would-block (0 bytes written).
    std::string written;
    int step = 0;
    const Result<bool> partial =
        framer.Flush([&](std::string_view pending) -> Result<std::size_t> {
          ++step;
          if (step == 1) {
            written.append(pending.substr(0, 4));
            return std::size_t{4};
          }
          return std::size_t{0};
        });
    REQUIRE(partial.has_value());
    CHECK_FALSE(*partial);
    CHECK(written == "hell");
    CHECK(framer.PendingWriteView() == "o\nworld\n");
    CHECK(framer.HasPendingWrite());

    // Freed capacity allows queuing another short line before full drain.
    REQUIRE(framer.EnqueueLine("ok").has_value());  // +3 bytes = 11 <= 12
    CHECK(framer.PendingWriteBytes() == 11U);

    // Drain remaining bytes completely.
    const Result<bool> drained =
        framer.Flush([&](std::string_view pending) -> Result<std::size_t> {
          written.append(pending);
          return pending.size();
        });
    REQUIRE(drained.has_value());
    CHECK(*drained);
    CHECK_FALSE(framer.HasPendingWrite());
    CHECK(written == "hello\nworld\nok\n");

    // Writer error propagates cleanly without losing pending data.
    REQUIRE(framer.EnqueueLine("retry").has_value());
    const Result<bool> failed =
        framer.Flush([](std::string_view) -> Result<std::size_t> {
          return pike::Fail(ErrorCode::kIoError, "broken pipe");
        });
    REQUIRE_FALSE(failed.has_value());
    CHECK(failed.error().code == ErrorCode::kIoError);
    CHECK(framer.PendingWriteView() == "retry\n");

    framer.Reset();
    CHECK_FALSE(framer.HasPendingWrite());
    CHECK(framer.PendingInboundBytes() == 0U);
  }

  SUBCASE(
      "FlushToFd handles real non-blocking pipe EAGAIN backpressure and "
      "round-trips frames") {
    std::array<int, 2> raw_fds{-1, -1};
    REQUIRE(::pipe2(raw_fds.data(), O_NONBLOCK | O_CLOEXEC) == 0);
    pike::UniqueFd read_fd{raw_fds[0]};
    pike::UniqueFd write_fd{raw_fds[1]};

    constexpr std::size_t kLineCount = 400U;
    const std::string payload(
        512U, 'x');  // ~200 KiB > default 64 KiB Linux pipe buffer
    PipeFramer writer{PipeFramerLimits{
        .max_inbound_line_bytes = 4096U,
        .max_outbound_bytes = std::size_t{1} << 20,
    }};
    PipeFramer reader{PipeFramerLimits{
        .max_inbound_line_bytes = 4096U,
        .max_outbound_bytes = 4096U,
    }};

    for (std::size_t i = 0; i < kLineCount; ++i) {
      REQUIRE(
          writer.EnqueueLine(std::to_string(i) + ":" + payload).has_value());
    }

    // Invalid fd fails closed.
    const Result<bool> bad_fd = writer.FlushToFd(-1);
    REQUIRE_FALSE(bad_fd.has_value());
    CHECK(bad_fd.error().code == ErrorCode::kInvalidArgument);

    // Initial flush must hit EAGAIN before draining all ~200 KiB into the pipe.
    const Result<bool> first_flush = writer.FlushToFd(write_fd.Get());
    REQUIRE(first_flush.has_value());
    CHECK_FALSE(*first_flush);
    CHECK(writer.HasPendingWrite());

    std::vector<std::string> received;
    std::array<char, 4096> chunk{};
    bool saw_drained = false;
    for (int iter = 0;
         iter < 1000 && (!saw_drained || received.size() < kLineCount);
         ++iter) {
      for (;;) {
        const ssize_t n = ::read(read_fd.Get(), chunk.data(), chunk.size());
        if (n > 0) {
          REQUIRE(reader
                      .Feed(std::string_view{chunk.data(),
                                             static_cast<std::size_t>(n)},
                            [&](std::string_view line) {
                              received.emplace_back(line);
                            })
                      .has_value());
          continue;
        }
        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          break;
        }
        if (n == -1 && errno == EINTR) {
          continue;
        }
        FAIL("unexpected read error on test pipe");
      }
      if (!saw_drained) {
        const Result<bool> res = writer.FlushToFd(write_fd.Get());
        REQUIRE(res.has_value());
        saw_drained = *res;
      }
    }

    CHECK(saw_drained);
    CHECK_FALSE(writer.HasPendingWrite());
    REQUIRE(received.size() == kLineCount);
    CHECK(received.front() == "0:" + payload);
    CHECK(received.back() == std::to_string(kLineCount - 1U) + ":" + payload);
  }
}
