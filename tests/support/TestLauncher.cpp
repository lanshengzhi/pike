// Test-only process launcher used by safety-rule and concurrency tests.
//
// Options are consumed before the target program:
//   --deny-fsync                  install a seccomp filter returning EPERM for
//                                 fsync(2)
//   --deny-pr-set-dumpable        install a seccomp filter returning EPERM for
//                                 prctl(PR_SET_DUMPABLE, ...) only
//   --deny-pr-set-seccomp         reject a later PR_SET_SECCOMP call
//   --umask-zero                  set umask(0) before exec so created modes
//                                 match open(2)
//   --pause-rename-after-file=<p> start counting rename(2)/renameat(2)/
//                                 renameat2(2) calls via SECCOMP_RET_USER_NOTIF
//                                 once file <p> exists (never reads tracee
//                                 memory, so non-dumpable targets work)
//   --pause-fchmod-after-file=<p> pause fchmod(2) calls (workspace staging,
//                                 before replacement) instead of rename(2)
//   --pause-rename-ordinal=<N>    pause on the Nth watched syscall once armed
//                                 (N >= 1); --pause-ordinal=<N> is an alias
//   --arrived-file=<path>         file created when the matching syscall pauses
//   --release-file=<path>         file whose appearance resumes the paused
//                                 rename
//   --                            end option parsing
//
// The target program is then exec'd with the remaining argv unchanged.

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>

#if defined(__linux__) && defined(__NR_fsync) && \
    (defined(__x86_64__) || defined(__aarch64__))
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#define PIKE_TEST_LAUNCHER_HAS_SECCOMP 1
#else
#define PIKE_TEST_LAUNCHER_HAS_SECCOMP 0
#endif

#if PIKE_TEST_LAUNCHER_HAS_SECCOMP && defined(__NR_seccomp) && \
    defined(SECCOMP_RET_USER_NOTIF) &&                         \
    defined(SECCOMP_FILTER_FLAG_NEW_LISTENER) &&               \
    defined(SECCOMP_USER_NOTIF_FLAG_CONTINUE)
#define PIKE_TEST_LAUNCHER_HAS_USER_NOTIF 1
#else
#define PIKE_TEST_LAUNCHER_HAS_USER_NOTIF 0
#endif

namespace {

#if PIKE_TEST_LAUNCHER_HAS_SECCOMP
#if defined(__x86_64__)
constexpr std::uint32_t kExpectedArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
constexpr std::uint32_t kExpectedArch = AUDIT_ARCH_AARCH64;
#endif

bool ApplySeccompFilter(struct sock_filter* program, std::size_t count) {
  struct sock_fprog filter{.len = static_cast<unsigned short>(count),
                           .filter = program};
  return ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &filter) == 0;
}

bool InstallFsyncDenyFilter() {
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    return false;
  }
  struct sock_filter program[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<std::uint32_t>(offsetof(struct seccomp_data, arch))),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kExpectedArch, 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<std::uint32_t>(offsetof(struct seccomp_data, nr))),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
               static_cast<std::uint32_t>(__NR_fsync), 0, 1),
      BPF_STMT(BPF_RET | BPF_K,
               SECCOMP_RET_ERRNO |
                   (static_cast<std::uint32_t>(EPERM) & SECCOMP_RET_DATA)),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  return ApplySeccompFilter(program, sizeof(program) / sizeof(program[0]));
}

bool InstallPrctlDenyFilter(unsigned operation) {
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    return false;
  }
  struct sock_filter program[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<std::uint32_t>(offsetof(struct seccomp_data, arch))),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kExpectedArch, 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<std::uint32_t>(offsetof(struct seccomp_data, nr))),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
               static_cast<std::uint32_t>(__NR_prctl), 0, 3),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<std::uint32_t>(offsetof(struct seccomp_data, args))),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, operation, 0, 1),
      BPF_STMT(BPF_RET | BPF_K,
               SECCOMP_RET_ERRNO |
                   (static_cast<std::uint32_t>(EPERM) & SECCOMP_RET_DATA)),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  return ApplySeccompFilter(program, sizeof(program) / sizeof(program[0]));
}
#endif

