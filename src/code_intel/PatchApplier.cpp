#include "pike/code_intel/PatchApplier.hpp"

#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::code_intel {
namespace {

namespace fs = std::filesystem;

enum class PatchOpKind : std::uint8_t {
  kAdd = 0,
  kUpdate,
  kDelete,
};

struct PatchHunk {
  std::vector<char> prefixes{};  // ' ', '-', '+'
  std::vector<std::string> lines{};
};

struct PatchFileOp {
  PatchOpKind kind{PatchOpKind::kUpdate};
  std::string path{};
  std::optional<std::string> move_to{};
  std::vector<std::string> added_lines{};
  std::vector<PatchHunk> hunks{};
};

std::vector<std::string> SplitPatchLines(std::string_view text,
                                         bool* had_trailing_newline = nullptr) {
  if (had_trailing_newline != nullptr) {
    *had_trailing_newline = !text.empty() && text.back() == '\n';
  }
  std::vector<std::string> out;
  if (text.empty()) {
    return out;
  }
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) {
      std::string_view tail = text.substr(pos);
      if (!tail.empty() && tail.back() == '\r') {
        tail.remove_suffix(1);
      }
      out.emplace_back(tail);
      break;
    }
    std::string_view line = text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    out.emplace_back(line);
    pos = nl + 1;
  }
  return out;
}

std::string TrimPathHeader(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  return std::string{s};
}

constexpr std::string_view kBeginMarker = "*** Begin Patch";
constexpr std::string_view kEndMarker = "*** End Patch";
constexpr std::string_view kAddPrefix = "*** Add File:";
constexpr std::string_view kUpdatePrefix = "*** Update File:";
constexpr std::string_view kDeletePrefix = "*** Delete File:";
constexpr std::string_view kMovePrefix = "*** Move to:";
constexpr std::string_view kEndOfFileMarker = "*** End of File";

bool IsSectionHeader(std::string_view line) noexcept {
  return line == kEndMarker || line.starts_with(kAddPrefix) ||
         line.starts_with(kUpdatePrefix) || line.starts_with(kDeletePrefix);
}

Result<PatchFileOp> ParseAddFileOp(const std::vector<std::string>& lines,
                                   std::size_t& idx) {
  PatchFileOp op{};
  op.kind = PatchOpKind::kAdd;
  op.path =
      TrimPathHeader(std::string_view{lines[idx]}.substr(kAddPrefix.size()));
  if (op.path.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "Empty path in '*** Add File:'");
  }
  ++idx;
  while (idx < lines.size() && !IsSectionHeader(lines[idx])) {
    const std::string& body_line = lines[idx];
    if (body_line == kEndOfFileMarker) {
      ++idx;
      continue;
    }
    if (!body_line.starts_with('+')) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Add File lines for '" + op.path + "' must start with '+'");
    }
    op.added_lines.push_back(body_line.substr(1));
    ++idx;
  }
  return op;
}

