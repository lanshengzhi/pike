// Test-only process launcher used by safety-rule tests.
//
// Options are consumed before the target program:
//   --deny-fsync   install a seccomp filter returning EPERM for fsync(2)
//   --umask-zero   set umask(0) before exec so created modes match open(2)
//   --             end option parsing
//
// The target program is then exec'd with the remaining argv unchanged.

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__linux__) && defined(__NR_fsync) && \
    (defined(__x86_64__) || defined(__aarch64__))
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#define PIKE_TEST_LAUNCHER_HAS_SECCOMP 1
#else
#define PIKE_TEST_LAUNCHER_HAS_SECCOMP 0
#endif

namespace {

#if PIKE_TEST_LAUNCHER_HAS_SECCOMP
bool InstallFsyncDenyFilter() {
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    return false;
  }
#if defined(__x86_64__)
  constexpr std::uint32_t kExpectedArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
  constexpr std::uint32_t kExpectedArch = AUDIT_ARCH_AARCH64;
#endif
  constexpr struct sock_filter kProgram[] = {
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
  struct sock_fprog filter{.len = static_cast<unsigned short>(
                               sizeof(kProgram) / sizeof(kProgram[0])),
                           .filter = const_cast<struct sock_filter*>(kProgram)};
  return ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &filter) == 0;
}
#endif

}  // namespace

int main(int argc, char** argv) {
  bool deny_fsync = false;
  bool umask_zero = false;
  int argi = 1;
  while (argi < argc) {
    if (std::strcmp(argv[argi], "--deny-fsync") == 0) {
      deny_fsync = true;
    } else if (std::strcmp(argv[argi], "--umask-zero") == 0) {
      umask_zero = true;
    } else if (std::strcmp(argv[argi], "--") == 0) {
      ++argi;
      break;
    } else {
      break;
    }
    ++argi;
  }
  if (argi >= argc || argv[argi] == nullptr || argv[argi][0] == '\0') {
    std::fputs(
        "usage: pike_test_launcher [--deny-fsync] [--umask-zero] [--] "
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
  ::execv(argv[argi], argv + argi);
  std::fprintf(stderr, "pike_test_launcher: exec '%s': %s\n", argv[argi],
               std::strerror(errno));
  return 127;
}
