#include "ToolWireSchemas.hpp"

#include "ExecutionPolicyInternal.hpp"
#include "ReadKernel.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/PathUtils.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/support/Utf8.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools::detail {
namespace {

using pike::kUtf8Bom;
using pike::ai::ToolEffect;
using pike::utf8::AppendCodepoint;
using pike::utf8::DecodeNext;

// ---- File I/O & Identity Guards --------------------------------------------

DeviceInode IdentityOf(const struct stat& st) noexcept {
  return DeviceInode{.device = st.st_dev, .inode = st.st_ino};
}

bool MatchesIdentity(const struct stat& st,
                     const DeviceInode& identity) noexcept {
  return st.st_dev == identity.device && st.st_ino == identity.inode;
}

pike::Error TargetChanged(std::string_view action, std::string_view path) {
  return pike::MakeError(
      pike::ErrorCode::kInvalidArgument,
      "cannot " + std::string{action} + " '" + std::string{path} +
          "': target changed after authorization (possible symlink swap)");
}

struct FileSnapshot {
  std::string data{};
  DeviceInode identity{};
};

pike::Result<FileSnapshot> ReadWholeFile(
    const std::string& path, std::size_t max_bytes,
    std::optional<DeviceInode> expected_identity) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + path + "': " + std::strerror(errno));
  }
  if (!S_ISREG(st.st_mode)) {
    return expected_identity.has_value()
               ? std::unexpected(TargetChanged("open", path))
               : pike::Fail(pike::ErrorCode::kInvalidArgument,
                            "cannot open '" + path + "': not a regular file");
  }
  if (expected_identity.has_value() &&
      !MatchesIdentity(st, *expected_identity)) {
    return std::unexpected(TargetChanged("open", path));
  }
  const int raw_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (raw_fd < 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + path + "': " + std::strerror(errno));
  }
  pike::UniqueFd fd{raw_fd};
  struct stat opened{};
  if (::fstat(fd.Get(), &opened) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(errno));
  }
  if (!S_ISREG(opened.st_mode)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot open '" + path + "': not a regular file");
  }
  if (!MatchesIdentity(opened, IdentityOf(st)) ||
      (expected_identity.has_value() &&
       !MatchesIdentity(opened, *expected_identity))) {
    return std::unexpected(TargetChanged("open", path));
  }
  if (const int flags = ::fcntl(fd.Get(), F_GETFL);
      flags >= 0 && (flags & O_NONBLOCK) != 0) {
    (void)::fcntl(fd.Get(), F_SETFL, flags & ~O_NONBLOCK);
  }

  std::string data;
  std::array<char, 16384> buffer{};
  for (;;) {
    const ssize_t n = ::read(fd.Get(), buffer.data(), buffer.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot read '" + path + "': " + std::strerror(errno));
    }
    if (n == 0) break;
    const std::size_t room = max_bytes - std::min(max_bytes, data.size());
    const std::size_t take = std::min(room, static_cast<std::size_t>(n));
    data.append(buffer.data(), take);
    if (take < static_cast<std::size_t>(n)) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        "file '" + path + "' exceeds the readable size limit");
    }
  }
  return FileSnapshot{.data = std::move(data), .identity = IdentityOf(opened)};
}

mode_t ReadProcessUmask() noexcept {
  const int raw_fd = ::open("/proc/self/status", O_RDONLY | O_CLOEXEC);
  if (raw_fd >= 0) {
    pike::UniqueFd fd{raw_fd};
    std::array<char, 4096> buf{};
    std::size_t total = 0;
    while (total < buf.size()) {
      const ssize_t n =
          ::read(fd.Get(), buf.data() + total, buf.size() - total);
      if (n < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (n == 0) break;
      total += static_cast<std::size_t>(n);
    }
    const std::string_view sv{buf.data(), total};
    constexpr std::string_view kPrefix = "Umask:";
    for (std::size_t pos = 0; pos < sv.size();) {
      const std::size_t nl = sv.find('\n', pos);
      const std::string_view line = nl == std::string_view::npos
                                        ? sv.substr(pos)
                                        : sv.substr(pos, nl - pos);
      if (line.starts_with(kPrefix)) {
        const std::string_view val =
            pike::TrimAscii(line.substr(kPrefix.size()));
        if (!val.empty()) {
          mode_t mask = 0;
          bool valid = true;
          for (const char ch : val) {
            if (ch < '0' || ch > '7') {
              valid = false;
              break;
            }
            mask = static_cast<mode_t>((mask << 3U) |
                                       static_cast<mode_t>(ch - '0'));
          }
          if (valid) return mask & 0777;
        }
        break;
      }
      if (nl == std::string_view::npos) break;
      pos = nl + 1;
    }
  }
  return mode_t{0022};
}

// Atomic replacement (`rename`) is the cancellation boundary (L3b Q70, L4
// Q127): every error returned before a successful `rename` leaves the target
// untouched and unlinks the staged temporary file (definitely no effect),
// while `Ok()` means `rename` succeeded (`took_effect`). Ordinary workspace
// writes keep process-crash consistency via temp + rename without a
// stable-media `fsync` (L3b Q68, L4 Q125, L6 Q77).
pike::Status WriteFileAtomicallyWithIdentity(
    const std::string& path, std::string_view content, mode_t default_mode,
    std::optional<DeviceInode> expected_identity,
    pike::CancelToken cancel_token) {
  if (cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }

  struct stat before{};
  bool found_regular = false;
  DeviceInode before_identity{};
  mode_t effective_mode = default_mode;

  if (::lstat(path.c_str(), &before) == 0) {
    if (!S_ISREG(before.st_mode)) {
      return expected_identity.has_value()
                 ? std::unexpected(TargetChanged("write", path))
                 : pike::Fail(
                       pike::ErrorCode::kInvalidArgument,
                       "cannot write '" + path + "': not a regular file");
    }
    found_regular = true;
    before_identity = IdentityOf(before);
    effective_mode = before.st_mode & 07777;
    if (expected_identity.has_value() &&
        !(before_identity == *expected_identity)) {
      return std::unexpected(TargetChanged("write", path));
    }
  } else if (errno != ENOENT) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(errno));
  }
  if (expected_identity.has_value() && !found_regular) {
    return std::unexpected(TargetChanged("write", path));
  }

  const std::string parent_dir = pike::DirectoryOfPath(path);
  const std::size_t slash = path.find_last_of('/');
  const std::string_view base_name =
      slash == std::string::npos ? std::string_view{path}
                                 : std::string_view{path}.substr(slash + 1U);
  std::string tmp_template =
      (parent_dir == "/" ? std::string{"/"} : (parent_dir + "/")) +
      ".pike-tmp-" + std::string{base_name} + ".XXXXXX";
  pike::UniqueFd tmp_fd{::mkostemp(tmp_template.data(), O_CLOEXEC)};
  if (!tmp_fd) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot create temporary file for '" + path +
                          "': " + std::strerror(errno));
  }
  struct UnlinkGuard {
    std::string p;
    bool armed{true};
    UnlinkGuard(std::string path_str, bool is_armed)
        : p(std::move(path_str)), armed(is_armed) {}
    UnlinkGuard(const UnlinkGuard&) = delete;
    UnlinkGuard& operator=(const UnlinkGuard&) = delete;
    UnlinkGuard(UnlinkGuard&&) = delete;
    UnlinkGuard& operator=(UnlinkGuard&&) = delete;
    ~UnlinkGuard() noexcept {
      if (armed && !p.empty()) (void)::unlink(p.c_str());
    }
  } cleanup{tmp_template, true};

  mode_t target_mode = effective_mode;
  if (!found_regular) {
    target_mode = default_mode & ~ReadProcessUmask();
  }
  if (::fchmod(tmp_fd.Get(), target_mode) != 0) {
    const int saved = errno;
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot set permissions on temporary file for '" + path +
                          "': " + std::strerror(saved))
        .WithSysOrHttpCode(saved);
  }
  if (pike::Status written =
          pike::WriteAllFd(tmp_fd.Get(), content, "'" + path + "'");
      !written.has_value()) {
    return std::unexpected(std::move(written.error()));
  }
  if (tmp_fd.Close() != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot close '" + path + "': " + std::strerror(errno));
  }

  struct stat pre_rename{};
  if (::lstat(path.c_str(), &pre_rename) == 0) {
    if (!found_regular) {
      if (!S_ISREG(pre_rename.st_mode) && !S_ISLNK(pre_rename.st_mode)) {
        return pike::Fail(pike::ErrorCode::kInvalidArgument,
                          "cannot write '" + path + "': not a regular file");
      }
      return std::unexpected(TargetChanged("write", path));
    }
    if (!S_ISREG(pre_rename.st_mode) ||
        !MatchesIdentity(pre_rename, before_identity)) {
      return std::unexpected(TargetChanged("write", path));
    }
  } else if (errno != ENOENT || found_regular) {
    return found_regular ? std::unexpected(TargetChanged("write", path))
                         : pike::Fail(pike::ErrorCode::kIoError,
                                      "cannot stat '" + path +
                                          "': " + std::strerror(errno));
  }

  // Recheck cancellation immediately before the atomic replacement boundary.
  if (cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }

  if (::rename(tmp_template.c_str(), path.c_str()) != 0) {
    const int saved = errno;
    if (saved == EISDIR || saved == ENOTDIR) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot write '" + path + "': not a regular file");
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot commit '" + path + "': " + std::strerror(saved));
  }
  cleanup.armed = false;
  return pike::Ok();
}

// Fails when the approved path now leads to another place, or to a file that
// did not exist when it was approved. A replaced file is caught by its identity
// when it is read or written.
pike::Status CheckStillApproved(const ApprovedTarget& target,
                                std::string_view display_path) {
  struct stat st{};
  const bool appeared = !target.authorized_identity.has_value() &&
                        ::lstat(target.write_target.c_str(), &st) == 0;
  if (appeared ||
      CanonicalizePathFailClosed(target.resolved_path) != target.write_target) {
    return std::unexpected(TargetChanged("write", display_path));
  }
  return pike::Ok();
}

// ---- Multi-Edit Matcher (verbatim + line-widened fuzzy fallback) -----------

struct EditPlan {
  std::string updated{};
  std::string old_text{};
  std::string new_text{};
  std::size_t edit_count{0};
  bool used_fuzzy{false};
  bool used_indent_shift{false};
};

struct TextReplacement {
  std::size_t index{0};
  std::size_t length{0};
  std::string new_text{};
  std::size_t edit_index{0};
};

bool IsTrimmedWhitespace(char32_t cp) noexcept {
  if (cp <= 0x7FU && pike::IsAsciiSpace(static_cast<char>(cp))) return true;
  return cp == 0x00A0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) ||
         cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F ||
         cp == 0x3000 || cp == 0xFEFF;
}