Result<PatchFileOp> ParseUpdateFileOp(const std::vector<std::string>& lines,
                                      std::size_t& idx) {
  PatchFileOp op{};
  op.kind = PatchOpKind::kUpdate;
  op.path =
      TrimPathHeader(std::string_view{lines[idx]}.substr(kUpdatePrefix.size()));
  if (op.path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Empty path in '*** Update File:'");
  }
  ++idx;
  if (idx < lines.size() && lines[idx].starts_with(kMovePrefix)) {
    const std::string dest =
        TrimPathHeader(std::string_view{lines[idx]}.substr(kMovePrefix.size()));
    if (dest.empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Empty destination in '*** Move to:'");
    }
    op.move_to = dest;
    ++idx;
  }

  PatchHunk current_hunk{};
  bool in_hunk = false;
  while (idx < lines.size() && !IsSectionHeader(lines[idx])) {
    const std::string& hline = lines[idx];
    if (hline == kEndOfFileMarker) {
      ++idx;
      continue;
    }
    if (hline.starts_with("@@")) {
      if (in_hunk && !current_hunk.prefixes.empty()) {
        op.hunks.push_back(std::move(current_hunk));
        current_hunk = PatchHunk{};
      }
      in_hunk = true;
      ++idx;
      continue;
    }
    in_hunk = true;
    if (hline.empty()) {
      current_hunk.prefixes.push_back(' ');
      current_hunk.lines.emplace_back();
    } else {
      const char pfx = hline.front();
      if (pfx != ' ' && pfx != '-' && pfx != '+') {
        return Fail(
            ErrorCode::kInvalidArgument,
            "Invalid hunk line prefix in '" + op.path + "': '" + hline + "'");
      }
      current_hunk.prefixes.push_back(pfx);
      current_hunk.lines.push_back(hline.substr(1));
    }
    ++idx;
  }
  if (in_hunk && !current_hunk.prefixes.empty()) {
    op.hunks.push_back(std::move(current_hunk));
  }
  if (op.hunks.empty() && !op.move_to.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Update File '" + op.path + "' contains no hunks");
  }
  return op;
}

Result<std::vector<PatchFileOp>> ParsePatch(std::string_view patch_text) {
  const auto lines = SplitPatchLines(patch_text);
  std::size_t idx = 0;
  while (idx < lines.size() && lines[idx].empty()) {
    ++idx;
  }
  if (idx >= lines.size() || lines[idx] != kBeginMarker) {
    return Fail(ErrorCode::kInvalidArgument,
                "Patch must start with '*** Begin Patch'");
  }
  ++idx;

  std::vector<PatchFileOp> ops;
  bool found_end = false;

  while (idx < lines.size()) {
    const std::string& line = lines[idx];
    if (line == kEndMarker) {
      found_end = true;
      break;
    }
    if (line.empty()) {
      ++idx;
      continue;
    }
    if (line.starts_with(kAddPrefix)) {
      PIKE_ASSIGN_OR_RETURN(PatchFileOp op, ParseAddFileOp(lines, idx));
      ops.push_back(std::move(op));
      continue;
    }
    if (line.starts_with(kDeletePrefix)) {
      PatchFileOp op{};
      op.kind = PatchOpKind::kDelete;
      op.path =
          TrimPathHeader(std::string_view{line}.substr(kDeletePrefix.size()));
      if (op.path.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "Empty path in '*** Delete File:'");
      }
      ++idx;
      ops.push_back(std::move(op));
      continue;
    }
    if (line.starts_with(kUpdatePrefix)) {
      PIKE_ASSIGN_OR_RETURN(PatchFileOp op, ParseUpdateFileOp(lines, idx));
      ops.push_back(std::move(op));
      continue;
    }
    return Fail(ErrorCode::kInvalidArgument,
                "Unexpected line in patch: '" + line + "'");
  }

  if (!found_end) {
    return Fail(ErrorCode::kInvalidArgument,
                "Patch is missing '*** End Patch'");
  }
  if (ops.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "Patch contains no file operations");
  }
  return ops;
}

std::string TrimRightWs(std::string_view s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  return std::string{s};
}

