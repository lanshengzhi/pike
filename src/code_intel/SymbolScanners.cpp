#include "SymbolScanners.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::code_intel::detail {

namespace {

bool IsIdentStart(char ch) noexcept {
  const auto uc = static_cast<unsigned char>(ch);
  return std::isalpha(uc) != 0 || ch == '_' || ch == '$';
}

bool IsIdentContinue(char ch) noexcept {
  const auto uc = static_cast<unsigned char>(ch);
  return std::isalnum(uc) != 0 || ch == '_' || ch == '$';
}

std::string_view TrimLeftWs(std::string_view s) noexcept {
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  return s;
}

std::string ExtractIdentifierPrefix(std::string_view s) {
  s = TrimLeftWs(s);
  std::size_t len = 0;
  while (len < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[len]);
    if (std::isalnum(c) != 0 || c == '_' || c == '$') {
      ++len;
    } else {
      break;
    }
  }
  return std::string{s.substr(0, len)};
}

std::string JoinScope(const std::vector<std::string>& scopes,
                      std::string_view sep, std::string_view leaf) {
  if (scopes.empty()) {
    return std::string{leaf};
  }
  std::string out;
  for (const std::string& s : scopes) {
    if (!out.empty()) {
      out.append(sep);
    }
    out.append(s);
  }
  out.append(sep);
  out.append(leaf);
  return out;
}

void MaskSpanPreserveNewlines(std::string& out, std::size_t begin,
                              std::size_t end) noexcept {
  const std::size_t lim = std::min(end, out.size());
  for (std::size_t k = begin; k < lim; ++k) {
    if (out[k] != '\n' && out[k] != '\r') {
      out[k] = ' ';
    }
  }
}

// ---- Python indentation + multiline string / signature scanner --------------

struct PyLexState {
  char triple_delim{0};  // '"' or '\'' when inside """...""" / '''...'''
  int paren_depth{0};
  bool backslash_cont{false};
};

bool IsPyStringPrefixChar(char ch) noexcept {
  const char lower =
      static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return lower == 'r' || lower == 'u' || lower == 'f' || lower == 'b';
}

std::size_t AdvancePyTripleString(std::string_view line, std::size_t i,
                                  PyLexState& lex, char& last_non_ws) noexcept {
  const char q = lex.triple_delim;
  if (line[i] == '\\' && i + 1 < line.size()) {
    return i + 2;
  }
  if (i + 2 < line.size() && line[i] == q && line[i + 1] == q &&
      line[i + 2] == q) {
    lex.triple_delim = 0;
    last_non_ws = q;
    return i + 3;
  }
  return i + 1;
}

std::size_t AdvancePyQuotedLiteral(std::string_view line, std::size_t i,
                                   PyLexState& lex, std::string& masked_out,
                                   char& last_non_ws) noexcept {
  const char ch = line[i];
  if (i + 2 < line.size() && line[i + 1] == ch && line[i + 2] == ch) {
    masked_out[i] = ch;
    lex.triple_delim = ch;
    last_non_ws = ch;
    return i + 3;
  }
  masked_out[i] = ch;
  ++i;
  while (i < line.size()) {
    if (line[i] == '\\' && i + 1 < line.size()) {
      i += 2;
      continue;
    }
    if (line[i] == ch) {
      masked_out[i] = ch;
      ++i;
      break;
    }
    ++i;
  }
  last_non_ws = ch;
  return i;
}

void ScanPythonLine(std::string_view line, PyLexState& lex,
                    std::string& masked_out, bool* colon_at_top) {
  masked_out.assign(line.size(), ' ');
  if (colon_at_top != nullptr) {
    *colon_at_top = false;
  }
  lex.backslash_cont = false;
  char last_non_ws = 0;

  std::size_t i = 0;
  while (i < line.size()) {
    if (lex.triple_delim != 0) {
      i = AdvancePyTripleString(line, i, lex, last_non_ws);
      continue;
    }
    const char ch = line[i];
    if (ch == '#') {
      break;
    }
    if (ch == '"' || ch == '\'') {
      i = AdvancePyQuotedLiteral(line, i, lex, masked_out, last_non_ws);
      continue;
    }
    if (IsPyStringPrefixChar(ch) && (i == 0 || !IsIdentContinue(line[i - 1]))) {
      std::size_t p = i;
      while (p < line.size() && p - i < 2 && IsPyStringPrefixChar(line[p])) {
        ++p;
      }
      if (p < line.size() && (line[p] == '"' || line[p] == '\'')) {
        for (std::size_t k = i; k < p; ++k) {
          masked_out[k] = line[k];
        }
        i = p;
        continue;
      }
    }
    masked_out[i] = ch;
    if (ch == '(' || ch == '[' || ch == '{') {
      ++lex.paren_depth;
    } else if (ch == ')' || ch == ']' || ch == '}') {
      lex.paren_depth = std::max(0, lex.paren_depth - 1);
    } else if (ch == ':' && lex.paren_depth == 0 && colon_at_top != nullptr) {
      *colon_at_top = true;
    }
    if (std::isspace(static_cast<unsigned char>(ch)) == 0) {
      last_non_ws = ch;
    }
    ++i;
  }
  if (lex.triple_delim == 0 && last_non_ws == '\\') {
    lex.backslash_cont = true;
  }
}

