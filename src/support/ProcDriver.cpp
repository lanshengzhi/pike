#include "pike/support/ProcDriver.hpp"

#include <sys/epoll.h>
#include <sys/ioctl.h>
#ifdef __linux__
#include <pty.h>
#include <sys/prctl.h>
#endif
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>

#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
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

struct PipePair {
  int read_fd{-1};
  int write_fd{-1};
};

void CloseFd(int& fd) noexcept {
  if (fd >= 0) {
    close(fd);
    fd = -1;
  }
}

// RAII owner for a freshly created pipe. Every Spawn setup exit (success,
// exec failure, registration failure) is a normal scope exit, so the
// destructor reliably reclaims whatever has not been handed over through
// Release() to the child or the reactor registry.
struct OwnedPipe {
  int read_fd{-1};
  int write_fd{-1};

  ~OwnedPipe() {
    CloseFd(read_fd);
    CloseFd(write_fd);
  }
  OwnedPipe() = default;
  OwnedPipe(const OwnedPipe&) = delete;
  OwnedPipe& operator=(const OwnedPipe&) = delete;
  OwnedPipe(OwnedPipe&& other) noexcept
      : read_fd(std::exchange(other.read_fd, -1)),
        write_fd(std::exchange(other.write_fd, -1)) {}
  OwnedPipe& operator=(OwnedPipe&& other) noexcept {
    if (this != &other) {
      CloseFd(read_fd);
      CloseFd(write_fd);
      read_fd = std::exchange(other.read_fd, -1);
      write_fd = std::exchange(other.write_fd, -1);
    }
    return *this;
  }

  [[nodiscard]] PipePair Release() noexcept {
    PipePair pair{.read_fd = read_fd, .write_fd = write_fd};
    read_fd = -1;
    write_fd = -1;
    return pair;
  }
};

Result<OwnedPipe> MakePipe(int flags) {
  std::array<int, 2> fds{-1, -1};
  if (pipe2(fds.data(), flags) != 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }
  OwnedPipe pipe;
  pipe.read_fd = fds[0];
  pipe.write_fd = fds[1];
  return pipe;
}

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

