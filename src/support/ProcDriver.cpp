#include "pike/support/ProcDriver.hpp"

#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/UniqueFd.hpp"

#include <dirent.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/prctl.h>
#if __has_include(<linux/landlock.h>)
#include <linux/landlock.h>
#define PIKE_HAVE_LANDLOCK 1
#endif
#endif
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <unordered_set>
#include <utility>

namespace pike {
namespace {

constexpr std::size_t kReadChunkBytes = std::size_t{64} * 1024;
// Maximum bytes drained from one stream per reactor dispatch. Yielding
// between dispatches (level-triggered readiness resumes the drain) keeps a
// continuously-producing child from monopolizing the reactor thread and
// starving timers or sibling operations.
constexpr std::size_t kMaxDrainPerDispatchBytes = std::size_t{64} * 1024;

// Generous bound for the kernel to confirm a child exec. Normal
// confirmation arrives in microseconds; exceeding it means the child was
// stopped before exec and the spawn is abandoned.
constexpr std::chrono::seconds kExecConfirmTimeout{10};
constexpr EventLoop::Milliseconds kMaxPipeDrain{200};

// RAII owner for a freshly created pipe. Every Spawn setup exit (success,
// exec failure, registration failure) is a normal scope exit, so the
// destructor reliably reclaims whatever has not been handed over to the child
// or the reactor registry.
struct OwnedPipe {
  UniqueFd read_fd{};
  UniqueFd write_fd{};
};

Result<OwnedPipe> MakePipe(int flags) {
  std::array<int, 2> fds{-1, -1};
  if (pipe2(fds.data(), flags) != 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }
  return OwnedPipe{.read_fd = UniqueFd{fds[0]}, .write_fd = UniqueFd{fds[1]}};
}

// Move-only RAII owner for a POSIX descriptor optionally registered on
// EventLoop. Always unregisters before closing so a reused fd number can never
// be shadowed by a stale epoll watch entry.
class WatchedFd {
 public:
  explicit WatchedFd(EventLoop& loop) noexcept : loop_(&loop) {}
  ~WatchedFd() noexcept { Close(); }
  WatchedFd(const WatchedFd&) = delete;
  WatchedFd& operator=(const WatchedFd&) = delete;
  WatchedFd(WatchedFd&&) = delete;
  WatchedFd& operator=(WatchedFd&&) = delete;

  void Assign(UniqueFd fd) noexcept {
    Close();
    fd_ = std::move(fd);
  }

  [[nodiscard]] Status Register(std::uint32_t events,
                                EventLoop::FdCallback cb) {
    if (!fd_.Valid() || registered_) {
      return Ok();
    }
    Status st = loop_->RegisterFd(fd_.Get(), events, std::move(cb));
    if (st.has_value()) {
      registered_ = true;
    }
    return st;
  }

  void Unregister() noexcept {
    if (fd_.Valid() && registered_) {
      (void)loop_->RemoveFd(fd_.Get());
      registered_ = false;
    }
  }

  void Close() noexcept {
    Unregister();
    (void)fd_.Close();
  }

  [[nodiscard]] int Get() const noexcept { return fd_.Get(); }
  [[nodiscard]] bool Valid() const noexcept { return fd_.Valid(); }

 private:
  EventLoop* loop_;
  UniqueFd fd_{};
  bool registered_{false};
};

// Reads the exec-status pipe once it is reported readable: a zero-length
// read means exec succeeded (CLOEXEC closed the child's copy); a payload is
// the child's exec errno. Returns -1 when nothing could be read yet.
int DecodeExecStatus(int fd) noexcept {
  for (;;) {
    int err = 0;
    const ssize_t n = read(fd, &err, sizeof(err));
    if (n == static_cast<ssize_t>(sizeof(err))) {
      return err;
    }
    if (n == 0) {
      return 0;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return -1;
    }
    return errno > 0 ? errno : EIO;
  }
}

int OpenPidfd(pid_t pid) noexcept {
#ifdef SYS_pidfd_open
  // pidfd_open only accepts PIDFD_NONBLOCK (= O_NONBLOCK); the returned
  // descriptor is close-on-exec by design.
  return static_cast<int>(::syscall(SYS_pidfd_open, pid, O_NONBLOCK));
#else
  (void)pid;
  errno = ENOSYS;
  return -1;
#endif
}

// Observe the original child through its pidfd. WNOWAIT keeps the leader's
// PID and group ID reserved until the last signal has been sent.
int WaitForExit(int pidfd, siginfo_t& info, int flags) noexcept {
  int result = 0;
  do {
    result = ::waitid(P_PIDFD, static_cast<id_t>(pidfd), &info,
                      WEXITED | WNOHANG | flags);
  } while (result < 0 && errno == EINTR);
  return result;
}

// Linux 6.9 added PIDFD_SIGNAL_PROCESS_GROUP. It continues to address
// the original group after reaping its leader, even if the PID is reused.
constexpr unsigned int kProcessGroup = 1U << 2;

bool SignalProcessGroup(pid_t pid, int sig, int pidfd = -1) noexcept {
  siginfo_t info{};
  if (pidfd >= 0) {
    if (WaitForExit(pidfd, info, WNOWAIT) != 0 && errno != EAGAIN) return false;
    if (::syscall(SYS_pidfd_send_signal, pidfd, sig, nullptr, kProcessGroup) ==
        0) {
      return true;
    }
    if (errno != EINVAL && errno != ESRCH) return false;
    if (errno == ESRCH && info.si_pid != 0) return false;
    if (errno == EINVAL && ::kill(-pid, sig) == 0) return true;
    // Before setsid the child has no group of its own yet.
    if (info.si_pid == 0 && errno == ESRCH) {
      (void)::syscall(SYS_pidfd_send_signal, pidfd, sig, nullptr, 0U);
    }
    return false;
  }
  // Setup failed before a pidfd was available. The spawning thread is the
  // sole waiter and still owns the child until the cleanup handoff.
  if (::waitid(P_PID, static_cast<id_t>(pid), &info,
               WEXITED | WNOHANG | WNOWAIT) != 0)
    return false;
  if (::kill(-pid, sig) == 0) return true;
  if (errno == ESRCH && info.si_pid == 0) (void)::kill(pid, sig);
  return false;
}

void KillProcessGroup(pid_t pid) noexcept { SignalProcessGroup(pid, SIGKILL); }

struct CaughtSignals {
  std::array<int, 128> signals{};
  std::size_t count{0};
};

// Scans current signal dispositions while all signals are blocked before
// fork(), keeping the post-fork pre-exec window minimal: the child only calls
// sigaction() for signals that actually have custom handlers, leaving SIG_DFL
// and SIG_IGN dispositions untouched.
CaughtSignals CollectCaughtSignals() noexcept {
  CaughtSignals caught{};
#ifdef NSIG
  const int signal_limit = NSIG;
#else
  const int signal_limit = SIGRTMAX + 1;
#endif
  for (int sig = 1; sig < signal_limit; ++sig) {
    struct sigaction current{};
    if (::sigaction(sig, nullptr, &current) != 0) {
      continue;
    }
    const bool is_caught =
        (current.sa_flags & SA_SIGINFO) != 0 ||
        (current.sa_handler != SIG_DFL && current.sa_handler != SIG_IGN);
    if (is_caught && caught.count < caught.signals.size()) {
      caught.signals[caught.count++] = sig;
    }
  }
  return caught;
}

// Async-signal-safe reset of every caught signal handler to SIG_DFL while
// keeping SIG_IGN dispositions intact. Called in the child while all signals
// are blocked across fork() so parent handlers can never run before exec.
void ResetCaughtSignalsToDefault(const CaughtSignals& caught) noexcept {
  struct sigaction default_action{};
  default_action.sa_handler = SIG_DFL;
  sigemptyset(&default_action.sa_mask);
  for (std::size_t i = 0; i < caught.count; ++i) {
    (void)::sigaction(caught.signals[i], &default_action, nullptr);
  }
}

// Timer retries need no new descriptor and never block the reactor.
class TimedReaper : public std::enable_shared_from_this<TimedReaper> {
  struct PassKey {};

