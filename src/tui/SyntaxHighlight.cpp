#include "pike/tui/internal/SyntaxHighlight.hpp"

#include "ToolRenderers.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

template <std::size_t N>
consteval bool IsStrictlySorted(const std::array<std::string_view, N>& arr) {
  for (std::size_t i = 1; i < N; ++i) {
    if (!(arr[i - 1] < arr[i])) return false;
  }
  return true;
}

template <std::size_t N>
bool HasWord(const std::array<std::string_view, N>& arr,
             std::string_view word) noexcept {
  return std::binary_search(arr.begin(), arr.end(), word);
}

bool HasWordInsensitive(std::span<const std::string_view> sorted_lower,
                        std::string_view word) {
  if (word.empty() || word.size() > 32U) return false;
  std::array<char, 32> buf{};
  for (std::size_t i = 0; i < word.size(); ++i) {
    buf[i] = pike::ToLowerAsciiChar(word[i]);
  }
  const std::string_view lowered{buf.data(), word.size()};
  return std::binary_search(sorted_lower.begin(), sorted_lower.end(), lowered);
}

bool IsAsciiAlpha(char c) noexcept {
  return std::isalpha(static_cast<unsigned char>(c)) != 0;
}
bool IsAsciiAlnum(char c) noexcept {
  return std::isalnum(static_cast<unsigned char>(c)) != 0;
}
bool IsAsciiDigit(char c) noexcept {
  return std::isdigit(static_cast<unsigned char>(c)) != 0;
}
bool IsAsciiHex(char c) noexcept {
  return std::isxdigit(static_cast<unsigned char>(c)) != 0;
}
bool IsAsciiUpper(char c) noexcept {
  return std::isupper(static_cast<unsigned char>(c)) != 0;
}
bool IsAsciiLower(char c) noexcept {
  return std::islower(static_cast<unsigned char>(c)) != 0;
}
bool IsIdentStart(char c) noexcept { return IsAsciiAlpha(c) || c == '_'; }
bool IsIdentChar(char c) noexcept { return IsAsciiAlnum(c) || c == '_'; }

bool IsPascalCaseType(std::string_view w) noexcept {
  if (w.size() < 2U || !IsAsciiUpper(w.front())) return false;
  for (std::size_t i = 1; i < w.size(); ++i) {
    if (IsAsciiLower(w[i])) return true;
  }
  return false;
}

void EmitSpan(std::vector<SyntaxSpan>& out, std::size_t begin,
              std::size_t length, SyntaxTokenKind kind) {
  if (length == 0U) return;
  if (!out.empty() && out.back().kind == kind &&
      out.back().begin + out.back().length == begin) {
    out.back().length += length;
    return;
  }
  out.push_back({begin, length, kind});
}

// ---- Language Keyword & Type Tables ---------------------------------------

constexpr std::array<std::string_view, 71> kCppKeywords = {{
    "alignas",       "alignof",      "and",        "asm",
    "auto",          "break",        "case",       "catch",
    "class",         "co_await",     "co_return",  "co_yield",
    "concept",       "const",        "const_cast", "consteval",
    "constexpr",     "constinit",    "continue",   "decltype",
    "default",       "delete",       "do",         "dynamic_cast",
    "else",          "enum",         "explicit",   "export",
    "extern",        "false",        "final",      "for",
    "friend",        "goto",         "if",         "import",
    "inline",        "module",       "mutable",    "namespace",
    "new",           "noexcept",     "not",        "nullptr",
    "operator",      "or",           "override",   "private",
    "protected",     "public",       "register",   "reinterpret_cast",
    "requires",      "return",       "sizeof",     "static",
    "static_assert", "static_cast",  "struct",     "switch",
    "template",      "thread_local", "throw",      "true",
    "try",           "typedef",      "typeid",     "typename",
    "union",         "using",        "virtual",
}};
static_assert(IsStrictlySorted(kCppKeywords));

constexpr std::array<std::string_view, 3> kCppExtraKeywords = {{
    "volatile",
    "while",
    "xor",
}};
static_assert(IsStrictlySorted(kCppExtraKeywords));

constexpr std::array<std::string_view, 31> kCppTypes = {{
    "bool",     "char",    "char16_t",  "char32_t",    "char8_t",  "double",
    "float",    "int",     "int16_t",   "int32_t",     "int64_t",  "int8_t",
    "intptr_t", "long",    "ptrdiff_t", "short",       "signed",   "size_t",
    "ssize_t",  "std",     "string",    "string_view", "uint16_t", "uint32_t",
    "uint64_t", "uint8_t", "uintptr_t", "unsigned",    "vector",   "void",
    "wchar_t",
}};
static_assert(IsStrictlySorted(kCppTypes));

constexpr std::array<std::string_view, 39> kRustKeywords = {{
    "as",     "async",  "await", "break",  "const", "continue",    "crate",
    "dyn",    "else",   "enum",  "extern", "false", "fn",          "for",
    "if",     "impl",   "in",    "let",    "loop",  "macro_rules", "match",
    "mod",    "move",   "mut",   "pub",    "raw",   "ref",         "return",
    "static", "struct", "super", "trait",  "true",  "type",        "unsafe",
    "use",    "where",  "while", "yield",
}};
static_assert(IsStrictlySorted(kRustKeywords));

constexpr std::array<std::string_view, 23> kRustTypes = {{
    "Box", "Option", "Result", "Self", "String", "Vec", "bool",  "char",
    "f32", "f64",    "i128",   "i16",  "i32",    "i64", "i8",    "isize",
    "str", "u128",   "u16",    "u32",  "u64",    "u8",  "usize",
}};
static_assert(IsStrictlySorted(kRustTypes));

constexpr std::array<std::string_view, 37> kPythonKeywords = {{
    "False", "None",   "True",   "and",     "as",       "assert", "async",
    "await", "break",  "case",   "class",   "continue", "def",    "del",
    "elif",  "else",   "except", "finally", "for",      "from",   "global",
    "if",    "import", "in",     "is",      "lambda",   "match",  "nonlocal",
    "not",   "or",     "pass",   "raise",   "return",   "try",    "while",
    "with",  "yield",
}};
static_assert(IsStrictlySorted(kPythonKeywords));

constexpr std::array<std::string_view, 19> kPythonTypes = {{
    "Any",   "Callable",  "Dict", "List",      "Optional", "Sequence", "Set",
    "Tuple", "Union",     "bool", "bytearray", "bytes",    "complex",  "dict",
    "float", "frozenset", "int",  "list",      "object",
}};
static_assert(IsStrictlySorted(kPythonTypes));

constexpr std::array<std::string_view, 5> kPythonExtraTypes = {{
    "set",
    "str",
    "tuple",
    "type",
    "zip",
}};
static_assert(IsStrictlySorted(kPythonExtraTypes));

constexpr std::array<std::string_view, 57> kTsKeywords = {{
    "abstract",   "as",         "async",     "await",    "break",
    "case",       "catch",      "class",     "const",    "continue",
    "debugger",   "declare",    "default",   "delete",   "do",
    "else",       "enum",       "export",    "extends",  "false",
    "finally",    "for",        "from",      "function", "get",
    "if",         "implements", "import",    "in",       "infer",
    "instanceof", "interface",  "is",        "keyof",    "let",
    "module",     "namespace",  "new",       "null",     "of",
    "override",   "private",    "protected", "public",   "readonly",
    "return",     "satisfies",  "set",       "static",   "super",
    "switch",     "throw",      "true",      "try",      "type",
    "typeof",     "undefined",
}};
static_assert(IsStrictlySorted(kTsKeywords));

constexpr std::array<std::string_view, 4> kTsExtraKeywords = {{
    "var",
    "void",
    "while",
    "yield",
}};
static_assert(IsStrictlySorted(kTsExtraKeywords));

constexpr std::array<std::string_view, 20> kTsTypes = {{
    "Array",  "BigInt", "Map",    "Number", "Object", "Promise", "Record",
    "RegExp", "Set",    "String", "Symbol", "any",    "bigint",  "boolean",
    "never",  "number", "object", "string", "symbol", "unknown",
}};
static_assert(IsStrictlySorted(kTsTypes));

constexpr std::array<std::string_view, 28> kGoKeywords = {{
    "break",  "case",   "chan",        "const",  "continue",  "default",
    "defer",  "else",   "fallthrough", "false",  "for",       "func",
    "go",     "goto",   "if",          "import", "interface", "iota",
    "map",    "nil",    "package",     "range",  "return",    "select",
    "struct", "switch", "true",        "type",
}};
static_assert(IsStrictlySorted(kGoKeywords));

constexpr std::array<std::string_view, 21> kGoTypes = {{
    "any",    "bool",    "byte",    "comparable", "complex128", "complex64",
    "error",  "float32", "float64", "int",        "int16",      "int32",
    "int64",  "int8",    "rune",    "string",     "uint",       "uint16",
    "uint32", "uint64",  "uint8",
}};
static_assert(IsStrictlySorted(kGoTypes));

