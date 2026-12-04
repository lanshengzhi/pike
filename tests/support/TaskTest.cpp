#include "TestDsl.hpp"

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

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;

Task<int> ImmAdd(int a, int b) { co_return a + b; }
Task<std::unique_ptr<int>> OwnedInt(int v) {
  co_return std::make_unique<int>(v);
}
Task<Result<int>> Checked(bool ok, int v) {
  if (!ok) co_return Fail(ErrorCode::kInvalidArgument, "bad input");
  co_return co_await ImmAdd(v, v);
}
Task<std::size_t> DeepImm(std::size_t n) {
  std::size_t t = 0;
  for (std::size_t i = 0; i < n; ++i)
    t += static_cast<std::size_t>(co_await ImmAdd(1, 0));
  co_return t;
}
Task<std::size_t> DeepSched(EventLoop& loop, std::size_t n) {
  std::size_t c = 0;
  for (std::size_t i = 0; i < n; ++i) {
    if (!(co_await Sleep(loop, 0ms)).has_value()) co_return c;
    ++c;
  }
  co_return c;
}
Task<int> DelayI(EventLoop& l, EventLoop::Milliseconds d, int v,
                 std::vector<int>& ord) {
  REQUIRE((co_await Sleep(l, d)).has_value());
  ord.push_back(v);
  co_return v;
}
Task<void> DelayV(EventLoop& l, EventLoop::Milliseconds d, int m,
                  std::vector<int>& ord) {
  REQUIRE((co_await Sleep(l, d)).has_value());
  ord.push_back(m);
  co_return;
}

}  // namespace

TEST_CASE(
    "CancelToken: inert default, active callbacks, and post-cancel fire") {
  CancelToken inert;
  CHECK_FALSE(inert.CanBeCancelled());
  CHECK_FALSE(inert.IsCancelled());
  int ic = 0;
  {
    auto r = inert.OnCancel([&] { ++ic; });
    CHECK_FALSE(static_cast<bool>(r));
  }
  CHECK(ic == 0);

  CancelSource src;
  CancelToken tok = src.Token();
  CHECK(tok.CanBeCancelled());
  CHECK_FALSE(tok.IsCancelled());
  int c1 = 0, c2 = 0, c3 = 0, late = 0;
  auto r1 = tok.OnCancel([&] { ++c1; });
  {
    auto r2 = tok.OnCancel([&] { ++c2; });
    CHECK(static_cast<bool>(r2));
  }
  auto r3 = tok.OnCancel([&] { ++c3; });
  r3.Reset();
  CHECK_FALSE(static_cast<bool>(r3));
  src.Cancel();
  src.Cancel();
  CHECK(src.IsCancelled());
  CHECK(tok.IsCancelled());
  CHECK(c1 == 1);
  CHECK(c2 == 0);
  CHECK(c3 == 0);
  auto rl = tok.OnCancel([&] { ++late; });
  CHECK_FALSE(static_cast<bool>(rl));
  CHECK(late == 1);
}