 public:
  static void Start(EventLoop& loop, pid_t pid) {
    auto entry = std::make_shared<TimedReaper>(PassKey{}, loop, pid);
    entry->Schedule();
  }
  TimedReaper(PassKey, EventLoop& loop, pid_t pid) : loop_(loop), pid_(pid) {}
  ~TimedReaper() { (void)Reap(); }
  TimedReaper(const TimedReaper&) = delete;
  TimedReaper& operator=(const TimedReaper&) = delete;
  TimedReaper(TimedReaper&&) = delete;
  TimedReaper& operator=(TimedReaper&&) = delete;

 private:
  bool Reap() noexcept {
    if (done_) return true;
    int status = 0;
    pid_t result = 0;
    do {
      result = waitpid(pid_, &status, WNOHANG);
    } while (result < 0 && errno == EINTR);
    done_ = result == pid_ || (result < 0 && errno == ECHILD);
    return done_;
  }
  void Schedule() {
    (void)loop_.ScheduleTimerAfter(delay_, [self = shared_from_this()] {
      if (!self->Reap()) {
        // A child stuck in uninterruptible sleep can stay unreaped for a
        // long time; back off so the retry chain never runs at 100 Hz.
        self->delay_ = std::min(self->delay_ * 2, kMaxRetryDelay);
        self->Schedule();
      }
    });
  }
  static constexpr std::chrono::milliseconds kMaxRetryDelay{250};
  EventLoop& loop_;
  pid_t pid_;
  std::chrono::milliseconds delay_{10};
  bool done_{false};
};

// Observe pidfd readiness without consuming the leader's wait status until
// the last possible group signal. Detached reapers consume it on readiness.
// The child record and the fd registration each hold a shared_ptr: when the
// driver dies first, the registration keeps the reaper alive and the reap
// still completes on a later dispatch. A reaper created without a hook is
// fire-and-forget (failed-spawn cleanup); one with a hook notifies the
// owning driver so the operation can finalize.
class ReapEntry {
  struct PassKey {};

 public:
  using Hook = std::move_only_function<void()>;

  // Takes ownership of `pidfd` and registers it with the loop. On failure
  // the descriptor is closed and the caller retains the unreaped child.
  [[nodiscard]] static Result<std::shared_ptr<ReapEntry>> Start(
      EventLoop& loop, int pidfd, pid_t pid, Hook hook = {}) {
    auto entry = std::make_shared<ReapEntry>(PassKey{}, loop, pidfd, pid);
    if (const Status reg = loop.RegisterFd(
            pidfd, EPOLLIN, [entry](std::uint32_t) { entry->OnReady(); });
        !reg.has_value()) {
      (void)entry->pidfd_.Close();
      // The caller still owns the unreaped child and will kill it before
      // handing it to the timer fallback. Do not consume its wait status.
      entry->reaped_ = true;
      return std::unexpected(reg.error());
    }
    entry->hook_ = std::move(hook);
    return entry;
  }

  ReapEntry(PassKey, EventLoop& loop, int pidfd, pid_t pid)
      : loop_(loop), pid_(pid), pidfd_(pidfd) {}

  ~ReapEntry() {
    // The registry is tearing down or the watch was already removed.
    // Only a nonblocking reap is safe here.
    if (final_cleanup_ && !reaped_) {
      (void)SignalGroup(SIGKILL);
      ReapBestEffort();
      if (!reaped_) {
        EventLoop::WriteCleanupOutput(
            STDERR_FILENO, "Unreaped child " + std::to_string(pid_) + "\n");
      }
    } else {
      ReapBestEffort();
    }
  }

  ReapEntry(const ReapEntry&) = delete;
  ReapEntry& operator=(const ReapEntry&) = delete;
  ReapEntry(ReapEntry&&) = delete;
  ReapEntry& operator=(ReapEntry&&) = delete;

  [[nodiscard]] bool Observed() const noexcept { return observed_; }

  [[nodiscard]] int PidFd() const noexcept { return pidfd_.Get(); }

  bool SignalGroup(int sig) const noexcept {
    if (!reaped_) return SignalProcessGroup(pid_, sig, pidfd_.Get());
    // Never use a numeric PID after releasing the leader's wait status.
    return ::syscall(SYS_pidfd_send_signal, pidfd_.Get(), sig, nullptr,
                     kProcessGroup) == 0;
  }

  // A zombie leader alone makes a group probe succeed. On kernels with
  // pidfd group signaling, reap it and probe the same group again. Older
  // kernels need the unreaped leader to reserve the numeric group ID.
  bool GroupGone() noexcept {
    if (!reaped_) {
      if (::syscall(SYS_pidfd_send_signal, pidfd_.Get(), 0, nullptr,
                    kProcessGroup) != 0)
        return false;
      ReapBestEffort();
    }
    return reaped_ && !SignalGroup(0) && errno == ESRCH;
  }

  siginfo_t Reap() noexcept {
    ReapBestEffort();
    return status_;
  }

  void Detach() noexcept {
    hook_ = nullptr;
    if (observed_) ReapBestEffort();
  }

  // The pidfd watch owns the reaper after its driver disappears. Keep the
  // leader's identity through the final group signal, even on early exit.
  static void FinishOnExit(const std::shared_ptr<ReapEntry>& entry,
                           EventLoop::Milliseconds eof_grace) {
    entry->hook_ = nullptr;
    entry->final_cleanup_ = true;
    entry->loop_.TrackCleanup();
    if (eof_grace <= EventLoop::Milliseconds{0} || entry->observed_) {
      entry->KillAndReap();
      return;
    }
    (void)entry->loop_.ScheduleTimerAfter(eof_grace, [entry] {
      if (!entry->final_cleanup_) return;
      entry->waiting_for_kill_ = true;
      (void)entry->SignalGroup(SIGTERM);
      (void)entry->loop_.ScheduleTimerAfter(std::chrono::seconds{2},
                                            [entry] { entry->KillAndReap(); });
    });
  }

 private:
  void KillAndReap() noexcept {
    waiting_for_kill_ = false;
    (void)SignalGroup(SIGKILL);
    if (observed_) FinishReap();
  }

  void FinishReap() noexcept {
    ReapBestEffort();
    if (final_cleanup_) {
      final_cleanup_ = false;
      loop_.FinishCleanup();
    }
  }

