#include "ProcTestHelpers.hpp"

#include <doctest/doctest.h>

#include "pike/support/ProcDriver.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pike::EventLoop;
using pike::ProcDriver;
using pike::test::PumpUntilChildrenReaped;

struct Captured {
  ProcDriver::Outcome outcome{};
  bool finished{false};
  int exit_calls{0};
};

ProcDriver::ExitCallback CaptureExit(Captured& c) {
  return [&c](pike::OpId, const ProcDriver::Outcome& o) {
    c.outcome = o;
    c.finished = true;
    ++c.exit_calls;
  };
}

bool ProcessIsNotAlive(long pid) {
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

bool WaitProcessNotAlive(long pid, std::chrono::milliseconds grace = 2s) {
  const auto dl = std::chrono::steady_clock::now() + grace;
  while (std::chrono::steady_clock::now() < dl && !ProcessIsNotAlive(pid)) {
    std::this_thread::sleep_for(5ms);
  }
  return ProcessIsNotAlive(pid);
}

long CountOpenFds() {
  DIR* d = ::opendir("/proc/self/fd");
  if (!d) return -1;
  long n = 0;
  while (dirent* e = ::readdir(d)) {
    if (e->d_name[0] != '.') ++n;
  }
  ::closedir(d);
  return n;
}

void CheckAllReapedClean(long fds_before) {
  int st = 0;
  errno = 0;
  CHECK(::waitpid(-1, &st, WNOHANG) == -1);
  CHECK(errno == ECHILD);
  CHECK(CountOpenFds() == fds_before);
}

volatile sig_atomic_t g_usr1_hits = 0;
void Usr1Handler(int) { g_usr1_hits = g_usr1_hits + 1; }

struct SignalGuard {
  struct sigaction old_u1{}, old_u2{};
  sigset_t old_mask{};
  SignalGuard() {
    ::sigaction(SIGUSR1, nullptr, &old_u1);
    ::sigaction(SIGUSR2, nullptr, &old_u2);
    ::pthread_sigmask(SIG_SETMASK, nullptr, &old_mask);
  }
  ~SignalGuard() {
    ::sigaction(SIGUSR1, &old_u1, nullptr);
    ::sigaction(SIGUSR2, &old_u2, nullptr);
    ::pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
  }
};

}  // namespace