TEST_CASE("Task: composition, deep chains, Sleep, WhenAll, and self-cancel") {
  EventLoop loop;

  SUBCASE("move-only composition, errors, void tasks, and deep chains") {
    auto comp = []() -> Task<Result<int>> {
      auto ptr = co_await OwnedInt(21);
      REQUIRE(ptr != nullptr);
      PIKE_CO_ASSIGN_OR_RETURN(const int d, co_await Checked(true, *ptr));
      co_return d + 1;
    };
    const auto ok = RunTaskSync(loop, comp());
    REQUIRE(ok.has_value());
    CHECK(*ok == 43);
    CheckErr(RunTaskSync(loop, Checked(false, 5)), ErrorCode::kInvalidArgument);

    int dst = 0;
    auto assign = [](int& d) -> Task<void> {
      d = co_await ImmAdd(10, 32);
      co_return;
    };
    RunTaskSync(loop, assign(dst));
    CHECK(dst == 42);
    CHECK(RunTaskSync(loop, DeepImm(5000)) == 5000);
    CHECK(RunTaskSync(loop, DeepSched(loop, 1000)) == 1000);
  }

  SUBCASE("Sleep completion, pre/mid/op cancellation, and WhenAll") {
    CHECK(RunTaskSync(loop, Sleep(loop, 5ms)).has_value());
    CHECK(IsEventLoopIdle(loop));

    CancelSource pre;
    pre.Cancel();
    CheckErr(RunTaskSync(loop, Sleep(loop, 30s, pre.Token())),
             ErrorCode::kCancelled);
    CHECK(IsEventLoopIdle(loop));

    CancelSource mid;
    (void)loop.ScheduleTimerAfter(5ms, [&] { mid.Cancel(); });
    CheckErr(RunTaskSync(loop, Sleep(loop, 30s, mid.Token())),
             ErrorCode::kCancelled);
    CHECK(IsEventLoopIdle(loop));

    bool cb = false;
    AsyncOp sop = StartTask(loop, Sleep(loop, 30s), [&](Status) { cb = true; });
    CHECK_FALSE(IsEventLoopIdle(loop));
    sop.Cancel();
    CHECK_FALSE(cb);
    CHECK(IsEventLoopIdle(loop));

    std::vector<int> ord;
    auto comb = [](EventLoop& l,
                   auto& o) -> Task<std::tuple<int, int, std::monostate>> {
      co_return co_await WhenAll(DelayI(l, 20ms, 100, o),
                                 DelayI(l, 5ms, 200, o),
                                 DelayV(l, 10ms, 300, o));
    };
    const auto [a, b, v] = RunTaskSync(loop, comb(loop, ord));
    (void)v;
    CHECK(a == 100);
    CHECK(b == 200);
    CHECK(ord == std::vector<int>{200, 300, 100});
    CHECK(IsEventLoopIdle(loop));

    ord.clear();
    std::vector<Task<int>> vt;
    vt.push_back(DelayI(loop, 15ms, 1, ord));
    vt.push_back(DelayI(loop, 5ms, 2, ord));
    vt.push_back(ImmAdd(1, 2));
    CHECK(RunTaskSync(loop, WhenAll(std::move(vt))) ==
          std::vector<int>{1, 2, 3});
    CHECK(ord == std::vector<int>{2, 1});
    CHECK(RunTaskSync(loop, WhenAll(std::vector<Task<int>>{})).empty());

    std::vector<int> vord;
    std::vector<Task<void>> vts;
    vts.push_back(DelayV(loop, 10ms, 10, vord));
    vts.push_back(DelayV(loop, 2ms, 20, vord));
    RunTaskSync(loop, WhenAll(std::move(vts)));
    CHECK(vord == std::vector<int>{20, 10});

    ord.clear();
    auto all = [](EventLoop& l, auto& o) -> Task<std::tuple<int, int>> {
      co_return co_await WhenAll(DelayI(l, 30s, 1, o), DelayI(l, 30s, 2, o));
    };
    bool called = false;
    AsyncOp wop = StartTask(loop, all(loop, ord), [&](auto) { called = true; });
    CHECK_FALSE(IsEventLoopIdle(loop));
    wop.Cancel();
    CHECK_FALSE(called);
    CHECK(ord.empty());
    CHECK(IsEventLoopIdle(loop));
  }

  SUBCASE("re-entrant self-cancellation for value and void tasks") {
    AsyncOp op1;
    bool after = false, comp = false;
    auto c1 = [](EventLoop& l, AsyncOp& h, bool& f) -> Task<int> {
      std::vector<int> loc{10, 20, 30, 40};
      REQUIRE((co_await Sleep(l, 1ms)).has_value());
      h.Cancel();
      f = (loc[0] + loc[3] == 50);
      co_return 99;
    };
    op1 = StartTask(loop, c1(loop, op1, after), [&](int) { comp = true; });
    REQUIRE(op1.op != 0);
    REQUIRE(loop.RunUntil(op1.op, EventLoop::Now() + 5s).has_value());
    CHECK(after);
    CHECK_FALSE(comp);
    CHECK(IsEventLoopIdle(loop));

    AsyncOp op2;
    bool w1 = false, w2 = false, comp2 = false;
    auto c2 = [](EventLoop& l, AsyncOp& h, bool& f1, bool& f2) -> Task<void> {
      REQUIRE((co_await Sleep(l, 1ms)).has_value());
      f1 = true;
      h.Cancel();
      (void)co_await Sleep(l, 30s);
      f2 = true;
      co_return;
    };
    op2 = StartTask(loop, c2(loop, op2, w1, w2), [&] { comp2 = true; });
    REQUIRE(loop.RunUntil(op2.op, EventLoop::Now() + 5s).has_value());
    REQUIRE(PumpLoopFor(loop, 2ms).has_value());
    CHECK(w1);
    CHECK_FALSE(w2);
    CHECK_FALSE(comp2);
    CHECK(IsEventLoopIdle(loop));
  }
}