std::string CollapsePySignature(std::string_view header) {
  std::string out;
  out.reserve(std::min<std::size_t>(header.size(), 140));
  bool prev_space = true;
  for (const char ch : header) {
    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      if (!prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
    } else {
      out.push_back(ch);
      prev_space = false;
    }
    if (out.size() >= 120) {
      out.append("...");
      break;
    }
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

std::size_t CountPythonIndent(std::string_view raw) noexcept {
  std::size_t indent = 0;
  for (const char c : raw) {
    if (c == ' ') {
      ++indent;
    } else if (c == '\t') {
      indent += 4;
    } else {
      break;
    }
  }
  return indent;
}

// ---- Brace-language lexical masking helpers ---------------------------------

std::optional<std::pair<std::size_t, std::size_t>> MatchRustRawStringStart(
    std::string_view source, std::size_t pos) noexcept {
  if (pos > 0 && IsIdentContinue(source[pos - 1])) {
    return std::nullopt;
  }
  std::size_t cur = pos;
  if ((source[cur] == 'b' || source[cur] == 'c') && cur + 1 < source.size() &&
      source[cur + 1] == 'r') {
    cur += 2;
  } else if (source[cur] == 'r') {
    ++cur;
  } else {
    return std::nullopt;
  }
  std::size_t hashes = 0;
  while (cur < source.size() && source[cur] == '#') {
    ++hashes;
    ++cur;
  }
  if (cur < source.size() && source[cur] == '"') {
    return std::make_pair(cur, hashes);
  }
  return std::nullopt;
}

std::size_t MaskRustRawString(std::string_view source, std::string& out,
                              std::size_t open_quote,
                              std::size_t hashes) noexcept {
  std::size_t i = open_quote + 1;
  const std::size_t body_start = i;
  while (i < source.size()) {
    if (source[i] == '"') {
      std::size_t matched_hashes = 0;
      while (matched_hashes < hashes &&
             i + 1 + matched_hashes < source.size() &&
             source[i + 1 + matched_hashes] == '#') {
        ++matched_hashes;
      }
      if (matched_hashes == hashes) {
        MaskSpanPreserveNewlines(out, body_start, i);
        return i + 1 + hashes;
      }
    }
    ++i;
  }
  MaskSpanPreserveNewlines(out, body_start, source.size());
  return source.size();
}

std::size_t MaskBlockComment(std::string_view source, std::string& out,
                             std::size_t start, bool nested_rust) noexcept {
  std::size_t i = start + 2;
  int depth = 1;
  while (i < source.size() && depth > 0) {
    if (nested_rust && source[i] == '/' && i + 1 < source.size() &&
        source[i + 1] == '*') {
      ++depth;
      i += 2;
      continue;
    }
    if (source[i] == '*' && i + 1 < source.size() && source[i + 1] == '/') {
      --depth;
      i += 2;
      continue;
    }
    ++i;
  }
  MaskSpanPreserveNewlines(out, start, i);
  return i;
}

std::size_t MaskQuotedString(std::string_view source, std::string& out,
                             std::size_t open_quote, char quote) noexcept {
  const std::size_t body_start = open_quote + 1;
  std::size_t i = body_start;
  while (i < source.size()) {
    if (source[i] == '\\' && i + 1 < source.size()) {
      i += 2;
      continue;
    }
    if (source[i] == quote) {
      MaskSpanPreserveNewlines(out, body_start, i);
      return i + 1;
    }
    ++i;
  }
  MaskSpanPreserveNewlines(out, body_start, source.size());
  return source.size();
}

std::optional<std::size_t> MatchRustCharLiteralEnd(std::string_view source,
                                                   std::size_t quote_pos) {
  if (quote_pos + 2 >= source.size()) {
    return std::nullopt;
  }
  if (source[quote_pos + 1] == '\\') {
    const std::size_t limit = std::min(source.size(), quote_pos + 14);
    for (std::size_t k = quote_pos + 3; k < limit; ++k) {
      if (source[k] == '\n' || source[k] == '\r') {
        return std::nullopt;
      }
      if (source[k] == '\'') {
        return k;
      }
    }
    return std::nullopt;
  }
  const auto lead = static_cast<unsigned char>(source[quote_pos + 1]);
  if (lead == '\'' || lead == '\n' || lead == '\r') {
    return std::nullopt;
  }
  std::size_t cp_len = 1;
  if ((lead & 0xE0U) == 0xC0U) {
    cp_len = 2;
  } else if ((lead & 0xF0U) == 0xE0U) {
    cp_len = 3;
  } else if ((lead & 0xF8U) == 0xF0U) {
    cp_len = 4;
  }
  const std::size_t close = quote_pos + 1 + cp_len;
  if (close < source.size() && source[close] == '\'') {
    return close;
  }
  return std::nullopt;
}

bool CanPrecedeJsRegex(char prev_non_ws, std::string_view prev_word) noexcept {
  if (prev_non_ws == 0) {
    return true;
  }
  if (!prev_word.empty()) {
    return prev_word == "return" || prev_word == "case" ||
           prev_word == "throw" || prev_word == "typeof" ||
           prev_word == "void" || prev_word == "delete" || prev_word == "in" ||
           prev_word == "of" || prev_word == "instanceof" ||
           prev_word == "new" || prev_word == "yield" || prev_word == "await";
  }
  switch (prev_non_ws) {
    case '=':
    case '(':
    case '[':
    case '{':
    case ',':
    case ';':
    case ':':
    case '!':
    case '&':
    case '|':
    case '?':
    case '+':
    case '-':
    case '~':
    case '^':
    case '%':
    case '*':
      return true;
    default:
      return false;
  }
}

std::optional<std::size_t> MatchJsRegexEnd(std::string_view source,
                                           std::size_t slash_pos) noexcept {
  if (slash_pos + 1 >= source.size()) {
    return std::nullopt;
  }
  const char next = source[slash_pos + 1];
  if (next == '/' || next == '*' || next == '\n' || next == '\r') {
    return std::nullopt;
  }
  bool in_char_class = false;
  for (std::size_t k = slash_pos + 1; k < source.size(); ++k) {
    const char c = source[k];
    if (c == '\n' || c == '\r') {
      return std::nullopt;
    }
    if (c == '\\') {
      ++k;
      continue;
    }
    if (c == '[') {
      in_char_class = true;
    } else if (c == ']') {
      in_char_class = false;
    } else if (c == '/' && !in_char_class) {
      return k;
    }
  }
  return std::nullopt;
}

std::size_t MaskBacktickSegment(std::string_view source, std::string& out,
                                std::size_t i, bool is_ts_js, int brace_depth,
                                std::vector<int>& js_template_brace_stack,
                                char& prev_non_ws,
                                std::string_view& prev_word) {
  while (i < source.size()) {
    if (is_ts_js && source[i] == '\\' && i + 1 < source.size()) {
      MaskSpanPreserveNewlines(out, i, i + 2);
      i += 2;
      continue;
    }
    if (is_ts_js && source[i] == '$' && i + 1 < source.size() &&
        source[i + 1] == '{') {
      MaskSpanPreserveNewlines(out, i, i + 2);
      js_template_brace_stack.push_back(brace_depth);
      prev_non_ws = '{';
      prev_word = {};
      return i + 2;
    }
    if (source[i] == '`') {
      out[i] = '`';
      prev_non_ws = '`';
      prev_word = {};
      return i + 1;
    }
    MaskSpanPreserveNewlines(out, i, i + 1);
    ++i;
  }
  return i;
}

std::string MaskBraceLanguageNonCode(std::string_view source,
                                     LangFamily family) {
  std::string out{source};
  std::vector<int> js_template_brace_stack;
  int brace_depth = 0;
  char prev_non_ws = 0;
  std::string_view prev_word{};

  std::size_t i = 0;
  while (i < source.size()) {
    if (family == LangFamily::kTypeScriptJs &&
        !js_template_brace_stack.empty() && source[i] == '}' &&
        brace_depth == js_template_brace_stack.back()) {
      js_template_brace_stack.pop_back();
      out[i] = ' ';
      i = MaskBacktickSegment(source, out, i + 1, true, brace_depth,
                              js_template_brace_stack, prev_non_ws, prev_word);
      continue;
    }

    const char ch = source[i];
    if (ch == '/' && i + 1 < source.size() && source[i + 1] == '/') {
      const std::size_t nl = source.find('\n', i);
      const std::size_t end = nl == std::string_view::npos ? source.size() : nl;
      MaskSpanPreserveNewlines(out, i, end);
      i = end;
      continue;
    }
    if (ch == '/' && i + 1 < source.size() && source[i + 1] == '*') {
      i = MaskBlockComment(source, out, i, family == LangFamily::kRust);
      continue;
    }
    if (family == LangFamily::kRust) {
      if (const auto raw_start = MatchRustRawStringStart(source, i);
          raw_start.has_value()) {
        i = MaskRustRawString(source, out, raw_start->first, raw_start->second);
        prev_non_ws = '"';
        prev_word = {};
        continue;
      }
    }
    if (ch == '"') {
      i = MaskQuotedString(source, out, i, '"');
      prev_non_ws = '"';
      prev_word = {};
      continue;
    }
    if (ch == '\'') {
      if (family == LangFamily::kRust) {
        if (const auto close = MatchRustCharLiteralEnd(source, i);
            close.has_value()) {
          MaskSpanPreserveNewlines(out, i + 1, *close);
          i = *close + 1;
          prev_non_ws = '\'';
          prev_word = {};
        } else {
          ++i;
        }
        continue;
      }
      i = MaskQuotedString(source, out, i, '\'');
      prev_non_ws = '\'';
      prev_word = {};
      continue;
    }
    if (ch == '`' &&
        (family == LangFamily::kGo || family == LangFamily::kTypeScriptJs)) {
      i = MaskBacktickSegment(source, out, i + 1,
                              family == LangFamily::kTypeScriptJs, brace_depth,
                              js_template_brace_stack, prev_non_ws, prev_word);
      continue;
    }
    if (ch == '/' && family == LangFamily::kTypeScriptJs &&
        CanPrecedeJsRegex(prev_non_ws, prev_word)) {
      if (const auto regex_end = MatchJsRegexEnd(source, i);
          regex_end.has_value()) {
        MaskSpanPreserveNewlines(out, i + 1, *regex_end);
        i = *regex_end + 1;
        prev_non_ws = '/';
        prev_word = {};
        continue;
      }
    }
    if (ch == '{') {
      ++brace_depth;
    } else if (ch == '}') {
      brace_depth = std::max(0, brace_depth - 1);
    }
    if (IsIdentStart(ch)) {
      const std::size_t word_start = i;
      ++i;
      while (i < source.size() && IsIdentContinue(source[i])) {
        ++i;
      }
      prev_word = source.substr(word_start, i - word_start);
      prev_non_ws = source[i - 1];
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(ch)) == 0) {
      prev_non_ws = ch;
      prev_word = {};
    }
    ++i;
  }
  return out;
}

// ---- Brace-block & arrow-function span helpers ------------------------------

std::uint32_t FindBraceBlockEndLine(
    const std::vector<std::string_view>& masked_lines, std::size_t start_idx,
    std::size_t start_col = 0) {
  int depth = 0;
  int paren_depth = 0;
  bool seen_open = false;
  for (std::size_t i = start_idx; i < masked_lines.size(); ++i) {
    const std::string_view line = masked_lines[i];
    const std::size_t col0 = (i == start_idx) ? start_col : 0;
    for (std::size_t c = col0; c < line.size(); ++c) {
      const char ch = line[c];
      if (ch == '(' || ch == '[') {
        ++paren_depth;
      } else if (ch == ')' || ch == ']') {
        paren_depth = std::max(0, paren_depth - 1);
      } else if (ch == '{') {
        ++depth;
        seen_open = true;
      } else if (ch == '}') {
        --depth;
        if (seen_open && depth <= 0) {
          return static_cast<std::uint32_t>(i + 1U);
        }
      } else if (!seen_open && paren_depth == 0 && ch == ';') {
        return static_cast<std::uint32_t>(i + 1U);
      }
    }
  }
  return static_cast<std::uint32_t>(start_idx + 1U);
}

std::uint32_t FindExpressionEndLine(
    const std::vector<std::string_view>& masked_lines, std::size_t start_idx,
    std::size_t start_col) {
  int paren_depth = 0;
  int brace_depth = 0;
  bool seen_token = false;
  bool seen_open_brace_first = false;

  for (std::size_t i = start_idx; i < masked_lines.size(); ++i) {
    const std::string_view line = masked_lines[i];
    const std::size_t col0 = (i == start_idx) ? start_col : 0;
    for (std::size_t c = col0; c < line.size(); ++c) {
      const char ch = line[c];
      if (!seen_token) {
        if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
          continue;
        }
        seen_token = true;
        seen_open_brace_first = (ch == '{');
      }
      if (ch == '{') {
        ++brace_depth;
      } else if (ch == '}') {
        --brace_depth;
        if (seen_open_brace_first && brace_depth <= 0) {
          return static_cast<std::uint32_t>(i + 1U);
        }
      } else if (ch == '(' || ch == '[') {
        ++paren_depth;
      } else if (ch == ')' || ch == ']') {
        paren_depth = std::max(0, paren_depth - 1);
      } else if (!seen_open_brace_first && brace_depth == 0 &&
                 paren_depth == 0 && ch == ';') {
        return static_cast<std::uint32_t>(i + 1U);
      }
    }
    if (seen_token && !seen_open_brace_first && brace_depth == 0 &&
        paren_depth == 0) {
      return static_cast<std::uint32_t>(i + 1U);
    }
  }
  return static_cast<std::uint32_t>(start_idx + 1U);
}