TEST_CASE(
    "ProcDriver captures child exit status, streams output concurrently, and "
    "enforces output limits") {
  EventLoop loop;
  ProcDriver procs(loop);

  SUBCASE("captures split output and the exit code") {
    const auto r1 = pike::test::RunCmd(
        loop, procs,
        {"/bin/sh", "-c", "printf 'out'; printf 'err' >&2; exit 7"}, {}, {},
        5s);
    CHECK(r1.reason == ProcDriver::ExitReason::kExited);
    CHECK(r1.exit_code == 7);
    CHECK(r1.stdout_data == "out");
    CHECK(r1.stderr_data == "err");
  }

  SUBCASE("reports termination by signal") {
    const auto sig = pike::test::RunCmd(
        loop, procs, {"/bin/sh", "-c", "kill -9 $$"}, {}, {}, 5s);
    CHECK(sig.reason == ProcDriver::ExitReason::kSignaled);
    CHECK(sig.term_signal == SIGKILL);
  }

  SUBCASE("streams concurrent children while timers run") {
    std::vector<std::string> evs;
    const auto base = EventLoop::Now();
    (void)loop.ScheduleTimer(base + 60ms, [&] { evs.push_back("timer"); });
    Captured ca, cb;
    auto sa = procs.Spawn(
        {"/bin/sh", "-c", "printf 'a1'; sleep 0.15; printf 'a2'"}, {},
        [&](ProcDriver::Stream, std::string_view d) {
          evs.push_back("A:" + std::string(d));
        },
        CaptureExit(ca));
    auto sb = procs.Spawn({"/bin/sh", "-c", "printf 'b1' >&2; exit 5"}, {}, {},
                          CaptureExit(cb));
    REQUIRE(sa.has_value());
    REQUIRE(sb.has_value());
    REQUIRE(loop.RunUntil(*sa, base + 5s).has_value());
    REQUIRE(loop.RunUntil(*sb, base + 5s).has_value());
    CHECK(cb.outcome.exit_code == 5);
    CHECK(cb.outcome.stderr_data == "b1");
    CHECK_FALSE(procs.Cancel(*sa));
    auto idx = [&](std::string_view k) -> long {
      for (std::size_t i = 0; i < evs.size(); ++i)
        if (evs[i] == k) return static_cast<long>(i);
      return -1;
    };
    CHECK(idx("timer") > idx("A:a1"));
    CHECK(idx("timer") < idx("A:a2"));
  }

  SUBCASE("limits retained and streamed output without blocking the child") {
    constexpr std::size_t kCap = 4096;
    std::size_t cb_out = 0, cb_err = 0;
    Captured ccap;
    auto scap = procs.Spawn(
        {"/bin/sh", "-c",
         "awk 'BEGIN{for(i=0;i<100000;i++)printf \"O\"}'; awk "
         "'BEGIN{for(i=0;i<100000;i++)printf \"E\"}' >&2"},
        {.max_output_bytes = kCap},
        [&](ProcDriver::Stream s, std::string_view d) {
          (s == ProcDriver::Stream::kStdout ? cb_out : cb_err) += d.size();
        },
        CaptureExit(ccap));
    REQUIRE(loop.RunUntil(*scap, EventLoop::Now() + 5s).has_value());
    CHECK(ccap.outcome.stdout_data == std::string(kCap, 'O'));
    CHECK(ccap.outcome.stderr_data == std::string(kCap, 'E'));
    CHECK(ccap.outcome.stdout_truncated);
    CHECK(cb_out == kCap);
    CHECK(cb_err == kCap);
  }

  SUBCASE("fires timers while a child continuously writes output") {
    constexpr std::size_t kCap = 4096;
    Captured cflood;
    auto sflood = procs.Spawn({"/usr/bin/yes"}, {.max_output_bytes = kCap}, {},
                              CaptureExit(cflood));
    bool timer_fired = false;
    (void)loop.ScheduleTimer(EventLoop::Now() + 80ms, [&] {
      timer_fired = true;
      CHECK(procs.Cancel(*sflood));
    });
    REQUIRE(loop.RunUntil(*sflood, EventLoop::Now() + 5s).has_value());
    CHECK(timer_fired);
    CHECK(cflood.outcome.reason == ProcDriver::ExitReason::kCancelled);
  }

  SUBCASE("streams all output when retention is disabled") {
    std::string delivered;
    Captured cret;
    auto sret = procs.Spawn(
        {"/bin/sh", "-c",
         "i=0; while [ $i -lt 200 ]; do printf '0123456789'; i=$((i+1)); done"},
        {.max_output_bytes = 32, .retain_output = false},
        [&](ProcDriver::Stream s, std::string_view d) {
          if (s == ProcDriver::Stream::kStdout) delivered.append(d);
        },
        CaptureExit(cret));
    REQUIRE(loop.RunUntil(*sret, EventLoop::Now() + 5s).has_value());
    CHECK(delivered.size() == 2000);
    CHECK(cret.outcome.stdout_data.empty());
    CHECK_FALSE(cret.outcome.stdout_truncated);
  }
}

