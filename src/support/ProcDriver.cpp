#include "pike/support/ProcDriver.hpp"

#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <csignal>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

namespace pike {
namespace {

constexpr std::size_t kReadChunkBytes = 64 * 1024;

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

Result<PipePair> MakePipe(int flags) {
  int fds[2] = {-1, -1};
  if (pipe2(fds, flags) != 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }
  return PipePair{.read_fd = fds[0], .write_fd = fds[1]};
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

  PIKE_ASSIGN_OR_RETURN(PipePair out_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
  PIKE_ASSIGN_OR_RETURN(PipePair err_pipe, MakePipe(O_NONBLOCK | O_CLOEXEC));
  // CLOEXEC makes a successful exec close this end; the child writes its
  // exec errno here when execvp fails.
  int exec_fds[2] = {-1, -1};
  if (pipe2(exec_fds, O_CLOEXEC) != 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, std::strerror(err)).WithSysOrHttpCode(err);
  }

  std::vector<char*> argv_ptrs;
  argv_ptrs.reserve(argv.size() + 1);
  for (std::string& arg : argv) {
    argv_ptrs.push_back(arg.data());
  }
  argv_ptrs.push_back(nullptr);

  const pid_t pid = fork();
  if (pid < 0) {
    const int err = errno;
    CloseFd(out_pipe.read_fd);
    CloseFd(out_pipe.write_fd);
    CloseFd(err_pipe.read_fd);
    CloseFd(err_pipe.write_fd);
    CloseFd(exec_fds[0]);
    CloseFd(exec_fds[1]);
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
    execvp(argv_ptrs[0], argv_ptrs.data());
    const int exec_errno = errno;
    const ssize_t ignored =
        write(exec_fds[1], &exec_errno, sizeof(exec_errno));
    (void)ignored;
    _exit(127);
  }

  CloseFd(out_pipe.write_fd);
  CloseFd(err_pipe.write_fd);
  CloseFd(exec_fds[1]);
  // A zero-length read means exec succeeded (CLOEXEC closed the child's end).
  int exec_errno = 0;
  ssize_t exec_read = 0;
  do {
    exec_read = read(exec_fds[0], &exec_errno, sizeof(exec_errno));
  } while (exec_read < 0 && errno == EINTR);
  CloseFd(exec_fds[0]);
  if (exec_read > 0) {
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    CloseFd(out_pipe.read_fd);
    CloseFd(err_pipe.read_fd);
    return Fail(ErrorCode::kSubprocessFailed,
                std::string("ProcDriver::Spawn failed to exec ")
                    .append(argv[0])
                    .append(": ")
                    .append(std::strerror(exec_errno)))
        .WithSysOrHttpCode(exec_errno);
  }

  const int pidfd = OpenPidfd(pid);
  if (pidfd < 0) {
    const int err = errno;
    KillProcessGroup(pid);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    CloseFd(out_pipe.read_fd);
    CloseFd(err_pipe.read_fd);
    return Fail(ErrorCode::kIoError,
                "ProcDriver::Spawn: pidfd_open failed for child")
        .WithSysOrHttpCode(err);
  }

  const OpId op = loop_.CreateOp();
  auto child = std::make_unique<Child>();
  child->pid = pid;
  child->pidfd = pidfd;
  child->out_read = out_pipe.read_fd;
  child->err_read = err_pipe.read_fd;
  child->op = op;
  child->config = config;
  child->on_output = std::move(on_output);
  child->on_exit = std::move(on_exit);

  auto fail_spawn = [&](Error error) -> Result<OpId> {
    KillProcessGroup(pid);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    loop_.RemoveFd(child->pidfd);
    loop_.RemoveFd(child->out_read);
    loop_.RemoveFd(child->err_read);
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
    loop_.CancelTimer(child.timer_op);
    child.timer_op = 0;
  }
  if (child.reaped) {
    TryFinish(op);
  } else {
    KillProcessGroup(child.pid);
  }
  return true;
}

void ProcDriver::DrainStream(OpId op, Stream stream) {
  const auto it = children_.find(op);
  if (it == children_.end()) {
    return;
  }
  Child& child = *it->second;
  const int fd = stream == Stream::kStdout ? child.out_read : child.err_read;
  std::string& buffer = stream == Stream::kStdout ? child.out_data : child.err_data;
  bool& truncated =
      stream == Stream::kStdout ? child.out_truncated : child.err_truncated;
  const std::size_t cap = child.config.max_output_bytes;

  char chunk[kReadChunkBytes];
  while (true) {
    const ssize_t n = read(fd, chunk, sizeof(chunk));
    if (n > 0) {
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
    loop_.RemoveFd(fd);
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
    loop_.RemoveFd(child.pidfd);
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
  if (child.reaped) {
    TryFinish(op);
  } else {
    KillProcessGroup(child.pid);
  }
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

  if (child->timer_op != 0) {
    loop_.CancelTimer(child->timer_op);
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
  loop_.Complete(op);
}

}  // namespace pike
