#include "PropertyTest.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/ai/ToolEffect.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/OffloadPool.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace workspace_publication_settle_test {

using namespace std::chrono_literals;
using namespace pike::test::property;
using pike::CancelToken;
using pike::EventLoop;
using pike::OffloadPool;
using pike::ai::ToolEffect;
using pike::test::ReadFileOrEmpty;
using pike::test::TempDir;
using pike::test::TryWriteFile;

constexpr std::string_view kBeforeBytes = "before-body";
constexpr std::string_view kAfterBytes = "after-body";
constexpr EventLoop::Milliseconds kSettleBound{15};

// Test-controlled stand-in for a staged temp file plus atomic `rename` syscall
// boundary: staging can be cancelled and cleaned up, while an in-flight rename
// proceeds once released by the test (late even, after a timeout). All pause
// state lives in this test-owned object, never in Pike code.
struct WorkCtx {
  std::string target{};
  std::string tmp_path{};
  std::mutex mu{};
  std::condition_variable cv{};
  bool allow_stage_exit{false};
  bool release_rename{false};
  std::atomic<bool> staged{false};
  std::atomic<bool> at_rename_gate{false};
  std::atomic<bool> done_atomic{false};
};

std::shared_ptr<WorkCtx> MakeWork(const std::string& dir) {
  auto ctx = std::make_shared<WorkCtx>();
  ctx->target = dir + "/target.txt";
  ctx->tmp_path = dir + "/.pike-tmp-target";
  return ctx;
}

pike::Result<std::string> RunStagedPublication(std::shared_ptr<WorkCtx> ctx,
                                               CancelToken token) {
  if (!TryWriteFile(ctx->tmp_path, kAfterBytes)) {
    ctx->done_atomic.store(true, std::memory_order_release);
    return pike::Fail(pike::ErrorCode::kIoError, "stage write failed");
  }
  ctx->staged.store(true, std::memory_order_release);

  std::unique_lock<std::mutex> lock(ctx->mu);
  ctx->cv.wait(lock,
               [&] { return ctx->allow_stage_exit || token.IsCancelled(); });
  if (token.IsCancelled()) {
    lock.unlock();
    (void)::unlink(ctx->tmp_path.c_str());
    lock.lock();
    ctx->done_atomic.store(true, std::memory_order_release);
    ctx->cv.notify_all();
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }

  // Inside an in-flight rename: cancellation is not observed until syscall
  // completion, so a slow filesystem can outlive the caller's wait bound.
  ctx->at_rename_gate.store(true, std::memory_order_release);
  ctx->cv.notify_all();
  ctx->cv.wait(lock, [&] { return ctx->release_rename; });
  lock.unlock();

  const int rc = ::rename(ctx->tmp_path.c_str(), ctx->target.c_str());
  lock.lock();
  ctx->done_atomic.store(true, std::memory_order_release);
  ctx->cv.notify_all();
  if (rc != 0) {
    return pike::Fail(pike::ErrorCode::kIoError, "rename failed");
  }
  return std::string{"wrote"};
}

struct ObservedOutcome {
  bool success{false};
  ToolEffect effect{ToolEffect::kUnknown};
  pike::ErrorCode code{pike::ErrorCode::kUnknown};

  bool operator==(const ObservedOutcome&) const = default;
};

ObservedOutcome ClassifyPublicationResult(pike::Result<std::string> res) {
  if (res.has_value()) {
    return {.success = true,
            .effect = ToolEffect::kTookEffect,
            .code = pike::ErrorCode::kUnknown};
  }
  const pike::ErrorCode code = res.error().code;
  if (code == pike::ErrorCode::kCancelled) {
    return {.success = false,
            .effect = ToolEffect::kDefinitelyNoEffect,
            .code = code};
  }
  return {.success = false, .effect = ToolEffect::kUnknown, .code = code};
}

struct ReportBox {
  std::optional<ObservedOutcome> outcome{};
  int report_count{0};
  EventLoop::Clock::time_point report_time{};
};

