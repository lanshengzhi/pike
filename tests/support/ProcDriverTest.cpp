#include "ProcTestHelpers.hpp"
#include "PropertyTest.hpp"
#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/support/ProcDriver.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace pike;
using namespace pike::test;
using ER = ProcDriver::ExitReason;
using St = ProcDriver::Stream;

struct Cap {
  ProcDriver::Outcome out{};
  bool done{false};
  int calls{0};
};

ProcDriver::ExitCallback OnExit(Cap& c) {
  return [&c](OpId, const ProcDriver::Outcome& o) {
    c.out = o;
    c.done = true;
    ++c.calls;
  };
}

bool NotAlive(long pid) {
  std::FILE* f =
      std::fopen(("/proc/" + std::to_string(pid) + "/stat").c_str(), "re");
  if (!f) return true;
  char buf[512];
  const std::size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  buf[n] = '\0';
  const char* rp = std::strrchr(buf, ')');
  return !rp || !rp[1] || !rp[2] || rp[2] == 'Z' || rp[2] == 'X';
}

bool WaitDead(long pid, std::chrono::milliseconds grace = 2s) {
  const auto dl = std::chrono::steady_clock::now() + grace;
  while (std::chrono::steady_clock::now() < dl && !NotAlive(pid))
    std::this_thread::sleep_for(5ms);
  return NotAlive(pid);
}

long OpenFds() {
  DIR* d = ::opendir("/proc/self/fd");
  if (!d) return -1;
  long n = 0;
  while (dirent* e = ::readdir(d))
    if (e->d_name[0] != '.') ++n;
  ::closedir(d);
  return n;
}

void CheckReapedClean(EventLoop& loop, long fds0) {
  PumpUntilChildrenReaped(loop);
  int st = 0;
  errno = 0;
  CHECK(::waitpid(-1, &st, WNOHANG) == -1);
  CHECK(errno == ECHILD);
  CHECK(OpenFds() == fds0);
}

volatile sig_atomic_t g_usr1 = 0;
void Usr1Handler(int) { g_usr1 = g_usr1 + 1; }

struct SignalGuard {
  struct sigaction u1{}, u2{};
  sigset_t mask{};
  SignalGuard() {
    ::sigaction(SIGUSR1, nullptr, &u1);
    ::sigaction(SIGUSR2, nullptr, &u2);
    ::pthread_sigmask(SIG_SETMASK, nullptr, &mask);
  }
  ~SignalGuard() {
    ::sigaction(SIGUSR1, &u1, nullptr);
    ::sigaction(SIGUSR2, &u2, nullptr);
    ::pthread_sigmask(SIG_SETMASK, &mask, nullptr);
  }
};

}  // namespace