#if PIKE_TEST_LAUNCHER_HAS_USER_NOTIF
int InstallSyscallNotifyFilter(bool pause_fchmod) {
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    return -1;
  }
  std::vector<std::uint32_t> syscalls;
  if (pause_fchmod) {
#ifdef __NR_fchmod
    syscalls.push_back(static_cast<std::uint32_t>(__NR_fchmod));
#endif
  } else {
#ifdef __NR_rename
    syscalls.push_back(static_cast<std::uint32_t>(__NR_rename));
#endif
#ifdef __NR_renameat
    syscalls.push_back(static_cast<std::uint32_t>(__NR_renameat));
#endif
#ifdef __NR_renameat2
    syscalls.push_back(static_cast<std::uint32_t>(__NR_renameat2));
#endif
  }
  if (syscalls.empty()) {
    return -1;
  }
  std::vector<struct sock_filter> program{
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<std::uint32_t>(offsetof(struct seccomp_data, arch))),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kExpectedArch, 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               static_cast<std::uint32_t>(offsetof(struct seccomp_data, nr))),
  };
  for (std::size_t i = 0U; i < syscalls.size(); ++i) {
    const auto jump_to_notif = static_cast<std::uint8_t>(syscalls.size() - i);
    program.push_back(
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, syscalls[i], jump_to_notif, 0));
  }
  program.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
  program.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_USER_NOTIF));

  struct sock_fprog filter{
      .len = static_cast<unsigned short>(program.size()),
      .filter = program.data(),
  };
  return static_cast<int>(::syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER,
                                    SECCOMP_FILTER_FLAG_NEW_LISTENER, &filter));
}

struct RenamePauseOptions {
  bool any_flag_seen{false};
  bool pause_fchmod{false};
  std::string after_file{};
  std::size_t ordinal{1};
  std::string arrived_file{};
  std::string release_file{};
};

void KillAndReapChild(pid_t child) {
  (void)::kill(child, SIGKILL);
  int st = 0;
  while (::waitpid(child, &st, 0) < 0 && errno == EINTR) {
  }
}

bool SendFd(int sock, int fd) {
  char byte = 'f';
  struct iovec iov{.iov_base = &byte, .iov_len = 1U};
  union {
    char buf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr align;
  } cmsg_buf{};
  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1U;
  msg.msg_control = cmsg_buf.buf;
  msg.msg_controllen = sizeof(cmsg_buf.buf);
  struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  std::memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
  ssize_t n = 0;
  do {
    n = ::sendmsg(sock, &msg, MSG_NOSIGNAL);
  } while (n < 0 && errno == EINTR);
  return n == 1;
}

int RecvFd(int sock) {
  char byte = 0;
  struct iovec iov{.iov_base = &byte, .iov_len = 1U};
  union {
    char buf[CMSG_SPACE(sizeof(int))];
    struct cmsghdr align;
  } cmsg_buf{};
  struct msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1U;
  msg.msg_control = cmsg_buf.buf;
  msg.msg_controllen = sizeof(cmsg_buf.buf);
  ssize_t n = 0;
  do {
    n = ::recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
  } while (n < 0 && errno == EINTR);
  if (n != 1) {
    return -1;
  }
  for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr;
       cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
        cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
      int fd = -1;
      std::memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
      return fd;
    }
  }
  return -1;
}

bool CreateMarkerFile(const std::string& path) {
  const int fd =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) {
    return false;
  }
  return ::close(fd) == 0;
}

