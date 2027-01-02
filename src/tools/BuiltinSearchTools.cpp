#include "DirectoryEntries.hpp"
#include "ToolWireSchemas.hpp"

#include "pike/support/FileUtils.hpp"
#include "pike/support/Glob.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/Regex.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/support/Utf8.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace pike::tools::detail {
namespace {

namespace fs = std::filesystem;
constexpr std::size_t kDefaultMaxBytes = std::size_t{50} * 1024U;
constexpr std::size_t kStructuredMaxBytes = std::size_t{1024} * 1024U;
constexpr std::size_t kGrepMaxLineLength = 500U;
constexpr std::size_t kBinaryProbeBytes = 8192U;
constexpr std::size_t kStreamChunkBytes = std::size_t{64} * 1024U;
constexpr std::size_t kMaxLineBytes = std::size_t{8} * 1024U * 1024U;
constexpr std::size_t kMaxFileBytes = std::size_t{64} * 1024U * 1024U;
constexpr std::size_t kMaxSearchBytes = std::size_t{256} * 1024U * 1024U;
constexpr std::size_t kMaxIgnoreFileBytes = std::size_t{256} * 1024U;
constexpr std::size_t kMaxBraceAlternatives = 32U;
using SearchCallback = std::move_only_function<void(pike::Result<std::string>)>;

std::string FormatSize(std::size_t bytes) {
  if (bytes < 1024U) return std::to_string(bytes) + "B";
  if (bytes < std::size_t{1024} * 1024U) {
    return pike::FormatFixed1(static_cast<double>(bytes) / 1024.0) + "KB";
  }
  return pike::FormatFixed1(static_cast<double>(bytes) / (1024.0 * 1024.0)) +
         "MB";
}

std::string FinalizeBoundedLines(std::span<const std::string> lines,
                                 std::string_view limit_noun,
                                 std::uint64_t effective_limit,
                                 bool limit_reached, bool add_refine_hint,
                                 bool lines_truncated = false,
                                 bool byte_truncated = false) {
  std::string output;
  if (!lines.empty() && lines[0].size() <= kDefaultMaxBytes) {
    for (std::size_t i = 0; i < lines.size(); ++i) {
      const std::size_t add = lines[i].size() + (i > 0 ? 1U : 0U);
      if (output.size() + add > kDefaultMaxBytes - 512U) {
        byte_truncated = true;
        break;
      }
      if (i > 0) output.push_back('\n');
      output.append(lines[i]);
    }
  } else if (!lines.empty()) {
    byte_truncated = true;
  }

  std::vector<std::string> notices;
  if (limit_reached) {
    const std::uint64_t maximum = limit_noun == "matches" ? 1000U : 4096U;
    std::string notice = std::to_string(effective_limit) + " " +
                         std::string{limit_noun} + " limit reached";
    if (effective_limit < maximum) {
      notice += ". Use limit=" +
                std::to_string(std::min(maximum, effective_limit * 2)) +
                " for more";
    }
    if (add_refine_hint) notice += ". Refine pattern to narrow results";
    notices.push_back(std::move(notice));
  }
  if (byte_truncated) {
    notices.push_back(FormatSize(kDefaultMaxBytes) + " limit reached");
  }
  if (lines_truncated) {
    notices.push_back("Some excerpts truncated to " +
                      std::to_string(kGrepMaxLineLength) +
                      " code points. Use read tool to see full lines");
  }
  if (!notices.empty()) {
    output += "\n\n[";
    for (std::size_t i = 0; i < notices.size(); ++i) {
      if (i > 0) output += ". ";
      output += notices[i];
    }
    output += "]";
  }
  return output;
}

std::string StripLeadingDotSlash(std::string_view glob) {
  const bool neg = !glob.empty() && glob.front() == '!';
  if (neg) glob.remove_prefix(1);
  while (glob.starts_with("./")) glob.remove_prefix(2);
  return neg ? ("!" + std::string{glob}) : std::string{glob};
}

bool IsPlainLiteralPattern(std::string_view pattern) noexcept {
  if (pattern.empty()) return false;
  constexpr std::string_view kRegexMeta = ".+*?()[]{}^$|\\\r\n";
  return pattern.find_first_of(kRegexMeta) == std::string_view::npos;
}

bool IsLiteralFastPath(const GrepParams& params) noexcept {
  if (params.pattern.empty()) return false;
  if (params.pattern.find('\n') != std::string::npos ||
      params.pattern.find('\r') != std::string::npos) {
    return false;
  }
  if (params.ignore_case) {
    for (const char ch : params.pattern) {
      if (static_cast<unsigned char>(ch) >= 0x80U) return false;
    }
  }
  return params.literal || IsPlainLiteralPattern(params.pattern);
}

bool IsPathWithinRoot(std::string_view path, std::string_view root) noexcept {
  if (root.empty()) return false;
  while (root.size() > 1U && root.back() == '/') root.remove_suffix(1U);
  if (path == root) return true;
  if (root == "/") return path.starts_with('/');
  return path.size() > root.size() && path.starts_with(root) &&
         path[root.size()] == '/';
}

// ---- Glob Matching (supports *, **, **/, ?, [...], and {a,b}) --------------

bool MatchGlobSingle(std::string_view pattern, std::string_view text,
                     bool ignore_case) {
  return pike::MatchGlob(pattern, text, ignore_case);
}

struct BraceGroup {
  std::size_t open{};
  std::vector<std::size_t> ends{};
};

std::optional<BraceGroup> FirstBraceGroup(std::string_view cur) {
  BraceGroup group;
  unsigned depth = 0;
  bool in_class = false;
  for (std::size_t i = 0; i < cur.size(); ++i) {
    if (cur[i] == '\\') {
      ++i;
      continue;
    }
    if (cur[i] == '[') in_class = true;
    if (cur[i] == ']') in_class = false;
    if (in_class) continue;
    if (cur[i] == '{') {
      if (depth++ == 0U) group.open = i;
    } else if (cur[i] == ',' && depth == 1U) {
      group.ends.push_back(i);
    } else if (cur[i] == '}' && depth > 0U) {
      --depth;
      if (depth != 0U || group.ends.empty()) continue;
      group.ends.push_back(i);
      return group;
    }
  }
  return std::nullopt;
}

// Expand the first effective group in each branch. Literal braces and character
// classes do not consume an expansion level.
pike::Result<std::vector<std::string>> ExpandBraceGlob(
    std::string_view pattern) {
  std::vector<std::string> result{std::string{pattern}};
  for (unsigned pass = 0;; ++pass) {
    std::vector<std::string> next;
    bool expanded = false;
    for (const auto& cur : result) {
      const auto group = FirstBraceGroup(cur);
      if (!group) {
        next.push_back(cur);
      } else {
        if (pass == 4U)
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "Glob exceeds four brace expansion levels");
        expanded = true;
        if (next.size() + group->ends.size() > kMaxBraceAlternatives) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "Glob exceeds 32 brace alternatives");
        }
        auto start = group->open + 1U;
        for (auto end : group->ends) {
          next.push_back(cur.substr(0, group->open) +
                         cur.substr(start, end - start) +
                         cur.substr(group->ends.back() + 1U));
          start = end + 1U;
        }
      }
      if (next.size() > kMaxBraceAlternatives) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "Glob exceeds 32 brace alternatives");
      }
    }
    if (!expanded) return result;
    result = std::move(next);
  }
}