std::string NormalizeWs(std::string_view s) {
  std::string out;
  bool in_ws = true;
  for (const char ch : s) {
    if (ch == ' ' || ch == '\t') {
      if (!in_ws) {
        out.push_back(' ');
        in_ws = true;
      }
    } else {
      out.push_back(ch);
      in_ws = false;
    }
  }
  if (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

enum class MatchMode : std::uint8_t {
  kExact = 0,
  kRightTrimmed,
  kWhitespaceNormalized,
};

bool LinesMatch(std::string_view a, std::string_view b, MatchMode mode) {
  switch (mode) {
    case MatchMode::kExact:
      return a == b;
    case MatchMode::kRightTrimmed:
      return TrimRightWs(a) == TrimRightWs(b);
    case MatchMode::kWhitespaceNormalized:
      return NormalizeWs(a) == NormalizeWs(b);
  }
  return false;
}

std::optional<std::size_t> FindSequence(
    const std::vector<std::string>& haystack,
    const std::vector<std::string>& needle, std::size_t start_pos,
    MatchMode mode) {
  if (needle.empty()) {
    return std::min(start_pos, haystack.size());
  }
  if (needle.size() > haystack.size()) {
    return std::nullopt;
  }
  const std::size_t max_pos = haystack.size() - needle.size();
  for (std::size_t pass = 0; pass < 2; ++pass) {
    const std::size_t begin = pass == 0 ? std::min(start_pos, max_pos + 1) : 0;
    const std::size_t end =
        pass == 0 ? (max_pos + 1) : std::min(start_pos, max_pos + 1);
    for (std::size_t pos = begin; pos < end; ++pos) {
      bool all_match = true;
      for (std::size_t k = 0; k < needle.size(); ++k) {
        if (!LinesMatch(haystack[pos + k], needle[k], mode)) {
          all_match = false;
          break;
        }
      }
      if (all_match) {
        return pos;
      }
    }
  }
  return std::nullopt;
}

Result<std::string> ApplyHunksToContent(std::string_view original,
                                        const std::string& display_path,
                                        const std::vector<PatchHunk>& hunks) {
  bool trailing_nl = true;
  std::vector<std::string> file_lines = SplitPatchLines(original, &trailing_nl);
  if (original.empty()) {
    trailing_nl = true;
  }

  std::size_t cursor = 0;
  for (std::size_t h_idx = 0; h_idx < hunks.size(); ++h_idx) {
    const PatchHunk& hunk = hunks[h_idx];
    std::vector<std::string> old_seq;
    std::vector<std::string> new_seq;
    for (std::size_t i = 0; i < hunk.prefixes.size(); ++i) {
      const char pfx = hunk.prefixes[i];
      if (pfx == ' ' || pfx == '-') {
        old_seq.push_back(hunk.lines[i]);
      }
      if (pfx == ' ' || pfx == '+') {
        new_seq.push_back(hunk.lines[i]);
      }
    }

    std::optional<std::size_t> found =
        FindSequence(file_lines, old_seq, cursor, MatchMode::kExact);
    if (!found.has_value()) {
      found =
          FindSequence(file_lines, old_seq, cursor, MatchMode::kRightTrimmed);
    }
    if (!found.has_value()) {
      found = FindSequence(file_lines, old_seq, cursor,
                           MatchMode::kWhitespaceNormalized);
    }
    if (!found.has_value()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "Failed to match hunk #" + std::to_string(h_idx + 1) +
                      " in '" + display_path + "'");
    }

    const auto erase_begin =
        file_lines.begin() + static_cast<std::ptrdiff_t>(*found);
    const auto erase_end =
        erase_begin + static_cast<std::ptrdiff_t>(old_seq.size());
    auto insert_pos = file_lines.erase(erase_begin, erase_end);
    file_lines.insert(insert_pos, new_seq.begin(), new_seq.end());
    cursor = *found + new_seq.size();
  }

  std::string rendered;
  for (std::size_t i = 0; i < file_lines.size(); ++i) {
    rendered.append(file_lines[i]);
    if (i + 1 < file_lines.size() || trailing_nl) {
      rendered.push_back('\n');
    }
  }
  return rendered;
}

struct FileInode {
  dev_t dev{0};
  ino_t ino{0};
  mode_t mode{0644};
};

Result<std::pair<std::string, FileInode>> ReadRegularFileSafe(
    const fs::path& path) {
  struct stat lst{};
  if (::lstat(path.c_str(), &lst) != 0) {
    const int err = errno;
    return Fail(err == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                "Cannot stat '" + path.string() + "': " + std::strerror(err));
  }
  if (!S_ISREG(lst.st_mode)) {
    return Fail(ErrorCode::kInvalidArgument,
                "Refusing to patch non-regular file or symlink '" +
                    path.string() + "'");
  }
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError,
                "Cannot open '" + path.string() + "': " + std::strerror(err));
  }
  struct stat fst{};
  if (::fstat(fd, &fst) != 0 || fst.st_dev != lst.st_dev ||
      fst.st_ino != lst.st_ino || !S_ISREG(fst.st_mode)) {
    ::close(fd);
    return Fail(ErrorCode::kIoError,
                "File changed inode while opening '" + path.string() + "'");
  }
  std::string content;
  char buf[8192];
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      content.append(buf, static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    const int err = errno;
    ::close(fd);
    return Fail(ErrorCode::kIoError, "Read failed on '" + path.string() +
                                         "': " + std::strerror(err));
  }
  ::close(fd);
  return std::make_pair(
      std::move(content),
      FileInode{.dev = fst.st_dev, .ino = fst.st_ino, .mode = fst.st_mode});
}