TEST_CASE("ProcDriver: exit/signal, streaming, limits, merged stderr, stdin") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds0 = OpenFds();
  REQUIRE(fds0 >= 0);

  SUBCASE("exit code, signal, concurrency with timers, limits, and retention") {
    const auto r1 =
        RunCmd(loop, procs,
               {"/bin/sh", "-c", "printf 'out'; printf 'err' >&2; exit 7"}, {},
               {}, 5s);
    CHECK(r1.reason == ER::kExited);
    CHECK(r1.exit_code == 7);
    CHECK(r1.stdout_data == "out");
    CHECK(r1.stderr_data == "err");

    const auto sig =
        RunCmd(loop, procs, {"/bin/sh", "-c", "kill -9 $$"}, {}, {}, 5s);
    CHECK(sig.reason == ER::kSignaled);
    CHECK(sig.term_signal == SIGKILL);

    std::vector<std::string> evs;
    const auto base = EventLoop::Now();
    Cap ca, cb;
    // Each step starts the next, so the order holds however slowly the child
    // starts: a1 arrives, the timer fires while the child waits, then a2.
    OpId aop = 0;
    auto sa = procs.Spawn(
        {"/bin/sh", "-c", "printf 'a1'; read -r _; printf 'a2'"},
        {.stdin_pipe = true},
        [&](St, std::string_view d) {
          evs.push_back("A:" + std::string(d));
          if (d != "a1") return;
          (void)loop.ScheduleTimerAfter(10ms, [&] {
            evs.push_back("timer");
            CHECK(procs.WriteStdin(aop, "\n").has_value());
          });
        },
        OnExit(ca));
    auto sb = procs.Spawn({"/bin/sh", "-c", "printf 'b1' >&2; exit 5"}, {}, {},
                          OnExit(cb));
    REQUIRE(sa.has_value());
    REQUIRE(sb.has_value());
    aop = *sa;
    REQUIRE(loop.RunUntil(*sa, base + 5s).has_value());
    REQUIRE(loop.RunUntil(*sb, base + 5s).has_value());
    CHECK(cb.out.exit_code == 5);
    CHECK(cb.out.stderr_data == "b1");
    CHECK_FALSE(procs.Cancel(*sa));
    CHECK(evs == std::vector<std::string>{"A:a1", "timer", "A:a2"});

    constexpr std::size_t kCap = 4096;
    std::size_t cbo = 0, cbe = 0;
    Cap cc;
    auto sc = procs.Spawn(
        {"/bin/sh", "-c",
         "awk 'BEGIN{for(i=0;i<100000;i++)printf \"O\"}'; awk "
         "'BEGIN{for(i=0;i<100000;i++)printf \"E\"}' >&2"},
        {.max_output_bytes = kCap},
        [&](St s, std::string_view d) {
          (s == St::kStdout ? cbo : cbe) += d.size();
        },
        OnExit(cc));
    REQUIRE(loop.RunUntil(*sc, EventLoop::Now() + 5s).has_value());
    CHECK(cc.out.stdout_data == std::string(kCap, 'O'));
    CHECK(cc.out.stderr_data == std::string(kCap, 'E'));
    CHECK(cc.out.stdout_truncated);
    CHECK(cbo == kCap);
    CHECK(cbe == kCap);

    Cap cf;
    auto sf = procs.Spawn({"/usr/bin/yes"}, {.max_output_bytes = kCap}, {},
                          OnExit(cf));
    bool tf = false;
    (void)loop.ScheduleTimer(EventLoop::Now() + 80ms, [&] {
      tf = true;
      CHECK(procs.Cancel(*sf));
    });
    REQUIRE(loop.RunUntil(*sf, EventLoop::Now() + 5s).has_value());
    CHECK(tf);
    CHECK(cf.out.reason == ER::kCancelled);

    std::string deliv;
    Cap cr;
    auto sr = procs.Spawn(
        {"/bin/sh", "-c",
         "i=0; while [ $i -lt 200 ]; do printf '0123456789'; i=$((i+1)); done"},
        {.max_output_bytes = 32, .retain_output = false},
        [&](St s, std::string_view d) {
          if (s == St::kStdout) deliv.append(d);
        },
        OnExit(cr));
    REQUIRE(loop.RunUntil(*sr, EventLoop::Now() + 5s).has_value());
    CHECK(deliv.size() == 2000);
    CHECK(cr.out.stdout_data.empty());
    CHECK_FALSE(cr.out.stdout_truncated);

    std::string merged;
    bool saw_err = false;
    Cap cm;
    auto sm = procs.Spawn(
        {"/bin/sh", "-c",
         "printf '1:out\\n'; printf '2:err\\n' >&2; printf '3:out\\n'; "
         "printf '4:err\\n' >&2; printf '5:out\\n'; printf '6:err\\n' >&2"},
        {.merge_stderr = true},
        [&](St s, std::string_view d) {
          if (s == St::kStderr) saw_err = true;
          merged.append(d);
        },
        OnExit(cm));
    REQUIRE(sm.has_value());
    REQUIRE(loop.RunUntil(*sm, EventLoop::Now() + 5s).has_value());
    REQUIRE(cm.done);
    CHECK(cm.out.reason == ER::kExited);
    CHECK(cm.out.exit_code == 0);
    CHECK_FALSE(saw_err);
    CHECK(cm.out.stderr_data.empty());
    CHECK_FALSE(cm.out.stderr_truncated);
    const std::string exp = "1:out\n2:err\n3:out\n4:err\n5:out\n6:err\n";
    CHECK(cm.out.stdout_data == exp);
    CHECK(merged == exp);
    CHECK(OpenFds() == fds0);
  }

  SUBCASE(
      "spawn errors, pump re-entry, stdin streaming, EPIPE, and unknown op") {
    CheckErr(procs.Spawn({}, {}, {}, {}), ErrorCode::kInvalidArgument);

    bool tf = false;
    (void)loop.ScheduleTimer(EventLoop::Now(), [&] { tf = true; });
    Cap miss;
    auto sm = procs.Spawn({"/nonexistent/pike-no-bin"}, {}, {}, OnExit(miss));
    REQUIRE(sm.has_value());
    CHECK_FALSE(tf);
    REQUIRE(loop.RunUntil(*sm, EventLoop::Now() + 5s).has_value());
    CHECK(tf);
    CHECK(miss.out.reason == ER::kSpawnFailed);
    CHECK(miss.out.exec_errno == ENOENT);

    Cap bcwd;
    auto sc = procs.Spawn({"/bin/sh", "-c", "exit 0"},
                          {.working_directory = "/nonexistent/pike-no-dir"}, {},
                          OnExit(bcwd));
    REQUIRE(loop.RunUntil(*sc, EventLoop::Now() + 5s).has_value());
    CHECK(bcwd.out.reason == ER::kSpawnFailed);
    CheckReapedClean(loop, fds0);

    std::optional<ErrorCode> re_err;
    Cap ac;
    const OpId outer = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now(), [&] {
      auto sp = procs.Spawn({"/bin/sh", "-c", "printf ok; exit 4"}, {}, {},
                            [&](OpId, const ProcDriver::Outcome& o) {
                              ac.out = o;
                              ac.done = true;
                              loop.Complete(outer);
                            });
      re_err = loop.RunUntil(*sp, EventLoop::Now() + 5s).error().code;
    });
    REQUIRE(loop.RunUntil(outer, EventLoop::Now() + 5s).has_value());
    CHECK(re_err == ErrorCode::kRecursionLimitExceeded);
    CHECK(ac.out.exit_code == 4);
    CHECK(ac.out.stdout_data == "ok");

    std::string pay(256 * 1024, 'a');
    Cap cat;
    auto scat =
        procs.Spawn({"/bin/cat"}, {.stdin_pipe = true}, {}, OnExit(cat));
    std::size_t off = 0;
    const OpId cop = *scat;
    auto flush = [&](OpId) {
      while (off < pay.size()) {
        auto w = procs.WriteStdin(cop, std::string_view{pay}.substr(off));
        if (!w || *w == 0) return;
        off += *w;
      }
      (void)procs.CloseStdin(cop);
    };
    REQUIRE(procs.SetStdinWritableCallback(cop, flush).has_value());
    flush(cop);
    REQUIRE(loop.RunUntil(cop, EventLoop::Now() + 10s).has_value());
    CHECK(cat.out.stdout_data == pay);

    auto sep = procs.Spawn({"/bin/sh", "-c", "exec 0<&-; sleep 0.5"},
                           {.stdin_pipe = true}, {}, {});
    std::optional<ErrorCode> epipe;
    for (int i = 0; i < 200; ++i) {
      auto w = procs.WriteStdin(*sep, "x");
      if (!w) {
        epipe = w.error().code;
        break;
      }
      std::this_thread::sleep_for(5ms);
    }
    CHECK(epipe == ErrorCode::kCancelled);
    CHECK(procs.Cancel(*sep));
    (void)loop.RunUntil(*sep, EventLoop::Now() + 5s);

    const auto unk = loop.CreateOp();
    loop.Complete(unk);
    CheckErr(procs.WriteStdin(unk, "x"), ErrorCode::kNotFound);
    CHECK_FALSE(procs.CloseStdin(unk).has_value());
    CheckReapedClean(loop, fds0);
  }
}

