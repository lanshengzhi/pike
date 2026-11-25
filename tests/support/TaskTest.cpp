#include <doctest/doctest.h>

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace {

using pike::CancelSource;
using pike::CancelToken;
using pike::ErrorCode;
using pike::EventLoop;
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

Task<int> ImmediateAdd(int a, int b) { co_return a + b; }

Task<std::unique_ptr<int>> MakeOwnedInt(int v) {
  co_return std::make_unique<int>(v);
}

Task<Result<int>> ComputeChecked(bool ok, int v) {
  if (!ok) {
    co_return pike::Fail(ErrorCode::kInvalidArgument, "bad input");
  }
  const int doubled = co_await ImmediateAdd(v, v);
  co_return doubled;
}

Task<std::size_t> DeepSymmetricChain(std::size_t hops) {
  std::size_t total = 0;
  for (std::size_t i = 0; i < hops; ++i) {
    total += static_cast<std::size_t>(co_await ImmediateAdd(1, 0));
  }
  co_return total;
}

Task<std::size_t> DeepScheduledChain(EventLoop& loop, std::size_t hops) {
  std::size_t count = 0;
  for (std::size_t i = 0; i < hops; ++i) {
    const Status st = co_await pike::Sleep(loop, 0ms);
    if (!st.has_value()) {
      co_return count;
    }
    ++count;
  }
  co_return count;
}

Task<int> DelayedInt(EventLoop& loop, EventLoop::Milliseconds delay, int value,
                     std::vector<int>& order) {
  const Status st = co_await pike::Sleep(loop, delay);
  REQUIRE(st.has_value());
  order.push_back(value);
  co_return value;
}

Task<void> DelayedVoid(EventLoop& loop, EventLoop::Milliseconds delay,
                       int marker, std::vector<int>& order) {
  const Status st = co_await pike::Sleep(loop, delay);
  REQUIRE(st.has_value());
  order.push_back(marker);
  co_return;
}

}  // namespace

TEST_CASE(
    "CancelToken: immediate callback on pre-cancelled source, live fire, and "
    "RAII unregistration") {
  CancelToken inert;
  CHECK_FALSE(inert.CanBeCancelled());
  CHECK_FALSE(inert.IsCancelled());
  int inert_calls = 0;
  {
    auto reg = inert.OnCancel([&inert_calls]() { ++inert_calls; });
    CHECK_FALSE(static_cast<bool>(reg));
  }
  CHECK(inert_calls == 0);

  CancelSource source;
  CancelToken token = source.Token();
  CHECK(token.CanBeCancelled());
  CHECK_FALSE(token.IsCancelled());

  int first_calls = 0;
  int dropped_calls = 0;
  int reset_calls = 0;

  auto reg1 = token.OnCancel([&first_calls]() { ++first_calls; });
  {
    auto scoped_reg = token.OnCancel([&dropped_calls]() { ++dropped_calls; });
    CHECK(static_cast<bool>(scoped_reg));
  }
  auto reg3 = token.OnCancel([&reset_calls]() { ++reset_calls; });
  reg3.Reset();
  CHECK_FALSE(static_cast<bool>(reg3));

  source.Cancel();
  source.Cancel();  // Idempotent.

  CHECK(source.IsCancelled());
  CHECK(token.IsCancelled());
  CHECK(first_calls == 1);
  CHECK(dropped_calls == 0);
  CHECK(reset_calls == 0);

  // Registering on an already-cancelled token invokes immediately inline.
  int late_calls = 0;
  auto late_reg = token.OnCancel([&late_calls]() { ++late_calls; });
  CHECK_FALSE(static_cast<bool>(late_reg));
  CHECK(late_calls == 1);
}

