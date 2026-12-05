#include "JsonTestHelpers.hpp"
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

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;

template <typename T>
T Pump(EventLoop& loop, Task<T> task, EventLoop::Milliseconds to = 5s) {
  std::optional<T> out;
  AsyncOp op =
      StartTask(loop, std::move(task), [&](T v) { out.emplace(std::move(v)); });
  if (!out) REQUIRE(loop.RunUntil(op.op, EventLoop::Now() + to).has_value());
  REQUIRE(out.has_value());
  return std::move(*out);
}

Task<int> ImmInt(int v) { co_return v; }

template <typename T>
Task<T> DelayVal(EventLoop& loop, EventLoop::Milliseconds d, CancelToken tok,
                 T val, T cancel_val, bool* flag = nullptr) {
  CancelToken::Registration reg{};
  if (flag) reg = tok.OnCancel([flag] { *flag = true; });
  const Status st = co_await Sleep(loop, d, tok);
  co_return st.has_value() ? std::move(val) : std::move(cancel_val);
}

Task<void> DelayVoid(EventLoop& loop, EventLoop::Milliseconds d,
                     CancelToken tok) {
  (void)co_await Sleep(loop, d, tok);
  co_return;
}

}  // namespace

TEST_CASE("ScopedLoopTimer: fire, cancel, re-arm, move, and self-destroy") {
  EventLoop loop;
  SUBCASE("fires callback and clears active state") {
    ScopedLoopTimer t{loop};
    CHECK_FALSE(t.Active());
    CHECK_FALSE(static_cast<bool>(t));
    CHECK(t.Id() == 0U);
    CHECK_FALSE(t.Cancel());

    const OpId done = loop.CreateOp();
    bool fired = false, active_in = true;
    t.ScheduleAfter(5ms, [&] {
      fired = true;
      active_in = t.Active();
      loop.Complete(done);
    });
    CHECK(t.Active());
    CHECK(static_cast<bool>(t));
    CHECK(t.Id() != 0U);
    REQUIRE(loop.RunUntil(done, EventLoop::Now() + 2s).has_value());
    CHECK(fired);
    CHECK_FALSE(active_in);
    CHECK_FALSE(t.Active());
    CHECK(t.Id() == 0U);
    CHECK_FALSE(t.Cancel());
  }

  SUBCASE("cancels on Reset, re-arm, dtor; move and self-destroy in callback") {
    int old_f = 0, new_f = 0, dtor_f = 0;
    const OpId sent = loop.CreateOp();
    ScopedLoopTimer st{loop};
    st.ScheduleAfter(30ms, [&] { loop.Complete(sent); });
    {
      ScopedLoopTimer t{loop};
      t.ScheduleAfter(5ms, [&] { ++old_f; });
      CHECK(t.Active());
      t.Reset();
      CHECK_FALSE(t.Active());
      CHECK_FALSE(t.Cancel());
    }
    ScopedLoopTimer re;
    re.ScheduleAfter(loop, 5ms, [&] { ++old_f; });
    re.Schedule(EventLoop::Now() + 10ms, [&] { ++new_f; });
    CHECK(re.Active());
    {
      ScopedLoopTimer eph{loop};
      eph.ScheduleAfter(5ms, [&] { ++dtor_f; });
      CHECK(eph.Active());
    }
    REQUIRE(loop.RunUntil(sent, EventLoop::Now() + 2s).has_value());
    CHECK(old_f == 0);
    CHECK(new_f == 1);
    CHECK(dtor_f == 0);
    CHECK_FALSE(re.Active());

    const OpId done = loop.CreateOp();
    int ticks = 0;
    std::optional<ScopedLoopTimer> moved;
    {
      ScopedLoopTimer orig{loop};
      orig.ScheduleAfter(5ms, [&] {
        if (++ticks == 1)
          moved->ScheduleAfter(5ms, [&] {
            ++ticks;
            moved.reset();
            loop.Complete(done);
          });
      });
      moved.emplace(std::move(orig));
      CHECK_FALSE(orig.Active());
      CHECK(moved->Active());
    }
    REQUIRE(loop.RunUntil(done, EventLoop::Now() + 2s).has_value());
    CHECK(ticks == 2);
    CHECK_FALSE(moved.has_value());
  }
}

