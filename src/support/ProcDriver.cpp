#include "pike/support/ProcDriver.hpp"

#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <utility>

namespace pike {
namespace {

constexpr std::size_t kReadChunkBytes = 64 * 1024;
// Maximum bytes drained from one stream per reactor dispatch. Yielding
// between dispatches (level-triggered readiness resumes the drain) keeps a
// continuously-producing child from monopolizing the reactor thread and
// starving timers or sibling operations.
constexpr std::size_t kMaxDrainPerDispatchBytes = 64 * 1024;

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
  int fds[2] = {-1, -1};
  if (pipe2(fds, flags) != 0) {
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
void KillProcessGroup(pid_t pid) noexcept {
  if (::kill(-pid, SIGKILL) != 0 && errno != ESRCH) {
    (void)::kill(pid, SIGKILL);
  }
}

bool ContainsNul(std::string_view value) noexcept {
  return value.find('\0') != std::string_view::npos;
}

}  // namespace

struct ProcDriver::Child {
  pid_t pid{-1};
  int pidfd{-1};
  int out_read{-1};
  int err_read{-1};
  OpId op{0};
  OpId timer_op{0};
  SpawnConfig config{};
  OutputCallback on_output{};
  ExitCallback on_exit{};
  std::string out_data{};
  std::string err_data{};
  bool out_truncated{false};
  bool err_truncated{false};
  bool out_eof{false};
  bool err_eof{false};
  bool reaped{false};
  bool kill_requested{false};
  ExitReason pending_reason{ExitReason::kExited};
  int wait_status{-1};
};

ProcDriver::ProcDriver(EventLoop& loop) : loop_(loop) {}

ProcDriver::~ProcDriver() {
  for (auto& [op, child] : children_) {
    (void)op;
    // Hand every registration back to the loop before closing descriptors:
    // a stale entry would shadow its reused fd number for a later driver
    // on this loop, and a live deadline timer would fire into a dead one.
    if (child->timer_op != 0) {
      (void)loop_.CancelTimer(child->timer_op);
      child->timer_op = 0;
    }
    if (child->pidfd >= 0) {
      (void)loop_.RemoveFd(child->pidfd);
    }
    if (child->out_read >= 0) {
      (void)loop_.RemoveFd(child->out_read);
    }
    if (child->err_read >= 0) {
      (void)loop_.RemoveFd(child->err_read);
    }
  }
  for (auto& [op, child] : children_) {
    (void)op;
    if (!child->kill_requested) {
      KillProcessGroup(child->pid);
    }
  }
  for (auto& [op, child] : children_) {
    (void)op;
    CloseFd(child->out_read);
    CloseFd(child->err_read);
    CloseFd(child->pidfd);
    while (waitpid(child->pid, nullptr, 0) < 0 && errno == EINTR) {
    }
  }
  children_.clear();
}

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