TEST_CASE("Task: value, move-only, void, and Result propagation") {
  EventLoop loop;

  auto composed = []() -> Task<Result<int>> {
    std::unique_ptr<int> ptr = co_await MakeOwnedInt(21);
    REQUIRE(ptr != nullptr);
    PIKE_CO_ASSIGN_OR_RETURN(const int doubled,
                             co_await ComputeChecked(true, *ptr));
    co_return doubled + 1;
  };

  const Result<int> ok_res = RunTaskSync(loop, composed());
  REQUIRE(ok_res.has_value());
  CHECK(*ok_res == 43);

  const Result<int> err_res = RunTaskSync(loop, ComputeChecked(false, 5));
  REQUIRE_FALSE(err_res.has_value());
  CHECK(err_res.error().code == ErrorCode::kInvalidArgument);

  int side_effect = 0;
  auto assign_coro = [](int& dst) -> Task<void> {
    dst = co_await ImmediateAdd(10, 32);
    co_return;
  };
  RunVoidTaskSync(loop, assign_coro(side_effect));
  CHECK(side_effect == 42);
}

TEST_CASE(
    "Task: 5000 sequential co_await hops execute in constant stack via "
    "symmetric transfer") {
  EventLoop loop;
  constexpr std::size_t kHops = 5000;

  CHECK(RunTaskSync(loop, DeepSymmetricChain(kHops)) == kHops);
  CHECK(RunTaskSync(loop, DeepScheduledChain(loop, 1000)) == 1000);
}