TEST_CASE(
    "ProcDriver terminates child process trees on timeout, cancellation, and "
    "driver destruction") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds0 = CountOpenFds();

  SUBCASE("timeout stops the shell and its descendants") {
    Captured c;
    auto op =
        procs.Spawn({"/bin/sh", "-c", "echo $$; sleep 60 & echo $!; wait"},
                    {.deadline = EventLoop::Now() + 150ms}, {}, CaptureExit(c));
    REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());
    CHECK(c.outcome.reason == ProcDriver::ExitReason::kTimeout);
    const auto nl1 = c.outcome.stdout_data.find('\n');
    const auto nl2 = c.outcome.stdout_data.find('\n', nl1 + 1);
    REQUIRE(nl2 != std::string::npos);
    const long sh_pid = std::atol(c.outcome.stdout_data.substr(0, nl1).c_str());
    const long gc_pid =
        std::atol(c.outcome.stdout_data.substr(nl1 + 1, nl2 - nl1 - 1).c_str());
    CHECK(::kill(static_cast<pid_t>(sh_pid), 0) == -1);
    CHECK(WaitProcessNotAlive(gc_pid));
  }

  SUBCASE("cancellation or timeout stops descendants after the shell exits") {
    for (bool use_deadline : {false, true}) {
      Captured c;
      ProcDriver::SpawnConfig cfg{};
      if (use_deadline) cfg.deadline = EventLoop::Now() + 150ms;
      auto op = procs.Spawn({"/bin/sh", "-c", "(sleep 60) & echo $!; exit 0"},
                            cfg, {}, CaptureExit(c));
      if (!use_deadline) {
        (void)loop.ScheduleTimer(EventLoop::Now() + 80ms,
                                 [&] { CHECK(procs.Cancel(*op)); });
      }
      REQUIRE(loop.RunUntil(*op, EventLoop::Now() + 5s).has_value());
      CHECK(c.outcome.reason == (use_deadline
                                     ? ProcDriver::ExitReason::kTimeout
                                     : ProcDriver::ExitReason::kCancelled));
      CHECK(WaitProcessNotAlive(std::atol(c.outcome.stdout_data.c_str())));
    }
  }

  SUBCASE("cancellation inside an output callback completes once") {
    pike::OpId op = 0;
    bool cancelled = false;
    Captured c;
    auto sp = procs.Spawn(
        {"/bin/sh", "-c", "printf onetwo; sleep 60"}, {},
        [&](ProcDriver::Stream, std::string_view) {
          if (!cancelled) cancelled = procs.Cancel(op);
        },
        CaptureExit(c));
    op = *sp;
    REQUIRE(loop.RunUntil(op, EventLoop::Now() + 5s).has_value());
    CHECK(cancelled);
    CHECK(c.exit_calls == 1);
    CHECK(c.outcome.reason == ProcDriver::ExitReason::kCancelled);
    CHECK(c.outcome.stdout_data == "onetwo");
  }

  SUBCASE("a cooperative child can exit before the grace period ends") {
    pike::OpId op = 0;
    bool cancelled = false;
    std::string seen;
    EventLoop::Deadline cancel_at{};
    Captured c;
    auto sp = procs.Spawn(
        {"/bin/sh", "-c",
         "trap 'printf cleaned; exit 0' TERM; printf armed; sleep 60 "
         ">/dev/null 2>&1 & wait"},
        {.termination_grace = 3000ms},
        [&](ProcDriver::Stream s, std::string_view d) {
          if (s == ProcDriver::Stream::kStdout && !cancelled) {
            seen.append(d);
            if (seen.find("armed") != std::string::npos) {
              cancel_at = EventLoop::Now();
              cancelled = procs.Cancel(op);
            }
          }
        },
        CaptureExit(c));
    op = *sp;
    REQUIRE(loop.RunUntil(op, EventLoop::Now() + 5s).has_value());
    CHECK(EventLoop::Now() - cancel_at < 1500ms);
    CHECK(c.outcome.reason == ProcDriver::ExitReason::kCancelled);
    CHECK(c.outcome.stdout_data.find("cleaned") != std::string::npos);
  }
  SUBCASE("timeout escalates when the child ignores termination") {
    const auto t0 = EventLoop::Now();
    Captured c;
    auto sp = procs.Spawn(
        {"/bin/sh", "-c", "trap '' TERM; printf '%s\n' $$; exec sleep 60"},
        {.deadline = t0 + 80ms, .termination_grace = 60ms}, {}, CaptureExit(c));
    REQUIRE(loop.RunUntil(*sp, t0 + 5s).has_value());
    CHECK(EventLoop::Now() - t0 >= 100ms);
    CHECK(c.outcome.reason == ProcDriver::ExitReason::kTimeout);
    CHECK(::kill(static_cast<pid_t>(std::atol(c.outcome.stdout_data.c_str())),
                 0) == -1);
  }

  SUBCASE("immediate cancellation stops a starting child promptly") {
    const auto t0 = EventLoop::Now();
    Captured c;
    auto sp = procs.Spawn({"/bin/sh", "-c", "sleep 60"},
                          {.termination_grace = 5000ms}, {}, CaptureExit(c));
    CHECK(procs.Cancel(*sp));
    CHECK_FALSE(procs.Cancel(*sp));
    REQUIRE(loop.RunUntil(*sp, EventLoop::Now() + 5s).has_value());
    CHECK(EventLoop::Now() - t0 < 2s);
    CHECK(c.outcome.reason == ProcDriver::ExitReason::kCancelled);
  }
  SUBCASE("driver destruction reaps a starting child") {
    {
      ProcDriver doomed(loop);
      REQUIRE(doomed
                  .Spawn({"/bin/sh", "-c", "sleep 60"},
                         {.deadline = EventLoop::Now() + 200ms}, {}, {})
                  .has_value());
    }
    PumpUntilChildrenReaped(loop);
    CheckAllReapedClean(fds0);
  }
}