  void OnReady() {
    siginfo_t info{};
    if (WaitForExit(pidfd_.Get(), info, WNOWAIT) != 0) {
      if (errno != ECHILD) return;
      reaped_ = true;
    } else if (info.si_pid == 0) {
      return;
    }
    observed_ = true;
    if (pidfd_.Valid()) {
      // Stop readiness notifications, but keep the pidfd for signaling and
      // final reaping even if this callback releases the driver.
      (void)loop_.RemoveFd(pidfd_.Get());
    }
    // Run the hook last, moved to a local so it outlives a `this` released
    // by the callback.
    Hook hook = std::move(hook_);
    if (hook) {
      hook();
    } else if (!waiting_for_kill_) {
      FinishReap();
    }
  }

  void ReapBestEffort() noexcept {
    if (reaped_) {
      return;
    }
    if (WaitForExit(pidfd_.Get(), status_, 0) == 0) {
      reaped_ = status_.si_pid != 0;
    } else if (errno == ECHILD) {
      reaped_ = true;
      status_ = {};
    }
    // Still exiting: left for init to reap after this process exits.
  }

  EventLoop& loop_;
  pid_t pid_;
  UniqueFd pidfd_;
  bool observed_{false};
  bool reaped_{false};
  bool final_cleanup_{false};
  bool waiting_for_kill_{false};
  siginfo_t status_{};
  Hook hook_{};
};

// The loop owns either the pidfd watch or the descriptor-free timer retry.
void AbandonChild(EventLoop& loop, pid_t pid, int pidfd) {
  KillProcessGroup(pid);
  if (pidfd < 0 || !ReapEntry::Start(loop, pidfd, pid).has_value()) {
    TimedReaper::Start(loop, pid);
  }
}

bool ContainsNul(std::string_view value) noexcept {
  return value.find('\0') != std::string_view::npos;
}

// Writes to a pipe without letting a closed reader raise SIGPIPE. The
// signal is blocked only for the duration of the call; a pending SIGPIPE
// generated while blocked is consumed with sigtimedwait so it can never be
// delivered later when the mask is restored. The reactor is single
// threaded, so the mask swap cannot race another write.
ssize_t WriteNoSigpipe(int fd, const void* data, std::size_t size) noexcept {
  sigset_t pipe_set;
  sigset_t old_set;
  sigemptyset(&pipe_set);
  sigaddset(&pipe_set, SIGPIPE);
  if (::pthread_sigmask(SIG_BLOCK, &pipe_set, &old_set) != 0) {
    return ::write(fd, data, size);
  }
  const ssize_t written = ::write(fd, data, size);
  const int write_errno = errno;
  if (written < 0 && write_errno == EPIPE) {
    sigset_t pending;
    sigemptyset(&pending);
    if (::sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
      const timespec zero{.tv_sec = 0, .tv_nsec = 0};
      (void)::sigtimedwait(&pipe_set, nullptr, &zero);
    }
  }
  (void)::pthread_sigmask(SIG_SETMASK, &old_set, nullptr);
  errno = write_errno;
  return written;
}

enum class ChildState : std::uint8_t {
  kConfirmingExec = 0,
  kRunning,
};

Error MakeExecFailedError(std::string_view executable, int exec_status) {
  Error err = MakeError(ErrorCode::kSubprocessFailed,
                        std::string("ProcDriver::Spawn failed to exec ")
                            .append(executable)
                            .append(": ")
                            .append(std::strerror(exec_status)));
  err.WithSysOrHttpCode(exec_status);
  return err;
}

}  // namespace

std::string ProcDriver::Outcome::DescribeStatus() const {
  switch (reason) {
    case ExitReason::kExited:
      return "exited with code " + std::to_string(exit_code);
    case ExitReason::kSignaled:
      return "terminated by signal " + std::to_string(term_signal);
    case ExitReason::kTimeout:
      return "timed out";
    case ExitReason::kCancelled:
      return "was cancelled";
    case ExitReason::kSpawnFailed:
      return SpawnError().message;
    case ExitReason::kUnknown:
      return "exit status is unknown";
  }
  return "exit status is unknown";
}

Error ProcDriver::Outcome::SpawnError(std::string_view fallback_prefix) const {
  Error err = spawn_error.value_or(MakeError(
      ErrorCode::kSubprocessFailed,
      exec_errno != 0
          ? std::string{fallback_prefix} + ": " + std::strerror(exec_errno)
          : std::string{fallback_prefix}));
  if (err.sys_or_http_code == 0 && exec_errno != 0) {
    err.WithSysOrHttpCode(exec_errno);
  }
  return err;
}

struct ProcDriver::Child {
  explicit Child(EventLoop& loop) noexcept
      : exec_read(loop),
        out_read(loop),
        err_read(loop),
        in_write(loop),
        exec_confirm_timer(loop),
        deadline_timer(loop),
        grace_timer(loop),
        orphan_drain_timer(loop),
        deferred_finish_timer(loop) {}