TEST_CASE("ProcDriver shares final cleanup across stdio services") {
  EventLoop loop;
  TempDir dir;
  const auto marker = dir.Path() + "/eof";
  {
    ProcDriver driver{loop};
    bool ready = false;
    auto child = driver.Spawn(
        {"/bin/sh", "-c", "echo ready; cat >/dev/null; echo closed >\"$1\"",
         "sh", marker},
        {.stdin_pipe = true, .final_eof_grace = 500ms},
        [&](ProcDriver::Stream, std::string_view) { ready = true; }, {});
    REQUIRE(child.has_value());
    REQUIRE(PumpUntil(loop, [&] { return ready; }, 2s));
    loop.BeginCleanup();
    const auto deadline = loop.CleanupDeadline();
    loop.BeginCleanup();
    CHECK(loop.CleanupDeadline() == deadline);
    CheckErr(driver.Spawn({"/bin/true"}, {}, {}, {}), ErrorCode::kCancelled);
  }
  REQUIRE(loop.PendingCleanup() != 0);
  REQUIRE(
      loop.RunUntil(loop.PendingCleanup(), loop.CleanupDeadline()).has_value());
  CHECK(loop.PendingCleanup() == 0);
  CHECK(ReadFileOrEmpty(marker) == "closed\n");
}