TEST_CASE(
    "ProcDriver reports spawn failures asynchronously and handles child stdin "
    "streaming") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds0 = CountOpenFds();

  SUBCASE("rejects an empty command before starting") {
    CHECK(procs.Spawn({}, {}, {}, {}).error().code ==
          pike::ErrorCode::kInvalidArgument);
  }

  SUBCASE("reports a missing executable asynchronously") {
    bool timer_fired = false;
    (void)loop.ScheduleTimer(EventLoop::Now(), [&] { timer_fired = true; });
    Captured miss;
    auto smiss =
        procs.Spawn({"/nonexistent/pike-no-bin"}, {}, {}, CaptureExit(miss));
    REQUIRE(smiss.has_value());
    CHECK_FALSE(timer_fired);
    REQUIRE(loop.RunUntil(*smiss, EventLoop::Now() + 5s).has_value());
    CHECK(timer_fired);
    CHECK(miss.outcome.reason == ProcDriver::ExitReason::kSpawnFailed);
    CHECK(miss.outcome.exec_errno == ENOENT);
  }

  SUBCASE("reports an invalid working directory and reaps the child") {
    Captured bad_cwd;
    auto scwd = procs.Spawn({"/bin/sh", "-c", "exit 0"},
                            {.working_directory = "/nonexistent/pike-no-dir"},
                            {}, CaptureExit(bad_cwd));
    REQUIRE(loop.RunUntil(*scwd, EventLoop::Now() + 5s).has_value());
    CHECK(bad_cwd.outcome.reason == ProcDriver::ExitReason::kSpawnFailed);
    CheckAllReapedClean(fds0);
  }

  SUBCASE("can start a child from inside the event pump") {
    std::optional<pike::ErrorCode> re_err;
    Captured async_c;
    const pike::OpId outer = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now(), [&] {
      auto sp = procs.Spawn({"/bin/sh", "-c", "printf ok; exit 4"}, {}, {},
                            [&](pike::OpId, const ProcDriver::Outcome& o) {
                              async_c.outcome = o;
                              async_c.finished = true;
                              loop.Complete(outer);
                            });
      re_err = loop.RunUntil(*sp, EventLoop::Now() + 5s).error().code;
    });
    REQUIRE(loop.RunUntil(outer, EventLoop::Now() + 5s).has_value());
    CHECK(re_err == pike::ErrorCode::kRecursionLimitExceeded);
    CHECK(async_c.outcome.exit_code == 4);
    CHECK(async_c.outcome.stdout_data == "ok");
  }

  SUBCASE("delivers large stdin input and signals end of input") {
    std::string payload(256 * 1024, 'a');
    Captured cat_c;
    auto scat =
        procs.Spawn({"/bin/cat"}, {.stdin_pipe = true}, {}, CaptureExit(cat_c));
    std::size_t off = 0;
    const pike::OpId cat_op = *scat;
    auto flush = [&](pike::OpId) {
      while (off < payload.size()) {
        auto w =
            procs.WriteStdin(cat_op, std::string_view{payload}.substr(off));
        if (!w.has_value() || *w == 0) return;
        off += *w;
      }
      (void)procs.CloseStdin(cat_op);
    };
    REQUIRE(procs.SetStdinWritableCallback(cat_op, flush).has_value());
    flush(cat_op);
    REQUIRE(loop.RunUntil(cat_op, EventLoop::Now() + 10s).has_value());
    CHECK(cat_c.outcome.stdout_data == payload);
  }

  SUBCASE("reports a closed child stdin without raising SIGPIPE") {
    auto sepipe = procs.Spawn({"/bin/sh", "-c", "exec 0<&-; sleep 0.5"},
                              {.stdin_pipe = true}, {}, {});
    std::optional<pike::ErrorCode> epipe_code;
    for (int i = 0; i < 200; ++i) {
      auto w = procs.WriteStdin(*sepipe, "x");
      if (!w.has_value()) {
        epipe_code = w.error().code;
        break;
      }
      std::this_thread::sleep_for(5ms);
    }
    CHECK(epipe_code == pike::ErrorCode::kCancelled);
    CHECK(procs.Cancel(*sepipe));
    (void)loop.RunUntil(*sepipe, EventLoop::Now() + 5s);
  }

  SUBCASE("rejects writes and closes for unknown child operations") {
    const auto unknown = loop.CreateOp();
    loop.Complete(unknown);
    CHECK(procs.WriteStdin(unknown, "x").error().code ==
          pike::ErrorCode::kNotFound);
    CHECK_FALSE(procs.CloseStdin(unknown).has_value());
    CheckAllReapedClean(fds0);
  }
}

