#include "ReadPathRecovery.hpp"

#include "ReadAcquire.hpp"
#include "ReadDecode.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools::read_kernel {

namespace {

constexpr std::size_t kMaxSuggestions = 3U;

std::pair<std::string_view, std::string_view> SplitParentAndBase(
    std::string_view path) noexcept {
  while (path.size() > 1U && path.ends_with('/')) {
    path.remove_suffix(1U);
  }
  const std::size_t slash = path.find_last_of('/');
  if (slash == std::string_view::npos) {
    return {".", path};
  }
  if (slash == 0U) {
    return {"/", path.substr(1U)};
  }
  return {path.substr(0U, slash), path.substr(slash + 1U)};
}

std::string JoinDirAndName(std::string_view dir, std::string_view name) {
  if (dir.empty() || dir == ".") {
    return std::string{name};
  }
  if (dir == "/") {
    return "/" + std::string{name};
  }
  std::string out{dir};
  if (out.back() != '/') {
    out.push_back('/');
  }
  out.append(name);
  return out;
}

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string_view StemOf(std::string_view name) noexcept {
  const std::size_t dot = name.find_last_of('.');
  if (dot == std::string_view::npos || dot == 0U) {
    return name;
  }
  return name.substr(0U, dot);
}

std::size_t EditDistance(std::string_view a, std::string_view b) {
  std::vector<std::size_t> prev(b.size() + 1U);
  std::vector<std::size_t> cur(b.size() + 1U);
  for (std::size_t j = 0U; j <= b.size(); ++j) {
    prev[j] = j;
  }
  for (std::size_t i = 1U; i <= a.size(); ++i) {
    cur[0] = i;
    for (std::size_t j = 1U; j <= b.size(); ++j) {
      const std::size_t cost = (a[i - 1U] == b[j - 1U]) ? 0U : 1U;
      cur[j] = std::min({prev[j] + 1U, cur[j - 1U] + 1U, prev[j - 1U] + cost});
    }
    std::swap(prev, cur);
  }
  return prev[b.size()];
}

struct RankedCandidate {
  std::string entry{};
  int rank{0};
  std::size_t distance{0};
};

std::string FormatSuggestionEntry(const DirectoryEntry& entry) {
  std::string sanitized = SanitizeUtf8(entry.name);
  if (entry.kind == FileKind::kDirectory) {
    sanitized.push_back('/');
  }
  return sanitized;
}

std::vector<std::string> RankSimilarEntries(
    const std::vector<DirectoryEntry>& entries,
    std::string_view requested_base) {
  const std::string req_lower = ToLowerAscii(requested_base);
  const std::string req_canon = CanonicalizeFilename(req_lower);
  const std::string_view wanted_stem = StemOf(req_lower);
  const std::size_t max_typos =
      wanted_stem.size() < 3U ? 0U : (wanted_stem.size() < 5U ? 1U : 2U);

  std::vector<RankedCandidate> scored;
  for (const DirectoryEntry& entry : entries) {
    if (entry.name == requested_base) {
      continue;
    }
    const std::string cand_lower = ToLowerAscii(entry.name);
    int rank = 0;
    if (cand_lower == req_lower ||
        CanonicalizeFilename(cand_lower) == req_canon) {
      rank = 1;
    } else {
      const std::string_view cand_stem = StemOf(cand_lower);
      if (cand_stem == wanted_stem) {
        rank = 2;
      } else if (std::min(cand_stem.size(), wanted_stem.size()) >= 3U &&
                 (cand_lower.find(req_lower) != std::string::npos ||
                  req_lower.find(cand_lower) != std::string::npos ||
                  cand_stem.find(wanted_stem) != std::string::npos ||
                  wanted_stem.find(cand_stem) != std::string::npos)) {
        rank = 3;
      } else if (max_typos > 0U) {
        const std::size_t len_diff =
            cand_stem.size() > wanted_stem.size()
                ? (cand_stem.size() - wanted_stem.size())
                : (wanted_stem.size() - cand_stem.size());
        if (len_diff <= max_typos &&
            EditDistance(cand_stem, wanted_stem) <= max_typos) {
          rank = 4;
        }
      }
    }
    if (rank > 0) {
      scored.push_back(RankedCandidate{
          .entry = FormatSuggestionEntry(entry),
          .rank = rank,
          .distance = EditDistance(cand_lower, req_lower),
      });
    }
  }

  std::sort(scored.begin(), scored.end(),
            [](const RankedCandidate& a, const RankedCandidate& b) {
              if (a.rank != b.rank) {
                return a.rank < b.rank;
              }
              if (a.distance != b.distance) {
                return a.distance < b.distance;
              }
              return a.entry < b.entry;
            });

  std::vector<std::string> out;
  const std::size_t take = std::min(scored.size(), kMaxSuggestions);
  out.reserve(take);
  for (std::size_t i = 0U; i < take; ++i) {
    out.push_back(std::move(scored[i].entry));
  }
  return out;
}

}  // namespace

