#include "pike/support/LinuxSandbox.hpp"

#include <fcntl.h>
#include <linux/landlock.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <system_error>

#ifndef __NR_landlock_create_ruleset
#define __NR_landlock_create_ruleset 444
#endif
#ifndef __NR_landlock_add_rule
#define __NR_landlock_add_rule 445
#endif
#ifndef __NR_landlock_restrict_self
#define __NR_landlock_restrict_self 446
#endif

#ifndef LANDLOCK_ACCESS_FS_REFER
#define LANDLOCK_ACCESS_FS_REFER (1ULL << 13)
#endif
#ifndef LANDLOCK_ACCESS_FS_TRUNCATE
#define LANDLOCK_ACCESS_FS_TRUNCATE (1ULL << 14)
#endif

#if defined(__SANITIZE_ADDRESS__)
#define PIKE_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PIKE_HAS_ASAN 1
#else
#define PIKE_HAS_ASAN 0
#endif
#else
#define PIKE_HAS_ASAN 0
#endif

namespace pike {
namespace {

struct LandlockRulesetAttrV1 {
  std::uint64_t handled_access_fs{0};
};

int ProbeLandlockAbiVersion() noexcept {
  const long abi = ::syscall(__NR_landlock_create_ruleset, nullptr, 0,
                             LANDLOCK_CREATE_RULESET_VERSION);
  if (abi < 0) {
    return 0;
  }
  return static_cast<int>(abi);
}

bool ReadProcSysPositiveInt(const char* path,
                            bool default_when_absent) noexcept {
  const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return default_when_absent;
  }
  char buf[32]{};
  const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
  ::close(fd);
  if (n <= 0) {
    return default_when_absent;
  }
  long long val = 0;
  const char* end = buf + n;
  const auto [ptr, ec] = std::from_chars(buf, end, val);
  if (ec != std::errc{} || ptr == buf) {
    return default_when_absent;
  }
  return val > 0;
}

bool ProbeUserNetnsSupported() noexcept {
  if (::access("/proc/self/ns/user", F_OK) != 0 ||
      ::access("/proc/self/ns/net", F_OK) != 0) {
    return false;
  }
  if (!ReadProcSysPositiveInt("/proc/sys/kernel/unprivileged_userns_clone",
                              true)) {
    return false;
  }
  if (!ReadProcSysPositiveInt("/proc/sys/user/max_user_namespaces", true)) {
    return false;
  }
  if (ReadProcSysPositiveInt(
          "/proc/sys/kernel/apparmor_restrict_unprivileged_userns", false)) {
    return false;
  }
  return true;
}

std::size_t FormatUintToBuf(std::uint64_t v, char* out) noexcept {
  char tmp[24]{};
  std::size_t len = 0;
  do {
    tmp[len++] = static_cast<char>('0' + (v % 10));
    v /= 10;
  } while (v != 0);
  for (std::size_t i = 0; i < len; ++i) {
    out[i] = tmp[len - 1 - i];
  }
  return len;
}

void WriteProcFileBestEffort(const char* path, const char* data,
                             std::size_t len) noexcept {
  const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    return;
  }
  const ssize_t ignored = ::write(fd, data, len);
  (void)ignored;
  ::close(fd);
}

void MapCurrentUidGidInUserNs(uid_t uid, gid_t gid) noexcept {
  WriteProcFileBestEffort("/proc/self/setgroups", "deny", 4);

  char uid_line[64]{};
  std::size_t pos = FormatUintToBuf(static_cast<std::uint64_t>(uid), uid_line);
  uid_line[pos++] = ' ';
  pos += FormatUintToBuf(static_cast<std::uint64_t>(uid), uid_line + pos);
  uid_line[pos++] = ' ';
  uid_line[pos++] = '1';
  uid_line[pos++] = '\n';
  WriteProcFileBestEffort("/proc/self/uid_map", uid_line, pos);

  char gid_line[64]{};
  pos = FormatUintToBuf(static_cast<std::uint64_t>(gid), gid_line);
  gid_line[pos++] = ' ';
  pos += FormatUintToBuf(static_cast<std::uint64_t>(gid), gid_line + pos);
  gid_line[pos++] = ' ';
  gid_line[pos++] = '1';
  gid_line[pos++] = '\n';
  WriteProcFileBestEffort("/proc/self/gid_map", gid_line, pos);
}