TEST_CASE("AsyncOpAwaiter: sync/async, cancel modes, WeakHandle, teardown") {
  EventLoop loop;

  SUBCASE("sync move-only fast path and async resume ignoring duplicates") {
    int cancels = 0;
    auto t1 = [](int& c) -> Task<std::unique_ptr<int>> {
      co_return co_await AwaitAsyncOp<std::unique_ptr<int>>(
          [&c](auto done) -> AsyncOp {
            done(std::make_unique<int>(42));
            return {.cancel = [&c] { ++c; }};
          });
    }(cancels);
    auto out = Pump(loop, std::move(t1));
    REQUIRE(out != nullptr);
    CHECK(*out == 42);
    CHECK(cancels == 0);

    std::move_only_function<void(int)> saved;
    int resumes = 0;
    auto t2 = [](EventLoop& ev, auto& sv, int& rs) -> Task<int> {
      const int v =
          co_await AwaitAsyncOp<int>([&ev, &sv](auto done) -> AsyncOp {
            auto sh = std::make_shared<std::move_only_function<void(int)>>(
                std::move(done));
            sv = [sh](int x) { (*sh)(x); };
            const OpId tid = ev.ScheduleTimerAfter(5ms, [sh] {
              (*sh)(99);
              (*sh)(123);
            });
            return {.cancel = [&ev, tid] { (void)ev.CancelTimer(tid); }};
          });
      ++rs;
      co_return v;
    }(loop, saved, resumes);
    CHECK(Pump(loop, std::move(t2)) == 99);
    CHECK(resumes == 1);
    REQUIRE(static_cast<bool>(saved));
    saved(777);
    CHECK(resumes == 1);
  }

  SUBCASE("pre-cancelled, sync cancel, and async kImmediate/kGracefulSettle") {
    CancelSource pre;
    pre.Cancel();
    bool started = false;
    std::optional<AsyncAbortReason> why;
    auto tp = [](CancelToken tok, bool& st, auto& w) -> Task<Result<int>> {
      co_return co_await AwaitAsyncOp<Result<int>>(
          [&st](auto) -> AsyncOp {
            st = true;
            return {};
          },
          [&w](AsyncAbortReason r) -> Result<int> {
            w = r;
            return Fail(ErrorCode::kCancelled, "pre-cancelled");
          },
          std::move(tok));
    }(pre.Token(), started, why);
    CheckErr(Pump(loop, std::move(tp)), ErrorCode::kCancelled);
    CHECK_FALSE(started);
    CHECK(why == AsyncAbortReason::kCancelled);

    for (const bool graceful : {false, true}) {
      CAPTURE(graceful);
      CancelSource src;
      int cc = 0, rs = 0;
      auto ts = [](CancelSource& s, int& c, int& r,
                   bool gr) -> Task<Result<std::string>> {
        auto res = co_await AwaitAsyncOp<Result<std::string>>(
            [&s, &c](auto done) -> AsyncOp {
              s.Cancel();
              return {.cancel = [&c, d = std::move(done)]() mutable {
                ++c;
                d(Result<std::string>{"settled-sync"});
              }};
            },
            []() -> Result<std::string> {
              return Fail(ErrorCode::kCancelled, "sync-cancel");
            },
            s.Token(),
            gr ? AsyncCancelMode::kGracefulSettle
               : AsyncCancelMode::kImmediate);
        ++r;
        co_return res;
      }(src, cc, rs, graceful);
      const auto res = Pump(loop, std::move(ts));
      CHECK(cc == 1);
      CHECK(rs == 1);
      if (graceful) {
        REQUIRE(res.has_value());
        CHECK(*res == "settled-sync");
      } else {
        CheckErr(res, ErrorCode::kCancelled);
      }
    }

    // Async kImmediate
    {
      CancelSource src;
      int cc = 0;
      std::move_only_function<void(Result<int>)> leaked;
      auto t = [](CancelToken tok, int& c, auto& sv) -> Task<Result<int>> {
        co_return co_await AwaitAsyncOp<Result<int>>(
            [&c, &sv](auto done) -> AsyncOp {
              sv = std::move(done);
              return {.cancel = [&c] { ++c; }};
            },
            []() -> Result<int> { return Fail(ErrorCode::kCancelled, "imm"); },
            std::move(tok), AsyncCancelMode::kImmediate);
      }(src.Token(), cc, leaked);
      std::optional<Result<int>> out;
      AsyncOp op = StartTask(loop, std::move(t),
                             [&](auto r) { out.emplace(std::move(r)); });
      CHECK_FALSE(out.has_value());
      CHECK(cc == 0);
      src.Cancel();
      REQUIRE(out.has_value());
      CHECK(cc == 1);
      CheckErr(*out, ErrorCode::kCancelled);
      CHECK(loop.IsComplete(op.op));
      if (leaked) leaked(123);
    }

    // Async kGracefulSettle
    {
      CancelSource src;
      int cc = 0;
      auto t = [](EventLoop& ev, CancelToken tok,
                  int& c) -> Task<Result<std::string>> {
        co_return co_await AwaitAsyncOp<Result<std::string>>(
            [&ev, &c](auto done) -> AsyncOp {
              auto sh = std::make_shared<
                  std::move_only_function<void(Result<std::string>)>>(
                  std::move(done));
              return {.cancel = [&ev, &c, sh] {
                ++c;
                (void)ev.ScheduleTimerAfter(5ms, [sh] {
                  (*sh)(Result<std::string>{"partial-aborted-output"});
                });
              }};
            },
            []() -> Result<std::string> {
              return Fail(ErrorCode::kCancelled, "unexpected");
            },
            std::move(tok), AsyncCancelMode::kGracefulSettle);
      }(loop, src.Token(), cc);
      std::optional<Result<std::string>> out;
      AsyncOp op = StartTask(loop, std::move(t),
                             [&](auto r) { out.emplace(std::move(r)); });
      CHECK_FALSE(out.has_value());
      src.Cancel();
      CHECK(cc == 1);
      CHECK_FALSE(out.has_value());
      REQUIRE(loop.RunUntil(op.op, EventLoop::Now() + 2s).has_value());
      REQUIRE(out.has_value());
      REQUIRE(out->has_value());
      CHECK(**out == "partial-aborted-output");
    }
  }

  SUBCASE("WeakHandle dead/live owner and suspended coroutine teardown") {
    struct Owner {
      int mul{3};
      LifetimeOwner<Owner> life{this};
    };
    WeakHandle<Owner> dead;
    {
      Owner o{};
      dead = o.life.Weak();
    }
    bool started = false;
    std::optional<AsyncAbortReason> why;
    auto td = [](WeakHandle<Owner> wk, bool& st, auto& w) -> Task<Result<int>> {
      co_return co_await AwaitAsyncOp<Result<int>>(
          std::move(wk),
          [&st](Owner&, auto) -> AsyncOp {
            st = true;
            return {};
          },
          [&w](AsyncAbortReason r) -> Result<int> {
            w = r;
            return Fail(ErrorCode::kCancelled, "owner destroyed");
          });
    }(dead, started, why);
    CheckErr(Pump(loop, std::move(td)), ErrorCode::kCancelled);
    CHECK_FALSE(started);
    CHECK(why == AsyncAbortReason::kOwnerDestroyed);

    Owner live{.mul = 7};
    auto tl = [](EventLoop& ev, WeakHandle<Owner> wk) -> Task<Result<int>> {
      co_return co_await AwaitAsyncOp<Result<int>>(
          std::move(wk),
          [&ev](Owner& o, auto done) -> AsyncOp {
            const int v = o.mul * 6;
            auto sh =
                std::make_shared<std::move_only_function<void(Result<int>)>>(
                    std::move(done));
            const OpId tid = ev.ScheduleTimerAfter(5ms, [sh, v] { (*sh)(v); });
            return {.cancel = [&ev, tid] { (void)ev.CancelTimer(tid); }};
          },
          []() -> Result<int> { return Fail(ErrorCode::kCancelled, "c"); });
    }(loop, live.life.Weak());
    const auto rlive = Pump(loop, std::move(tl));
    REQUIRE(rlive.has_value());
    CHECK(*rlive == 42);

    CancelSource src;
    int cc = 0;
    bool comp = false;
    std::move_only_function<void(Result<int>)> late;
    auto tt = [](CancelToken tok, int& c, auto& sv) -> Task<Result<int>> {
      co_return co_await AwaitAsyncOp<Result<int>>(
          [&c, &sv](auto done) -> AsyncOp {
            sv = std::move(done);
            return {.cancel = [&c] { ++c; }};
          },
          []() -> Result<int> { return Fail(ErrorCode::kCancelled, "c"); },
          std::move(tok));
    }(src.Token(), cc, late);
    AsyncOp op = StartTask(loop, std::move(tt), [&](auto) { comp = true; });
    CHECK(cc == 0);
    CHECK_FALSE(comp);
    op.Cancel();
    CHECK(cc == 1);
    CHECK_FALSE(comp);
    src.Cancel();
    if (late) late(555);
    CHECK(cc == 1);
    CHECK_FALSE(comp);
  }

  SUBCASE("on_complete stays safe when clearing state->op destroys callback") {
    struct OwnedCallback {
      std::move_only_function<void(int)> done{};
      bool destroyed{false};
      bool* destroyed_out{nullptr};
      ~OwnedCallback() {
        if (destroyed_out != nullptr) *destroyed_out = true;
      }
    };
    bool cb_destroyed = false;
    auto t = [](EventLoop& ev, bool& destroyed_flag) -> Task<int> {
      co_return co_await AwaitAsyncOp<int>([&ev, &destroyed_flag](
                                               auto done) -> AsyncOp {
        auto holder = std::make_unique<OwnedCallback>();
        holder->done = std::move(done);
        holder->destroyed_out = &destroyed_flag;
        OwnedCallback* raw = holder.get();
        const OpId tid = ev.ScheduleTimerAfter(1ms, [raw] { raw->done(314); });
        return {.cancel = [&ev, tid, h = std::move(holder)]() mutable {
          (void)ev.CancelTimer(tid);
          h.reset();
        }};
      });
    }(loop, cb_destroyed);
    CHECK(Pump(loop, std::move(t)) == 314);
    CHECK(cb_destroyed);
  }
}