Status WriteFileAtomic(const fs::path& dest, std::string_view content,
                       mode_t mode, std::optional<FileInode> expected_inode) {
  std::error_code ec;
  const fs::path parent =
      dest.has_parent_path() ? dest.parent_path() : fs::path{"."};
  if (!parent.empty()) {
    (void)fs::create_directories(parent, ec);
    if (ec) {
      return Fail(ErrorCode::kIoError, "Failed to create parent directory '" +
                                           parent.string() +
                                           "': " + ec.message());
    }
  }

  std::string tmp_template =
      (parent / (".pike-tmp-" + dest.filename().string() + ".XXXXXX")).string();
  const int fd = ::mkostemp(tmp_template.data(), O_CLOEXEC);
  if (fd < 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, "Failed to create temp file '" +
                                         tmp_template +
                                         "': " + std::strerror(err));
  }
  const fs::path tmp{tmp_template};
  if (::fchmod(fd, mode & 07777) != 0) {
    const int err = errno;
    ::close(fd);
    (void)fs::remove(tmp, ec);
    return Fail(ErrorCode::kIoError, "Failed to set mode on '" + tmp.string() +
                                         "': " + std::strerror(err));
  }

  std::size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd, content.data() + written, content.size() - written);
    if (n > 0) {
      written += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    const int err = errno;
    ::close(fd);
    (void)fs::remove(tmp, ec);
    return Fail(ErrorCode::kIoError, "Write failed on '" + tmp.string() +
                                         "': " + std::strerror(err));
  }

  if (::fsync(fd) != 0 && errno != EINVAL && errno != EROFS) {
    const int err = errno;
    ::close(fd);
    (void)fs::remove(tmp, ec);
    return Fail(ErrorCode::kIoError, "fsync failed on '" + tmp.string() +
                                         "': " + std::strerror(err));
  }
  if (::close(fd) != 0) {
    const int err = errno;
    (void)fs::remove(tmp, ec);
    return Fail(ErrorCode::kIoError, "close failed on '" + tmp.string() +
                                         "': " + std::strerror(err));
  }

  struct stat cur{};
  if (expected_inode.has_value()) {
    if (::lstat(dest.c_str(), &cur) != 0 || !S_ISREG(cur.st_mode) ||
        cur.st_dev != expected_inode->dev ||
        cur.st_ino != expected_inode->ino) {
      (void)fs::remove(tmp, ec);
      return Fail(ErrorCode::kIoError,
                  "Concurrent modification detected before writing '" +
                      dest.string() + "'");
    }
  } else if (::lstat(dest.c_str(), &cur) == 0 && !S_ISREG(cur.st_mode)) {
    (void)fs::remove(tmp, ec);
    return Fail(
        ErrorCode::kInvalidArgument,
        "Refusing to overwrite non-regular file '" + dest.string() + "'");
  }

  fs::rename(tmp, dest, ec);
  if (ec) {
    std::error_code rm_ec;
    (void)fs::remove(tmp, rm_ec);
    return Fail(ErrorCode::kIoError, "Atomic rename failed to '" +
                                         dest.string() + "': " + ec.message());
  }
  return Ok();
}