std::string_view StripModifiers(std::string_view s) {
  constexpr auto kPrefixes = std::to_array<std::string_view>({
      "pub(crate) ",
      "pub(super) ",
      "pub ",
      "export ",
      "default ",
      "async ",
      "unsafe ",
      "const ",
      "static ",
      "abstract ",
      "declare ",
      "override ",
      "public ",
      "private ",
      "protected ",
      "readonly ",
  });
  bool changed = true;
  while (changed) {
    changed = false;
    s = TrimLeftWs(s);
    if (s.starts_with("pub(")) {
      if (const auto close = s.find(')'); close != std::string_view::npos) {
        s = TrimLeftWs(s.substr(close + 1));
        changed = true;
        continue;
      }
    }
    if (s.starts_with("extern ")) {
      s.remove_prefix(7);
      s = TrimLeftWs(s);
      if (s.starts_with('"')) {
        if (const auto q = s.find('"', 1); q != std::string_view::npos) {
          s = TrimLeftWs(s.substr(q + 1));
        }
      }
      changed = true;
      continue;
    }
    for (const std::string_view p : kPrefixes) {
      if (s.starts_with(p)) {
        s.remove_prefix(p.size());
        changed = true;
      }
    }
  }
  return s;
}

// ---- Rust `impl` target parser ----------------------------------------------