TEST_CASE(
    "ActiveTaskSlot: generations, Start, replace, chain, and re-entrancy") {
  EventLoop loop;

  SUBCASE("manual generations, Clear, Replace, and ReplaceCancel") {
    ActiveTaskSlot slot;
    CHECK_FALSE(slot.Active());
    CHECK_FALSE(static_cast<bool>(slot));
    CHECK_FALSE(slot.Token().CanBeCancelled());

    const auto g1 = slot.Begin();
    CHECK(slot.Active());
    CHECK(slot.IsCurrent(g1));
    CHECK(slot.Generation() == g1);
    CancelToken t1 = slot.Token();
    CHECK(t1.CanBeCancelled());
    CHECK_FALSE(t1.IsCancelled());
    int op1c = 0, hk1c = 0, op2c = 0;
    slot.AttachOp(g1, {.cancel = [&] { ++op1c; }});
    slot.AttachCancel(g1, [&] { ++hk1c; });

    const auto g2 = slot.Begin();
    CHECK(g2 > g1);
    CHECK_FALSE(slot.IsCurrent(g1));
    CHECK(slot.IsCurrent(g2));
    CHECK(t1.IsCancelled());
    CHECK(op1c == 1);
    CHECK(hk1c == 1);
    slot.AttachOp(g2, {.cancel = [&] { ++op2c; }});
    slot.Clear(g1);
    CHECK(slot.Active());
    CHECK(slot.IsCurrent(g2));
    CHECK(op2c == 0);
    slot.Clear(g2);
    CHECK_FALSE(slot.Active());
    CHECK(op2c == 0);

    int r1 = 0, r2 = 0, rc = 0;
    slot.Replace({.cancel = [&] { ++r1; }});
    CHECK(slot.Active());
    slot.Replace({.cancel = [&] { ++r2; }});
    CHECK(r1 == 1);
    CHECK(r2 == 0);
    CHECK(slot.Active());
    slot.Replace({});
    CHECK(r2 == 1);
    CHECK_FALSE(slot.Active());
    slot.ReplaceCancel([&] { ++rc; });
    CHECK(slot.Active());
    slot.Cancel();
    CHECK(rc == 1);
    CHECK_FALSE(slot.Active());
  }

  SUBCASE(
      "Start sync/replace/chain, dtor cancel, and re-entrant destroy/replace") {
    ActiveTaskSlot s;
    std::optional<int> res;
    bool act_in = true;
    (void)s.Start(
        loop, [](CancelToken) { return ImmInt(17); },
        [&](int v) {
          act_in = s.Active();
          res = v;
        });
    REQUIRE(res.has_value());
    CHECK(*res == 17);
    CHECK_FALSE(act_in);
    CHECK_FALSE(s.Active());

    bool fcan = false, fcomp = false;
    std::optional<std::string> sec;
    const OpId done = loop.CreateOp();
    (void)s.Start(
        loop,
        [&](CancelToken tok) {
          return DelayVal<std::string>(loop, 500ms, std::move(tok), "first",
                                       "cancelled", &fcan);
        },
        [&](std::string) { fcomp = true; });
    CHECK(s.Active());
    (void)s.Start(
        loop,
        [&](CancelToken tok) {
          return DelayVal<std::string>(loop, 5ms, std::move(tok), "second",
                                       "cancelled");
        },
        [&](std::string v) {
          CHECK_FALSE(s.Active());
          sec = std::move(v);
          loop.Complete(done);
        });
    CHECK(fcan);
    CHECK(s.Active());
    REQUIRE(loop.RunUntil(done, EventLoop::Now() + 2s).has_value());
    CHECK_FALSE(fcomp);
    REQUIRE(sec.has_value());
    CHECK(*sec == "second");
    CHECK_FALSE(s.Active());

    std::vector<int> steps;
    const OpId done2 = loop.CreateOp();
    (void)s.Start(
        loop,
        [&](CancelToken tok) { return DelayVoid(loop, 5ms, std::move(tok)); },
        [&] {
          steps.push_back(1);
          CHECK_FALSE(s.Active());
          (void)s.Start(
              loop,
              [&](CancelToken tok) {
                return DelayVoid(loop, 5ms, std::move(tok));
              },
              [&] {
                steps.push_back(2);
                loop.Complete(done2);
              });
          CHECK(s.Active());
        });
    REQUIRE(loop.RunUntil(done2, EventLoop::Now() + 2s).has_value());
    CHECK(steps == std::vector<int>{1, 2});
    CHECK_FALSE(s.Active());

    bool dc = false, dcomp = false;
    {
      ActiveTaskSlot eph;
      (void)eph.Start(
          loop,
          [&](CancelToken tok) {
            return DelayVal<int>(loop, 500ms, std::move(tok), 1, 0, &dc);
          },
          [&](int) { dcomp = true; });
      CHECK(eph.Active());
    }
    CHECK(dc);
    CHECK_FALSE(dcomp);

    auto sl = std::make_unique<ActiveTaskSlot>();
    bool cran = false;
    sl->ReplaceCancel([&] {
      cran = true;
      sl.reset();
    });
    sl->Cancel();
    CHECK(cran);
    CHECK(sl == nullptr);

    auto sl2 = std::make_unique<ActiveTaskSlot>();
    const OpId d3 = loop.CreateOp();
    bool fin = false;
    (void)sl2->Start(
        loop,
        [&](CancelToken tok) {
          return DelayVal<int>(loop, 5ms, std::move(tok), 9, 0);
        },
        [&](int v) {
          CHECK(v == 9);
          fin = true;
          sl2.reset();
          loop.Complete(d3);
        });
    REQUIRE(loop.RunUntil(d3, EventLoop::Now() + 2s).has_value());
    CHECK(fin);
    CHECK(sl2 == nullptr);

    ActiveTaskSlot rep;
    int rc = 0;
    rep.ReplaceCancel([&] { rep.ReplaceCancel([&] { ++rc; }); });
    rep.Cancel();
    CHECK(rep.Active());
    CHECK(rc == 0);
    rep.Cancel();
    CHECK(rc == 1);
    CHECK_FALSE(rep.Active());

    // Coroutine synchronously cancelling, replacing, or destroying the slot
    // before suspending must have its returned live AsyncOp cancelled cleanly.
    for (int mode = 0; mode < 3; ++mode) {
      CAPTURE(mode);
      auto owned = std::make_unique<ActiveTaskSlot>();
      int orphan_cancels = 0;
      int replacement_cancels = 0;
      bool completed = false;
      auto make_coro = [](int m, std::unique_ptr<ActiveTaskSlot>& slot_ref,
                          int& orphan_ref, int& repl_ref) -> Task<void> {
        if (m == 0) {
          slot_ref->Cancel();
        } else if (m == 1) {
          slot_ref->Replace({.cancel = [&repl_ref] { ++repl_ref; }});
        } else {
          slot_ref.reset();
        }
        (void)co_await AwaitAsyncOp<int>([&orphan_ref](auto) -> AsyncOp {
          return {.cancel = [&orphan_ref] { ++orphan_ref; }};
        });
      };
      (void)owned->Start(
          loop,
          [&](CancelToken) {
            return make_coro(mode, owned, orphan_cancels, replacement_cancels);
          },
          [&] { completed = true; });
      CHECK(orphan_cancels == 1);
      CHECK_FALSE(completed);
      if (mode == 1) {
        REQUIRE(owned != nullptr);
        CHECK(owned->Active());
        owned->Cancel();
        CHECK(replacement_cancels == 1);
      } else if (mode == 0) {
        REQUIRE(owned != nullptr);
        CHECK_FALSE(owned->Active());
      } else {
        CHECK(owned == nullptr);
      }
    }
  }
}