TEST_CASE("ProcDriver shutdown isolates teardown from unrelated callbacks") {
  bool called = false;
  {
    EventLoop loop;
    auto driver = std::make_unique<ProcDriver>(loop);
    const auto op = driver->Spawn({"/bin/sh", "-c", "cat >/dev/null"},
                                  {.stdin_pipe = true}, {}, {});
    REQUIRE(op.has_value());
    (void)loop.ScheduleTimerAfter(0ms, [&] { called = true; });
    ProcDriver::Shutdown(std::move(driver), 5ms);
  }
  CHECK_FALSE(called);
}

TEST_CASE("ProcDriver closes input and settles each operation once") {
  namespace property = pike::test::property;
  enum class Action { kWrite, kClose, kCancel, kCancelAll, kShutdown };
  const property::Property<Action> lifecycle{
      .generate =
          [](property::Rng& rng) { return static_cast<Action>(rng.Below(5)); },
      .run =
          [](const std::vector<Action>& actions) -> std::optional<std::string> {
        EventLoop loop;
        Cap result;
        auto procs = std::make_unique<ProcDriver>(loop);
        auto op = procs->Spawn({"/bin/sh", "-c", "cat >/dev/null; exit 7"},
                               {.stdin_pipe = true, .termination_grace = 5ms},
                               {}, OnExit(result));
        if (!op) return "spawn failed";
        bool input_open = true;
        bool cancelled = false;
        bool detached = false;
        for (const Action action : actions) {
          if (action == Action::kShutdown) {
            ProcDriver::Shutdown(std::move(procs), 5ms);
            detached = true;
            break;
          }
          if (action == Action::kWrite) {
            const auto write = procs->WriteStdin(*op, "x");
            if (write.has_value() != input_open) return "input state differs";
          } else if (action == Action::kClose) {
            if (!procs->CloseStdin(*op)) return "close failed";
            input_open = false;
          } else {
            const bool accepted = action == Action::kCancel
                                      ? procs->Cancel(*op)
                                      : procs->CancelAll() == 1;
            if (accepted == cancelled)
              return "cancellation accepted twice or lost";
            cancelled = true;
            input_open = false;
          }
          if (result.done) return "completion ran inline";
        }
        if (!detached && !procs->CloseStdin(*op)) return "close failed";
        if (!loop.RunUntil(*op, EventLoop::Now() + 3s)) {
          return "operation did not settle";
        }
        if (detached) {
          if (result.calls != 0) return "callback after shutdown";
          return std::nullopt;
        }
        if (result.calls != 1 || procs->Cancel(*op))
          return "operation still active";
        if (result.out.reason != (cancelled ? ER::kCancelled : ER::kExited)) {
          return "wrong terminal cause";
        }
        if (!cancelled && result.out.exit_code != 7) return "wrong exit code";
        return std::nullopt;
      },
      .print =
          [](Action action) {
            return std::string{
                std::array{"write", "close", "cancel", "cancel all",
                           "shutdown"}[static_cast<std::size_t>(action)]};
          }};
  property::Check(lifecycle, {.max_ops = 12});
  property::CheckExhaustive(lifecycle,
                            {Action::kWrite, Action::kClose, Action::kCancel,
                             Action::kCancelAll, Action::kShutdown},
                            {.depth = 3});
}

TEST_CASE("ProcDriver retains group escalation after leader exit and EOF") {
  EventLoop loop;
  ProcDriver procs(loop);
  for (const bool timeout : {false, true}) {
    CAPTURE(timeout);
    Cap result;
    OpId op = 0;
    std::string ready;
    auto spawned = procs.Spawn(
        {"/bin/sh", "-c",
         "trap 'exit 0' TERM; (trap '' TERM; exec sleep 60) >/dev/null 2>&1 & "
         "echo $!; wait"},
        {.deadline =
             timeout ? std::optional{EventLoop::Now() + 500ms} : std::nullopt,
         .termination_grace = 100ms},
        [&](St, std::string_view chunk) {
          ready.append(chunk);
          if (!timeout && ready.ends_with('\n')) CHECK(procs.Cancel(op));
        },
        OnExit(result));
    REQUIRE(spawned.has_value());
    op = *spawned;
    REQUIRE(loop.RunUntil(op, EventLoop::Now() + 3s).has_value());
    CHECK(result.out.reason == (timeout ? ER::kTimeout : ER::kCancelled));
    const auto pid = static_cast<pid_t>(std::atol(ready.c_str()));
    REQUIRE(pid > 1);
    const bool dead = WaitDead(pid, 500ms);
    if (!dead) (void)::kill(pid, SIGKILL);
    CHECK(dead);
  }
}