char32_t FoldCodePoint(char32_t cp) noexcept {
  if (cp >= 0xFF01 && cp <= 0xFF5E) return cp - 0xFEE0;
  if (cp == 0x3000 || cp == 0x00A0 || cp == 0x202F || cp == 0x205F ||
      (cp >= 0x2002 && cp <= 0x200A)) {
    return U' ';
  }
  if (cp >= 0x2018 && cp <= 0x201B) return U'\'';
  if (cp >= 0x201C && cp <= 0x201F) return U'"';
  if ((cp >= 0x2010 && cp <= 0x2015) || cp == 0x2212) return U'-';
  return cp;
}

void TrimTrailingWhitespace(std::string& line) {
  while (!line.empty()) {
    std::size_t start = line.size() - 1;
    while (start > 0 && pike::utf8::IsContinuationByte(
                            static_cast<unsigned char>(line[start]))) {
      --start;
    }
    std::size_t cursor = start;
    char32_t cp = 0;
    if (!DecodeNext(line, cursor, cp) || cursor != line.size() ||
        !IsTrimmedWhitespace(cp)) {
      return;
    }
    line.resize(start);
  }
}

std::size_t CountOccurrences(std::string_view haystack,
                             std::string_view needle) noexcept {
  if (needle.empty()) return 0;
  std::size_t count = 0, at = 0;
  while ((at = haystack.find(needle, at)) != std::string_view::npos) {
    ++count;
    at += needle.size();
  }
  return count;
}

struct LineSpan {
  std::size_t start{0};
  std::size_t end{0};
};

std::vector<LineSpan> LineSpans(std::string_view content) {
  std::vector<LineSpan> spans;
  for (std::size_t off = 0; off < content.size();) {
    const std::size_t nl = content.find('\n', off);
    const std::size_t end =
        nl == std::string_view::npos ? content.size() : nl + 1;
    spans.push_back({off, end});
    off = end;
  }
  return spans;
}

std::string ApplyReplacementsWithOrigin(
    std::string_view content, std::span<const TextReplacement> replacements,
    std::size_t origin) {
  std::string result{content};
  for (auto it = replacements.rbegin(); it != replacements.rend(); ++it) {
    if (it->index >= origin &&
        it->index - origin + it->length <= result.size()) {
      result.replace(it->index - origin, it->length, it->new_text);
    }
  }
  return result;
}

std::optional<std::vector<TextReplacement>> WidenReplacementsToLines(
    std::string_view original_content, std::string_view base_content,
    std::span<const TextReplacement> replacements) {
  const auto orig_lines = LineSpans(original_content);
  const auto base_lines = LineSpans(base_content);
  if (orig_lines.size() != base_lines.size()) return std::nullopt;

  struct Group {
    std::size_t start_line{0};
    std::size_t end_line{0};
    std::vector<TextReplacement> items;
  };
  std::vector<Group> groups;
  for (const TextReplacement& rep : replacements) {
    const std::size_t rep_end = rep.index + rep.length;
    std::size_t s = base_lines.size();
    for (std::size_t i = 0; i < base_lines.size(); ++i) {
      if (rep.index >= base_lines[i].start && rep.index < base_lines[i].end) {
        s = i;
        break;
      }
    }
    if (s == base_lines.size()) return std::nullopt;
    std::size_t e = s;
    while (e < base_lines.size() && base_lines[e].end < rep_end) ++e;
    if (e >= base_lines.size()) return std::nullopt;
    ++e;
    if (!groups.empty() && s < groups.back().end_line) {
      groups.back().end_line = std::max(groups.back().end_line, e);
      groups.back().items.push_back(rep);
    } else {
      groups.push_back(Group{s, e, {rep}});
    }
  }

  std::vector<TextReplacement> widened;
  widened.reserve(groups.size());
  for (const Group& g : groups) {
    const std::size_t bs = base_lines[g.start_line].start;
    const std::size_t be = base_lines[g.end_line - 1].end;
    const std::size_t os = orig_lines[g.start_line].start;
    const std::size_t oe = orig_lines[g.end_line - 1].end;
    widened.push_back(TextReplacement{
        .index = os,
        .length = oe - os,
        .new_text = ApplyReplacementsWithOrigin(
            base_content.substr(bs, be - bs), g.items, bs),
    });
  }
  return widened;
}

std::string_view LineEndingAt(std::string_view content,
                              std::size_t offset) noexcept {
  if (content.empty()) return "\n";
  std::size_t lf = offset < content.size() ? content.find('\n', offset)
                                           : content.rfind('\n');
  if (lf == std::string_view::npos && offset < content.size()) {
    lf = content.rfind('\n', offset);
  }
  if (lf == std::string_view::npos) {
    return content.find('\r') == std::string_view::npos
               ? std::string_view{"\n"}
               : std::string_view{"\r"};
  }
  return lf > 0 && content[lf - 1] == '\r' ? std::string_view{"\r\n"}
                                           : std::string_view{"\n"};
}

std::optional<std::string> ApplyReplacementsToOriginal(
    std::string_view original_content,
    std::span<const TextReplacement> replacements) {
  std::vector<std::size_t> crlf_pos;
  for (std::size_t i = 0, seen = 0; i + 1 < original_content.size(); ++i) {
    if (original_content[i] == '\r' && original_content[i + 1] == '\n') {
      crlf_pos.push_back(i - seen++);
    }
  }
  auto to_orig = [&](std::size_t off) noexcept {
    const auto it = std::lower_bound(crlf_pos.begin(), crlf_pos.end(), off);
    return off + static_cast<std::size_t>(it - crlf_pos.begin());
  };

  std::string result;
  result.reserve(original_content.size());
  bool ends_with_cr = false;
  auto push = [&](std::string_view part) {
    if (part.empty()) return;
    // A CR before a seam and an LF after it would merge into one CRLF line
    // break (e.g. a kept lone CR followed by inserted text starting with LF,
    // or both sides of a deleted range). Inserting an LF turns the CR into a
    // CRLF of its own so the written file preserves the diff's line breaks.
    if (ends_with_cr && part.front() == '\n') {
      result.push_back('\n');
    }
    result.append(part);
    ends_with_cr = (part.back() == '\r');
  };

  std::size_t cursor = 0;
  for (const TextReplacement& rep : replacements) {
    const std::size_t start = to_orig(rep.index);
    const std::size_t end = to_orig(rep.index + rep.length);
    if (start < cursor || end < start || end > original_content.size()) {
      return std::nullopt;
    }
    push(original_content.substr(cursor, start - cursor));
    const std::string_view eol = LineEndingAt(original_content, start);
    if (eol == "\n") {
      push(rep.new_text);
    } else {
      std::string converted;
      converted.reserve(rep.new_text.size());
      for (const char ch : rep.new_text) {
        if (ch == '\n') {
          converted.append(eol);
        } else {
          converted.push_back(ch);
        }
      }
      push(converted);
    }
    cursor = end;
  }
  push(original_content.substr(cursor));
  return result;
}

std::string NormalizeLineEndingsToLf(std::string_view text) {
  if (text.find('\r') == std::string_view::npos) return std::string{text};
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      out.push_back('\n');
      if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
    } else {
      out.push_back(text[i]);
    }
  }
  return out;
}

std::string NormalizeForFuzzyMatch(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::string line;
  std::size_t i = 0U;
  while (i < text.size()) {
    const std::size_t nl = text.find('\n', i);
    const std::size_t line_end =
        nl == std::string_view::npos ? text.size() : nl;
    const std::string_view raw_line = text.substr(i, line_end - i);
    bool ascii_only = true;
    for (const char ch : raw_line) {
      if (static_cast<unsigned char>(ch) >= 0x80U) {
        ascii_only = false;
        break;
      }
    }
    if (ascii_only) {
      std::size_t trimmed_len = raw_line.size();
      while (trimmed_len > 0U &&
             pike::IsAsciiSpace(raw_line[trimmed_len - 1U])) {
        --trimmed_len;
      }
      out.append(raw_line.substr(0U, trimmed_len));
    } else {
      line.clear();
      for (std::size_t j = 0U; j < raw_line.size();) {
        const std::size_t start = j;
        char32_t cp = 0;
        if (!DecodeNext(raw_line, j, cp)) {
          j = start + 1U;
          line.push_back(raw_line[start]);
          continue;
        }
        AppendCodepoint(line, FoldCodePoint(cp));
      }
      TrimTrailingWhitespace(line);
      out.append(line);
    }
    if (nl == std::string_view::npos) break;
    out.push_back('\n');
    i = nl + 1U;
  }
  return out;
}

constexpr std::size_t kClosestMatchMaxLines = 10'000U;
constexpr std::size_t kClosestMatchMaxHintLines = 12U;
constexpr std::size_t kClosestMatchMaxLineChars = 240U;
constexpr std::size_t kSelfHealSnippetMaxBytes = 600U;
constexpr int kClosestMatchMinScore = 500;

std::string StripAllAsciiSpace(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
      out.push_back(ch);
    }
  }
  return out;
}

int BigramDiceMilli(std::string_view a, std::string_view b) {
  if (a.size() < 2U || b.size() < 2U) {
    return a == b ? 999 : 0;
  }
  auto collect = [](std::string_view s) {
    const std::size_t cap = std::min(s.size(), kClosestMatchMaxLineChars);
    std::vector<std::uint16_t> grams;
    grams.reserve(cap - 1U);
    for (std::size_t i = 0U; i + 1U < cap; ++i) {
      grams.push_back(static_cast<std::uint16_t>(
          (static_cast<std::uint16_t>(static_cast<unsigned char>(s[i])) << 8U) |
          static_cast<unsigned char>(s[i + 1U])));
    }
    std::sort(grams.begin(), grams.end());
    return grams;
  };
  const auto ga = collect(a);
  const auto gb = collect(b);
  std::size_t ia = 0U;
  std::size_t ib = 0U;
  std::size_t common = 0U;
  while (ia < ga.size() && ib < gb.size()) {
    if (ga[ia] == gb[ib]) {
      ++common;
      ++ia;
      ++ib;
    } else if (ga[ia] < gb[ib]) {
      ++ia;
    } else {
      ++ib;
    }
  }
  return static_cast<int>((2000U * common) / (ga.size() + gb.size()));
}

int ScoreTrimmedLine(std::string_view candidate_trimmed,
                     std::string_view target_trimmed,
                     std::string_view target_stripped) {
  if (candidate_trimmed.empty() || target_trimmed.empty()) return 0;
  if (!target_stripped.empty() &&
      StripAllAsciiSpace(candidate_trimmed) == target_stripped) {
    return 1000;
  }
  return BigramDiceMilli(candidate_trimmed, target_trimmed);
}