pike::AsyncOp StartSettledJob(EventLoop& loop, OffloadPool& pool,
                              const std::shared_ptr<WorkCtx>& ctx,
                              CancelToken token,
                              const std::weak_ptr<ReportBox>& weak_box) {
  return pike::StartTask(loop,
                         pool.RunSettled(
                             [ctx, token]() -> pike::Result<std::string> {
                               return RunStagedPublication(ctx, token);
                             },
                             token, kSettleBound),
                         [weak_box](pike::Result<std::string> res) mutable {
                           const auto box = weak_box.lock();
                           if (!box) return;
                           const auto now = EventLoop::Now();
                           ++box->report_count;
                           if (!box->outcome.has_value()) {
                             box->outcome =
                                 ClassifyPublicationResult(std::move(res));
                             box->report_time = now;
                           }
                         });
}

template <typename Pred>
bool PumpCond(EventLoop& loop, Pred pred, std::chrono::milliseconds timeout) {
  const auto deadline = EventLoop::DeadlineAfter(timeout);
  while (!pred() && EventLoop::Now() < deadline) {
    (void)pike::test::PumpTick(loop, deadline, std::chrono::milliseconds{1});
  }
  return pred();
}

void AdvanceLoop(EventLoop& loop, std::chrono::milliseconds ms) {
  (void)pike::test::PumpUntil(loop, [] { return false; }, ms);
}

void WakeStagingGate(const std::shared_ptr<WorkCtx>& ctx, bool open) {
  {
    std::lock_guard<std::mutex> lock(ctx->mu);
    if (open) ctx->allow_stage_exit = true;
  }
  ctx->cv.notify_all();
}

void WakeRenameGate(const std::shared_ptr<WorkCtx>& ctx, bool open) {
  {
    std::lock_guard<std::mutex> lock(ctx->mu);
    if (open) ctx->release_rename = true;
  }
  ctx->cv.notify_all();
}

void CancelWithGateWakeup(pike::CancelSource& cs,
                          const std::shared_ptr<WorkCtx>& ctx) {
  cs.Cancel();
  {
    std::lock_guard<std::mutex> lock(ctx->mu);
  }
  ctx->cv.notify_all();
}

bool TempFilePresent(const std::shared_ptr<WorkCtx>& ctx) {
  return ::access(ctx->tmp_path.c_str(), F_OK) == 0;
}

// Model of operator-visible controls, checked independently against real file
// bytes on disk and worker timing. Invariants hold whichever side wins a race.
enum class PubOp : std::uint8_t {
  kStart,
  kLeaveStaging,
  kCancel,
  kCompleteRename,
  kWaitPastSettleBound,
};

std::string DescribePubOp(const PubOp& op) {
  switch (op) {
    case PubOp::kStart:
      return "start";
    case PubOp::kLeaveStaging:
      return "leave_staging";
    case PubOp::kCancel:
      return "cancel";
    case PubOp::kCompleteRename:
      return "complete_rename";
    case PubOp::kWaitPastSettleBound:
      return "wait_past_settle_bound";
  }
  return "unknown";
}

struct PubModel {
  EventLoop& loop;
  OffloadPool& pool;
  std::shared_ptr<WorkCtx> ctx;
  std::shared_ptr<ReportBox> box{std::make_shared<ReportBox>()};
  pike::CancelSource cs{};
  pike::AsyncOp task_op{};
  bool started{false};
  bool worker_may_run{false};
  bool cancel_requested{false};
  bool bound_slept{false};
  EventLoop::Clock::time_point cancel_time{};

  PubModel(EventLoop& l, OffloadPool& p, std::shared_ptr<WorkCtx> c)
      : loop(l), pool(p), ctx(std::move(c)) {
    TryWriteFile(ctx->target, kBeforeBytes);
  }