void ApplyResourceLimitsPreExec(const LinuxSandboxSpec& spec) noexcept {
  if (spec.max_memory_mb > 0) {
    constexpr std::uint64_t kBytesPerMb = 1024ULL * 1024ULL;
    const rlim_t mem_bytes =
        static_cast<rlim_t>(spec.max_memory_mb * kBytesPerMb);
    const struct rlimit fsize_lim{
        .rlim_cur = mem_bytes,
        .rlim_max = mem_bytes,
    };
    (void)::setrlimit(RLIMIT_FSIZE, &fsize_lim);
#if !PIKE_HAS_ASAN
    const struct rlimit as_lim{
        .rlim_cur = mem_bytes,
        .rlim_max = mem_bytes,
    };
    (void)::setrlimit(RLIMIT_AS, &as_lim);
#endif
  }
  // RLIMIT_NPROC in Linux counts all threads owned by the real UID across the
  // entire user session; only apply when generous enough not to starve fork().
  if (spec.max_pids >= 4096) {
    const struct rlimit nproc_lim{
        .rlim_cur = static_cast<rlim_t>(spec.max_pids),
        .rlim_max = static_cast<rlim_t>(spec.max_pids),
    };
    (void)::setrlimit(RLIMIT_NPROC, &nproc_lim);
  }
}

void AddLandlockPathRule(int ruleset_fd, const char* path,
                         std::uint64_t dir_access,
                         std::uint64_t file_access_mask) noexcept {
  if (path == nullptr || path[0] == '\0') {
    return;
  }
  const int path_fd = ::open(path, O_PATH | O_CLOEXEC);
  if (path_fd < 0) {
    return;
  }
  struct stat st{};
  if (::fstat(path_fd, &st) == 0) {
    const std::uint64_t allowed =
        S_ISDIR(st.st_mode) ? dir_access : (dir_access & file_access_mask);
    if (allowed != 0) {
      struct landlock_path_beneath_attr path_beneath{};
      path_beneath.allowed_access = allowed;
      path_beneath.parent_fd = path_fd;
      (void)::syscall(__NR_landlock_add_rule, ruleset_fd,
                      LANDLOCK_RULE_PATH_BENEATH, &path_beneath, 0);
    }
  }
  ::close(path_fd);
}

int ApplyLandlockPreExec(const LinuxSandboxSpec& spec) noexcept {
  int abi = ProbeLandlockAbiVersion();
  if (abi <= 0) {
    return 0;  // Kernel does not support Landlock; degrade gracefully.
  }
  abi = std::min(abi, 3);

  std::uint64_t read_access = LANDLOCK_ACCESS_FS_EXECUTE |
                              LANDLOCK_ACCESS_FS_READ_FILE |
                              LANDLOCK_ACCESS_FS_READ_DIR;

  std::uint64_t write_access =
      read_access | LANDLOCK_ACCESS_FS_WRITE_FILE |
      LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
      LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_DIR |
      LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
      LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK |
      LANDLOCK_ACCESS_FS_MAKE_SYM;

  std::uint64_t file_access_mask = LANDLOCK_ACCESS_FS_EXECUTE |
                                   LANDLOCK_ACCESS_FS_WRITE_FILE |
                                   LANDLOCK_ACCESS_FS_READ_FILE;

  if (abi >= 2) {
    write_access |= LANDLOCK_ACCESS_FS_REFER;
  }
  if (abi >= 3) {
    write_access |= LANDLOCK_ACCESS_FS_TRUNCATE;
    file_access_mask |= LANDLOCK_ACCESS_FS_TRUNCATE;
  }

  LandlockRulesetAttrV1 attr{.handled_access_fs = write_access};
  const int ruleset_fd = static_cast<int>(
      ::syscall(__NR_landlock_create_ruleset, &attr, sizeof(attr), 0));
  if (ruleset_fd < 0) {
    if (errno == ENOSYS || errno == EOPNOTSUPP) {
      return 0;
    }
    return errno > 0 ? errno : EPERM;
  }

  constexpr std::array<const char*, 9> kSystemReadRoots = {
      "/usr", "/bin",  "/sbin", "/lib", "/lib64",
      "/etc", "/proc", "/dev",  "/run",
  };
  for (const char* root : kSystemReadRoots) {
    AddLandlockPathRule(ruleset_fd, root, read_access, file_access_mask);
  }
  for (const std::string& p : spec.readable_paths) {
    AddLandlockPathRule(ruleset_fd, p.c_str(), read_access, file_access_mask);
  }

  constexpr std::array<const char*, 8> kDevWritePaths = {
      "/dev/null",    "/dev/zero", "/dev/full", "/dev/random",
      "/dev/urandom", "/dev/tty",  "/dev/pts",  "/dev/ptmx",
  };
  for (const char* dev : kDevWritePaths) {
    AddLandlockPathRule(ruleset_fd, dev, write_access, file_access_mask);
  }

  if (!spec.workspace_root.empty()) {
    AddLandlockPathRule(ruleset_fd, spec.workspace_root.c_str(), write_access,
                        file_access_mask);
  }
  for (const std::string& p : spec.writable_paths) {
    AddLandlockPathRule(ruleset_fd, p.c_str(), write_access, file_access_mask);
  }

  if (::syscall(__NR_landlock_restrict_self, ruleset_fd, 0) != 0) {
    const int err = errno > 0 ? errno : EPERM;
    ::close(ruleset_fd);
    return err;
  }
  ::close(ruleset_fd);
  return 0;
}