TEST_CASE(
    "ProcDriver preserves process isolation and cleans up after failed "
    "starts") {
  SUBCASE(
      "isolates child signal handlers while preserving ignored signals and "
      "parent mask") {
    EventLoop loop;
    ProcDriver procs(loop);
    SignalGuard sg;
    g_usr1_hits = 0;
    sigset_t unb{};
    sigemptyset(&unb);
    sigaddset(&unb, SIGUSR1);
    REQUIRE(::pthread_sigmask(SIG_UNBLOCK, &unb, nullptr) == 0);
    struct sigaction c{}, ig{};
    c.sa_handler = Usr1Handler;
    ig.sa_handler = SIG_IGN;
    REQUIRE(::sigaction(SIGUSR1, &c, nullptr) == 0);
    REQUIRE(::sigaction(SIGUSR2, &ig, nullptr) == 0);

    Captured cap;
    auto sp = procs.Spawn(
        {"/bin/sh", "-c", "kill -USR2 $$; printf ok; kill -USR1 $$"}, {}, {},
        CaptureExit(cap));
    REQUIRE(loop.RunUntil(*sp, EventLoop::Now() + 5s).has_value());
    CHECK(cap.outcome.reason == ProcDriver::ExitReason::kSignaled);
    CHECK(cap.outcome.term_signal == SIGUSR1);
    CHECK(cap.outcome.stdout_data == "ok");
    REQUIRE(::raise(SIGUSR1) == 0);
    CHECK(g_usr1_hits == 1);
  }

  SUBCASE("unblocks parent-blocked signals in spawned children") {
    EventLoop loop;
    ProcDriver procs(loop);
    SignalGuard sg;
    sigset_t term_mask{};
    sigemptyset(&term_mask);
    sigaddset(&term_mask, SIGTERM);
    REQUIRE(::pthread_sigmask(SIG_BLOCK, &term_mask, nullptr) == 0);

    Captured cap;
    auto sp = procs.Spawn({"/bin/sh", "-c", "kill -TERM $$; printf leaked"}, {},
                          {}, CaptureExit(cap));
    REQUIRE(sp.has_value());
    REQUIRE(loop.RunUntil(*sp, EventLoop::Now() + 5s).has_value());
    CHECK(cap.outcome.reason == ProcDriver::ExitReason::kSignaled);
    CHECK(cap.outcome.term_signal == SIGTERM);
    CHECK(cap.outcome.stdout_data.empty());
  }

  SUBCASE(
      "file descriptor exhaustion fails cleanly without leaking descriptors or "
      "children") {
    EventLoop loop;
    ProcDriver procs(loop);
    const long before = CountOpenFds();
    REQUIRE(before >= 0);

    struct rlimit orig{};
    REQUIRE(::getrlimit(RLIMIT_NOFILE, &orig) == 0);
    const rlim_t tight_limit = static_cast<rlim_t>(before + 16);
    REQUIRE(orig.rlim_cur >= tight_limit);

    struct FdBudgetGuard {
      struct rlimit saved{};
      bool limit_changed{false};
      std::vector<int> held{};

      void Restore() noexcept {
        for (const int fd : held) {
          ::close(fd);
        }
        held.clear();
        if (limit_changed) {
          (void)::setrlimit(RLIMIT_NOFILE, &saved);
          limit_changed = false;
        }
      }
      ~FdBudgetGuard() { Restore(); }
    };

    int exhaustion_failures = 0;
    bool spawn_succeeded = false;
    for (int free_slots = 0; free_slots <= 12; ++free_slots) {
      CAPTURE(free_slots);
      FdBudgetGuard guard{.saved = orig};
      struct rlimit lim = orig;
      lim.rlim_cur = tight_limit;
      REQUIRE(::setrlimit(RLIMIT_NOFILE, &lim) == 0);
      guard.limit_changed = true;

      while (true) {
        const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
          REQUIRE(errno == EMFILE);
          break;
        }
        guard.held.push_back(fd);
      }
      REQUIRE(guard.held.size() >= static_cast<std::size_t>(free_slots));
      for (int i = 0; i < free_slots; ++i) {
        ::close(guard.held.back());
        guard.held.pop_back();
      }

      auto spawn = procs.Spawn({"/bin/sh", "-c", "exit 0"}, {}, {}, {});
      guard.Restore();

      if (!spawn.has_value()) {
        CHECK(spawn.error().code == pike::ErrorCode::kIoError);
        ++exhaustion_failures;
        PumpUntilChildrenReaped(loop);
        CheckAllReapedClean(before);
        continue;
      }

      REQUIRE(loop.RunUntil(*spawn, EventLoop::Now() + 5s).has_value());
      CheckAllReapedClean(before);
      spawn_succeeded = true;
      break;
    }

    CHECK(exhaustion_failures > 0);
    CHECK(spawn_succeeded);
  }