void SleepMs(long ms) {
  struct timespec ts{.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
  (void)::nanosleep(&ts, nullptr);
}

int SuperviseRenamePause(int notif_fd, pid_t child_pid,
                         const RenamePauseOptions& opts) {
  bool armed = false;
  bool pause_pending = true;
  std::size_t seen_renames = 0;
  int child_status = 0;
  bool child_reaped = false;
  for (;;) {
    if (!child_reaped) {
      const pid_t w = ::waitpid(child_pid, &child_status, WNOHANG);
      if (w == child_pid) {
        child_reaped = true;
      }
    }
    struct pollfd pfd{.fd = notif_fd, .events = POLLIN, .revents = 0};
    const int pr = ::poll(&pfd, 1, 50);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) {
      if (child_reaped) break;
      continue;
    }
    if ((pfd.revents & POLLIN) != 0) {
      struct seccomp_notif req{};
      if (::ioctl(notif_fd, SECCOMP_IOCTL_NOTIF_RECV, &req) != 0) {
        if (errno == EINTR || errno == ENOENT) continue;
        break;
      }
      if (!armed) {
        struct stat marker_st{};
        if (::stat(opts.after_file.c_str(), &marker_st) == 0) armed = true;
      }
      if (armed && pause_pending) {
        ++seen_renames;
        if (seen_renames >= opts.ordinal) {
          pause_pending = false;
          if (::ioctl(notif_fd, SECCOMP_IOCTL_NOTIF_ID_VALID, &req.id) == 0 &&
              CreateMarkerFile(opts.arrived_file)) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds{10};
            while (std::chrono::steady_clock::now() < deadline) {
              struct stat st{};
              if (::stat(opts.release_file.c_str(), &st) == 0) break;
              if (::ioctl(notif_fd, SECCOMP_IOCTL_NOTIF_ID_VALID, &req.id) !=
                  0) {
                break;
              }
              SleepMs(5);
            }
          }
        }
      }
      struct seccomp_notif_resp resp{};
      resp.id = req.id;
      resp.flags = SECCOMP_USER_NOTIF_FLAG_CONTINUE;
      while (::ioctl(notif_fd, SECCOMP_IOCTL_NOTIF_SEND, &resp) != 0 &&
             errno == EINTR) {
      }
    }
    if ((pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
      break;
    }
  }
  (void)::close(notif_fd);
  while (!child_reaped) {
    const pid_t w = ::waitpid(child_pid, &child_status, 0);
    if (w == child_pid) {
      child_reaped = true;
    } else if (w < 0 && errno != EINTR) {
      return 127;
    }
  }
  if (WIFEXITED(child_status)) {
    return WEXITSTATUS(child_status);
  }
  if (WIFSIGNALED(child_status)) {
    return 128 + WTERMSIG(child_status);
  }
  return 1;
}
#endif