namespace fs = std::filesystem;

fs::path ExpandHomePrefix(std::string_view raw, const char* home_env) {
  if (home_env != nullptr && home_env[0] != '\0') {
    if (raw == "~") {
      return fs::path{home_env};
    }
    if (raw.starts_with("~/")) {
      return fs::path{home_env} / raw.substr(2);
    }
  }
  return fs::path{raw};
}

fs::path NormalizeLexical(const fs::path& p) {
  std::string s = p.lexically_normal().generic_string();
  while (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  return fs::path{s};
}

bool IsSameOrSubpath(const fs::path& candidate, const fs::path& root) {
  const std::string cand_str = NormalizeLexical(candidate).generic_string();
  const std::string root_str = NormalizeLexical(root).generic_string();
  if (root_str.empty() || root_str == ".") {
    return false;
  }
  if (cand_str == root_str) {
    return true;
  }
  if (root_str == "/") {
    return cand_str.starts_with('/');
  }
  return cand_str.size() > root_str.size() && cand_str.starts_with(root_str) &&
         cand_str[root_str.size()] == '/';
}

}  // namespace

LinuxSandboxCapabilities ProbeLinuxSandboxCapabilities() noexcept {
  LinuxSandboxCapabilities caps{};
  caps.landlock_abi = ProbeLandlockAbiVersion();
  caps.landlock_supported = caps.landlock_abi > 0;
  caps.user_netns_supported = ProbeUserNetnsSupported();
  return caps;
}

int ApplyLinuxSandboxPreExec(const LinuxSandboxSpec& spec) noexcept {
  if (!spec.enabled) {
    return 0;
  }
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    return errno > 0 ? errno : EPERM;
  }

  ApplyResourceLimitsPreExec(spec);

  if (!spec.allow_network) {
    const uid_t uid = ::getuid();
    const gid_t gid = ::getgid();
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) == 0) {
      MapCurrentUidGidInUserNs(uid, gid);
    }
    // Gracefully continue with Landlock if unprivileged userns is restricted
    // (EPERM/EINVAL/ENOSPC/EUSERS).
  }

  return ApplyLandlockPreExec(spec);
}

Status CheckProtectedPathWrite(const LinuxSandboxSpec& spec,
                               std::string_view candidate_path) {
  if (candidate_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Candidate write path must not be empty");
  }
  if (candidate_path.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "Candidate write path contains an embedded NUL");
  }

  std::error_code ec;
  const char* home_env = std::getenv("HOME");
  fs::path base_dir = !spec.workspace_root.empty()
                          ? fs::path{spec.workspace_root}
                          : fs::current_path(ec);
  if (base_dir.empty()) {
    base_dir = fs::path{"."};
  }

  fs::path expanded = ExpandHomePrefix(candidate_path, home_env);
  if (expanded.is_relative()) {
    expanded = base_dir / expanded;
  }
  const fs::path lex_candidate = NormalizeLexical(expanded);
  fs::path canon_candidate = fs::weakly_canonical(lex_candidate, ec);
  if (ec || canon_candidate.empty()) {
    canon_candidate = lex_candidate;
  }

  std::vector<fs::path> protected_roots;
  protected_roots.reserve(5 + spec.protected_paths.size());

  const fs::path lex_workspace = NormalizeLexical(base_dir);
  protected_roots.push_back(lex_workspace / ".git" / "hooks");
  protected_roots.push_back(lex_workspace / ".git" / "config");
  protected_roots.push_back(lex_workspace / ".pike");

  if (home_env != nullptr && home_env[0] != '\0') {
    const fs::path home_path = NormalizeLexical(fs::path{home_env});
    protected_roots.push_back(home_path / ".ssh");
    protected_roots.push_back(home_path / ".gnupg");
  }

  for (const std::string& custom : spec.protected_paths) {
    if (custom.empty()) {
      continue;
    }
    fs::path p = ExpandHomePrefix(custom, home_env);
    if (p.is_relative()) {
      p = base_dir / p;
    }
    protected_roots.push_back(NormalizeLexical(p));
  }

  for (const fs::path& prot : protected_roots) {
    std::error_code prot_ec;
    fs::path canon_prot = fs::weakly_canonical(prot, prot_ec);
    if (prot_ec || canon_prot.empty()) {
      canon_prot = prot;
    }
    if (IsSameOrSubpath(lex_candidate, prot) ||
        IsSameOrSubpath(canon_candidate, prot) ||
        IsSameOrSubpath(canon_candidate, canon_prot)) {
      return Fail(ErrorCode::kPermissionDenied,
                  "Refusing write to protected path '" +
                      std::string{candidate_path} +
                      "' (protected root: " + prot.generic_string() + ")");
    }
  }

  return Ok();
}

}  // namespace pike
