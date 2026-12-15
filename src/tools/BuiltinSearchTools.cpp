#include "ToolWireSchemas.hpp"

#include "pike/support/FileUtils.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"
#include "pike/support/Utf8.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#if defined(PIKE_HAVE_PCRE2)
#ifndef PCRE2_CODE_UNIT_WIDTH
#define PCRE2_CODE_UNIT_WIDTH 8
#endif
#include <pcre2.h>
#endif

namespace pike::tools::detail {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kDefaultMaxBytes = std::size_t{50} * 1024U;
constexpr std::size_t kGrepMaxLineLength = 500U;
constexpr std::size_t kMaxLsScanEntries = 32768U;
constexpr std::size_t kBinaryProbeBytes = 8192U;
constexpr std::size_t kMaxSingleBufferBytes = std::size_t{4} * 1024U * 1024U;
constexpr std::size_t kStreamChunkBytes = std::size_t{256} * 1024U;
constexpr std::size_t kMaxBraceAlternatives = 32U;
constexpr std::size_t kMaxIgnoreFileBytes = std::size_t{256} * 1024U;

using SearchCallback = std::move_only_function<void(pike::Result<std::string>)>;

struct DirCloser {
  void operator()(DIR* d) const noexcept {
    if (d != nullptr) ::closedir(d);
  }
};
using UniqueDir = std::unique_ptr<DIR, DirCloser>;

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
                                 bool lines_truncated = false) {
  bool byte_truncated = false;
  std::string output;
  if (!lines.empty() && lines[0].size() <= kDefaultMaxBytes) {
    for (std::size_t i = 0; i < lines.size(); ++i) {
      const std::size_t add = lines[i].size() + (i > 0 ? 1U : 0U);
      if (output.size() + add > kDefaultMaxBytes) {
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
    notices.push_back(
        std::to_string(effective_limit) + " " + std::string{limit_noun} +
        " limit reached. Use limit=" + std::to_string(effective_limit * 2) +
        " for more" + (add_refine_hint ? ", or refine pattern" : ""));
  }
  if (byte_truncated) {
    notices.push_back(FormatSize(kDefaultMaxBytes) + " limit reached");
  }
  if (lines_truncated) {
    notices.push_back("Some lines truncated to " +
                      std::to_string(kGrepMaxLineLength) +
                      " chars. Use read tool to see full lines");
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

std::string TruncateGrepLine(std::string_view line, bool& any_truncated) {
  if (line.size() <= kGrepMaxLineLength) return std::string{line};
  any_truncated = true;
  return std::string{line.substr(
             0, pike::utf8::SafeCutHead(line, kGrepMaxLineLength))} +
         "... [truncated]";
}

std::optional<std::string> FindExecutableInPath(std::string_view name) {
  const char* path_env = std::getenv("PATH");
  if (path_env == nullptr) return std::nullopt;
  std::string_view rem{path_env};
  while (!rem.empty()) {
    const std::size_t colon = rem.find(':');
    const std::string_view dir =
        colon == std::string_view::npos ? rem : rem.substr(0, colon);
    if (!dir.empty()) {
      std::string cand{dir};
      if (cand.back() != '/') cand.push_back('/');
      cand.append(name);
      if (::access(cand.c_str(), X_OK) == 0) return cand;
    }
    if (colon == std::string_view::npos) break;
    rem.remove_prefix(colon + 1);
  }
  return std::nullopt;
}

bool CaseInsensitiveLess(std::string_view a, std::string_view b) noexcept {
  const std::size_t n = std::min(a.size(), b.size());
  for (std::size_t i = 0; i < n; ++i) {
    const char ca = pike::ToLowerAsciiChar(a[i]);
    const char cb = pike::ToLowerAsciiChar(b[i]);
    if (ca != cb) return ca < cb;
  }
  return a.size() != b.size() ? a.size() < b.size() : a < b;
}

std::string StripLeadingDotSlash(std::string_view glob) {
  const bool neg = !glob.empty() && glob.front() == '!';
  if (neg) glob.remove_prefix(1);
  while (glob.starts_with("./")) glob.remove_prefix(2);
  return neg ? ("!" + std::string{glob}) : std::string{glob};
}

std::string RelativizePath(const std::string& result_path,
                           const std::string& search_path) {
  const bool trailing = !result_path.empty() && result_path.back() == '/';
  std::string rel = result_path;
  if (!result_path.empty() && result_path.front() == '/') {
    const fs::path r = fs::path{result_path}.lexically_relative(search_path);
    if (!r.empty()) rel = r.generic_string();
  }
  while (rel.starts_with("./")) rel.erase(0, 2);
  if (trailing && !rel.empty() && rel.back() != '/') rel.push_back('/');
  return rel;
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

// Conservative extractor for a required contiguous literal substring inside a
// regex pattern. Never produces false negatives: returns empty when top-level
// alternation (`|`) is present or no unconditional literal of length >= 2 can
// be proven.
struct RegexPrefilter {
  std::string literal{};
  bool line_jump_safe{false};
};

bool IsOptionalQuantifierAt(std::string_view p, std::size_t idx) noexcept {
  if (idx >= p.size()) return false;
  if (p[idx] == '*' || p[idx] == '?') return true;
  if (p[idx] == '{') {
    return (idx + 1U < p.size() && p[idx + 1U] == '0') ||
           (idx + 1U < p.size() && p[idx + 1U] == ',');
  }
  return false;
}

bool IsEscapedRegexLiteral(char c) noexcept {
  constexpr std::string_view kEscLiterals = ".+*?()[]{}^$|\\/-_:;=@!~";
  return kEscLiterals.find(c) != std::string_view::npos;
}

bool PatternMayMatchNewline(std::string_view pattern) noexcept {
  for (std::size_t i = 0U; i < pattern.size(); ++i) {
    const char c = pattern[i];
    if (c == '\\' && i + 1U < pattern.size()) {
      const char nx = pattern[i + 1U];
      if (nx == 's' || nx == 'n' || nx == 'r' || nx == 'R' || nx == 'v' ||
          nx == 'W' || nx == 'D' || nx == 'S' || nx == 'p' || nx == 'P' ||
          nx == 'x' || nx == 'u') {
        return true;
      }
      ++i;
      continue;
    }
    if (c == '[' && i + 1U < pattern.size() && pattern[i + 1U] == '^') {
      return true;
    }
    if (c == '(' && i + 1U < pattern.size() && pattern[i + 1U] == '?') {
      // Inline flags like (?s) can enable DOTALL.
      return true;
    }
  }
  return false;
}

RegexPrefilter ExtractRegexPrefilter(std::string_view pattern,
                                     bool ignore_case) {
  if (pattern.size() < 2U) return {};
  if (ignore_case) {
    for (const char ch : pattern) {
      if (static_cast<unsigned char>(ch) >= 0x80U) return {};
    }
  }
  std::string best;
  std::string cur;
  int paren_depth = 0;
  bool in_class = false;
  auto commit_run = [&]() {
    if (cur.size() > best.size()) best = cur;
    cur.clear();
  };

  for (std::size_t i = 0U; i < pattern.size(); ++i) {
    const char c = pattern[i];
    if (in_class) {
      if (c == '\\' && i + 1U < pattern.size()) {
        ++i;
      } else if (c == ']') {
        in_class = false;
      }
      continue;
    }
    if (c == '\\') {
      if (i + 1U >= pattern.size()) break;
      const char nx = pattern[++i];
      if (paren_depth == 0 && IsEscapedRegexLiteral(nx)) {
        if (IsOptionalQuantifierAt(pattern, i + 1U)) {
          commit_run();
        } else {
          cur.push_back(nx);
        }
      } else {
        commit_run();
      }
      continue;
    }
    if (c == '[') {
      commit_run();
      in_class = true;
      if (i + 1U < pattern.size() && pattern[i + 1U] == '^') ++i;
      if (i + 1U < pattern.size() && pattern[i + 1U] == ']') ++i;
      continue;
    }
    if (c == '(') {
      commit_run();
      ++paren_depth;
      continue;
    }
    if (c == ')') {
      commit_run();
      if (paren_depth > 0) --paren_depth;
      continue;
    }
    if (paren_depth > 0) continue;
    if (c == '|') return {};  // Top-level alternation: no single required lit.
    constexpr std::string_view kOps = ".+*?{}^$";
    if (kOps.find(c) != std::string_view::npos) {
      commit_run();
      continue;
    }
    if (IsOptionalQuantifierAt(pattern, i + 1U)) {
      commit_run();
      continue;
    }
    cur.push_back(c);
  }
  commit_run();
  if (best.size() < 2U) return {};
  if (ignore_case) best = pike::ToLowerAscii(best);
  return RegexPrefilter{
      .literal = std::move(best),
      .line_jump_safe = !PatternMayMatchNewline(pattern),
  };
}

bool CanUseNativeGrep(const GrepParams& params) noexcept {
  if (params.pattern.empty()) return false;
  if (params.pattern.find('\n') != std::string::npos ||
      params.pattern.find('\r') != std::string::npos) {
    return false;
  }
  if (IsLiteralFastPath(params)) return true;
#if defined(PIKE_HAVE_PCRE2)
  return true;
#else
  return false;
#endif
}

#if defined(PIKE_HAVE_PCRE2)
struct Pcre2MatchData {
  pcre2_match_data* raw{nullptr};
  Pcre2MatchData() = default;
  explicit Pcre2MatchData(const pcre2_code* code) noexcept
      : raw(code != nullptr
                ? pcre2_match_data_create_from_pattern(code, nullptr)
                : nullptr) {}
  ~Pcre2MatchData() noexcept {
    if (raw != nullptr) pcre2_match_data_free(raw);
  }
  Pcre2MatchData(const Pcre2MatchData&) = delete;
  Pcre2MatchData& operator=(const Pcre2MatchData&) = delete;
  Pcre2MatchData(Pcre2MatchData&& other) noexcept : raw(other.raw) {
    other.raw = nullptr;
  }
  Pcre2MatchData& operator=(Pcre2MatchData&& other) noexcept {
    if (this != &other) {
      if (raw != nullptr) pcre2_match_data_free(raw);
      raw = other.raw;
      other.raw = nullptr;
    }
    return *this;
  }
};

struct CompiledPcre2 {
  pcre2_code* code{nullptr};
  CompiledPcre2() = default;
  explicit CompiledPcre2(pcre2_code* c) noexcept : code(c) {}
  ~CompiledPcre2() noexcept {
    if (code != nullptr) pcre2_code_free(code);
  }
  CompiledPcre2(const CompiledPcre2&) = delete;
  CompiledPcre2& operator=(const CompiledPcre2&) = delete;
  CompiledPcre2(CompiledPcre2&& other) noexcept : code(other.code) {
    other.code = nullptr;
  }
  CompiledPcre2& operator=(CompiledPcre2&& other) noexcept {
    if (this != &other) {
      if (code != nullptr) pcre2_code_free(code);
      code = other.code;
      other.code = nullptr;
    }
    return *this;
  }

  static pike::Result<CompiledPcre2> Compile(std::string_view pattern,
                                             bool literal, bool ignore_case) {
    std::uint32_t opts = PCRE2_UTF | PCRE2_UCP | PCRE2_MULTILINE;
#ifdef PCRE2_MATCH_INVALID_UTF
    opts |= PCRE2_MATCH_INVALID_UTF;
#endif
    if (literal) opts |= PCRE2_LITERAL;
    if (ignore_case) opts |= PCRE2_CASELESS;
    int err_code = 0;
    PCRE2_SIZE err_off = 0;
    pcre2_code* compiled =
        pcre2_compile(reinterpret_cast<PCRE2_SPTR>(pattern.data()),
                      pattern.size(), opts, &err_code, &err_off, nullptr);
    if (compiled == nullptr) {
      std::array<PCRE2_UCHAR, 256> msg_buf{};
      const int n =
          pcre2_get_error_message(err_code, msg_buf.data(), msg_buf.size());
      const std::string detail =
          n > 0 ? std::string{reinterpret_cast<const char*>(msg_buf.data()),
                              static_cast<std::size_t>(n)}
                : std::string{"regex syntax error"};
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        "invalid regex pattern at offset " +
                            std::to_string(err_off) + ": " + detail);
    }
    (void)pcre2_jit_compile(compiled, PCRE2_JIT_COMPLETE);
    return CompiledPcre2{compiled};
  }

  [[nodiscard]] std::size_t FindNext(const char* buf, std::size_t len,
                                     std::size_t start,
                                     Pcre2MatchData& md) const noexcept {
    if (code == nullptr || md.raw == nullptr || start > len) {
      return std::string_view::npos;
    }
    const int rc = pcre2_match(code, reinterpret_cast<PCRE2_SPTR>(buf), len,
                               start, 0U, md.raw, nullptr);
    if (rc < 0) return std::string_view::npos;
    const PCRE2_SIZE* ovec = pcre2_get_ovector_pointer(md.raw);
    return static_cast<std::size_t>(ovec[0]);
  }
};
#else
struct Pcre2MatchData {};
struct CompiledPcre2 {
  static pike::Result<CompiledPcre2> Compile(std::string_view, bool, bool) {
    return CompiledPcre2{};
  }
  [[nodiscard]] std::size_t FindNext(const char*, std::size_t, std::size_t,
                                     Pcre2MatchData&) const noexcept {
    return std::string_view::npos;
  }
};
#endif

bool HasGitAncestor(const std::string& start_dir) {
  std::string cur = start_dir;
  for (;;) {
    struct stat git_st{};
    if (::stat((cur + "/.git").c_str(), &git_st) == 0) return true;
    const std::string parent = pike::DirectoryOfPath(cur);
    if (parent == cur || parent == ".") return false;
    cur = parent;
  }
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

bool MatchCharClass(std::string_view pat, std::size_t& idx, char ch,
                    bool ignore_case) noexcept {
  const std::size_t close = pat.find(']', idx + 1U);
  if (close == std::string_view::npos || ch == '/') return false;
  std::size_t p = idx + 1U;
  bool negate = false;
  if (p < close && (pat[p] == '!' || pat[p] == '^')) {
    negate = true;
    ++p;
  }
  const unsigned char target =
      static_cast<unsigned char>(ignore_case ? pike::ToLowerAsciiChar(ch) : ch);
  bool matched = false;
  while (p < close) {
    const unsigned char lo = static_cast<unsigned char>(
        ignore_case ? pike::ToLowerAsciiChar(pat[p]) : pat[p]);
    if (p + 2U < close && pat[p + 1U] == '-') {
      const unsigned char hi = static_cast<unsigned char>(
          ignore_case ? pike::ToLowerAsciiChar(pat[p + 2U]) : pat[p + 2U]);
      if (target >= lo && target <= hi) matched = true;
      p += 3U;
    } else {
      if (target == lo) matched = true;
      ++p;
    }
  }
  idx = close;
  return negate ? !matched : matched;
}

std::optional<bool> TryMatchGlobFastPath(std::string_view pattern,
                                         std::string_view text,
                                         bool ignore_case) noexcept {
  const std::size_t plen = pattern.size();
  const std::size_t tlen = text.size();
  if (pattern.find_first_of("*?[\\") == std::string_view::npos) {
    if (plen != tlen) return false;
    return ignore_case ? pike::EqualsIgnoreCaseAscii(pattern, text)
                       : (pattern == text);
  }
  if (plen >= 2U && pattern[0] == '*' && pattern[1] != '*' &&
      pattern.find_first_of("*?[\\", 1U) == std::string_view::npos) {
    const std::string_view suffix = pattern.substr(1U);
    if (tlen < suffix.size()) return false;
    const std::size_t prefix_len = tlen - suffix.size();
    if (text.substr(0U, prefix_len).find('/') != std::string_view::npos) {
      return false;
    }
    const std::string_view tail = text.substr(prefix_len);
    return ignore_case ? pike::EqualsIgnoreCaseAscii(tail, suffix)
                       : (tail == suffix);
  }
  return std::nullopt;
}

void StepGlobDoubleStar(std::string_view text, bool followed_by_slash,
                        const std::uint8_t* prev, std::uint8_t* curr) noexcept {
  const std::size_t tlen = text.size();
  if (followed_by_slash) {
    // "**/" matches zero or more path segments (including empty).
    for (std::size_t j = 0; j <= tlen; ++j) {
      if (prev[j] == 0) continue;
      curr[j] = 1;
      for (std::size_t k = j; k < tlen; ++k) {
        if (text[k] == '/') curr[k + 1U] = 1;
      }
    }
    return;
  }
  std::uint8_t seen = 0;
  for (std::size_t j = 0; j <= tlen; ++j) {
    seen = (seen != 0 || prev[j] != 0) ? 1 : 0;
    curr[j] = seen;
  }
}

void StepGlobSingleStar(std::string_view text, const std::uint8_t* prev,
                        std::uint8_t* curr) noexcept {
  const std::size_t tlen = text.size();
  for (std::size_t j = 0; j <= tlen; ++j) {
    if (prev[j] == 0) continue;
    curr[j] = 1;
    for (std::size_t k = j; k < tlen && text[k] != '/'; ++k) {
      curr[k + 1U] = 1;
    }
  }
}

void StepGlobCharClass(std::string_view pattern, std::size_t start_idx,
                       std::string_view text, bool ignore_case,
                       const std::uint8_t* prev, std::uint8_t* curr) noexcept {
  for (std::size_t j = 0; j < text.size(); ++j) {
    if (prev[j] == 0) continue;
    std::size_t probe = start_idx;
    if (MatchCharClass(pattern, probe, text[j], ignore_case)) {
      curr[j + 1U] = 1;
    }
  }
}

void StepGlobLiteral(char lit, bool is_q, bool ignore_case,
                     std::string_view text, const std::uint8_t* prev,
                     std::uint8_t* curr) noexcept {
  const char folded = ignore_case ? pike::ToLowerAsciiChar(lit) : lit;
  for (std::size_t j = 0; j < text.size(); ++j) {
    if (prev[j] == 0) continue;
    const bool hit = is_q ? (text[j] != '/')
                          : ((ignore_case ? pike::ToLowerAsciiChar(text[j])
                                          : text[j]) == folded);
    if (hit) curr[j + 1U] = 1;
  }
}

bool MatchGlobSingle(std::string_view pattern, std::string_view text,
                     bool ignore_case) {
  if (const auto fast = TryMatchGlobFastPath(pattern, text, ignore_case);
      fast.has_value()) {
    return *fast;
  }

  const std::size_t plen = pattern.size();
  const std::size_t tlen = text.size();
  constexpr std::size_t kStackBuf = 256U;
  std::array<std::uint8_t, kStackBuf> stack_prev{};
  std::array<std::uint8_t, kStackBuf> stack_curr{};
  std::vector<std::uint8_t> heap_prev;
  std::vector<std::uint8_t> heap_curr;
  std::uint8_t* prev = stack_prev.data();
  std::uint8_t* curr = stack_curr.data();
  if (tlen + 1U > kStackBuf) {
    heap_prev.assign(tlen + 1U, 0);
    heap_curr.assign(tlen + 1U, 0);
    prev = heap_prev.data();
    curr = heap_curr.data();
  }
  prev[0] = 1;
  for (std::size_t i = 0; i < plen; ++i) {
    std::memset(curr, 0, tlen + 1U);
    if (pattern[i] == '*' && i + 1U < plen && pattern[i + 1U] == '*') {
      const bool at_segment_start = (i == 0U || pattern[i - 1U] == '/');
      ++i;
      const bool followed_by_slash =
          at_segment_start && (i + 1U < plen && pattern[i + 1U] == '/');
      if (followed_by_slash) ++i;
      StepGlobDoubleStar(text, followed_by_slash, prev, curr);
    } else if (pattern[i] == '*') {
      StepGlobSingleStar(text, prev, curr);
    } else if (pattern[i] == '[' &&
               pattern.find(']', i + 1U) != std::string_view::npos) {
      const std::size_t end_idx = pattern.find(']', i + 1U);
      StepGlobCharClass(pattern, i, text, ignore_case, prev, curr);
      i = end_idx;
    } else {
      char lit = pattern[i];
      bool is_q = (lit == '?');
      if (lit == '\\' && i + 1U < plen) {
        lit = pattern[++i];
        is_q = false;
      }
      StepGlobLiteral(lit, is_q, ignore_case, text, prev, curr);
    }
    std::swap(prev, curr);
  }
  return prev[tlen] != 0;
}

std::vector<std::string> ExpandBraceGlob(std::string_view pattern) {
  std::vector<std::string> result{std::string{pattern}};
  for (std::size_t pass = 0; pass < 4U; ++pass) {
    bool expanded_any = false;
    std::vector<std::string> next;
    for (const std::string& cur : result) {
      const std::size_t open = cur.find('{');
      if (open == std::string::npos) {
        next.push_back(cur);
        continue;
      }
      int depth = 0;
      std::size_t close = std::string::npos;
      std::vector<std::size_t> commas;
      for (std::size_t i = open; i < cur.size(); ++i) {
        if (cur[i] == '{') {
          ++depth;
        } else if (cur[i] == '}') {
          if (--depth == 0) {
            close = i;
            break;
          }
        } else if (cur[i] == ',' && depth == 1) {
          commas.push_back(i);
        }
      }
      if (close == std::string::npos || commas.empty()) {
        next.push_back(cur);
        continue;
      }
      expanded_any = true;
      const std::string_view prefix = std::string_view{cur}.substr(0, open);
      const std::string_view suffix = std::string_view{cur}.substr(close + 1U);
      std::size_t seg_start = open + 1U;
      commas.push_back(close);
      for (const std::size_t cpos : commas) {
        if (next.size() >= kMaxBraceAlternatives) break;
        std::string item;
        item.reserve(prefix.size() + (cpos - seg_start) + suffix.size());
        item.append(prefix);
        item.append(std::string_view{cur}.substr(seg_start, cpos - seg_start));
        item.append(suffix);
        next.push_back(std::move(item));
        seg_start = cpos + 1U;
      }
    }
    result = std::move(next);
    if (!expanded_any || result.size() >= kMaxBraceAlternatives) break;
  }
  return result;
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

  static CompiledGlob Compile(std::string_view raw, bool allow_negation,
                              bool ignore_case_flag) {
    CompiledGlob g;
    g.ignore_case = ignore_case_flag;
    std::string cleaned = StripLeadingDotSlash(raw);
    std::string_view sv = cleaned;
    if (allow_negation && !sv.empty() && sv.front() == '!') {
      g.negated = true;
      sv.remove_prefix(1);
    }
    for (const std::string& alt_raw : ExpandBraceGlob(sv)) {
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

struct IgnoreRule {
  std::string pattern{};
  bool negated{false};
  bool dir_only{false};
  bool anchored{false};
};

struct IgnoreLayer {
  // Prefix of the directory owning this ignore file, relative to search_path,
  // with trailing '/' if non-empty (e.g. "src/"). Empty for root or ancestors.
  std::string sub_prefix{};
  // When loaded from an ancestor above search_path, this is search_path's
  // relative path inside that ancestor (with trailing '/').
  std::string ancestor_rel{};
  std::vector<IgnoreRule> rules{};
};

void ParseIgnoreContent(std::string_view content,
                        std::vector<IgnoreRule>& out) {
  std::size_t pos = 0;
  while (pos < content.size()) {
    const std::size_t nl = content.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? content.substr(pos)
                                : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1U;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    // Trim unescaped trailing spaces.
    while (!line.empty() && line.back() == ' ') {
      if (line.size() >= 2U && line[line.size() - 2U] == '\\') break;
      line.remove_suffix(1);
    }
    if (line.empty() || line.front() == '#') continue;

    IgnoreRule rule;
    if (line.front() == '!') {
      rule.negated = true;
      line.remove_prefix(1);
    }
    if (line.starts_with("\\#") || line.starts_with("\\!")) {
      line.remove_prefix(1);
    }
    if (line.empty()) continue;

    if (line.back() == '/') {
      rule.dir_only = true;
      while (!line.empty() && line.back() == '/') line.remove_suffix(1);
    }
    if (line.empty()) continue;

    const bool leading_slash = (line.front() == '/');
    if (leading_slash) line.remove_prefix(1);
    if (line.empty()) continue;

    rule.anchored = leading_slash || (line.find('/') != std::string_view::npos);
    rule.pattern.assign(line);
    out.push_back(std::move(rule));
  }
}

std::size_t ReadFdInto(int fd, std::string& buf, std::size_t target_bytes) {
  buf.resize(target_bytes);
  std::size_t got = 0U;
  while (got < target_bytes) {
    const ssize_t n = ::read(fd, buf.data() + got, target_bytes - got);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    got += static_cast<std::size_t>(n);
  }
  buf.resize(got);
  return got;
}

void ReadIgnoreFd(int fd, std::vector<IgnoreRule>& out) {
  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
    return;
  }
  const std::size_t to_read = std::min<std::size_t>(
      static_cast<std::size_t>(st.st_size), kMaxIgnoreFileBytes);
  std::string buf;
  (void)ReadFdInto(fd, buf, to_read);
  ParseIgnoreContent(buf, out);
}

void ReadIgnoreFileAt(int dir_fd, const char* filename,
                      std::vector<IgnoreRule>& out) {
  const int raw_fd = ::openat(dir_fd, filename, O_RDONLY | O_CLOEXEC);
  if (raw_fd < 0) return;
  pike::UniqueFd fd{raw_fd};
  ReadIgnoreFd(fd.Get(), out);
}

void ReadIgnoreFilePath(const std::string& path, std::vector<IgnoreRule>& out) {
  const int raw_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (raw_fd < 0) return;
  pike::UniqueFd fd{raw_fd};
  ReadIgnoreFd(fd.Get(), out);
}

bool MatchIgnoreRule(const IgnoreRule& rule, std::string_view layer_rel_path,
                     std::string_view basename, bool is_dir) {
  if (rule.dir_only && !is_dir) return false;
  if (rule.anchored) {
    return MatchGlobSingle(rule.pattern, layer_rel_path, false);
  }
  return MatchGlobSingle(rule.pattern, basename, false);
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

std::shared_ptr<const IgnoreNode> BuildInitialIgnoreChain(
    const std::string& search_path, std::string_view workspace_root) {
  std::shared_ptr<const IgnoreNode> head;
  auto push_layer = [&](IgnoreLayer layer) {
    head = std::make_shared<IgnoreNode>(
        IgnoreNode{.layer = std::move(layer), .parent = std::move(head)});
  };
  std::vector<std::string> parents;
  std::string cur = search_path;
  std::string git_root;
  for (;;) {
    struct stat git_st{};
    if (::stat((cur + "/.git").c_str(), &git_st) == 0) {
      git_root = cur;
      break;
    }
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
      if (!git_root.empty() && anc == git_root) {
        ReadIgnoreFilePath(git_root + "/.git/info/exclude", rules);
      }
      ReadIgnoreFilePath(anc + "/.gitignore", rules);
      ReadIgnoreFilePath(anc + "/.ignore", rules);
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
  } else if (git_root == search_path) {
    std::vector<IgnoreRule> rules;
    ReadIgnoreFilePath(git_root + "/.git/info/exclude", rules);
    if (!rules.empty()) {
      push_layer(IgnoreLayer{
          .sub_prefix = {}, .ancestor_rel = {}, .rules = std::move(rules)});
    }
  }
  return head;
}

struct DirIgnoreFlags {
  bool has_gitignore{false};
  bool has_ignore{false};
  bool has_extra{false};
};

std::shared_ptr<const IgnoreNode> ExtendIgnoreChain(
    const std::shared_ptr<const IgnoreNode>& parent, int dir_fd,
    std::string_view rel_dir, const DirIgnoreFlags& flags,
    const char* extra_ignore_file) {
  if (!flags.has_gitignore && !flags.has_ignore && !flags.has_extra) {
    return parent;
  }
  std::vector<IgnoreRule> rules;
  if (flags.has_gitignore) ReadIgnoreFileAt(dir_fd, ".gitignore", rules);
  if (flags.has_ignore) ReadIgnoreFileAt(dir_fd, ".ignore", rules);
  if (flags.has_extra && extra_ignore_file != nullptr) {
    ReadIgnoreFileAt(dir_fd, extra_ignore_file, rules);
  }
  if (rules.empty()) return parent;
  std::string prefix{rel_dir};
  if (!prefix.empty() && prefix.back() != '/') prefix.push_back('/');
  return std::make_shared<IgnoreNode>(
      IgnoreNode{.layer = IgnoreLayer{.sub_prefix = std::move(prefix),
                                      .ancestor_rel = {},
                                      .rules = std::move(rules)},
                 .parent = parent});
}

// ---- SSE2 SIMD Literal Search & Newline Counting ---------------------------

[[nodiscard]] std::uint64_t CountNewlinesFast(const char* data,
                                              std::size_t len) noexcept {
  std::uint64_t count = 0U;
  std::size_t i = 0U;
#if defined(__SSE2__)
  const __m128i lf = _mm_set1_epi8('\n');
  while (i + 16U <= len) {
    __m128i v;
    std::memcpy(&v, data + i, sizeof(v));
    const unsigned mask =
        static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, lf)));
    count += static_cast<std::uint64_t>(std::popcount(mask));
    i += 16U;
  }
#endif
  while (i < len) {
    if (data[i] == '\n') ++count;
    ++i;
  }
  return count;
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

std::string FormatGrepPath(const std::string& file_path,
                           const std::string& search_path, bool is_directory) {
  if (is_directory) {
    if (std::string rel = RelativizePath(file_path, search_path);
        !rel.empty() && !rel.starts_with("..")) {
      return rel;
    }
  }
  return fs::path{file_path}.filename().string();
}

// ---- Native In-Process SIMD Grep -------------------------------------------

struct StructuredGrepMatch {
  std::string path{};
  std::uint64_t line{0};
  std::string text{};
  bool is_match{true};
};

struct StructuredFindEntry {
  std::string path{};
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

std::string FormatStructuredGrepJson(
    const std::vector<StructuredGrepMatch>& matches,
    std::uint64_t total_matches, bool truncated) {
  pike::json::Writer w;
  w.BeginObject();
  w.Key("matches");
  w.BeginArray();
  std::vector<std::string_view> seen_files;
  for (const StructuredGrepMatch& m : matches) {
    if (m.is_match && (seen_files.empty() || seen_files.back() != m.path) &&
        std::find(seen_files.begin(), seen_files.end(), m.path) ==
            seen_files.end()) {
      seen_files.push_back(m.path);
    }
    w.BeginObject();
    w.Field("path", m.path);
    w.Field("line", m.line);
    w.Field("text", m.text);
    if (!m.is_match) {
      w.Field("is_context", true);
    }
    w.EndObject();
  }
  w.EndArray();
  w.Field("files_matched", static_cast<std::uint64_t>(seen_files.size()));
  w.Field("total_matches", total_matches);
  w.Field("truncated", truncated);
  w.EndObject();
  return w.Finish();
}

std::string FormatStructuredFindJson(
    std::string_view root_prefix,
    const std::vector<StructuredFindEntry>& entries, bool truncated) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("root", root_prefix.empty() ? std::string_view{"."} : root_prefix);
  w.Key("files");
  w.BeginArray();
  for (const StructuredFindEntry& e : entries) {
    w.BeginObject();
    w.Field("path", e.path);
    w.Field("rel_path", e.rel_path);
    w.Field("is_dir", e.is_dir);
    w.Field("size_bytes", e.size_bytes);
    w.EndObject();
  }
  w.EndArray();
  w.Field("total", static_cast<std::uint64_t>(entries.size()));
  w.Field("truncated", truncated);
  w.EndObject();
  return w.Finish();
}

struct GrepOutputBuffer {
  std::vector<std::string> lines{};
  std::vector<StructuredGrepMatch> structured_matches{};
  std::size_t bytes{0};
  bool lines_truncated{false};
  bool structured{false};

  void PushLine(std::string_view display_path, std::uint64_t line_number,
                std::string_view line_text, bool is_match) {
    if (!line_text.empty() && line_text.back() == '\n') {
      line_text.remove_suffix(1);
    }
    if (!line_text.empty() && line_text.back() == '\r') {
      line_text.remove_suffix(1);
    }
    std::string trimmed_line = TruncateGrepLine(line_text, lines_truncated);
    if (structured) {
      structured_matches.push_back(StructuredGrepMatch{
          .path = std::string{display_path},
          .line = line_number,
          .text = std::move(trimmed_line),
          .is_match = is_match,
      });
      return;
    }
    const char sep = is_match ? ':' : '-';
    std::string formatted;
    formatted.reserve(display_path.size() + 16U + trimmed_line.size());
    formatted.append(display_path);
    formatted.push_back(sep);
    formatted.append(std::to_string(line_number));
    formatted.push_back(sep);
    formatted.push_back(' ');
    formatted.append(trimmed_line);
    const std::size_t add = formatted.size() + 1U;
    if (bytes == 0U || bytes - 1U <= kDefaultMaxBytes) {
      lines.push_back(std::move(formatted));
    }
    bytes += add;
  }
};

struct GrepMatcher {
  std::string needle{};
  std::string prefilter{};
  bool prefilter_line_jump{false};
  bool ignore_case{false};
  bool use_regex{false};
  const CompiledPcre2* regex{nullptr};

  [[nodiscard]] std::size_t FindNext(const char* buf, std::size_t len,
                                     std::size_t start,
                                     Pcre2MatchData& md) const noexcept {
    if (use_regex) {
      if (regex == nullptr) return std::string_view::npos;
      if (prefilter_line_jump && !prefilter.empty()) {
        const std::size_t pre =
            FindLiteralSimd(buf, len, start, prefilter, ignore_case);
        if (pre == std::string_view::npos) return std::string_view::npos;
        std::size_t ls = pre;
        while (ls > start && buf[ls - 1U] != '\n') --ls;
        start = ls;
      }
      return regex->FindNext(buf, len, start, md);
    }
    return FindLiteralSimd(buf, len, start, needle, ignore_case);
  }
};

struct NativeGrepState {
  const GrepParams& params;
  GrepMatcher matcher{};
  std::optional<CompiledGlob> glob{};
  std::uint64_t effective_limit{1};
  const pike::CancelToken& cancel_token;
  GrepOutputBuffer output{};
  std::uint64_t match_count{0};
  bool match_limit_reached{false};
  std::size_t files_visited{0};
  std::string scratch{};
  Pcre2MatchData match_data{};
};

std::size_t FindLineStart(const char* buf, std::size_t pos) noexcept {
  while (pos > 0U && buf[pos - 1U] != '\n') --pos;
  return pos;
}

std::size_t FindLineEnd(const char* buf, std::size_t len,
                        std::size_t pos) noexcept {
  const void* nl = std::memchr(buf + pos, '\n', len - pos);
  return nl == nullptr
             ? len
             : static_cast<std::size_t>(static_cast<const char*>(nl) - buf);
}

void EmitContextLinesBefore(GrepOutputBuffer& output, std::uint64_t ctx,
                            std::string_view display_path, const char* buf,
                            std::size_t line_start, std::uint64_t line_number,
                            std::uint64_t last_emitted_line) {
  if (ctx == 0U || line_number <= 1U) return;
  const std::uint64_t want_from = line_number > ctx ? (line_number - ctx) : 1U;
  const std::uint64_t emit_from = std::max(want_from, last_emitted_line + 1U);
  if (emit_from >= line_number) return;

  const std::uint64_t count = line_number - emit_from;
  std::vector<std::pair<std::size_t, std::size_t>> spans;
  spans.reserve(static_cast<std::size_t>(count));
  std::size_t cur_end = line_start;
  for (std::uint64_t k = 0; k < count && cur_end > 0U; ++k) {
    const std::size_t prev_end = cur_end - 1U;
    const std::size_t prev_start = FindLineStart(buf, prev_end);
    spans.emplace_back(prev_start, prev_end);
    cur_end = prev_start;
  }
  std::uint64_t ln = line_number - spans.size();
  for (auto it = spans.rbegin(); it != spans.rend(); ++it, ++ln) {
    output.PushLine(display_path, ln,
                    std::string_view{buf + it->first, it->second - it->first},
                    false);
  }
}

pike::Status ScanBufferForGrep(NativeGrepState& st,
                               std::string_view display_path, const char* buf,
                               std::size_t len,
                               std::uint64_t base_line_number) {
  if (len == 0U || (!st.matcher.use_regex && st.matcher.needle.empty())) {
    return pike::Ok();
  }
  if (st.matcher.use_regex && !st.matcher.prefilter.empty() &&
      FindLiteralSimd(buf, len, 0U, st.matcher.prefilter,
                      st.matcher.ignore_case) == std::string_view::npos) {
    return pike::Ok();
  }
  std::size_t scan_pos = 0U;
  std::size_t counted_pos = 0U;
  std::uint64_t current_line = base_line_number;
  std::uint64_t last_emitted_line =
      base_line_number > 0U ? (base_line_number - 1U) : 0U;
  std::size_t trailing_end_off = 0U;
  std::uint64_t trailing_target_line = 0U;

  auto flush_trailing_up_to = [&](std::uint64_t up_to_line) {
    while (trailing_target_line > 0U &&
           last_emitted_line < trailing_target_line &&
           last_emitted_line < up_to_line && trailing_end_off < len) {
      const std::size_t ls = trailing_end_off;
      const std::size_t le = FindLineEnd(buf, len, ls);
      ++last_emitted_line;
      st.output.PushLine(display_path, last_emitted_line,
                         std::string_view{buf + ls, le - ls}, false);
      trailing_end_off = (le < len) ? (le + 1U) : len;
    }
  };

  std::size_t iter = 0U;
  while (scan_pos < len) {
    if ((++iter & 0xFFU) == 0U && st.cancel_token.IsCancelled()) {
      return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
    }
    const std::size_t hit =
        st.matcher.FindNext(buf, len, scan_pos, st.match_data);
    if (hit == std::string_view::npos) break;

    const std::size_t line_start = FindLineStart(buf, hit);
    const std::size_t line_end = FindLineEnd(buf, len, hit);
    current_line +=
        CountNewlinesFast(buf + counted_pos, line_start - counted_pos);
    counted_pos = line_start;
    scan_pos = (line_end < len) ? (line_end + 1U) : len;

    if (st.match_count >= st.effective_limit) {
      st.match_limit_reached = true;
      break;
    }

    if (st.params.context > 0U) {
      flush_trailing_up_to(current_line - 1U);
      EmitContextLinesBefore(st.output, st.params.context, display_path, buf,
                             line_start, current_line, last_emitted_line);
    }

    ++st.match_count;
    st.output.PushLine(
        display_path, current_line,
        std::string_view{buf + line_start, line_end - line_start}, true);
    last_emitted_line = current_line;
    if (st.params.context > 0U) {
      trailing_end_off = scan_pos;
      trailing_target_line = current_line + st.params.context;
    }
  }

  if (st.params.context > 0U && trailing_target_line > 0U) {
    flush_trailing_up_to(trailing_target_line);
  }
  return pike::Ok();
}

pike::Status ScanLargeFileStreaming(NativeGrepState& st, int fd,
                                    std::string_view display_path) {
  std::string carry;
  std::string chunk(kStreamChunkBytes, '\0');
  std::uint64_t base_line = 1U;
  bool checked_binary = false;
  for (;;) {
    if (st.cancel_token.IsCancelled()) {
      return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
    }
    const ssize_t n = ::read(fd, chunk.data(), chunk.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      return pike::Ok();
    }
    if (n == 0) break;
    const auto read_len = static_cast<std::size_t>(n);
    if (!checked_binary) {
      checked_binary = true;
      if (std::memchr(chunk.data(), '\0',
                      std::min(read_len, kBinaryProbeBytes)) != nullptr) {
        return pike::Ok();
      }
    }
    carry.append(chunk.data(), read_len);
    const std::size_t last_nl = carry.rfind('\n');
    if (last_nl == std::string::npos) {
      // Single huge line > chunk; guard memory if line is unbounded.
      if (carry.size() > kMaxSingleBufferBytes) {
        PIKE_TRY(ScanBufferForGrep(st, display_path, carry.data(), carry.size(),
                                   base_line));
        carry.clear();
        if (st.match_limit_reached) return pike::Ok();
      }
      continue;
    }
    const std::size_t process_len = last_nl + 1U;
    PIKE_TRY(ScanBufferForGrep(st, display_path, carry.data(), process_len,
                               base_line));
    if (st.match_limit_reached) return pike::Ok();
    base_line += CountNewlinesFast(carry.data(), process_len);
    carry.erase(0, process_len);
  }
  if (!carry.empty()) {
    PIKE_TRY(ScanBufferForGrep(st, display_path, carry.data(), carry.size(),
                               base_line));
  }
  return pike::Ok();
}

pike::Status ScanFdForGrep(NativeGrepState& st, int fd,
                           std::string_view display_path) {
  struct stat est{};
  if (::fstat(fd, &est) != 0 || !S_ISREG(est.st_mode) || est.st_size <= 0) {
    return pike::Ok();
  }
  const auto file_size = static_cast<std::size_t>(est.st_size);
  if (file_size > kMaxSingleBufferBytes && st.params.context == 0U) {
    return ScanLargeFileStreaming(st, fd, display_path);
  }
  if (file_size > std::size_t{64} * 1024U * 1024U) {
    // Huge file with context: stream without context crossing overhead cap.
    return ScanLargeFileStreaming(st, fd, display_path);
  }

  const std::size_t got = ReadFdInto(fd, st.scratch, file_size);
  if (got == 0U) return pike::Ok();
  if (std::memchr(st.scratch.data(), '\0', std::min(got, kBinaryProbeBytes)) !=
      nullptr) {
    return pike::Ok();
  }
  return ScanBufferForGrep(st, display_path, st.scratch.data(), got, 1U);
}

struct DirEntry {
  std::string name{};
  bool is_dir{false};
  bool is_reg{false};
};

struct DirScanResult {
  std::vector<DirEntry> entries{};
  DirIgnoreFlags ignore_flags{};
};

DirScanResult ReadDirEntriesFast(DIR* dir, int dir_fd,
                                 const char* extra_ignore_file,
                                 bool sort_entries) {
  DirScanResult out;
  const std::string_view extra_sv = extra_ignore_file != nullptr
                                        ? std::string_view{extra_ignore_file}
                                        : std::string_view{};
  while (struct dirent* ent = ::readdir(dir)) {
    const std::string_view name{ent->d_name};
    if (name == "." || name == ".." || name == ".git") continue;
    if (name == ".gitignore") {
      out.ignore_flags.has_gitignore = true;
    } else if (name == ".ignore") {
      out.ignore_flags.has_ignore = true;
    } else if (!extra_sv.empty() && name == extra_sv) {
      out.ignore_flags.has_extra = true;
    }
    bool is_dir = false;
    bool is_reg = false;
    if (ent->d_type == DT_DIR) {
      is_dir = true;
    } else if (ent->d_type == DT_REG) {
      is_reg = true;
    } else if (ent->d_type == DT_UNKNOWN) {
      struct stat st{};
      if (::fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        is_dir = S_ISDIR(st.st_mode);
        is_reg = S_ISREG(st.st_mode);
      }
    }
    out.entries.push_back(DirEntry{
        .name = std::string{name}, .is_dir = is_dir, .is_reg = is_reg});
  }
  if (sort_entries) {
    std::sort(
        out.entries.begin(), out.entries.end(),
        [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
  }
  return out;
}

struct DirTask {
  std::string full_path{};
  std::string rel_dir{};
  std::shared_ptr<const IgnoreNode> ignore{};
};

using DirTaskStack = std::vector<std::shared_ptr<void>>;

struct ParallelFileOutcome {
  std::string display_path{};
  GrepOutputBuffer output{};
  std::uint64_t matches{0};
  bool limit_reached{false};
};

void MergeFileOutcome(NativeGrepState& dst, ParallelFileOutcome& src) {
  if (dst.match_limit_reached) return;
  if (src.output.lines_truncated) dst.output.lines_truncated = true;
  const std::uint64_t remaining = dst.effective_limit > dst.match_count
                                      ? (dst.effective_limit - dst.match_count)
                                      : 0U;
  if (src.matches <= remaining) {
    if (dst.output.structured) {
      for (auto& m : src.output.structured_matches) {
        dst.output.structured_matches.push_back(std::move(m));
      }
    } else {
      for (auto& line : src.output.lines) {
        const std::size_t add = line.size() + 1U;
        if (dst.output.bytes == 0U ||
            dst.output.bytes - 1U <= kDefaultMaxBytes) {
          dst.output.lines.push_back(std::move(line));
        }
        dst.output.bytes += add;
      }
    }
    dst.match_count += src.matches;
    if (src.limit_reached) dst.match_limit_reached = true;
    return;
  }
  dst.match_limit_reached = true;
  if (dst.output.structured) {
    std::uint64_t kept = 0U;
    std::uint64_t trailing_end = 0U;
    bool hit_cap = false;
    for (auto& m : src.output.structured_matches) {
      if (!hit_cap) {
        if (m.is_match && ++kept >= remaining) {
          hit_cap = true;
          trailing_end = m.line + dst.params.context;
        }
        dst.output.structured_matches.push_back(std::move(m));
      } else if (!m.is_match && m.line <= trailing_end) {
        dst.output.structured_matches.push_back(std::move(m));
      } else {
        break;
      }
    }
    dst.match_count += kept;
  } else {
    std::uint64_t kept = 0U;
    for (auto& line : src.output.lines) {
      const bool is_match_line = line.find(": ") != std::string::npos;
      if (is_match_line && kept >= remaining) break;
      if (is_match_line) ++kept;
      const std::size_t add = line.size() + 1U;
      if (dst.output.bytes == 0U || dst.output.bytes - 1U <= kDefaultMaxBytes) {
        dst.output.lines.push_back(std::move(line));
      }
      dst.output.bytes += add;
    }
    dst.match_count += kept;
  }
}

constexpr std::size_t kMaxSearchWorkers = 12U;

struct GrepDirContext {
  const NativeGrepState& root;
  const std::string& ws_prefix;
  std::atomic<std::uint64_t>& approx_hits;
  pike::ParallelWorkQueue& queue;
};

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

void ProcessGrepDirectory(const GrepDirContext& ctx, const DirTask& task,
                          NativeGrepState& local,
                          std::vector<ParallelFileOutcome>& matched_files,
                          DirTaskStack& child_dirs, bool sort_entries) {
  if (ctx.queue.ShouldStop()) return;
  if (ctx.root.cancel_token.IsCancelled()) {
    ctx.queue.RequestCancel();
    return;
  }
  pike::UniqueFd raw_fd{::open(
      task.full_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
  if (!raw_fd.Valid()) return;
  UniqueDir dir{::fdopendir(raw_fd.Get())};
  if (dir == nullptr) return;
  (void)raw_fd.Release();
  const int dfd = ::dirfd(dir.get());
  const DirScanResult scan =
      ReadDirEntriesFast(dir.get(), dfd, ".rgignore", sort_entries);
  const auto active_ignore = ExtendIgnoreChain(task.ignore, dfd, task.rel_dir,
                                               scan.ignore_flags, ".rgignore");

  std::string rel;
  for (const DirEntry& ent : scan.entries) {
    if (ctx.queue.ShouldStop()) return;
    if ((++local.files_visited & 0x3FU) == 0U &&
        ctx.root.cancel_token.IsCancelled()) {
      ctx.queue.RequestCancel();
      return;
    }
    rel.clear();
    if (!task.rel_dir.empty()) {
      rel.reserve(task.rel_dir.size() + 1U + ent.name.size());
      rel.append(task.rel_dir);
      rel.push_back('/');
    }
    rel.append(ent.name);

    const bool is_ignored =
        IsIgnoredByChain(active_ignore.get(), rel, ent.name, ent.is_dir);
    if (ent.is_dir) {
      if (!ShouldPruneGrepDir(ctx.root.glob, rel, ent.name, is_ignored)) {
        std::string sub_path;
        sub_path.reserve(task.full_path.size() + 1U + ent.name.size());
        sub_path.append(task.full_path);
        if (!sub_path.empty() && sub_path.back() != '/') {
          sub_path.push_back('/');
        }
        sub_path.append(ent.name);
        child_dirs.push_back(
            std::make_shared<DirTask>(DirTask{.full_path = std::move(sub_path),
                                              .rel_dir = rel,
                                              .ignore = active_ignore}));
      }
      continue;
    }
    if (!ent.is_reg ||
        ShouldSkipGrepFile(ctx.root.glob, rel, ent.name, is_ignored)) {
      continue;
    }

    const int file_fd =
        ::openat(dfd, ent.name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file_fd < 0) continue;
    pike::UniqueFd f{file_fd};
    const std::string display = ctx.root.params.structured
                                    ? JoinWorkspacePath(ctx.ws_prefix, rel)
                                    : rel;
    local.output = GrepOutputBuffer{.structured = ctx.root.params.structured};
    local.match_count = 0U;
    local.match_limit_reached = false;
    const pike::Status st = ScanFdForGrep(local, f.Get(), display);
    if (!st.has_value()) {
      ctx.queue.RequestCancel();
      return;
    }
    if (local.match_count > 0U || local.match_limit_reached) {
      const std::uint64_t total_now =
          ctx.approx_hits.fetch_add(local.match_count,
                                    std::memory_order_relaxed) +
          local.match_count;
      matched_files.push_back(ParallelFileOutcome{
          .display_path = display,
          .output = std::move(local.output),
          .matches = local.match_count,
          .limit_reached = local.match_limit_reached,
      });
      if (total_now > ctx.root.effective_limit || local.match_limit_reached) {
        ctx.queue.RequestStop();
        return;
      }
    }
  }
}

pike::Status RunParallelGrepTree(NativeGrepState& st,
                                 const std::string& search_path,
                                 std::string_view workspace_root,
                                 const std::string& ws_prefix) {
  {
    pike::UniqueFd check_fd{
        ::open(search_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (!check_fd.Valid()) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "Cannot open directory '" + search_path +
                            "': " + std::strerror(errno));
    }
  }
  const auto root_ignore = BuildInitialIgnoreChain(search_path, workspace_root);
  pike::ParallelWorkQueue queue;
  std::atomic<std::uint64_t> approx_hits{0U};
  GrepDirContext ctx{.root = st,
                     .ws_prefix = ws_prefix,
                     .approx_hits = approx_hits,
                     .queue = queue};

  std::vector<ParallelFileOutcome> inline_hits;
  DirTaskStack frontier;
  frontier.push_back(std::make_shared<DirTask>(
      DirTask{.full_path = search_path, .rel_dir = "", .ignore = root_ignore}));
  constexpr std::size_t kInlineExpandLimit = 2U;
  std::size_t expanded = 0U;
  while (!frontier.empty() && frontier.size() < 2U &&
         expanded < kInlineExpandLimit && !queue.ShouldStop()) {
    auto cur = std::static_pointer_cast<DirTask>(std::move(frontier.back()));
    frontier.pop_back();
    DirTaskStack kids;
    ProcessGrepDirectory(ctx, *cur, st, inline_hits, kids,
                         /*sort_entries=*/true);
    for (auto it = kids.rbegin(); it != kids.rend(); ++it) {
      frontier.push_back(std::move(*it));
    }
    ++expanded;
  }

  std::vector<std::vector<ParallelFileOutcome>> worker_hits;
  if (!queue.ShouldStop() && !frontier.empty()) {
    for (auto it = frontier.rbegin(); it != frontier.rend(); ++it) {
      queue.PushInitial(std::move(*it));
    }
    frontier.clear();
    worker_hits.resize(kMaxSearchWorkers);
    pike::OffloadPool::RunParallelSlices(
        kMaxSearchWorkers, kMaxSearchWorkers,
        [&](std::size_t tid, std::size_t) {
          NativeGrepState local{
              .params = st.params,
              .matcher = st.matcher,
              .glob = std::nullopt,
              .effective_limit = st.effective_limit,
              .cancel_token = st.cancel_token,
          };
          local.output.structured = st.params.structured;
          local.scratch.reserve(65536U);
#if defined(PIKE_HAVE_PCRE2)
          if (st.matcher.use_regex && st.matcher.regex != nullptr) {
            local.match_data = Pcre2MatchData{st.matcher.regex->code};
          }
#endif
          DirTaskStack local_stack;
          local_stack.reserve(64U);
          bool holding_busy = false;
          std::shared_ptr<void> raw_task;
          while (queue.PopInitialOrWait(raw_task, holding_busy)) {
            local_stack.push_back(std::move(raw_task));
            while (!local_stack.empty() && !queue.ShouldStop()) {
              auto cur = std::static_pointer_cast<DirTask>(
                  std::move(local_stack.back()));
              local_stack.pop_back();
              ProcessGrepDirectory(ctx, *cur, local, worker_hits[tid],
                                   local_stack, /*sort_entries=*/false);
              queue.MaybeSpill(local_stack);
            }
          }
        });
  }

  if (queue.WasCancelled() || st.cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }

  std::vector<ParallelFileOutcome> all_hits;
  std::size_t total_files = inline_hits.size();
  for (const auto& bucket : worker_hits) total_files += bucket.size();
  all_hits.reserve(total_files);
  for (auto& h : inline_hits) all_hits.push_back(std::move(h));
  for (auto& bucket : worker_hits) {
    for (auto& h : bucket) all_hits.push_back(std::move(h));
  }
  std::sort(all_hits.begin(), all_hits.end(),
            [](const ParallelFileOutcome& a, const ParallelFileOutcome& b) {
              return a.display_path < b.display_path;
            });
  st.output = GrepOutputBuffer{.structured = st.params.structured};
  st.match_count = 0U;
  st.match_limit_reached = false;
  for (auto& hit : all_hits) {
    MergeFileOutcome(st, hit);
    if (st.match_limit_reached) break;
  }
  if (!st.match_limit_reached &&
      approx_hits.load(std::memory_order_relaxed) > st.effective_limit) {
    st.match_limit_reached = true;
  }
  return pike::Ok();
}

pike::Result<std::string> NativeGrep(const GrepParams& params,
                                     const std::string& search_path,
                                     bool is_directory,
                                     const pike::CancelToken& cancel_token,
                                     std::string_view workspace_root) {
  if (cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  const bool literal_fast = IsLiteralFastPath(params);
  std::optional<CompiledPcre2> compiled_regex;
  RegexPrefilter prefilter;
  if (!literal_fast) {
    PIKE_ASSIGN_OR_RETURN(compiled_regex,
                          CompiledPcre2::Compile(params.pattern, params.literal,
                                                 params.ignore_case));
    if (!params.literal) {
      prefilter = ExtractRegexPrefilter(params.pattern, params.ignore_case);
    }
  }

  const std::string ws_prefix =
      params.structured ? ComputeWorkspacePrefix(workspace_root, search_path)
                        : std::string{};
  NativeGrepState st{
      .params = params,
      .matcher =
          GrepMatcher{
              .needle = literal_fast ? (params.ignore_case
                                            ? pike::ToLowerAscii(params.pattern)
                                            : params.pattern)
                                     : std::string{},
              .prefilter = std::move(prefilter.literal),
              .prefilter_line_jump = prefilter.line_jump_safe,
              .ignore_case = params.ignore_case,
              .use_regex = !literal_fast,
              .regex =
                  compiled_regex.has_value() ? &(*compiled_regex) : nullptr,
          },
      .glob = std::nullopt,
      .effective_limit = std::max<std::uint64_t>(1, params.limit),
      .cancel_token = cancel_token,
  };
  st.output.structured = params.structured;
#if defined(PIKE_HAVE_PCRE2)
  if (!literal_fast && compiled_regex.has_value()) {
    st.match_data = Pcre2MatchData{compiled_regex->code};
  }
#endif
  if (params.glob.has_value() && !params.glob->empty()) {
    st.glob = CompiledGlob::Compile(*params.glob, /*allow_negation=*/true,
                                    /*ignore_case_flag=*/false);
  }
  st.scratch.reserve(65536U);

  if (!is_directory) {
    const int raw_fd = ::open(search_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (raw_fd < 0) {
      const int err = errno;
      if (err == ENOENT) {
        return pike::Fail(pike::ErrorCode::kNotFound,
                          "Path not found: " + search_path);
      }
      return pike::Fail(
          pike::ErrorCode::kToolExecutionFailed,
          "Cannot open '" + search_path + "': " + std::strerror(err));
    }
    pike::UniqueFd f{raw_fd};
    const std::string display =
        params.structured
            ? (ws_prefix.empty()
                   ? FormatGrepPath(search_path, search_path, false)
                   : ws_prefix)
            : FormatGrepPath(search_path, search_path, false);
    PIKE_TRY(ScanFdForGrep(st, f.Get(), display));
  } else {
    PIKE_TRY(RunParallelGrepTree(st, search_path, workspace_root, ws_prefix));
  }

  if (params.structured) {
    return FormatStructuredGrepJson(st.output.structured_matches,
                                    st.match_count, st.match_limit_reached);
  }
  if (st.match_count == 0U) return std::string{"No matches found"};
  return FinalizeBoundedLines(st.output.lines, "matches", st.effective_limit,
                              st.match_limit_reached, true,
                              st.output.lines_truncated);
}

// ---- Native In-Process Find ------------------------------------------------

struct FindWorkerBucket {
  std::vector<std::string> results{};
  std::vector<StructuredFindEntry> structured_results{};
  std::size_t visited{0};
};

struct FindDirContext {
  const CompiledGlob& glob;
  const std::string& ws_prefix;
  const pike::CancelToken& cancel_token;
  std::uint64_t effective_limit{1};
  bool structured{false};
  std::atomic<std::uint64_t>& approx_hits;
  pike::ParallelWorkQueue& queue;
};

void ProcessFindDirectory(const FindDirContext& ctx, const DirTask& task,
                          FindWorkerBucket& bucket, DirTaskStack& child_dirs,
                          bool sort_entries) {
  if (ctx.queue.ShouldStop()) return;
  if (ctx.cancel_token.IsCancelled()) {
    ctx.queue.RequestCancel();
    return;
  }
  pike::UniqueFd raw_fd{::open(
      task.full_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
  if (!raw_fd.Valid()) return;
  UniqueDir dir{::fdopendir(raw_fd.Get())};
  if (dir == nullptr) return;
  (void)raw_fd.Release();
  const int dfd = ::dirfd(dir.get());
  const DirScanResult scan =
      ReadDirEntriesFast(dir.get(), dfd, ".fdignore", sort_entries);
  const auto active_ignore = ExtendIgnoreChain(task.ignore, dfd, task.rel_dir,
                                               scan.ignore_flags, ".fdignore");

  std::string rel;
  for (const DirEntry& ent : scan.entries) {
    if (ctx.queue.ShouldStop()) return;
    if ((++bucket.visited & 0x3FU) == 0U && ctx.cancel_token.IsCancelled()) {
      ctx.queue.RequestCancel();
      return;
    }
    rel.clear();
    if (!task.rel_dir.empty()) {
      rel.reserve(task.rel_dir.size() + 1U + ent.name.size());
      rel.append(task.rel_dir);
      rel.push_back('/');
    }
    rel.append(ent.name);

    if (IsIgnoredByChain(active_ignore.get(), rel, ent.name, ent.is_dir)) {
      continue;
    }
    if (ctx.glob.Matches(rel, ent.name, ent.is_dir)) {
      const std::uint64_t n =
          ctx.approx_hits.fetch_add(1U, std::memory_order_relaxed) + 1U;
      if (n > ctx.effective_limit) {
        ctx.queue.RequestStop();
        return;
      }
      if (ctx.structured) {
        std::uint64_t sz = 0U;
        if (!ent.is_dir) {
          struct stat est{};
          if (::fstatat(dfd, ent.name.c_str(), &est, AT_SYMLINK_NOFOLLOW) ==
                  0 &&
              est.st_size > 0) {
            sz = static_cast<std::uint64_t>(est.st_size);
          }
        }
        bucket.structured_results.push_back(StructuredFindEntry{
            .path = JoinWorkspacePath(ctx.ws_prefix, rel),
            .rel_path = rel,
            .is_dir = ent.is_dir,
            .size_bytes = sz,
        });
      } else {
        bucket.results.push_back(rel);
      }
    }
    if (ent.is_dir && ctx.glob.CanDescendIntoDir(rel)) {
      std::string sub_path;
      sub_path.reserve(task.full_path.size() + 1U + ent.name.size());
      sub_path.append(task.full_path);
      if (!sub_path.empty() && sub_path.back() != '/') {
        sub_path.push_back('/');
      }
      sub_path.append(ent.name);
      child_dirs.push_back(
          std::make_shared<DirTask>(DirTask{.full_path = std::move(sub_path),
                                            .rel_dir = rel,
                                            .ignore = active_ignore}));
    }
  }
}

pike::Result<std::string> NativeFind(const FindParams& params,
                                     const std::string& search_path,
                                     const pike::CancelToken& cancel_token,
                                     std::string_view workspace_root) {
  if (cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  {
    pike::UniqueFd check_fd{
        ::open(search_path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (!check_fd.Valid()) {
      return pike::Fail(pike::ErrorCode::kIoError,
                        "Cannot open directory '" + search_path +
                            "': " + std::strerror(errno));
    }
  }
  const std::string pat = StripLeadingDotSlash(params.pattern);
  const bool ignore_case = std::none_of(
      pat.begin(), pat.end(), [](char c) { return c >= 'A' && c <= 'Z'; });
  const std::string ws_prefix =
      params.structured ? ComputeWorkspacePrefix(workspace_root, search_path)
                        : std::string{};
  const CompiledGlob glob =
      CompiledGlob::Compile(pat, /*allow_negation=*/false, ignore_case);
  const std::uint64_t effective_limit =
      std::max<std::uint64_t>(1, params.limit);

  const auto root_ignore = BuildInitialIgnoreChain(search_path, workspace_root);
  pike::ParallelWorkQueue queue;
  std::atomic<std::uint64_t> approx_hits{0U};
  FindDirContext ctx{.glob = glob,
                     .ws_prefix = ws_prefix,
                     .cancel_token = cancel_token,
                     .effective_limit = effective_limit,
                     .structured = params.structured,
                     .approx_hits = approx_hits,
                     .queue = queue};

  FindWorkerBucket inline_bucket;
  DirTaskStack frontier;
  frontier.push_back(std::make_shared<DirTask>(
      DirTask{.full_path = search_path, .rel_dir = "", .ignore = root_ignore}));
  constexpr std::size_t kInlineExpandLimit = 2U;
  std::size_t expanded = 0U;
  while (!frontier.empty() && frontier.size() < 2U &&
         expanded < kInlineExpandLimit && !queue.ShouldStop()) {
    auto cur = std::static_pointer_cast<DirTask>(std::move(frontier.back()));
    frontier.pop_back();
    DirTaskStack kids;
    ProcessFindDirectory(ctx, *cur, inline_bucket, kids, /*sort_entries=*/true);
    for (auto it = kids.rbegin(); it != kids.rend(); ++it) {
      frontier.push_back(std::move(*it));
    }
    ++expanded;
  }

  std::vector<FindWorkerBucket> worker_buckets;
  if (!queue.ShouldStop() && !frontier.empty()) {
    for (auto it = frontier.rbegin(); it != frontier.rend(); ++it) {
      queue.PushInitial(std::move(*it));
    }
    frontier.clear();
    worker_buckets.resize(kMaxSearchWorkers);
    pike::OffloadPool::RunParallelSlices(
        kMaxSearchWorkers, kMaxSearchWorkers,
        [&](std::size_t tid, std::size_t) {
          DirTaskStack local_stack;
          local_stack.reserve(64U);
          bool holding_busy = false;
          std::shared_ptr<void> raw_task;
          while (queue.PopInitialOrWait(raw_task, holding_busy)) {
            local_stack.push_back(std::move(raw_task));
            while (!local_stack.empty() && !queue.ShouldStop()) {
              auto cur = std::static_pointer_cast<DirTask>(
                  std::move(local_stack.back()));
              local_stack.pop_back();
              ProcessFindDirectory(ctx, *cur, worker_buckets[tid], local_stack,
                                   /*sort_entries=*/false);
              queue.MaybeSpill(local_stack);
            }
          }
        });
  }

  if (queue.WasCancelled() || cancel_token.IsCancelled()) {
    return pike::Fail(pike::ErrorCode::kCancelled, "Operation aborted");
  }

  const bool limit_reached =
      approx_hits.load(std::memory_order_relaxed) > effective_limit;
  if (params.structured) {
    std::vector<StructuredFindEntry> merged =
        std::move(inline_bucket.structured_results);
    for (auto& b : worker_buckets) {
      for (auto& e : b.structured_results) merged.push_back(std::move(e));
    }
    std::sort(merged.begin(), merged.end(),
              [](const StructuredFindEntry& a, const StructuredFindEntry& b) {
                return a.rel_path < b.rel_path;
              });
    if (merged.size() > effective_limit) {
      merged.resize(static_cast<std::size_t>(effective_limit));
    }
    return FormatStructuredFindJson(ws_prefix, merged, limit_reached);
  }

  std::vector<std::string> merged = std::move(inline_bucket.results);
  for (auto& b : worker_buckets) {
    for (auto& r : b.results) merged.push_back(std::move(r));
  }
  if (merged.empty()) return std::string{"No files found matching pattern"};
  std::sort(merged.begin(), merged.end());
  if (merged.size() > effective_limit) {
    merged.resize(static_cast<std::size_t>(effective_limit));
  }
  return FinalizeBoundedLines(merged, "results", effective_limit, limit_reached,
                              true);
}

// ---- External rg Fallback (Complex Regex / Multiline Patterns) -------------

std::string DecodeRgTextField(pike::json::View obj) {
  if (!obj.IsObject()) return {};
  if (const auto t = obj.GetString("text")) return std::string{*t};
  if (const auto b = obj.GetString("bytes")) {
    if (auto dec = pike::Base64Decode(*b)) return std::move(*dec);
  }
  return {};
}

class RgStreamParser {
 public:
  RgStreamParser(std::string search_path, bool is_directory,
                 std::uint64_t effective_limit, std::uint64_t context_value,
                 bool structured, std::string_view workspace_root)
      : search_path_(std::move(search_path)),
        ws_prefix_(structured
                       ? ComputeWorkspacePrefix(workspace_root, search_path_)
                       : std::string{}),
        is_directory_(is_directory),
        effective_limit_(effective_limit),
        context_value_(context_value),
        structured_(structured) {
    output_.structured = structured;
  }

  bool FeedChunk(std::string_view chunk) {
    if (done_) return true;
    line_buf_.append(chunk);
    std::size_t pos = 0U;
    for (;;) {
      const std::size_t nl = line_buf_.find('\n', pos);
      if (nl == std::string::npos) break;
      if (ProcessLine(std::string_view{line_buf_}.substr(pos, nl - pos))) {
        done_ = true;
        line_buf_.clear();
        return true;
      }
      pos = nl + 1U;
    }
    if (pos > 0U) line_buf_.erase(0U, pos);
    return done_;
  }

  void Flush() {
    if (!done_ && !line_buf_.empty()) {
      (void)ProcessLine(line_buf_);
    }
    line_buf_.clear();
  }

  [[nodiscard]] pike::Result<std::string> Finalize() const {
    if (structured_) {
      return FormatStructuredGrepJson(output_.structured_matches, match_count_,
                                      match_limit_reached_);
    }
    if (match_count_ == 0U) return std::string{"No matches found"};
    return FinalizeBoundedLines(output_.lines, "matches", effective_limit_,
                                match_limit_reached_, true,
                                output_.lines_truncated);
  }

 private:
  void PushLine(const std::string& file_path, std::uint64_t line_number,
                std::string_view line_text, bool is_match) {
    last_file_ = file_path;
    const std::string rel =
        FormatGrepPath(file_path, search_path_, is_directory_);
    const std::string display =
        structured_ ? (is_directory_ ? JoinWorkspacePath(ws_prefix_, rel)
                                     : (ws_prefix_.empty() ? rel : ws_prefix_))
                    : rel;
    output_.PushLine(display, line_number, line_text, is_match);
  }

  bool ProcessLine(std::string_view line) {
    if (line.empty()) return false;
    auto doc = pike::json::ParseDoc(line);
    if (!doc.has_value() || !doc->Root().IsObject()) return false;
    const pike::json::View root = doc->Root();
    const auto ev_type = root.GetString("type");
    if (!ev_type.has_value() ||
        (*ev_type != "match" && *ev_type != "context")) {
      return false;
    }
    const bool is_match = (*ev_type == "match");
    const pike::json::View data = root.Find("data");
    if (!data.IsObject()) return false;
    const pike::json::View ln = data.Find("line_number");
    if (!data.Find("path") || !ln.IsNumber() || !data.Find("lines")) {
      return false;
    }
    const std::string file_path = DecodeRgTextField(data.Find("path"));
    if (file_path.empty()) return false;
    const std::uint64_t line_number = ln.AsUint64().value_or(
        static_cast<std::uint64_t>(ln.AsDouble().value_or(0.0)));
    const std::string line_text = DecodeRgTextField(data.Find("lines"));

    if (!limit_hit_) {
      PushLine(file_path, line_number, line_text, is_match);
      if (is_match && ++match_count_ >= effective_limit_) {
        limit_hit_ = true;
        trailing_context_end_ = line_number + context_value_;
      }
      return false;
    }
    const bool in_window =
        (file_path == last_file_ && line_number <= trailing_context_end_);
    if (in_window) PushLine(file_path, line_number, line_text, false);
    if (is_match) match_limit_reached_ = true;
    return match_limit_reached_ &&
           !(in_window && line_number < trailing_context_end_);
  }

  std::string search_path_{};
  std::string ws_prefix_{};
  bool is_directory_{false};
  std::uint64_t effective_limit_{1};
  std::uint64_t context_value_{0};
  bool structured_{false};
  GrepOutputBuffer output_{};
  std::string last_file_{};
  std::string line_buf_{};
  std::uint64_t match_count_{0};
  std::uint64_t trailing_context_end_{0};
  bool match_limit_reached_{false};
  bool limit_hit_{false};
  bool done_{false};
};

// ---- Offload & Subprocess Plumbings ----------------------------------------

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
  auto res = co_await pool->Run(std::move(work), token);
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

std::optional<pike::Error> CheckCommonProcError(
    const pike::ProcDriver::Outcome& outcome, std::string_view tool_name,
    std::string_view exe_name) {
  if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
    return outcome.SpawnError(std::string{tool_name} + " failed to spawn " +
                              std::string{exe_name});
  }
  if (outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
    return pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted");
  }
  if (outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
    return pike::MakeError(pike::ErrorCode::kTimeout,
                           std::string{tool_name} + " timed out");
  }
  return std::nullopt;
}

std::string FormatProcStderrFallback(const pike::ProcDriver::Outcome& outcome,
                                     std::string_view exe_label) {
  std::string_view msg = outcome.stderr_data;
  while (!msg.empty() &&
         (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) {
    msg.remove_suffix(1);
  }
  return msg.empty() ? (std::string{exe_label} + " exited with code " +
                        std::to_string(outcome.exit_code))
                     : std::string{msg};
}

}  // namespace

pike::Result<std::string> ExecuteLs(const std::string& resolved_dir,
                                    std::uint64_t limit) {
  struct stat st{};
  if (::stat(resolved_dir.c_str(), &st) != 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "Path not found: " + resolved_dir);
  }
  if (!S_ISDIR(st.st_mode)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Not a directory: " + resolved_dir);
  }
  DIR* dir = ::opendir(resolved_dir.c_str());
  if (dir == nullptr) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "Cannot read directory: " + std::string{std::strerror(errno)});
  }

  const std::uint64_t effective_limit = std::max<std::uint64_t>(1, limit);
  const std::size_t scan_cap = std::max<std::size_t>(
      kMaxLsScanEntries, static_cast<std::size_t>(std::min<std::uint64_t>(
                             effective_limit + 1, 131072)));
  std::vector<std::string> entries;
  bool scan_cap_reached = false;
  while (struct dirent* ent = ::readdir(dir)) {
    const std::string_view name{ent->d_name};
    if (name == "." || name == "..") continue;
    if (entries.size() >= scan_cap) {
      scan_cap_reached = true;
      break;
    }
    entries.emplace_back(name);
  }
  ::closedir(dir);

  std::sort(entries.begin(), entries.end(), CaseInsensitiveLess);
  std::vector<std::string> results;
  bool entry_limit_reached = scan_cap_reached;
  for (const std::string& entry : entries) {
    if (results.size() >= effective_limit) {
      entry_limit_reached = true;
      break;
    }
    const std::string full =
        resolved_dir == "/" ? ("/" + entry) : (resolved_dir + "/" + entry);
    struct stat est{};
    if (::stat(full.c_str(), &est) != 0) continue;
    results.push_back(S_ISDIR(est.st_mode) ? (entry + "/") : entry);
  }
  if (results.empty()) return std::string{"(empty directory)"};
  return FinalizeBoundedLines(results, "entries", effective_limit,
                              entry_limit_reached, false);
}

pike::AsyncOp StartGrep(pike::EventLoop& loop, pike::ProcDriver& procs,
                        const GrepParams& params,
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
  const bool is_directory = S_ISDIR(st.st_mode);
  const std::uint64_t effective_limit =
      std::max<std::uint64_t>(1, params.limit);

  // Fast path: in-process POSIX + SSE2 SIMD search for single-line literal
  // queries and regex-free patterns (zero fork/exec, zero JSON parsing).
  const bool use_native = CanUseNativeGrep(params);
  const auto rg_path = use_native ? std::nullopt : FindExecutableInPath("rg");
  if (use_native || !rg_path.has_value()) {
    return StartOffloadedSearch(
        loop, offload_pool, std::move(on_complete),
        [params, search_path, is_directory,
         workspace_root =
             std::move(workspace_root)](const pike::CancelToken& tok) {
          return NativeGrep(params, search_path, is_directory, tok,
                            workspace_root);
        });
  }

  std::vector<std::string> argv{*rg_path,        "--no-config",   "--json",
                                "--line-number", "--color=never", "--hidden"};
  const std::string git_probe =
      is_directory ? search_path : pike::DirectoryOfPath(search_path);
  if (!HasGitAncestor(git_probe)) {
    argv.push_back("--no-require-git");
  }
  if (params.ignore_case) argv.push_back("--ignore-case");
  if (params.literal) argv.push_back("--fixed-strings");
  if (params.glob.has_value() && !params.glob->empty()) {
    argv.push_back("--glob");
    argv.push_back(StripLeadingDotSlash(*params.glob));
  }
  if (params.context > 0) {
    argv.push_back("--context");
    argv.push_back(std::to_string(params.context));
  }
  argv.push_back("--");
  argv.push_back(params.pattern);
  argv.push_back(is_directory ? "." : search_path);

  pike::ProcDriver::SpawnConfig spawn_cfg{.retain_output = false};
  if (is_directory) spawn_cfg.working_directory = search_path;

  struct StreamingRgState {
    RgStreamParser parser;
    std::string stderr_buf{};
    pike::OpId op{0};
    bool early_stopped{false};
    SearchCallback on_complete{};
  };
  auto state = std::make_shared<StreamingRgState>(StreamingRgState{
      .parser =
          RgStreamParser{search_path, is_directory, effective_limit,
                         params.context, params.structured, workspace_root},
      .on_complete = std::move(on_complete),
  });
  auto spawned = procs.Spawn(
      std::move(argv), std::move(spawn_cfg),
      [state, &procs](pike::ProcDriver::Stream stream, std::string_view data) {
        if (stream == pike::ProcDriver::Stream::kStderr) {
          constexpr std::size_t kMaxStderr = 65536U;
          if (state->stderr_buf.size() < kMaxStderr) {
            state->stderr_buf.append(
                data.substr(0U, kMaxStderr - state->stderr_buf.size()));
          }
          return;
        }
        if (state->parser.FeedChunk(data) && !state->early_stopped &&
            state->op != 0) {
          state->early_stopped = true;
          (void)procs.Cancel(state->op);
        }
      },
      [state](pike::OpId, const pike::ProcDriver::Outcome& outcome) {
        auto cb = std::move(state->on_complete);
        if (!cb) return;
        if (state->early_stopped) {
          cb(state->parser.Finalize());
          return;
        }
        if (auto err = CheckCommonProcError(outcome, "grep", "rg")) {
          cb(std::unexpected(std::move(*err)));
          return;
        }
        if (outcome.reason != pike::ProcDriver::ExitReason::kExited ||
            (outcome.exit_code != 0 && outcome.exit_code != 1)) {
          pike::ProcDriver::Outcome with_err = outcome;
          if (with_err.stderr_data.empty()) {
            with_err.stderr_data = std::move(state->stderr_buf);
          }
          cb(pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        FormatProcStderrFallback(with_err, "ripgrep")));
          return;
        }
        state->parser.Flush();
        cb(state->parser.Finalize());
      });
  if (!spawned.has_value()) {
    if (auto cb = std::move(state->on_complete)) {
      cb(std::unexpected(spawned.error()));
    }
    return {};
  }
  state->op = *spawned;
  return pike::AsyncOp{
      .op = state->op,
      .cancel =
          [&procs, op = state->op, state]() {
            state->early_stopped = false;
            (void)procs.Cancel(op);
          },
  };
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