#ifdef __linux__
  SUBCASE("child stops when its parent exits abruptly") {
    int pp[2] = {-1, -1};
    REQUIRE(::pipe2(pp, O_CLOEXEC) == 0);
    const pid_t mid = ::fork();
    REQUIRE(mid >= 0);
    if (mid == 0) {
      ::close(pp[0]);
      EventLoop loop;
      ProcDriver procs(loop);
      std::string seen;
      auto sp = procs.Spawn({"/bin/sh", "-c", "echo $$; exec sleep 60"}, {},
                            [&](ProcDriver::Stream s, std::string_view d) {
                              if (s != ProcDriver::Stream::kStdout) return;
                              seen.append(d);
                              if (seen.find('\n') != std::string::npos) {
                                pid_t cpid =
                                    static_cast<pid_t>(std::atol(seen.c_str()));
                                [[maybe_unused]] const ssize_t sent =
                                    ::write(pp[1], &cpid, sizeof(cpid));
                                ::close(pp[1]);
                                _exit(0);
                              }
                            },
                            {});
      if (sp.has_value()) (void)loop.RunUntil(*sp, EventLoop::Now() + 5s);
      _exit(2);
    }
    ::close(pp[1]);
    pid_t cpid = -1;
    REQUIRE(::read(pp[0], &cpid, sizeof(cpid)) ==
            static_cast<ssize_t>(sizeof(cpid)));
    ::close(pp[0]);
    int st = 0;
    REQUIRE(::waitpid(mid, &st, 0) == mid);
    const bool dead = WaitProcessNotAlive(cpid);
    if (!dead) (void)::kill(-cpid, SIGKILL);
    CHECK(dead);
  }
#endif
}

TEST_CASE(
    "ProcDriver merges stderr into stdout in chronological order when "
    "requested") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();
  REQUIRE(fds_before >= 0);

  ProcDriver::SpawnConfig config;
  config.merge_stderr = true;

  std::string streamed;
  bool saw_stderr_chunk = false;
  Captured captured;
  const auto spawn = procs.Spawn(
      {"/bin/sh", "-c",
       "printf '1:out\\n'; printf '2:err\\n' >&2; "
       "printf '3:out\\n'; printf '4:err\\n' >&2; "
       "printf '5:out\\n'; printf '6:err\\n' >&2"},
      config,
      [&](ProcDriver::Stream stream, std::string_view data) {
        if (stream == ProcDriver::Stream::kStderr) {
          saw_stderr_chunk = true;
        }
        streamed.append(data);
      },
      CaptureExit(captured));
  REQUIRE(spawn.has_value());

  const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
  REQUIRE(st.has_value());
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
  CHECK(captured.outcome.exit_code == 0);
  CHECK_FALSE(saw_stderr_chunk);
  CHECK(captured.outcome.stderr_data.empty());
  CHECK_FALSE(captured.outcome.stderr_truncated);
  const std::string expected = "1:out\n2:err\n3:out\n4:err\n5:out\n6:err\n";
  CHECK(captured.outcome.stdout_data == expected);
  CHECK(streamed == expected);
  CHECK(CountOpenFds() == fds_before);
}