std::string_view SkipLeadingAngleList(std::string_view sv) noexcept {
  if (!sv.starts_with('<')) {
    return sv;
  }
  int angle = 0;
  for (std::size_t k = 0; k < sv.size(); ++k) {
    if (sv[k] == '-' && k + 1 < sv.size() && sv[k + 1] == '>') {
      ++k;
      continue;
    }
    if (sv[k] == '<') {
      ++angle;
    } else if (sv[k] == '>') {
      --angle;
      if (angle == 0) {
        return TrimLeftWs(sv.substr(k + 1));
      }
    }
  }
  return {};
}

std::string_view StripRustImplTraitAndWhere(std::string_view sv) noexcept {
  int angle = 0;
  int paren = 0;
  std::size_t for_end_pos = std::string_view::npos;
  std::size_t where_pos = std::string_view::npos;
  for (std::size_t k = 0; k < sv.size(); ++k) {
    if (sv[k] == '-' && k + 1 < sv.size() && sv[k + 1] == '>') {
      ++k;
      continue;
    }
    if (sv[k] == '<') {
      ++angle;
    } else if (sv[k] == '>') {
      angle = std::max(0, angle - 1);
    } else if (sv[k] == '(' || sv[k] == '[') {
      ++paren;
    } else if (sv[k] == ')' || sv[k] == ']') {
      paren = std::max(0, paren - 1);
    } else if (angle == 0 && paren == 0) {
      if (sv.substr(k).starts_with(" where ") ||
          (k == 0 && sv.starts_with("where "))) {
        where_pos = k;
        break;
      }
      if (sv.substr(k).starts_with(" for ")) {
        for_end_pos = k + 5;
      }
    }
  }
  if (where_pos != std::string_view::npos) {
    sv = sv.substr(0, where_pos);
  }
  if (for_end_pos != std::string_view::npos && for_end_pos <= sv.size()) {
    sv = sv.substr(for_end_pos);
  }
  return TrimLeftWs(sv);
}

std::string ParseRustImplTargetType(
    const std::vector<std::string_view>& masked_lines, std::size_t start_idx) {
  std::string header;
  for (std::size_t i = start_idx; i < masked_lines.size() && i < start_idx + 16;
       ++i) {
    const std::string_view line = masked_lines[i];
    const auto brace = line.find('{');
    const auto semi = line.find(';');
    if (semi != std::string_view::npos &&
        (brace == std::string_view::npos || semi < brace)) {
      return {};
    }
    if (brace != std::string_view::npos) {
      header.append(line.substr(0, brace));
      break;
    }
    header.append(line);
    header.push_back(' ');
  }

  std::string_view sv = TrimLeftWs(header);
  if (sv.starts_with("unsafe ")) {
    sv = TrimLeftWs(sv.substr(7));
  }
  if (!sv.starts_with("impl")) {
    return {};
  }
  sv.remove_prefix(4);
  if (!sv.empty() && IsIdentContinue(sv.front())) {
    return {};
  }
  sv = SkipLeadingAngleList(TrimLeftWs(sv));
  sv = StripRustImplTraitAndWhere(sv);

  while (sv.starts_with('&') || sv.starts_with("mut ") ||
         sv.starts_with("dyn ")) {
    if (sv.starts_with('&')) {
      sv.remove_prefix(1);
      sv = TrimLeftWs(sv);
      if (sv.starts_with('\'')) {
        sv.remove_prefix(1);
        while (!sv.empty() && IsIdentContinue(sv.front())) {
          sv.remove_prefix(1);
        }
      }
    } else {
      sv.remove_prefix(4);
    }
    sv = TrimLeftWs(sv);
  }

  const auto generic_pos = sv.find('<');
  std::string_view path_part =
      generic_pos == std::string_view::npos ? sv : sv.substr(0, generic_pos);
  while (!path_part.empty() &&
         std::isspace(static_cast<unsigned char>(path_part.back())) != 0) {
    path_part.remove_suffix(1);
  }
  const auto colons = path_part.rfind("::");
  if (colons != std::string_view::npos) {
    path_part = path_part.substr(colons + 2);
  }
  return ExtractIdentifierPrefix(path_part);
}

// ---- TypeScript / JavaScript arrow & class method helpers -------------------

struct LineCursor {
  const std::vector<std::string_view>& lines;
  std::size_t line_idx{0};
  std::size_t col{0};
  std::size_t max_line{0};