constexpr std::array<std::string_view, 33> kShellKeywords = {{
    "break",  "case",    "continue", "declare", "do",     "done",   "elif",
    "else",   "esac",    "eval",     "exec",    "exit",   "export", "false",
    "fi",     "for",     "function", "if",      "in",     "local",  "readonly",
    "return", "select",  "set",      "shift",   "source", "then",   "trap",
    "true",   "typeset", "unset",    "until",   "while",
}};
static_assert(IsStrictlySorted(kShellKeywords));

constexpr std::array<std::string_view, 25> kShellBuiltins = {{
    "awk", "cargo",   "cat",  "cd", "cmake", "cp",    "curl", "echo", "find",
    "git", "grep",    "head", "ls", "make",  "mkdir", "mv",   "npm",  "printf",
    "pwd", "python3", "read", "rm", "sed",   "tail",  "test",
}};
static_assert(IsStrictlySorted(kShellBuiltins));

constexpr std::array<std::string_view, 70> kSqlKeywords = {{
    "all",       "alter",      "analyze",   "and",      "as",
    "asc",       "begin",      "between",   "by",       "cascade",
    "case",      "check",      "commit",    "conflict", "constraint",
    "create",    "cross",      "database",  "default",  "delete",
    "desc",      "distinct",   "do",        "drop",     "else",
    "end",       "exists",     "explain",   "false",    "foreign",
    "from",      "full",       "function",  "group",    "having",
    "if",        "ilike",      "in",        "index",    "inner",
    "insert",    "into",       "is",        "join",     "key",
    "left",      "like",       "limit",     "not",      "nothing",
    "null",      "offset",     "on",        "or",       "order",
    "outer",     "over",       "partition", "pragma",   "primary",
    "recursive", "references", "returning", "right",    "rollback",
    "schema",    "select",     "set",       "table",    "then",
}};
static_assert(IsStrictlySorted(kSqlKeywords));

constexpr std::array<std::string_view, 12> kSqlExtraKeywords = {{
    "transaction",
    "trigger",
    "true",
    "union",
    "unique",
    "update",
    "using",
    "values",
    "view",
    "when",
    "where",
    "with",
}};
static_assert(IsStrictlySorted(kSqlExtraKeywords));

constexpr std::array<std::string_view, 29> kSqlTypes = {{
    "array",     "bigint",      "bigserial", "blob",     "bool",    "boolean",
    "bytea",     "char",        "character", "date",     "decimal", "double",
    "float",     "int",         "integer",   "interval", "json",    "jsonb",
    "numeric",   "real",        "serial",    "smallint", "text",    "time",
    "timestamp", "timestamptz", "tinyint",   "uuid",     "varchar",
}};
static_assert(IsStrictlySorted(kSqlTypes));

constexpr std::array<std::string_view, 14> kCMakeFlowKeywords = {{
    "break",
    "continue",
    "else",
    "elseif",
    "endforeach",
    "endfunction",
    "endif",
    "endmacro",
    "endwhile",
    "foreach",
    "function",
    "if",
    "macro",
    "while",
}};
static_assert(IsStrictlySorted(kCMakeFlowKeywords));

constexpr std::array<std::string_view, 26> kCMakeOptionKeywords = {{
    "AND",         "COMMAND",
    "CONFIG",      "DEPENDS",
    "DESTINATION", "FALSE",
    "FILES",       "INTERFACE",
    "NOT",         "OFF",
    "ON",          "OR",
    "OUTPUT",      "PRIVATE",
    "PROPERTIES",  "PUBLIC",
    "REQUIRED",    "SHARED",
    "STATIC",      "STREQUAL",
    "TARGET",      "TARGETS",
    "TRUE",        "VERSION",
    "WORKING_DIR", "WORKING_DIRECTORY",
}};
static_assert(IsStrictlySorted(kCMakeOptionKeywords));

constexpr std::array<std::string_view, 16> kMakefileDirectives = {{
    ".DEFAULT_GOAL",
    ".PHONY",
    ".SUFFIXES",
    "define",
    "else",
    "endef",
    "endif",
    "export",
    "ifdef",
    "ifeq",
    "ifndef",
    "ifneq",
    "include",
    "override",
    "unexport",
    "vpath",
}};
static_assert(IsStrictlySorted(kMakefileDirectives));

// ---- Common Scanners ------------------------------------------------------

std::size_t ScanNumber(std::string_view line, std::size_t i,
                       bool allow_single_quote_sep) noexcept {
  std::size_t e = i;
  if (line[e] == '0' && e + 1 < line.size()) {
    const char next = line[e + 1];
    if (next == 'x' || next == 'X') {
      e += 2;
      while (e < line.size() && (IsAsciiHex(line[e]) || line[e] == '_' ||
                                 (allow_single_quote_sep && line[e] == '\''))) {
        ++e;
      }
      while (e < line.size() && IsAsciiAlpha(line[e])) ++e;
      return e;
    }
    if (next == 'b' || next == 'B' || next == 'o' || next == 'O') {
      e += 2;
      while (e < line.size() && (IsAsciiAlnum(line[e]) || line[e] == '_' ||
                                 (allow_single_quote_sep && line[e] == '\''))) {
        ++e;
      }
      return e;
    }
  }
  while (e < line.size() && (IsAsciiDigit(line[e]) || line[e] == '_' ||
                             (allow_single_quote_sep && line[e] == '\''))) {
    ++e;
  }
  if (e + 1 < line.size() && line[e] == '.' && IsAsciiDigit(line[e + 1])) {
    ++e;
    while (e < line.size() && (IsAsciiDigit(line[e]) || line[e] == '_' ||
                               (allow_single_quote_sep && line[e] == '\''))) {
      ++e;
    }
  }
  if (e < line.size() && (line[e] == 'e' || line[e] == 'E')) {
    std::size_t p = e + 1;
    if (p < line.size() && (line[p] == '+' || line[p] == '-')) ++p;
    if (p < line.size() && IsAsciiDigit(line[p])) {
      e = p;
      while (e < line.size() && (IsAsciiDigit(line[e]) || line[e] == '_')) ++e;
    }
  }
  while (e < line.size() && (IsAsciiAlnum(line[e]) || line[e] == '_')) ++e;
  return e;
}

std::size_t ScanQuotedString(std::string_view line, std::size_t i, char quote,
                             bool allow_escape = true) noexcept {
  std::size_t e = i + 1;
  while (e < line.size()) {
    if (allow_escape && line[e] == '\\' && e + 1 < line.size()) {
      e += 2;
    } else if (line[e] == quote) {
      return e + 1;
    } else {
      ++e;
    }
  }
  return e;
}

std::size_t ScanBlockCommentContinuation(std::string_view line, std::size_t i,
                                         bool nested,
                                         SyntaxLineState& state) noexcept {
  while (i < line.size()) {
    if (nested && line[i] == '/' && i + 1 < line.size() && line[i + 1] == '*') {
      if (state.depth < 255U) ++state.depth;
      i += 2;
    } else if (line[i] == '*' && i + 1 < line.size() && line[i + 1] == '/') {
      i += 2;
      if (nested && state.depth > 1U) {
        --state.depth;
      } else {
        state.mode = SyntaxLineState::Mode::kNormal;
        state.depth = 0;
        return i;
      }
    } else {
      ++i;
    }
  }
  return i;
}

std::size_t ScanTripleQuoteContinuation(std::string_view line, std::size_t i,
                                        char q,
                                        SyntaxLineState& state) noexcept {
  while (i < line.size()) {
    if (line[i] == '\\' && i + 1 < line.size()) {
      i += 2;
    } else if (line[i] == q && i + 2 < line.size() && line[i + 1] == q &&
               line[i + 2] == q) {
      state.mode = SyntaxLineState::Mode::kNormal;
      return i + 3;
    } else {
      ++i;
    }
  }
  return i;
}

std::size_t ScanBacktickContinuation(std::string_view line, std::size_t i,
                                     bool allow_escape,
                                     SyntaxLineState& state) noexcept {
  while (i < line.size()) {
    if (allow_escape && line[i] == '\\' && i + 1 < line.size()) {
      i += 2;
    } else if (line[i] == '`') {
      state.mode = SyntaxLineState::Mode::kNormal;
      return i + 1;
    } else {
      ++i;
    }
  }
  return i;
}

std::size_t ScanRustRawStringContinuation(std::string_view line, std::size_t i,
                                          SyntaxLineState& state) noexcept {
  while (i < line.size()) {
    if (line[i] == '"') {
      std::size_t h = 0;
      while (h < state.depth && i + 1 + h < line.size() &&
             line[i + 1 + h] == '#') {
        ++h;
      }
      if (h == state.depth) {
        state.mode = SyntaxLineState::Mode::kNormal;
        state.depth = 0;
        return i + 1 + h;
      }
    }
    ++i;
  }
  return i;
}