  OwnedPipe out_pipe;
  PIKE_ASSIGN_OR_RETURN(out_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
  OwnedPipe err_pipe;
  PIKE_ASSIGN_OR_RETURN(err_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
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

  const pid_t pid = fork();
  if (pid < 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }
  if (pid == 0) {
    // Child: only async-signal-safe setup, no allocation, then exec.
    const int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null_fd >= 0) {
      dup2(null_fd, STDIN_FILENO);
      if (null_fd != STDIN_FILENO) {
        close(null_fd);
      }
    }
    dup2(out_pipe.write_fd, STDOUT_FILENO);
    dup2(err_pipe.write_fd, STDERR_FILENO);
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
    setsid();
    if (config.working_directory.has_value()) {
      if (chdir(config.working_directory->c_str()) != 0) {
        const int chdir_errno = errno;
        const ssize_t ignored =
            write(exec_pipe.write_fd, &chdir_errno, sizeof(chdir_errno));
        (void)ignored;
        _exit(127);
      }
    }
    execvp(argv_ptrs[0], argv_ptrs.data());
    const int exec_errno = errno;
    const ssize_t ignored =
        write(exec_pipe.write_fd, &exec_errno, sizeof(exec_errno));
    (void)ignored;
    _exit(127);
  }

  // The child holds its own copies; the parent only reads.
  CloseFd(out_pipe.write_fd);
  CloseFd(err_pipe.write_fd);
  CloseFd(exec_pipe.write_fd);

  // Confirm exec through the reactor: timers and in-flight children stay
  // responsive even if the kernel is slow to load the child.
  int exec_status = -1;
  PIKE_ASSIGN_OR_RETURN(exec_status,
                        AwaitExecConfirmation(pid, exec_pipe.read_fd));
  CloseFd(exec_pipe.read_fd);
  if (exec_status != 0) {
    // The child reported its exec errno and already exited; reap it.
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return Fail(ErrorCode::kSubprocessFailed,
                std::string("ProcDriver::Spawn failed to exec ")
                    .append(argv[0])
                    .append(": ")
                    .append(std::strerror(exec_status)))
        .WithSysOrHttpCode(exec_status);
  }

  const int pidfd = OpenPidfd(pid);
  if (pidfd < 0) {
    const int err = errno;
    KillProcessGroup(pid);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return Fail(ErrorCode::kIoError,
                "ProcDriver::Spawn: pidfd_open failed for child")
        .WithSysOrHttpCode(err);
  }

  const OpId op = loop_.CreateOp();
  auto child = std::make_unique<Child>();
  child->pid = pid;
  child->pidfd = pidfd;
  child->out_read = out_pipe.Release().read_fd;
  child->err_read = err_pipe.Release().read_fd;
  child->op = op;
  child->config = config;
  child->on_output = std::move(on_output);
  child->on_exit = std::move(on_exit);

  auto fail_spawn = [&](Error error) -> Result<OpId> {
    KillProcessGroup(pid);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    (void)loop_.RemoveFd(child->pidfd);
    (void)loop_.RemoveFd(child->out_read);
    (void)loop_.RemoveFd(child->err_read);
    CloseFd(child->pidfd);
    CloseFd(child->out_read);
    CloseFd(child->err_read);
    return std::unexpected(std::move(error));
  };

  if (const Status reg =
          loop_.RegisterFd(pidfd, EPOLLIN,
                           [this, op](std::uint32_t) { OnPidfdReady(op); });
      !reg.has_value()) {
    return fail_spawn(reg.error());
  }
  if (const Status reg = loop_.RegisterFd(
          child->out_read, EPOLLIN,
          [this, op](std::uint32_t) { DrainStream(op, Stream::kStdout); });
      !reg.has_value()) {
    return fail_spawn(reg.error());
  }
  if (const Status reg = loop_.RegisterFd(
          child->err_read, EPOLLIN,
          [this, op](std::uint32_t) { DrainStream(op, Stream::kStderr); });
      !reg.has_value()) {
    return fail_spawn(reg.error());
  }

  if (config.deadline.has_value()) {
    child->timer_op = loop_.ScheduleTimer(
        *config.deadline, [this, op] { OnDeadline(op); });
  }

  children_.emplace(op, std::move(child));
  return op;
}

bool ProcDriver::Cancel(OpId op) noexcept {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return false;
  }
  Child& child = *it->second;
  if (child.kill_requested) {
    return false;
  }
  child.kill_requested = true;
  child.pending_reason = ExitReason::kCancelled;
  if (child.timer_op != 0) {
    (void)loop_.CancelTimer(child.timer_op);
    child.timer_op = 0;
  }
  // Kill even when the leader was already reaped: orphaned group members
  // (which inherited the pipes) stay alive and must not outlive the op.
  KillProcessGroup(child.pid);
  TryFinish(op);
  return true;
}

Result<int> ProcDriver::AwaitExecConfirmation(pid_t pid, int exec_read_fd) {
  int exec_status = -1;
  const OpId probe = loop_.CreateOp();
  const Status reg = loop_.RegisterFd(
      exec_read_fd, EPOLLIN,
      [this, probe, exec_read_fd, &exec_status](std::uint32_t) {
        const int status = DecodeExecStatus(exec_read_fd);
        if (status < 0) {
          return;  // Spurious readiness; the level trigger refires.
        }
        exec_status = status;
        loop_.Complete(probe);
      });
  if (reg.has_value()) {
    const Status pump =
        loop_.RunUntil(probe, EventLoop::Now() + kExecConfirmTimeout);
    // Always deregister first: closing the descriptor without removing the
    // registration would leave a stale entry shadowing a future reuse of
    // this fd number in the loop registry.
    (void)loop_.RemoveFd(exec_read_fd);
    if (pump.has_value()) {
      return exec_status;
    }
    if (pump.error().code != ErrorCode::kRecursionLimitExceeded) {
      // Confirmation never arrived (child stopped before exec, or an epoll
      // failure): abandon the child.
      KillProcessGroup(pid);
      int status = 0;
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      return std::unexpected(pump.error());
    }
    // kRecursionLimitExceeded: no pump can run at this nesting depth; fall
    // through to the bounded poll so the spawn can still complete.
  }

  const EventLoop::Deadline deadline = EventLoop::Now() + kExecConfirmTimeout;
  pollfd pfd{.fd = exec_read_fd, .events = POLLIN, .revents = 0};
  for (;;) {
    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                               EventLoop::Now())
            .count();
    const int wait_ms = remaining > 0 ? static_cast<int>(remaining) + 1 : 0;
    const int rc = poll(&pfd, 1, wait_ms);
    if (rc > 0) {
      const int status = DecodeExecStatus(exec_read_fd);
      if (status >= 0) {
        return status;
      }
      continue;  // Readable but nothing to read yet; retry.
    }
    if (rc < 0 && errno == EINTR) {
      continue;
    }
    KillProcessGroup(pid);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (rc == 0) {
      return Fail(ErrorCode::kTimeout,
                  "ProcDriver::Spawn timed out awaiting child exec "
                  "confirmation")
          .WithSysOrHttpCode(ETIMEDOUT);
    }
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }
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