TEST_CASE("ProcDriver bounds pipes held in another session") {
  EventLoop loop;
  ProcDriver procs(loop);
  for (const bool timeout : {false, true}) {
    CAPTURE(timeout);
    const auto start = EventLoop::Now();
    const auto out = RunCmd(
        loop, procs, {"/bin/sh", "-c", "setsid sleep 2 & echo $!; exit 7"},
        {.deadline = timeout ? std::optional{start + 100ms} : std::nullopt,
         .termination_grace = 50ms,
         .orphan_pipe_drain_window =
             timeout ? std::optional{2s} : std::nullopt});
    const auto elapsed = EventLoop::Now() - start;
    const auto pid = static_cast<pid_t>(std::atol(out.stdout_data.c_str()));
    REQUIRE(pid > 1);
    const bool alive = !NotAlive(pid);
    if (alive) (void)::kill(pid, SIGKILL);
    CHECK(alive);
    CHECK(elapsed < (timeout ? 450ms : 300ms));
    CHECK(out.orphaned_pipe);
    CHECK(out.reason == (timeout ? ER::kTimeout : ER::kExited));
    CHECK(out.exit_code == (timeout ? -1 : 7));
  }
}

TEST_CASE(
    "ProcDriver leaves redirected background work running on normal exit") {
  EventLoop loop;
  ProcDriver procs(loop);
  const auto out =
      RunCmd(loop, procs,
             {"/bin/sh", "-c",
              "sleep 60 </dev/null >/dev/null 2>&1 & echo $!; exit 0"});
  const auto pid = static_cast<pid_t>(std::atol(out.stdout_data.c_str()));
  REQUIRE(pid > 1);
  const bool alive = !NotAlive(pid);
  if (alive) (void)::kill(pid, SIGKILL);
  CHECK(alive);
  CHECK(out.reason == ER::kExited);
  CHECK_FALSE(out.orphaned_pipe);
}

TEST_CASE("ProcDriver distinguishes a lost status from an exit code") {
  EventLoop loop;
  ProcDriver procs(loop);
  Cap result;
  const auto op = procs.Spawn(
      {"/bin/sh", "-c", "echo $$; exit 7"}, {},
      [&](St, std::string_view chunk) {
        const auto pid =
            static_cast<pid_t>(std::atol(std::string(chunk).c_str()));
        REQUIRE(pid > 1);
        REQUIRE(::waitpid(pid, nullptr, 0) == pid);
      },
      OnExit(result));
  REQUIRE(op.has_value());
  REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 3s).has_value());
  CHECK(result.out.reason == ER::kUnknown);
  CHECK(result.out.exit_code == -1);
  CHECK(result.out.term_signal == 0);
}