std::string CanonicalizeFilename(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  std::size_t i = 0U;
  while (i < name.size()) {
    const auto b0 = static_cast<unsigned char>(name[i]);
    if (b0 < 0x80U) {
      out.push_back(name[i++]);
      continue;
    }
    std::uint32_t cp = 0U;
    std::size_t len = 1U;
    if ((b0 & 0xE0U) == 0xC0U && i + 2U <= name.size()) {
      const auto b1 = static_cast<unsigned char>(name[i + 1U]);
      if ((b1 & 0xC0U) == 0x80U) {
        cp = ((static_cast<std::uint32_t>(b0 & 0x1FU) << 6U) |
              static_cast<std::uint32_t>(b1 & 0x3FU));
        len = 2U;
      }
    } else if ((b0 & 0xF0U) == 0xE0U && i + 3U <= name.size()) {
      const auto b1 = static_cast<unsigned char>(name[i + 1U]);
      const auto b2 = static_cast<unsigned char>(name[i + 2U]);
      if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U) {
        cp = ((static_cast<std::uint32_t>(b0 & 0x0FU) << 12U) |
              (static_cast<std::uint32_t>(b1 & 0x3FU) << 6U) |
              static_cast<std::uint32_t>(b2 & 0x3FU));
        len = 3U;
      }
    } else if ((b0 & 0xF8U) == 0xF0U && i + 4U <= name.size()) {
      const auto b1 = static_cast<unsigned char>(name[i + 1U]);
      const auto b2 = static_cast<unsigned char>(name[i + 2U]);
      const auto b3 = static_cast<unsigned char>(name[i + 3U]);
      if ((b1 & 0xC0U) == 0x80U && (b2 & 0xC0U) == 0x80U &&
          (b3 & 0xC0U) == 0x80U) {
        cp = ((static_cast<std::uint32_t>(b0 & 0x07U) << 18U) |
              (static_cast<std::uint32_t>(b1 & 0x3FU) << 12U) |
              (static_cast<std::uint32_t>(b2 & 0x3FU) << 6U) |
              static_cast<std::uint32_t>(b3 & 0x3FU));
        len = 4U;
      }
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
      out.append(name.substr(i, len));
    }
    i += len;
  }
  return out;
}

std::expected<NotFoundRecovery, ReadError> RecoverNotFoundInParent(
    ReadPathPair path, const PathPolicy& policy, const StopCheck& stop) {
  if (IsStopped(stop)) {
    return std::unexpected(Cancelled{});
  }
  const auto [resolved_dir, resolved_base] = SplitParentAndBase(path.resolved);
  if (resolved_base.empty() || resolved_base == "." || resolved_base == "..") {
    return NotFoundRecovery{};
  }

  auto target = AcquireTarget(resolved_dir, policy);
  if (!target.has_value()) {
    return NotFoundRecovery{};
  }
  const auto* dir = std::get_if<OsDirectorySource>(&(*target));
  if (dir == nullptr) {
    return NotFoundRecovery{};
  }
  auto listed =
      dir->ListEntries(stop, kMaxRecoveryScanEntries, /*sort_entries=*/false);
  if (!listed.has_value()) {
    if (std::holds_alternative<Cancelled>(listed.error())) {
      return std::unexpected(Cancelled{});
    }
    return NotFoundRecovery{};
  }

  const auto [display_dir, display_base] = SplitParentAndBase(path.display);
  (void)display_base;

  // 1. Check for a unique canonical look-alike regular-file sibling.
  const std::string target_canon = CanonicalizeFilename(resolved_base);
  std::optional<std::string> unique_match;
  bool ambiguous = false;
  for (const DirectoryEntry& entry : *listed) {
    if (entry.kind != FileKind::kRegular || entry.name.empty() ||
        entry.name == resolved_base) {
      continue;
    }
    if (CanonicalizeFilename(entry.name) == target_canon) {
      if (unique_match.has_value()) {
        ambiguous = true;
        break;
      }
      unique_match = entry.name;
    }
  }
  if (!ambiguous && unique_match.has_value()) {
    return NotFoundRecovery{
        .recovered =
            RecoveredPath{
                .resolved_path = JoinDirAndName(resolved_dir, *unique_match),
                .display_path =
                    SanitizeUtf8(JoinDirAndName(display_dir, *unique_match)),
            },
    };
  }

  // 2. Otherwise rank up to 3 similar siblings in the same directory.
  const auto matches = RankSimilarEntries(*listed, resolved_base);
  if (matches.empty()) {
    return NotFoundRecovery{};
  }
  const std::string sanitized_dir = SanitizeUtf8(display_dir);
  std::string detail = "Did you mean one of these?";
  for (const std::string& match : matches) {
    detail += "\n  ";
    detail += JoinDirAndName(sanitized_dir, match);
  }
  return NotFoundRecovery{.detail = std::move(detail)};
}

}  // namespace pike::tools::read_kernel