  void Apply(PubOp op) {
    switch (op) {
      case PubOp::kStart:
        if (!started) {
          started = true;
          worker_may_run = !cancel_requested;
          task_op = StartSettledJob(loop, pool, ctx, cs.Token(), box);
        }
        break;
      case PubOp::kLeaveStaging: {
        WakeStagingGate(ctx, true);
        std::unique_lock<std::mutex> lock(ctx->mu);
        ctx->cv.wait_for(lock, 50ms, [&] {
          return ctx->at_rename_gate.load() || ctx->done_atomic.load();
        });
        break;
      }
      case PubOp::kCancel:
        if (!cancel_requested) {
          cancel_time = EventLoop::Now();
          cancel_requested = true;
          CancelWithGateWakeup(cs, ctx);
        }
        break;
      case PubOp::kCompleteRename:
        WakeRenameGate(ctx, true);
        break;
      case PubOp::kWaitPastSettleBound:
        if (started && cancel_requested && !box->outcome.has_value() &&
            !ctx->done_atomic.load() && !bound_slept) {
          bound_slept = true;
          (void)PumpCond(
              loop, [&] { return box->outcome.has_value(); },
              kSettleBound + 20ms);
          return;
        }
        break;
    }
  }

  std::optional<std::string> CheckInvariants() const {
    if (box->report_count > 1) {
      return std::string{"outcome reported more than once"};
    }
    if (!box->outcome.has_value()) return std::nullopt;
    const ObservedOutcome& r = *box->outcome;
    const std::string disk = ReadFileOrEmpty(ctx->target);
    if (r.success && r.effect != ToolEffect::kTookEffect) {
      return std::string{"success reported with non-published effect kind"};
    }
    if (r.effect == ToolEffect::kTookEffect &&
        (disk != kAfterBytes || !r.success)) {
      return std::string{
          "reported took_effect without published bytes on disk"};
    }
    if ((r.effect == ToolEffect::kDefinitelyNoEffect ||
         r.effect == ToolEffect::kNotStarted) &&
        (r.success || disk != kBeforeBytes)) {
      return std::string{"reported no effect when bytes changed or succeeded"};
    }
    if (r.code == pike::ErrorCode::kTimeout) {
      if (r.effect != ToolEffect::kUnknown || r.success) {
        return std::string{"timeout report must carry unknown effect"};
      }
      if (!cancel_requested) {
        return std::string{"timeout reported without cancellation"};
      }
      if (box->report_time < cancel_time + kSettleBound) {
        return std::string{"timeout reported before bounded settle wait"};
      }
    }
    return std::nullopt;
  }

  std::optional<std::string> DrainAndCheck() {
    WakeStagingGate(ctx, true);
    WakeRenameGate(ctx, true);
    if (started) {
      const bool settled = PumpCond(
          loop,
          [&] {
            // A cancelled queued write can settle without ever entering its
            // worker. If staging began, require physical completion as before.
            if (!box->outcome) return false;
            if (box->outcome->code == pike::ErrorCode::kCancelled &&
                !ctx->staged.load()) {
              worker_may_run = false;
            }
            return !worker_may_run || ctx->done_atomic.load();
          },
          2s);
      if (!settled || !box->outcome.has_value()) {
        return std::string{"outcome failed to settle within bounded drain"};
      }
      if (worker_may_run && !ctx->done_atomic.load()) {
        return std::string{
            "outcome reported before worker finished without timeout"};
      }
      if (!worker_may_run && ctx->staged.load()) {
        return std::string{"pre-start cancelled job staged a file anyway"};
      }
    }
    task_op.Cancel();
    if (auto bad = CheckInvariants()) return bad;
    if (ctx->done_atomic.load() && TempFilePresent(ctx)) {
      return std::string{"staged temp file leaked after worker finished"};
    }
    return std::nullopt;
  }
};

std::optional<std::string> RunPubSequence(EventLoop& loop, OffloadPool& pool,
                                          const std::vector<PubOp>& ops) {
  TempDir dir;
  PubModel model{loop, pool, MakeWork(dir.Path())};
  for (const PubOp op : ops) {
    model.Apply(op);
    if (auto bad = model.CheckInvariants()) return bad;
  }
  return model.DrainAndCheck();
}

}  // namespace workspace_publication_settle_test