TEST_CASE(
    "ProcDriver: process trees, escalation, orphan pipe, and re-entrancy") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds0 = OpenFds();
  REQUIRE(fds0 >= 0);

  SUBCASE("timeout, cancel, grace escalation, and driver destruction") {
    Cap c;
    auto op =
        procs.Spawn({"/bin/sh", "-c", "echo $$; sleep 60 & echo $!; wait"},
                    {.deadline = EventLoop::Now() + 150ms}, {}, OnExit(c));
    REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());
    CHECK(c.out.reason == ER::kTimeout);
    const auto nl1 = c.out.stdout_data.find('\n'),
               nl2 = c.out.stdout_data.find('\n', nl1 + 1);
    REQUIRE(nl2 != std::string::npos);
    CHECK(::kill(static_cast<pid_t>(
                     std::atol(c.out.stdout_data.substr(0, nl1).c_str())),
                 0) == -1);
    CHECK(WaitDead(
        std::atol(c.out.stdout_data.substr(nl1 + 1, nl2 - nl1 - 1).c_str())));

    for (bool dl : {false, true}) {
      CAPTURE(dl);
      Cap x;
      ProcDriver::SpawnConfig cfg{};
      if (dl) cfg.deadline = EventLoop::Now() + 150ms;
      auto sop = procs.Spawn({"/bin/sh", "-c", "(sleep 60) & echo $!; exit 0"},
                             cfg, {}, OnExit(x));
      if (!dl)
        (void)loop.ScheduleTimer(EventLoop::Now() + 80ms,
                                 [&] { CHECK(procs.Cancel(*sop)); });
      REQUIRE(loop.RunUntil(*sop, EventLoop::Now() + 5s).has_value());
      CHECK(x.out.reason == (dl ? ER::kTimeout : ER::kCancelled));
      CHECK(WaitDead(std::atol(x.out.stdout_data.c_str())));
    }

    OpId cop = 0;
    bool can = false;
    Cap cc;
    auto sp = procs.Spawn(
        {"/bin/sh", "-c", "printf onetwo; sleep 60"}, {},
        [&](St, std::string_view) {
          if (!can) can = procs.Cancel(cop);
        },
        OnExit(cc));
    cop = *sp;
    REQUIRE(loop.RunUntil(cop, EventLoop::Now() + 5s).has_value());
    CHECK(can);
    CHECK(cc.calls == 1);
    CHECK(cc.out.reason == ER::kCancelled);
    CHECK(cc.out.stdout_data == "onetwo");

    OpId gop = 0;
    bool gcan = false;
    std::string seen;
    EventLoop::Deadline cat{};
    Cap gc;
    auto gsp = procs.Spawn(
        {"/bin/sh", "-c",
         "trap 'printf cleaned; exit 0' TERM; printf armed; sleep 60 "
         ">/dev/null 2>&1 & wait"},
        {.termination_grace = 3000ms},
        [&](St s, std::string_view d) {
          if (s == St::kStdout && !gcan) {
            seen.append(d);
            if (seen.find("armed") != std::string::npos) {
              cat = EventLoop::Now();
              gcan = procs.Cancel(gop);
            }
          }
        },
        OnExit(gc));
    gop = *gsp;
    REQUIRE(loop.RunUntil(gop, EventLoop::Now() + 5s).has_value());
    // L6 Q109 keeps escalation armed through the full grace period even
    // after the leader's TERM handler closes the last pipe.
    CHECK(EventLoop::Now() - cat >= 3000ms);
    CHECK(gc.out.reason == ER::kCancelled);
    CheckHas(gc.out.stdout_data, "cleaned");

    const auto t0 = EventLoop::Now();
    Cap tc;
    auto tsp =
        procs.Spawn({"/bin/sh", "-c",
                     "trap '' TERM; /bin/sh -c \"trap '' TERM; sleep 60\" & "
                     "printf '%s\\n%s\\n' $$ $!; wait"},
                    {.merge_stderr = true,
                     .deadline = t0 + 120ms,
                     .termination_grace = 100ms},
                    {}, OnExit(tc));
    REQUIRE(tsp.has_value());
    REQUIRE(loop.RunUntil(*tsp, t0 + 5s).has_value());
    const auto el = EventLoop::Now() - t0;
    CHECK(el >= 180ms);
    CHECK(el < 2s);
    REQUIRE(tc.done);
    CHECK(tc.out.reason == ER::kTimeout);
    CHECK_FALSE(tc.out.orphaned_pipe);
    const auto n1 = tc.out.stdout_data.find('\n');
    REQUIRE(n1 != std::string::npos);
    const auto n2 = tc.out.stdout_data.find('\n', n1 + 1);
    REQUIRE(n2 != std::string::npos);
    const long lp = std::atol(tc.out.stdout_data.substr(0, n1).c_str()),
               cp = std::atol(
                   tc.out.stdout_data.substr(n1 + 1, n2 - n1 - 1).c_str());
    REQUIRE(lp > 1);
    REQUIRE(cp > 1);
    errno = 0;
    CHECK(::kill(static_cast<pid_t>(lp), 0) == -1);
    CHECK(errno == ESRCH);
    CHECK(WaitDead(cp));

    const auto i0 = EventLoop::Now();
    Cap ic;
    auto isp = procs.Spawn({"/bin/sh", "-c", "sleep 60"},
                           {.termination_grace = 100ms}, {}, OnExit(ic));
    CHECK(procs.Cancel(*isp));
    CHECK_FALSE(procs.Cancel(*isp));
    REQUIRE(loop.RunUntil(*isp, EventLoop::Now() + 5s).has_value());
    CHECK(EventLoop::Now() - i0 >= 100ms);
    CHECK(EventLoop::Now() - i0 < 2s);
    CHECK(ic.out.reason == ER::kCancelled);

    {
      ProcDriver doomed(loop);
      REQUIRE(doomed
                  .Spawn({"/bin/sh", "-c", "sleep 60"},
                         {.deadline = EventLoop::Now() + 200ms}, {}, {})
                  .has_value());
    }
    PumpUntilChildrenReaped(loop);
    CheckReapedClean(loop, fds0);
  }

  SUBCASE("orphan pipe drain window: exit 0, exit 1, clean exit, and cancel") {
    struct OCase {
      const char *name, *cmd, *needle;
      int code;
      bool orphan;
    };
    for (const auto& tc : std::array<OCase, 3>{
             {{"exit0", "sleep 60 & echo $!; echo ok; exit 0", "ok\n", 0, true},
              {"exit1", "sleep 60 & echo $!; echo fail; exit 1", "fail\n", 1,
               true},
              {"clean", "printf clean; exit 0", "clean", 0, false}}}) {
      CAPTURE(tc.name);
      const auto s = EventLoop::Now();
      Cap c;
      auto sp =
          procs.Spawn({"/bin/sh", "-c", tc.cmd},
                      {.merge_stderr = true, .orphan_pipe_drain_window = 200ms},
                      {}, OnExit(c));
      REQUIRE(sp.has_value());
      REQUIRE(loop.RunUntil(*sp, s + 5s).has_value());
      REQUIRE(c.done);
      CHECK(c.calls == 1);
      CHECK(c.out.reason == ER::kExited);
      CHECK(c.out.exit_code == tc.code);
      CHECK(c.out.orphaned_pipe == tc.orphan);
      CheckHas(c.out.stdout_data, tc.needle);
      if (tc.orphan) {
        const auto el = EventLoop::Now() - s;
        CHECK(el >= 150ms);
        CHECK(el < 1500ms);
        const long dp = std::atol(c.out.stdout_data.c_str());
        REQUIRE(dp > 1);
        CHECK(WaitDead(dp));
      }
      CheckReapedClean(loop, fds0);
    }

    Cap cc;
    OpId cop = 0;
    // Counted from the child's output, not from the spawn: a slow child would
    // otherwise be cancelled before it reports the descendant's pid.
    auto sp = procs.Spawn(
        {"/bin/sh", "-c", "sleep 60 & echo $!; exit 0"},
        {.merge_stderr = true, .orphan_pipe_drain_window = 2000ms},
        [&](St, std::string_view) {
          (void)loop.ScheduleTimerAfter(60ms,
                                        [&] { CHECK(procs.Cancel(cop)); });
        },
        OnExit(cc));
    REQUIRE(sp.has_value());
    cop = *sp;
    REQUIRE(loop.RunUntil(*sp, EventLoop::Now() + 5s).has_value());
    REQUIRE(cc.done);
    CHECK(cc.out.reason == ER::kCancelled);
    CHECK_FALSE(cc.out.orphaned_pipe);
    const long dp = std::atol(cc.out.stdout_data.c_str());
    REQUIRE(dp > 1);
    CHECK(WaitDead(dp));
    CHECK(OpenFds() == fds0);
  }

  SUBCASE(
      "signals, FD exhaustion, PR_SET_PDEATHSIG, and callback self-destroy") {
    {
      SignalGuard sg;
      g_usr1 = 0;
      sigset_t unb{};
      sigemptyset(&unb);
      sigaddset(&unb, SIGUSR1);
      REQUIRE(::pthread_sigmask(SIG_UNBLOCK, &unb, nullptr) == 0);
      struct sigaction c{}, ig{};
      c.sa_handler = Usr1Handler;
      ig.sa_handler = SIG_IGN;
      REQUIRE(::sigaction(SIGUSR1, &c, nullptr) == 0);
      REQUIRE(::sigaction(SIGUSR2, &ig, nullptr) == 0);
      Cap cap;
      auto sp = procs.Spawn(
          {"/bin/sh", "-c", "kill -USR2 $$; printf ok; kill -USR1 $$"}, {}, {},
          OnExit(cap));
      REQUIRE(loop.RunUntil(*sp, EventLoop::Now() + 5s).has_value());
      CHECK(cap.out.reason == ER::kSignaled);
      CHECK(cap.out.term_signal == SIGUSR1);
      CHECK(cap.out.stdout_data == "ok");
      REQUIRE(::raise(SIGUSR1) == 0);
      CHECK(g_usr1 == 1);
    }
    {
      SignalGuard sg;
      sigset_t tm{};
      sigemptyset(&tm);
      sigaddset(&tm, SIGTERM);
      REQUIRE(::pthread_sigmask(SIG_BLOCK, &tm, nullptr) == 0);
      Cap cap;
      auto sp = procs.Spawn({"/bin/sh", "-c", "kill -TERM $$; printf leaked"},
                            {}, {}, OnExit(cap));
      REQUIRE(sp.has_value());
      REQUIRE(loop.RunUntil(*sp, EventLoop::Now() + 5s).has_value());
      CHECK(cap.out.reason == ER::kSignaled);
      CHECK(cap.out.term_signal == SIGTERM);
      CHECK(cap.out.stdout_data.empty());
    }

    struct rlimit orig{};
    REQUIRE(::getrlimit(RLIMIT_NOFILE, &orig) == 0);
    const rlim_t tight = static_cast<rlim_t>(fds0 + 16);
    REQUIRE(orig.rlim_cur >= tight);
    struct FdGuard {
      struct rlimit saved{};
      bool chg{false};
      std::vector<int> held{};
      void Restore() noexcept {
        for (int fd : held) ::close(fd);
        held.clear();
        if (chg) {
          (void)::setrlimit(RLIMIT_NOFILE, &saved);
          chg = false;
        }
      }
      ~FdGuard() { Restore(); }
    };
    int fails = 0;
    bool ok = false;
    for (int free_s = 0; free_s <= 12; ++free_s) {
      CAPTURE(free_s);
      FdGuard g{.saved = orig};
      struct rlimit lim = orig;
      lim.rlim_cur = tight;
      REQUIRE(::setrlimit(RLIMIT_NOFILE, &lim) == 0);
      g.chg = true;
      for (;;) {
        const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
          REQUIRE(errno == EMFILE);
          break;
        }
        g.held.push_back(fd);
      }
      REQUIRE(g.held.size() >= static_cast<std::size_t>(free_s));
      for (int i = 0; i < free_s; ++i) {
        ::close(g.held.back());
        g.held.pop_back();
      }
      auto sp = procs.Spawn({"/bin/sh", "-c", "exit 0"}, {}, {}, {});
      g.Restore();
      if (!sp) {
        CHECK(sp.error().code == ErrorCode::kIoError);
        ++fails;
        PumpUntilChildrenReaped(loop);
        CheckReapedClean(loop, fds0);
        continue;
      }
      REQUIRE(loop.RunUntil(*sp, EventLoop::Now() + 5s).has_value());
      CheckReapedClean(loop, fds0);
      ok = true;
      break;
    }
    CHECK(fails > 0);
    CHECK(ok);