struct GlobBranch {
  std::string pattern{};
  bool match_full_path{false};
  bool dir_only{false};
  // Leading path segments before the first `**` segment (only populated when
  // `match_full_path` is true) for sound directory-subtree pruning.
  std::vector<std::string> leading_segments{};
  std::size_t total_segments{0};
  bool has_double_star{false};
};

void PopulateBranchPruningInfo(GlobBranch& br) {
  if (!br.match_full_path || br.pattern.empty()) return;
  std::size_t pos = 0U;
  bool seen_double_star = false;
  while (pos <= br.pattern.size()) {
    const std::size_t slash = br.pattern.find('/', pos);
    const std::string_view seg =
        slash == std::string::npos
            ? std::string_view{br.pattern}.substr(pos)
            : std::string_view{br.pattern}.substr(pos, slash - pos);
    ++br.total_segments;
    if (seg.find("**") != std::string_view::npos) {
      seen_double_star = true;
      br.has_double_star = true;
    } else if (!seen_double_star) {
      br.leading_segments.emplace_back(seg);
    }
    if (slash == std::string::npos) break;
    pos = slash + 1U;
  }
}

struct CompiledGlob {
  std::vector<GlobBranch> branches{};
  bool negated{false};
  bool ignore_case{false};

  static pike::Result<CompiledGlob> Compile(std::string_view raw,
                                            bool allow_negation,
                                            bool ignore_case_flag) {
    CompiledGlob g;
    g.ignore_case = ignore_case_flag;
    std::string cleaned = StripLeadingDotSlash(raw);
    std::string_view sv = cleaned;
    if (allow_negation && !sv.empty() && sv.front() == '!') {
      g.negated = true;
      sv.remove_prefix(1);
    }
    PIKE_ASSIGN_OR_RETURN(auto alternatives, ExpandBraceGlob(sv));
    for (const auto& alt_raw : alternatives) {
      std::string alt_clean = StripLeadingDotSlash(alt_raw);
      std::string_view alt = alt_clean;
      const bool leading_slash = (!alt.empty() && alt.front() == '/');
      while (!alt.empty() && alt.front() == '/') alt.remove_prefix(1);
      const bool trailing_slash = (!alt.empty() && alt.back() == '/');
      while (!alt.empty() && alt.back() == '/') alt.remove_suffix(1);
      const bool anchored =
          leading_slash || (alt.find('/') != std::string_view::npos);
      if (allow_negation && !g.negated && trailing_slash && !alt.empty()) {
        g.branches.push_back(GlobBranch{
            .pattern = std::string{alt},
            .match_full_path = anchored,
            .dir_only = true,
        });
        g.branches.push_back(GlobBranch{
            .pattern = anchored ? (std::string{alt} + "/**")
                                : ("**/" + std::string{alt} + "/**"),
            .match_full_path = true,
            .dir_only = false,
        });
      } else {
        g.branches.push_back(GlobBranch{
            .pattern = std::string{alt},
            .match_full_path = anchored,
            .dir_only = trailing_slash,
        });
      }
    }
    for (GlobBranch& br : g.branches) {
      PopulateBranchPruningInfo(br);
    }
    return g;
  }

  [[nodiscard]] bool CanDescendIntoDir(std::string_view rel_dir) const {
    if (negated || branches.empty() || rel_dir.empty()) return true;
    for (const GlobBranch& br : branches) {
      if (!br.match_full_path || br.leading_segments.empty()) return true;
      std::size_t pos = 0U;
      std::size_t depth = 0U;
      bool possible = true;
      while (pos <= rel_dir.size()) {
        const std::size_t slash = rel_dir.find('/', pos);
        const std::string_view seg = slash == std::string_view::npos
                                         ? rel_dir.substr(pos)
                                         : rel_dir.substr(pos, slash - pos);
        if (depth < br.leading_segments.size() &&
            !MatchGlobSingle(br.leading_segments[depth], seg, ignore_case)) {
          possible = false;
          break;
        }
        ++depth;
        if (!br.has_double_star && depth > br.total_segments) {
          possible = false;
          break;
        }
        if (slash == std::string_view::npos) break;
        pos = slash + 1U;
      }
      if (possible) return true;
    }
    return false;
  }

  [[nodiscard]] bool Matches(std::string_view rel_path,
                             std::string_view file_name,
                             bool is_dir = false) const {
    for (const GlobBranch& br : branches) {
      if (br.dir_only && !is_dir) continue;
      const std::string_view target = br.match_full_path ? rel_path : file_name;
      if (MatchGlobSingle(br.pattern, target, ignore_case)) return true;
    }
    return false;
  }
};

// ---- Hierarchical .gitignore Matcher ---------------------------------------

using IgnoreRule = pike::GitIgnoreRule;

struct IgnoreLayer {
  // Prefix of the directory owning this ignore file, relative to search_path,
  // with trailing '/' if non-empty (e.g. "src/"). Empty for root or ancestors.
  std::string sub_prefix{};
  // When loaded from an ancestor above search_path, this is search_path's
  // relative path inside that ancestor (with trailing '/').
  std::string ancestor_rel{};
  std::vector<IgnoreRule> rules{};
};

struct IgnoreSources {
  std::size_t bytes{};
  std::size_t rules{};