  bool SkipWs() noexcept {
    while (line_idx < lines.size() && line_idx < max_line) {
      const std::string_view ln = lines[line_idx];
      while (col < ln.size() &&
             std::isspace(static_cast<unsigned char>(ln[col])) != 0) {
        ++col;
      }
      if (col < ln.size()) {
        return true;
      }
      ++line_idx;
      col = 0;
    }
    return false;
  }
};

bool AdvanceToTopLevelEquals(LineCursor& cur) noexcept {
  int paren = 0;
  int brace = 0;
  int angle = 0;
  for (; cur.line_idx < cur.lines.size() && cur.line_idx < cur.max_line;
       ++cur.line_idx, cur.col = 0) {
    const std::string_view ln = cur.lines[cur.line_idx];
    for (; cur.col < ln.size(); ++cur.col) {
      const char ch = ln[cur.col];
      if (ch == '=' && cur.col + 1 < ln.size() && ln[cur.col + 1] == '>') {
        ++cur.col;
        continue;
      }
      if (ch == '(' || ch == '[') {
        ++paren;
      } else if (ch == ')' || ch == ']') {
        paren = std::max(0, paren - 1);
      } else if (ch == '{') {
        ++brace;
      } else if (ch == '}') {
        brace = std::max(0, brace - 1);
      } else if (ch == '<') {
        ++angle;
      } else if (ch == '>' && angle > 0) {
        --angle;
      } else if (paren == 0 && brace == 0 && angle == 0) {
        if (ch == ';') {
          return false;
        }
        const bool prev_cmp =
            cur.col > 0 && (ln[cur.col - 1] == '=' || ln[cur.col - 1] == '!' ||
                            ln[cur.col - 1] == '<' || ln[cur.col - 1] == '>');
        const bool next_eq = cur.col + 1 < ln.size() && ln[cur.col + 1] == '=';
        if (ch == '=' && !prev_cmp && !next_eq) {
          ++cur.col;
          return true;
        }
      }
    }
  }
  return false;
}

bool SkipBalancedDelim(LineCursor& cur, char open_ch, char close_ch,
                       bool skip_fat_arrow) noexcept {
  int depth = 0;
  for (; cur.line_idx < cur.lines.size() && cur.line_idx < cur.max_line;
       ++cur.line_idx, cur.col = 0) {
    const std::string_view ln = cur.lines[cur.line_idx];
    for (; cur.col < ln.size(); ++cur.col) {
      if (skip_fat_arrow && ln[cur.col] == '=' && cur.col + 1 < ln.size() &&
          ln[cur.col + 1] == '>') {
        ++cur.col;
        continue;
      }
      if (ln[cur.col] == open_ch) {
        ++depth;
      } else if (ln[cur.col] == close_ch) {
        --depth;
        if (depth == 0) {
          ++cur.col;
          return true;
        }
      }
    }
  }
  return false;
}

struct ArrowFnMatch {
  std::string name{};
  std::size_t arrow_line{0};
  std::size_t after_arrow_col{0};
};

std::optional<ArrowFnMatch> ScanFatArrowAfterParams(LineCursor& cur,
                                                    std::string name) {
  int r_paren = 0;
  int r_brace = 0;
  for (; cur.line_idx < cur.lines.size() && cur.line_idx < cur.max_line;
       ++cur.line_idx, cur.col = 0) {
    const std::string_view ln = cur.lines[cur.line_idx];
    for (; cur.col < ln.size(); ++cur.col) {
      const char ch = ln[cur.col];
      if (r_paren == 0 && r_brace == 0 && ch == '=' &&
          cur.col + 1 < ln.size() && ln[cur.col + 1] == '>') {
        return ArrowFnMatch{.name = std::move(name),
                            .arrow_line = cur.line_idx,
                            .after_arrow_col = cur.col + 2};
      }
      if (ch == '(' || ch == '[') {
        ++r_paren;
      } else if (ch == ')' || ch == ']') {
        r_paren = std::max(0, r_paren - 1);
      } else if (ch == '{') {
        ++r_brace;
      } else if (ch == '}') {
        r_brace = std::max(0, r_brace - 1);
      } else if (r_paren == 0 && r_brace == 0 && ch == ';') {
        return std::nullopt;
      }
    }
  }
  return std::nullopt;
}

std::optional<ArrowFnMatch> TryMatchTsArrowFunction(
    const std::vector<std::string_view>& masked_lines, std::size_t start_idx,
    std::string_view after_var_kw) {
  after_var_kw = TrimLeftWs(after_var_kw);
  const std::string name = ExtractIdentifierPrefix(after_var_kw);
  if (name.empty()) {
    return std::nullopt;
  }

  const std::string_view first_line = masked_lines[start_idx];
  const std::size_t kw_offset =
      static_cast<std::size_t>(after_var_kw.data() - first_line.data());
  LineCursor cur{.lines = masked_lines,
                 .line_idx = start_idx,
                 .col = kw_offset + name.size(),
                 .max_line = start_idx + 8};
  if (!AdvanceToTopLevelEquals(cur)) {
    return std::nullopt;
  }
  cur.max_line = start_idx + 35;
  if (!cur.SkipWs()) {
    return std::nullopt;
  }

  const std::string_view rem0 = cur.lines[cur.line_idx].substr(cur.col);
  if (rem0.starts_with("async") &&
      (rem0.size() == 5 || !IsIdentContinue(rem0[5]))) {
    cur.col += 5;
    if (!cur.SkipWs()) {
      return std::nullopt;
    }
  }

  if (cur.lines[cur.line_idx][cur.col] == '<') {
    if (!SkipBalancedDelim(cur, '<', '>', true) || !cur.SkipWs()) {
      return std::nullopt;
    }
  }

  if (IsIdentStart(cur.lines[cur.line_idx][cur.col])) {
    while (cur.col < cur.lines[cur.line_idx].size() &&
           IsIdentContinue(cur.lines[cur.line_idx][cur.col])) {
      ++cur.col;
    }
    if (!cur.SkipWs()) {
      return std::nullopt;
    }
    if (cur.lines[cur.line_idx].substr(cur.col).starts_with("=>")) {
      return ArrowFnMatch{.name = name,
                          .arrow_line = cur.line_idx,
                          .after_arrow_col = cur.col + 2};
    }
    return std::nullopt;
  }

  if (cur.lines[cur.line_idx][cur.col] != '(') {
    return std::nullopt;
  }
  if (!SkipBalancedDelim(cur, '(', ')', false) || !cur.SkipWs()) {
    return std::nullopt;
  }
  return ScanFatArrowAfterParams(cur, name);
}