bool IsOperatorChar(char c) noexcept {
  switch (c) {
    case '+':
    case '-':
    case '*':
    case '/':
    case '%':
    case '=':
    case '!':
    case '<':
    case '>':
    case '&':
    case '|':
    case '^':
    case '~':
    case '?':
      return true;
    default:
      return false;
  }
}

bool IsPunctChar(char c) noexcept {
  switch (c) {
    case '(':
    case ')':
    case '{':
    case '}':
    case '[':
    case ']':
    case ';':
    case ',':
    case '.':
    case ':':
      return true;
    default:
      return false;
  }
}

// ---- Language-Specific Scanners -------------------------------------------

void TokenizeDiff(std::string_view line, std::vector<SyntaxSpan>& out) {
  if (line.empty()) return;
  if (line.starts_with("diff ") || line.starts_with("index ") ||
      line.starts_with("--- ") || line.starts_with("+++ ") ||
      line.starts_with("@@")) {
    EmitSpan(out, 0, line.size(), SyntaxTokenKind::kDiffHeader);
  } else if (line[0] == '+') {
    EmitSpan(out, 0, line.size(), SyntaxTokenKind::kDiffAdded);
  } else if (line[0] == '-') {
    EmitSpan(out, 0, line.size(), SyntaxTokenKind::kDiffRemoved);
  } else {
    EmitSpan(out, 0, line.size(), SyntaxTokenKind::kPlain);
  }
}

void TokenizeJson(std::string_view line, SyntaxLineState& state,
                  std::vector<SyntaxSpan>& out) {
  std::size_t i = 0;
  if (state.mode == SyntaxLineState::Mode::kBlockComment) {
    const std::size_t e = ScanBlockCommentContinuation(line, 0, false, state);
    EmitSpan(out, 0, e, SyntaxTokenKind::kComment);
    i = e;
  }
  while (i < line.size()) {
    const char c = line[i];
    if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') {
      EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
      break;
    } else if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') {
      state.mode = SyntaxLineState::Mode::kBlockComment;
      const std::size_t e =
          ScanBlockCommentContinuation(line, i + 2, false, state);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kComment);
      i = e;
    } else if (c == '"') {
      const std::size_t e = ScanQuotedString(line, i, '"', true);
      std::size_t peek = e;
      while (peek < line.size() && (line[peek] == ' ' || line[peek] == '\t')) {
        ++peek;
      }
      const SyntaxTokenKind kind = (peek < line.size() && line[peek] == ':')
                                       ? SyntaxTokenKind::kVariable
                                       : SyntaxTokenKind::kString;
      EmitSpan(out, i, e - i, kind);
      i = e;
    } else if (IsAsciiDigit(c) ||
               (c == '-' && i + 1 < line.size() && IsAsciiDigit(line[i + 1]))) {
      const std::size_t start = i;
      if (c == '-') ++i;
      const std::size_t e = ScanNumber(line, i, false);
      EmitSpan(out, start, e - start, SyntaxTokenKind::kNumber);
      i = e;
    } else if (IsAsciiAlpha(c)) {
      std::size_t e = i + 1;
      while (e < line.size() && IsAsciiAlpha(line[e])) ++e;
      const auto w = line.substr(i, e - i);
      const bool kw = (w == "true" || w == "false" || w == "null");
      EmitSpan(out, i, e - i,
               kw ? SyntaxTokenKind::kKeyword : SyntaxTokenKind::kPlain);
      i = e;
    } else if (IsPunctChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
}