  pike::Status Load(int dir_fd, const std::string& name,
                    std::vector<IgnoreRule>& out, bool optional = false) {
    pike::UniqueFd fd{
        ::openat(dir_fd, name.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
    if (!fd && optional && errno == ENOENT) {
      struct stat entry{};
      if (::fstatat(dir_fd, name.c_str(), &entry, AT_SYMLINK_NOFOLLOW) != 0 &&
          errno == ENOENT)
        return pike::Ok();
      errno = ENOENT;
    }
    const std::string prefix =
        "Incomplete search: ignore file '" + name + "': ";
    struct stat st{};
    if (!fd || ::fstat(fd.Get(), &st) != 0) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        prefix + std::strerror(errno));
    }
    if (!S_ISREG(st.st_mode))
      return pike::Fail(pike::ErrorCode::kIoError,
                        prefix + "not a regular file");
    if (st.st_size > static_cast<off_t>(kMaxIgnoreFileBytes)) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        prefix + "exceeds 256 KiB");
    }
    std::string buf(static_cast<std::size_t>(st.st_size) + 1U, '\0');
    std::size_t count = 0U;
    while (count < buf.size()) {
      const auto n = ::read(fd.Get(), buf.data() + count, buf.size() - count);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0)
        return pike::Fail(pike::ErrorCode::kIoError,
                          prefix + std::strerror(errno));
      if (n == 0) break;
      count += static_cast<std::size_t>(n);
    }
    if (count != buf.size() - 1U)
      return pike::Fail(pike::ErrorCode::kIoError,
                        prefix + "size changed during read");
    bytes += count;
    if (bytes > std::size_t{4} * 1024U * 1024U)
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        prefix + "total ignore sources exceed 4 MiB");
    buf.resize(count);
    if (buf.find('\0') != std::string::npos)
      return pike::Fail(pike::ErrorCode::kParseError, prefix + "embedded NUL");
    const auto before = out.size();
    pike::ParseGitIgnoreContent(buf, out);
    rules += out.size() - before;
    if (rules > 16384U)
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        prefix + "more than 16384 ignore rules");
    for (std::size_t i = before; i < out.size(); ++i) {
      if (out[i].pattern.size() > 4096U)
        return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                          prefix + "pattern exceeds 4 KiB");
    }
    return pike::Ok();
  }
};

bool MatchIgnoreRule(const IgnoreRule& rule, std::string_view layer_rel_path,
                     std::string_view basename, bool is_dir) {
  return pike::MatchGitIgnoreRule(rule, layer_rel_path, basename, is_dir);
}

struct IgnoreNode {
  IgnoreLayer layer{};
  std::shared_ptr<const IgnoreNode> parent{};
};

[[nodiscard]] bool IsIgnoredByChain(const IgnoreNode* leaf,
                                    std::string_view rel_path,
                                    std::string_view basename, bool is_dir) {
  if (leaf == nullptr) return false;
  std::array<const IgnoreNode*, 64> stack_buf{};
  std::vector<const IgnoreNode*> heap_buf;
  std::size_t depth = 0U;
  for (const IgnoreNode* cur = leaf; cur != nullptr; cur = cur->parent.get()) {
    if (depth < stack_buf.size()) {
      stack_buf[depth++] = cur;
    } else {
      if (heap_buf.empty()) {
        heap_buf.assign(stack_buf.begin(), stack_buf.end());
      }
      heap_buf.push_back(cur);
      ++depth;
    }
  }
  const IgnoreNode* const* nodes =
      heap_buf.empty() ? stack_buf.data() : heap_buf.data();
  bool ignored = false;
  std::string ancestor_joined;
  for (std::size_t idx = depth; idx > 0U; --idx) {
    const IgnoreLayer& layer = nodes[idx - 1U]->layer;
    std::string_view rel_to_layer;
    if (!layer.ancestor_rel.empty()) {
      ancestor_joined.assign(layer.ancestor_rel);
      ancestor_joined.append(rel_path);
      rel_to_layer = ancestor_joined;
    } else if (!layer.sub_prefix.empty()) {
      if (!rel_path.starts_with(layer.sub_prefix)) continue;
      rel_to_layer = rel_path.substr(layer.sub_prefix.size());
    } else {
      rel_to_layer = rel_path;
    }
    for (const IgnoreRule& rule : layer.rules) {
      if (MatchIgnoreRule(rule, rel_to_layer, basename, is_dir)) {
        ignored = !rule.negated;
      }
    }
  }
  return ignored;
}

pike::Result<std::shared_ptr<const IgnoreNode>> BuildInitialIgnoreChain(
    IgnoreSources& budget, const char* extra, const std::string& search_path,
    std::string_view workspace_root) {
  std::shared_ptr<const IgnoreNode> head;
  auto push_layer = [&](IgnoreLayer layer) {
    head = std::make_shared<IgnoreNode>(
        IgnoreNode{.layer = std::move(layer), .parent = std::move(head)});
  };
  std::vector<std::string> parents;
  std::string cur = search_path;
  std::string git_root;
  bool git_directory = false;
  for (;;) {
    struct stat git_st{};
    if (::stat((cur + "/.git").c_str(), &git_st) == 0) {
      git_root = cur;
      git_directory = S_ISDIR(git_st.st_mode);
      break;
    }
    if (errno != ENOENT)
      return pike::Fail(pike::ErrorCode::kIoError,
                        "Incomplete search: cannot inspect " + cur + "/.git");
    const std::string parent = pike::DirectoryOfPath(cur);
    if (parent == cur || parent == ".") break;
    parents.push_back(parent);
    cur = parent;
  }
  if (!git_root.empty() && git_root != search_path) {
    parents.push_back(git_root);
  } else if (git_root.empty()) {
    std::erase_if(parents, [&](const std::string& anc) {
      return !IsPathWithinRoot(anc, workspace_root);
    });
  }
  if (!parents.empty()) {
    std::reverse(parents.begin(), parents.end());
    parents.erase(std::unique(parents.begin(), parents.end()), parents.end());
    for (const std::string& anc : parents) {
      if (anc == search_path) continue;
      std::vector<IgnoreRule> rules;
      if (git_directory && anc == git_root) {
        PIKE_TRY(budget.Load(AT_FDCWD, git_root + "/.git/info/exclude", rules,
                             true));
      }
      PIKE_TRY(budget.Load(AT_FDCWD, anc + "/.gitignore", rules, true));
      PIKE_TRY(budget.Load(AT_FDCWD, anc + "/.ignore", rules, true));
      PIKE_TRY(budget.Load(AT_FDCWD, anc + "/" + extra, rules, true));
      if (!rules.empty()) {
        std::string rel =
            fs::path{search_path}.lexically_relative(anc).generic_string();
        while (rel.starts_with("./")) rel.erase(0, 2);
        if (!rel.empty() && rel.back() != '/') rel.push_back('/');
        push_layer(IgnoreLayer{.sub_prefix = {},
                               .ancestor_rel = std::move(rel),
                               .rules = std::move(rules)});
      }
    }
  } else if (git_directory && git_root == search_path) {
    std::vector<IgnoreRule> rules;
    PIKE_TRY(
        budget.Load(AT_FDCWD, git_root + "/.git/info/exclude", rules, true));
    if (!rules.empty()) {
      push_layer(IgnoreLayer{
          .sub_prefix = {}, .ancestor_rel = {}, .rules = std::move(rules)});
    }
  }
  return head;
}