  pid_t pid{-1};
  std::string executable{};
  ChildState state{ChildState::kConfirmingExec};
  WatchedFd exec_read;
  WatchedFd out_read;
  WatchedFd err_read;
  WatchedFd in_write;
  OpId op{0};
  ScopedLoopTimer exec_confirm_timer;
  ScopedLoopTimer deadline_timer;
  ScopedLoopTimer grace_timer;
  ScopedLoopTimer orphan_drain_timer;
  ScopedLoopTimer deferred_finish_timer;
  SpawnConfig config{};
  OutputCallback on_output{};
  ExitCallback on_exit{};
  StdinWritableCallback on_stdin_writable{};
  std::shared_ptr<ReapEntry> reaper{};
  std::string out_data{};
  std::string err_data{};
  bool out_truncated{false};
  bool err_truncated{false};
  bool out_eof{false};
  bool err_eof{false};
  bool closing{false};
  bool termination_started{false};
  bool sigkill_sent{false};
  bool orphaned_pipe{false};
  bool orphaned_group_signaled{false};
  bool spawn_failed{false};
  int exec_errno{0};
  std::optional<Error> spawn_error{};
  ExitReason pending_reason{ExitReason::kExited};
};

ProcDriver::ProcDriver(EventLoop& loop) : loop_(loop) {}

ProcDriver::~ProcDriver() {
  lifetime_.Invalidate();
  for (auto& [op, child] : children_) {
    (void)op;
    if (loop_.IsCleaningUp()) {
      ReapEntry::FinishOnExit(child->reaper, child->config.final_eof_grace);
    } else {
      if (!child->sigkill_sent) child->reaper->SignalGroup(SIGKILL);
      child->reaper->Detach();
    }
  }
  // Destroying each Child cancels all ScopedLoopTimers and unregisters and
  // closes all WatchedFds before returning. Destruction never waits for a
  // child to exit: SIGKILL does not guarantee a prompt exit (e.g. a child in
  // uninterruptible sleep), and blocking on it here would stall the reactor
  // thread. Loop-held registrations keep the reapers alive until they reap on
  // later dispatches.
  children_.clear();
}

namespace {

struct PreparedSandbox {
  bool enabled{false};
  bool require_enforcement{false};
  const char* const* writable_paths{nullptr};
  std::size_t writable_count{0};
  std::uint64_t max_memory_bytes{0};
  std::uint64_t max_processes{0};
};

bool ApplyChildSandbox(const PreparedSandbox& sb) noexcept {
  if (!sb.enabled) return true;
  if (sb.max_memory_bytes > 0U) {
    struct rlimit rl{};
    rl.rlim_cur = static_cast<rlim_t>(sb.max_memory_bytes);
    rl.rlim_max = static_cast<rlim_t>(sb.max_memory_bytes);
    (void)::setrlimit(RLIMIT_AS, &rl);
  }
  if (sb.max_processes > 0U) {
    struct rlimit rl{};
    rl.rlim_cur = static_cast<rlim_t>(sb.max_processes);
    rl.rlim_max = static_cast<rlim_t>(sb.max_processes);
    (void)::setrlimit(RLIMIT_NPROC, &rl);
  }
#if defined(__linux__) && defined(PIKE_HAVE_LANDLOCK) &&                      \
    defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_add_rule) && \
    defined(SYS_landlock_restrict_self)
  const long abi = ::syscall(SYS_landlock_create_ruleset, nullptr,
                             std::size_t{0}, LANDLOCK_CREATE_RULESET_VERSION);
  if (abi < 1 || (sb.require_enforcement && abi < 3)) {
    return false;
  }
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    return false;
  }
  constexpr std::uint64_t kReadAccess = LANDLOCK_ACCESS_FS_EXECUTE |
                                        LANDLOCK_ACCESS_FS_READ_FILE |
                                        LANDLOCK_ACCESS_FS_READ_DIR;
  std::uint64_t write_dir_access =
      LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_REMOVE_DIR |
      LANDLOCK_ACCESS_FS_REMOVE_FILE | LANDLOCK_ACCESS_FS_MAKE_CHAR |
      LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
      LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO |
      LANDLOCK_ACCESS_FS_MAKE_BLOCK | LANDLOCK_ACCESS_FS_MAKE_SYM;
  std::uint64_t write_file_access = LANDLOCK_ACCESS_FS_WRITE_FILE;
#ifdef LANDLOCK_ACCESS_FS_REFER
  if (abi >= 2) {
    write_dir_access |= LANDLOCK_ACCESS_FS_REFER;
  }
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
  if (abi >= 3) {
    write_dir_access |= LANDLOCK_ACCESS_FS_TRUNCATE;
    write_file_access |= LANDLOCK_ACCESS_FS_TRUNCATE;
  }
#endif
  struct landlock_ruleset_attr attr{};
  attr.handled_access_fs = kReadAccess | write_dir_access;
  const int ruleset_fd = static_cast<int>(
      ::syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0U));
  if (ruleset_fd < 0) {
    return false;
  }
  auto add_path_rule = [ruleset_fd](const char* path,
                                    std::uint64_t allowed) noexcept {
    if (path == nullptr || path[0] == '\0') return false;
    const int pfd = ::open(path, O_PATH | O_CLOEXEC);
    if (pfd < 0) return false;
    struct landlock_path_beneath_attr rule{};
    rule.allowed_access = allowed;
    rule.parent_fd = pfd;
    const bool added = ::syscall(SYS_landlock_add_rule, ruleset_fd,
                                 LANDLOCK_RULE_PATH_BENEATH, &rule, 0U) == 0;
    ::close(pfd);
    return added;
  };
  bool complete = add_path_rule("/", kReadAccess);
  for (std::size_t i = 0; i < sb.writable_count; ++i) {
    const char* p = sb.writable_paths[i];
    if (p == nullptr || p[0] == '\0') continue;
    struct stat st{};
    if (::stat(p, &st) != 0 ||
        (sb.require_enforcement && !S_ISDIR(st.st_mode))) {
      complete = false;
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      complete &= add_path_rule(p, kReadAccess | write_dir_access);
    } else {
      complete &=
          add_path_rule(p, LANDLOCK_ACCESS_FS_READ_FILE | write_file_access);
    }
  }
  const bool restricted =
      ::syscall(SYS_landlock_restrict_self, ruleset_fd, 0U) == 0;
  ::close(ruleset_fd);
  return complete && restricted;
#else
  return false;
#endif
}

[[noreturn]] void ExecInChild(
    int in_read_fd, int out_write_fd, int err_write_fd, int exec_write_fd,
    pid_t parent_pid, const CaughtSignals& caught_signals,
    const std::optional<std::string>& working_directory,
    const PreparedSandbox& sandbox, char* const* argv_ptrs, char** envp_ptrs) {
  // Child: only async-signal-safe setup, no allocation, then exec.
  setsid();
  if (in_read_fd >= 0) {
    dup2(in_read_fd, STDIN_FILENO);
    if (in_read_fd != STDIN_FILENO) {
      close(in_read_fd);
    }
    // The pipe ends were created O_NONBLOCK for the parent's end; the
    // child's stdin must stay blocking so its reads never see EAGAIN.
    const int in_flags = fcntl(STDIN_FILENO, F_GETFL);
    if (in_flags >= 0) {
      fcntl(STDIN_FILENO, F_SETFL, in_flags & ~O_NONBLOCK);
    }
  } else {
    const int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null_fd >= 0) {
      dup2(null_fd, STDIN_FILENO);
      if (null_fd != STDIN_FILENO) {
        close(null_fd);
      }
    }
  }
  dup2(out_write_fd, STDOUT_FILENO);
  dup2(err_write_fd, STDERR_FILENO);
  // Pipe write ends were created O_NONBLOCK for the parent; the child's
  // stdio must stay blocking so its writes never see EAGAIN.
  const int out_flags = fcntl(STDOUT_FILENO, F_GETFL);
  if (out_flags >= 0) {
    fcntl(STDOUT_FILENO, F_SETFL, out_flags & ~O_NONBLOCK);
  }
  const int err_flags = fcntl(STDERR_FILENO, F_GETFL);
  if (err_flags >= 0) {
    fcntl(STDERR_FILENO, F_SETFL, err_flags & ~O_NONBLOCK);
  }
#ifdef __linux__
  // Orphan backstop for abrupt parent death (SIGKILL, OOM, crash): pdeathsig
  // survives execve for normal binaries. Check getppid() after arming to close
  // the fork-to-prctl race window.
  (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
  if (::getppid() != parent_pid) {
    _exit(127);
  }
#else
  (void)parent_pid;
#endif
  if (working_directory.has_value()) {
    if (chdir(working_directory->c_str()) != 0) {
      const int chdir_errno = errno;
      const ssize_t ignored =
          write(exec_write_fd, &chdir_errno, sizeof(chdir_errno));
      (void)ignored;
      _exit(127);
    }
  }
  if (envp_ptrs != nullptr) {
    ::environ = envp_ptrs;
  }
  if (!ApplyChildSandbox(sandbox) && sandbox.require_enforcement) {
    const int sandbox_error = EPERM;
    const ssize_t ignored =
        write(exec_write_fd, &sandbox_error, sizeof(sandbox_error));
    (void)ignored;
    _exit(127);
  }
  ResetCaughtSignalsToDefault(caught_signals);
  // Start every child with an empty signal mask so parent signalfd masks
  // (e.g., SIGTERM/SIGHUP/SIGTSTP/SIGWINCH/SIGPIPE in TUI mode) never block
  // signal delivery inside spawned subprocesses.
  sigset_t empty_mask{};
  sigemptyset(&empty_mask);
  (void)::sigprocmask(SIG_SETMASK, &empty_mask, nullptr);
  execvp(argv_ptrs[0], argv_ptrs);
  const int exec_errno = errno;
  const ssize_t ignored = write(exec_write_fd, &exec_errno, sizeof(exec_errno));
  (void)ignored;
  _exit(127);
}