TEST_CASE("PipeFramer: inbound framing, outbound caps, and real pipe EAGAIN") {
  SUBCASE("CRLF split, empty-line toggle, oversize rejection, and error stop") {
    PipeFramer f{{.max_inbound_line_bytes = 8U,
                  .max_outbound_bytes = 64U,
                  .skip_empty_lines = true}};
    std::vector<std::string> lines;
    auto col = [&](std::string_view l) { lines.emplace_back(l); };
    REQUIRE(f.Feed("12345678\r", col).has_value());
    CHECK(lines.empty());
    CHECK(f.PendingInboundBytes() == 9U);
    REQUIRE(f.Feed("\n\n\r\nhello", col).has_value());
    CHECK(lines == std::vector<std::string>{"12345678"});
    CHECK(f.PendingInboundView() == "hello");
    REQUIRE(f.Feed("!\nalpha\r\nbeta\ngamma\n", col).has_value());
    CHECK(lines == std::vector<std::string>{"12345678", "hello!", "alpha",
                                            "beta", "gamma"});
    CHECK(f.PendingInboundBytes() == 0U);

    PipeFramer keep{{.max_inbound_line_bytes = 32U,
                     .max_outbound_bytes = 32U,
                     .skip_empty_lines = false}};
    lines.clear();
    REQUIRE(keep.Feed("a\n\r\nb\n", col).has_value());
    CHECK(lines == std::vector<std::string>{"a", "", "b"});

    PipeFramer cap{{.max_inbound_line_bytes = 6U, .max_outbound_bytes = 64U}};
    lines.clear();
    CheckErr(cap.Feed("1234567", col), ErrorCode::kProtocolError);
    CHECK(cap.PendingInboundBytes() == 0U);
    CheckErr(cap.Feed("ok\n1234567\nafter\n", col), ErrorCode::kProtocolError);
    CHECK(lines == std::vector<std::string>{"ok"});
    CHECK(cap.PendingInboundBytes() == 0U);

    auto own = std::make_unique<PipeFramer>();
    int calls = 0;
    CheckErr(own->Feed("first\nsecond\nthird\n",
                       [&](std::string_view l) -> Status {
                         ++calls;
                         if (l == "second") {
                           own.reset();
                           return Fail(ErrorCode::kParseError, "stop now");
                         }
                         return Ok();
                       }),
             ErrorCode::kParseError);
    CHECK(calls == 2);
    CHECK(own == nullptr);
  }

  SUBCASE(
      "outbound capacity, partial Flush, error preservation, and FlushToFd") {
    PipeFramer f{{.max_inbound_line_bytes = 64U, .max_outbound_bytes = 12U}};
    CheckErr(f.EnqueueLine("bad\nline"), ErrorCode::kInvalidArgument);
    CHECK_FALSE(f.HasPendingWrite());
    REQUIRE(f.EnqueueLine("hello").has_value());
    REQUIRE(f.EnqueueLine("world").has_value());
    CHECK(f.PendingWriteBytes() == 12U);
    CHECK(f.PendingWriteView() == "hello\nworld\n");
    CheckErr(f.EnqueueLine("!"), ErrorCode::kIoError);
    CHECK(f.PendingWriteView() == "hello\nworld\n");

    std::string wr;
    int step = 0;
    const auto part = f.Flush([&](std::string_view p) -> Result<std::size_t> {
      if (++step == 1) {
        wr.append(p.substr(0, 4));
        return std::size_t{4};
      }
      return std::size_t{0};
    });
    REQUIRE(part.has_value());
    CHECK_FALSE(*part);
    CHECK(wr == "hell");
    CHECK(f.PendingWriteView() == "o\nworld\n");
    CHECK(f.HasPendingWrite());
    REQUIRE(f.EnqueueLine("ok").has_value());
    CHECK(f.PendingWriteBytes() == 11U);
    const auto dr = f.Flush([&](std::string_view p) -> Result<std::size_t> {
      wr.append(p);
      return p.size();
    });
    REQUIRE(dr.has_value());
    CHECK(*dr);
    CHECK_FALSE(f.HasPendingWrite());
    CHECK(wr == "hello\nworld\nok\n");

    REQUIRE(f.EnqueueLine("retry").has_value());
    CheckErr(f.Flush([](std::string_view) -> Result<std::size_t> {
      return Fail(ErrorCode::kIoError, "broken pipe");
    }),
             ErrorCode::kIoError);
    CHECK(f.PendingWriteView() == "retry\n");
    f.Reset();
    CHECK_FALSE(f.HasPendingWrite());
    CHECK(f.PendingInboundBytes() == 0U);

    std::array<int, 2> raw{-1, -1};
    REQUIRE(::pipe2(raw.data(), O_NONBLOCK | O_CLOEXEC) == 0);
    UniqueFd rfd{raw[0]}, wfd{raw[1]};
    constexpr std::size_t kN = 400U;
    const std::string pay(512U, 'x');
    PipeFramer w{
        {.max_inbound_line_bytes = 4096U, .max_outbound_bytes = 1U << 20}};
    PipeFramer r{
        {.max_inbound_line_bytes = 4096U, .max_outbound_bytes = 4096U}};
    for (std::size_t i = 0; i < kN; ++i)
      REQUIRE(w.EnqueueLine(std::to_string(i) + ":" + pay).has_value());
    CheckErr(w.FlushToFd(-1), ErrorCode::kInvalidArgument);
    const auto fl = w.FlushToFd(wfd.Get());
    REQUIRE(fl.has_value());
    CHECK_FALSE(*fl);
    CHECK(w.HasPendingWrite());

    std::vector<std::string> rec;
    std::array<char, 4096> buf{};
    bool drained = false;
    for (int it = 0; it < 1000 && (!drained || rec.size() < kN); ++it) {
      for (;;) {
        const ssize_t n = ::read(rfd.Get(), buf.data(), buf.size());
        if (n > 0) {
          REQUIRE(
              r.Feed(std::string_view{buf.data(), static_cast<std::size_t>(n)},
                     [&](std::string_view l) { rec.emplace_back(l); })
                  .has_value());
          continue;
        }
        if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n == -1 && errno == EINTR) continue;
        FAIL("unexpected read error");
      }
      if (!drained) {
        const auto res = w.FlushToFd(wfd.Get());
        REQUIRE(res.has_value());
        drained = *res;
      }
    }
    CHECK(drained);
    CHECK_FALSE(w.HasPendingWrite());
    REQUIRE(rec.size() == kN);
    CHECK(rec.front() == "0:" + pay);
    CHECK(rec.back() == std::to_string(kN - 1U) + ":" + pay);
  }
}