// The spawned child is a session and process-group leader (setsid), so a
// negative pid signals the whole group: forked grandchildren die with it.
// A child signalled in its pre-setsid window has no group of its own yet,
// so the group signal misses with ESRCH and the direct signal to the
// leader must finish the job; it is a harmless no-op once the child is
// already gone.
void SignalProcessGroup(pid_t pid, int sig) noexcept {
  if (::kill(-pid, sig) != 0 && errno == ESRCH) {
    (void)::kill(pid, sig);
  }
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

// Reactor-owned reaper for one child process. The reaper registers its
// pidfd with the loop and reaps the child with WNOHANG when the pidfd
// becomes readable, so the reactor thread never blocks in waitpid. The
// child record and the fd registration each hold a shared_ptr: when the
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
      CloseFd(entry->pidfd_);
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
    // Runs either after self-deregistration (nothing left) or while the
    // loop registry is tearing down (~EventLoop destroys the captured
    // callback); touching the registry here would be a use-after-free, so
    // only the descriptor is closed and an already-exited child is reaped.
    // Every handoff SIGKILLs the child, so one missed here still dies
    // promptly and is reaped by init once this process exits.
    CloseFd(pidfd_);
    ReapBestEffort();
  }

  ReapEntry(const ReapEntry&) = delete;
  ReapEntry& operator=(const ReapEntry&) = delete;
  ReapEntry(ReapEntry&&) = delete;
  ReapEntry& operator=(ReapEntry&&) = delete;

  [[nodiscard]] bool Reaped() const noexcept { return reaped_; }
  [[nodiscard]] int WaitStatus() const noexcept { return wait_status_; }

  // ProcDriver's destructor clears the hook so a reap that completes after
  // the driver's death can never call back into it.
  void ClearHook() noexcept { hook_ = nullptr; }

 private:
  void OnReady() {
    int status = 0;
    const pid_t reaped = waitpid(pid_, &status, WNOHANG);
    if (reaped == pid_) {
      ReapedCleanup(status);
      return;
    }
    if (reaped < 0 && errno == ECHILD) {
      // Someone else reaped the child (e.g. a harness waitpid): the exit
      // status is lost, but the registration must still be released.
      ReapedCleanup(-1);
      return;
    }
    // The exit is not complete yet (a SIGKILLed child can take its time);
    // the level-triggered pidfd redelivers readiness.
  }

  void ReapedCleanup(int status) {
    reaped_ = true;
    wait_status_ = status;
    if (pidfd_ >= 0) {
      // Deregister before the hook: the hook may finalize the operation
      // and release the last owner of this entry.
      (void)loop_.RemoveFd(pidfd_);
      CloseFd(pidfd_);
    }
    // Run the hook last, moved to a local so it outlives a `this` released
    // by the callback.
    Hook hook = std::move(hook_);
    if (hook) {
      hook();
    }
  }

  void ReapBestEffort() noexcept {
    if (reaped_) {
      return;
    }
    int status = 0;
    pid_t reaped = 0;
    do {
      reaped = waitpid(pid_, &status, WNOHANG);
    } while (reaped < 0 && errno == EINTR);
    if (reaped == pid_) {
      reaped_ = true;
      wait_status_ = status;
    } else if (reaped < 0 && errno == ECHILD) {
      reaped_ = true;
      wait_status_ = -1;
    }
    // Still exiting: left for init to reap after this process exits.
  }

  EventLoop& loop_;
  pid_t pid_;
  int pidfd_;
  bool reaped_{false};
  int wait_status_{-1};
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
  pid_t pid{-1};
  std::string executable{};
  ChildState state{ChildState::kConfirmingExec};
  int exec_read{-1};
  int out_read{-1};
  int err_read{-1};
  int in_write{-1};
  OpId op{0};
  OpId exec_confirm_timer_op{0};
  OpId timer_op{0};
  OpId grace_timer_op{0};
  OpId deferred_finish_timer_op{0};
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
  bool out_registered{false};
  bool err_registered{false};
  bool termination_started{false};
  bool sigkill_sent{false};
  bool stdin_write_registered{false};
  bool spawn_failed{false};
  int exec_errno{0};
  std::optional<Error> spawn_error{};
  ExitReason pending_reason{ExitReason::kExited};
};

ProcDriver::ProcDriver(EventLoop& loop) : loop_(loop) {}

ProcDriver::~ProcDriver() {
  for (auto& [op, child] : children_) {
    (void)op;
    // Hand the pipe registrations and timers back to the loop before
    // closing descriptors: a stale entry would shadow its reused fd number
    // for a later driver on this loop, and a live deadline or grace timer
    // would fire into a dead one.
    if (child->exec_confirm_timer_op != 0) {
      (void)loop_.CancelTimer(child->exec_confirm_timer_op);
      child->exec_confirm_timer_op = 0;
    }
    if (child->timer_op != 0) {
      (void)loop_.CancelTimer(child->timer_op);
      child->timer_op = 0;
    }
    if (child->grace_timer_op != 0) {
      (void)loop_.CancelTimer(child->grace_timer_op);
      child->grace_timer_op = 0;
    }
    if (child->deferred_finish_timer_op != 0) {
      (void)loop_.CancelTimer(child->deferred_finish_timer_op);
      child->deferred_finish_timer_op = 0;
    }
    if (child->exec_read >= 0) {
      (void)loop_.RemoveFd(child->exec_read);
      CloseFd(child->exec_read);
    }
    if (child->out_read >= 0) {
      if (child->out_registered) {
        (void)loop_.RemoveFd(child->out_read);
        child->out_registered = false;
      }
      CloseFd(child->out_read);
    }
    if (child->err_read >= 0) {
      if (child->err_registered) {
        (void)loop_.RemoveFd(child->err_read);
        child->err_registered = false;
      }
      CloseFd(child->err_read);
    }
    if (child->in_write >= 0) {
      if (child->stdin_write_registered) {
        (void)loop_.RemoveFd(child->in_write);
        child->stdin_write_registered = false;
      }
      CloseFd(child->in_write);
    }
    if (child->reaper) {
      // The pidfd registration stays with the loop: the reaper reaps the
      // child on a later dispatch even though this driver is gone. Clear
      // the hook so the reap can never call back into the dead driver.
      child->reaper->ClearHook();
    }
    if (!child->sigkill_sent) {
      child->sigkill_sent = true;
      KillProcessGroup(child->pid);
    }
  }
  // Destruction never waits for a child to exit: SIGKILL does not
  // guarantee a prompt exit (e.g. a child in uninterruptible sleep), and
  // blocking on it here would stall the reactor thread. The loop-held
  // registrations keep the reapers alive until they reap on later
  // dispatches; reapers still pending when the loop tears down close their
  // pidfd and best-effort reap an already-exited child.
  children_.clear();
}