std::string ResolveHomeDir() {
  if (const char* home = std::getenv("HOME");
      home != nullptr && home[0] != '\0') {
    return std::string{home};
  }
  if (struct passwd* pw = ::getpwuid(::getuid());
      pw != nullptr && pw->pw_dir != nullptr) {
    return std::string{pw->pw_dir};
  }
  return {};
}

std::string ParentString(std::string_view abs_path) {
  if (abs_path.empty() || abs_path == "/") {
    return "/";
  }
  const std::size_t slash = abs_path.find_last_of('/');
  if (slash == std::string_view::npos || slash == 0) {
    return "/";
  }
  return std::string{abs_path.substr(0, slash)};
}

std::string JoinComponent(std::string_view base, std::string_view comp) {
  if (base == "/") {
    return "/" + std::string{comp};
  }
  return std::string{base} + "/" + std::string{comp};
}

// Strips optional leading '@', expands '~', and resolves symlinks on every
// existing ancestor via realpath() so workspace symlinks escaping outside
// workspace_root are caught.
Result<fs::path> ResolvePatchPath(std::string_view raw,
                                  const std::string& workspace_root) {
  if (!raw.empty() && raw.front() == '@') {
    raw.remove_prefix(1);
  }
  if (raw.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "Patch target path is empty");
  }
  if (raw.find('\0') != std::string_view::npos) {
    return Fail(ErrorCode::kInvalidArgument,
                "Patch target path contains an embedded NUL");
  }

  std::string expanded{raw};
  if (expanded == "~" || expanded.starts_with("~/")) {
    const std::string home = ResolveHomeDir();
    if (!home.empty()) {
      expanded = home + expanded.substr(1);
    }
  }

  std::string current = "/";
  if (!expanded.starts_with('/')) {
    std::error_code ec;
    const std::string base = !workspace_root.empty()
                                 ? workspace_root
                                 : fs::current_path(ec).string();
    char resolved_base[PATH_MAX];
    if (!base.empty() && ::realpath(base.c_str(), resolved_base) != nullptr) {
      current = resolved_base;
    } else if (!base.empty()) {
      current = fs::path{base}.lexically_normal().string();
    }
  }

  std::string_view rest = expanded;
  if (expanded.starts_with('/')) {
    const std::size_t first = expanded.find_first_not_of('/');
    rest = first == std::string::npos
               ? std::string_view{}
               : std::string_view{expanded}.substr(first);
  }

  std::vector<std::string> pending;
  bool missing = false;
  std::size_t pos = 0;
  while (pos <= rest.size()) {
    const std::size_t slash = rest.find('/', pos);
    const std::size_t end =
        slash == std::string_view::npos ? rest.size() : slash;
    const std::string_view comp = rest.substr(pos, end - pos);
    pos = slash == std::string_view::npos ? rest.size() + 1 : slash + 1;

    if (comp.empty() || comp == ".") {
      continue;
    }
    if (comp == "..") {
      if (!pending.empty()) {
        pending.pop_back();
        if (pending.empty()) {
          missing = false;
        }
      } else {
        current = ParentString(current);
      }
      continue;
    }
    if (missing) {
      pending.emplace_back(comp);
      continue;
    }

    const std::string next = JoinComponent(current, comp);
    struct stat st{};
    if (::lstat(next.c_str(), &st) == 0) {
      if (S_ISLNK(st.st_mode)) {
        char resolved[PATH_MAX];
        if (::realpath(next.c_str(), resolved) == nullptr) {
          return Fail(ErrorCode::kInvalidArgument,
                      "Patch path '" + std::string{raw} +
                          "' traverses a dangling or unresolvable symlink");
        }
        current = resolved;
      } else {
        char resolved[PATH_MAX];
        current = (::realpath(next.c_str(), resolved) != nullptr)
                      ? std::string{resolved}
                      : next;
      }
      continue;
    }
    if (errno == ENOENT) {
      missing = true;
      pending.emplace_back(comp);
      continue;
    }
    return Fail(ErrorCode::kInvalidArgument, "Cannot resolve patch path '" +
                                                 std::string{raw} +
                                                 "': " + std::strerror(errno));
  }

  for (const std::string& comp : pending) {
    current = JoinComponent(current, comp);
  }
  return fs::path{current};
}