[[nodiscard]] bool EqualsIgnoreCaseSlice(
    const char* data, std::string_view lower_needle) noexcept {
  for (std::size_t k = 0; k < lower_needle.size(); ++k) {
    if (pike::ToLowerAsciiChar(data[k]) != lower_needle[k]) return false;
  }
  return true;
}

[[nodiscard]] std::size_t FindLiteralCaseSensitive(
    const char* hay, std::size_t hay_len, std::size_t start,
    std::string_view needle) noexcept {
  const std::size_t nlen = needle.size();
  if (nlen == 0U || start + nlen > hay_len) return std::string_view::npos;
  if (nlen == 1U) {
    const void* p = std::memchr(
        hay + start, static_cast<unsigned char>(needle[0]), hay_len - start);
    return p == nullptr
               ? std::string_view::npos
               : static_cast<std::size_t>(static_cast<const char*>(p) - hay);
  }
  const std::size_t limit = hay_len - nlen + 1U;
  std::size_t pos = start;
#if defined(__SSE2__)
  const __m128i first_v = _mm_set1_epi8(needle[0]);
  const __m128i last_v = _mm_set1_epi8(needle[nlen - 1U]);
  while (pos + nlen - 1U + 16U <= hay_len) {
    __m128i vf;
    __m128i vl;
    std::memcpy(&vf, hay + pos, sizeof(vf));
    std::memcpy(&vl, hay + pos + nlen - 1U, sizeof(vl));
    unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_and_si128(
        _mm_cmpeq_epi8(vf, first_v), _mm_cmpeq_epi8(vl, last_v))));
    while (mask != 0U) {
      const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
      const std::size_t cand = pos + bit;
      if (nlen <= 2U ||
          std::memcmp(hay + cand + 1U, needle.data() + 1U, nlen - 2U) == 0) {
        return cand;
      }
      mask &= (mask - 1U);
    }
    pos += 16U;
  }
#endif
  while (pos < limit) {
    const void* p = std::memchr(
        hay + pos, static_cast<unsigned char>(needle[0]), limit - pos);
    if (p == nullptr) return std::string_view::npos;
    const std::size_t cand =
        static_cast<std::size_t>(static_cast<const char*>(p) - hay);
    if (hay[cand + nlen - 1U] == needle[nlen - 1U] &&
        (nlen <= 2U ||
         std::memcmp(hay + cand + 1U, needle.data() + 1U, nlen - 2U) == 0)) {
      return cand;
    }
    pos = cand + 1U;
  }
  return std::string_view::npos;
}

[[nodiscard]] std::size_t FindLiteralCaseInsensitive(
    const char* hay, std::size_t hay_len, std::size_t start,
    std::string_view lower_needle) noexcept {
  const std::size_t nlen = lower_needle.size();
  if (nlen == 0U || start + nlen > hay_len) return std::string_view::npos;
  const char fc = lower_needle[0];
  const char lc = lower_needle[nlen - 1U];
  const std::size_t limit = hay_len - nlen + 1U;
  std::size_t pos = start;
#if defined(__SSE2__)
  auto alpha_mask = [](char c) noexcept -> char {
    return (c >= 'a' && c <= 'z') ? static_cast<char>(0x20) : char{0};
  };
  const __m128i first_v = _mm_set1_epi8(fc);
  const __m128i first_m = _mm_set1_epi8(alpha_mask(fc));
  const __m128i last_v = _mm_set1_epi8(lc);
  const __m128i last_m = _mm_set1_epi8(alpha_mask(lc));
  while (pos + nlen - 1U + 16U <= hay_len) {
    __m128i vf;
    __m128i vl;
    std::memcpy(&vf, hay + pos, sizeof(vf));
    std::memcpy(&vl, hay + pos + nlen - 1U, sizeof(vl));
    const __m128i eq_f = _mm_cmpeq_epi8(_mm_or_si128(vf, first_m), first_v);
    const __m128i eq_l = _mm_cmpeq_epi8(_mm_or_si128(vl, last_m), last_v);
    unsigned mask =
        static_cast<unsigned>(_mm_movemask_epi8(_mm_and_si128(eq_f, eq_l)));
    while (mask != 0U) {
      const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
      const std::size_t cand = pos + bit;
      if (nlen <= 2U ||
          EqualsIgnoreCaseSlice(hay + cand + 1U,
                                lower_needle.substr(1U, nlen - 2U))) {
        return cand;
      }
      mask &= (mask - 1U);
    }
    pos += 16U;
  }
#endif
  while (pos < limit) {
    if (pike::ToLowerAsciiChar(hay[pos]) == fc &&
        pike::ToLowerAsciiChar(hay[pos + nlen - 1U]) == lc &&
        (nlen <= 2U ||
         EqualsIgnoreCaseSlice(hay + pos + 1U,
                               lower_needle.substr(1U, nlen - 2U)))) {
      return pos;
    }
    ++pos;
  }
  return std::string_view::npos;
}

[[nodiscard]] std::size_t FindLiteralSimd(const char* hay, std::size_t hay_len,
                                          std::size_t start,
                                          std::string_view needle,
                                          bool ignore_case) noexcept {
  return ignore_case ? FindLiteralCaseInsensitive(hay, hay_len, start, needle)
                     : FindLiteralCaseSensitive(hay, hay_len, start, needle);
}

struct TreeEntry {
  std::string rel_path{};
  bool is_dir{false};
  std::uint64_t size_bytes{0};
};

std::string ComputeWorkspacePrefix(std::string_view workspace_root,
                                   const std::string& search_path) {
  if (workspace_root.empty()) return {};
  const fs::path rel =
      fs::path{search_path}.lexically_relative(fs::path{workspace_root});
  std::string s = rel.generic_string();
  while (s.starts_with("./")) s.erase(0, 2);
  while (!s.empty() && s.back() == '/') s.pop_back();
  if (s.empty() || s == ".") return {};
  if (s == ".." || s.starts_with("../")) return search_path;
  return s;
}