namespace {

[[noreturn]] void ExecInChild(
    int pty_slave_fd, int pty_master_close_a, int pty_master_close_b,
    int in_read_fd, int out_write_fd, int err_write_fd, int exec_write_fd,
    pid_t parent_pid, const CaughtSignals& caught_signals,
    const sigset_t* saved_sigmask,
    const std::optional<std::string>& working_directory,
    const LinuxSandboxSpec* sandbox_spec, char* const* argv_ptrs,
    char** envp_ptrs) {
  // Child: only async-signal-safe setup, no allocation, then exec.
  if (pty_master_close_a >= 0) {
    close(pty_master_close_a);
  }
  if (pty_master_close_b >= 0) {
    close(pty_master_close_b);
  }
  setsid();
  if (pty_slave_fd >= 0) {
    (void)::ioctl(pty_slave_fd, TIOCSCTTY, 0);
    dup2(pty_slave_fd, STDIN_FILENO);
    dup2(pty_slave_fd, STDOUT_FILENO);
    dup2(pty_slave_fd, STDERR_FILENO);
    if (pty_slave_fd > STDERR_FILENO) {
      close(pty_slave_fd);
    }
    const int tty_flags = fcntl(STDIN_FILENO, F_GETFL);
    if (tty_flags >= 0) {
      fcntl(STDIN_FILENO, F_SETFL, tty_flags & ~O_NONBLOCK);
    }
  } else {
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
  if (sandbox_spec != nullptr && sandbox_spec->enabled) {
    const int sb_errno = ApplyLinuxSandboxPreExec(*sandbox_spec);
    if (sb_errno != 0) {
      const ssize_t ignored = write(exec_write_fd, &sb_errno, sizeof(sb_errno));
      (void)ignored;
      _exit(126);
    }
  }
  if (envp_ptrs != nullptr) {
    ::environ = envp_ptrs;
  }
  ResetCaughtSignalsToDefault(caught_signals);
  if (saved_sigmask != nullptr) {
    (void)::sigprocmask(SIG_SETMASK, saved_sigmask, nullptr);
  }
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
  OwnedPipe pty_pair;   // read_fd = master_read, write_fd = slave
  OwnedPipe pty_write;  // read_fd unused, write_fd = dup'd master_write
  if (config.allocate_pty) {
    struct winsize ws{};
    ws.ws_col = config.pty_cols > 0 ? config.pty_cols : std::uint16_t{120};
    ws.ws_row = config.pty_rows > 0 ? config.pty_rows : std::uint16_t{40};
    int master_fd = -1;
    int slave_fd = -1;
    if (::openpty(&master_fd, &slave_fd, nullptr, nullptr, &ws) != 0) {
      const int err = errno;
      return Fail(ErrorCode::kIoError,
                  std::string{"ProcDriver::Spawn openpty failed: "} +
                      std::strerror(err))
          .WithSysOrHttpCode(err);
    }
    pty_pair.read_fd = master_fd;
    pty_pair.write_fd = slave_fd;
    (void)::fcntl(pty_pair.read_fd, F_SETFD, FD_CLOEXEC);
    (void)::fcntl(pty_pair.write_fd, F_SETFD, FD_CLOEXEC);
    const int mflags = ::fcntl(pty_pair.read_fd, F_GETFL);
    if (mflags >= 0) {
      (void)::fcntl(pty_pair.read_fd, F_SETFL, mflags | O_NONBLOCK);
    }
    const int dup_master = ::fcntl(pty_pair.read_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_master < 0) {
      const int err = errno;
      return Fail(ErrorCode::kIoError,
                  std::string{"ProcDriver::Spawn dup pty master failed: "} +
                      std::strerror(err))
          .WithSysOrHttpCode(err);
    }
    pty_write.write_fd = dup_master;
  } else {
    PIKE_ASSIGN_OR_RETURN(out_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
    PIKE_ASSIGN_OR_RETURN(err_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
    if (config.stdin_pipe) {
      PIKE_ASSIGN_OR_RETURN(in_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
    }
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
  const LinuxSandboxSpec* sandbox_ptr =
      config.sandbox.has_value() ? &(*config.sandbox) : nullptr;

  // Block all signals across fork() so no parent signal handler can execute
  // in the child before ExecInChild resets caught handlers to SIG_DFL.
  sigset_t all_signals{};
  sigset_t saved_signals{};
  sigfillset(&all_signals);
  const bool sigmask_saved =
      ::pthread_sigmask(SIG_BLOCK, &all_signals, &saved_signals) == 0;
  const CaughtSignals caught_signals = CollectCaughtSignals();

  const pid_t pid = fork();
  if (pid == 0) {
    ExecInChild(pty_pair.write_fd, pty_pair.read_fd, pty_write.write_fd,
                in_pipe.read_fd, out_pipe.write_fd, err_pipe.write_fd,
                exec_pipe.write_fd, parent_pid, caught_signals,
                sigmask_saved ? &saved_signals : nullptr,
                config.working_directory, sandbox_ptr, argv_ptrs.data(),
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

  // The child holds its own copies; the parent only reads/writes master or pipe
  // ends.
  CloseFd(pty_pair.write_fd);
  CloseFd(out_pipe.write_fd);
  CloseFd(err_pipe.write_fd);
  CloseFd(exec_pipe.write_fd);
  CloseFd(in_pipe.read_fd);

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

  // Confirm exec asynchronously on the reactor without pumping RunUntil
  // (ADR-0001): watch exec_pipe.read_fd alongside the child's pidfd, arm a
  // confirmation deadline timer, and register stdout/stderr once exec succeeds.
  const OpId op = loop_.CreateOp();
  auto child = std::make_unique<Child>();
  child->pid = pid;
  child->executable = argv[0];
  child->state = ChildState::kConfirmingExec;
  child->exec_read = exec_pipe.Release().read_fd;
  if (config.allocate_pty) {
    child->out_read = pty_pair.Release().read_fd;
    child->err_read = -1;
    child->err_eof = true;
    child->in_write = pty_write.Release().write_fd;
  } else {
    child->out_read = out_pipe.Release().read_fd;
    child->err_read = err_pipe.Release().read_fd;
    if (config.stdin_pipe) {
      child->in_write = in_pipe.Release().write_fd;
    }
  }
  child->op = op;
  child->config = std::move(config);
  child->on_output = std::move(on_output);
  child->on_exit = std::move(on_exit);

  bool exec_registered = false;
  auto fail_spawn = [&](Error error) -> Result<OpId> {
    KillProcessGroup(pid);
    if (child->exec_read >= 0) {
      if (exec_registered) {
        (void)loop_.RemoveFd(child->exec_read);
      }
      CloseFd(child->exec_read);
    }
    CloseFd(child->out_read);
    CloseFd(child->err_read);
    CloseFd(child->in_write);
    if (child->reaper) {
      // The pidfd registration stays live in the loop but detached from
      // this op: the reactor reaps the killed child on a later dispatch
      // without ever calling back into a driver that rejected the spawn.
      child->reaper->ClearHook();
    }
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

  if (const Status reg =
          loop_.RegisterFd(child->exec_read, EPOLLIN,
                           [this, op](std::uint32_t) { OnExecReadable(op); });
      !reg.has_value()) {
    return fail_spawn(reg.error());
  }
  exec_registered = true;

  child->exec_confirm_timer_op = loop_.ScheduleTimerAfter(
      kExecConfirmTimeout, [this, op] { OnExecConfirmTimeout(op); });
  if (child->config.deadline.has_value()) {
    child->timer_op = loop_.ScheduleTimer(*child->config.deadline,
                                          [this, op] { OnDeadline(op); });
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
  if (child.in_write < 0) {
    if (child.config.stdin_pipe || child.config.allocate_pty) {
      return Fail(ErrorCode::kCancelled,
                  "ProcDriver::WriteStdin: child stdin is closed");
    }
    return Fail(ErrorCode::kInvalidArgument,
                "ProcDriver::WriteStdin: operation was not spawned with "
                "stdin_pipe or allocate_pty");
  }

  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = WriteNoSigpipe(child.in_write, data.data() + written,
                                     data.size() - written);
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
    if (n < 0 && (errno == EPIPE || errno == EIO)) {
      // The child closed its stdin (or exited): EOF-equivalent, and the
      // remaining bytes are undeliverable. If exec confirmation is still
      // pending and already carries an exec/chdir errno, surface that
      // structured spawn failure instead of a generic EPIPE.
      CloseChildStdin(op);
      if (child.state == ChildState::kConfirmingExec && child.exec_read >= 0) {
        const int exec_status = DecodeExecStatus(child.exec_read);
        if (exec_status > 0) {
          Error err = MakeExecFailedError(child.executable, exec_status);
          AbortConfirmingPipesAndTimers(op, child);
          child.spawn_failed = true;
          child.exec_errno = exec_status;
          child.spawn_error = err;
          if (child.reaper && child.reaper->Reaped()) {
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
  if (!it->second->config.stdin_pipe && !it->second->config.allocate_pty) {
    return Fail(ErrorCode::kInvalidArgument,
                "ProcDriver::SetStdinWritableCallback: operation was not "
                "spawned with stdin_pipe or allocate_pty");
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

Status ProcDriver::ResizePty(OpId op, std::uint16_t cols, std::uint16_t rows) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return Fail(ErrorCode::kNotFound,
                "ProcDriver::ResizePty: unknown operation");
  }
  Child& child = *it->second;
  if (!child.config.allocate_pty) {
    return Fail(ErrorCode::kInvalidArgument,
                "ProcDriver::ResizePty: operation was not spawned with "
                "allocate_pty");
  }
  if (cols == 0 || rows == 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "ProcDriver::ResizePty: cols and rows must be > 0");
  }
  const int pty_fd = child.out_read >= 0 ? child.out_read : child.in_write;
  if (pty_fd < 0) {
    return Fail(ErrorCode::kCancelled,
                "ProcDriver::ResizePty: PTY master is closed");
  }
  struct winsize ws{};
  ws.ws_col = cols;
  ws.ws_row = rows;
  if (::ioctl(pty_fd, TIOCSWINSZ, &ws) != 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError,
                std::string{"ProcDriver::ResizePty: "} + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  child.config.pty_cols = cols;
  child.config.pty_rows = rows;
  return Ok();
}

Status ProcDriver::SendSignal(OpId op, int sig) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return Fail(ErrorCode::kNotFound,
                "ProcDriver::SendSignal: unknown operation");
  }
  if (sig <= 0) {
    return Fail(ErrorCode::kInvalidArgument,
                "ProcDriver::SendSignal: invalid signal number");
  }
  Child& child = *it->second;
  if (::kill(-child.pid, sig) != 0) {
    if (errno == ESRCH && ::kill(child.pid, sig) == 0) {
      return Ok();
    }
    if (errno == ESRCH) {
      return Ok();
    }
    const int err = errno;
    return Fail(ErrorCode::kIoError,
                std::string{"ProcDriver::SendSignal: "} + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  return Ok();
}

Status ProcDriver::ArmStdinWritable(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return Fail(ErrorCode::kNotFound,
                "ProcDriver::ArmStdinWritable: unknown operation");
  }
  Child& child = *it->second;
  if (child.in_write < 0 || child.stdin_write_registered) {
    return Ok();
  }
  Status registered =
      loop_.RegisterFd(child.in_write, EPOLLOUT,
                       [this, op](std::uint32_t) { OnStdinWritable(op); });
  if (registered.has_value()) {
    child.stdin_write_registered = true;
  }
  return registered;
}

void ProcDriver::OnStdinWritable(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (child.in_write < 0) {
    return;
  }
  if (child.stdin_write_registered) {
    (void)loop_.RemoveFd(child.in_write);
    child.stdin_write_registered = false;
  }
  // Move the callback out before invoking it: it may re-enter the driver and
  // finalize this child (which destroys the member).
  StdinWritableCallback callback = std::move(child.on_stdin_writable);
  if (callback) {
    callback(op);
  }
  // Restore it unless the callback replaced or cleared it (or finalized the
  // child, in which case there is nothing left to restore).
  const auto again = children_.find(op);
  if (again != children_.end() && !again->second->on_stdin_writable &&
      callback) {
    again->second->on_stdin_writable = std::move(callback);
  }
}

void ProcDriver::CloseChildStdin(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (child.in_write >= 0 && child.stdin_write_registered) {
    (void)loop_.RemoveFd(child.in_write);
    child.stdin_write_registered = false;
  }
  CloseFd(child.in_write);
  child.on_stdin_writable = nullptr;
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
  if (child.timer_op != 0) {
    (void)loop_.CancelTimer(child.timer_op);
    child.timer_op = 0;
  }
  if (child.state == ChildState::kConfirmingExec) {
    AbortConfirmingPipesAndTimers(op, child);
    if (child.reaper && child.reaper->Reaped()) {
      // Defer completion onto the next reactor tick so Cancel() never
      // synchronously re-enters ExitCallback on the caller's stack.
      ScheduleDeferredFinish(op, child);
    }
    return;
  }
  // Signal even when the leader was already reaped: orphaned group members
  // (which inherited the pipes) stay alive and must not outlive the op.
  if (child.config.termination_grace > EventLoop::Milliseconds{0}) {
    SignalProcessGroup(child.pid, SIGTERM);
    child.grace_timer_op = loop_.ScheduleTimerAfter(
        child.config.termination_grace, [this, op] { OnGraceExpired(op); });
  } else {
    child.sigkill_sent = true;
    KillProcessGroup(child.pid);
  }
  TryFinish(op);
}

void ProcDriver::OnGraceExpired(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  child.grace_timer_op = 0;
  if (!child.sigkill_sent) {
    child.sigkill_sent = true;
    KillProcessGroup(child.pid);
  }
  TryFinish(op);
}

void ProcDriver::OnExecReadable(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (child.state != ChildState::kConfirmingExec || child.exec_read < 0) {
    return;
  }
  const int exec_status = DecodeExecStatus(child.exec_read);
  if (exec_status < 0) {
    return;  // Spurious readiness; level-triggered epoll refires.
  }
  (void)loop_.RemoveFd(child.exec_read);
  CloseFd(child.exec_read);
  if (child.exec_confirm_timer_op != 0) {
    (void)loop_.CancelTimer(child.exec_confirm_timer_op);
    child.exec_confirm_timer_op = 0;
  }
  if (exec_status != 0) {
    FailExecConfirmation(op, exec_status,
                         MakeExecFailedError(child.executable, exec_status));
    return;
  }

  child.state = ChildState::kRunning;
  if (const Status reg = loop_.RegisterFd(
          child.out_read, EPOLLIN,
          [this, op](std::uint32_t) { DrainStream(op, Stream::kStdout); });
      !reg.has_value()) {
    FailExecConfirmation(op, 0, reg.error());
    return;
  }
  child.out_registered = true;
  if (child.err_read >= 0) {
    if (const Status reg = loop_.RegisterFd(
            child.err_read, EPOLLIN,
            [this, op](std::uint32_t) { DrainStream(op, Stream::kStderr); });
        !reg.has_value()) {
      FailExecConfirmation(op, 0, reg.error());
      return;
    }
    child.err_registered = true;
  }
  TryFinish(op);
}

void ProcDriver::OnExecConfirmTimeout(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  child.exec_confirm_timer_op = 0;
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
  if (child.exec_confirm_timer_op != 0) {
    (void)loop_.CancelTimer(child.exec_confirm_timer_op);
    child.exec_confirm_timer_op = 0;
  }
  if (child.exec_read >= 0) {
    (void)loop_.RemoveFd(child.exec_read);
    CloseFd(child.exec_read);
  }
  if (child.timer_op != 0) {
    (void)loop_.CancelTimer(child.timer_op);
    child.timer_op = 0;
  }
  if (child.grace_timer_op != 0) {
    (void)loop_.CancelTimer(child.grace_timer_op);
    child.grace_timer_op = 0;
  }
  if (child.out_read >= 0) {
    if (child.out_registered) {
      (void)loop_.RemoveFd(child.out_read);
      child.out_registered = false;
    }
    CloseFd(child.out_read);
  }
  if (child.err_read >= 0) {
    if (child.err_registered) {
      (void)loop_.RemoveFd(child.err_read);
      child.err_registered = false;
    }
    CloseFd(child.err_read);
  }
  CloseChildStdin(op);
  child.out_eof = true;
  child.err_eof = true;
  child.state = ChildState::kRunning;
  if (!child.sigkill_sent) {
    child.sigkill_sent = true;
    KillProcessGroup(child.pid);
  }
}

void ProcDriver::ScheduleDeferredFinish(OpId op, Child& child) noexcept {
  if (child.deferred_finish_timer_op != 0) {
    return;
  }
  child.deferred_finish_timer_op =
      loop_.ScheduleTimerAfter(EventLoop::Milliseconds{0}, [this, op] {
        if (const auto found = children_.find(op); found != children_.end()) {
          found->second->deferred_finish_timer_op = 0;
        }
        TryFinish(op);
      });
}

void ProcDriver::FailExecConfirmation(OpId op, int err_no, Error error) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  AbortConfirmingPipesAndTimers(op, child);
  child.spawn_failed = true;
  child.exec_errno = err_no;
  child.spawn_error = std::move(error);
  TryFinish(op);
}

void ProcDriver::DrainStream(OpId op, Stream stream) {
  std::size_t budget = kMaxDrainPerDispatchBytes;
  while (budget != 0) {
    // Re-validate through the map on every iteration: an output callback
    // may re-enter the driver (e.g. Cancel) and finalize this child, after
    // which `child` would dangle.
    const auto it = children_.find(op);
    if (it == children_.end()) {
      return;
    }
    Child& child = *it->second;
    const int fd = stream == Stream::kStdout ? child.out_read : child.err_read;
    if (fd < 0) {
      return;
    }
    std::string& buffer =
        stream == Stream::kStdout ? child.out_data : child.err_data;
    bool& truncated =
        stream == Stream::kStdout ? child.out_truncated : child.err_truncated;
    const std::size_t cap = child.config.max_output_bytes;

    std::array<char, kReadChunkBytes> chunk{};
    const std::size_t want = budget < chunk.size() ? budget : chunk.size();
    const ssize_t n = read(fd, chunk.data(), want);
    if (n > 0) {
      budget -= static_cast<std::size_t>(n);
      const std::size_t avail = static_cast<std::size_t>(n);
      if (!child.config.retain_output) {
        // Streaming-only mode: no cap and no retention, so a long-lived
        // coprocess can never exhaust memory or lose frames.
        if (child.on_output) {
          child.on_output(stream, std::string_view(chunk.data(), avail));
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
      if (keep > 0 && child.on_output) {
        child.on_output(stream, std::string_view(chunk.data(), keep));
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
  int& fd = stream == Stream::kStdout ? child.out_read : child.err_read;
  bool& eof = stream == Stream::kStdout ? child.out_eof : child.err_eof;
  bool& registered =
      stream == Stream::kStdout ? child.out_registered : child.err_registered;
  if (eof) {
    return;
  }
  eof = true;
  if (fd >= 0) {
    if (registered) {
      (void)loop_.RemoveFd(fd);
      registered = false;
    }
    CloseFd(fd);
  }
  TryFinish(op);
}

void ProcDriver::OnDeadline(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  child.timer_op = 0;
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
  if (child.state == ChildState::kRunning && child.reaper &&
      child.reaper->Reaped() && child.out_eof && child.err_eof) {
    Finalize(op);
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
  if (child->exec_confirm_timer_op != 0) {
    (void)loop.CancelTimer(child->exec_confirm_timer_op);
    child->exec_confirm_timer_op = 0;
  }
  if (child->exec_read >= 0) {
    (void)loop.RemoveFd(child->exec_read);
    CloseFd(child->exec_read);
  }
  if (child->timer_op != 0) {
    (void)loop.CancelTimer(child->timer_op);
    child->timer_op = 0;
  }
  if (child->grace_timer_op != 0) {
    (void)loop.CancelTimer(child->grace_timer_op);
    child->grace_timer_op = 0;
  }
  if (child->deferred_finish_timer_op != 0) {
    (void)loop.CancelTimer(child->deferred_finish_timer_op);
    child->deferred_finish_timer_op = 0;
  }
  if (child->in_write >= 0) {
    if (child->stdin_write_registered) {
      (void)loop.RemoveFd(child->in_write);
      child->stdin_write_registered = false;
    }
    CloseFd(child->in_write);
  }

  Outcome outcome;
  outcome.stdout_data = std::move(child->out_data);
  outcome.stderr_data = std::move(child->err_data);
  outcome.stdout_truncated = child->out_truncated;
  outcome.stderr_truncated = child->err_truncated;
  // The reaper already released the pidfd when it stored the status.
  const int wait_status = child->reaper ? child->reaper->WaitStatus() : -1;
  if (child->spawn_failed) {
    outcome.reason = ExitReason::kSpawnFailed;
    outcome.exec_errno = child->exec_errno;
    outcome.spawn_error = std::move(child->spawn_error);
  } else if (child->termination_started) {
    outcome.reason = child->pending_reason;
  } else if (wait_status >= 0 && WIFEXITED(wait_status)) {
    outcome.reason = ExitReason::kExited;
    outcome.exit_code = WEXITSTATUS(wait_status);
  } else if (wait_status >= 0 && WIFSIGNALED(wait_status)) {
    outcome.reason = ExitReason::kSignaled;
    outcome.term_signal = WTERMSIG(wait_status);
  } else {
    outcome.reason = ExitReason::kExited;
    outcome.exit_code = -1;
  }

  ExitCallback on_exit = std::move(child->on_exit);
  if (on_exit) {
    on_exit(op, outcome);
  }
  loop.Complete(op);
}

}  // namespace pike