void TokenizeYamlValue(std::string_view line, std::size_t start,
                       std::vector<SyntaxSpan>& out) {
  std::size_t i = start;
  while (i < line.size()) {
    const char c = line[i];
    if (c == '#' && (i == 0 || line[i - 1] == ' ' || line[i - 1] == '\t')) {
      EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
      break;
    } else if (c == '"' || c == '\'') {
      const std::size_t e = ScanQuotedString(line, i, c, c == '"');
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
    } else if ((c == '&' || c == '*' || c == '!') && i + 1 < line.size() &&
               !pike::IsAsciiSpace(line[i + 1])) {
      std::size_t e = i + 1;
      while (e < line.size() && !pike::IsAsciiSpace(line[e]) &&
             line[e] != ',' && line[e] != ']' && line[e] != '}') {
        ++e;
      }
      EmitSpan(out, i, e - i, SyntaxTokenKind::kType);
      i = e;
    } else if (IsAsciiDigit(c) ||
               (c == '-' && i + 1 < line.size() && IsAsciiDigit(line[i + 1]))) {
      const std::size_t s = i;
      if (c == '-') ++i;
      const std::size_t e = ScanNumber(line, i, false);
      EmitSpan(out, s, e - s, SyntaxTokenKind::kNumber);
      i = e;
    } else if (IsPunctChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
    } else if (IsIdentStart(c) || c == '~') {
      std::size_t e = i + 1;
      while (e < line.size() &&
             (IsIdentChar(line[e]) || line[e] == '-' || line[e] == '.')) {
        ++e;
      }
      const auto w = line.substr(i, e - i);
      const bool kw = (w == "true" || w == "false" || w == "null" || w == "~" ||
                       w == "yes" || w == "no" || w == "on" || w == "off");
      EmitSpan(out, i, e - i,
               kw ? SyntaxTokenKind::kKeyword : SyntaxTokenKind::kString);
      i = e;
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
}

void TokenizeYaml(std::string_view line, std::vector<SyntaxSpan>& out) {
  std::size_t i = 0;
  while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
  if (i > 0) EmitSpan(out, 0, i, SyntaxTokenKind::kPlain);
  if (i >= line.size()) return;
  if (line[i] == '#') {
    EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
    return;
  }
  const std::string_view rem = line.substr(i);
  if (rem == "---" || rem == "..." || rem.starts_with("--- ") ||
      rem.starts_with("... ")) {
    EmitSpan(out, i, 3, SyntaxTokenKind::kKeyword);
    TokenizeYamlValue(line, i + 3, out);
    return;
  }
  if (line[i] == '-' && (i + 1 == line.size() || line[i + 1] == ' ')) {
    EmitSpan(out, i, 1, SyntaxTokenKind::kPunctuation);
    ++i;
    while (i < line.size() && line[i] == ' ') {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
  // Check for `key:` mapping at start of item.
  if (i < line.size() && line[i] != '"' && line[i] != '\'' && line[i] != '{' &&
      line[i] != '[') {
    const std::size_t colon = line.find(':', i);
    if (colon != std::string_view::npos &&
        (colon + 1 == line.size() || line[colon + 1] == ' ' ||
         line[colon + 1] == '\t')) {
      const std::string_view key = line.substr(i, colon - i);
      if (!key.empty() && key.find('#') == std::string_view::npos) {
        EmitSpan(out, i, colon - i, SyntaxTokenKind::kVariable);
        EmitSpan(out, colon, 1, SyntaxTokenKind::kPunctuation);
        TokenizeYamlValue(line, colon + 1, out);
        return;
      }
    }
  }
  TokenizeYamlValue(line, i, out);
}

void ScanTomlTableHeader(std::string_view line, std::size_t& i,
                         std::vector<SyntaxSpan>& out) {
  if (i >= line.size() || line[i] != '[') return;
  while (i < line.size() && line[i] == '[') {
    EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
  }
  const std::size_t close = line.find(']', i);
  if (close == std::string_view::npos) return;
  EmitSpan(out, i, close - i, SyntaxTokenKind::kType);
  i = close;
  while (i < line.size() && line[i] == ']') {
    EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
  }
}

std::size_t ScanTomlNumberOrDate(std::string_view line,
                                 std::size_t i) noexcept {
  if (line[i] == '-' || line[i] == '+') ++i;
  std::size_t e = ScanNumber(line, i, false);
  while (e < line.size() &&
         (line[e] == '-' || line[e] == ':' || line[e] == 'T' ||
          line[e] == 'Z' || IsAsciiDigit(line[e]))) {
    ++e;
  }
  return e;
}

SyntaxTokenKind ClassifyTomlWord(std::string_view w, bool seen_eq) noexcept {
  if (!seen_eq) return SyntaxTokenKind::kVariable;
  if (w == "true" || w == "false") return SyntaxTokenKind::kKeyword;
  if (w == "inf" || w == "nan") return SyntaxTokenKind::kNumber;
  return SyntaxTokenKind::kPlain;
}

void TokenizeToml(std::string_view line, SyntaxLineState& state,
                  std::vector<SyntaxSpan>& out) {
  std::size_t i = 0;
  if (state.mode == SyntaxLineState::Mode::kTripleDoubleString ||
      state.mode == SyntaxLineState::Mode::kTripleSingleString) {
    const char q =
        state.mode == SyntaxLineState::Mode::kTripleDoubleString ? '"' : '\'';
    i = ScanTripleQuoteContinuation(line, 0, q, state);
    EmitSpan(out, 0, i, SyntaxTokenKind::kString);
  }
  while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
    EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
  }
  if (i >= line.size()) return;
  if (line[i] == '#') {
    EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
    return;
  }
  if (i == 0 || (out.size() == 1 && out[0].kind == SyntaxTokenKind::kPlain)) {
    ScanTomlTableHeader(line, i, out);
  }
  bool seen_eq = false;
  while (i < line.size()) {
    const char c = line[i];
    if (c == '#') {
      EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
      break;
    } else if ((c == '"' || c == '\'') && i + 2 < line.size() &&
               line[i + 1] == c && line[i + 2] == c) {
      state.mode = c == '"' ? SyntaxLineState::Mode::kTripleDoubleString
                            : SyntaxLineState::Mode::kTripleSingleString;
      const std::size_t e = ScanTripleQuoteContinuation(line, i + 3, c, state);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
    } else if (c == '"' || c == '\'') {
      const std::size_t e = ScanQuotedString(line, i, c, c == '"');
      EmitSpan(out, i, e - i,
               seen_eq ? SyntaxTokenKind::kString : SyntaxTokenKind::kVariable);
      i = e;
    } else if (c == '=') {
      seen_eq = true;
      EmitSpan(out, i++, 1, SyntaxTokenKind::kOperator);
    } else if (seen_eq && (IsAsciiDigit(c) ||
                           ((c == '-' || c == '+') && i + 1 < line.size() &&
                            IsAsciiDigit(line[i + 1])))) {
      const std::size_t e = ScanTomlNumberOrDate(line, i);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kNumber);
      i = e;
    } else if (IsIdentStart(c) || (!seen_eq && IsAsciiDigit(c))) {
      std::size_t e = i + 1;
      while (e < line.size() && (IsIdentChar(line[e]) || line[e] == '-')) ++e;
      EmitSpan(out, i, e - i, ClassifyTomlWord(line.substr(i, e - i), seen_eq));
      i = e;
    } else if (IsPunctChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
}

void ScanHtmlTag(std::string_view line, std::size_t& i,
                 std::vector<SyntaxSpan>& out) {
  std::size_t p = i + 1;
  if (p < line.size() && (line[p] == '/' || line[p] == '!' || line[p] == '?')) {
    ++p;
  }
  EmitSpan(out, i, p - i, SyntaxTokenKind::kPunctuation);
  i = p;
  std::size_t te = i;
  while (te < line.size() &&
         (IsIdentChar(line[te]) || line[te] == '-' || line[te] == ':')) {
    ++te;
  }
  if (te > i) {
    EmitSpan(out, i, te - i, SyntaxTokenKind::kKeyword);
    i = te;
  }
  while (i < line.size()) {
    if (line[i] == '>') {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
      return;
    }
    if ((line[i] == '/' || line[i] == '?') && i + 1 < line.size() &&
        line[i + 1] == '>') {
      EmitSpan(out, i, 2, SyntaxTokenKind::kPunctuation);
      i += 2;
      return;
    }
    if (line[i] == '"' || line[i] == '\'') {
      const std::size_t e = ScanQuotedString(line, i, line[i], false);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
    } else if (line[i] == '=') {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kOperator);
    } else if (IsIdentStart(line[i]) || line[i] == '@' || line[i] == ':') {
      std::size_t ae = i + 1;
      while (ae < line.size() &&
             (IsIdentChar(line[ae]) || line[ae] == '-' || line[ae] == ':')) {
        ++ae;
      }
      EmitSpan(out, i, ae - i, SyntaxTokenKind::kVariable);
      i = ae;
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
}

void TokenizeHtml(std::string_view line, SyntaxLineState& state,
                  std::vector<SyntaxSpan>& out) {
  std::size_t i = 0;
  if (state.mode == SyntaxLineState::Mode::kHtmlComment) {
    const std::size_t end = line.find("-->");
    if (end == std::string_view::npos) {
      EmitSpan(out, 0, line.size(), SyntaxTokenKind::kComment);
      return;
    }
    state.mode = SyntaxLineState::Mode::kNormal;
    EmitSpan(out, 0, end + 3, SyntaxTokenKind::kComment);
    i = end + 3;
  }
  while (i < line.size()) {
    if (line.substr(i).starts_with("<!--")) {
      const std::size_t end = line.find("-->", i + 4);
      if (end == std::string_view::npos) {
        state.mode = SyntaxLineState::Mode::kHtmlComment;
        EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
        return;
      }
      EmitSpan(out, i, (end + 3) - i, SyntaxTokenKind::kComment);
      i = end + 3;
    } else if (line[i] == '<') {
      ScanHtmlTag(line, i, out);
    } else if (line[i] == '&') {
      const std::size_t semi = line.find(';', i + 1);
      if (semi != std::string_view::npos && semi - i <= 12U) {
        EmitSpan(out, i, semi - i + 1, SyntaxTokenKind::kNumber);
        i = semi + 1;
      } else {
        EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
      }
    } else {
      std::size_t e = i + 1;
      while (e < line.size() && line[e] != '<' && line[e] != '&') ++e;
      EmitSpan(out, i, e - i, SyntaxTokenKind::kPlain);
      i = e;
    }
  }
}

void TokenizeCss(std::string_view line, SyntaxLineState& state,
                 std::vector<SyntaxSpan>& out) {
  std::size_t i = 0;
  if (state.mode == SyntaxLineState::Mode::kBlockComment) {
    const std::size_t e = ScanBlockCommentContinuation(line, 0, false, state);
    EmitSpan(out, 0, e, SyntaxTokenKind::kComment);
    i = e;
  }
  while (i < line.size()) {
    const char c = line[i];
    if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') {
      state.mode = SyntaxLineState::Mode::kBlockComment;
      const std::size_t e =
          ScanBlockCommentContinuation(line, i + 2, false, state);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kComment);
      i = e;
    } else if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') {
      EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
      break;
    } else if (c == '"' || c == '\'') {
      const std::size_t e = ScanQuotedString(line, i, c, true);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
    } else if (c == '@' && i + 1 < line.size() && IsAsciiAlpha(line[i + 1])) {
      std::size_t e = i + 2;
      while (e < line.size() && (IsIdentChar(line[e]) || line[e] == '-')) ++e;
      EmitSpan(out, i, e - i, SyntaxTokenKind::kKeyword);
      i = e;
    } else if (c == '#' && i + 1 < line.size() && IsAsciiAlnum(line[i + 1])) {
      std::size_t e = i + 1;
      bool all_hex = true;
      while (e < line.size() && (IsIdentChar(line[e]) || line[e] == '-')) {
        if (!IsAsciiHex(line[e])) all_hex = false;
        ++e;
      }
      const std::size_t len = e - i - 1;
      const bool is_color =
          all_hex && (len == 3U || len == 4U || len == 6U || len == 8U);
      EmitSpan(out, i, e - i,
               is_color ? SyntaxTokenKind::kNumber : SyntaxTokenKind::kType);
      i = e;
    } else if (IsAsciiDigit(c)) {
      std::size_t e = ScanNumber(line, i, false);
      if (e < line.size() && line[e] == '%') ++e;
      EmitSpan(out, i, e - i, SyntaxTokenKind::kNumber);
      i = e;
    } else if (IsIdentStart(c) || c == '-') {
      std::size_t e = i + 1;
      while (e < line.size() && (IsIdentChar(line[e]) || line[e] == '-')) ++e;
      SyntaxTokenKind kind = SyntaxTokenKind::kType;
      if (e < line.size() && line[e] == '(') {
        kind = SyntaxTokenKind::kFunction;
      } else if ((e < line.size() && line[e] == ':') ||
                 line.substr(i, e - i).starts_with("--")) {
        kind = SyntaxTokenKind::kVariable;
      }
      EmitSpan(out, i, e - i, kind);
      i = e;
    } else if (IsPunctChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
    } else if (IsOperatorChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kOperator);
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
}

std::size_t ScanShellVar(std::string_view line, std::size_t i) noexcept {
  std::size_t e = i + 1;
  if (e < line.size() && line[e] == '{') {
    const std::size_t close = line.find('}', e + 1);
    return close == std::string_view::npos ? line.size() : close + 1;
  }
  if (e < line.size() && (line[e] == '?' || line[e] == '@' || line[e] == '#' ||
                          line[e] == '$' || line[e] == '*' || line[e] == '!')) {
    return e + 1;
  }
  while (e < line.size() && IsIdentChar(line[e])) ++e;
  return e;
}

void ScanShellDoubleQuoted(std::string_view line, std::size_t& i,
                           std::vector<SyntaxSpan>& out) {
  EmitSpan(out, i++, 1, SyntaxTokenKind::kString);
  while (i < line.size()) {
    if (line[i] == '\\' && i + 1 < line.size()) {
      EmitSpan(out, i, 2, SyntaxTokenKind::kString);
      i += 2;
    } else if (line[i] == '"') {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kString);
      return;
    } else if (line[i] == '$' && i + 1 < line.size() &&
               (line[i + 1] == '{' || IsIdentStart(line[i + 1]) ||
                IsAsciiDigit(line[i + 1]))) {
      const std::size_t ve = ScanShellVar(line, i);
      EmitSpan(out, i, ve - i, SyntaxTokenKind::kVariable);
      i = ve;
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kString);
    }
  }
}

void TokenizeShell(std::string_view line, std::vector<SyntaxSpan>& out) {
  std::size_t i = 0;
  bool at_command_pos = true;
  while (i < line.size()) {
    const char c = line[i];
    if (c == ' ' || c == '\t' || c == '\r') {
      std::size_t e = i + 1;
      while (e < line.size() &&
             (line[e] == ' ' || line[e] == '\t' || line[e] == '\r')) {
        ++e;
      }
      EmitSpan(out, i, e - i, SyntaxTokenKind::kPlain);
      i = e;
    } else if (c == '#' && (i == 0 || line[i - 1] == ' ' ||
                            line[i - 1] == '\t' || line[i - 1] == ';')) {
      EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
      break;
    } else if (c == '\'') {
      const std::size_t e = ScanQuotedString(line, i, '\'', false);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
      at_command_pos = false;
    } else if (c == '"') {
      ScanShellDoubleQuoted(line, i, out);
      at_command_pos = false;
    } else if (c == '$') {
      const std::size_t e = ScanShellVar(line, i);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kVariable);
      i = e;
      at_command_pos = false;
    } else if (c == '|' || c == '&' || c == '<' || c == '>' || c == '=') {
      std::size_t e = i + 1;
      while (e < line.size() &&
             (line[e] == '|' || line[e] == '&' || line[e] == '<' ||
              line[e] == '>' || line[e] == '=')) {
        ++e;
      }
      EmitSpan(out, i, e - i, SyntaxTokenKind::kOperator);
      if (c == '|' || c == '&') at_command_pos = true;
      i = e;
    } else if (c == ';' || c == '(' || c == ')' || c == '{' || c == '}' ||
               c == '[' || c == ']') {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
      if (c == ';') at_command_pos = true;
    } else if (IsAsciiDigit(c) && (i == 0 || !IsIdentChar(line[i - 1]))) {
      const std::size_t e = ScanNumber(line, i, false);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kNumber);
      i = e;
      at_command_pos = false;
    } else if (IsIdentStart(c)) {
      std::size_t e = i + 1;
      while (e < line.size() && (IsIdentChar(line[e]) || line[e] == '-')) ++e;
      const auto w = line.substr(i, e - i);
      SyntaxTokenKind kind = SyntaxTokenKind::kPlain;
      if (e < line.size() && line[e] == '=') {
        kind = SyntaxTokenKind::kVariable;
      } else if (HasWord(kShellKeywords, w)) {
        kind = SyntaxTokenKind::kKeyword;
      } else if ((at_command_pos && HasWord(kShellBuiltins, w)) ||
                 (e < line.size() && line[e] == '(')) {
        kind = SyntaxTokenKind::kFunction;
      }
      EmitSpan(out, i, e - i, kind);
      at_command_pos = (w == "then" || w == "do" || w == "else" || w == "elif");
      i = e;
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
      at_command_pos = false;
    }
  }
}