#ifdef __linux__
    int pp[2] = {-1, -1};
    REQUIRE(::pipe2(pp, O_CLOEXEC) == 0);
    const pid_t mid = ::fork();
    REQUIRE(mid >= 0);
    if (mid == 0) {
      ::close(pp[0]);
      EventLoop cl;
      ProcDriver cp(cl);
      std::string seen;
      auto sp = cp.Spawn(
          {"/bin/sh", "-c", "echo $$; exec sleep 60"}, {},
          [&](St s, std::string_view d) {
            if (s != St::kStdout) return;
            seen.append(d);
            if (seen.find('\n') != std::string::npos) {
              pid_t cpid = static_cast<pid_t>(std::atol(seen.c_str()));
              [[maybe_unused]] ssize_t w = ::write(pp[1], &cpid, sizeof(cpid));
              ::close(pp[1]);
              _exit(0);
            }
          },
          {});
      if (sp) (void)cl.RunUntil(*sp, EventLoop::Now() + 5s);
      _exit(2);
    }
    ::close(pp[1]);
    pid_t cpid = -1;
    REQUIRE(::read(pp[0], &cpid, sizeof(cpid)) ==
            static_cast<ssize_t>(sizeof(cpid)));
    ::close(pp[0]);
    int st = 0;
    REQUIRE(::waitpid(mid, &st, 0) == mid);
    const bool dead = WaitDead(cpid);
    if (!dead) (void)::kill(-cpid, SIGKILL);
    CHECK(dead);
#endif

    for (const bool retain : {false, true}) {
      CAPTURE(retain);
      EventLoop l2;
      auto drv = std::make_unique<ProcDriver>(l2);
      const OpId done = l2.CreateOp();
      bool saw = false;
      const auto sp = drv->Spawn(
          {"/bin/sh", "-c", "printf 'first\\n'; printf 'second\\n'"},
          {.retain_output = retain},
          [&drv, &l2, done, &saw, sent = std::string{"live-capture"}](
              St, std::string_view ch) {
            if (!ch.empty()) {
              saw = true;
              drv.reset();
              CHECK(sent == "live-capture");
              l2.Complete(done);
            }
          },
          [](OpId, const ProcDriver::Outcome&) {});
      REQUIRE(sp.has_value());
      REQUIRE(l2.RunUntil(done, EventLoop::Now() + 5s).has_value());
      CHECK(saw);
      CHECK(drv == nullptr);
      REQUIRE(PumpLoopFor(l2, 50ms, 2s).has_value());
    }
  }
}