TEST_CASE("Offload settle cancelled before start never runs work") {
  using namespace workspace_publication_settle_test;
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2);
  REQUIRE(pool.has_value());
  TempDir dir;
  const auto ctx = MakeWork(dir.Path());
  REQUIRE(TryWriteFile(ctx->target, kBeforeBytes));
  pike::CancelSource cs;
  cs.Cancel();
  const auto box = std::make_shared<ReportBox>();

  pike::AsyncOp task_op = StartSettledJob(loop, **pool, ctx, cs.Token(), box);
  REQUIRE(pike::test::PumpUntil(
      loop, [&] { return box->outcome.has_value(); }, 2s));
  AdvanceLoop(loop, 20ms);

  CHECK(box->report_count == 1);
  CHECK_FALSE(box->outcome->success);
  CHECK(box->outcome->code == pike::ErrorCode::kCancelled);
  CHECK(box->outcome->effect == ToolEffect::kDefinitelyNoEffect);
  CHECK_FALSE(ctx->staged.load());
  CHECK(ReadFileOrEmpty(ctx->target) == kBeforeBytes);
  CHECK_FALSE(TempFilePresent(ctx));
  task_op.Cancel();
}

TEST_CASE("Offload settle before publication cleans up and reports no effect") {
  using namespace workspace_publication_settle_test;
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2);
  REQUIRE(pool.has_value());
  TempDir dir;
  const auto ctx = MakeWork(dir.Path());
  REQUIRE(TryWriteFile(ctx->target, kBeforeBytes));
  pike::CancelSource cs;
  const auto box = std::make_shared<ReportBox>();

  pike::AsyncOp task_op = StartSettledJob(loop, **pool, ctx, cs.Token(), box);
  REQUIRE(pike::test::PumpUntil(loop, [&] { return ctx->staged.load(); }, 2s));
  CancelWithGateWakeup(cs, ctx);
  REQUIRE(pike::test::PumpUntil(
      loop, [&] { return box->outcome.has_value() && ctx->done_atomic.load(); },
      2s));
  AdvanceLoop(loop, 20ms);

  CHECK(box->report_count == 1);
  CHECK_FALSE(box->outcome->success);
  CHECK(box->outcome->effect == ToolEffect::kDefinitelyNoEffect);
  CHECK(ReadFileOrEmpty(ctx->target) == kBeforeBytes);
  CHECK_FALSE(TempFilePresent(ctx));
  task_op.Cancel();
}

TEST_CASE(
    "Offload settle reports published write when rename completes in wait") {
  using namespace workspace_publication_settle_test;
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2);
  REQUIRE(pool.has_value());
  TempDir dir;
  const auto ctx = MakeWork(dir.Path());
  REQUIRE(TryWriteFile(ctx->target, kBeforeBytes));
  pike::CancelSource cs;
  const auto box = std::make_shared<ReportBox>();

  pike::AsyncOp task_op = StartSettledJob(loop, **pool, ctx, cs.Token(), box);
  WakeStagingGate(ctx, true);
  REQUIRE(pike::test::PumpUntil(
      loop, [&] { return ctx->at_rename_gate.load(); }, 2s));
  cs.Cancel();
  AdvanceLoop(loop, 10ms);
  REQUIRE_FALSE(box->outcome.has_value());

  WakeRenameGate(ctx, true);
  REQUIRE(pike::test::PumpUntil(
      loop, [&] { return box->outcome.has_value() && ctx->done_atomic.load(); },
      2s));

  CHECK(box->report_count == 1);
  CHECK(box->outcome->success);
  CHECK(box->outcome->effect == ToolEffect::kTookEffect);
  CHECK(ReadFileOrEmpty(ctx->target) == kAfterBytes);
  CHECK_FALSE(TempFilePresent(ctx));
  task_op.Cancel();
}