std::string ReadSmallTrimmedFile(const fs::path& p) {
  std::FILE* fp = std::fopen(p.c_str(), "rb");
  if (fp == nullptr) {
    return {};
  }
  char buf[4096];
  const std::size_t n = std::fread(buf, 1, sizeof(buf), fp);
  std::fclose(fp);
  std::string_view sv{buf, n};
  const std::size_t nl = sv.find('\n');
  if (nl != std::string_view::npos) {
    sv = sv.substr(0, nl);
  }
  while (!sv.empty() &&
         (sv.back() == '\r' || sv.back() == ' ' || sv.back() == '\t')) {
    sv.remove_suffix(1);
  }
  return std::string{sv};
}

void AugmentWorktreeGitProtectedPaths(const std::string& workspace_root,
                                      LinuxSandboxSpec& spec) {
  if (workspace_root.empty()) {
    return;
  }
  std::error_code ec;
  const fs::path dot_git = fs::path{workspace_root} / ".git";
  if (!fs::is_regular_file(dot_git, ec) || ec) {
    return;
  }
  spec.protected_paths.push_back(dot_git.string());

  const std::string line = ReadSmallTrimmedFile(dot_git);
  if (!line.starts_with("gitdir:")) {
    return;
  }
  std::string_view raw_gitdir = std::string_view{line}.substr(7);
  while (!raw_gitdir.empty() &&
         (raw_gitdir.front() == ' ' || raw_gitdir.front() == '\t')) {
    raw_gitdir.remove_prefix(1);
  }
  if (raw_gitdir.empty()) {
    return;
  }

  fs::path gitdir_path{raw_gitdir};
  if (gitdir_path.is_relative()) {
    gitdir_path = fs::path{workspace_root} / gitdir_path;
  }
  fs::path canon_gitdir = fs::weakly_canonical(gitdir_path, ec);
  if (ec || canon_gitdir.empty()) {
    canon_gitdir = gitdir_path.lexically_normal();
  }
  spec.protected_paths.push_back((canon_gitdir / "hooks").string());
  spec.protected_paths.push_back((canon_gitdir / "config").string());

  const std::string commondir_raw =
      ReadSmallTrimmedFile(canon_gitdir / "commondir");
  if (!commondir_raw.empty()) {
    fs::path common_path{commondir_raw};
    if (common_path.is_relative()) {
      common_path = canon_gitdir / common_path;
    }
    fs::path canon_common = fs::weakly_canonical(common_path, ec);
    if (ec || canon_common.empty()) {
      canon_common = common_path.lexically_normal();
    }
    spec.protected_paths.push_back((canon_common / "hooks").string());
    spec.protected_paths.push_back((canon_common / "config").string());
  } else if (canon_gitdir.parent_path().filename() == "worktrees") {
    const fs::path parent_git = canon_gitdir.parent_path().parent_path();
    spec.protected_paths.push_back((parent_git / "hooks").string());
    spec.protected_paths.push_back((parent_git / "config").string());
  }
}