bool BuildChildEnvironment(
    const std::vector<std::pair<std::string, std::string>>& env_set,
    const std::vector<std::string>& env_unset,
    std::vector<std::string>& storage, std::vector<char*>& ptrs) {
  if (env_set.empty() && env_unset.empty()) {
    return false;
  }
  auto matches_key = [](std::string_view entry, std::string_view key) {
    return entry.size() > key.size() && entry.starts_with(key) &&
           entry[key.size()] == '=';
  };
  if (::environ != nullptr) {
    for (char** it = ::environ; *it != nullptr; ++it) {
      const std::string_view entry{*it};
      bool drop = false;
      for (const std::string& key : env_unset) {
        if (matches_key(entry, key)) {
          drop = true;
          break;
        }
      }
      if (!drop) {
        for (const auto& [key, val] : env_set) {
          (void)val;
          if (matches_key(entry, key)) {
            drop = true;
            break;
          }
        }
      }
      if (!drop) {
        storage.emplace_back(entry);
      }
    }
  }
  for (const auto& [key, val] : env_set) {
    storage.push_back(key + "=" + val);
  }
  ptrs.reserve(storage.size() + 1);
  for (std::string& entry : storage) {
    ptrs.push_back(entry.data());
  }
  ptrs.push_back(nullptr);
  return true;
}

}  // namespace

Result<OpId> ProcDriver::Spawn(std::vector<std::string> argv,
                               SpawnConfig config, OutputCallback on_output,
                               ExitCallback on_exit) {
  if (loop_.IsCleaningUp()) {
    return Fail(ErrorCode::kCancelled, "process cleanup has started");
  }
  if (argv.empty() || argv[0].empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "ProcDriver::Spawn requires a non-empty argv");
  }
  for (const std::string& arg : argv) {
    if (ContainsNul(arg)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "ProcDriver::Spawn argv contains an embedded NUL");
    }
  }
  for (const auto& [key, val] : config.env_set) {
    if (key.empty() || key.find('=') != std::string::npos || ContainsNul(key) ||
        ContainsNul(val)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "ProcDriver::Spawn env_set contains an invalid entry");
    }
  }
  for (const std::string& key : config.env_unset) {
    if (key.empty() || key.find('=') != std::string::npos || ContainsNul(key)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "ProcDriver::Spawn env_unset contains an invalid key");
    }
  }

  OwnedPipe out_pipe;
  OwnedPipe err_pipe;
  OwnedPipe in_pipe;
  PIKE_ASSIGN_OR_RETURN(out_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
  if (!config.merge_stderr) {
    PIKE_ASSIGN_OR_RETURN(err_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
  }
  if (config.stdin_pipe) {
    PIKE_ASSIGN_OR_RETURN(in_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
  }
  // CLOEXEC makes a successful exec close this end; the child writes its
  // exec errno here when execvp fails. Non-blocking so the confirmation can
  // be driven through the reactor instead of a stalling read.
  OwnedPipe exec_pipe;
  PIKE_ASSIGN_OR_RETURN(exec_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));

  std::vector<char*> argv_ptrs;
  argv_ptrs.reserve(argv.size() + 1);
  for (std::string& arg : argv) {
    argv_ptrs.push_back(arg.data());
  }
  argv_ptrs.push_back(nullptr);

  std::vector<std::string> env_storage;
  std::vector<char*> envp_ptrs;
  const bool has_custom_env = BuildChildEnvironment(
      config.env_set, config.env_unset, env_storage, envp_ptrs);

  const pid_t parent_pid = ::getpid();

  // Block all signals across fork() so no parent signal handler can execute
  // in the child before ExecInChild resets caught handlers to SIG_DFL.
  sigset_t all_signals{};
  sigset_t saved_signals{};
  sigfillset(&all_signals);
  const bool sigmask_saved =
      ::pthread_sigmask(SIG_BLOCK, &all_signals, &saved_signals) == 0;
  const CaughtSignals caught_signals = CollectCaughtSignals();

  const int in_read_fd = in_pipe.read_fd.Get();
  const int out_write_fd = out_pipe.write_fd.Get();
  const int err_write_fd =
      config.merge_stderr ? out_pipe.write_fd.Get() : err_pipe.write_fd.Get();
  const int exec_write_fd = exec_pipe.write_fd.Get();

  std::vector<const char*> sandbox_writable_ptrs;
  PreparedSandbox prepared_sandbox{};
  if (config.sandbox.enabled) {
    sandbox_writable_ptrs.reserve(config.sandbox.writable_paths.size());
    for (const std::string& p : config.sandbox.writable_paths) {
      if (!p.empty() && !ContainsNul(p)) {
        sandbox_writable_ptrs.push_back(p.c_str());
      }
    }
    prepared_sandbox.enabled = true;
    prepared_sandbox.require_enforcement = config.sandbox.require_enforcement;
    prepared_sandbox.writable_paths = sandbox_writable_ptrs.data();
    prepared_sandbox.writable_count = sandbox_writable_ptrs.size();
    prepared_sandbox.max_memory_bytes =
        config.sandbox.max_memory_bytes.value_or(0U);
    prepared_sandbox.max_processes = config.sandbox.max_processes.value_or(0U);
  }

  const pid_t pid = fork();
  if (pid == 0) {
    ExecInChild(in_read_fd, out_write_fd, err_write_fd, exec_write_fd,
                parent_pid, caught_signals, config.working_directory,
                prepared_sandbox, argv_ptrs.data(),
                has_custom_env ? envp_ptrs.data() : nullptr);
  }
  const int fork_errno = errno;
  if (sigmask_saved) {
    (void)::pthread_sigmask(SIG_SETMASK, &saved_signals, nullptr);
  }
  errno = fork_errno;
  if (pid < 0) {
    return Fail(ErrorCode::kIoError, std::strerror(fork_errno))
        .WithSysOrHttpCode(fork_errno);
  }

  // The child holds its own copies; the parent only reads/writes its pipe ends.
  out_pipe.write_fd.Reset();
  err_pipe.write_fd.Reset();
  exec_pipe.write_fd.Reset();
  in_pipe.read_fd.Reset();

  // Open the pidfd before confirming exec so every post-fork exit path —
  // failed exec, pump refusal, registration failure — can hand the child
  // to the reactor for asynchronous reaping instead of blocking on
  // waitpid while the child finishes its exit.
  const int pidfd = OpenPidfd(pid);
  if (pidfd < 0) {
    const int err = errno;
    AbandonChild(loop_, pid, -1);
    return Fail(ErrorCode::kIoError,
                "ProcDriver::Spawn: pidfd_open failed for child")
        .WithSysOrHttpCode(err);
  }

  // Confirm exec asynchronously on the reactor without pumping RunUntil:
  // watch exec_pipe.read_fd alongside the child's pidfd, arm a
  // confirmation deadline timer, and register stdout/stderr once exec succeeds.
  const OpId op = loop_.CreateOp();
  auto child = std::make_unique<Child>(loop_);
  child->pid = pid;
  child->executable = argv[0];
  child->state = ChildState::kConfirmingExec;
  child->exec_read.Assign(std::move(exec_pipe.read_fd));
  child->out_read.Assign(std::move(out_pipe.read_fd));
  if (config.merge_stderr) {
    child->err_eof = true;
  } else {
    child->err_read.Assign(std::move(err_pipe.read_fd));
  }
  if (config.stdin_pipe) {
    child->in_write.Assign(std::move(in_pipe.write_fd));
  }
  child->op = op;
  child->config = std::move(config);
  child->on_output = std::move(on_output);
  child->on_exit = std::move(on_exit);

  auto fail_spawn = [&](Error error) -> Result<OpId> {
    if (child->reaper) {
      child->reaper->SignalGroup(SIGKILL);
      // The pidfd registration stays live in the loop but detached from
      // this op: the reactor reaps the killed child on a later dispatch
      // without ever calling back into a driver that rejected the spawn.
      child->reaper->Detach();
    } else {
      KillProcessGroup(pid);
    }
    child.reset();
    loop_.Complete(op);
    return std::unexpected(std::move(error));
  };

  auto reaper =
      ReapEntry::Start(loop_, pidfd, pid, [this, op] { TryFinish(op); });
  if (!reaper.has_value()) {
    // Start consumed the pidfd. fail_spawn kills the child and closes pipes;
    // the timer retries the reap after this stack unwinds.
    TimedReaper::Start(loop_, pid);
    return fail_spawn(reaper.error());
  }
  child->reaper = std::move(*reaper);

  if (const Status reg = child->exec_read.Register(
          EPOLLIN, [this, op](std::uint32_t) { OnExecReadable(op); });
      !reg.has_value()) {
    return fail_spawn(reg.error());
  }

  child->exec_confirm_timer.ScheduleAfter(
      kExecConfirmTimeout, [this, op] { OnExecConfirmTimeout(op); });
  // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access cannot
  // track optionals through pointer-member indirection
  // (child->config.deadline).
  const auto& deadline = child->config.deadline;
  if (deadline.has_value()) {
    child->deadline_timer.Schedule(*deadline, [this, op] { OnDeadline(op); });
  }

  children_.emplace(op, std::move(child));
  return op;
}

Result<std::size_t> ProcDriver::WriteStdin(OpId op, std::string_view data) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return Fail(ErrorCode::kNotFound,
                "ProcDriver::WriteStdin: unknown operation");
  }
  Child& child = *it->second;
  if (!child.in_write.Valid()) {
    if (child.config.stdin_pipe) {
      return Fail(ErrorCode::kCancelled,
                  "ProcDriver::WriteStdin: child stdin is closed");
    }
    return Fail(ErrorCode::kInvalidArgument,
                "ProcDriver::WriteStdin: operation was not spawned with "
                "stdin_pipe");
  }

  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = WriteNoSigpipe(
        child.in_write.Get(), data.data() + written, data.size() - written);
    if (n > 0) {
      written += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const Status armed = ArmStdinWritable(op);
      if (!armed.has_value() && written == 0) {
        return std::unexpected(armed.error());
      }
      break;
    }
    if (n < 0 && errno == EPIPE) {
      // The child closed its stdin (or exited): EOF-equivalent, and the
      // remaining bytes are undeliverable. If exec confirmation is still
      // pending and already carries an exec/chdir errno, surface that
      // structured spawn failure instead of a generic EPIPE.
      CloseChildStdin(op);
      if (child.state == ChildState::kConfirmingExec &&
          child.exec_read.Valid()) {
        const int exec_status = DecodeExecStatus(child.exec_read.Get());
        if (exec_status > 0) {
          Error err = MakeExecFailedError(child.executable, exec_status);
          AbortConfirmingPipesAndTimers(op, child);
          child.spawn_failed = true;
          child.exec_errno = exec_status;
          child.spawn_error = err;
          if (child.reaper && child.reaper->Observed()) {
            ScheduleDeferredFinish(op, child);
          }
          return std::unexpected(std::move(err));
        }
      }
      return Fail(ErrorCode::kCancelled,
                  "ProcDriver::WriteStdin: child closed its stdin");
    }
    const int err = errno;
    CloseChildStdin(op);
    return Fail(ErrorCode::kIoError,
                std::string{"ProcDriver::WriteStdin: "} + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  return written;
}

