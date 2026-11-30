#include "ReadInternal.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/support/Utf8.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::read_kernel {

namespace {

constexpr std::int64_t kNanosPerSecond = 1'000'000'000LL;
constexpr std::size_t kMaxSuggestions = 3U;

struct DirCloser {
  void operator()(DIR* d) const noexcept {
    if (d != nullptr) {
      (void)::closedir(d);
    }
  }
};
using UniqueDir = std::unique_ptr<DIR, DirCloser>;

struct DirectoryEntry {
  std::string name{};
  FileKind kind{FileKind::kUnknown};
};

FileKind ClassifyMode(mode_t mode) noexcept {
  if (S_ISREG(mode)) return FileKind::kRegular;
  if (S_ISDIR(mode)) return FileKind::kDirectory;
  if (S_ISFIFO(mode)) return FileKind::kFifo;
  if (S_ISSOCK(mode)) return FileKind::kSocket;
  if (S_ISCHR(mode)) return FileKind::kCharDevice;
  if (S_ISBLK(mode)) return FileKind::kBlockDevice;
  return FileKind::kUnknown;
}

FileIdentity IdentityFromStat(const struct stat& st) noexcept {
  return FileIdentity{
      .dev = static_cast<std::uint64_t>(st.st_dev),
      .ino = static_cast<std::uint64_t>(st.st_ino),
      .size = st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0U,
      .mtime_ns =
          static_cast<std::int64_t>(st.st_mtim.tv_sec) * kNanosPerSecond +
          static_cast<std::int64_t>(st.st_mtim.tv_nsec),
  };
}

std::string ResolveCanonicalPathFromFd(int fd, const std::string& fallback) {
  std::array<char, PATH_MAX> buf{};
  const std::string proc = "/proc/self/fd/" + std::to_string(fd);
  if (const ssize_t n = ::readlink(proc.c_str(), buf.data(), buf.size() - 1U);
      n > 0 && buf[0] == '/') {
    return std::string{buf.data(), static_cast<std::size_t>(n)};
  }
  if (::realpath(fallback.c_str(), buf.data()) != nullptr) {
    return std::string{buf.data()};
  }
  return fallback;
}

class OsByteSource {
 public:
  OsByteSource(pike::UniqueFd fd, FileIdentity id, std::string canon) noexcept
      : fd_(std::move(fd)),
        initial_identity_(id),
        canonical_path_(std::move(canon)) {}

  [[nodiscard]] std::expected<FileIdentity, ReadError> Stat() const {
    if (!fd_) return std::unexpected(IoError{.err_no = EBADF});
    struct stat st{};
    if (::fstat(fd_.Get(), &st) != 0) {
      return std::unexpected(IoError{.err_no = errno});
    }
    return IdentityFromStat(st);
  }

  [[nodiscard]] std::expected<std::size_t, ReadError> ReadAt(
      std::uint64_t offset, std::span<std::byte> buf) const {
    if (!fd_) return std::unexpected(IoError{.err_no = EBADF});
    if (buf.empty()) return std::size_t{0};
    if (offset >
        static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
      return std::unexpected(IoError{.err_no = EINVAL});
    }
    for (;;) {
      const ssize_t n = ::pread(fd_.Get(), buf.data(), buf.size(),
                                static_cast<off_t>(offset));
      if (n >= 0) return static_cast<std::size_t>(n);
      if (errno != EINTR) return std::unexpected(IoError{.err_no = errno});
    }
  }

  pike::UniqueFd fd_{};
  FileIdentity initial_identity_{};
  std::string canonical_path_{};
};

bool DirEntryLess(const DirectoryEntry& a, const DirectoryEntry& b) noexcept {
  const bool a_dir = (a.kind == FileKind::kDirectory);
  const bool b_dir = (b.kind == FileKind::kDirectory);
  if (a_dir != b_dir) return a_dir;
  const std::size_t n = std::min(a.name.size(), b.name.size());
  for (std::size_t i = 0U; i < n; ++i) {
    const auto lc = static_cast<unsigned char>(
        std::tolower(static_cast<unsigned char>(a.name[i])));
    const auto rc = static_cast<unsigned char>(
        std::tolower(static_cast<unsigned char>(b.name[i])));
    if (lc != rc) return lc < rc;
  }
  return a.name.size() != b.name.size() ? a.name.size() < b.name.size()
                                        : a.name < b.name;
}

class OsDirectorySource {
 public:
  OsDirectorySource(pike::UniqueFd fd, FileIdentity id,
                    std::string canon) noexcept
      : fd_(std::move(fd)),
        initial_identity_(id),
        canonical_path_(std::move(canon)) {}