std::string JoinWorkspacePath(std::string_view root_prefix,
                              std::string_view rel) {
  while (rel.starts_with("./")) rel.remove_prefix(2);
  if (root_prefix.empty()) return std::string{rel};
  if (rel.empty() || rel == ".") return std::string{root_prefix};
  std::string out;
  out.reserve(root_prefix.size() + 1U + rel.size());
  out.append(root_prefix);
  if (out.back() != '/') out.push_back('/');
  out.append(rel);
  return out;
}

bool ShouldPruneGrepDir(const std::optional<CompiledGlob>& glob,
                        std::string_view rel, std::string_view name,
                        bool is_ignored) {
  bool prune = is_ignored;
  if (!glob.has_value()) return prune;
  const bool matched = glob->Matches(rel, name, /*is_dir=*/true);
  if (glob->negated && matched) {
    prune = true;
  } else if (!glob->negated && matched) {
    prune = false;
  }
  return prune || !glob->CanDescendIntoDir(rel);
}

bool ShouldSkipGrepFile(const std::optional<CompiledGlob>& glob,
                        std::string_view rel, std::string_view name,
                        bool is_ignored) {
  if (!glob.has_value()) return is_ignored;
  const bool matched = glob->Matches(rel, name, /*is_dir=*/false);
  return glob->negated ? (is_ignored || matched) : !matched;
}

pike::Error ListingFailure(std::string_view path, const ListingError& error) {
  if (error.kind == ListingError::Kind::kCancelled)
    return pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted");
  if (error.kind == ListingError::Kind::kTooLarge) {
    return pike::MakeError(
        pike::ErrorCode::kToolExecutionFailed,
        "Incomplete directory listing: more than 65536 entries in " +
            std::string{path});
  }
  return pike::MakeError(pike::ErrorCode::kIoError,
                         "Incomplete directory listing '" + std::string{path} +
                             "' " + error.name + ": " +
                             std::strerror(error.err_no));
}

struct SearchTree {
  const std::string& root;
  const std::optional<CompiledGlob>& glob;
  const pike::CancelToken& stop;
  enum class Mode { kGrep, kFind };
  Mode mode;
  IgnoreSources budget{};
  std::size_t visited{};
  static constexpr std::size_t kMaxPathState = std::size_t{16} * 1024U * 1024U;
  std::size_t path_bytes{};
  std::vector<TreeEntry> files{};

  pike::Status ChargePathState(std::size_t bytes) {
    path_bytes += bytes;
    if (path_bytes > kMaxPathState) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        "Incomplete search: path state exceeds 16 MiB");
    }
    return pike::Ok();
  }

  pike::Status Visit(const std::string& dir,
                     std::shared_ptr<const IgnoreNode> parent,
                     std::size_t depth) {
    if (depth > 128U)
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        "Incomplete search: directory depth exceeds 128");
    const std::string full = dir.empty() ? root : root + "/" + dir;
    pike::UniqueFd fd{
        ::open(full.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
    if (!fd) return std::unexpected(ListingFailure(full, {.err_no = errno}));
    auto entries = EnumerateDirectory(fd, [&] { return stop.IsCancelled(); });
    if (!entries) return std::unexpected(ListingFailure(full, entries.error()));
    visited += entries->size();
    if (visited > 131072U)
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        "Incomplete search: more than 131072 tree entries");
    std::size_t listing_bytes = entries->capacity() * sizeof(DirectoryItem);
    for (const auto& item : *entries)
      listing_bytes += item.name.capacity() + 1U;
    PIKE_TRY(ChargePathState(listing_bytes));
    const bool grep = mode == Mode::kGrep;
    const char* extra = grep ? ".rgignore" : ".fdignore";
    std::vector<IgnoreRule> rules;
    for (const char* name : {".gitignore", ".ignore", extra}) {
      if (std::ranges::find(*entries, name, &DirectoryItem::name) !=
          entries->end()) {
        PIKE_TRY(budget.Load(fd.Get(), name, rules));
      }
    }
    if (!rules.empty()) {
      parent = std::make_shared<IgnoreNode>(
          IgnoreNode{.layer = {.sub_prefix = dir.empty() ? "" : dir + "/",
                               .rules = std::move(rules)},
                     .parent = std::move(parent)});
    }
    for (const auto& item : *entries) {
      if (stop.IsCancelled())
        return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
      if (item.name == ".git" ||
          (grep && item.type != DT_REG && item.type != DT_DIR))
        continue;
      const bool is_dir = item.type == DT_DIR;
      const std::string rel = dir.empty() ? item.name : dir + "/" + item.name;
      PIKE_TRY(ChargePathState(rel.size() + 1U));
      const bool ignored =
          IsIgnoredByChain(parent.get(), rel, item.name, is_dir);
      if (grep && is_dir) {
        if (!ShouldPruneGrepDir(glob, rel, item.name, ignored))
          PIKE_TRY(Visit(rel, parent, depth + 1U));
        continue;
      }
      if (grep ? ShouldSkipGrepFile(glob, rel, item.name, ignored) : ignored)
        continue;
      if (grep || (glob && glob->Matches(rel, item.name, is_dir))) {
        struct stat st{};
        if (!is_dir && ::fstatat(fd.Get(), item.name.c_str(), &st,
                                 AT_SYMLINK_NOFOLLOW) != 0) {
          return std::unexpected(
              ListingFailure(full, {.err_no = errno, .name = item.name}));
        }
        files.push_back(
            {.rel_path = rel,
             .is_dir = is_dir,
             .size_bytes =
                 st.st_size > 0 ? static_cast<std::uint64_t>(st.st_size) : 0U});
      }
      if (is_dir && glob && glob->CanDescendIntoDir(rel))
        PIKE_TRY(Visit(rel, parent, depth + 1U));
    }
    path_bytes -= listing_bytes;
    return pike::Ok();
  }

  pike::Status Collect(std::string_view workspace_root) {
    PIKE_ASSIGN_OR_RETURN(
        auto parent,
        BuildInitialIgnoreChain(budget,
                                mode == Mode::kGrep ? ".rgignore" : ".fdignore",
                                root, workspace_root));
    PIKE_TRY(Visit("", std::move(parent), 0U));
    std::ranges::sort(files, {}, &TreeEntry::rel_path);
    return pike::Ok();
  }
};

// Each record carries its kind and first hit through the ordered merge. Text
// formatting happens only after the match limit has been applied.
struct LineRecord {
  std::uint64_t line{};
  std::string text{};
  std::optional<pike::RegexHit> hit{};
  bool clipped{};
  bool partial_hit{};
};