bool IsJsReservedKeyword(std::string_view word) noexcept {
  return word == "if" || word == "for" || word == "while" || word == "switch" ||
         word == "catch" || word == "with" || word == "function" ||
         word == "class" || word == "interface" || word == "enum" ||
         word == "type" || word == "return" || word == "throw" ||
         word == "new" || word == "delete" || word == "typeof" ||
         word == "import" || word == "export" || word == "const" ||
         word == "let" || word == "var";
}

struct TsMethodMatch {
  std::string name{};
  std::uint32_t end_line{1};
};

std::optional<TsMethodMatch> TryMatchTsClassMethod(
    const std::vector<std::string_view>& masked_lines, std::size_t start_idx,
    std::string_view core_line) {
  std::string_view s = TrimLeftWs(core_line);
  if ((s.starts_with("get ") || s.starts_with("set ")) && s.size() > 4) {
    const std::string_view after_acc = TrimLeftWs(s.substr(4));
    if (!after_acc.empty() &&
        (IsIdentStart(after_acc.front()) || after_acc.front() == '#')) {
      s = after_acc;
    }
  }
  if (s.starts_with('*')) {
    s = TrimLeftWs(s.substr(1));
  }

  bool private_hash = false;
  if (s.starts_with('#')) {
    private_hash = true;
    s.remove_prefix(1);
  }
  const std::string ident = ExtractIdentifierPrefix(s);
  if (ident.empty() || (!private_hash && IsJsReservedKeyword(ident))) {
    return std::nullopt;
  }
  const std::string full_name = private_hash ? ("#" + ident) : ident;

  std::string_view after_name = TrimLeftWs(s.substr(ident.size()));
  if (after_name.starts_with('?') || after_name.starts_with('!')) {
    after_name = TrimLeftWs(after_name.substr(1));
  }

  if (after_name.starts_with(':') || after_name.starts_with('=')) {
    if (const auto arrow = TryMatchTsArrowFunction(masked_lines, start_idx, s);
        arrow.has_value()) {
      return TsMethodMatch{
          .name = full_name,
          .end_line = FindExpressionEndLine(masked_lines, arrow->arrow_line,
                                            arrow->after_arrow_col),
      };
    }
    return std::nullopt;
  }

  if (!after_name.starts_with('(') && !after_name.starts_with('<')) {
    return std::nullopt;
  }
  return TsMethodMatch{
      .name = full_name,
      .end_line = FindBraceBlockEndLine(masked_lines, start_idx),
  };
}

std::string ExtractGoReceiverType(std::string_view recv_inside_parens) {
  recv_inside_parens = TrimLeftWs(recv_inside_parens);
  const auto star = recv_inside_parens.find('*');
  std::string_view type_part;
  if (star != std::string_view::npos) {
    type_part = TrimLeftWs(recv_inside_parens.substr(star + 1));
  } else {
    const std::string first_tok = ExtractIdentifierPrefix(recv_inside_parens);
    const std::string_view rem =
        TrimLeftWs(recv_inside_parens.substr(first_tok.size()));
    type_part = rem.empty() ? std::string_view{first_tok} : rem;
    if (type_part.starts_with('*')) {
      type_part = TrimLeftWs(type_part.substr(1));
    }
  }
  return ExtractIdentifierPrefix(type_part);
}

struct ActiveContainer {
  std::string name{};
  std::uint32_t end_line{0};
  int body_depth{1};
};

struct MatchedBraceSymbol {
  SymbolKind kind{SymbolKind::kFunction};
  std::string name{};
  std::string qualified{};
  std::uint32_t end_line{0};
};

std::optional<MatchedBraceSymbol> MatchRustLineSymbol(
    const std::vector<std::string_view>& masked_lines, std::size_t i,
    std::string_view core, int line_start_depth,
    std::vector<ActiveContainer>& containers) {
  if (core.starts_with("impl") &&
      (core.size() == 4 || !IsIdentContinue(core[4]))) {
    const std::string impl_type = ParseRustImplTargetType(masked_lines, i);
    if (!impl_type.empty()) {
      containers.push_back(ActiveContainer{
          .name = impl_type,
          .end_line = FindBraceBlockEndLine(masked_lines, i),
          .body_depth = line_start_depth + 1,
      });
    }
    return std::nullopt;
  }

  const bool in_type_body =
      !containers.empty() && line_start_depth == containers.back().body_depth;
  if (line_start_depth > 0 && !in_type_body) {
    return std::nullopt;
  }

  MatchedBraceSymbol m{};
  if (core.starts_with("fn ")) {
    m.name = ExtractIdentifierPrefix(core.substr(3));
    if (in_type_body) {
      m.kind = SymbolKind::kMethod;
      m.qualified = containers.back().name + "::" + m.name;
    }
  } else if (core.starts_with("struct ")) {
    m.kind = SymbolKind::kStruct;
    m.name = ExtractIdentifierPrefix(core.substr(7));
  } else if (core.starts_with("enum ")) {
    m.kind = SymbolKind::kEnum;
    m.name = ExtractIdentifierPrefix(core.substr(5));
  } else if (core.starts_with("trait ")) {
    m.kind = SymbolKind::kInterface;
    m.name = ExtractIdentifierPrefix(core.substr(6));
    if (!m.name.empty()) {
      m.end_line = FindBraceBlockEndLine(masked_lines, i);
      containers.push_back(ActiveContainer{
          .name = m.name,
          .end_line = m.end_line,
          .body_depth = line_start_depth + 1,
      });
    }
  } else if (core.starts_with("type ")) {
    m.kind = SymbolKind::kTypeAlias;
    m.name = ExtractIdentifierPrefix(core.substr(5));
  }
  if (m.name.empty()) {
    return std::nullopt;
  }
  return m;
}