void TokenizeSql(std::string_view line, SyntaxLineState& state,
                 std::vector<SyntaxSpan>& out) {
  std::size_t i = 0;
  if (state.mode == SyntaxLineState::Mode::kBlockComment) {
    const std::size_t e = ScanBlockCommentContinuation(line, 0, false, state);
    EmitSpan(out, 0, e, SyntaxTokenKind::kComment);
    i = e;
  }
  while (i < line.size()) {
    const char c = line[i];
    if (c == '-' && i + 1 < line.size() && line[i + 1] == '-') {
      EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
      break;
    } else if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') {
      state.mode = SyntaxLineState::Mode::kBlockComment;
      const std::size_t e =
          ScanBlockCommentContinuation(line, i + 2, false, state);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kComment);
      i = e;
    } else if (c == '\'') {
      std::size_t e = i + 1;
      while (e < line.size()) {
        if (line[e] == '\'' && e + 1 < line.size() && line[e + 1] == '\'') {
          e += 2;
        } else if (line[e++] == '\'') {
          break;
        }
      }
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
    } else if (c == '"' || c == '`') {
      const std::size_t e = ScanQuotedString(line, i, c, false);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kVariable);
      i = e;
    } else if (IsAsciiDigit(c)) {
      const std::size_t e = ScanNumber(line, i, false);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kNumber);
      i = e;
    } else if (IsIdentStart(c)) {
      std::size_t e = i + 1;
      while (e < line.size() && IsIdentChar(line[e])) ++e;
      const auto w = line.substr(i, e - i);
      SyntaxTokenKind kind = SyntaxTokenKind::kVariable;
      if (HasWordInsensitive(kSqlKeywords, w) ||
          HasWordInsensitive(kSqlExtraKeywords, w)) {
        kind = SyntaxTokenKind::kKeyword;
      } else if (HasWordInsensitive(kSqlTypes, w)) {
        kind = SyntaxTokenKind::kType;
      } else if (e < line.size() && line[e] == '(') {
        kind = SyntaxTokenKind::kFunction;
      }
      EmitSpan(out, i, e - i, kind);
      i = e;
    } else if (IsOperatorChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kOperator);
    } else if (IsPunctChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
}

