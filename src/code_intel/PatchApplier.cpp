#include "pike/code_intel/PatchApplier.hpp"

#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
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
  pike::UniqueFd fd{::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
  if (!fd) {
    const int err = errno;
    return Fail(ErrorCode::kIoError,
                "Cannot open '" + path.string() + "': " + std::strerror(err));
  }
  struct stat fst{};
  if (::fstat(fd.Get(), &fst) != 0 || fst.st_dev != lst.st_dev ||
      fst.st_ino != lst.st_ino || !S_ISREG(fst.st_mode)) {
    return Fail(ErrorCode::kIoError,
                "File changed inode while opening '" + path.string() + "'");
  }
  std::string content;
  std::array<char, 8192> buf{};
  for (;;) {
    const ssize_t n = ::read(fd.Get(), buf.data(), buf.size());
    if (n > 0) {
      content.append(buf.data(), static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    const int err = errno;
    return Fail(ErrorCode::kIoError, "Read failed on '" + path.string() +
                                         "': " + std::strerror(err));
  }
  (void)fd.Close();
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
  pike::UniqueFd fd{::mkostemp(tmp_template.data(), O_CLOEXEC)};
  if (!fd) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, "Failed to create temp file '" +
                                         tmp_template +
                                         "': " + std::strerror(err));
  }
  const fs::path tmp{tmp_template};
  if (::fchmod(fd.Get(), mode & 07777) != 0) {
    const int err = errno;
    (void)fd.Close();
    (void)fs::remove(tmp, ec);
    return Fail(ErrorCode::kIoError, "Failed to set mode on '" + tmp.string() +
                                         "': " + std::strerror(err));
  }

  std::size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd.Get(), content.data() + written, content.size() - written);
    if (n > 0) {
      written += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    const int err = errno;
    (void)fd.Close();
    (void)fs::remove(tmp, ec);
    return Fail(ErrorCode::kIoError, "Write failed on '" + tmp.string() +
                                         "': " + std::strerror(err));
  }

  if (::fsync(fd.Get()) != 0 && errno != EINVAL && errno != EROFS) {
    const int err = errno;
    (void)fd.Close();
    (void)fs::remove(tmp, ec);
    return Fail(ErrorCode::kIoError, "fsync failed on '" + tmp.string() +
                                         "': " + std::strerror(err));
  }
  if (fd.Close() != 0) {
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

Result<fs::path> AuthorizePatchWriteTarget(const LinuxSandboxSpec& effective,
                                           std::string_view raw_path,
                                           std::string_view workspace_root) {
  PIKE_ASSIGN_OR_RETURN(
      const std::string resolved,
      AuthorizeSandboxWritePath(effective, raw_path, workspace_root));
  return fs::path{resolved};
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

  const LinuxSandboxSpec effective_spec = BuildEffectiveLinuxSandboxSpec(
      sandbox_spec,
      EffectiveSandboxOptions{.fallback_workspace_root = workspace_root});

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
    PIKE_ASSIGN_OR_RETURN(
        const fs::path src_abs,
        AuthorizePatchWriteTarget(effective_spec, op.path, workspace_root));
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
                            AuthorizePatchWriteTarget(
                                effective_spec, *op.move_to, workspace_root));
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