std::optional<MatchedBraceSymbol> MatchGoLineSymbol(std::string_view core,
                                                    int line_start_depth) {
  if (line_start_depth > 0) {
    return std::nullopt;
  }
  MatchedBraceSymbol m{};
  if (core.starts_with("func ")) {
    const std::string_view rest = TrimLeftWs(core.substr(5));
    if (rest.starts_with('(')) {
      const auto close = rest.find(')');
      if (close != std::string_view::npos) {
        m.kind = SymbolKind::kMethod;
        m.name = ExtractIdentifierPrefix(rest.substr(close + 1));
        const std::string recv =
            ExtractGoReceiverType(rest.substr(1, close - 1));
        if (!recv.empty() && !m.name.empty()) {
          m.qualified = recv + "." + m.name;
        }
      }
    } else {
      m.kind = SymbolKind::kFunction;
      m.name = ExtractIdentifierPrefix(rest);
    }
  } else if (core.starts_with("type ")) {
    m.name = ExtractIdentifierPrefix(core.substr(5));
    if (core.find("interface") != std::string_view::npos) {
      m.kind = SymbolKind::kInterface;
    } else if (core.find("struct") != std::string_view::npos) {
      m.kind = SymbolKind::kStruct;
    } else {
      m.kind = SymbolKind::kTypeAlias;
    }
  }
  if (m.name.empty()) {
    return std::nullopt;
  }
  return m;
}

std::optional<MatchedBraceSymbol> MatchTsJsLineSymbol(
    const std::vector<std::string_view>& masked_lines, std::size_t i,
    std::string_view masked_trimmed, std::string_view core,
    int line_start_depth, std::vector<ActiveContainer>& containers) {
  const bool in_class_body =
      !containers.empty() && line_start_depth == containers.back().body_depth;

  MatchedBraceSymbol m{};
  if (line_start_depth == 0) {
    if (core.starts_with("function ") || core.starts_with("function*")) {
      m.kind = SymbolKind::kFunction;
      std::string_view rest = core.substr(8);
      if (rest.starts_with('*')) {
        rest.remove_prefix(1);
      }
      m.name = ExtractIdentifierPrefix(rest);
    } else if (core.starts_with("class ")) {
      m.kind = SymbolKind::kClass;
      m.name = ExtractIdentifierPrefix(core.substr(6));
      if (!m.name.empty()) {
        m.end_line = FindBraceBlockEndLine(masked_lines, i);
        containers.push_back(ActiveContainer{
            .name = m.name,
            .end_line = m.end_line,
            .body_depth = line_start_depth + 1,
        });
      }
    } else if (core.starts_with("interface ")) {
      m.kind = SymbolKind::kInterface;
      m.name = ExtractIdentifierPrefix(core.substr(10));
    } else if (core.starts_with("enum ")) {
      m.kind = SymbolKind::kEnum;
      m.name = ExtractIdentifierPrefix(core.substr(5));
    } else if (core.starts_with("type ")) {
      m.kind = SymbolKind::kTypeAlias;
      m.name = ExtractIdentifierPrefix(core.substr(5));
    } else {
      std::string_view decl = masked_trimmed;
      if (decl.starts_with("export ")) {
        decl = TrimLeftWs(decl.substr(7));
      }
      if (decl.starts_with("default ")) {
        decl = TrimLeftWs(decl.substr(8));
      }
      std::string_view after_kw{};
      if (decl.starts_with("const ")) {
        after_kw = decl.substr(6);
      } else if (decl.starts_with("let ")) {
        after_kw = decl.substr(4);
      }
      if (!after_kw.empty()) {
        if (const auto arrow =
                TryMatchTsArrowFunction(masked_lines, i, after_kw);
            arrow.has_value()) {
          m.kind = SymbolKind::kFunction;
          m.name = arrow->name;
          m.end_line = FindExpressionEndLine(masked_lines, arrow->arrow_line,
                                             arrow->after_arrow_col);
        }
      }
    }
  } else if (in_class_body) {
    if (const auto method = TryMatchTsClassMethod(masked_lines, i, core);
        method.has_value()) {
      m.kind = SymbolKind::kMethod;
      m.name = method->name;
      m.qualified = containers.back().name + "." + m.name;
      m.end_line = method->end_line;
    }
  }

  if (m.name.empty()) {
    return std::nullopt;
  }
  return m;
}

}  // namespace

LangFamily ClassifyLanguage(std::string_view file_path) noexcept {
  const auto slash = file_path.find_last_of('/');
  const std::string_view base =
      slash == std::string_view::npos ? file_path : file_path.substr(slash + 1);
  const auto dot = base.find_last_of('.');
  if (dot == std::string_view::npos) {
    return LangFamily::kUnsupported;
  }
  const std::string_view ext = base.substr(dot);
  if (ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" ||
      ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx" ||
      ext == ".ipp") {
    return LangFamily::kCpp;
  }
  if (ext == ".py") {
    return LangFamily::kPython;
  }
  if (ext == ".rs") {
    return LangFamily::kRust;
  }
  if (ext == ".go") {
    return LangFamily::kGo;
  }
  if (ext == ".ts" || ext == ".tsx" || ext == ".js" || ext == ".jsx" ||
      ext == ".mjs" || ext == ".cjs" || ext == ".mts" || ext == ".cts") {
    return LangFamily::kTypeScriptJs;
  }
  return LangFamily::kUnsupported;
}

std::vector<std::string_view> SplitLines(std::string_view source) {
  std::vector<std::string_view> lines;
  std::size_t pos = 0;
  while (pos <= source.size()) {
    const std::size_t nl = source.find('\n', pos);
    if (nl == std::string_view::npos) {
      if (pos < source.size() || lines.empty()) {
        lines.push_back(source.substr(pos));
      }
      break;
    }
    std::string_view line = source.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.push_back(line);
    pos = nl + 1;
    if (pos == source.size()) {
      break;
    }
  }
  return lines;
}