    char chunk[kReadChunkBytes];
    const std::size_t want =
        budget < sizeof(chunk) ? budget : sizeof(chunk);
    const ssize_t n = read(fd, chunk, want);
    if (n > 0) {
      budget -= static_cast<std::size_t>(n);
      const std::size_t avail = static_cast<std::size_t>(n);
      std::size_t keep = avail;
      if (buffer.size() >= cap) {
        keep = 0;
        truncated = true;
      } else if (buffer.size() + keep > cap) {
        keep = cap - buffer.size();
        truncated = true;
      }
      buffer.append(chunk, keep);
      if (keep > 0 && child.on_output) {
        child.on_output(stream, std::string_view(chunk, keep));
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
  if (eof) {
    return;
  }
  eof = true;
  if (fd >= 0) {
    (void)loop_.RemoveFd(fd);
    CloseFd(fd);
  }
  TryFinish(op);
}

void ProcDriver::OnPidfdReady(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  int status = -1;
  const pid_t reaped = waitpid(child.pid, &status, WNOHANG);
  if (reaped == child.pid) {
    child.reaped = true;
    child.wait_status = status;
  } else if (reaped < 0 && errno == ECHILD) {
    child.reaped = true;
    child.wait_status = -1;
  } else {
    // Not yet reapable; the level-triggered pidfd redelivers readiness.
    return;
  }
  if (child.pidfd >= 0) {
    (void)loop_.RemoveFd(child.pidfd);
    CloseFd(child.pidfd);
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
  if (child.kill_requested) {
    TryFinish(op);
    return;
  }
  child.kill_requested = true;
  child.pending_reason = ExitReason::kTimeout;
  // Same as Cancel(): the group must die even when the leader is already
  // reaped, or orphaned descendants keep the pipes open forever.
  KillProcessGroup(child.pid);
  TryFinish(op);
}

void ProcDriver::TryFinish(OpId op) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  if (child.reaped && child.out_eof && child.err_eof) {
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
  if (child->timer_op != 0) {
    (void)loop.CancelTimer(child->timer_op);
    child->timer_op = 0;
  }

  Outcome outcome;
  outcome.stdout_data = std::move(child->out_data);
  outcome.stderr_data = std::move(child->err_data);
  outcome.stdout_truncated = child->out_truncated;
  outcome.stderr_truncated = child->err_truncated;
  if (child->kill_requested) {
    outcome.reason = child->pending_reason;
  } else if (child->wait_status >= 0 && WIFEXITED(child->wait_status)) {
    outcome.reason = ExitReason::kExited;
    outcome.exit_code = WEXITSTATUS(child->wait_status);
  } else if (child->wait_status >= 0 && WIFSIGNALED(child->wait_status)) {
    outcome.reason = ExitReason::kSignaled;
    outcome.term_signal = WTERMSIG(child->wait_status);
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