std::vector<std::string_view> SplitLinesView(std::string_view text) {
  std::vector<std::string_view> lines;
  for (std::size_t pos = 0U; pos <= text.size();) {
    const std::size_t nl = text.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? text.substr(pos)
                                      : text.substr(pos, nl - pos);
    lines.push_back(line);
    if (nl == std::string_view::npos) break;
    pos = nl + 1U;
  }
  return lines;
}

struct SampledNeedleLine {
  std::size_t idx{0};
  std::string_view trimmed{};
  std::string stripped{};
};

std::vector<SampledNeedleLine> SampleNeedleLinesAroundAnchor(
    std::span<const std::string_view> needle_lines, std::size_t anchor_offset) {
  constexpr std::size_t kMaxSamples = 6U;
  std::vector<SampledNeedleLine> samples;
  auto try_add = [&](std::size_t idx) {
    if (samples.size() >= kMaxSamples || idx >= needle_lines.size()) return;
    const std::string_view nt = pike::TrimAscii(needle_lines[idx]);
    if (nt.empty()) return;
    samples.push_back(SampledNeedleLine{idx, nt, StripAllAsciiSpace(nt)});
  };
  try_add(anchor_offset);
  for (std::size_t d = 1U;
       samples.size() < kMaxSamples &&
       (d <= anchor_offset || anchor_offset + d < needle_lines.size());
       ++d) {
    if (anchor_offset >= d) try_add(anchor_offset - d);
    if (anchor_offset + d < needle_lines.size()) try_add(anchor_offset + d);
  }
  return samples;
}

int ScoreNeedleWindow(std::span<const std::string_view> lines,
                      std::size_t anchor_line_idx, std::size_t anchor_offset,
                      int anchor_score,
                      std::span<const SampledNeedleLine> samples) {
  if (samples.size() <= 1U) return anchor_score;
  int sum = 0;
  for (const SampledNeedleLine& s : samples) {
    if (anchor_line_idx + s.idx < anchor_offset) continue;
    const std::size_t fi = anchor_line_idx + s.idx - anchor_offset;
    if (fi >= lines.size()) continue;
    sum += (s.idx == anchor_offset)
               ? anchor_score
               : ScoreTrimmedLine(pike::TrimAscii(lines[fi]), s.trimmed,
                                  s.stripped);
  }
  return sum / static_cast<int>(samples.size());
}

std::string FormatClosestMatchHint(std::string_view content,
                                   std::string_view needle,
                                   std::string_view display_path) {
  std::string_view needle_trimmed_nl = needle;
  if (!needle_trimmed_nl.empty() && needle_trimmed_nl.back() == '\n') {
    needle_trimmed_nl.remove_suffix(1U);
  }
  const auto needle_lines = SplitLinesView(needle_trimmed_nl);
  std::string_view anchor;
  std::size_t anchor_offset = 0U;
  for (std::size_t idx = 0U; idx < needle_lines.size(); ++idx) {
    const std::string_view trimmed = pike::TrimAscii(needle_lines[idx]);
    if (trimmed.size() > anchor.size()) {
      anchor = trimmed;
      anchor_offset = idx;
    }
  }
  if (anchor.size() < 3U) return {};

  std::vector<std::string_view> lines;
  for (std::size_t pos = 0U; pos <= content.size();) {
    if (lines.size() >= kClosestMatchMaxLines) return {};
    const std::size_t nl = content.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? content.substr(pos)
                                      : content.substr(pos, nl - pos);
    lines.push_back(line);
    if (nl == std::string_view::npos) break;
    pos = nl + 1U;
  }
  if (lines.empty()) return {};

  const auto samples =
      SampleNeedleLinesAroundAnchor(needle_lines, anchor_offset);
  const std::string stripped_anchor = StripAllAsciiSpace(anchor);
  int best_score = 0;
  std::size_t best_anchor_line = 0U;
  std::size_t best_win_start = 0U;
  for (std::size_t i = 0U; i < lines.size(); ++i) {
    const std::string_view trimmed = pike::TrimAscii(lines[i]);
    const int anchor_score = ScoreTrimmedLine(trimmed, anchor, stripped_anchor);
    if (anchor_score < 350) continue;

    const int score =
        ScoreNeedleWindow(lines, i, anchor_offset, anchor_score, samples);
    if (score > best_score) {
      best_score = score;
      best_anchor_line = i;
      best_win_start = i >= anchor_offset ? (i - anchor_offset) : 0U;
      if (best_score == 1000 && samples.size() == 1U) break;
    }
  }
  if (best_score < kClosestMatchMinScore) return {};

  const std::size_t span =
      std::min(kClosestMatchMaxHintLines,
               std::max<std::size_t>(needle_lines.size() + 4U, 10U));
  std::size_t start = best_win_start >= 2U ? best_win_start - 2U : 0U;
  if (best_anchor_line >= start + span) {
    start = best_anchor_line > span / 2U ? (best_anchor_line - span / 2U) : 0U;
  }
  std::size_t end = std::min(lines.size(), start + span);
  if (end == lines.size() && end - start < span && end > span) {
    start = end - span;
  }

  std::string body;
  std::size_t actual_end = start;
  for (std::size_t i = start; i < end; ++i) {
    const std::size_t sep = body.empty() ? 0U : 1U;
    const std::string_view line = lines[i];
    if (!body.empty() &&
        body.size() + sep + line.size() > kSelfHealSnippetMaxBytes) {
      break;
    }
    if (sep > 0U) body.push_back('\n');
    if (line.size() > kSelfHealSnippetMaxBytes) {
      const std::size_t cut =
          pike::utf8::SafeCutHead(line, kSelfHealSnippetMaxBytes);
      body.append(line.substr(0U, cut));
      actual_end = i + 1U;
      break;
    }
    body.append(line);
    actual_end = i + 1U;
  }
  if (actual_end <= start) return {};

  return "\nActual lines " + std::to_string(start + 1U) + "-" +
         std::to_string(actual_end) + " in " + std::string{display_path} +
         ":\n" + body;
}

std::string FormatLineList(std::span<const std::size_t> lines_1based,
                           std::size_t total_count) {
  if (lines_1based.empty()) return {};
  std::string out = " (lines ";
  for (std::size_t i = 0U; i < lines_1based.size(); ++i) {
    if (i > 0U) out += ", ";
    out += std::to_string(lines_1based[i]);
  }
  if (total_count > lines_1based.size()) out += ", ...";
  out += ")";
  return out;
}

