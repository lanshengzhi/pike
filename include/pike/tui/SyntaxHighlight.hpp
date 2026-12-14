#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace pike::tui {

// Supported languages for syntax highlighting in Markdown fences and tool
// previews (`read` / `write`).
enum class SyntaxLanguage : std::uint8_t {
  kPlain = 0,
  kCpp,
  kRust,
  kPython,
  kTypeScript,
  kGo,
  kShell,
  kJson,
  kYaml,
  kToml,
  kSql,
  kHtml,
  kCss,
  kCMake,
  kMakefile,
  kDiff,
};

// Semantic token kinds mapped onto ThemeToken::kSyntax* / kToolDiff* in the
// TUI renderer.
enum class SyntaxTokenKind : std::uint8_t {
  kPlain = 0,
  kComment,
  kKeyword,
  kFunction,
  kVariable,
  kString,
  kNumber,
  kType,
  kOperator,
  kPunctuation,
  kDiffAdded,
  kDiffRemoved,
  kDiffHeader,
};

// Half-open byte span `[begin, begin + length)` within a single line.
struct SyntaxSpan {
  std::size_t begin{0};
  std::size_t length{0};
  SyntaxTokenKind kind{SyntaxTokenKind::kPlain};
  bool operator==(const SyntaxSpan&) const = default;
};

// Multi-line lexical state carried across consecutive lines of a block or file.
struct SyntaxLineState {
  enum class Mode : std::uint8_t {
    kNormal = 0,
    kBlockComment,
    kHtmlComment,
    kTripleDoubleString,
    kTripleSingleString,
    kTemplateString,
    kRawBacktickString,
    kRustRawString,
  };
  Mode mode{Mode::kNormal};
  std::uint8_t depth{0};
  bool operator==(const SyntaxLineState&) const = default;
};

// Detects language from a Markdown fenced code block info string (e.g. "cpp",
// "ts", "bash", "python", "diff"). Returns kPlain if unrecognized.
[[nodiscard]] SyntaxLanguage DetectSyntaxLanguageFromFence(
    std::string_view fence_info) noexcept;

// Detects language from a file path or basename (e.g. "src/main.cpp",
// "CMakeLists.txt", "Makefile", ".bashrc"). Returns kPlain if unrecognized.
[[nodiscard]] SyntaxLanguage DetectSyntaxLanguageFromPath(
    std::string_view path) noexcept;

// Tokenizes one source line (without trailing '\n') in `lang`, updating `state`
// in place for multi-line constructs. Returned spans partition [0, line.size())
// in ascending order with adjacent same-kind spans coalesced.
[[nodiscard]] std::vector<SyntaxSpan> TokenizeSyntaxLine(
    std::string_view line, SyntaxLanguage lang, SyntaxLineState& state);

}  // namespace pike::tui
