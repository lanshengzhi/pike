#include "pike/support/LinuxSandbox.hpp"

#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <linux/landlock.h>
#include <pwd.h>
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
#include <deque>
#include <filesystem>
#include <fstream>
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
#ifndef LANDLOCK_ACCESS_NET_BIND_TCP
#define LANDLOCK_ACCESS_NET_BIND_TCP (1ULL << 0)
#endif
#ifndef LANDLOCK_ACCESS_NET_CONNECT_TCP
#define LANDLOCK_ACCESS_NET_CONNECT_TCP (1ULL << 1)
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

struct LandlockRulesetAttrV4 {
  std::uint64_t handled_access_fs{0};
  std::uint64_t handled_access_net{0};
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
  pike::UniqueFd fd{::open(path, O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    return default_when_absent;
  }
  std::array<char, 32> buf{};
  const ssize_t n = ::read(fd.Get(), buf.data(), buf.size() - 1);
  if (n <= 0) {
    return default_when_absent;
  }
  long long val = 0;
  const char* end = buf.data() + n;
  const auto [ptr, ec] = std::from_chars(buf.data(), end, val);
  if (ec != std::errc{} || ptr == buf.data()) {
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
  std::array<char, 24> tmp{};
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
  pike::UniqueFd fd{::open(path, O_WRONLY | O_CLOEXEC)};
  if (!fd) {
    return;
  }
  const ssize_t ignored = ::write(fd.Get(), data, len);
  (void)ignored;
}

void MapCurrentUidGidInUserNs(uid_t uid, gid_t gid) noexcept {
  WriteProcFileBestEffort("/proc/self/setgroups", "deny", 4);

  std::array<char, 64> uid_line{};
  std::size_t pos =
      FormatUintToBuf(static_cast<std::uint64_t>(uid), uid_line.data());
  uid_line[pos++] = ' ';
  pos +=
      FormatUintToBuf(static_cast<std::uint64_t>(uid), uid_line.data() + pos);
  uid_line[pos++] = ' ';
  uid_line[pos++] = '1';
  uid_line[pos++] = '\n';
  WriteProcFileBestEffort("/proc/self/uid_map", uid_line.data(), pos);

  std::array<char, 64> gid_line{};
  pos = FormatUintToBuf(static_cast<std::uint64_t>(gid), gid_line.data());
  gid_line[pos++] = ' ';
  pos +=
      FormatUintToBuf(static_cast<std::uint64_t>(gid), gid_line.data() + pos);
  gid_line[pos++] = ' ';
  gid_line[pos++] = '1';
  gid_line[pos++] = '\n';
  WriteProcFileBestEffort("/proc/self/gid_map", gid_line.data(), pos);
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
  pike::UniqueFd path_fd{::open(path, O_PATH | O_CLOEXEC)};
  if (!path_fd) {
    return;
  }
  struct stat st{};
  if (::fstat(path_fd.Get(), &st) == 0) {
    const std::uint64_t allowed =
        S_ISDIR(st.st_mode) ? dir_access : (dir_access & file_access_mask);
    if (allowed != 0) {
      struct landlock_path_beneath_attr path_beneath{};
      path_beneath.allowed_access = allowed;
      path_beneath.parent_fd = path_fd.Get();
      (void)::syscall(__NR_landlock_add_rule, ruleset_fd,
                      LANDLOCK_RULE_PATH_BENEATH, &path_beneath, 0);
    }
  }
}

int ApplyLandlockPreExec(const LinuxSandboxSpec& spec,
                         bool netns_isolated) noexcept {
  const bool has_readable_paths = !spec.readable_paths.empty();
  const int probed_abi = ProbeLandlockAbiVersion();
  if (const int gap = LinuxSandboxFailClosedErrno(
          spec.allow_network, netns_isolated, probed_abi, has_readable_paths);
      gap != 0) {
    return gap;
  }
  if (probed_abi <= 0) {
    return 0;  // No Landlock and nothing requested that only Landlock enforces.
  }
  int abi = std::min(probed_abi, 4);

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

  pike::UniqueFd ruleset_fd{};
  if (abi >= 4) {
    LandlockRulesetAttrV4 attr_v4{.handled_access_fs = write_access};
    if (!spec.allow_network) {
      // Empty TCP ruleset blocks all IPv4/IPv6 TCP bind() and connect() calls
      // even on systems (e.g. Ubuntu 24.04+) where AppArmor blocks unprivileged
      // user/network namespaces.
      attr_v4.handled_access_net =
          LANDLOCK_ACCESS_NET_BIND_TCP | LANDLOCK_ACCESS_NET_CONNECT_TCP;
    }
    ruleset_fd.Reset(static_cast<int>(
        ::syscall(__NR_landlock_create_ruleset, &attr_v4, sizeof(attr_v4), 0)));
  } else {
    LandlockRulesetAttrV1 attr_v1{.handled_access_fs = write_access};
    ruleset_fd.Reset(static_cast<int>(
        ::syscall(__NR_landlock_create_ruleset, &attr_v1, sizeof(attr_v1), 0)));
  }
  if (!ruleset_fd) {
    const int err = errno;
    if (err == ENOSYS || err == EOPNOTSUPP) {
      // Landlock compiled in but disabled at runtime: same as ABI 0.
      return LinuxSandboxFailClosedErrno(spec.allow_network, netns_isolated,
                                         /*landlock_abi=*/0,
                                         has_readable_paths);
    }
    return err > 0 ? err : EPERM;
  }

  constexpr std::array<const char*, 9> kSystemReadRoots = {
      "/usr", "/bin",  "/sbin", "/lib", "/lib64",
      "/etc", "/proc", "/dev",  "/run",
  };
  for (const char* root : kSystemReadRoots) {
    AddLandlockPathRule(ruleset_fd.Get(), root, read_access, file_access_mask);
  }
  for (const std::string& p : spec.readable_paths) {
    AddLandlockPathRule(ruleset_fd.Get(), p.c_str(), read_access,
                        file_access_mask);
  }

  constexpr std::array<const char*, 8> kDevWritePaths = {
      "/dev/null",    "/dev/zero", "/dev/full", "/dev/random",
      "/dev/urandom", "/dev/tty",  "/dev/pts",  "/dev/ptmx",
  };
  for (const char* dev : kDevWritePaths) {
    AddLandlockPathRule(ruleset_fd.Get(), dev, write_access, file_access_mask);
  }

  if (!spec.workspace_root.empty()) {
    AddLandlockPathRule(ruleset_fd.Get(), spec.workspace_root.c_str(),
                        write_access, file_access_mask);
  }
  for (const std::string& p : spec.writable_paths) {
    AddLandlockPathRule(ruleset_fd.Get(), p.c_str(), write_access,
                        file_access_mask);
  }

  if (::syscall(__NR_landlock_restrict_self, ruleset_fd.Get(), 0) != 0) {
    const int err = errno > 0 ? errno : EPERM;
    return err;
  }
  return 0;
}

namespace fs = std::filesystem;

std::string TrimAsciiWhitespace(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return std::string{sv};
}

// Replaces Unicode space characters (\u00A0, \u2000..\u200A, \u202F, \u205F,
// \u3000) with ASCII ' ' so copy-pasted or OS-generated filenames normalize
// deterministically.
std::string NormalizeUnicodeSpaces(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size();) {
    const auto b0 = static_cast<unsigned char>(raw[i]);
    if (b0 == 0xC2 && i + 1 < raw.size() &&
        static_cast<unsigned char>(raw[i + 1]) == 0xA0) {
      out.push_back(' ');
      i += 2;
      continue;
    }
    if (b0 == 0xE2 && i + 2 < raw.size()) {
      const auto b1 = static_cast<unsigned char>(raw[i + 1]);
      const auto b2 = static_cast<unsigned char>(raw[i + 2]);
      if ((b1 == 0x80 && ((b2 >= 0x80 && b2 <= 0x8A) || b2 == 0xAF)) ||
          (b1 == 0x81 && b2 == 0x9F)) {
        out.push_back(' ');
        i += 3;
        continue;
      }
    }
    if (b0 == 0xE3 && i + 2 < raw.size() &&
        static_cast<unsigned char>(raw[i + 1]) == 0x80 &&
        static_cast<unsigned char>(raw[i + 2]) == 0x80) {
      out.push_back(' ');
      i += 3;
      continue;
    }
    out.push_back(raw[i]);
    ++i;
  }
  return out;
}

std::string ResolveHomeDir() {
  if (const char* home_env = std::getenv("HOME");
      home_env != nullptr && home_env[0] != '\0') {
    return std::string{home_env};
  }
  if (struct passwd* pw = ::getpwuid(::getuid());
      pw != nullptr && pw->pw_dir != nullptr && pw->pw_dir[0] != '\0') {
    return std::string{pw->pw_dir};
  }
  return {};
}

fs::path ExpandHomePrefix(std::string_view raw, std::string_view home_dir) {
  if (!home_dir.empty()) {
    if (raw == "~") {
      return fs::path{home_dir};
    }
    if (raw.starts_with("~/")) {
      return fs::path{home_dir} / raw.substr(2);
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

struct CanonicalPathResult {
  fs::path path{};
  bool traversed_dangling_symlink{false};
};

// Walks `abs_path` component-by-component and expands both existing and
// dangling symlinks (unlike std::filesystem::weakly_canonical, which stops
// expanding at dangling leaf symlinks because stat() returns ENOENT).
Result<CanonicalPathResult> CanonicalizeWithSymlinks(const fs::path& abs_path) {
  constexpr int kMaxSymlinkHops = 40;
  std::deque<fs::path> queue;
  for (const fs::path& part : abs_path) {
    if (part.empty() || part == "/" || part == ".") {
      continue;
    }
    queue.push_back(part);
  }

  fs::path resolved{"/"};
  int symlink_hops = 0;
  bool traversed_dangling = false;
  std::error_code ec;

  while (!queue.empty()) {
    const fs::path comp = std::move(queue.front());
    queue.pop_front();

    if (comp.empty() || comp == ".") {
      continue;
    }
    if (comp == "..") {
      resolved = resolved.parent_path();
      if (resolved.empty()) {
        resolved = fs::path{"/"};
      }
      continue;
    }

    const fs::path next = resolved / comp;
    const fs::file_status st = fs::symlink_status(next, ec);
    if (!ec && st.type() == fs::file_type::symlink) {
      struct stat target_st{};
      if (::stat(next.c_str(), &target_st) != 0) {
        traversed_dangling = true;
      }
      if (++symlink_hops > kMaxSymlinkHops) {
        return Fail(ErrorCode::kInvalidArgument,
                    "Too many levels of symbolic links while resolving '" +
                        abs_path.generic_string() + "'");
      }
      const fs::path target = fs::read_symlink(next, ec);
      if (!ec && !target.empty()) {
        std::vector<fs::path> target_parts;
        for (const fs::path& tp : target) {
          if (tp.empty() || tp == "/" || tp == ".") {
            continue;
          }
          target_parts.push_back(tp);
        }
        if (target.is_absolute()) {
          resolved = fs::path{"/"};
        }
        for (auto it = target_parts.rbegin(); it != target_parts.rend(); ++it) {
          queue.push_front(*it);
        }
        continue;
      }
    }
    resolved = next;
  }

  return CanonicalPathResult{
      .path = NormalizeLexical(resolved),
      .traversed_dangling_symlink = traversed_dangling,
  };
}

fs::path ResolveBaseDir(std::string_view workspace_root,
                        std::string_view home_dir) {
  std::error_code ec;
  fs::path cwd = fs::current_path(ec);
  if (ec || cwd.empty()) {
    cwd = fs::path{"/"};
  }
  if (workspace_root.empty()) {
    return NormalizeLexical(cwd);
  }
  std::string cleaned =
      TrimAsciiWhitespace(NormalizeUnicodeSpaces(workspace_root));
  if (cleaned.starts_with('@')) {
    cleaned.erase(0, 1);
    cleaned = TrimAsciiWhitespace(cleaned);
  }
  if (cleaned.empty()) {
    return NormalizeLexical(cwd);
  }
  fs::path ws = ExpandHomePrefix(cleaned, home_dir);
  if (ws.is_relative()) {
    ws = cwd / ws;
  }
  return NormalizeLexical(ws);
}

std::optional<std::string> ReadFirstTrimmedLine(const fs::path& file_path) {
  std::ifstream in{file_path, std::ios::binary};
  if (!in.is_open()) {
    return std::nullopt;
  }
  std::string line;
  if (!std::getline(in, line)) {
    return std::nullopt;
  }
  if (line.size() > 4096) {
    return std::nullopt;
  }
  return TrimAsciiWhitespace(line);
}

void AppendGitWorktreeProtectedRoots(const fs::path& workspace_dir,
                                     std::vector<fs::path>& protected_roots) {
  std::error_code ec;
  const fs::path dot_git = workspace_dir / ".git";

  auto append_commondir = [&](const fs::path& gitdir) {
    const fs::path commondir_file = gitdir / "commondir";
    if (fs::is_regular_file(commondir_file, ec) && !ec) {
      const auto raw_common = ReadFirstTrimmedLine(commondir_file);
      if (raw_common.has_value() && !raw_common->empty()) {
        fs::path common_path{*raw_common};
        if (common_path.is_relative()) {
          common_path = gitdir / common_path;
        }
        const fs::path norm_common = NormalizeLexical(common_path);
        protected_roots.push_back(norm_common / "hooks");
        protected_roots.push_back(norm_common / "config");
        return;
      }
    }
    if (gitdir.parent_path().filename() == "worktrees") {
      const fs::path parent_git =
          NormalizeLexical(gitdir.parent_path().parent_path());
      if (!parent_git.empty()) {
        protected_roots.push_back(parent_git / "hooks");
        protected_roots.push_back(parent_git / "config");
      }
    }
  };

  if (fs::is_regular_file(dot_git, ec) && !ec) {
    protected_roots.push_back(NormalizeLexical(dot_git));
    const auto line = ReadFirstTrimmedLine(dot_git);
    constexpr std::string_view kGitdirPrefix = "gitdir:";
    if (line.has_value() && line->starts_with(kGitdirPrefix)) {
      const std::string raw_gitdir = TrimAsciiWhitespace(
          std::string_view{*line}.substr(kGitdirPrefix.size()));
      if (!raw_gitdir.empty()) {
        fs::path gitdir_path{raw_gitdir};
        if (gitdir_path.is_relative()) {
          gitdir_path = workspace_dir / gitdir_path;
        }
        const fs::path norm_gitdir = NormalizeLexical(gitdir_path);
        protected_roots.push_back(norm_gitdir / "hooks");
        protected_roots.push_back(norm_gitdir / "config");
        protected_roots.push_back(norm_gitdir / "config.worktree");

        auto canon_gitdir = CanonicalizeWithSymlinks(norm_gitdir);
        const fs::path effective_gitdir =
            canon_gitdir.has_value() ? canon_gitdir->path : norm_gitdir;
        append_commondir(effective_gitdir);
      }
    }
  } else if (fs::is_directory(dot_git, ec) && !ec) {
    append_commondir(dot_git);
  }
}

void AppendUniquePath(std::vector<std::string>& out, const fs::path& path) {
  const std::string s = NormalizeLexical(path).generic_string();
  if (s.empty()) {
    return;
  }
  if (std::find(out.begin(), out.end(), s) == out.end()) {
    out.push_back(s);
  }
}

void CollectWorkspaceProtectedRoots(const fs::path& lex_ws,
                                    const fs::path& canon_ws,
                                    bool include_standard_roots,
                                    std::vector<fs::path>& out) {
  auto append_for = [&](const fs::path& ws) {
    if (include_standard_roots) {
      out.push_back(ws / ".git" / "hooks");
      out.push_back(ws / ".git" / "config");
      out.push_back(ws / ".pike");
    }
    AppendGitWorktreeProtectedRoots(ws, out);
  };
  append_for(lex_ws);
  if (canon_ws != lex_ws) {
    append_for(canon_ws);
  }
}

void AppendWorkspaceProtectedPaths(std::string_view workspace_root,
                                   bool include_standard_workspace_roots,
                                   std::vector<std::string>& protected_paths) {
  if (workspace_root.empty()) {
    return;
  }
  const std::string home_dir = ResolveHomeDir();
  const fs::path lex_ws = ResolveBaseDir(workspace_root, home_dir);
  auto canon_ws_res = CanonicalizeWithSymlinks(lex_ws);
  const fs::path canon_ws =
      canon_ws_res.has_value() ? canon_ws_res->path : lex_ws;

  std::vector<fs::path> roots;
  CollectWorkspaceProtectedRoots(lex_ws, canon_ws,
                                 include_standard_workspace_roots, roots);
  for (const fs::path& root : roots) {
    AppendUniquePath(protected_paths, root);
  }
}

Status CheckProtectedPathWriteWithBase(const LinuxSandboxSpec& spec,
                                       std::string_view candidate_path,
                                       std::string_view base_dir_override) {
  if (candidate_path.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "Candidate write path contains an embedded NUL");
  }
  std::string cleaned =
      TrimAsciiWhitespace(NormalizeUnicodeSpaces(candidate_path));
  if (cleaned.starts_with('@')) {
    cleaned.erase(0, 1);
    cleaned = TrimAsciiWhitespace(cleaned);
  }
  if (cleaned.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Candidate write path must not be empty");
  }

  const std::string home_dir = ResolveHomeDir();
  const std::string_view effective_base =
      !base_dir_override.empty() ? base_dir_override : SandboxBaseDir(spec);
  const fs::path lex_workspace = ResolveBaseDir(effective_base, home_dir);
  auto canon_ws_res = CanonicalizeWithSymlinks(lex_workspace);
  const fs::path canon_workspace =
      canon_ws_res.has_value() ? canon_ws_res->path : lex_workspace;

  fs::path expanded = ExpandHomePrefix(cleaned, home_dir);
  if (expanded.is_relative()) {
    expanded = lex_workspace / expanded;
  }
  const fs::path lex_candidate = NormalizeLexical(expanded);
  PIKE_ASSIGN_OR_RETURN(const CanonicalPathResult canon_candidate_res,
                        CanonicalizeWithSymlinks(expanded));
  const fs::path& canon_candidate = canon_candidate_res.path;

  std::vector<fs::path> protected_roots;
  protected_roots.reserve(10 + spec.protected_paths.size());
  CollectWorkspaceProtectedRoots(lex_workspace, canon_workspace,
                                 /*include_standard_roots=*/true,
                                 protected_roots);

  if (!home_dir.empty()) {
    const fs::path home_path = NormalizeLexical(fs::path{home_dir});
    protected_roots.push_back(home_path / ".ssh");
    protected_roots.push_back(home_path / ".gnupg");
  }

  for (const std::string& custom : spec.protected_paths) {
    std::string trimmed_custom =
        TrimAsciiWhitespace(NormalizeUnicodeSpaces(custom));
    if (trimmed_custom.starts_with('@')) {
      trimmed_custom.erase(0, 1);
      trimmed_custom = TrimAsciiWhitespace(trimmed_custom);
    }
    if (trimmed_custom.empty()) {
      continue;
    }
    fs::path p = ExpandHomePrefix(trimmed_custom, home_dir);
    if (p.is_relative()) {
      p = lex_workspace / p;
    }
    protected_roots.push_back(NormalizeLexical(p));
  }

  for (const fs::path& prot : protected_roots) {
    auto canon_prot_res = CanonicalizeWithSymlinks(prot);
    const fs::path canon_prot =
        canon_prot_res.has_value() ? canon_prot_res->path : prot;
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

bool MatchesWritableRoots(const LinuxSandboxSpec& spec,
                          const fs::path& resolved_candidate,
                          std::string_view base_dir) {
  auto matches_root = [&](std::string_view root_raw) -> bool {
    if (root_raw.empty()) {
      return false;
    }
    auto root_res = ResolveSandboxPath(root_raw, base_dir);
    if (!root_res.has_value()) {
      return false;
    }
    return IsSameOrSubpath(resolved_candidate, fs::path{*root_res});
  };

  if (matches_root(spec.workspace_root)) {
    return true;
  }
  for (const std::string& writable : spec.writable_paths) {
    if (matches_root(writable)) {
      return true;
    }
  }
  return false;
}

}  // namespace

LinuxSandboxCapabilities ProbeLinuxSandboxCapabilities() noexcept {
  LinuxSandboxCapabilities caps{};
  caps.landlock_abi = ProbeLandlockAbiVersion();
  caps.landlock_supported = caps.landlock_abi > 0;
  caps.landlock_net_supported = caps.landlock_abi >= 4;
  caps.user_netns_supported = ProbeUserNetnsSupported();
  return caps;
}

int LinuxSandboxFailClosedErrno(bool allow_network, bool netns_isolated,
                                int landlock_abi,
                                bool has_readable_paths) noexcept {
  if (!allow_network && !netns_isolated && landlock_abi < 4) {
    return EOPNOTSUPP;
  }
  if (has_readable_paths && landlock_abi <= 0) {
    return EOPNOTSUPP;
  }
  return 0;
}

int ApplyLinuxSandboxPreExec(const LinuxSandboxSpec& spec) noexcept {
  if (!spec.enabled) {
    return 0;
  }
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    return errno > 0 ? errno : EPERM;
  }

  ApplyResourceLimitsPreExec(spec);

  bool netns_isolated = false;
  if (!spec.allow_network) {
    const uid_t uid = ::getuid();
    const gid_t gid = ::getgid();
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNET) == 0) {
      MapCurrentUidGidInUserNs(uid, gid);
      netns_isolated = true;
    }
    // When unprivileged userns is restricted (EPERM/EINVAL/ENOSPC), network
    // isolation falls back to Landlock ABI v4 TCP rules; with neither
    // available ApplyLandlockPreExec fails closed with EOPNOTSUPP.
  }

  return ApplyLandlockPreExec(spec, netns_isolated);
}

std::string_view SandboxBaseDir(const LinuxSandboxSpec& spec) noexcept {
  if (!spec.workspace_root.empty()) {
    return spec.workspace_root;
  }
  if (!spec.readable_paths.empty()) {
    return spec.readable_paths.front();
  }
  return {};
}

LinuxSandboxSpec BuildEffectiveLinuxSandboxSpec(
    const LinuxSandboxSpec& configured, EffectiveSandboxOptions options) {
  LinuxSandboxSpec spec = configured;
  if (spec.workspace_root.empty() && spec.readable_paths.empty() &&
      !options.fallback_workspace_root.empty()) {
    spec.workspace_root = std::string{options.fallback_workspace_root};
  }
  if (options.allow_network_override.has_value()) {
    spec.allow_network = *options.allow_network_override;
  }
  if (!options.extra_writable_dir.empty()) {
    spec.writable_paths.emplace_back(options.extra_writable_dir);
  }
  if (!spec.workspace_root.empty()) {
    AppendWorkspaceProtectedPaths(spec.workspace_root,
                                  /*include_standard_workspace_roots=*/false,
                                  spec.protected_paths);
    if (!options.fallback_workspace_root.empty() &&
        options.fallback_workspace_root != spec.workspace_root) {
      AppendWorkspaceProtectedPaths(options.fallback_workspace_root,
                                    /*include_standard_workspace_roots=*/true,
                                    spec.protected_paths);
    }
  } else if (!options.fallback_workspace_root.empty()) {
    AppendWorkspaceProtectedPaths(options.fallback_workspace_root,
                                  /*include_standard_workspace_roots=*/true,
                                  spec.protected_paths);
  }
  return spec;
}

Result<ResolvedSandboxPath> ResolveSandboxPathDetailed(
    std::string_view raw_path, std::string_view workspace_root) {
  if (raw_path.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "Sandbox path contains an embedded NUL");
  }
  if (workspace_root.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "Workspace root contains an embedded NUL");
  }

  std::string cleaned = TrimAsciiWhitespace(NormalizeUnicodeSpaces(raw_path));
  if (cleaned.starts_with('@')) {
    cleaned.erase(0, 1);
    cleaned = TrimAsciiWhitespace(cleaned);
  }
  if (cleaned.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "Sandbox path must not be empty");
  }

  const std::string home_dir = ResolveHomeDir();
  const fs::path base_dir = ResolveBaseDir(workspace_root, home_dir);

  fs::path expanded = ExpandHomePrefix(cleaned, home_dir);
  if (expanded.is_relative()) {
    expanded = base_dir / expanded;
  }
  PIKE_ASSIGN_OR_RETURN(const CanonicalPathResult canon,
                        CanonicalizeWithSymlinks(expanded));
  return ResolvedSandboxPath{
      .path = canon.path.generic_string(),
      .traversed_dangling_symlink = canon.traversed_dangling_symlink,
  };
}