TEST_CASE(
    "ProcDriver resolves Orphaned Pipe descendants after the drain window "
    "while preserving exit status") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();
  REQUIRE(fds_before >= 0);

  SUBCASE(
      "normal exit with lingering output-holding descendant reports Orphaned "
      "Pipe") {
    const auto start = EventLoop::Now();
    ProcDriver::SpawnConfig config;
    config.merge_stderr = true;
    config.orphan_pipe_drain_window = 200ms;

    Captured captured;
    const auto spawn =
        procs.Spawn({"/bin/sh", "-c", "sleep 60 & echo $!; echo ok; exit 0"},
                    config, {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());

    const pike::Status st = loop.RunUntil(*spawn, start + 5s);
    REQUIRE(st.has_value());
    const auto elapsed = EventLoop::Now() - start;
    CHECK(elapsed >= 150ms);
    CHECK(elapsed < 1500ms);
    REQUIRE(captured.finished);
    CHECK(captured.exit_calls == 1);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
    CHECK(captured.outcome.exit_code == 0);
    CHECK(captured.outcome.orphaned_pipe);
    CHECK(captured.outcome.stdout_data.find("ok\n") != std::string::npos);

    const long descendant_pid = std::atol(captured.outcome.stdout_data.c_str());
    REQUIRE(descendant_pid > 1);
    CHECK(WaitProcessNotAlive(descendant_pid, 2s));

    int status = 0;
    errno = 0;
    CHECK(waitpid(-1, &status, WNOHANG) == -1);
    CHECK(errno == ECHILD);
    CHECK(CountOpenFds() == fds_before);
  }

  SUBCASE(
      "non-zero exit with lingering output-holding descendant preserves exit "
      "code") {
    const auto start = EventLoop::Now();
    ProcDriver::SpawnConfig config;
    config.merge_stderr = true;
    config.orphan_pipe_drain_window = 200ms;

    Captured captured;
    const auto spawn =
        procs.Spawn({"/bin/sh", "-c", "sleep 60 & echo $!; echo fail; exit 1"},
                    config, {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());

    const pike::Status st = loop.RunUntil(*spawn, start + 5s);
    REQUIRE(st.has_value());
    const auto elapsed = EventLoop::Now() - start;
    CHECK(elapsed >= 150ms);
    CHECK(elapsed < 1500ms);
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
    CHECK(captured.outcome.exit_code == 1);
    CHECK(captured.outcome.orphaned_pipe);
    CHECK(captured.outcome.stdout_data.find("fail\n") != std::string::npos);

    const long descendant_pid = std::atol(captured.outcome.stdout_data.c_str());
    REQUIRE(descendant_pid > 1);
    CHECK(WaitProcessNotAlive(descendant_pid, 2s));
    CHECK(CountOpenFds() == fds_before);
  }

  SUBCASE(
      "clean exit without lingering descendants does not report Orphaned "
      "Pipe") {
    ProcDriver::SpawnConfig config;
    config.merge_stderr = true;
    config.orphan_pipe_drain_window = 200ms;

    Captured captured;
    const auto spawn = procs.Spawn({"/bin/sh", "-c", "printf clean; exit 0"},
                                   config, {}, CaptureExit(captured));
    REQUIRE(spawn.has_value());

    const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
    REQUIRE(st.has_value());
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kExited);
    CHECK(captured.outcome.exit_code == 0);
    CHECK_FALSE(captured.outcome.orphaned_pipe);
    CHECK(captured.outcome.stdout_data == "clean");
    CHECK(CountOpenFds() == fds_before);
  }

  SUBCASE(
      "cancellation during the drain window stops descendants and reports "
      "cancellation") {
    ProcDriver::SpawnConfig config;
    config.merge_stderr = true;
    config.orphan_pipe_drain_window = 2000ms;

    Captured captured;
    const auto spawn =
        procs.Spawn({"/bin/sh", "-c", "sleep 60 & echo $!; exit 0"}, config, {},
                    CaptureExit(captured));
    REQUIRE(spawn.has_value());

    (void)loop.ScheduleTimerAfter(60ms, [&] { CHECK(procs.Cancel(*spawn)); });

    const pike::Status st = loop.RunUntil(*spawn, EventLoop::Now() + 5s);
    REQUIRE(st.has_value());
    REQUIRE(captured.finished);
    CHECK(captured.outcome.reason == ProcDriver::ExitReason::kCancelled);
    CHECK_FALSE(captured.outcome.orphaned_pipe);

    const long descendant_pid = std::atol(captured.outcome.stdout_data.c_str());
    REQUIRE(descendant_pid > 1);
    CHECK(WaitProcessNotAlive(descendant_pid, 2s));
    CHECK(CountOpenFds() == fds_before);
  }
}