void TokenizeCMake(std::string_view line, std::vector<SyntaxSpan>& out) {
  std::size_t i = 0;
  while (i < line.size()) {
    const char c = line[i];
    if (c == '#') {
      EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
      break;
    } else if (c == '"') {
      const std::size_t e = ScanQuotedString(line, i, '"', true);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
    } else if (c == '$' && i + 1 < line.size() &&
               (line[i + 1] == '{' || line[i + 1] == '<' ||
                IsIdentStart(line[i + 1]))) {
      const char open = line[i + 1];
      std::size_t e = i + 2;
      if (open == '{' || open == '<') {
        const char close = open == '{' ? '}' : '>';
        const std::size_t pos = line.find(close, e);
        e = pos == std::string_view::npos ? line.size() : pos + 1;
      } else {
        while (e < line.size() && IsIdentChar(line[e])) ++e;
        if (e < line.size() && line[e] == '{') {
          const std::size_t pos = line.find('}', e + 1);
          e = pos == std::string_view::npos ? line.size() : pos + 1;
        }
      }
      EmitSpan(out, i, e - i, SyntaxTokenKind::kVariable);
      i = e;
    } else if (IsAsciiDigit(c) && (i == 0 || !IsIdentChar(line[i - 1]))) {
      const std::size_t e = ScanNumber(line, i, false);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kNumber);
      i = e;
    } else if (IsIdentStart(c)) {
      std::size_t e = i + 1;
      while (e < line.size() && IsIdentChar(line[e])) ++e;
      const auto w = line.substr(i, e - i);
      SyntaxTokenKind kind = SyntaxTokenKind::kPlain;
      if (e < line.size() && line[e] == '(') {
        kind = HasWordInsensitive(kCMakeFlowKeywords, w)
                   ? SyntaxTokenKind::kKeyword
                   : SyntaxTokenKind::kFunction;
      } else if (HasWord(kCMakeOptionKeywords, w)) {
        kind = SyntaxTokenKind::kKeyword;
      }
      EmitSpan(out, i, e - i, kind);
      i = e;
    } else if (IsPunctChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
}

void TokenizeMakefile(std::string_view line, std::vector<SyntaxSpan>& out) {
  std::size_t i = 0;
  // Check top-level target (`foo:`) or assignment (`VAR := ...`).
  if (!line.empty() && line[0] != '\t' && line[0] != '#') {
    std::size_t ws = 0;
    while (ws < line.size() && line[ws] == ' ') ++ws;
    std::size_t word_end = ws;
    while (word_end < line.size() &&
           (IsIdentChar(line[word_end]) || line[word_end] == '.' ||
            line[word_end] == '-' || line[word_end] == '/')) {
      ++word_end;
    }
    const auto first_word = line.substr(ws, word_end - ws);
    if (!first_word.empty() && !HasWord(kMakefileDirectives, first_word)) {
      std::size_t after = word_end;
      while (after < line.size() && (line[after] == ' ' || line[after] == '\t'))
        ++after;
      if (after < line.size() &&
          (line[after] == '=' ||
           ((line[after] == ':' || line[after] == '?' || line[after] == '+') &&
            after + 1 < line.size() && line[after + 1] == '='))) {
        EmitSpan(out, 0, ws, SyntaxTokenKind::kPlain);
        EmitSpan(out, ws, word_end - ws, SyntaxTokenKind::kVariable);
        EmitSpan(out, word_end, after - word_end, SyntaxTokenKind::kPlain);
        const std::size_t op_len = line[after] == '=' ? 1U : 2U;
        EmitSpan(out, after, op_len, SyntaxTokenKind::kOperator);
        i = after + op_len;
      } else if (after < line.size() && line[after] == ':') {
        EmitSpan(out, 0, ws, SyntaxTokenKind::kPlain);
        EmitSpan(out, ws, word_end - ws, SyntaxTokenKind::kFunction);
        EmitSpan(out, word_end, after - word_end, SyntaxTokenKind::kPlain);
        EmitSpan(out, after, 1, SyntaxTokenKind::kPunctuation);
        i = after + 1;
      }
    }
  }
  while (i < line.size()) {
    const char c = line[i];
    if (c == '#') {
      EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
      break;
    } else if (c == '$' && i + 1 < line.size()) {
      std::size_t e = i + 2;
      if (line[i + 1] == '(' || line[i + 1] == '{') {
        const char close = line[i + 1] == '(' ? ')' : '}';
        const std::size_t pos = line.find(close, e);
        e = pos == std::string_view::npos ? line.size() : pos + 1;
      }
      EmitSpan(out, i, e - i, SyntaxTokenKind::kVariable);
      i = e;
    } else if (c == '"' || c == '\'') {
      const std::size_t e = ScanQuotedString(line, i, c, c == '"');
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
    } else if (IsIdentStart(c) || c == '.') {
      std::size_t e = i + 1;
      while (e < line.size() && (IsIdentChar(line[e]) || line[e] == '_')) ++e;
      const auto w = line.substr(i, e - i);
      EmitSpan(out, i, e - i,
               HasWord(kMakefileDirectives, w) ? SyntaxTokenKind::kKeyword
                                               : SyntaxTokenKind::kPlain);
      i = e;
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
}

SyntaxTokenKind ClassifyCodeIdentifier(SyntaxLanguage lang, std::string_view w,
                                       std::string_view line,
                                       std::size_t end_pos) noexcept {
  if (w == "self" || w == "this" || w == "cls") {
    return SyntaxTokenKind::kVariable;
  }
  switch (lang) {
    case SyntaxLanguage::kCpp:
      if (HasWord(kCppKeywords, w) || HasWord(kCppExtraKeywords, w)) {
        return SyntaxTokenKind::kKeyword;
      }
      if (HasWord(kCppTypes, w)) return SyntaxTokenKind::kType;
      break;
    case SyntaxLanguage::kRust:
      if (HasWord(kRustKeywords, w)) return SyntaxTokenKind::kKeyword;
      if (HasWord(kRustTypes, w)) return SyntaxTokenKind::kType;
      if (end_pos < line.size() && line[end_pos] == '!') {
        return SyntaxTokenKind::kFunction;
      }
      break;
    case SyntaxLanguage::kPython:
      if (HasWord(kPythonKeywords, w)) return SyntaxTokenKind::kKeyword;
      if (HasWord(kPythonTypes, w) || HasWord(kPythonExtraTypes, w)) {
        return SyntaxTokenKind::kType;
      }
      break;
    case SyntaxLanguage::kTypeScript:
      if (HasWord(kTsKeywords, w) || HasWord(kTsExtraKeywords, w)) {
        return SyntaxTokenKind::kKeyword;
      }
      if (HasWord(kTsTypes, w)) return SyntaxTokenKind::kType;
      break;
    case SyntaxLanguage::kGo:
      if (HasWord(kGoKeywords, w) || w == "var") {
        return SyntaxTokenKind::kKeyword;
      }
      if (HasWord(kGoTypes, w) || w == "uintptr") return SyntaxTokenKind::kType;
      break;
    default:
      break;
  }
  if (end_pos < line.size() && line[end_pos] == '(') {
    return SyntaxTokenKind::kFunction;
  }
  if (IsPascalCaseType(w)) return SyntaxTokenKind::kType;
  return SyntaxTokenKind::kVariable;
}

std::size_t ResumeCodeMultilineState(std::string_view line, SyntaxLanguage lang,
                                     SyntaxLineState& state,
                                     std::vector<SyntaxSpan>& out) {
  switch (state.mode) {
    case SyntaxLineState::Mode::kBlockComment: {
      const std::size_t e = ScanBlockCommentContinuation(
          line, 0, lang == SyntaxLanguage::kRust, state);
      EmitSpan(out, 0, e, SyntaxTokenKind::kComment);
      return e;
    }
    case SyntaxLineState::Mode::kTripleDoubleString: {
      const std::size_t e = ScanTripleQuoteContinuation(line, 0, '"', state);
      EmitSpan(out, 0, e, SyntaxTokenKind::kString);
      return e;
    }
    case SyntaxLineState::Mode::kTripleSingleString: {
      const std::size_t e = ScanTripleQuoteContinuation(line, 0, '\'', state);
      EmitSpan(out, 0, e, SyntaxTokenKind::kString);
      return e;
    }
    case SyntaxLineState::Mode::kTemplateString: {
      const std::size_t e = ScanBacktickContinuation(line, 0, true, state);
      EmitSpan(out, 0, e, SyntaxTokenKind::kString);
      return e;
    }
    case SyntaxLineState::Mode::kRawBacktickString: {
      const std::size_t e = ScanBacktickContinuation(line, 0, false, state);
      EmitSpan(out, 0, e, SyntaxTokenKind::kString);
      return e;
    }
    case SyntaxLineState::Mode::kRustRawString: {
      const std::size_t e = ScanRustRawStringContinuation(line, 0, state);
      EmitSpan(out, 0, e, SyntaxTokenKind::kString);
      return e;
    }
    default:
      return 0;
  }
}

bool TryScanCppPreprocessor(std::string_view line, std::size_t& i,
                            std::vector<SyntaxSpan>& out) {
  // Leading `#directive` (only whitespace before `#`).
  for (std::size_t k = 0; k < i; ++k) {
    if (line[k] != ' ' && line[k] != '\t') return false;
  }
  std::size_t e = i + 1;
  while (e < line.size() && (line[e] == ' ' || line[e] == '\t')) ++e;
  const std::size_t name_start = e;
  while (e < line.size() && IsAsciiAlpha(line[e])) ++e;
  const auto directive = line.substr(name_start, e - name_start);
  EmitSpan(out, i, e - i, SyntaxTokenKind::kKeyword);
  i = e;
  if (directive == "include") {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
    if (i < line.size() && line[i] == '<') {
      const std::size_t close = line.find('>', i + 1);
      const std::size_t end =
          close == std::string_view::npos ? line.size() : close + 1;
      EmitSpan(out, i, end - i, SyntaxTokenKind::kString);
      i = end;
    }
  }
  return true;
}

bool TryScanRustRawString(std::string_view line, std::size_t& i,
                          SyntaxLineState& state,
                          std::vector<SyntaxSpan>& out) {
  if (line[i] != 'r') return false;
  std::size_t p = i + 1;
  std::uint8_t hashes = 0;
  while (p < line.size() && line[p] == '#' && hashes < 32U) {
    ++p;
    ++hashes;
  }
  if (p >= line.size() || line[p] != '"') return false;
  state.mode = SyntaxLineState::Mode::kRustRawString;
  state.depth = hashes;
  const std::size_t e = ScanRustRawStringContinuation(line, p + 1, state);
  EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
  i = e;
  return true;
}

bool TryScanPythonPrefixedString(std::string_view line, std::size_t& i,
                                 SyntaxLineState& state,
                                 std::vector<SyntaxSpan>& out) {
  auto is_prefix = [](char ch) noexcept {
    return ch == 'r' || ch == 'R' || ch == 'f' || ch == 'F' || ch == 'b' ||
           ch == 'B' || ch == 'u' || ch == 'U';
  };
  if (!is_prefix(line[i])) return false;
  std::size_t p = i + 1;
  if (p < line.size() && is_prefix(line[p]) && line[p] != 'u' &&
      line[p] != 'U') {
    ++p;
  }
  if (p >= line.size() || (line[p] != '"' && line[p] != '\'')) return false;
  const char q = line[p];
  if (p + 2 < line.size() && line[p + 1] == q && line[p + 2] == q) {
    state.mode = q == '"' ? SyntaxLineState::Mode::kTripleDoubleString
                          : SyntaxLineState::Mode::kTripleSingleString;
    const std::size_t e = ScanTripleQuoteContinuation(line, p + 3, q, state);
    EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
    i = e;
    return true;
  }
  const std::size_t e = ScanQuotedString(line, p, q, true);
  EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
  i = e;
  return true;
}

bool TryScanCodeSpecial(std::string_view line, SyntaxLanguage lang,
                        std::size_t& i, SyntaxLineState& state,
                        std::vector<SyntaxSpan>& out) {
  const char c = line[i];
  if (lang == SyntaxLanguage::kCpp && c == '#') {
    return TryScanCppPreprocessor(line, i, out);
  }
  if (lang == SyntaxLanguage::kRust && c == '#' && i + 1 < line.size() &&
      (line[i + 1] == '[' ||
       (line[i + 1] == '!' && i + 2 < line.size() && line[i + 2] == '['))) {
    const std::size_t open = line[i + 1] == '!' ? i + 2 : i + 1;
    EmitSpan(out, i, open - i, SyntaxTokenKind::kKeyword);
    EmitSpan(out, open, 1, SyntaxTokenKind::kPunctuation);
    i = open + 1;
    return true;
  }
  if ((lang == SyntaxLanguage::kPython ||
       lang == SyntaxLanguage::kTypeScript) &&
      c == '@' && i + 1 < line.size() && IsIdentStart(line[i + 1])) {
    std::size_t e = i + 2;
    while (e < line.size() && (IsIdentChar(line[e]) || line[e] == '.')) ++e;
    EmitSpan(out, i, e - i, SyntaxTokenKind::kFunction);
    i = e;
    return true;
  }
  if (lang == SyntaxLanguage::kRust &&
      TryScanRustRawString(line, i, state, out)) {
    return true;
  }
  if (lang == SyntaxLanguage::kPython && (c == '"' || c == '\'') &&
      i + 2 < line.size() && line[i + 1] == c && line[i + 2] == c) {
    state.mode = c == '"' ? SyntaxLineState::Mode::kTripleDoubleString
                          : SyntaxLineState::Mode::kTripleSingleString;
    const std::size_t e = ScanTripleQuoteContinuation(line, i + 3, c, state);
    EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
    i = e;
    return true;
  }
  return false;
}

void TokenizeCodeLanguage(std::string_view line, SyntaxLanguage lang,
                          SyntaxLineState& state,
                          std::vector<SyntaxSpan>& out) {
  const bool is_py = lang == SyntaxLanguage::kPython;
  const bool is_rust = lang == SyntaxLanguage::kRust;
  const bool is_ts = lang == SyntaxLanguage::kTypeScript;
  const bool is_go = lang == SyntaxLanguage::kGo;

  std::size_t i = ResumeCodeMultilineState(line, lang, state, out);
  while (i < line.size()) {
    const char c = line[i];
    if ((is_py && c == '#') ||
        (!is_py && c == '/' && i + 1 < line.size() && line[i + 1] == '/')) {
      EmitSpan(out, i, line.size() - i, SyntaxTokenKind::kComment);
      break;
    }
    if (!is_py && c == '/' && i + 1 < line.size() && line[i + 1] == '*') {
      state.mode = SyntaxLineState::Mode::kBlockComment;
      state.depth = 1;
      const std::size_t e =
          ScanBlockCommentContinuation(line, i + 2, is_rust, state);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kComment);
      i = e;
    } else if (TryScanCodeSpecial(line, lang, i, state, out)) {
      continue;
    } else if (c == '"') {
      const std::size_t e = ScanQuotedString(line, i, '"', true);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
    } else if (c == '\'') {
      if (is_rust && i + 1 < line.size() && IsIdentStart(line[i + 1]) &&
          !(i + 2 < line.size() && line[i + 2] == '\'')) {
        std::size_t e = i + 2;
        while (e < line.size() && IsIdentChar(line[e])) ++e;
        EmitSpan(out, i, e - i, SyntaxTokenKind::kType);
        i = e;
      } else {
        const std::size_t e = ScanQuotedString(line, i, '\'', true);
        EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
        i = e;
      }
    } else if (c == '`' && (is_ts || is_go)) {
      state.mode = is_ts ? SyntaxLineState::Mode::kTemplateString
                         : SyntaxLineState::Mode::kRawBacktickString;
      const std::size_t e = ScanBacktickContinuation(line, i + 1, is_ts, state);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kString);
      i = e;
    } else if (IsAsciiDigit(c)) {
      const std::size_t e = ScanNumber(line, i, lang == SyntaxLanguage::kCpp);
      EmitSpan(out, i, e - i, SyntaxTokenKind::kNumber);
      i = e;
    } else if (IsIdentStart(c)) {
      if (is_py && TryScanPythonPrefixedString(line, i, state, out)) continue;
      std::size_t e = i + 1;
      while (e < line.size() && IsIdentChar(line[e])) ++e;
      const auto w = line.substr(i, e - i);
      const SyntaxTokenKind kind = ClassifyCodeIdentifier(lang, w, line, e);
      if (is_rust && kind == SyntaxTokenKind::kFunction && e < line.size() &&
          line[e] == '!') {
        ++e;
      }
      EmitSpan(out, i, e - i, kind);
      i = e;
    } else if (IsOperatorChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kOperator);
    } else if (IsPunctChar(c)) {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPunctuation);
    } else {
      EmitSpan(out, i++, 1, SyntaxTokenKind::kPlain);
    }
  }
}