std::size_t NextCodepoint(std::string_view text, std::size_t pos) {
  char32_t cp{};
  if (!pike::utf8::DecodeNext(text, pos, cp)) ++pos;
  return pos;
}

LineRecord Excerpt(std::uint64_t number, std::string_view line,
                   std::optional<pike::RegexHit> hit) {
  const auto start = hit ? hit->start : 0U;
  const auto end = hit ? hit->end : 0U;
  std::size_t left = start;
  std::size_t right = start;
  std::size_t count = 0;
  while (right < end && count < kGrepMaxLineLength) {
    right = NextCodepoint(line, right);
    ++count;
  }
  // Give both sides equal space, then use any remaining room on the other side.
  const std::size_t before_target = (kGrepMaxLineLength - count) / 2U;
  std::size_t before = 0U;
  while (count < kGrepMaxLineLength && (left > 0U || right < line.size())) {
    if (left > 0U && (before < before_target || right == line.size())) {
      --left;
      while (left > 0U && pike::utf8::IsContinuationByte(
                              static_cast<unsigned char>(line[left])))
        --left;
      ++before;
    } else {
      right = NextCodepoint(line, right);
    }
    ++count;
  }
  const bool partial = right < end;
  std::string text;
  if (left > 0U) text += "...";
  text += pike::utf8::SanitizePerByte(line.substr(left, right - left));
  if (right < line.size()) text += "...";
  if (partial) text += " [partial match]";
  return {number, std::move(text), hit, left > 0U || right < line.size(),
          partial};
}

struct FileMatches {
  std::vector<LineRecord> records{};
  std::size_t scanned{};
  std::size_t matches{};
  std::size_t bytes{};
  bool extra{};
  bool clipped{};

  void Add(LineRecord record) {
    if (bytes < kStructuredMaxBytes) {
      bytes += record.text.size() + 1U;
      records.push_back(std::move(record));
    } else {
      clipped = true;
    }
  }
};

struct LineScanner {
  const GrepParams& params;
  const pike::Regex* regex;
  std::string_view needle;
  const pike::CancelToken& stop;
  std::size_t slots;
  pike::RegexMatchContext ctx{};
  std::deque<LineRecord> preceding{};
  std::uint64_t number{};
  std::uint64_t trailing_end{};
  FileMatches found{};

  pike::Status Scan(std::string_view line) {
    ++number;
    if (line.ends_with('\r')) line.remove_suffix(1U);
    std::optional<pike::RegexHit> hit;
    if (regex) {
      auto match = regex->SearchLine(line, ctx, stop);
      if (!match && match.error().code == pike::ErrorCode::kBusy)
        return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                          "Incomplete search: " + match.error().message);
      if (!match) return std::unexpected(std::move(match.error()));
      hit = *match;
    } else {
      const auto pos = FindLiteralSimd(line.data(), line.size(), 0U, needle,
                                       params.ignore_case);
      if (pos != std::string_view::npos)
        hit = pike::RegexHit{pos, pos + needle.size()};
    }
    if (hit) {
      if (found.matches == slots) {
        found.extra = true;
        return pike::Ok();
      }
      for (auto& record : preceding) found.Add(std::move(record));
      preceding.clear();
      found.Add(Excerpt(number, line, hit));
      ++found.matches;
      trailing_end = number + params.context;
    } else if (number <= trailing_end) {
      found.Add(Excerpt(number, line, std::nullopt));
    } else if (params.context != 0U && found.matches < slots) {
      if (preceding.size() == params.context) preceding.pop_front();
      preceding.push_back(Excerpt(number, line, std::nullopt));
    }
    return pike::Ok();
  }

  pike::Result<FileMatches> Run(const std::string& path, std::size_t available,
                                bool explicit_path) {
    const int flags =
        O_RDONLY | O_CLOEXEC | O_NONBLOCK | (explicit_path ? 0 : O_NOFOLLOW);
    pike::UniqueFd fd{::open(path.c_str(), flags)};
    struct stat st{};
    if (!fd || ::fstat(fd.Get(), &st) != 0) {
      return pike::Fail(explicit_path ? pike::ErrorCode::kToolExecutionFailed
                                      : pike::ErrorCode::kIoError,
                        "Incomplete search: cannot read '" + path +
                            "': " + std::strerror(errno));
    }
    if (!S_ISREG(st.st_mode))
      return pike::Fail(pike::ErrorCode::kIoError,
                        "Incomplete search: not a regular file: " + path);
    if (regex) ctx = regex->CreateMatchContext();
    std::string carry;
    std::array<char, kStreamChunkBytes> chunk{};
    std::size_t scanned = 0U;
    const auto limit = std::min(available, kMaxFileBytes);
    for (;;) {
      if (stop.IsCancelled())
        return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
      const auto n = ::read(fd.Get(), chunk.data(),
                            std::min(chunk.size(), limit - scanned + 1U));
      if (n < 0 && errno == EINTR) continue;
      if (n < 0)
        return pike::Fail(pike::ErrorCode::kIoError,
                          "Incomplete search: read failed for '" + path +
                              "': " + std::strerror(errno));
      if (n == 0) break;
      const auto size = static_cast<std::size_t>(n);
      if (scanned + size > limit) {
        return pike::Fail(
            pike::ErrorCode::kToolExecutionFailed,
            "Incomplete search: " +
                std::string{limit == kMaxFileBytes ? "64 MiB file"
                                                   : "256 MiB search"} +
                " scan limit exceeded at " + path);
      }
      found.scanned += size;
      if (scanned < kBinaryProbeBytes &&
          std::memchr(chunk.data(), '\0',
                      std::min(size, kBinaryProbeBytes - scanned)))
        return std::move(found);
      scanned += size;
      std::string_view input{chunk.data(), size};
      while (!input.empty()) {
        const auto nl = input.find('\n');
        const auto piece = input.substr(0U, nl);
        const auto line_bytes = carry.size() + piece.size();
        const bool possible_crlf =
            piece.empty() ? carry.ends_with('\r') : piece.ends_with('\r');
        if (line_bytes > kMaxLineBytes + (possible_crlf ? 1U : 0U)) {
          return pike::Fail(
              pike::ErrorCode::kToolExecutionFailed,
              "Incomplete search: physical line exceeds 8 MiB at " + path +
                  ":" + std::to_string(number + 1U));
        }
        if (nl == std::string_view::npos) {
          carry.append(piece);
          break;
        }
        if (carry.empty()) {
          PIKE_TRY(Scan(piece));
        } else {
          carry.append(piece);
          PIKE_TRY(Scan(carry));
          carry.clear();
        }
        if (found.extra && number >= trailing_end) return std::move(found);
        input.remove_prefix(nl + 1U);
      }
    }
    if (scanned != static_cast<std::size_t>(st.st_size))
      return pike::Fail(
          pike::ErrorCode::kIoError,
          "Incomplete search: file size changed during read: " + path);
    if (carry.size() > kMaxLineBytes) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        "Incomplete search: physical line exceeds 8 MiB at " +
                            path + ":" + std::to_string(number + 1U));
    }
    if (!carry.empty()) PIKE_TRY(Scan(carry));
    return std::move(found);
  }
};