std::vector<std::size_t> CollectOccurrenceLines(std::string_view haystack,
                                                std::string_view needle) {
  if (needle.empty()) return {};
  constexpr std::size_t kMaxShown = 5U;
  std::vector<std::size_t> line_nums;
  std::size_t at = 0U;
  std::size_t counted_off = 0U;
  std::size_t cur_line = 1U;
  while (line_nums.size() < kMaxShown &&
         (at = haystack.find(needle, at)) != std::string_view::npos) {
    cur_line += static_cast<std::size_t>(
        std::count(haystack.begin() + static_cast<std::ptrdiff_t>(counted_off),
                   haystack.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
    counted_off = at;
    line_nums.push_back(cur_line);
    at += needle.size();
  }
  return line_nums;
}

std::string FormatAmbiguousContextBlocks(
    std::string_view content, std::span<const std::size_t> occ_lines_1based) {
  if (occ_lines_1based.empty()) return {};
  const auto lines = SplitLinesView(content);
  if (lines.empty()) return {};

  const std::size_t block_count =
      std::min<std::size_t>(2U, occ_lines_1based.size());
  const std::size_t per_block_budget = block_count == 1U
                                           ? kSelfHealSnippetMaxBytes
                                           : (kSelfHealSnippetMaxBytes / 2U);
  std::string out;
  for (std::size_t k = 0U; k < block_count; ++k) {
    if (occ_lines_1based[k] == 0U || occ_lines_1based[k] > lines.size()) {
      continue;
    }
    const std::size_t idx = occ_lines_1based[k] - 1U;
    std::size_t start = idx >= 2U ? (idx - 2U) : 0U;
    const std::size_t end = std::min(lines.size(), start + 5U);
    if (end == lines.size() && end - start < 5U && end > 5U) {
      start = end - 5U;
    }

    std::string block_body;
    std::size_t actual_end = start;
    const std::string header = "\nOccurrence " + std::to_string(k + 1U) +
                               " (lines " + std::to_string(start + 1U) + "-" +
                               std::to_string(end) + "):\n";
    const std::size_t body_cap = per_block_budget > header.size()
                                     ? (per_block_budget - header.size())
                                     : 64U;
    for (std::size_t i = start; i < end; ++i) {
      const std::size_t sep = block_body.empty() ? 0U : 1U;
      const std::string_view line = lines[i];
      if (!block_body.empty() &&
          block_body.size() + sep + line.size() > body_cap) {
        break;
      }
      if (sep > 0U) block_body.push_back('\n');
      if (line.size() > body_cap) {
        const std::size_t cut = pike::utf8::SafeCutHead(line, body_cap);
        block_body.append(line.substr(0U, cut));
        actual_end = i + 1U;
        break;
      }
      block_body.append(line);
      actual_end = i + 1U;
    }
    if (actual_end <= start) continue;
    const std::string block = "\nOccurrence " + std::to_string(k + 1U) +
                              " (lines " + std::to_string(start + 1U) + "-" +
                              std::to_string(actual_end) + "):\n" + block_body;
    if (out.size() + block.size() > kSelfHealSnippetMaxBytes && !out.empty()) {
      break;
    }
    out += block;
  }
  return out;
}

std::string_view LeadingHorizontalWs(std::string_view line) noexcept {
  std::size_t n = 0U;
  while (n < line.size() && (line[n] == ' ' || line[n] == '\t')) ++n;
  return line.substr(0U, n);
}

std::optional<std::string_view> CommonMinIndent(
    std::span<const std::string_view> lines) noexcept {
  std::optional<std::string_view> min_indent;
  for (const std::string_view line : lines) {
    const std::string_view ws = LeadingHorizontalWs(line);
    if (ws.size() == line.size()) continue;
    if (!min_indent.has_value() || ws.size() < min_indent->size()) {
      min_indent = ws;
    }
  }
  if (!min_indent.has_value()) return std::nullopt;
  for (const std::string_view line : lines) {
    const std::string_view ws = LeadingHorizontalWs(line);
    if (ws.size() == line.size()) continue;
    if (!ws.starts_with(*min_indent)) return std::nullopt;
  }
  return min_indent;
}

struct IndentMatchOutcome {
  enum class Kind : std::uint8_t { kNone = 0, kUnique, kAmbiguous };
  Kind kind{Kind::kNone};
  std::size_t index{0};
  std::size_t length{0};
  std::string shifted_new_text{};
  std::size_t count{0};
  std::vector<std::size_t> sample_lines{};
};

std::optional<std::string> ReindentReplacement(std::string_view new_text,
                                               std::string_view old_min,
                                               std::string_view file_min) {
  if (old_min == file_min) return std::string{new_text};
  const bool trailing_nl = !new_text.empty() && new_text.back() == '\n';
  const std::string_view body =
      trailing_nl ? new_text.substr(0U, new_text.size() - 1U) : new_text;
  const auto lines = SplitLinesView(body);
  std::string out;
  out.reserve(new_text.size() + lines.size() * file_min.size());
  for (std::size_t i = 0U; i < lines.size(); ++i) {
    if (i > 0U) out.push_back('\n');
    const std::string_view line = lines[i];
    const std::string_view ws = LeadingHorizontalWs(line);
    if (ws.size() == line.size()) {
      out.append(line);
      continue;
    }
    if (!line.starts_with(old_min)) return std::nullopt;
    out.append(file_min);
    out.append(line.substr(old_min.size()));
  }
  if (trailing_nl) out.push_back('\n');
  return out;
}

IndentMatchOutcome TryMatchIndentedBlock(std::string_view fuzzy_content,
                                         std::string_view fuzzy_old,
                                         std::string_view new_text) {
  IndentMatchOutcome res;
  const bool old_trailing_nl = !fuzzy_old.empty() && fuzzy_old.back() == '\n';
  const std::string_view old_body =
      old_trailing_nl ? fuzzy_old.substr(0U, fuzzy_old.size() - 1U) : fuzzy_old;
  const auto old_lines = SplitLinesView(old_body);
  if (old_lines.empty()) return res;

  // Require either multi-line block or a single indented line so bare tokens
  // never trigger indentation fallback.
  if (old_lines.size() == 1U && LeadingHorizontalWs(old_lines[0]).empty()) {
    return res;
  }
  const auto old_min = CommonMinIndent(old_lines);
  if (!old_min.has_value()) return res;

  const auto file_spans = LineSpans(fuzzy_content);
  if (file_spans.size() < old_lines.size()) return res;

  std::vector<std::string_view> file_lines;
  file_lines.reserve(file_spans.size());
  for (const LineSpan& sp : file_spans) {
    std::size_t len = sp.end - sp.start;
    if (len > 0U && fuzzy_content[sp.start + len - 1U] == '\n') --len;
    file_lines.push_back(fuzzy_content.substr(sp.start, len));
  }

  std::size_t unique_start = 0U;
  std::string_view unique_file_min;
  const std::size_t n = old_lines.size();
  for (std::size_t s = 0U; s + n <= file_lines.size(); ++s) {
    bool text_ok = true;
    for (std::size_t k = 0U; k < n; ++k) {
      const std::string_view ow = LeadingHorizontalWs(old_lines[k]);
      const std::string_view fw = LeadingHorizontalWs(file_lines[s + k]);
      if (old_lines[k].substr(ow.size()) !=
          file_lines[s + k].substr(fw.size())) {
        text_ok = false;
        break;
      }
    }
    if (!text_ok) continue;

    const auto file_min =
        CommonMinIndent(std::span<const std::string_view>{&file_lines[s], n});
    if (!file_min.has_value()) continue;
    bool rel_ok = true;
    for (std::size_t k = 0U; k < n; ++k) {
      const std::string_view ow = LeadingHorizontalWs(old_lines[k]);
      if (ow.size() == old_lines[k].size()) continue;
      const std::string_view fw = LeadingHorizontalWs(file_lines[s + k]);
      if (fw.substr(file_min->size()) != ow.substr(old_min->size())) {
        rel_ok = false;
        break;
      }
    }
    if (!rel_ok) continue;

    const LineSpan& last_sp = file_spans[s + n - 1U];
    const bool last_has_nl =
        last_sp.end > last_sp.start && fuzzy_content[last_sp.end - 1U] == '\n';
    if (old_trailing_nl && !last_has_nl) continue;

    ++res.count;
    if (res.sample_lines.size() < 5U) res.sample_lines.push_back(s + 1U);
    if (res.count == 1U) {
      unique_start = s;
      unique_file_min = *file_min;
    }
  }

  if (res.count == 0U) return res;
  if (res.count > 1U) {
    res.kind = IndentMatchOutcome::Kind::kAmbiguous;
    return res;
  }
  auto reindented = ReindentReplacement(new_text, *old_min, unique_file_min);
  if (!reindented.has_value()) return IndentMatchOutcome{};

  const std::size_t start_off = file_spans[unique_start].start;
  const LineSpan& end_sp = file_spans[unique_start + n - 1U];
  const bool end_has_nl =
      end_sp.end > end_sp.start && fuzzy_content[end_sp.end - 1U] == '\n';
  const std::size_t end_off =
      (end_has_nl && !old_trailing_nl) ? (end_sp.end - 1U) : end_sp.end;
  res.kind = IndentMatchOutcome::Kind::kUnique;
  res.index = start_off;
  res.length = end_off - start_off;
  res.shifted_new_text = std::move(*reindented);
  return res;
}

pike::Result<EditPlan> BuildEditPlan(std::string_view raw_file,
                                     std::span<const EditPair> edits,
                                     std::string_view display_path) {
  const bool has_bom = raw_file.starts_with(kUtf8Bom);
  const std::string_view original = pike::StripUtf8BomView(raw_file);
  const std::string content = NormalizeLineEndingsToLf(original);
  const std::size_t total = edits.size();
  const std::string p{display_path};

  std::vector<std::string> old_texts, new_texts, fuzzy_old_texts;
  old_texts.reserve(total);
  new_texts.reserve(total);
  fuzzy_old_texts.reserve(total);
  for (std::size_t i = 0; i < total; ++i) {
    old_texts.push_back(NormalizeLineEndingsToLf(edits[i].old_text));
    new_texts.push_back(NormalizeLineEndingsToLf(edits[i].new_text));
    if (old_texts.back().empty()) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        total == 1
                            ? ("old_text must not be empty in " + p + ".")
                            : ("edits[" + std::to_string(i) +
                               "].old_text must not be empty in " + p + "."));
    }
    fuzzy_old_texts.push_back(NormalizeForFuzzyMatch(old_texts.back()));
  }

  const std::string fuzzy_content = NormalizeForFuzzyMatch(content);
  bool used_fuzzy = false;
  for (std::size_t i = 0; i < total; ++i) {
    if (content.find(old_texts[i]) == std::string::npos) {
      used_fuzzy = true;
      break;
    }
  }
  const std::string_view base_content =
      used_fuzzy ? std::string_view{fuzzy_content} : std::string_view{content};

  auto make_ambiguous_error = [&](std::size_t edit_idx, std::size_t occ,
                                  std::span<const std::size_t> occ_lines) {
    const std::string line_hint = FormatLineList(occ_lines, occ);
    std::string msg =
        total == 1
            ? ("Found " + std::to_string(occ) + " occurrences of old_text in " +
               p + line_hint +
               ". The old_text must be unique. Please provide more context "
               "to make it unique.")
            : ("Found " + std::to_string(occ) + " occurrences of edits[" +
               std::to_string(edit_idx) + "] in " + p + line_hint +
               ". Each old_text must be unique. Please provide more context "
               "to make it unique.");
    msg += FormatAmbiguousContextBlocks(content, occ_lines);
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed, std::move(msg));
  };

  std::vector<TextReplacement> replacements;
  replacements.reserve(total);
  bool any_indent_shift = false;
  for (std::size_t i = 0; i < total; ++i) {
    std::optional<std::pair<std::size_t, std::size_t>> match;
    std::string effective_new = new_texts[i];
    bool matched_via_indent = false;
    if (const std::size_t exact = base_content.find(old_texts[i]);
        exact != std::string_view::npos) {
      match = {exact, old_texts[i].size()};
    } else if (const std::size_t hit = fuzzy_content.find(fuzzy_old_texts[i]);
               !fuzzy_old_texts[i].empty() && hit != std::string_view::npos) {
      match = {hit, fuzzy_old_texts[i].size()};
    } else if (!fuzzy_old_texts[i].empty()) {
      auto ind = TryMatchIndentedBlock(fuzzy_content, fuzzy_old_texts[i],
                                       new_texts[i]);
      if (ind.kind == IndentMatchOutcome::Kind::kAmbiguous) {
        return make_ambiguous_error(i, ind.count, ind.sample_lines);
      }
      if (ind.kind == IndentMatchOutcome::Kind::kUnique) {
        match = {ind.index, ind.length};
        effective_new = std::move(ind.shifted_new_text);
        matched_via_indent = true;
        any_indent_shift = true;
      }
    }
    if (!match.has_value()) {
      std::string msg =
          total == 1
              ? ("Could not find old_text in " + p +
                 ". The old_text must match exactly including all whitespace "
                 "and newlines.")
              : ("Could not find edits[" + std::to_string(i) + "] in " + p +
                 ". Each old_text must match exactly including all whitespace "
                 "and newlines.");
      msg += FormatClosestMatchHint(content, old_texts[i], p);
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed, std::move(msg));
    }
    if (!matched_via_indent) {
      if (const std::size_t occ =
              CountOccurrences(fuzzy_content, fuzzy_old_texts[i]);
          occ > 1) {
        const auto occ_lines =
            CollectOccurrenceLines(fuzzy_content, fuzzy_old_texts[i]);
        return make_ambiguous_error(i, occ, occ_lines);
      }
    }
    replacements.push_back(
        {match->first, match->second, std::move(effective_new), i});
  }

  std::sort(replacements.begin(), replacements.end(),
            [](const TextReplacement& a, const TextReplacement& b) {
              return a.index < b.index;
            });
  for (std::size_t i = 1; i < replacements.size(); ++i) {
    const auto& prev = replacements[i - 1];
    if (prev.index + prev.length > replacements[i].index) {
      return pike::Fail(
          pike::ErrorCode::kToolExecutionFailed,
          "edits[" + std::to_string(prev.edit_index) + "] and edits[" +
              std::to_string(replacements[i].edit_index) + "] overlap in " + p +
              ". Merge them into one edit or target disjoint "
              "regions.");
    }
  }

  const std::size_t edit_count = replacements.size();
  if (used_fuzzy) {
    auto widened =
        WidenReplacementsToLines(content, fuzzy_content, replacements);
    if (!widened.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "edit: cannot preserve unchanged lines because the "
                        "fuzzy view has a different line count");
    }
    replacements = std::move(*widened);
  }

  std::string new_text = ApplyReplacementsWithOrigin(content, replacements, 0);
  if (new_text == content) {
    return pike::Fail(
        pike::ErrorCode::kToolExecutionFailed,
        total == 1
            ? ("No changes made to " + p +
               ". The replacement produced identical content. This might "
               "indicate an issue with special characters or the text not "
               "existing as expected.")
            : ("No changes made to " + p +
               ". The replacements produced identical content."));
  }

  std::string updated;
  if (content == original) {
    updated = new_text;
  } else {
    auto spliced = ApplyReplacementsToOriginal(original, replacements);
    if (!spliced.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "edit: replacement range is outside the original "
                        "content");
    }
    updated = std::move(*spliced);
  }
  if (has_bom) updated.insert(0, kUtf8Bom);
  return EditPlan{.updated = std::move(updated),
                  .old_text = content,
                  .new_text = std::move(new_text),
                  .edit_count = edit_count,
                  .used_fuzzy = used_fuzzy,
                  .used_indent_shift = any_indent_shift};
}