SyntaxLanguage MapTagToLanguage(std::string_view lower_tag) noexcept {
  struct Entry {
    std::string_view tag;
    SyntaxLanguage lang;
  };
  constexpr std::array<Entry, 76> kTags = {{
      {"bash", SyntaxLanguage::kShell},
      {"c", SyntaxLanguage::kCpp},
      {"c++", SyntaxLanguage::kCpp},
      {"cc", SyntaxLanguage::kCpp},
      {"cjs", SyntaxLanguage::kTypeScript},
      {"cmake", SyntaxLanguage::kCMake},
      {"console", SyntaxLanguage::kShell},
      {"cpp", SyntaxLanguage::kCpp},
      {"css", SyntaxLanguage::kCss},
      {"cts", SyntaxLanguage::kTypeScript},
      {"cu", SyntaxLanguage::kCpp},
      {"cuda", SyntaxLanguage::kCpp},
      {"cuh", SyntaxLanguage::kCpp},
      {"cxx", SyntaxLanguage::kCpp},
      {"cython", SyntaxLanguage::kPython},
      {"dash", SyntaxLanguage::kShell},
      {"ddl", SyntaxLanguage::kSql},
      {"diff", SyntaxLanguage::kDiff},
      {"dml", SyntaxLanguage::kSql},
      {"env", SyntaxLanguage::kShell},
      {"fish", SyntaxLanguage::kShell},
      {"geojson", SyntaxLanguage::kJson},
      {"gnumake", SyntaxLanguage::kMakefile},
      {"go", SyntaxLanguage::kGo},
      {"golang", SyntaxLanguage::kGo},
      {"h", SyntaxLanguage::kCpp},
      {"h++", SyntaxLanguage::kCpp},
      {"hh", SyntaxLanguage::kCpp},
      {"hpp", SyntaxLanguage::kCpp},
      {"htm", SyntaxLanguage::kHtml},
      {"html", SyntaxLanguage::kHtml},
      {"hxx", SyntaxLanguage::kCpp},
      {"inl", SyntaxLanguage::kCpp},
      {"ipp", SyntaxLanguage::kCpp},
      {"javascript", SyntaxLanguage::kTypeScript},
      {"js", SyntaxLanguage::kTypeScript},
      {"json", SyntaxLanguage::kJson},
      {"json5", SyntaxLanguage::kJson},
      {"jsonc", SyntaxLanguage::kJson},
      {"jsonl", SyntaxLanguage::kJson},
      {"jsx", SyntaxLanguage::kTypeScript},
      {"ksh", SyntaxLanguage::kShell},
      {"less", SyntaxLanguage::kCss},
      {"m", SyntaxLanguage::kCpp},
      {"mak", SyntaxLanguage::kMakefile},
      {"make", SyntaxLanguage::kMakefile},
      {"makefile", SyntaxLanguage::kMakefile},
      {"mariadb", SyntaxLanguage::kSql},
      {"mjs", SyntaxLanguage::kTypeScript},
      {"mk", SyntaxLanguage::kMakefile},
      {"mm", SyntaxLanguage::kCpp},
      {"mts", SyntaxLanguage::kTypeScript},
      {"mysql", SyntaxLanguage::kSql},
      {"ndjson", SyntaxLanguage::kJson},
      {"node", SyntaxLanguage::kTypeScript},
      {"objc", SyntaxLanguage::kCpp},
      {"patch", SyntaxLanguage::kDiff},
      {"pgsql", SyntaxLanguage::kSql},
      {"plist", SyntaxLanguage::kHtml},
      {"postgres", SyntaxLanguage::kSql},
      {"postgresql", SyntaxLanguage::kSql},
      {"py", SyntaxLanguage::kPython},
      {"py3", SyntaxLanguage::kPython},
      {"pyi", SyntaxLanguage::kPython},
      {"python", SyntaxLanguage::kPython},
      {"python3", SyntaxLanguage::kPython},
      {"pyw", SyntaxLanguage::kPython},
      {"rs", SyntaxLanguage::kRust},
      {"rust", SyntaxLanguage::kRust},
      {"sass", SyntaxLanguage::kCss},
      {"scss", SyntaxLanguage::kCss},
      {"sh", SyntaxLanguage::kShell},
      {"shell", SyntaxLanguage::kShell},
      {"shellsession", SyntaxLanguage::kShell},
      {"sql", SyntaxLanguage::kSql},
      {"sqlite", SyntaxLanguage::kSql},
  }};
  constexpr std::array<Entry, 18> kTags2 = {{
      {"svelte", SyntaxLanguage::kHtml},
      {"svg", SyntaxLanguage::kHtml},
      {"toml", SyntaxLanguage::kToml},
      {"tpp", SyntaxLanguage::kCpp},
      {"ts", SyntaxLanguage::kTypeScript},
      {"tsql", SyntaxLanguage::kSql},
      {"tsx", SyntaxLanguage::kTypeScript},
      {"typescript", SyntaxLanguage::kTypeScript},
      {"udiff", SyntaxLanguage::kDiff},
      {"vue", SyntaxLanguage::kHtml},
      {"xaml", SyntaxLanguage::kHtml},
      {"xhtml", SyntaxLanguage::kHtml},
      {"xml", SyntaxLanguage::kHtml},
      {"xsd", SyntaxLanguage::kHtml},
      {"xsl", SyntaxLanguage::kHtml},
      {"yaml", SyntaxLanguage::kYaml},
      {"yml", SyntaxLanguage::kYaml},
      {"zsh", SyntaxLanguage::kShell},
  }};
  for (const auto& e : kTags) {
    if (e.tag == lower_tag) return e.lang;
  }
  for (const auto& e : kTags2) {
    if (e.tag == lower_tag) return e.lang;
  }
  return SyntaxLanguage::kPlain;
}