TEST_CASE(
    "ProcDriver forcibly terminates an unresponsive process tree after the "
    "grace period expires") {
  EventLoop loop;
  ProcDriver procs(loop);
  const long fds_before = CountOpenFds();
  REQUIRE(fds_before >= 0);

  const auto start = EventLoop::Now();
  ProcDriver::SpawnConfig config;
  config.merge_stderr = true;
  config.deadline = start + 120ms;
  config.termination_grace = 100ms;

  Captured captured;
  const auto spawn = procs.Spawn({"/bin/sh", "-c",
                                  "trap '' TERM; "
                                  "/bin/sh -c \"trap '' TERM; sleep 60\" & "
                                  "printf '%s\\n%s\\n' $$ $!; wait"},
                                 config, {}, CaptureExit(captured));
  REQUIRE(spawn.has_value());

  const pike::Status st = loop.RunUntil(*spawn, start + 5s);
  REQUIRE(st.has_value());
  const auto elapsed = EventLoop::Now() - start;
  CHECK(elapsed >= 180ms);
  CHECK(elapsed < 2s);
  REQUIRE(captured.finished);
  CHECK(captured.outcome.reason == ProcDriver::ExitReason::kTimeout);
  CHECK_FALSE(captured.outcome.orphaned_pipe);

  const std::string& out = captured.outcome.stdout_data;
  const std::size_t nl1 = out.find('\n');
  REQUIRE(nl1 != std::string::npos);
  const std::size_t nl2 = out.find('\n', nl1 + 1);
  REQUIRE(nl2 != std::string::npos);
  const long leader_pid = std::atol(out.substr(0, nl1).c_str());
  const long child_pid = std::atol(out.substr(nl1 + 1, nl2 - nl1 - 1).c_str());
  REQUIRE(leader_pid > 1);
  REQUIRE(child_pid > 1);

  errno = 0;
  CHECK(kill(static_cast<pid_t>(leader_pid), 0) == -1);
  CHECK(errno == ESRCH);
  CHECK(WaitProcessNotAlive(child_pid, 2s));

  int status = 0;
  errno = 0;
  CHECK(waitpid(-1, &status, WNOHANG) == -1);
  CHECK(errno == ECHILD);
  CHECK(CountOpenFds() == fds_before);
}

TEST_CASE(
    "ProcDriver safely handles destruction from within an output callback") {
  for (const bool retain : {false, true}) {
    CAPTURE(retain);
    EventLoop loop;
    auto driver = std::make_unique<ProcDriver>(loop);
    const pike::OpId done = loop.CreateOp();
    bool saw_output = false;

    ProcDriver::SpawnConfig cfg{};
    cfg.retain_output = retain;
    const auto spawned = driver->Spawn(
        {"/bin/sh", "-c", "printf 'first\\n'; printf 'second\\n'"}, cfg,
        [&driver, &loop, done, &saw_output,
         sentinel = std::string{"live-capture"}](ProcDriver::Stream,
                                                 std::string_view chunk) {
          if (!chunk.empty()) {
            saw_output = true;
            // Destroying ProcDriver mid-callback must leave captured callback
            // state valid until the callback returns.
            driver.reset();
            CHECK(sentinel == "live-capture");
            loop.Complete(done);
          }
        },
        [](pike::OpId, const ProcDriver::Outcome&) {});
    REQUIRE(spawned.has_value());
    REQUIRE(loop.RunUntil(done, EventLoop::Now() + 5s).has_value());
    CHECK(saw_output);
    CHECK(driver == nullptr);

    // Drain any background teardown timers/reaping cleanly.
    const pike::OpId settle = loop.CreateOp();
    (void)loop.ScheduleTimer(EventLoop::Now() + 50ms,
                             [&] { loop.Complete(settle); });
    REQUIRE(loop.RunUntil(settle, EventLoop::Now() + 2s).has_value());
  }
}