pike::Result<EditPlan> BuildLineEditPlan(std::string_view raw_file,
                                         std::span<const LineEdit> line_edits,
                                         std::string_view display_path,
                                         std::string_view snapshot) {
  const std::string current_snapshot = read_kernel::FormatReadSnapshot(
      read_kernel::HashReadSnapshotBytes(raw_file));
  if (current_snapshot != snapshot) {
    return pike::Fail(
        pike::ErrorCode::kToolExecutionFailed,
        "snapshot mismatch in " + std::string(display_path) +
            ": the file changed since the anchored read; re-read with "
            "anchored=true and retry");
  }

  const bool has_bom = raw_file.starts_with(kUtf8Bom);
  const std::string_view original = pike::StripUtf8BomView(raw_file);
  const std::string content = NormalizeLineEndingsToLf(original);
  const auto lines = LineSpans(content);
  if (lines.empty()) {
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      "line_edits cannot address an empty file: " +
                          std::string(display_path));
  }

  std::vector<TextReplacement> replacements;
  replacements.reserve(line_edits.size());
  for (std::size_t i = 0; i < line_edits.size(); ++i) {
    const auto& line = line_edits[i];
    const std::uint64_t end_line = line.end_line.value_or(line.start_line);
    if (line.start_line == 0 || end_line < line.start_line ||
        end_line > lines.size()) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        "invalid line range in " + std::string(display_path) +
                            " at line_edits[" + std::to_string(i) +
                            "]: file has " + std::to_string(lines.size()) +
                            " lines");
    }
    const auto& first = lines[static_cast<std::size_t>(line.start_line - 1U)];
    const auto& last = lines[static_cast<std::size_t>(end_line - 1U)];
    std::size_t start = first.start;
    std::size_t finish = last.end;
    if (!line.new_text.empty()) {
      if (finish > start && content[finish - 1U] == '\n') --finish;
    } else if (end_line == lines.size() && finish == content.size() &&
               finish > start && content[finish - 1U] != '\n' && start > 0U &&
               content[start - 1U] == '\n') {
      --start;
    }
    replacements.push_back(TextReplacement{
        .index = start,
        .length = finish - start,
        .new_text = NormalizeLineEndingsToLf(line.new_text),
        .edit_index = i,
    });
  }

  std::sort(replacements.begin(), replacements.end(),
            [](const TextReplacement& a, const TextReplacement& b) {
              return a.index < b.index;
            });
  std::size_t previous_end = 0;
  for (const auto& r : replacements) {
    if (r.index < previous_end) {
      return pike::Fail(
          pike::ErrorCode::kToolExecutionFailed,
          "overlapping line_edits in " + std::string(display_path) +
              ": every range is evaluated against the original file");
    }
    previous_end = r.index + r.length;
  }

  std::string new_text = ApplyReplacementsWithOrigin(content, replacements, 0);
  if (new_text == content) {
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      "No changes made to " + std::string(display_path));
  }
  std::string updated;
  if (content == original) {
    updated = new_text;
  } else {
    auto spliced = ApplyReplacementsToOriginal(original, replacements);
    if (!spliced.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "edit: line replacement range is outside the original "
                        "content");
    }
    updated = std::move(*spliced);
  }
  if (has_bom) updated.insert(0, kUtf8Bom);
  return EditPlan{.updated = std::move(updated),
                  .old_text = content,
                  .new_text = std::move(new_text),
                  .edit_count = replacements.size(),
                  .used_fuzzy = false,
                  .used_indent_shift = false};
}

// ---- Unified Diff (Myers divide-and-conquer + run sliding) -----------------

constexpr std::size_t kDiffContextLines = 3;
constexpr std::size_t kDiffMaxWindowBytes = std::size_t{4} << 20;
constexpr std::size_t kDiffMaxOutputBytes = std::size_t{256} << 10;
constexpr std::size_t kDiffWorkLimit = std::size_t{1} << 24;
constexpr std::size_t kWindowSlackLines = 64;
constexpr std::ptrdiff_t kRegionStepsMin = 64;
constexpr std::ptrdiff_t kRegionStepsMax = 1024;

struct DiffSide {
  std::string_view data{};
  std::vector<std::uint32_t> offsets{};
  std::vector<std::uint32_t> hashes{};
  std::size_t count{0};

  std::string_view Line(std::size_t i) const noexcept {
    return data.substr(offsets[i], offsets[i + 1] - offsets[i]);
  }
};

std::size_t CountRegionLines(std::string_view data) noexcept {
  std::size_t count =
      static_cast<std::size_t>(std::count(data.begin(), data.end(), '\n'));
  if (!data.empty() && data.back() != '\n') ++count;
  return count;
}

DiffSide BuildSide(std::string_view data) {
  DiffSide side{.data = data, .count = CountRegionLines(data)};
  side.offsets.resize(side.count + 1, 0);
  side.hashes.resize(side.count + 1, 0);
  std::size_t at = 1;
  for (std::size_t i = 0; i + 1 < data.size(); ++i) {
    if (data[i] == '\n') side.offsets[at++] = static_cast<std::uint32_t>(i + 1);
  }
  side.offsets[side.count] = static_cast<std::uint32_t>(data.size());
  for (std::size_t l = 0; l < side.count; ++l) {
    std::uint32_t hash = 2166136261u;
    for (std::uint32_t i = side.offsets[l]; i < side.offsets[l + 1]; ++i) {
      hash = (hash ^ static_cast<unsigned char>(data[i])) * 16777619u;
    }
    side.hashes[l] = hash;
  }
  return side;
}

bool LinesEqual(const DiffSide& x, std::size_t i, const DiffSide& y,
                std::size_t j) noexcept {
  return x.hashes[i] == y.hashes[j] && x.Line(i) == y.Line(j);
}

bool LineIsBlank(const DiffSide& side, std::size_t i) noexcept {
  return !pike::HasNonWhitespace(side.Line(i));
}

struct DiffContext {
  const DiffSide* a{nullptr};
  const DiffSide* b{nullptr};
  std::vector<std::uint8_t> a_changed{};
  std::vector<std::uint8_t> b_changed{};
  std::vector<std::ptrdiff_t> kvf{};
  std::vector<std::ptrdiff_t> kvb{};
  std::ptrdiff_t kv_off{kRegionStepsMax + 1};
  std::size_t work{kDiffWorkLimit};

  std::ptrdiff_t& Kvf(std::ptrdiff_t k) noexcept {
    return kvf[static_cast<std::size_t>(kv_off + k)];
  }
  std::ptrdiff_t& Kvb(std::ptrdiff_t k) noexcept {
    return kvb[static_cast<std::size_t>(kv_off + k)];
  }
  bool Equal(std::size_t ai, std::size_t bi) noexcept {
    if (work == 0) return false;
    --work;
    return LinesEqual(*a, ai, *b, bi);
  }
};

std::pair<std::size_t, std::size_t> MyersSplit(DiffContext& ctx,
                                               std::size_t a_lo,
                                               std::size_t a_hi,
                                               std::size_t b_lo,
                                               std::size_t b_hi) noexcept {
  const auto n = static_cast<std::ptrdiff_t>(a_hi - a_lo);
  const auto m = static_cast<std::ptrdiff_t>(b_hi - b_lo);
  const std::ptrdiff_t delta = n - m;
  const bool odd = (delta & 1) != 0;
  auto clamp = [&](std::ptrdiff_t x, std::ptrdiff_t y) {
    return std::pair{
        a_lo + static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(x, 0, n)),
        b_lo + static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(y, 0, m)),
    };
  };

  std::ptrdiff_t budget = kRegionStepsMin;
  while (budget < kRegionStepsMax && budget * budget < n + m) budget *= 2;
  budget = std::min<std::ptrdiff_t>(budget, (n + m) / 2 + 1);

  std::ptrdiff_t best_score = -1, best_x = 0, best_y = 0;
  ctx.Kvf(1) = 0;
  ctx.Kvb(1) = 0;

  for (std::ptrdiff_t d = 0; d <= budget && ctx.work > 0; ++d) {
    for (std::ptrdiff_t k = -d; k <= d; k += 2) {
      std::ptrdiff_t x =
          (k == -d || (k != d && ctx.Kvf(k - 1) < ctx.Kvf(k + 1)))
              ? ctx.Kvf(k + 1)
              : (ctx.Kvf(k - 1) + 1);
      std::ptrdiff_t y = x - k;
      while (x < n && y < m &&
             ctx.Equal(a_lo + static_cast<std::size_t>(x),
                       b_lo + static_cast<std::size_t>(y))) {
        ++x;
        ++y;
      }
      ctx.Kvf(k) = x;
      if (x <= n && y <= m && x + y > best_score) {
        best_score = x + y;
        best_x = x;
        best_y = y;
      }
      const std::ptrdiff_t kr = delta - k;
      if (odd && kr >= -(d - 1) && kr <= d - 1 && x >= n - ctx.Kvb(kr)) {
        return clamp(x, y);
      }
    }
    for (std::ptrdiff_t k = -d; k <= d; k += 2) {
      std::ptrdiff_t x =
          (k == -d || (k != d && ctx.Kvb(k - 1) < ctx.Kvb(k + 1)))
              ? ctx.Kvb(k + 1)
              : (ctx.Kvb(k - 1) + 1);
      std::ptrdiff_t y = x - k;
      while (x < n && y < m &&
             ctx.Equal(a_hi - 1 - static_cast<std::size_t>(x),
                       b_hi - 1 - static_cast<std::size_t>(y))) {
        ++x;
        ++y;
      }
      ctx.Kvb(k) = x;
      const std::ptrdiff_t kf = delta - k;
      if (!odd && kf >= -d && kf <= d && ctx.Kvf(kf) >= n - x) {
        return clamp(n - x, m - y);
      }
    }
  }
  return clamp(best_x, best_y);
}