bool IsSameOrWithinRoot(std::string_view candidate, std::string_view root) {
  while (candidate.size() > 1 && candidate.back() == '/') {
    candidate.remove_suffix(1);
  }
  while (root.size() > 1 && root.back() == '/') {
    root.remove_suffix(1);
  }
  if (root.empty() || root == ".") {
    return false;
  }
  if (candidate == root) {
    return true;
  }
  if (root == "/") {
    return candidate.starts_with('/');
  }
  return candidate.size() > root.size() && candidate.starts_with(root) &&
         candidate[root.size()] == '/';
}

Status CheckSandboxWritableTarget(const LinuxSandboxSpec& spec,
                                  const std::string& workspace_root,
                                  const fs::path& resolved_target,
                                  std::string_view display_path) {
  if (!spec.enabled) {
    return Ok();
  }
  std::vector<std::string> allowed_roots;
  if (!spec.workspace_root.empty()) {
    if (auto r = ResolvePatchPath(spec.workspace_root, workspace_root);
        r.has_value()) {
      allowed_roots.push_back(r->string());
    }
  } else if (spec.readable_paths.empty() && !workspace_root.empty()) {
    if (auto r = ResolvePatchPath(workspace_root, workspace_root);
        r.has_value()) {
      allowed_roots.push_back(r->string());
    }
  }
  for (const std::string& wp : spec.writable_paths) {
    if (wp.empty()) {
      continue;
    }
    if (auto r = ResolvePatchPath(wp, workspace_root); r.has_value()) {
      allowed_roots.push_back(r->string());
    }
  }

  const std::string cand = resolved_target.string();
  for (const std::string& root : allowed_roots) {
    if (IsSameOrWithinRoot(cand, root)) {
      return Ok();
    }
  }
  return Fail(ErrorCode::kPermissionDenied,
              "Sandbox denied patch mutation outside writable roots: '" +
                  std::string{display_path} + "'");
}

}  // namespace

Result<std::vector<std::string>> PatchApplier::ExtractTargetPaths(
    std::string_view patch_text) {
  PIKE_ASSIGN_OR_RETURN(const auto ops, ParsePatch(patch_text));
  std::vector<std::string> paths;
  for (const PatchFileOp& op : ops) {
    paths.push_back(op.path);
    if (op.move_to.has_value()) {
      paths.push_back(*op.move_to);
    }
  }
  return paths;
}