TEST_CASE(
    "Task Sleep: timer completion, pre-cancelled token, live cancellation, and "
    "frame-destruction RAII teardown") {
  EventLoop loop;

  SUBCASE("normal timer completion") {
    const Status st = RunTaskSync(loop, pike::Sleep(loop, 5ms));
    CHECK(st.has_value());
    CHECK(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
  }

  SUBCASE("pre-cancelled token completes immediately without arming timer") {
    CancelSource src;
    src.Cancel();
    const Status st = RunTaskSync(loop, pike::Sleep(loop, 30s, src.Token()));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kCancelled);
    CHECK(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
  }

  SUBCASE("mid-sleep CancelSource::Cancel aborts early with kCancelled") {
    CancelSource src;
    (void)loop.ScheduleTimerAfter(5ms, [&src]() { src.Cancel(); });
    const Status st = RunTaskSync(loop, pike::Sleep(loop, 30s, src.Token()));
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kCancelled);
    CHECK(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
  }

  SUBCASE(
      "destroying unfinished Sleep Task cancels underlying timer via RAII") {
    bool callback_invoked = false;
    pike::AsyncOp op = pike::StartTask(
        loop, pike::Sleep(loop, 30s),
        [&callback_invoked](Status) { callback_invoked = true; });
    CHECK_FALSE(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
    op.Cancel();
    CHECK_FALSE(callback_invoked);
    CHECK(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
  }
}

TEST_CASE(
    "Task WhenAll: tuple and vector concurrency, out-of-order completion, void "
    "tasks, and RAII teardown") {
  EventLoop loop;

  SUBCASE("variadic tuple WhenAll preserves result positions") {
    std::vector<int> completion_order;
    auto combined = [](EventLoop& l, std::vector<int>& ord)
        -> Task<std::tuple<int, int, std::monostate>> {
      co_return co_await pike::WhenAll(DelayedInt(l, 20ms, 100, ord),
                                       DelayedInt(l, 5ms, 200, ord),
                                       DelayedVoid(l, 10ms, 300, ord));
    };

    const auto [a, b, v] = RunTaskSync(loop, combined(loop, completion_order));
    (void)v;
    CHECK(a == 100);
    CHECK(b == 200);
    CHECK(completion_order == std::vector<int>{200, 300, 100});
    CHECK(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
  }

  SUBCASE("vector WhenAll handles non-empty, empty, and void task vectors") {
    std::vector<int> order;
    std::vector<Task<int>> tasks;
    tasks.push_back(DelayedInt(loop, 15ms, 1, order));
    tasks.push_back(DelayedInt(loop, 5ms, 2, order));
    tasks.push_back(ImmediateAdd(1, 2));

    const std::vector<int> values =
        RunTaskSync(loop, pike::WhenAll(std::move(tasks)));
    CHECK(values == std::vector<int>{1, 2, 3});
    CHECK(order == std::vector<int>{2, 1});

    std::vector<Task<int>> empty_tasks;
    CHECK(RunTaskSync(loop, pike::WhenAll(std::move(empty_tasks))).empty());

    std::vector<int> void_order;
    std::vector<Task<void>> void_tasks;
    void_tasks.push_back(DelayedVoid(loop, 10ms, 10, void_order));
    void_tasks.push_back(DelayedVoid(loop, 2ms, 20, void_order));
    RunVoidTaskSync(loop, pike::WhenAll(std::move(void_tasks)));
    CHECK(void_order == std::vector<int>{20, 10});
  }

  SUBCASE("cancelling unfinished WhenAll tears down all suspended branches") {
    std::vector<int> order;
    auto all = [](EventLoop& l,
                  std::vector<int>& ord) -> Task<std::tuple<int, int>> {
      co_return co_await pike::WhenAll(DelayedInt(l, 30s, 1, ord),
                                       DelayedInt(l, 30s, 2, ord));
    };
    bool called = false;
    pike::AsyncOp op =
        pike::StartTask(loop, all(loop, order),
                        [&called](std::tuple<int, int>) { called = true; });
    CHECK_FALSE(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
    op.Cancel();
    CHECK_FALSE(called);
    CHECK(order.empty());
    CHECK(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
  }
}

TEST_CASE(
    "Task StartTask: re-entrant self-cancellation after Sleep wakeup never "
    "destroys active coroutine frame") {
  EventLoop loop;

  SUBCASE(
      "value Task wakes from Sleep and cancels its own AsyncOp before "
      "co_return") {
    pike::AsyncOp self_op;
    bool ran_after_self_cancel = false;
    bool on_complete_invoked = false;

    auto self_cancelling = [](EventLoop& l, pike::AsyncOp& handle_ref,
                              bool& post_cancel_flag) -> Task<int> {
      std::vector<int> frame_local{10, 20, 30, 40};
      const Status st = co_await pike::Sleep(l, 1ms);
      REQUIRE(st.has_value());
      handle_ref.Cancel();
      // Frame-local storage must remain alive until co_return finishes!
      post_cancel_flag = (frame_local[0] + frame_local[3] == 50);
      co_return 99;
    };

    self_op = pike::StartTask(
        loop, self_cancelling(loop, self_op, ran_after_self_cancel),
        [&on_complete_invoked](int) { on_complete_invoked = true; });
    const pike::OpId op_id = self_op.op;
    REQUIRE(op_id != 0);

    const Status pumped = loop.RunUntil(op_id, EventLoop::Now() + 5s);
    REQUIRE(pumped.has_value());
    CHECK(ran_after_self_cancel);
    CHECK_FALSE(on_complete_invoked);
    CHECK(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
  }

  SUBCASE(
      "void Task wakes from Sleep, cancels own AsyncOp, and suspends again") {
    pike::AsyncOp self_op;
    bool woke_once = false;
    bool woke_second_sleep = false;
    bool on_complete_invoked = false;

    auto self_cancel_then_resuspend = [](EventLoop& l,
                                         pike::AsyncOp& handle_ref, bool& first,
                                         bool& second) -> Task<void> {
      const Status st = co_await pike::Sleep(l, 1ms);
      REQUIRE(st.has_value());
      first = true;
      handle_ref.Cancel();
      (void)co_await pike::Sleep(l, 30s);
      second = true;
      co_return;
    };

    self_op = pike::StartTask(
        loop,
        self_cancel_then_resuspend(loop, self_op, woke_once, woke_second_sleep),
        [&on_complete_invoked]() { on_complete_invoked = true; });
    const pike::OpId op_id = self_op.op;
    REQUIRE(loop.RunUntil(op_id, EventLoop::Now() + 5s).has_value());

    // Pump one extra tick so deferred post-suspend cleanup runs off-stack.
    const pike::OpId drain = loop.CreateOp();
    (void)loop.ScheduleTimerAfter(2ms,
                                  [&loop, drain]() { loop.Complete(drain); });
    REQUIRE(loop.RunUntil(drain, EventLoop::Now() + 5s).has_value());

    CHECK(woke_once);
    CHECK_FALSE(woke_second_sleep);
    CHECK_FALSE(on_complete_invoked);
    CHECK(loop.DescribePending().starts_with(
        "EventLoop pending state: 0 pending ops, 0 timers, 0 watched fds"));
  }
}