ThemeToken TokenToTheme(SyntaxTokenKind kind, ThemeToken plain_token) noexcept {
  switch (kind) {
    case SyntaxTokenKind::kPlain:
      return plain_token;
    case SyntaxTokenKind::kComment:
      return ThemeToken::kSyntaxComment;
    case SyntaxTokenKind::kKeyword:
      return ThemeToken::kSyntaxKeyword;
    case SyntaxTokenKind::kFunction:
      return ThemeToken::kSyntaxFunction;
    case SyntaxTokenKind::kVariable:
      return ThemeToken::kSyntaxVariable;
    case SyntaxTokenKind::kString:
      return ThemeToken::kSyntaxString;
    case SyntaxTokenKind::kNumber:
      return ThemeToken::kSyntaxNumber;
    case SyntaxTokenKind::kType:
      return ThemeToken::kSyntaxType;
    case SyntaxTokenKind::kOperator:
      return ThemeToken::kSyntaxOperator;
    case SyntaxTokenKind::kPunctuation:
      return ThemeToken::kSyntaxPunctuation;
    case SyntaxTokenKind::kDiffAdded:
      return ThemeToken::kToolDiffAdded;
    case SyntaxTokenKind::kDiffRemoved:
      return ThemeToken::kToolDiffRemoved;
    case SyntaxTokenKind::kDiffHeader:
      return ThemeToken::kMdHeading;
  }
  return plain_token;
}

}  // namespace

SyntaxLanguage DetectSyntaxLanguageFromFence(
    std::string_view fence_info) noexcept {
  const std::string_view trimmed = pike::TrimAscii(fence_info);
  if (trimmed.empty()) return SyntaxLanguage::kPlain;
  std::size_t end = 0;
  while (end < trimmed.size() && !pike::IsAsciiSpace(trimmed[end]) &&
         trimmed[end] != '{' && trimmed[end] != ',') {
    ++end;
  }
  std::string_view tag = trimmed.substr(0, end);
  if (tag.starts_with('.')) tag.remove_prefix(1);
  if (tag.empty() || tag.size() > 32U) return SyntaxLanguage::kPlain;
  std::array<char, 32> buf{};
  for (std::size_t i = 0; i < tag.size(); ++i) {
    buf[i] = pike::ToLowerAsciiChar(tag[i]);
  }
  return MapTagToLanguage({buf.data(), tag.size()});
}

SyntaxLanguage DetectSyntaxLanguageFromPath(std::string_view path) noexcept {
  const std::string_view trimmed = pike::TrimAscii(path);
  if (trimmed.empty()) return SyntaxLanguage::kPlain;
  const std::size_t slash = trimmed.find_last_of("/\\");
  const std::string_view base =
      slash == std::string_view::npos ? trimmed : trimmed.substr(slash + 1);
  if (base.empty()) return SyntaxLanguage::kPlain;

  std::array<char, 64> base_buf{};
  const std::size_t blen = std::min(base.size(), base_buf.size());
  for (std::size_t i = 0; i < blen; ++i) {
    base_buf[i] = pike::ToLowerAsciiChar(base[i]);
  }
  const std::string_view lower_base{base_buf.data(), blen};
  if (lower_base == "cmakelists.txt") return SyntaxLanguage::kCMake;
  if (lower_base == "makefile" || lower_base == "gnumakefile" ||
      lower_base == "bsdmakefile") {
    return SyntaxLanguage::kMakefile;
  }
  if (lower_base == ".bashrc" || lower_base == ".bash_profile" ||
      lower_base == ".bash_logout" || lower_base == ".zshrc" ||
      lower_base == ".zshenv" || lower_base == ".zprofile" ||
      lower_base == ".profile" || lower_base == ".env" ||
      lower_base.starts_with(".env.")) {
    return SyntaxLanguage::kShell;
  }
  if (lower_base == "cargo.lock" || lower_base == "uv.lock" ||
      lower_base == "poetry.lock") {
    return SyntaxLanguage::kToml;
  }

  const std::size_t dot = base.find_last_of('.');
  if (dot == std::string_view::npos || dot + 1 >= base.size()) {
    return SyntaxLanguage::kPlain;
  }
  const std::string_view ext = base.substr(dot + 1);
  if (ext.size() > 32U) return SyntaxLanguage::kPlain;
  std::array<char, 32> ext_buf{};
  for (std::size_t i = 0; i < ext.size(); ++i) {
    ext_buf[i] = pike::ToLowerAsciiChar(ext[i]);
  }
  return MapTagToLanguage({ext_buf.data(), ext.size()});
}

std::vector<SyntaxSpan> TokenizeSyntaxLine(std::string_view line,
                                           SyntaxLanguage lang,
                                           SyntaxLineState& state) {
  std::vector<SyntaxSpan> out;
  if (line.empty()) return out;
  out.reserve(16U);
  switch (lang) {
    case SyntaxLanguage::kPlain:
      EmitSpan(out, 0, line.size(), SyntaxTokenKind::kPlain);
      break;
    case SyntaxLanguage::kDiff:
      TokenizeDiff(line, out);
      break;
    case SyntaxLanguage::kJson:
      TokenizeJson(line, state, out);
      break;
    case SyntaxLanguage::kYaml:
      TokenizeYaml(line, out);
      break;
    case SyntaxLanguage::kToml:
      TokenizeToml(line, state, out);
      break;
    case SyntaxLanguage::kHtml:
      TokenizeHtml(line, state, out);
      break;
    case SyntaxLanguage::kCss:
      TokenizeCss(line, state, out);
      break;
    case SyntaxLanguage::kShell:
      TokenizeShell(line, out);
      break;
    case SyntaxLanguage::kSql:
      TokenizeSql(line, state, out);
      break;
    case SyntaxLanguage::kCMake:
      TokenizeCMake(line, out);
      break;
    case SyntaxLanguage::kMakefile:
      TokenizeMakefile(line, out);
      break;
    case SyntaxLanguage::kCpp:
    case SyntaxLanguage::kRust:
    case SyntaxLanguage::kPython:
    case SyntaxLanguage::kTypeScript:
    case SyntaxLanguage::kGo:
      TokenizeCodeLanguage(line, lang, state, out);
      break;
  }
  return out;
}

std::string HighlightSyntaxLine(std::string_view line, SyntaxLanguage lang,
                                SyntaxLineState& state, const Theme& theme,
                                ThemeToken plain_token) {
  if (line.empty()) return {};
  if (lang == SyntaxLanguage::kPlain) {
    return theme.Fg(plain_token, line);
  }
  const auto spans = TokenizeSyntaxLine(line, lang, state);
  std::string out;
  out.reserve(line.size() + spans.size() * 8U + 8U);
  std::array<char, 32> active_buf{};
  std::string_view active_sgr{};
  for (const auto& sp : spans) {
    const std::string_view slice = line.substr(sp.begin, sp.length);
    bool ascii_blank = !slice.empty();
    for (const char ch : slice) {
      if (ch != ' ' && ch != '\t') {
        ascii_blank = false;
        break;
      }
    }
    if (ascii_blank) {
      // Foreground color is invisible on spaces/tabs; keep current active SGR
      // to avoid switching to plain and back across every space between tokens.
      out.append(slice);
      continue;
    }
    std::array<char, 32> next_buf{};
    const std::string_view next_sgr =
        theme.FormatFgSgr(TokenToTheme(sp.kind, plain_token), next_buf);
    if (next_sgr != active_sgr) {
      if (next_sgr.empty()) {
        out.append("\x1b[0m");
        active_sgr = {};
      } else {
        out.append(next_sgr);
        active_buf = next_buf;
        active_sgr = std::string_view{active_buf.data(), next_sgr.size()};
      }
    }
    out.append(slice);
  }
  if (!active_sgr.empty()) {
    out.append("\x1b[0m");
  }
  return out;
}

}  // namespace pike::tui