Status ProcDriver::SetStdinWritableCallback(OpId op,
                                            StdinWritableCallback callback) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return Fail(ErrorCode::kNotFound,
                "ProcDriver::SetStdinWritableCallback: unknown operation");
  }
  if (!it->second->config.stdin_pipe) {
    return Fail(ErrorCode::kInvalidArgument,
                "ProcDriver::SetStdinWritableCallback: operation was not "
                "spawned with stdin_pipe");
  }
  it->second->on_stdin_writable = std::move(callback);
  return Ok();
}

Status ProcDriver::CloseStdin(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return Fail(ErrorCode::kNotFound,
                "ProcDriver::CloseStdin: unknown operation");
  }
  CloseChildStdin(op);
  return Ok();
}

Status ProcDriver::ArmStdinWritable(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return Fail(ErrorCode::kNotFound,
                "ProcDriver::ArmStdinWritable: unknown operation");
  }
  return it->second->in_write.Register(
      EPOLLOUT, [this, op](std::uint32_t) { OnStdinWritable(op); });
}

void ProcDriver::OnStdinWritable(OpId op) {
  const auto weak = lifetime_.Weak();
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (!child.in_write.Valid()) {
    return;
  }
  child.in_write.Unregister();
  // Move the callback out before invoking it: it may re-enter the driver and
  // finalize this child or destroy ProcDriver (which destroys the member).
  StdinWritableCallback callback = std::move(child.on_stdin_writable);
  if (callback) {
    callback(op);
  }
  if (!weak.Alive()) {
    return;
  }
  // A re-entrant close removes the pipe and its callback together.
  const auto again = children_.find(op);
  if (again != children_.end() && again->second->in_write.Valid() &&
      !again->second->on_stdin_writable && callback) {
    again->second->on_stdin_writable = std::move(callback);
  }
}

void ProcDriver::CloseChildStdin(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  child.in_write.Close();
  child.on_stdin_writable = nullptr;
}

void ProcDriver::Shutdown(std::unique_ptr<ProcDriver> driver,
                          EventLoop::Milliseconds input_grace) noexcept {
  if (!driver) return;
  std::shared_ptr<ProcDriver> owner{std::move(driver)};
  for (const auto& [op, child] : owner->children_) {
    child->closing = true;
    child->on_output = nullptr;
    child->on_exit = nullptr;
    owner->CloseChildStdin(op);
    if (!child->termination_started && !child->spawn_failed) {
      child->deadline_timer.Reset();
      child->exec_confirm_timer.Reset();
      child->orphan_drain_timer.Reset();
      child->grace_timer.ScheduleAfter(
          input_grace, [self = owner.get(), op] { (void)self->Cancel(op); });
    }
    owner->loop_.closing_drivers_.emplace(op, owner);
  }
}

void ProcDriver::CollectCleanupWatches(OpId op, std::unordered_set<int>& fds,
                                       std::unordered_set<OpId>& timers) const {
  const Child& child = *children_.at(op);
  fds.insert({child.exec_read.Get(), child.out_read.Get(), child.err_read.Get(),
              child.reaper->PidFd()});
  timers.insert({child.grace_timer.Id(), child.orphan_drain_timer.Id(),
                 child.deferred_finish_timer.Id()});
}