  [[nodiscard]] std::expected<std::vector<DirectoryEntry>, ReadError>
  ListEntries(const StopCheck& stop, std::size_t max_entries = 0U,
              bool sort_entries = true) const {
    if (!fd_) return std::unexpected(IoError{.err_no = EBADF});
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    const int raw_dup = ::fcntl(fd_.Get(), F_DUPFD_CLOEXEC, 0);
    if (raw_dup < 0) return std::unexpected(IoError{.err_no = errno});
    pike::UniqueFd dup_fd{raw_dup};
    if (::lseek(dup_fd.Get(), 0, SEEK_SET) < 0 && errno != ESPIPE) {
      return std::unexpected(IoError{.err_no = errno});
    }
    UniqueDir dir{::fdopendir(dup_fd.Get())};
    if (!dir) return std::unexpected(IoError{.err_no = errno});
    (void)dup_fd.Release();

    auto stat_entry = [&](const char* name) -> FileKind {
      struct stat st{};
      return ::fstatat(fd_.Get(), name, &st, 0) == 0 ? ClassifyMode(st.st_mode)
                                                     : FileKind::kUnknown;
    };

    std::vector<DirectoryEntry> entries;
    std::size_t seen = 0U;
    for (;;) {
      if ((seen & 255U) == 0U && IsStopped(stop)) {
        return std::unexpected(Cancelled{});
      }
      if (max_entries > 0U && entries.size() >= max_entries) break;
      errno = 0;
      const struct dirent* ent = ::readdir(dir.get());
      if (ent == nullptr) {
        if (errno != 0) return std::unexpected(IoError{.err_no = errno});
        break;
      }
      ++seen;
      const std::string_view name{ent->d_name};
      if (name == "." || name == "..") continue;
      FileKind kind = FileKind::kUnknown;
      switch (ent->d_type) {
        case DT_REG:
          kind = FileKind::kRegular;
          break;
        case DT_DIR:
          kind = FileKind::kDirectory;
          break;
        case DT_FIFO:
          kind = FileKind::kFifo;
          break;
        case DT_SOCK:
          kind = FileKind::kSocket;
          break;
        case DT_CHR:
          kind = FileKind::kCharDevice;
          break;
        case DT_BLK:
          kind = FileKind::kBlockDevice;
          break;
        default:
          kind = stat_entry(ent->d_name);
          break;
      }
      entries.push_back(
          DirectoryEntry{.name = std::string{name}, .kind = kind});
    }
    if (sort_entries) std::sort(entries.begin(), entries.end(), DirEntryLess);
    return entries;
  }