struct SearchOutput {
  bool structured;
  std::vector<std::string> records{};
  std::size_t bytes{};
  bool clipped{};
  bool lines_truncated{};
  std::size_t matches{};
  std::size_t files{};

  bool Add(std::string record) {
    // Reserve the footer, including the JSON envelope or omission notice.
    const auto budget = structured ? kStructuredMaxBytes : kDefaultMaxBytes;
    if (clipped || bytes + record.size() + 1U > budget - 512U) {
      clipped = true;
      return false;
    }
    bytes += record.size() + 1U;
    records.push_back(std::move(record));
    return true;
  }

  void AddLine(std::string_view path, const LineRecord& line) {
    if (structured) {
      pike::json::Writer w;
      w.BeginObject();
      w.Field("path", path);
      w.Field("line", line.line);
      w.Field("text", line.text);
      if (!line.hit) {
        w.Field("is_context", true);
      } else if (line.clipped) {
        w.Field("byte_offset", static_cast<std::uint64_t>(line.hit->start));
        w.Field("partial_match", line.partial_hit);
      }
      if (line.clipped) w.Field("excerpt_clipped", true);
      w.EndObject();
      if (!Add(w.Finish())) return;
    } else {
      const char sep = line.hit ? ':' : '-';
      std::string text = std::string{path} + sep + std::to_string(line.line) +
                         sep + " " + line.text;
      if (line.clipped && line.hit)
        text += " [byte " + std::to_string(line.hit->start) + "]";
      if (!Add(std::move(text))) return;
    }
    lines_truncated |= line.clipped;
  }

  void WriteRecords(pike::json::Writer& w, std::string_view key) const {
    w.Key(key);
    w.BeginArray();
    for (const auto& record : records) w.Elem(pike::json::RawJson{record});
    w.EndArray();
  }
};

pike::Result<std::string> NativeGrep(const GrepParams& params,
                                     const std::string& search_path,
                                     bool is_directory,
                                     const pike::CancelToken& stop,
                                     std::string_view workspace_root) {
  const bool literal = IsLiteralFastPath(params);
  std::optional<pike::Regex> regex;
  if (!literal) {
    auto re =
        pike::Regex::Compile(params.pattern, {.ignore_case = params.ignore_case,
                                              .literal = params.literal,
                                              .cancellable = true});
    if (!re)
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        re.error().message);
    regex.emplace(std::move(*re));
  }
  const std::string needle = literal && params.ignore_case
                                 ? pike::ToLowerAscii(params.pattern)
                                 : params.pattern;
  std::optional<CompiledGlob> glob;
  if (params.glob && !params.glob->empty()) {
    PIKE_ASSIGN_OR_RETURN(glob,
                          CompiledGlob::Compile(*params.glob, true, false));
  }
  const auto prefix = params.structured
                          ? ComputeWorkspacePrefix(workspace_root, search_path)
                          : std::string{};
  SearchTree tree{search_path, glob, stop, SearchTree::Mode::kGrep};
  if (is_directory) {
    PIKE_TRY(tree.Collect(workspace_root));
  } else {
    tree.files.push_back(
        {.rel_path = fs::path{search_path}.filename().string()});
  }
  SearchOutput out{params.structured};
  bool extra = false;
  std::size_t remaining = kMaxSearchBytes;
  // The pool admits whole searches. Each search consumes its ordered paths
  // without waiting for another worker or charging an uninspected file suffix.
  for (const auto& file : tree.files) {
    const std::string path =
        is_directory ? search_path + "/" + file.rel_path : search_path;
    LineScanner scanner{params, regex ? &*regex : nullptr, needle, stop,
                        params.limit - out.matches};
    PIKE_ASSIGN_OR_RETURN(auto result,
                          scanner.Run(path, remaining, !is_directory));
    remaining -= result.scanned;
    extra = result.extra;
    if (result.matches != 0U) {
      ++out.files;
      const auto display = !params.structured ? file.rel_path
                           : is_directory
                               ? JoinWorkspacePath(prefix, file.rel_path)
                           : prefix.empty() ? file.rel_path
                                            : prefix;
      for (const auto& record : result.records) out.AddLine(display, record);
      out.matches += result.matches;
      out.clipped |= result.clipped;
    }
    if (extra) break;
  }
  if (stop.IsCancelled())
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  if (params.structured) {
    pike::json::Writer w;
    w.BeginObject();
    out.WriteRecords(w, "matches");
    w.Field("files_matched", static_cast<std::uint64_t>(out.files));
    w.Field("total_matches", static_cast<std::uint64_t>(out.matches));
    w.Field("truncated", extra || out.clipped || out.lines_truncated);
    w.Field("more_matches", extra);
    w.Field("records_clipped", out.clipped);
    w.EndObject();
    return w.Finish();
  }
  if (out.matches == 0U) return std::string{"No matches found"};
  return FinalizeBoundedLines(out.records, "matches", params.limit, extra, true,
                              out.lines_truncated, out.clipped);
}