std::size_t ProcDriver::CancelAll() noexcept {
  std::vector<OpId> ops;
  ops.reserve(children_.size());
  for (const auto& [op, child] : children_) {
    (void)child;
    ops.push_back(op);
  }
  std::size_t cancelled = 0;
  for (const OpId op : ops) {
    if (Cancel(op)) {
      ++cancelled;
    }
  }
  return cancelled;
}

bool ProcDriver::Cancel(OpId op) noexcept {
  const auto it = children_.find(op);
  if (it == children_.end() || it->second->termination_started ||
      it->second->spawn_failed) {
    return false;
  }
  BeginTermination(op, ExitReason::kCancelled);
  return true;
}

namespace {

std::string ReadSmallProcFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return {};
  UniqueFd guard{fd};
  std::array<char, 256> buf{};
  const ssize_t n = ::read(fd, buf.data(), buf.size());
  if (n <= 0) return {};
  std::string out(buf.data(), static_cast<std::size_t>(n));
  while (!out.empty() &&
         (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
    out.pop_back();
  }
  return out;
}

bool IsInteractiveBlockingWchan(std::string_view wchan) noexcept {
  return wchan == "n_tty_read" || wchan == "tty_read" || wchan == "pipe_read" ||
         wchan == "pipe_wait" || wchan == "pipe_wait_readable" ||
         wchan == "fifo_open" || wchan == "wait_for_partner" ||
         wchan == "wait_woken";
}

void EnqueueChildPids(pid_t pid, std::deque<pid_t>& queue,
                      std::unordered_set<pid_t>& seen, std::size_t max_pids) {
  const std::string task_dir = "/proc/" + std::to_string(pid) + "/task";
  DIR* dir = ::opendir(task_dir.c_str());
  if (dir == nullptr) return;
  while (struct dirent* ent = ::readdir(dir)) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    const std::string kids_path = task_dir + "/" + ent->d_name + "/children";
    const std::string content = ReadSmallProcFile(kids_path);
    const char* p = content.c_str();
    while (*p != '\0' && seen.size() < max_pids) {
      while (*p == ' ' || *p == '\t') ++p;
      if (*p == '\0') break;
      char* end = nullptr;
      const long val = std::strtol(p, &end, 10);
      if (end == p) break;
      p = end;
      if (val > 0 && seen.insert(static_cast<pid_t>(val)).second) {
        queue.push_back(static_cast<pid_t>(val));
      }
    }
  }
  ::closedir(dir);
}

}  // namespace

std::optional<std::string> ProcDriver::InspectBlockingWaitChannel(
    OpId op) const {
  const auto it = children_.find(op);
  if (it == children_.end() || it->second->pid <= 0) {
    return std::nullopt;
  }
  constexpr std::size_t kMaxInspectPids = 32U;
  std::deque<pid_t> queue;
  std::unordered_set<pid_t> seen;
  queue.push_back(it->second->pid);
  seen.insert(it->second->pid);
  while (!queue.empty()) {
    const pid_t cur = queue.front();
    queue.pop_front();
    const std::string wchan =
        ReadSmallProcFile("/proc/" + std::to_string(cur) + "/wchan");
    if (IsInteractiveBlockingWchan(wchan)) {
      return wchan;
    }
    if (seen.size() < kMaxInspectPids) {
      EnqueueChildPids(cur, queue, seen, kMaxInspectPids);
    }
  }
  return std::nullopt;
}

void ProcDriver::BeginTermination(OpId op, ExitReason reason) noexcept {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (child.termination_started || child.spawn_failed) {
    return;
  }
  child.termination_started = true;
  child.pending_reason = reason;
  child.deadline_timer.Reset();
  child.orphan_drain_timer.Reset();
  CloseChildStdin(op);
  child.exec_confirm_timer.Reset();
  if (child.config.termination_grace > EventLoop::Milliseconds{0}) {
    child.reaper->SignalGroup(SIGTERM);
    child.grace_timer.ScheduleAfter(child.config.termination_grace,
                                    [this, op] { OnGraceExpired(op); });
  } else {
    child.sigkill_sent = true;
    child.reaper->SignalGroup(SIGKILL);
  }
  if (child.reaper->Observed()) ScheduleDeferredFinish(op, child);
}

void ProcDriver::OnGraceExpired(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (!child.sigkill_sent) {
    child.sigkill_sent = true;
    child.reaper->SignalGroup(SIGKILL);
  }
  TryFinish(op);
}

void ProcDriver::OnOrphanPipeDrainExpired(OpId op) {
  auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  if (it->second->out_eof && it->second->err_eof) {
    TryFinish(op);
    return;
  }

  const auto weak = lifetime_.Weak();

  // Perform one final non-blocking drain pass before closing the pipe(s) so
  // any bytes buffered by the exiting shell or descendant before expiry are
  // captured. Re-validate through `children_` after each drain because output
  // callbacks may cancel or finalize the operation.
  if (!it->second->out_eof && it->second->out_read.Valid()) {
    DrainStream(op, Stream::kStdout);
    if (!weak.Alive()) return;
    it = children_.find(op);
    if (it == children_.end()) {
      return;
    }
  }
  if (!it->second->err_eof && it->second->err_read.Valid()) {
    DrainStream(op, Stream::kStderr);
    if (!weak.Alive()) return;
    it = children_.find(op);
    if (it == children_.end()) {
      return;
    }
  }

  Child& child = *it->second;
  // A callback may have started a new grace period during this drain.
  if (((child.closing || child.termination_started) && !child.sigkill_sent) ||
      (child.out_eof && child.err_eof)) {
    return;
  }

  if (!child.sigkill_sent) {
    child.sigkill_sent = true;
    child.orphaned_group_signaled = child.reaper->SignalGroup(SIGKILL);
  }
  child.orphaned_pipe = true;
  child.out_read.Close();
  child.err_read.Close();
  child.out_eof = true;
  child.err_eof = true;
  TryFinish(op);
}

void ProcDriver::OnExecReadable(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (child.state != ChildState::kConfirmingExec || !child.exec_read.Valid()) {
    return;
  }
  const int exec_status = DecodeExecStatus(child.exec_read.Get());
  if (exec_status < 0) {
    return;  // Spurious readiness; level-triggered epoll refires.
  }
  child.exec_read.Close();
  child.exec_confirm_timer.Reset();
  if (exec_status != 0) {
    FailExecConfirmation(op, exec_status,
                         MakeExecFailedError(child.executable, exec_status));
    return;
  }

  child.state = ChildState::kRunning;
  if (const Status reg = child.out_read.Register(
          EPOLLIN,
          [this, op](std::uint32_t) { DrainStream(op, Stream::kStdout); });
      !reg.has_value()) {
    FailExecConfirmation(op, 0, reg.error());
    return;
  }
  if (child.err_read.Valid()) {
    if (const Status reg = child.err_read.Register(
            EPOLLIN,
            [this, op](std::uint32_t) { DrainStream(op, Stream::kStderr); });
        !reg.has_value()) {
      FailExecConfirmation(op, 0, reg.error());
      return;
    }
  }
  TryFinish(op);
}

