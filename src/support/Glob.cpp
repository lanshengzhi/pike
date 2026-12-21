#include "pike/support/Glob.hpp"

#include "pike/support/StringUtils.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <utility>

namespace pike {
namespace {

std::size_t FindCharClassClose(std::string_view pat, std::size_t idx) noexcept {
  std::size_t p = idx + 1U;
  if (p < pat.size() && (pat[p] == '!' || pat[p] == '^')) ++p;
  // A leading ']' right after '[' (or '[!'/'[^') is a literal member.
  if (p < pat.size() && pat[p] == ']') ++p;
  return p < pat.size() ? pat.find(']', p) : std::string_view::npos;
}

bool MatchCharClass(std::string_view pat, std::size_t& idx, char ch,
                    bool ignore_case) noexcept {
  const std::size_t close = FindCharClassClose(pat, idx);
  if (close == std::string_view::npos || ch == '/') return false;
  std::size_t p = idx + 1U;
  bool negate = false;
  if (p < close && (pat[p] == '!' || pat[p] == '^')) {
    negate = true;
    ++p;
  }
  const unsigned char target =
      static_cast<unsigned char>(ignore_case ? ToLowerAsciiChar(ch) : ch);
  bool matched = false;
  while (p < close) {
    const unsigned char lo = static_cast<unsigned char>(
        ignore_case ? ToLowerAsciiChar(pat[p]) : pat[p]);
    if (p + 2U < close && pat[p + 1U] == '-') {
      const unsigned char hi = static_cast<unsigned char>(
          ignore_case ? ToLowerAsciiChar(pat[p + 2U]) : pat[p + 2U]);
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
    return ignore_case ? EqualsIgnoreCaseAscii(pattern, text)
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
    return ignore_case ? EqualsIgnoreCaseAscii(tail, suffix) : (tail == suffix);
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
  const char folded = ignore_case ? ToLowerAsciiChar(lit) : lit;
  for (std::size_t j = 0; j < text.size(); ++j) {
    if (prev[j] == 0) continue;
    const bool hit = is_q ? (text[j] != '/')
                          : ((ignore_case ? ToLowerAsciiChar(text[j])
                                          : text[j]) == folded);
    if (hit) curr[j + 1U] = 1;
  }
}

}  // namespace

bool MatchGlob(std::string_view pattern, std::string_view text,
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
               FindCharClassClose(pattern, i) != std::string_view::npos) {
      const std::size_t end_idx = FindCharClassClose(pattern, i);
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

void ParseGitIgnoreContent(std::string_view content,
                           std::vector<GitIgnoreRule>& out) {
  std::size_t pos = 0;
  while (pos < content.size()) {
    const std::size_t nl = content.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? content.substr(pos)
                                : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1U;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
    // Trim unescaped trailing spaces.
    while (!line.empty() && line.back() == ' ') {
      if (line.size() >= 2U && line[line.size() - 2U] == '\\') break;
      line.remove_suffix(1U);
    }
    if (line.empty() || line.front() == '#') continue;

    GitIgnoreRule rule;
    if (line.front() == '!') {
      rule.negated = true;
      line.remove_prefix(1U);
    }
    if (line.starts_with("\\#") || line.starts_with("\\!")) {
      line.remove_prefix(1U);
    }
    if (line.empty()) continue;

    if (line.back() == '/') {
      rule.dir_only = true;
      while (!line.empty() && line.back() == '/') line.remove_suffix(1U);
    }
    if (line.empty()) continue;

    const bool leading_slash = (line.front() == '/');
    if (leading_slash) line.remove_prefix(1U);
    if (line.empty()) continue;

    rule.anchored = leading_slash || (line.find('/') != std::string_view::npos);
    rule.pattern.assign(line);
    out.push_back(std::move(rule));
  }
}

bool MatchGitIgnoreRule(const GitIgnoreRule& rule,
                        std::string_view layer_rel_path,
                        std::string_view basename, bool is_dir) {
  if (rule.dir_only && !is_dir) return false;
  return MatchGlob(rule.pattern, rule.anchored ? layer_rel_path : basename,
                   false);
}

}  // namespace pike