pike::Result<std::string> NativeFind(const FindParams& params,
                                     const std::string& search_path,
                                     const pike::CancelToken& stop,
                                     std::string_view workspace_root) {
  const bool ignore_case =
      std::none_of(params.pattern.begin(), params.pattern.end(),
                   [](char c) { return c >= 'A' && c <= 'Z'; });
  PIKE_ASSIGN_OR_RETURN(
      auto compiled, CompiledGlob::Compile(params.pattern, false, ignore_case));
  const std::optional<CompiledGlob> glob{std::move(compiled)};
  SearchTree tree{search_path, glob, stop, SearchTree::Mode::kFind};
  PIKE_TRY(tree.Collect(workspace_root));
  const auto prefix = params.structured
                          ? ComputeWorkspacePrefix(workspace_root, search_path)
                          : std::string{};
  SearchOutput out{params.structured};
  const bool extra = tree.files.size() > params.limit;
  for (const auto& file : tree.files) {
    if (out.records.size() >= params.limit || out.clipped) break;
    if (!params.structured) {
      out.Add(file.rel_path);
      continue;
    }
    pike::json::Writer w;
    w.BeginObject();
    w.Field("path", JoinWorkspacePath(prefix, file.rel_path));
    w.Field("rel_path", file.rel_path);
    w.Field("is_dir", file.is_dir);
    w.Field("size_bytes", file.size_bytes);
    w.EndObject();
    out.Add(w.Finish());
  }
  if (params.structured) {
    pike::json::Writer w;
    w.BeginObject();
    w.Field("root", prefix.empty() ? std::string_view{"."} : prefix);
    out.WriteRecords(w, "files");
    w.Field("total", static_cast<std::uint64_t>(out.records.size()));
    w.Field("truncated", extra || out.clipped);
    w.Field("more_results", extra);
    w.Field("records_clipped", out.clipped);
    w.EndObject();
    return w.Finish();
  }
  if (tree.files.empty()) return std::string{"No files found matching pattern"};
  return FinalizeBoundedLines(out.records, "results", params.limit, extra, true,
                              false, out.clipped);
}

struct OffloadSearchState {
  pike::EventLoop* loop{nullptr};
  pike::OpId op{0};
  SearchCallback on_complete{};
  bool done{false};

  void Complete(pike::Result<std::string> res) {
    if (done) return;
    done = true;
    if (auto cb = std::move(on_complete)) cb(std::move(res));
    if (loop != nullptr && op != 0) loop->Complete(op);
  }
};

pike::Task<void> RunOffloadedSearch(
    std::shared_ptr<OffloadSearchState> state, pike::OffloadPool* pool,
    pike::CancelToken token,
    std::move_only_function<pike::Result<std::string>()> work) {
  auto res = co_await pool->Run(std::move(work), token,
                                pike::OffloadAdmission::kReserveWorker);
  if (!res.has_value() && res.error().code == pike::ErrorCode::kCancelled) {
    state->Complete(
        pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted"));
    co_return;
  }
  state->Complete(std::move(res));
}

template <typename WorkFactory>
pike::AsyncOp StartOffloadedSearch(pike::EventLoop& loop,
                                   pike::OffloadPool* offload_pool,
                                   SearchCallback on_complete,
                                   WorkFactory make_work) {
  if (offload_pool == nullptr) {
    if (on_complete) on_complete(make_work(pike::CancelToken{}));
    return {};
  }
  const pike::OpId op = loop.CreateOp();
  auto state = std::make_shared<OffloadSearchState>(
      OffloadSearchState{&loop, op, std::move(on_complete), false});
  auto cancel_src = std::make_shared<pike::CancelSource>();
  const pike::CancelToken tok = cancel_src->Token();
  auto task_op = std::make_shared<pike::AsyncOp>(pike::StartTask(
      loop, RunOffloadedSearch(state, offload_pool, tok,
                               [make_work = std::move(make_work),
                                tok]() mutable { return make_work(tok); })));
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [state, cancel_src, task_op]() {
            cancel_src->Cancel();
            task_op->Cancel();
            state->Complete(
                pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted"));
          },
  };
}

}  // namespace

pike::Result<std::string> ExecuteLs(const std::string& resolved_dir,
                                    std::uint64_t limit,
                                    const pike::CancelToken& stop) {
  pike::UniqueFd fd{
      ::open(resolved_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
  if (!fd) {
    if (errno == ENOENT)
      return pike::Fail(pike::ErrorCode::kNotFound,
                        "Path not found: " + resolved_dir);
    if (errno == ENOTDIR)
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Not a directory: " + resolved_dir);
    return std::unexpected(ListingFailure(resolved_dir, {.err_no = errno}));
  }
  auto entries = EnumerateDirectory(fd, [&] { return stop.IsCancelled(); });
  if (!entries)
    return std::unexpected(ListingFailure(resolved_dir, entries.error()));
  if (entries->empty()) return std::string{"(empty directory)"};
  std::vector<std::string> results;
  for (auto& entry : *entries) {
    if (results.size() == limit) break;
    if (stop.IsCancelled())
      return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
    struct stat st{};
    if (::fstatat(fd.Get(), entry.name.c_str(), &st, 0) != 0) {
      return std::unexpected(
          ListingFailure(resolved_dir, {.err_no = errno, .name = entry.name}));
    }
    if (S_ISDIR(st.st_mode)) entry.name.push_back('/');
    results.push_back(std::move(entry.name));
  }
  return FinalizeBoundedLines(results, "entries", limit,
                              entries->size() > limit, false);
}

pike::AsyncOp StartGrep(pike::EventLoop& loop, const GrepParams& params,
                        const std::string& search_path,
                        SearchCallback on_complete,
                        pike::OffloadPool* offload_pool,
                        std::string workspace_root) {
  struct stat st{};
  if (::stat(search_path.c_str(), &st) != 0) {
    if (on_complete)
      on_complete(pike::Fail(pike::ErrorCode::kNotFound,
                             "Path not found: " + search_path));
    return {};
  }
  return StartOffloadedSearch(
      loop, offload_pool, std::move(on_complete),
      [params, search_path, is_directory = S_ISDIR(st.st_mode),
       workspace_root =
           std::move(workspace_root)](const pike::CancelToken& tok) {
        return NativeGrep(params, search_path, is_directory, tok,
                          workspace_root);
      });
}

pike::AsyncOp StartFind(pike::EventLoop& loop, const FindParams& params,
                        const std::string& search_path,
                        SearchCallback on_complete,
                        pike::OffloadPool* offload_pool,
                        std::string workspace_root) {
  struct stat st{};
  if (::stat(search_path.c_str(), &st) != 0) {
    if (on_complete) {
      on_complete(pike::Fail(pike::ErrorCode::kNotFound,
                             "Path not found: " + search_path));
    }
    return {};
  }
  if (!S_ISDIR(st.st_mode)) {
    if (on_complete) {
      on_complete(pike::Fail(pike::ErrorCode::kInvalidArgument,
                             "Not a directory: " + search_path));
    }
    return {};
  }

  return StartOffloadedSearch(
      loop, offload_pool, std::move(on_complete),
      [params, search_path, workspace_root = std::move(workspace_root)](
          const pike::CancelToken& tok) {
        return NativeFind(params, search_path, tok, workspace_root);
      });
}

}  // namespace pike::tools::detail