void ProcDriver::OnExecConfirmTimeout(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (child.state != ChildState::kConfirmingExec) {
    return;
  }
  Error err =
      MakeError(ErrorCode::kTimeout,
                std::string("ProcDriver::Spawn timed out confirming exec of ")
                    .append(child.executable));
  err.WithSysOrHttpCode(ETIMEDOUT);
  FailExecConfirmation(op, ETIMEDOUT, std::move(err));
}

void ProcDriver::AbortConfirmingPipesAndTimers(OpId op, Child& child) noexcept {
  child.exec_confirm_timer.Reset();
  child.deadline_timer.Reset();
  if (!child.termination_started) child.grace_timer.Reset();
  child.orphan_drain_timer.Reset();
  child.exec_read.Close();
  child.out_read.Close();
  child.err_read.Close();
  CloseChildStdin(op);
  child.out_eof = true;
  child.err_eof = true;
  child.state = ChildState::kRunning;
  if (!child.termination_started && !child.sigkill_sent) {
    child.sigkill_sent = true;
    child.reaper->SignalGroup(SIGKILL);
  }
}

void ProcDriver::ScheduleDeferredFinish(OpId op, Child& child) noexcept {
  if (child.deferred_finish_timer.Active()) {
    return;
  }
  child.deferred_finish_timer.ScheduleAfter(EventLoop::Milliseconds{0},
                                            [this, op] { TryFinish(op); });
}

void ProcDriver::FailExecConfirmation(OpId op, int err_no, Error error) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  AbortConfirmingPipesAndTimers(op, child);
  if (!child.termination_started) {
    child.spawn_failed = true;
    child.exec_errno = err_no;
    child.spawn_error = std::move(error);
  }
  TryFinish(op);
}

void ProcDriver::DrainStream(OpId op, Stream stream) {
  const auto weak = lifetime_.Weak();
  std::size_t budget = kMaxDrainPerDispatchBytes;
  while (budget != 0) {
    if (!weak.Alive()) {
      return;
    }
    // Re-validate through the map on every iteration: an output callback
    // may re-enter the driver (e.g. Cancel) and finalize this child, after
    // which `child` would dangle.
    const auto it = children_.find(op);
    if (it == children_.end()) {
      return;
    }
    Child& child = *it->second;
    const int fd =
        (stream == Stream::kStdout ? child.out_read : child.err_read).Get();
    if (fd < 0) {
      return;
    }
    std::string& buffer =
        stream == Stream::kStdout ? child.out_data : child.err_data;
    bool& truncated =
        stream == Stream::kStdout ? child.out_truncated : child.err_truncated;
    const std::size_t cap = child.config.max_output_bytes;

    auto invoke_output = [&](std::string_view data) -> bool {
      if (!child.on_output) {
        return true;
      }
      // Move the callback out before invoking it so re-entrant Cancel() or
      // ProcDriver destruction cannot destroy the active callback storage.
      OutputCallback cb = std::move(child.on_output);
      cb(stream, data);
      if (!weak.Alive()) {
        return false;
      }
      const auto again = children_.find(op);
      if (again != children_.end() && !again->second->on_output &&
          !again->second->closing) {
        again->second->on_output = std::move(cb);
      }
      return true;
    };

    std::array<char, kReadChunkBytes> chunk{};
    const std::size_t want = budget < chunk.size() ? budget : chunk.size();
    const ssize_t n = read(fd, chunk.data(), want);
    if (n > 0) {
      budget -= static_cast<std::size_t>(n);
      const std::size_t avail = static_cast<std::size_t>(n);
      if (!child.config.retain_output) {
        // Streaming-only mode: no cap and no retention, so a long-lived
        // coprocess can never exhaust memory or lose frames.
        if (!invoke_output(std::string_view(chunk.data(), avail))) {
          return;
        }
        continue;
      }
      std::size_t keep = avail;
      if (buffer.size() >= cap) {
        keep = 0;
        truncated = true;
      } else if (buffer.size() + keep > cap) {
        keep = cap - buffer.size();
        truncated = true;
      }
      buffer.append(chunk.data(), keep);
      if (keep > 0 && !invoke_output(std::string_view(chunk.data(), keep))) {
        return;
      }
      continue;
    }
    if (n == 0) {
      OnStreamEof(op, stream);
      return;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return;
    }
    OnStreamEof(op, stream);
    return;
  }
}

void ProcDriver::OnStreamEof(OpId op, Stream stream) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  WatchedFd& pipe = stream == Stream::kStdout ? child.out_read : child.err_read;
  bool& eof = stream == Stream::kStdout ? child.out_eof : child.err_eof;
  if (eof) {
    return;
  }
  eof = true;
  pipe.Close();
  TryFinish(op);
}

void ProcDriver::OnDeadline(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (child.termination_started || child.spawn_failed) {
    TryFinish(op);
    return;
  }
  BeginTermination(op, ExitReason::kTimeout);
}

void ProcDriver::TryFinish(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (child.state != ChildState::kRunning || !child.reaper ||
      !child.reaper->Observed() ||
      (child.termination_started && !child.sigkill_sent)) {
    return;
  }
  if (child.out_eof && child.err_eof) {
    if (child.closing && !child.sigkill_sent && !child.reaper->GroupGone())
      return;
    Finalize(op);
    return;
  }
  // A descendant holding a pipe open must get the same grace periods as
  // the leader. Defer the normal orphan drain until the last group signal.
  if (child.closing && !child.sigkill_sent) return;
  if (!child.orphan_drain_timer.Active()) {
    const auto delay = std::clamp(
        child.config.orphan_pipe_drain_window.value_or(kMaxPipeDrain),
        EventLoop::Milliseconds{0}, kMaxPipeDrain);
    child.orphan_drain_timer.ScheduleAfter(
        delay, [this, op] { OnOrphanPipeDrainExpired(op); });
  }
}

void ProcDriver::Finalize(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  std::unique_ptr<Child> child = std::move(it->second);
  children_.erase(it);

  // Bind the loop before running user callbacks: the exit callback may
  // release the last owner of this driver, after which member access would
  // dangle.
  EventLoop& loop = loop_;

  Outcome outcome;
  outcome.stdout_data = std::move(child->out_data);
  outcome.stderr_data = std::move(child->err_data);
  outcome.stdout_truncated = child->out_truncated;
  outcome.stderr_truncated = child->err_truncated;
  outcome.orphaned_pipe = child->orphaned_pipe;
  outcome.orphaned_group_signaled = child->orphaned_group_signaled;
  const siginfo_t status = child->reaper->Reap();
  if (child->spawn_failed) {
    outcome.reason = ExitReason::kSpawnFailed;
    outcome.exec_errno = child->exec_errno;
    outcome.spawn_error = std::move(child->spawn_error);
  } else if (child->termination_started) {
    outcome.reason = child->pending_reason;
  } else if (status.si_code == CLD_EXITED) {
    outcome.reason = ExitReason::kExited;
    outcome.exit_code = status.si_status;
  } else if (status.si_code == CLD_KILLED || status.si_code == CLD_DUMPED) {
    outcome.reason = ExitReason::kSignaled;
    outcome.term_signal = status.si_status;
  } else {
    outcome.reason = ExitReason::kUnknown;
  }

  ExitCallback on_exit = std::move(child->on_exit);
  // Release all remaining WatchedFds and ScopedLoopTimers before user exit
  // callbacks run.
  child.reset();
  if (on_exit) {
    on_exit(op, outcome);
  }
  loop.Complete(op);
}

}  // namespace pike