std::string CollapseSignaturePreview(std::string_view raw) {
  std::string out;
  out.reserve(std::min<std::size_t>(raw.size(), 140));
  bool prev_space = true;
  for (const char ch : raw) {
    if (ch == '{' || ch == ';') {
      break;
    }
    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      if (!prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
    } else {
      out.push_back(ch);
      prev_space = false;
    }
    if (out.size() >= 120) {
      out.append("...");
      break;
    }
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

std::vector<SymbolEntry> ExtractPythonSymbols(std::string_view source) {
  const auto lines = SplitLines(source);
  struct OpenPySym {
    std::size_t index{0};
    std::size_t indent{0};
    bool is_class{false};
    std::string name{};
  };

  std::vector<SymbolEntry> out;
  std::vector<OpenPySym> stack;
  PyLexState lex{};
  std::string masked_line;
  std::uint32_t last_content_line = 0;

  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string_view raw = lines[i];
    const bool started_in_continuation =
        (lex.triple_delim != 0 || lex.paren_depth > 0 || lex.backslash_cont);

    bool colon_at_top = false;
    ScanPythonLine(raw, lex, masked_line, &colon_at_top);

    const std::size_t indent = CountPythonIndent(raw);
    const std::string_view trimmed_masked =
        TrimLeftWs(std::string_view{masked_line});

    if (started_in_continuation) {
      if (!TrimLeftWs(raw).empty()) {
        last_content_line = static_cast<std::uint32_t>(i + 1U);
      }
      continue;
    }
    if (trimmed_masked.empty()) {
      continue;
    }

    while (!stack.empty() && indent <= stack.back().indent) {
      const std::uint32_t start = out[stack.back().index].start_line;
      out[stack.back().index].end_line = std::max(
          start, last_content_line > 0 ? last_content_line
                                       : static_cast<std::uint32_t>(i));
      stack.pop_back();
    }
    last_content_line = static_cast<std::uint32_t>(i + 1U);

    bool is_class = false;
    std::string name;
    if (trimmed_masked.starts_with("class ")) {
      is_class = true;
      name = ExtractIdentifierPrefix(trimmed_masked.substr(6));
    } else if (trimmed_masked.starts_with("def ")) {
      name = ExtractIdentifierPrefix(trimmed_masked.substr(4));
    } else if (trimmed_masked.starts_with("async def ")) {
      name = ExtractIdentifierPrefix(trimmed_masked.substr(10));
    }
    if (name.empty()) {
      continue;
    }

    const std::uint32_t decl_start_line = static_cast<std::uint32_t>(i + 1U);
    std::string sig_accum{TrimLeftWs(raw)};
    while (
        !colon_at_top &&
        (lex.paren_depth > 0 || lex.backslash_cont || lex.triple_delim != 0) &&
        i + 1 < lines.size()) {
      ++i;
      ScanPythonLine(lines[i], lex, masked_line, &colon_at_top);
      sig_accum.push_back(' ');
      sig_accum.append(TrimLeftWs(lines[i]));
      last_content_line = static_cast<std::uint32_t>(i + 1U);
    }

    std::vector<std::string> class_scopes;
    for (const OpenPySym& s : stack) {
      if (s.is_class) {
        class_scopes.push_back(s.name);
      }
    }
    SymbolEntry entry{};
    entry.kind = is_class ? SymbolKind::kClass
                          : (!class_scopes.empty() ? SymbolKind::kMethod
                                                   : SymbolKind::kFunction);
    entry.name = name;
    entry.qualified_name = JoinScope(class_scopes, ".", name);
    entry.signature = CollapsePySignature(sig_accum);
    entry.start_line = decl_start_line;
    entry.end_line = static_cast<std::uint32_t>(lines.size());
    const std::size_t idx = out.size();
    out.push_back(std::move(entry));
    stack.push_back(OpenPySym{
        .index = idx, .indent = indent, .is_class = is_class, .name = name});
  }

  const std::uint32_t final_line =
      last_content_line > 0 ? last_content_line
                            : static_cast<std::uint32_t>(lines.size());
  while (!stack.empty()) {
    const std::uint32_t start = out[stack.back().index].start_line;
    out[stack.back().index].end_line = std::max(start, final_line);
    stack.pop_back();
  }
  return out;
}

std::vector<SymbolEntry> ExtractBraceLanguageSymbols(std::string_view source,
                                                     LangFamily family) {
  const std::string masked = MaskBraceLanguageNonCode(source, family);
  const auto raw_lines = SplitLines(source);
  const auto masked_lines = SplitLines(masked);
  const std::size_t line_count =
      std::min(raw_lines.size(), masked_lines.size());

  std::vector<SymbolEntry> out;
  std::vector<ActiveContainer> containers;
  int brace_depth = 0;

  for (std::size_t i = 0; i < line_count; ++i) {
    const std::uint32_t line_no = static_cast<std::uint32_t>(i + 1U);
    while (!containers.empty() && line_no > containers.back().end_line) {
      containers.pop_back();
    }

    const int line_start_depth = brace_depth;
    for (const char ch : masked_lines[i]) {
      if (ch == '{') {
        ++brace_depth;
      } else if (ch == '}') {
        brace_depth = std::max(0, brace_depth - 1);
      }
    }

    const std::string_view masked_trimmed = TrimLeftWs(masked_lines[i]);
    if (masked_trimmed.empty()) {
      continue;
    }
    const std::string_view raw_trimmed = TrimLeftWs(raw_lines[i]);
    const std::string_view core = StripModifiers(masked_trimmed);

    std::optional<MatchedBraceSymbol> matched{};
    if (family == LangFamily::kRust) {
      matched = MatchRustLineSymbol(masked_lines, i, core, line_start_depth,
                                    containers);
    } else if (family == LangFamily::kGo) {
      matched = MatchGoLineSymbol(core, line_start_depth);
    } else if (family == LangFamily::kTypeScriptJs) {
      matched = MatchTsJsLineSymbol(masked_lines, i, masked_trimmed, core,
                                    line_start_depth, containers);
    }
    if (!matched.has_value()) {
      continue;
    }

    const std::uint32_t end_line = matched->end_line != 0
                                       ? matched->end_line
                                       : FindBraceBlockEndLine(masked_lines, i);
    SymbolEntry entry{};
    entry.kind = matched->kind;
    entry.name = matched->name;
    entry.qualified_name = matched->qualified.empty()
                               ? matched->name
                               : std::move(matched->qualified);
    entry.signature = CollapseSignaturePreview(raw_trimmed);
    entry.start_line = line_no;
    entry.end_line = std::max(line_no, end_line);
    out.push_back(std::move(entry));
  }
  return out;
}

}  // namespace pike::code_intel::detail