  pike::UniqueFd fd_{};
  FileIdentity initial_identity_{};
  std::string canonical_path_{};
};

using AcquiredTarget = std::variant<OsByteSource, OsDirectorySource>;

std::expected<AcquiredTarget, ReadError> AcquireTarget(std::string_view path) {
  if (path.empty()) {
    return std::unexpected(
        InvalidArgument{.detail = "path must be a non-empty string"});
  }
  if (path.find('\0') != std::string_view::npos) {
    return std::unexpected(
        InvalidArgument{.detail = "path must not contain NUL bytes"});
  }
  const std::string path_str{path};
  int raw_fd = -1;
  for (;;) {
    raw_fd =
        ::open(path_str.c_str(), O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (raw_fd >= 0) break;
    if (errno == EINTR) continue;
    const int saved = errno;
    if (saved == ENOENT || saved == ENOTDIR) return std::unexpected(NotFound{});
    if (saved == EACCES || saved == EPERM) {
      return std::unexpected(PermissionDenied{});
    }
    if (saved == ENXIO || saved == EOPNOTSUPP) {
      struct stat st{};
      if (::stat(path_str.c_str(), &st) == 0) {
        const FileKind k = ClassifyMode(st.st_mode);
        if (k != FileKind::kRegular && k != FileKind::kDirectory) {
          return std::unexpected(UnsupportedFileKind{.kind = k});
        }
      }
    }
    return std::unexpected(IoError{.err_no = saved});
  }
  pike::UniqueFd fd{raw_fd};
  struct stat st{};
  if (::fstat(fd.Get(), &st) != 0) {
    return std::unexpected(IoError{.err_no = errno});
  }
  const FileKind kind = ClassifyMode(st.st_mode);
  if (kind == FileKind::kRegular) {
    const std::string canon = ResolveCanonicalPathFromFd(fd.Get(), path_str);
    return AcquiredTarget{
        OsByteSource{std::move(fd), IdentityFromStat(st), canon}};
  }
  if (kind == FileKind::kDirectory) {
    const std::string canon = ResolveCanonicalPathFromFd(fd.Get(), path_str);
    return AcquiredTarget{
        OsDirectorySource{std::move(fd), IdentityFromStat(st), canon}};
  }
  return std::unexpected(UnsupportedFileKind{.kind = kind});
}

// --- Read Path Recovery ---

std::pair<std::string_view, std::string_view> SplitParentAndBase(
    std::string_view path) noexcept {
  while (path.size() > 1U && path.ends_with('/')) path.remove_suffix(1U);
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string_view::npos) return {".", path};
  if (slash == 0U) return {"/", path.substr(1U)};
  return {path.substr(0U, slash), path.substr(slash + 1U)};
}

std::string JoinDirAndName(std::string_view dir, std::string_view name) {
  if (dir.empty() || dir == ".") return std::string{name};
  if (dir == "/") return "/" + std::string{name};
  std::string out{dir};
  if (out.back() != '/') out.push_back('/');
  out.append(name);
  return out;
}

std::string_view StemOf(std::string_view name) noexcept {
  const std::size_t dot = name.find_last_of('.');
  return (dot == std::string_view::npos || dot == 0U) ? name
                                                      : name.substr(0U, dot);
}

std::size_t EditDistance(std::string_view a, std::string_view b) {
  std::vector<std::size_t> prev(b.size() + 1U), cur(b.size() + 1U);
  for (std::size_t j = 0U; j <= b.size(); ++j) prev[j] = j;
  for (std::size_t i = 1U; i <= a.size(); ++i) {
    cur[0] = i;
    for (std::size_t j = 1U; j <= b.size(); ++j) {
      cur[j] = std::min({prev[j] + 1U, cur[j - 1U] + 1U,
                         prev[j - 1U] + (a[i - 1U] == b[j - 1U] ? 0U : 1U)});
    }
    std::swap(prev, cur);
  }
  return prev[b.size()];
}

std::string CanonicalizeFilename(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  for (std::size_t i = 0U; i < name.size();) {
    const std::size_t start = i;
    char32_t cp = 0U;
    if (!pike::utf8::DecodeNext(name, i, cp)) {
      out.push_back(name[i++]);
      continue;
    }
    if (cp == 0x00A0U || cp == 0x202FU || cp == 0x3000U ||
        (cp >= 0x2000U && cp <= 0x200AU)) {
      out.push_back(' ');
    } else if (cp >= 0x2018U && cp <= 0x201BU) {
      out.push_back('\'');
    } else if (cp >= 0x201CU && cp <= 0x201FU) {
      out.push_back('"');
    } else if ((cp >= 0x2010U && cp <= 0x2015U) || cp == 0x2212U) {
      out.push_back('-');
    } else {
      out.append(name.substr(start, i - start));
    }
  }
  return out;
}

struct NotFoundRecovery {
  std::optional<std::pair<std::string, std::string>>
      recovered{};  // {resolved, display}
  std::string detail{};
};

std::expected<NotFoundRecovery, ReadError> RecoverNotFoundInParent(
    std::string_view resolved, std::string_view display,
    const StopCheck& stop) {
  if (IsStopped(stop)) return std::unexpected(Cancelled{});
  const auto [res_dir, res_base] = SplitParentAndBase(resolved);
  if (res_base.empty() || res_base == "." || res_base == "..") {
    return NotFoundRecovery{};
  }
  auto target = AcquireTarget(res_dir);
  if (!target.has_value()) return NotFoundRecovery{};
  const auto* dir = std::get_if<OsDirectorySource>(&(*target));
  if (dir == nullptr) return NotFoundRecovery{};
  auto listed = dir->ListEntries(stop, kMaxRecoveryScanEntries, false);
  if (!listed.has_value()) {
    if (std::holds_alternative<Cancelled>(listed.error())) {
      return std::unexpected(Cancelled{});
    }
    return NotFoundRecovery{};
  }
  const auto [disp_dir, disp_base] = SplitParentAndBase(display);
  (void)disp_base;

  // 1. Unique canonical look-alike regular-file sibling.
  const std::string target_canon = CanonicalizeFilename(res_base);
  std::optional<std::string> unique_match;
  bool ambiguous = false;
  for (const DirectoryEntry& e : *listed) {
    if (e.kind != FileKind::kRegular || e.name.empty() || e.name == res_base) {
      continue;
    }
    if (CanonicalizeFilename(e.name) == target_canon) {
      if (unique_match.has_value()) {
        ambiguous = true;
        break;
      }
      unique_match = e.name;
    }
  }
  if (!ambiguous && unique_match.has_value()) {
    return NotFoundRecovery{
        .recovered =
            std::pair{JoinDirAndName(res_dir, *unique_match),
                      SanitizeUtf8(JoinDirAndName(disp_dir, *unique_match))},
    };
  }

  // 2. Otherwise rank up to 3 similar siblings.
  const std::string req_lower = pike::ToLowerAscii(res_base);
  const std::string req_canon = CanonicalizeFilename(req_lower);
  const std::string_view wanted_stem = StemOf(req_lower);
  const std::size_t max_typos =
      wanted_stem.size() < 3U ? 0U : (wanted_stem.size() < 5U ? 1U : 2U);

  struct Ranked {
    std::string entry{};
    int rank{0};
    std::size_t dist{0};
  };
  std::vector<Ranked> scored;
  for (const DirectoryEntry& e : *listed) {
    if (e.name == res_base) continue;
    const std::string cand = pike::ToLowerAscii(e.name);
    const std::string_view cstem = StemOf(cand);
    int rank = 0;
    if (cand == req_lower || CanonicalizeFilename(cand) == req_canon) {
      rank = 1;
    } else if (cstem == wanted_stem) {
      rank = 2;
    } else if (std::min(cstem.size(), wanted_stem.size()) >= 3U &&
               (cand.find(req_lower) != std::string::npos ||
                req_lower.find(cand) != std::string::npos ||
                cstem.find(wanted_stem) != std::string::npos ||
                wanted_stem.find(cstem) != std::string::npos)) {
      rank = 3;
    } else if (max_typos > 0U) {
      const std::size_t diff = cstem.size() > wanted_stem.size()
                                   ? (cstem.size() - wanted_stem.size())
                                   : (wanted_stem.size() - cstem.size());
      if (diff <= max_typos && EditDistance(cstem, wanted_stem) <= max_typos) {
        rank = 4;
      }
    }
    if (rank > 0) {
      std::string label = SanitizeUtf8(e.name);
      if (e.kind == FileKind::kDirectory) label.push_back('/');
      scored.push_back(
          Ranked{std::move(label), rank, EditDistance(cand, req_lower)});
    }
  }
  if (scored.empty()) return NotFoundRecovery{};
  std::sort(scored.begin(), scored.end(), [](const Ranked& a, const Ranked& b) {
    return std::tie(a.rank, a.dist, a.entry) <
           std::tie(b.rank, b.dist, b.entry);
  });
  const std::string sanitized_dir = SanitizeUtf8(disp_dir);
  std::string detail = "Did you mean one of these?";
  for (std::size_t i = 0U; i < std::min(scored.size(), kMaxSuggestions); ++i) {
    detail += "\n  " + JoinDirAndName(sanitized_dir, scored[i].entry);
  }
  return NotFoundRecovery{.detail = std::move(detail)};
}

// --- Orchestration ---

ReadBudget BuildBudget(const ReadRequest& request) noexcept {
  return ReadBudget{
      .max_lines = request.limit,
      .max_chars = kDefaultMaxChars,
      .max_est_tokens = (kDefaultMaxChars + 3U) / 4U,
      .per_line_soft_cap = kDefaultPerLineSoftCap,
  };
}

std::expected<ReadOutcome, ReadError> ProjectDirectory(
    const OsDirectorySource& dir, const ReadRequest& request,
    const StopCheck& stop) {
  if (request.offset < 0) {
    return std::unexpected(InvalidArgument{
        .detail = "negative offset is not supported for directories",
    });
  }
  auto listed = dir.ListEntries(stop);
  if (!listed.has_value()) return std::unexpected(std::move(listed.error()));

  const ReadBudget budget = BuildBudget(request);
  const std::uint64_t total = listed->size();
  const auto start_idx = static_cast<std::uint64_t>(request.offset - 1);
  DirectoryProjection proj{.total_entries = total,
                           .requested_offset = request.offset};
  PageHasher hasher;

  if (total == 0U) {
    proj.past_end = (request.offset > 1);
    proj.stop = EmptyFile{};
  } else if (start_idx >= total) {
    proj.past_end = true;
    proj.stop = EndOfFile{};
  } else {
    proj.start_entry = static_cast<std::uint64_t>(request.offset);
    const std::uint64_t max_q = budget.max_est_tokens * 4U;
    std::uint64_t used_q = 0U;
    for (std::uint64_t idx = start_idx; idx < total; ++idx) {
      if (proj.entries.size() >= budget.max_lines) {
        proj.has_more = true;
        proj.stop = LineLimitReached{
            .next = ReadCursor{.offset = static_cast<std::int64_t>(idx + 1U)}};
        break;
      }
      const DirectoryEntry& raw = (*listed)[static_cast<std::size_t>(idx)];
      std::string entry = SanitizeUtf8(raw.name);
      if (raw.kind == FileKind::kDirectory) entry.push_back('/');
      const CodepointSlice m = MeasureUtf8Segment(entry);
      const std::uint64_t eq = m.token_quarters == 0U ? 1U : m.token_quarters;
      if (!proj.entries.empty() &&
          (proj.budget_used.chars + m.codepoints > budget.max_chars ||
           used_q + eq > max_q)) {
        proj.has_more = true;
        proj.stop = BudgetExhausted{
            .next = ReadCursor{.offset = static_cast<std::int64_t>(idx + 1U)}};
        break;
      }
      hasher.Update(entry);
      hasher.UpdateByte(0U);
      proj.entries.push_back(std::move(entry));
      ++proj.budget_used.lines;
      proj.budget_used.chars += m.codepoints;
      used_q += eq;
      proj.budget_used.est_tokens = (used_q + 3U) / 4U;
    }
  }
  proj.page_hash = hasher.Finalize();
  return ReadOutcome{
      .canonical_path = dir.canonical_path_,
      .file_kind = FileKind::kDirectory,
      .identity = dir.initial_identity_,
      .content = std::move(proj),
  };
}

std::expected<ReadOutcome, ReadError> ReadFromByteSourceImpl(
    ByteSourceView source, std::string canonical_path,
    const ReadRequest& raw_request, const ReadCapabilities& capabilities,
    const StopCheck& stop, std::optional<FileIdentity> precomputed_id) {
  if (IsStopped(stop)) return std::unexpected(Cancelled{});
  const ReadRequest request = NormalizeReadRequest(raw_request);

  FileIdentity initial_id{};
  if (precomputed_id.has_value()) {
    initial_id = *precomputed_id;
  } else {
    auto st = source.Stat();
    if (!st.has_value()) return std::unexpected(std::move(st.error()));
    initial_id = *st;
  }

  std::vector<std::byte> peek(kPeekChunkBytes);
  auto filled = ReadFullChunk(source, 0U, peek, stop);
  if (!filled.has_value()) return std::unexpected(std::move(filled.error()));
  peek.resize(*filled);

  return std::visit(
      pike::Overloaded{
          [&](const BinaryClass& bin) -> std::expected<ReadOutcome, ReadError> {
            return std::unexpected(BinaryFile{
                .size_bytes = initial_id.size,
                .detected_kind = bin.detected_kind,
            });
          },
          [&](const ImageClass& img) -> std::expected<ReadOutcome, ReadError> {
            auto proj = ProjectImage(source, initial_id, peek, img.mime,
                                     request.display_path, capabilities, stop);
            if (!proj.has_value()) {
              return std::unexpected(std::move(proj.error()));
            }
            return ReadOutcome{
                .canonical_path = std::move(canonical_path),
                .file_kind = FileKind::kRegular,
                .identity = proj->identity,
                .content = std::move(proj->image),
            };
          },
          [&](const TextClass& tc) -> std::expected<ReadOutcome, ReadError> {
            auto proj = ProjectText(source, initial_id, peek, tc, request,
                                    BuildBudget(request), stop);
            if (!proj.has_value()) {
              return std::unexpected(std::move(proj.error()));
            }
            auto post = source.Stat();
            if (!post.has_value()) {
              return std::unexpected(std::move(post.error()));
            }
            return ReadOutcome{
                .canonical_path = std::move(canonical_path),
                .file_kind = FileKind::kRegular,
                .identity = initial_id,
                .mutated_during_read = (*post != initial_id),
                .content = std::move(*proj),
            };
          },
      },
      ClassifyHeader(peek, initial_id.size));
}

}  // namespace