Result<std::string> ResolveSandboxPath(std::string_view raw_path,
                                       std::string_view workspace_root) {
  PIKE_ASSIGN_OR_RETURN(ResolvedSandboxPath resolved,
                        ResolveSandboxPathDetailed(raw_path, workspace_root));
  return std::move(resolved.path);
}

bool IsSandboxPathWithinRoot(std::string_view raw_path,
                             std::string_view root_path,
                             std::string_view workspace_root) {
  if (root_path.empty()) {
    return false;
  }
  const auto resolved_candidate = ResolveSandboxPath(raw_path, workspace_root);
  if (!resolved_candidate.has_value()) {
    return false;
  }
  const auto resolved_root = ResolveSandboxPath(root_path, workspace_root);
  if (!resolved_root.has_value()) {
    return false;
  }
  return IsSameOrSubpath(fs::path{*resolved_candidate},
                         fs::path{*resolved_root});
}

Status CheckProtectedPathWrite(const LinuxSandboxSpec& spec,
                               std::string_view candidate_path) {
  return CheckProtectedPathWriteWithBase(spec, candidate_path, {});
}

Status CheckSandboxPathAccess(const LinuxSandboxSpec& spec,
                              std::string_view raw_path, bool write_access) {
  const std::string_view base_dir = SandboxBaseDir(spec);
  PIKE_ASSIGN_OR_RETURN(const std::string resolved_str,
                        ResolveSandboxPath(raw_path, base_dir));
  const fs::path resolved_candidate{resolved_str};

  if (write_access) {
    PIKE_TRY(CheckProtectedPathWriteWithBase(spec, raw_path, base_dir));
    if (!spec.enabled) {
      return Ok();
    }
    if (MatchesWritableRoots(spec, resolved_candidate, base_dir)) {
      return Ok();
    }
    return Fail(
        ErrorCode::kPermissionDenied,
        "Sandbox denies write access outside allowed writable paths: '" +
            resolved_str + "'");
  }

  if (!spec.enabled) {
    return Ok();
  }

  if (MatchesWritableRoots(spec, resolved_candidate, base_dir)) {
    return Ok();
  }
  for (const std::string& readable : spec.readable_paths) {
    if (readable.empty()) {
      continue;
    }
    auto root_res = ResolveSandboxPath(readable, base_dir);
    if (root_res.has_value() &&
        IsSameOrSubpath(resolved_candidate, fs::path{*root_res})) {
      return Ok();
    }
  }
  return Fail(ErrorCode::kPermissionDenied,
              "Sandbox denies read access outside allowed readable paths: '" +
                  resolved_str + "'");
}

Result<std::string> AuthorizeSandboxWritePath(const LinuxSandboxSpec& spec,
                                              std::string_view raw_path,
                                              std::string_view base_dir) {
  const std::string_view effective_base =
      !base_dir.empty() ? base_dir : SandboxBaseDir(spec);
  PIKE_ASSIGN_OR_RETURN(ResolvedSandboxPath resolved,
                        ResolveSandboxPathDetailed(raw_path, effective_base));
  PIKE_TRY(CheckProtectedPathWriteWithBase(spec, raw_path, effective_base));
  if (spec.enabled &&
      !MatchesWritableRoots(spec, fs::path{resolved.path}, effective_base)) {
    return Fail(
        ErrorCode::kPermissionDenied,
        "Sandbox denies write access outside allowed writable paths: '" +
            resolved.path + "'");
  }
  if (resolved.traversed_dangling_symlink) {
    return Fail(ErrorCode::kInvalidArgument,
                "path '" + std::string{raw_path} +
                    "' contains a dangling or unresolvable symlink");
  }
  return std::move(resolved.path);
}

}  // namespace pike