void DiffRegion(DiffContext& ctx, std::size_t a_lo, std::size_t a_hi,
                std::size_t b_lo, std::size_t b_hi) noexcept {
  for (;;) {
    while (a_lo < a_hi && b_lo < b_hi && ctx.Equal(a_lo, b_lo)) {
      ++a_lo;
      ++b_lo;
    }
    while (a_hi > a_lo && b_hi > b_lo && ctx.Equal(a_hi - 1, b_hi - 1)) {
      --a_hi;
      --b_hi;
    }
    if (a_lo == a_hi || b_lo == b_hi) {
      std::fill(ctx.a_changed.begin() + static_cast<std::ptrdiff_t>(a_lo),
                ctx.a_changed.begin() + static_cast<std::ptrdiff_t>(a_hi), 1);
      std::fill(ctx.b_changed.begin() + static_cast<std::ptrdiff_t>(b_lo),
                ctx.b_changed.begin() + static_cast<std::ptrdiff_t>(b_hi), 1);
      return;
    }
    std::pair<std::size_t, std::size_t> split{a_lo, b_lo};
    if (ctx.work > 0) split = MyersSplit(ctx, a_lo, a_hi, b_lo, b_hi);
    if ((split.first == a_lo && split.second == b_lo) ||
        (split.first == a_hi && split.second == b_hi)) {
      std::fill(ctx.a_changed.begin() + static_cast<std::ptrdiff_t>(a_lo),
                ctx.a_changed.begin() + static_cast<std::ptrdiff_t>(a_hi), 1);
      std::fill(ctx.b_changed.begin() + static_cast<std::ptrdiff_t>(b_lo),
                ctx.b_changed.begin() + static_cast<std::ptrdiff_t>(b_hi), 1);
      return;
    }
    if ((split.first - a_lo) + (split.second - b_lo) <=
        (a_hi - split.first) + (b_hi - split.second)) {
      DiffRegion(ctx, a_lo, split.first, b_lo, split.second);
      a_lo = split.first;
      b_lo = split.second;
    } else {
      DiffRegion(ctx, split.first, a_hi, split.second, b_hi);
      a_hi = split.first;
      b_hi = split.second;
    }
  }
}

void SlideRuns(const DiffSide& side,
               std::vector<std::uint8_t>& changed) noexcept {
  for (std::size_t scan = 0; scan < side.count;) {
    if (changed[scan] == 0) {
      ++scan;
      continue;
    }
    const std::size_t start = scan;
    std::size_t end = start;
    while (end < side.count && changed[end] != 0) ++end;
    const std::size_t run = end - start;
    std::size_t lo = start, hi = start;
    while (lo > 0 && changed[lo - 1] == 0 &&
           LinesEqual(side, lo - 1, side, lo + run - 1)) {
      --lo;
    }
    while (hi + run < side.count && changed[hi + run] == 0 &&
           LinesEqual(side, hi, side, hi + run)) {
      ++hi;
    }
    std::size_t best = lo;
    int best_score = -1;
    for (std::size_t pos = lo; pos <= hi; ++pos) {
      const int score =
          ((pos == 0 || LineIsBlank(side, pos - 1)) ? 2 : 0) +
          ((pos + run == side.count || LineIsBlank(side, pos + run - 1)) ? 1
                                                                         : 0);
      if (score >= best_score) {
        best_score = score;
        best = pos;
      }
    }
    if (best != start) {
      std::fill(changed.begin() + static_cast<std::ptrdiff_t>(start),
                changed.begin() + static_cast<std::ptrdiff_t>(start + run), 0);
      std::fill(changed.begin() + static_cast<std::ptrdiff_t>(best),
                changed.begin() + static_cast<std::ptrdiff_t>(best + run), 1);
    }
    scan = std::max(best, start) + run;
  }
}

void AppendDiffLine(std::string& out, char marker, std::string_view line) {
  out.push_back(marker);
  out.append(line.data(), line.size());
  if (line.empty() || line.back() != '\n') {
    out += "\n\\ No newline at end of file\n";
  }
}

void AppendRange(std::string& out, std::size_t start, std::size_t count) {
  if (count == 1) {
    out += std::to_string(start + 1);
  } else {
    out += std::to_string(count > 0 ? start + 1 : start) + "," +
           std::to_string(count);
  }
}

void AppendRegionLinesBounded(std::string& out, char marker,
                              std::string_view data, std::size_t max_bytes) {
  const std::size_t before = out.size();
  std::size_t start = 0, omitted = 0;
  while (start < data.size()) {
    const std::size_t nl = data.find('\n', start);
    const std::size_t end = nl == std::string_view::npos ? data.size() : nl + 1;
    const std::string_view line = data.substr(start, end - start);
    if (max_bytes > 0 && out.size() - before > 0 &&
        (out.size() - before) + line.size() + 2u > max_bytes) {
      omitted = CountRegionLines(data.substr(start));
      break;
    }
    AppendDiffLine(out, marker, line);
    start = end;
  }
  if (omitted > 0) {
    out +=
        "... [diff truncated: omitted " + std::to_string(omitted) + " lines]\n";
  }
}

std::string SanitizeDiffUtf8(std::string_view raw) {
  std::string valid = read_kernel::SanitizeUtf8(raw);
  if (valid.find('\0') == std::string::npos) return valid;
  std::string out;
  out.reserve(valid.size());
  for (const char ch : valid) {
    if (ch == '\0')
      out.append("\xEF\xBF\xBD");
    else
      out.push_back(ch);
  }
  return out;
}

struct UnifiedDiffResult {
  std::string diff{};
  std::optional<std::size_t> first_changed_line{};
};

UnifiedDiffResult MakeUnifiedDiff(std::string_view old_text,
                                  std::string_view new_text,
                                  std::string_view old_label,
                                  std::string_view new_label) {
  if (old_text == new_text) return {};

  // Narrow to changed line window with slack.
  const std::size_t common = std::min(old_text.size(), new_text.size());
  std::size_t prefix = 0;
  while (prefix < common && old_text[prefix] == new_text[prefix]) ++prefix;
  std::size_t lo = prefix;
  while (lo > 0 && old_text[lo - 1] != '\n') --lo;
  for (std::size_t i = 0; i < kWindowSlackLines && lo > 0; ++i) {
    --lo;
    while (lo > 0 && old_text[lo - 1] != '\n') --lo;
  }
  const auto base = static_cast<std::size_t>(
      std::count(old_text.begin(),
                 old_text.begin() + static_cast<std::ptrdiff_t>(lo), '\n'));
  std::size_t suffix = 0;
  while (suffix < common - lo && old_text[old_text.size() - 1 - suffix] ==
                                     new_text[new_text.size() - 1 - suffix]) {
    ++suffix;
  }
  std::size_t a_hi = old_text.size(), b_hi = new_text.size();
  if (const std::size_t nl = suffix > 0
                                 ? old_text.find('\n', old_text.size() - suffix)
                                 : std::string_view::npos;
      nl != std::string_view::npos) {
    std::size_t hi = nl + 1;
    for (std::size_t i = 0; i < kWindowSlackLines && hi < old_text.size();
         ++i) {
      const std::size_t end = old_text.find('\n', hi);
      hi = end == std::string_view::npos ? old_text.size() : end + 1;
    }
    a_hi = hi;
    b_hi = new_text.size() - (old_text.size() - hi);
  }

  const std::string_view a_slice = old_text.substr(lo, a_hi - lo);
  const std::string_view b_slice = new_text.substr(lo, b_hi - lo);
  std::string out = "--- " + std::string{old_label} + "\n+++ " +
                    std::string{new_label} + "\n";

  if (a_slice.size() > kDiffMaxWindowBytes ||
      b_slice.size() > kDiffMaxWindowBytes) {
    out += "@@ -";
    AppendRange(out, base, CountRegionLines(a_slice));
    out += " +";
    AppendRange(out, base, CountRegionLines(b_slice));
    out += " @@\n";
    AppendRegionLinesBounded(out, '-', a_slice, kDiffMaxOutputBytes / 2u);
    AppendRegionLinesBounded(out, '+', b_slice, kDiffMaxOutputBytes / 2u);
    const std::size_t first_line =
        1U + static_cast<std::size_t>(std::count(
                 old_text.begin(),
                 old_text.begin() + static_cast<std::ptrdiff_t>(prefix), '\n'));
    return UnifiedDiffResult{.diff = SanitizeDiffUtf8(out),
                             .first_changed_line = first_line};
  }

  const DiffSide a = BuildSide(a_slice);
  const DiffSide b = BuildSide(b_slice);
  DiffContext ctx{
      .a = &a,
      .b = &b,
      .a_changed = std::vector<std::uint8_t>(a.count + 1, 0),
      .b_changed = std::vector<std::uint8_t>(b.count + 1, 0),
      .kvf = std::vector<std::ptrdiff_t>(2 * kRegionStepsMax + 3, 0),
      .kvb = std::vector<std::ptrdiff_t>(2 * kRegionStepsMax + 3, 0),
  };
  DiffRegion(ctx, 0, a.count, 0, b.count);
  SlideRuns(a, ctx.a_changed);
  SlideRuns(b, ctx.b_changed);

  struct ChangeSpan {
    std::size_t a_start, a_lines, b_start, b_lines;
  };
  std::vector<ChangeSpan> changes;
  for (std::size_t i = 0, j = 0; i < a.count || j < b.count;) {
    if ((i < a.count && ctx.a_changed[i] != 0) ||
        (j < b.count && ctx.b_changed[j] != 0)) {
      const std::size_t as = i, bs = j;
      while (i < a.count && ctx.a_changed[i] != 0) ++i;
      while (j < b.count && ctx.b_changed[j] != 0) ++j;
      changes.push_back({as, i - as, bs, j - bs});
    } else {
      ++i;
      ++j;
    }
  }

  for (std::size_t group = 0; group < changes.size();) {
    std::size_t last = group;
    while (last + 1 < changes.size() &&
           changes[last + 1].a_start -
                   (changes[last].a_start + changes[last].a_lines) <=
               2 * kDiffContextLines) {
      ++last;
    }
    const std::size_t a_end = changes[last].a_start + changes[last].a_lines;
    const std::size_t b_end = changes[last].b_start + changes[last].b_lines;
    const std::size_t ha_lo = changes[group].a_start > kDiffContextLines
                                  ? changes[group].a_start - kDiffContextLines
                                  : 0;
    const std::size_t ha_hi = std::min(a.count, a_end + kDiffContextLines);
    const std::size_t hb_lo =
        changes[group].b_start - (changes[group].a_start - ha_lo);
    const std::size_t hb_hi = b_end + (ha_hi - a_end);

    out += "@@ -";
    AppendRange(out, base + ha_lo, ha_hi - ha_lo);
    out += " +";
    AppendRange(out, base + hb_lo, hb_hi - hb_lo);
    out += " @@\n";

    std::size_t i = ha_lo;
    for (std::size_t c = group; c <= last; ++c) {
      for (; i < changes[c].a_start; ++i) AppendDiffLine(out, ' ', a.Line(i));
      for (; i < changes[c].a_start + changes[c].a_lines; ++i) {
        AppendDiffLine(out, '-', a.Line(i));
      }
      for (std::size_t j = changes[c].b_start;
           j < changes[c].b_start + changes[c].b_lines; ++j) {
        AppendDiffLine(out, '+', b.Line(j));
      }
    }
    for (; i < ha_hi; ++i) AppendDiffLine(out, ' ', a.Line(i));
    group = last + 1;
  }
  std::optional<std::size_t> first_line;
  if (!changes.empty()) {
    first_line = base + changes.front().b_start + 1U;
  }
  return UnifiedDiffResult{.diff = SanitizeDiffUtf8(out),
                           .first_changed_line = first_line};
}

}  // namespace