std::expected<std::size_t, ReadError> ReadFullChunk(ByteSourceView source,
                                                    std::uint64_t offset,
                                                    std::span<std::byte> buf,
                                                    const StopCheck& stop) {
  std::size_t filled = 0U;
  while (filled < buf.size()) {
    if (IsStopped(stop)) return std::unexpected(Cancelled{});
    auto n = source.ReadAt(offset + filled, buf.subspan(filled));
    if (!n.has_value()) return std::unexpected(std::move(n.error()));
    if (*n == 0U) break;
    filled += *n;
  }
  return filled;
}

std::expected<ReadOutcome, ReadError> ReadFromByteSourceView(
    ByteSourceView source, std::string canonical_path,
    const ReadRequest& request, const ReadCapabilities& capabilities,
    const StopCheck& stop) {
  return ReadFromByteSourceImpl(source, std::move(canonical_path), request,
                                capabilities, stop, std::nullopt);
}

std::expected<ReadOutcome, ReadError> ReadFromPath(
    std::string_view resolved_path, const ReadRequest& raw_request,
    const ReadCapabilities& capabilities, const StopCheck& stop) {
  if (IsStopped(stop)) return std::unexpected(Cancelled{});
  ReadRequest request = NormalizeReadRequest(raw_request);

  std::string recovered_display;
  auto acquired = AcquireTarget(resolved_path);
  if (!acquired.has_value()) {
    if (!std::holds_alternative<NotFound>(acquired.error())) {
      return std::unexpected(std::move(acquired.error()));
    }
    auto rec =
        RecoverNotFoundInParent(resolved_path, request.display_path, stop);
    if (!rec.has_value()) return std::unexpected(std::move(rec.error()));
    if (rec->recovered.has_value()) {
      auto retry = AcquireTarget(rec->recovered->first);
      if (retry.has_value() && std::holds_alternative<OsByteSource>(*retry)) {
        recovered_display = rec->recovered->second;
        request.display_path = rec->recovered->second;
        acquired = std::move(*retry);
      }
    }
    if (!acquired.has_value()) {
      return std::unexpected(NotFound{.detail = std::move(rec->detail)});
    }
  }

  auto result =
      std::visit(pike::Overloaded{
                     [&](OsByteSource& file) {
                       return ReadFromByteSourceImpl(
                           ByteSourceView{file}, file.canonical_path_, request,
                           capabilities, stop, file.initial_identity_);
                     },
                     [&](const OsDirectorySource& dir) {
                       return ProjectDirectory(dir, request, stop);
                     },
                 },
                 *acquired);
  if (result.has_value() && !recovered_display.empty()) {
    result->resolved_display_path = std::move(recovered_display);
  }
  return result;
}

}  // namespace pike::tools::read_kernel