bool ParsePrefixedArg(std::string_view arg, std::string_view prefix,
                      std::string& out) {
  if (!arg.starts_with(prefix)) return false;
  out.assign(arg.substr(prefix.size()));
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  bool deny_fsync = false;
  unsigned denied_prctl = 0;
  bool umask_zero = false;
  RenamePauseOptions pause_opts{};
  int argi = 1;
  while (argi < argc) {
    const std::string_view cur{argv[argi]};
    if (cur == "--deny-fsync") {
      deny_fsync = true;
    } else if (cur == "--deny-pr-set-dumpable") {
      denied_prctl = PR_SET_DUMPABLE;
    } else if (cur == "--deny-pr-set-seccomp") {
      denied_prctl = PR_SET_SECCOMP;
    } else if (cur == "--umask-zero") {
      umask_zero = true;
    } else if (ParsePrefixedArg(
                   cur, "--pause-rename-after-file=", pause_opts.after_file)) {
      pause_opts.any_flag_seen = true;
    } else if (ParsePrefixedArg(
                   cur, "--pause-fchmod-after-file=", pause_opts.after_file)) {
      pause_opts.any_flag_seen = true;
      pause_opts.pause_fchmod = true;
    } else if (cur.starts_with("--pause-rename-ordinal=") ||
               cur.starts_with("--pause-ordinal=")) {
      pause_opts.any_flag_seen = true;
      const std::size_t eq = cur.find('=');
      const std::string_view val = cur.substr(eq + 1U);
      std::size_t ordinal = 0;
      const auto [ptr, ec] =
          std::from_chars(val.data(), val.data() + val.size(), ordinal);
      pause_opts.ordinal =
          (ec == std::errc{} && ptr == val.data() + val.size()) ? ordinal : 0;
    } else if (ParsePrefixedArg(cur,
                                "--arrived-file=", pause_opts.arrived_file)) {
      pause_opts.any_flag_seen = true;
    } else if (ParsePrefixedArg(cur,
                                "--release-file=", pause_opts.release_file)) {
      pause_opts.any_flag_seen = true;
    } else if (cur == "--") {
      ++argi;
      break;
    } else {
      break;
    }
    ++argi;
  }
  if (argi >= argc || argv[argi] == nullptr || argv[argi][0] == '\0') {
    std::fputs(
        "usage: pike_test_launcher [--deny-fsync] [--deny-pr-set-dumpable] "
        "[--deny-pr-set-seccomp] [--umask-zero] "
        "[--pause-rename-after-file=<p> | --pause-fchmod-after-file=<p>] "
        "[--pause-rename-ordinal=<N> | --pause-ordinal=<N>] "
        "[--arrived-file=<path> --release-file=<path>] [--] "
        "<program> [args...]\n",
        stderr);
    return 2;
  }
  if (umask_zero) {
    (void)::umask(0);
  }
  if (deny_fsync) {
#if PIKE_TEST_LAUNCHER_HAS_SECCOMP
    if (!InstallFsyncDenyFilter()) {
      std::fputs("pike_test_launcher: failed to install seccomp filter\n",
                 stderr);
      return 126;
    }
#else
    std::fputs("pike_test_launcher: --deny-fsync is unsupported on this host\n",
               stderr);
    return 126;
#endif
  }
  if (denied_prctl != 0) {
#if PIKE_TEST_LAUNCHER_HAS_SECCOMP
    if (!InstallPrctlDenyFilter(denied_prctl)) {
      std::fputs("pike_test_launcher: failed to install prctl filter\n",
                 stderr);
      return 126;
    }
#else
    std::fputs("pike_test_launcher: prctl filter is unsupported on this host\n",
               stderr);
    return 126;
#endif
  }
  if (pause_opts.any_flag_seen) {
    if (pause_opts.after_file.empty() || pause_opts.arrived_file.empty() ||
        pause_opts.release_file.empty() || pause_opts.ordinal == 0) {
      std::fputs(
          "pike_test_launcher: pause after-file, --arrived-file, and "
          "--release-file must be non-empty and --pause-ordinal >= 1\n",
          stderr);
      return 2;
    }
#if PIKE_TEST_LAUNCHER_HAS_USER_NOTIF
    int sv[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
      std::fprintf(stderr, "pike_test_launcher: socketpair: %s\n",
                   std::strerror(errno));
      return 126;
    }
    const pid_t parent_pid = ::getpid();
    const pid_t child = ::fork();
    if (child < 0) {
      std::fprintf(stderr, "pike_test_launcher: fork: %s\n",
                   std::strerror(errno));
      (void)::close(sv[0]);
      (void)::close(sv[1]);
      return 126;
    }
    if (child == 0) {
      (void)::close(sv[0]);
      (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
      if (::getppid() != parent_pid) {
        _exit(126);
      }
      const int notif_fd = InstallSyscallNotifyFilter(pause_opts.pause_fchmod);
      if (notif_fd < 0) {
        std::fprintf(stderr,
                     "pike_test_launcher: failed to install syscall notify "
                     "filter: %s\n",
                     std::strerror(errno));
        _exit(126);
      }
      if (!SendFd(sv[1], notif_fd)) {
        _exit(126);
      }
      char ack = 0;
      ssize_t ack_n = 0;
      do {
        ack_n = ::read(sv[1], &ack, 1U);
      } while (ack_n < 0 && errno == EINTR);
      (void)::close(notif_fd);
      (void)::close(sv[1]);
      if (ack_n != 1) {
        _exit(126);
      }
      ::execv(argv[argi], argv + argi);
      std::fprintf(stderr, "pike_test_launcher: exec '%s': %s\n", argv[argi],
                   std::strerror(errno));
      _exit(127);
    }
    (void)::close(sv[1]);
    const int notif_fd = RecvFd(sv[0]);
    if (notif_fd < 0) {
      (void)::close(sv[0]);
      KillAndReapChild(child);
      return 126;
    }
    const char ack = 'g';
    ssize_t wrote = 0;
    do {
      wrote = ::send(sv[0], &ack, 1U, MSG_NOSIGNAL);
    } while (wrote < 0 && errno == EINTR);
    (void)::close(sv[0]);
    if (wrote != 1) {
      (void)::close(notif_fd);
      KillAndReapChild(child);
      return 126;
    }
    // Detach stdio in the supervisor so the caller's pipes close cleanly when
    // the exec'd child exits.
    const int devnull = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    if (devnull >= 0) {
      (void)::dup2(devnull, STDIN_FILENO);
      (void)::dup2(devnull, STDOUT_FILENO);
      (void)::dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) {
        (void)::close(devnull);
      }
    }
    return SuperviseRenamePause(notif_fd, child, pause_opts);
#else
    std::fputs(
        "pike_test_launcher: syscall pause is unsupported on this "
        "host\n",
        stderr);
    return 126;
#endif
  }
  ::execv(argv[argi], argv + argi);
  std::fprintf(stderr, "pike_test_launcher: exec '%s': %s\n", argv[argi],
               std::strerror(errno));
  return 127;
}