pike::Result<ApprovedTarget> InspectWriteTarget(const std::string& resolved,
                                                std::string_view display_path) {
  ApprovedTarget target{.resolved_path = resolved};
  struct stat st{};
  if (::stat(resolved.c_str(), &st) == 0) {
    if (!S_ISREG(st.st_mode)) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot access '" + std::string{display_path} +
                            "': not a regular file");
    }
    target.authorized_identity = IdentityOf(st);
  } else if (errno != ENOENT) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  std::optional<std::string> canonical = CanonicalizePathFailClosed(resolved);
  if (!canonical.has_value()) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot resolve '" + std::string{display_path} + "'");
  }
  target.write_target = std::move(*canonical);
  return target;
}

ToolOutcome ExecuteRead(const ToolCallRequest& request, const ReadArgs& args,
                        const std::string& resolved,
                        const ReadExecutionOptions& options,
                        pike::CancelToken cancel_token) {
  const read_kernel::StopCheck stop = [cancel_token]() noexcept {
    return cancel_token.IsCancelled();
  };
  if (read_kernel::IsStopped(stop)) {
    return FailOutcome(request, read_kernel::RenderReadError(
                                    read_kernel::Cancelled{}, args.path));
  }
  const std::int64_t effective_offset = args.offset.value_or(1);
  std::uint64_t effective_limit =
      args.limit.value_or(read_kernel::kDefaultLineLimit);
  std::optional<std::uint64_t> effective_max_chars = options.max_chars;
  const bool is_direct_model_read = !options.structured_content &&
                                    !options.raw_script_text &&
                                    !options.max_chars.has_value();
  if (is_direct_model_read && !args.limit.has_value() &&
      (effective_offset == 1 || effective_offset == 0)) {
    struct stat st{};
    if (::stat(resolved.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_size > 0 &&
        static_cast<std::uint64_t>(st.st_size) >
            read_kernel::kBlindLargeFileThresholdBytes) {
      effective_limit = read_kernel::kBlindLargeFilePreviewLines;
      effective_max_chars = read_kernel::kBlindLargeFilePreviewMaxChars;
    }
  }
  if (args.column_offset.has_value() && effective_offset < 1) {
    return FailOutcome(
        request,
        pike::MakeError(pike::ErrorCode::kInvalidArgument,
                        "read: column_offset requires a forward offset"));
  }
  const read_kernel::ReadRequest kernel_req{
      .display_path = args.path,
      .offset = effective_offset,
      .column_offset = args.column_offset.value_or(0U),
      .limit = effective_limit,
      .max_chars = effective_max_chars,
      .anchored = args.anchored,
  };
  auto projected = read_kernel::ReadFromPath(
      resolved, kernel_req,
      read_kernel::ReadCapabilities{
          .auto_resize_images = options.auto_resize_images,
          .max_image_dimension = options.max_image_dimension.value_or(
              read_kernel::kAutoResizeMaxDimension),
          .max_image_base64_bytes = options.max_image_base64_bytes.value_or(
              read_kernel::kAutoResizeMaxBase64Bytes),
      },
      stop);
  if (!projected.has_value()) {
    return FailOutcome(
        request, read_kernel::RenderReadError(projected.error(), args.path));
  }
  auto model_view =
      options.structured_content
          ? read_kernel::RenderScriptReadJson(*projected, kernel_req)
          : (options.raw_script_text
                 ? read_kernel::RenderScriptReadRawText(*projected, kernel_req)
                 : read_kernel::RenderModelView(*projected, kernel_req));
  if (!model_view.has_value()) {
    return FailOutcome(request, std::move(model_view.error()));
  }
  auto structured_json =
      read_kernel::RenderStructuredJson(*projected, kernel_req);
  if (!structured_json.has_value()) {
    return FailOutcome(request, std::move(structured_json.error()));
  }

  ToolOutcome outcome = OkOutcome(request, *model_view);
  if (const auto* image =
          std::get_if<read_kernel::ImageProjection>(&projected->content)) {
    outcome.content_blocks.push_back(
        pike::ai::TextBlock{.text = std::move(*model_view)});
    outcome.content_blocks.push_back(pike::ai::ImageBlock{
        .data = pike::Base64Encode(std::span<const std::uint8_t>{
            reinterpret_cast<const std::uint8_t*>(image->bytes.data()),
            image->bytes.size()}),
        .mime_type = std::string{read_kernel::ImageMimeName(image->mime)},
    });
  } else if (const auto* pdf =
                 std::get_if<read_kernel::PdfProjection>(&projected->content)) {
    std::string filename =
        std::filesystem::path{args.path}.filename().generic_string();
    if (filename.empty()) filename = args.path;
    outcome.content_blocks.push_back(
        pike::ai::TextBlock{.text = std::move(*model_view)});
    outcome.content_blocks.push_back(pike::ai::DocumentBlock{
        .media_type = "application/pdf",
        .data_base64 = pike::Base64Encode(std::span<const std::uint8_t>{
            reinterpret_cast<const std::uint8_t*>(pdf->bytes.data()),
            pdf->bytes.size()}),
        .filename = std::move(filename),
        .page_count = pdf->page_count,
    });
  }
  outcome.structured_json = std::move(*structured_json);
  return outcome;
}

ToolOutcome FailUnpublished(const ToolCallRequest& request, pike::Error err) {
  return FailOutcome(request, std::move(err), {},
                     ToolEffect::kDefinitelyNoEffect);
}

ToolOutcome ExecuteWrite(const ToolCallRequest& request, const WriteArgs& args,
                         const ApprovedTarget& target,
                         pike::CancelToken cancel_token) {
  if (cancel_token.IsCancelled()) {
    return FailUnpublished(request, pike::MakeError(pike::ErrorCode::kCancelled,
                                                    "Operation aborted"));
  }
  if (pike::Status st = CheckStillApproved(target, args.path);
      !st.has_value()) {
    return FailUnpublished(request, std::move(st.error()));
  }
  if (pike::Status st = pike::MakeDirectories(
          pike::DirectoryOfPath(target.write_target), 0755, false, "directory");
      !st.has_value()) {
    return FailUnpublished(request, std::move(st.error()));
  }
  if (pike::Status st = WriteFileAtomicallyWithIdentity(
          target.write_target, args.content, 0644, target.authorized_identity,
          cancel_token);
      !st.has_value()) {
    return FailUnpublished(request, std::move(st.error()));
  }
  return OkOutcome(
      request,
      "wrote " + std::to_string(args.content.size()) + " bytes to " + args.path,
      ToolEffect::kTookEffect);
}

ToolOutcome ExecuteEdit(const ToolCallRequest& request, const EditArgs& args,
                        const ApprovedTarget& target,
                        std::size_t max_read_bytes,
                        pike::CancelToken cancel_token) {
  if (cancel_token.IsCancelled()) {
    return FailUnpublished(request, pike::MakeError(pike::ErrorCode::kCancelled,
                                                    "Operation aborted"));
  }
  if (pike::Status st = CheckStillApproved(target, args.path);
      !st.has_value()) {
    return FailUnpublished(request, std::move(st.error()));
  }
  auto snapshot = ReadWholeFile(target.write_target, max_read_bytes,
                                target.authorized_identity);
  if (!snapshot.has_value()) {
    return FailUnpublished(request, std::move(snapshot.error()));
  }
  auto planned = !args.line_edits.empty()
                     ? BuildLineEditPlan(snapshot->data, args.line_edits,
                                         args.path, args.snapshot.value_or(""))
                     : BuildEditPlan(snapshot->data, args.edits, args.path);
  if (!planned.has_value()) {
    return FailUnpublished(request, std::move(planned.error()));
  }
  if (pike::Status st = WriteFileAtomicallyWithIdentity(
          target.write_target, planned->updated, 0644, snapshot->identity,
          cancel_token);
      !st.has_value()) {
    return FailUnpublished(request, std::move(st.error()));
  }

  UnifiedDiffResult diff_res = MakeUnifiedDiff(
      planned->old_text, planned->new_text, "a/" + args.path, "b/" + args.path);

  std::string summary = "edited " + args.path;
  std::vector<std::string> notes;
  if (planned->edit_count > 1U) {
    notes.push_back(std::to_string(planned->edit_count) + " edits");
  }
  if (planned->used_indent_shift || planned->used_fuzzy) {
    if (diff_res.first_changed_line.has_value()) {
      notes.push_back("at line " +
                      std::to_string(*diff_res.first_changed_line));
    }
    notes.push_back(planned->used_indent_shift
                        ? "matched with normalized indentation"
                        : "matched with fuzzy whitespace/punctuation");
  }
  if (!notes.empty()) {
    summary += " (";
    for (std::size_t i = 0U; i < notes.size(); ++i) {
      if (i > 0U) summary += ", ";
      summary += notes[i];
    }
    summary += ")";
  }
  ToolOutcome outcome =
      OkOutcome(request, std::move(summary), ToolEffect::kTookEffect);
  if (!diff_res.diff.empty()) {
    pike::json::Writer w;
    w.BeginObject();
    w.Field("diff", diff_res.diff);
    if (diff_res.first_changed_line.has_value()) {
      w.Field("first_changed_line",
              static_cast<std::int64_t>(*diff_res.first_changed_line));
    }
    w.EndObject();
    outcome.structured_json = w.Finish();
  }
  return outcome;
}

MultiFileOutcome ExecuteReadMany(const ToolCallRequest& request,
                                 const ReadManyArgs& args,
                                 std::span<const std::string> resolved_paths,
                                 pike::CancelToken cancel_token) {
  const read_kernel::StopCheck stop = [cancel_token]() noexcept {
    return cancel_token.IsCancelled();
  };
  auto aborted = [&]() {
    return MultiFileOutcome{
        .outcome = FailOutcome(
            request,
            pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"))};
  };
  if (read_kernel::IsStopped(stop)) {
    return aborted();
  }
  std::vector<std::string> observed;
  observed.reserve(resolved_paths.size());
  const std::int64_t line_offset = args.offset.value_or(1);
  const std::uint64_t line_limit =
      args.limit.value_or(read_kernel::kDefaultLineLimit);
  const bool has_pattern = args.pattern.has_value() && !args.pattern->empty();
  const std::string_view pattern_sv =
      has_pattern ? std::string_view{*args.pattern} : std::string_view{};
  std::uint64_t ok_count = 0U;
  std::uint64_t error_count = 0U;

  pike::json::Writer w;
  w.BeginObject();
  w.Key("files");
  w.BeginArray();
  for (std::size_t i = 0U; i < args.paths.size(); ++i) {
    const std::string& raw_path = args.paths[i];
    const std::string& resolved = resolved_paths[i];
    if (read_kernel::IsStopped(stop)) {
      return aborted();
    }
    const read_kernel::ReadRequest kernel_req{
        .display_path = raw_path,
        .offset = line_offset,
        .limit = line_limit,
        .max_chars = read_kernel::kNestedReadMaxChars,
    };
    auto projected = read_kernel::ReadFromPath(
        resolved, kernel_req, read_kernel::ReadCapabilities{}, stop);
    if (!projected.has_value()) {
      ++error_count;
      const pike::Error err =
          read_kernel::RenderReadError(projected.error(), raw_path);
      w.BeginObject();
      w.Field("path", raw_path);
      w.Field("ok", false);
      w.Field("error", err.message);
      w.EndObject();
      continue;
    }
    if (has_pattern) {
      if (const auto* text =
              std::get_if<read_kernel::TextProjection>(&projected->content)) {
        ++ok_count;
        observed.push_back(resolved);
        w.BeginObject();
        w.Field("ok", true);
        w.Field("path", !projected->resolved_display_path.empty()
                            ? std::string_view{projected->resolved_display_path}
                            : std::string_view{raw_path});
        w.Field("kind", "file");
        w.OptField("total_lines", text->total_lines);
        w.BeginArray("matches");
        std::uint64_t match_count = 0U;
        for (const read_kernel::LineSlice& line : text->page.lines) {
          const std::string_view line_sv =
              std::string_view{text->page.arena}.substr(line.byte_offset,
                                                        line.byte_len);
          if (line_sv.find(pattern_sv) != std::string_view::npos) {
            ++match_count;
            w.BeginObject();
            w.Field("line", line.line_number);
            w.Field("text", line_sv);
            w.EndObject();
          }
        }
        w.EndArray();
        w.Field("match_count", match_count);
        w.Field("truncated",
                text->has_more ||
                    std::ranges::any_of(
                        text->page.lines, [](const read_kernel::LineSlice& l) {
                          return l.soft_truncated_kept_chars > 0U;
                        }));
        w.EndObject();
        continue;
      }
    }
    auto rendered = read_kernel::RenderScriptReadJson(*projected, kernel_req);
    if (!rendered.has_value() || rendered->size() < 2U ||
        rendered->front() != '{') {
      ++error_count;
      w.BeginObject();
      w.Field("path", raw_path);
      w.Field("ok", false);
      w.Field("error", rendered.has_value() ? std::string{"invalid read json"}
                                            : rendered.error().message);
      w.EndObject();
      continue;
    }
    ++ok_count;
    observed.push_back(resolved);
    std::string entry;
    entry.reserve(rendered->size() + 12U);
    entry.append(R"({"ok":true,)");
    entry.append(rendered->data() + 1U, rendered->size() - 1U);
    w.Elem(pike::json::RawJson{std::move(entry)});
  }
  w.EndArray();
  w.Field("ok_count", ok_count);
  w.Field("error_count", error_count);
  w.EndObject();
  return {.outcome = OkOutcome(request, w.Finish()),
          .observed_paths = std::move(observed)};
}

namespace {

struct PlannedFileEdit {
  std::string display_path{};
  std::string resolved_path{};
  std::string write_target{};
  std::string updated{};
  std::optional<DeviceInode> identity{};
  std::size_t edit_count{0};
  bool create_parents{false};
};

pike::Result<PlannedFileEdit> PlanEditManyEntry(const EditManyFileEntry& entry,
                                                const ApprovedTarget& target,
                                                std::size_t max_read_bytes) {
  PIKE_TRY(CheckStillApproved(target, entry.path));
  const std::string& write_target = target.write_target;
  struct stat st{};
  if (entry.content.has_value()) {
    if (::lstat(write_target.c_str(), &st) == 0) {
      if (!S_ISREG(st.st_mode)) {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "cannot write '" + entry.path + "': not a regular file");
      }
      if (!target.authorized_identity.has_value() ||
          !MatchesIdentity(st, *target.authorized_identity)) {
        return std::unexpected(TargetChanged("write", entry.path));
      }
      return PlannedFileEdit{
          .display_path = entry.path,
          .resolved_path = target.resolved_path,
          .write_target = write_target,
          .updated = *entry.content,
          .identity = IdentityOf(st),
          .edit_count = 1U,
          .create_parents = false,
      };
    }
    if (errno == ENOENT) {
      if (target.authorized_identity.has_value()) {
        return std::unexpected(TargetChanged("write", entry.path));
      }
      return PlannedFileEdit{
          .display_path = entry.path,
          .resolved_path = target.resolved_path,
          .write_target = write_target,
          .updated = *entry.content,
          .identity = std::nullopt,
          .edit_count = 1U,
          .create_parents = true,
      };
    }
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "cannot stat '" + entry.path + "': " + std::strerror(errno));
  }
  PIKE_ASSIGN_OR_RETURN(
      auto snapshot,
      ReadWholeFile(write_target, max_read_bytes, target.authorized_identity));
  PIKE_ASSIGN_OR_RETURN(auto planned,
                        BuildEditPlan(snapshot.data, entry.edits, entry.path));
  return PlannedFileEdit{
      .display_path = entry.path,
      .resolved_path = target.resolved_path,
      .write_target = write_target,
      .updated = std::move(planned.updated),
      .identity = snapshot.identity,
      .edit_count = planned.edit_count,
      .create_parents = false,
  };
}

pike::Status CommitPlannedFileEdit(const PlannedFileEdit& p,
                                   pike::CancelToken cancel_token) {
  if (p.create_parents) {
    const std::string parent_dir = pike::DirectoryOfPath(p.write_target);
    if (!parent_dir.empty()) {
      std::error_code ec;
      std::filesystem::create_directories(std::filesystem::path{parent_dir},
                                          ec);
      if (ec) {
        return pike::Fail(pike::ErrorCode::kIoError,
                          "cannot create parent directory for '" +
                              p.display_path + "': " + ec.message());
      }
    }
  }
  return WriteFileAtomicallyWithIdentity(p.write_target, p.updated, 0644,
                                         p.identity, cancel_token);
}

std::string JoinPlanPaths(std::span<const PlannedFileEdit> plans) {
  if (plans.empty()) return "none";
  std::string out;
  for (std::size_t i = 0U; i < plans.size(); ++i) {
    if (i > 0U) out += ", ";
    out += plans[i].display_path;
  }
  return out;
}

std::string FormatEditManyPartialFailure(std::span<const PlannedFileEdit> plans,
                                         std::size_t failed_index,
                                         std::string_view cause) {
  return std::string{cause} +
         "; edit_many stopped without rollback (written: " +
         JoinPlanPaths(plans.first(failed_index)) +
         "; unwritten: " + JoinPlanPaths(plans.subspan(failed_index)) +
         "; unknown: none)";
}

}  // namespace

MultiFileOutcome ExecuteEditMany(const ToolCallRequest& request,
                                 const EditManyArgs& args,
                                 std::span<const ApprovedTarget> targets,
                                 std::size_t max_read_bytes,
                                 pike::CancelToken cancel_token) {
  auto fail = [&](pike::Error err) {
    return MultiFileOutcome{.outcome =
                                FailOutcome(request, std::move(err), {},
                                            ToolEffect::kDefinitelyNoEffect)};
  };
  std::vector<PlannedFileEdit> plans;
  plans.reserve(args.files.size());
  std::unordered_set<std::string> seen_targets;

  for (std::size_t i = 0U; i < args.files.size(); ++i) {
    const EditManyFileEntry& entry = args.files[i];
    const ApprovedTarget& target = targets[i];
    if (!seen_targets.insert(target.write_target).second) {
      return fail(pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                                  "edit_many: duplicate target path '" +
                                      entry.path +
                                      "'; combine edits for the same file"));
    }
    auto planned = PlanEditManyEntry(entry, target, max_read_bytes);
    if (!planned.has_value()) {
      return fail(std::move(planned.error()));
    }
    plans.push_back(std::move(*planned));
  }

  std::uint64_t total_edits = 0U;
  pike::json::Writer w;
  w.BeginObject();
  w.Key("edited");
  w.BeginArray();
  std::uint64_t edited_files = 0U;
  std::vector<std::string> observed;
  observed.reserve(plans.size());
  for (std::size_t i = 0U; i < plans.size(); ++i) {
    const PlannedFileEdit& p = plans[i];
    if (pike::Status st = CommitPlannedFileEdit(p, cancel_token);
        !st.has_value()) {
      pike::Error err = std::move(st.error());
      const pike::ai::ToolEffect effect =
          i > 0U ? ToolEffect::kTookEffect : ToolEffect::kDefinitelyNoEffect;
      if (!(err.code == pike::ErrorCode::kCancelled && i == 0U)) {
        err.message = FormatEditManyPartialFailure(plans, i, err.message);
      }
      return {.outcome = FailOutcome(request, std::move(err), {}, effect),
              .observed_paths = std::move(observed)};
    }
    ++edited_files;
    observed.push_back(p.resolved_path);
    total_edits += static_cast<std::uint64_t>(p.edit_count);
    w.BeginObject();
    w.Field("path", p.display_path);
    w.Field("edits", static_cast<std::uint64_t>(p.edit_count));
    w.EndObject();
  }
  w.EndArray();
  w.Field("total_files", edited_files);
  w.Field("total_edits", total_edits);
  w.EndObject();
  return {.outcome = OkOutcome(request, w.Finish(), ToolEffect::kTookEffect),
          .observed_paths = std::move(observed)};
}

}  // namespace pike::tools::detail