TEST_CASE("Offload settle reports timeout after bound and ignores late write") {
  using namespace workspace_publication_settle_test;
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2);
  REQUIRE(pool.has_value());
  TempDir dir;
  const auto ctx = MakeWork(dir.Path());
  REQUIRE(TryWriteFile(ctx->target, kBeforeBytes));
  pike::CancelSource cs;
  const auto box = std::make_shared<ReportBox>();

  pike::AsyncOp task_op = StartSettledJob(loop, **pool, ctx, cs.Token(), box);
  WakeStagingGate(ctx, true);
  REQUIRE(pike::test::PumpUntil(
      loop, [&] { return ctx->at_rename_gate.load(); }, 2s));
  const auto cancel_started = EventLoop::Now();
  cs.Cancel();
  REQUIRE(pike::test::PumpUntil(
      loop, [&] { return box->outcome.has_value(); }, 2s));

  REQUIRE(box->outcome.has_value());
  CHECK(box->report_time - cancel_started >= kSettleBound);
  CHECK(box->report_count == 1);
  CHECK_FALSE(box->outcome->success);
  CHECK(box->outcome->effect == ToolEffect::kUnknown);
  CHECK(box->outcome->code == pike::ErrorCode::kTimeout);
  CHECK(ReadFileOrEmpty(ctx->target) == kBeforeBytes);
  const ObservedOutcome first_report = *box->outcome;

  // Late completion lands on disk after timeout, yet never overwrites or
  // re-delivers the already reported unknown outcome.
  WakeRenameGate(ctx, true);
  REQUIRE(
      pike::test::PumpUntil(loop, [&] { return ctx->done_atomic.load(); }, 2s));
  AdvanceLoop(loop, 50ms);
  CHECK(ReadFileOrEmpty(ctx->target) == kAfterBytes);
  CHECK(box->report_count == 1);
  CHECK(box->outcome.value_or(ObservedOutcome{}) == first_report);
  task_op.Cancel();
}

TEST_CASE(
    "Destroying awaiting coroutine detaches settle from late completion") {
  using namespace workspace_publication_settle_test;
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2);
  REQUIRE(pool.has_value());
  TempDir dir;
  const auto ctx = MakeWork(dir.Path());
  REQUIRE(TryWriteFile(ctx->target, kBeforeBytes));
  pike::CancelSource cs;
  const auto box = std::make_shared<ReportBox>();

  pike::AsyncOp task_op = StartSettledJob(loop, **pool, ctx, cs.Token(), box);
  WakeStagingGate(ctx, true);
  REQUIRE(pike::test::PumpUntil(
      loop, [&] { return ctx->at_rename_gate.load(); }, 2s));
  task_op.Cancel();
  AdvanceLoop(loop, 10ms);
  WakeRenameGate(ctx, true);
  REQUIRE(
      pike::test::PumpUntil(loop, [&] { return ctx->done_atomic.load(); }, 2s));
  AdvanceLoop(loop, 50ms);

  CHECK(box->report_count == 0);
  CHECK_FALSE(box->outcome.has_value());
  CHECK(ReadFileOrEmpty(ctx->target) == kAfterBytes);
}

TEST_CASE("Property: cancellation and publication agree with reported effect") {
  using namespace workspace_publication_settle_test;
  EventLoop loop;
  auto pool = OffloadPool::Create(loop, 2);
  REQUIRE(pool.has_value());

  const Property<PubOp> prop{
      .generate = [](Rng& rng) -> PubOp {
        return static_cast<PubOp>(rng.Below(5U));
      },
      .run =
          [&](const std::vector<PubOp>& ops) {
            return RunPubSequence(loop, **pool, ops);
          },
      .print = DescribePubOp,
  };
  Check(prop, Budget{.runs = 32, .max_ops = 12});

  // Every short sequence starting a job over the remaining four controls,
  // including cancel-before-gate, cancel-inside-rename, stuck timeout and late
  // completion after unknown. Depth 4 after start covers 4 actions in flight.
  const std::vector<PubOp> controls{PubOp::kLeaveStaging, PubOp::kCancel,
                                    PubOp::kCompleteRename,
                                    PubOp::kWaitPastSettleBound};
  CheckExhaustive(prop, controls, Bound{.depth = 4}, {PubOp::kStart});
}