Result<PatchApplyResult> PatchApplier::Apply(
    std::string_view patch_text, const std::string& workspace_root,
    const LinuxSandboxSpec& sandbox_spec) {
  PIKE_ASSIGN_OR_RETURN(const auto ops, ParsePatch(patch_text));

  LinuxSandboxSpec effective_spec = sandbox_spec;
  if (effective_spec.workspace_root.empty() &&
      effective_spec.readable_paths.empty()) {
    effective_spec.workspace_root = workspace_root;
  }
  AugmentWorktreeGitProtectedPaths(workspace_root, effective_spec);

  struct StagedWrite {
    fs::path dest{};
    std::string content{};
    mode_t mode{0644};
    std::optional<FileInode> expected_inode{};
    std::optional<fs::path> unlink_old_source{};
  };
  struct StagedDelete {
    fs::path target{};
    FileInode expected_inode{};
  };

  std::vector<StagedWrite> staged_writes;
  std::vector<StagedDelete> staged_deletes;
  PatchApplyResult result{};

  // Phase 1: Validate all paths, sandbox confinement, protected roots, inodes,
  // and hunks strictly in memory.
  for (const PatchFileOp& op : ops) {
    PIKE_ASSIGN_OR_RETURN(const fs::path src_abs,
                          ResolvePatchPath(op.path, workspace_root));
    PIKE_TRY(CheckProtectedPathWrite(effective_spec, src_abs.string()));
    PIKE_TRY(CheckSandboxWritableTarget(sandbox_spec, workspace_root, src_abs,
                                        op.path));
    struct stat st{};

    if (op.kind == PatchOpKind::kAdd) {
      if (::lstat(src_abs.c_str(), &st) == 0) {
        return Fail(ErrorCode::kInvalidArgument,
                    "Add File target already exists: '" + op.path + "'");
      }
      std::string content;
      for (const std::string& line : op.added_lines) {
        content.append(line);
        content.push_back('\n');
      }
      staged_writes.push_back(StagedWrite{
          .dest = src_abs,
          .content = std::move(content),
          .mode = 0644,
      });
      result.added_files.push_back(op.path);
      result.touched_paths.push_back(src_abs.string());
      continue;
    }

    if (op.kind == PatchOpKind::kDelete) {
      PIKE_ASSIGN_OR_RETURN(auto read_pair, ReadRegularFileSafe(src_abs));
      staged_deletes.push_back(StagedDelete{
          .target = src_abs,
          .expected_inode = read_pair.second,
      });
      result.deleted_files.push_back(op.path);
      continue;
    }

    PIKE_ASSIGN_OR_RETURN(auto read_pair, ReadRegularFileSafe(src_abs));
    PIKE_ASSIGN_OR_RETURN(
        std::string updated_content,
        ApplyHunksToContent(read_pair.first, op.path, op.hunks));

    if (op.move_to.has_value()) {
      PIKE_ASSIGN_OR_RETURN(const fs::path dst_abs,
                            ResolvePatchPath(*op.move_to, workspace_root));
      PIKE_TRY(CheckProtectedPathWrite(effective_spec, dst_abs.string()));
      PIKE_TRY(CheckSandboxWritableTarget(sandbox_spec, workspace_root, dst_abs,
                                          *op.move_to));
      const bool same_path = (dst_abs == src_abs);
      if (!same_path && ::lstat(dst_abs.c_str(), &st) == 0 &&
          !S_ISREG(st.st_mode)) {
        return Fail(
            ErrorCode::kInvalidArgument,
            "Move destination is not a regular file: '" + *op.move_to + "'");
      }
      staged_writes.push_back(StagedWrite{
          .dest = dst_abs,
          .content = std::move(updated_content),
          .mode = read_pair.second.mode,
          .expected_inode = same_path
                                ? std::optional<FileInode>{read_pair.second}
                                : std::nullopt,
          .unlink_old_source =
              same_path ? std::nullopt : std::optional<fs::path>{src_abs},
      });
      result.modified_files.push_back(op.path + " -> " + *op.move_to);
      result.touched_paths.push_back(dst_abs.string());
    } else {
      staged_writes.push_back(StagedWrite{
          .dest = src_abs,
          .content = std::move(updated_content),
          .mode = read_pair.second.mode,
          .expected_inode = read_pair.second,
      });
      result.modified_files.push_back(op.path);
      result.touched_paths.push_back(src_abs.string());
    }
  }

  // Phase 2: Commit staged writes and deletes atomically.
  for (const StagedWrite& w : staged_writes) {
    PIKE_TRY(WriteFileAtomic(w.dest, w.content, w.mode, w.expected_inode));
    if (w.unlink_old_source.has_value()) {
      std::error_code ec;
      (void)fs::remove(*w.unlink_old_source, ec);
    }
  }
  for (const StagedDelete& d : staged_deletes) {
    struct stat cur{};
    if (::lstat(d.target.c_str(), &cur) == 0 &&
        cur.st_dev == d.expected_inode.dev &&
        cur.st_ino == d.expected_inode.ino) {
      std::error_code ec;
      (void)fs::remove(d.target, ec);
    }
  }

  result.summary = "Success. Updated patch targets:\n";
  for (const std::string& p : result.added_files) {
    result.summary += "A " + p + "\n";
  }
  for (const std::string& p : result.modified_files) {
    result.summary += "M " + p + "\n";
  }
  for (const std::string& p : result.deleted_files) {
    result.summary += "D " + p + "\n";
  }
  return result;
}

}  // namespace pike::code_intel
