#include "EditMatch.hpp"

#include "pike/support/Result.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pike::tools::detail {
namespace {

inline constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";

// Replacement of `length` bytes at `index` with `new_text`, addressing the
// LF-normalized view of the file.
struct TextReplacement {
  std::size_t index{0};
  std::size_t length{0};
  std::string new_text{};
};

struct TextMatch {
  bool found{false};
  std::size_t index{0};
  std::size_t length{0};
};

[[nodiscard]] bool IsAsciiSpace(char32_t cp) noexcept {
  return cp == U' ' || (cp >= U'\t' && cp <= U'\r');
}

// Whitespace stripped from line ends by the fuzzy view (Unicode WhiteSpace).
[[nodiscard]] bool IsTrimmedWhitespace(char32_t cp) noexcept {
  if (IsAsciiSpace(cp)) {
    return true;
  }
  return cp == 0x00A0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) ||
         cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F ||
         cp == 0x3000 || cp == 0xFEFF;
}

[[nodiscard]] char32_t FoldCodePoint(char32_t cp) noexcept {
  // Fullwidth ASCII variants (the practical part of NFKC for code edits).
  if (cp >= 0xFF01 && cp <= 0xFF5E) {
    return cp - 0xFEE0;
  }
  if (cp == 0x3000 || cp == 0x00A0 || cp == 0x202F || cp == 0x205F) {
    return U' ';
  }
  if (cp >= 0x2002 && cp <= 0x200A) {
    return U' ';
  }
  if (cp >= 0x2018 && cp <= 0x201B) {
    return U'\'';
  }
  if (cp >= 0x201C && cp <= 0x201F) {
    return U'"';
  }
  if ((cp >= 0x2010 && cp <= 0x2015) || cp == 0x2212) {
    return U'-';
  }
  return cp;
}

// Decodes one UTF-8 code point. Returns false for malformed input, leaving
// `index` untouched so callers can pass the raw byte through unchanged.
[[nodiscard]] bool DecodeUtf8(std::string_view text, std::size_t& index,
                              char32_t& code_point) noexcept {
  const auto byte_at = [&text](std::size_t at) {
    return static_cast<unsigned char>(text[at]);
  };
  const unsigned char lead = byte_at(index);
  if (lead < 0x80U) {
    code_point = lead;
    ++index;
    return true;
  }
  const auto continuation = [&](std::size_t at, char32_t& out) {
    if (at >= text.size()) {
      return false;
    }
    const unsigned char value = byte_at(at);
    if ((value & 0xC0U) != 0x80U) {
      return false;
    }
    out = value & 0x3FU;
    return true;
  };
  char32_t trailing = 0;
  if ((lead & 0xE0U) == 0xC0U) {
    if (!continuation(index + 1, trailing)) {
      return false;
    }
    code_point = ((lead & 0x1FU) << 6) | trailing;
    index += 2;
    return true;
  }
  if ((lead & 0xF0U) == 0xE0U) {
    char32_t third = 0;
    if (!continuation(index + 1, trailing) || !continuation(index + 2, third)) {
      return false;
    }
    code_point = ((lead & 0x0FU) << 12) | (trailing << 6) | third;
    index += 3;
    return true;
  }
  if ((lead & 0xF8U) == 0xF0U) {
    char32_t third = 0;
    char32_t fourth = 0;
    if (!continuation(index + 1, trailing) || !continuation(index + 2, third) ||
        !continuation(index + 3, fourth)) {
      return false;
    }
    code_point =
        ((lead & 0x07U) << 18) | (trailing << 12) | (third << 6) | fourth;
    index += 4;
    return true;
  }
  return false;
}

void AppendUtf8(std::string& out, char32_t code_point) {
  if (code_point <= 0x7F) {
    out.push_back(static_cast<char>(code_point));
    return;
  }
  if (code_point <= 0x7FF) {
    out.push_back(static_cast<char>(0xC0U | (code_point >> 6)));
    out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
    return;
  }
  if (code_point <= 0xFFFF) {
    out.push_back(static_cast<char>(0xE0U | (code_point >> 12)));
    out.push_back(static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
    return;
  }
  out.push_back(static_cast<char>(0xF0U | (code_point >> 18)));
  out.push_back(static_cast<char>(0x80U | ((code_point >> 12) & 0x3FU)));
  out.push_back(static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)));
  out.push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
}

// Drops trailing whole-code-point whitespace from an encoded line.
void TrimTrailingWhitespace(std::string& line) {
  while (!line.empty()) {
    std::size_t start = line.size() - 1;
    while (start > 0 &&
           (static_cast<unsigned char>(line[start]) & 0xC0U) == 0x80U) {
      --start;
    }
    std::size_t cursor = start;
    char32_t code_point = 0;
    if (!DecodeUtf8(line, cursor, code_point) || cursor != line.size()) {
      return;
    }
    if (!IsTrimmedWhitespace(code_point)) {
      return;
    }
    line.resize(start);
  }
}

[[nodiscard]] std::size_t CountOccurrences(std::string_view haystack,
                                           std::string_view needle) noexcept {
  if (needle.empty()) {
    return 0;
  }
  std::size_t count = 0;
  std::size_t at = 0;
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

[[nodiscard]] std::vector<LineSpan> LineSpans(std::string_view content) {
  std::vector<LineSpan> spans;
  std::size_t offset = 0;
  while (offset < content.size()) {
    const std::size_t newline = content.find('\n', offset);
    const std::size_t end =
        newline == std::string_view::npos ? content.size() : newline + 1;
    spans.push_back(LineSpan{.start = offset, .end = end});
    offset = end;
  }
  return spans;
}

struct LineRange {
  std::size_t start_line{0};
  std::size_t end_line{0};  // exclusive
};

[[nodiscard]] std::optional<LineRange> ReplacementLineRange(
    const std::vector<LineSpan>& lines, const TextReplacement& replacement) {
  const std::size_t replacement_end = replacement.index + replacement.length;
  std::size_t start_line = lines.size();
  for (std::size_t i = 0; i < lines.size(); ++i) {
    if (replacement.index >= lines[i].start &&
        replacement.index < lines[i].end) {
      start_line = i;
      break;
    }
  }
  if (start_line == lines.size()) {
    return std::nullopt;
  }
  std::size_t end_line = start_line;
  while (end_line < lines.size() && lines[end_line].end < replacement_end) {
    ++end_line;
  }
  if (end_line >= lines.size()) {
    return std::nullopt;
  }
  return LineRange{.start_line = start_line, .end_line = end_line + 1};
}

[[nodiscard]] std::string ApplyReplacementsWithOrigin(
    std::string_view content, std::span<const TextReplacement> replacements,
    std::size_t origin) {
  std::string result{content};
  for (auto it = replacements.rbegin(); it != replacements.rend(); ++it) {
    if (it->index < origin || it->index - origin + it->length > result.size()) {
      continue;
    }
    result.replace(it->index - origin, it->length, it->new_text);
  }
  return result;
}

// Rewrites fuzzy-matched replacements as whole-line replacements so unchanged
// lines keep their original bytes (trailing whitespace, CRLF, BOM).
[[nodiscard]] std::optional<std::vector<TextReplacement>>
WidenReplacementsToLines(std::string_view original_content,
                         std::string_view base_content,
                         std::span<const TextReplacement> replacements) {
  const std::vector<LineSpan> original_lines = LineSpans(original_content);
  const std::vector<LineSpan> base_lines = LineSpans(base_content);
  if (original_lines.size() != base_lines.size()) {
    return std::nullopt;
  }

  struct Group {
    std::size_t start_line{0};
    std::size_t end_line{0};  // exclusive
    std::vector<TextReplacement> replacements;
  };
  std::vector<Group> groups;
  for (const TextReplacement& replacement : replacements) {
    const std::optional<LineRange> range =
        ReplacementLineRange(base_lines, replacement);
    if (!range.has_value()) {
      return std::nullopt;
    }
    if (!groups.empty() && range->start_line < groups.back().end_line) {
      groups.back().end_line =
          std::max(groups.back().end_line, range->end_line);
      groups.back().replacements.push_back(replacement);
      continue;
    }
    groups.push_back(Group{.start_line = range->start_line,
                           .end_line = range->end_line,
                           .replacements = {replacement}});
  }

  std::vector<TextReplacement> widened;
  widened.reserve(groups.size());
  for (const Group& group : groups) {
    // Replacement text comes from the fuzzy view (that is where the edits were
    // matched); the range being replaced is the corresponding span of the
    // normalized content, which is what callers apply it to.
    const std::size_t base_start = base_lines[group.start_line].start;
    const std::size_t base_end = base_lines[group.end_line - 1].end;
    const std::size_t start = original_lines[group.start_line].start;
    const std::size_t end = original_lines[group.end_line - 1].end;
    widened.push_back(TextReplacement{
        .index = start,
        .length = end - start,
        .new_text = ApplyReplacementsWithOrigin(
            base_content.substr(base_start, base_end - base_start),
            group.replacements, base_start),
    });
  }
  return widened;
}

// Normalized offset of every CRLF pair, expressed in LF space.
[[nodiscard]] std::vector<std::size_t> CrlfPositions(std::string_view text) {
  std::vector<std::size_t> positions;
  std::size_t seen = 0;
  for (std::size_t i = 0; i + 1 < text.size(); ++i) {
    if (text[i] == '\r' && text[i + 1] == '\n') {
      positions.push_back(i - seen);
      ++seen;
    }
  }
  return positions;
}

[[nodiscard]] std::size_t ToOriginalOffset(
    const std::vector<std::size_t>& crlf_positions,
    std::size_t offset) noexcept {
  const auto it =
      std::lower_bound(crlf_positions.begin(), crlf_positions.end(), offset);
  return offset + static_cast<std::size_t>(it - crlf_positions.begin());
}

// Line ending that a line starting at `offset` uses in `content`.
[[nodiscard]] std::string_view LineEndingAt(std::string_view content,
                                            std::size_t offset) noexcept {
  std::size_t line_feed = std::string_view::npos;
  if (content.empty()) {
    return "\n";
  }
  if (offset < content.size()) {
    line_feed = content.find('\n', offset);
    if (line_feed == std::string_view::npos) {
      line_feed = content.rfind('\n', offset);
    }
  } else {
    line_feed = content.rfind('\n');
  }
  if (line_feed == std::string_view::npos) {
    return content.find('\r') == std::string_view::npos
               ? std::string_view{"\n"}
               : std::string_view{"\r"};
  }
  return line_feed > 0 && content[line_feed - 1] == '\r'
             ? std::string_view{"\r\n"}
             : std::string_view{"\n"};
}

void AppendWithLineEnding(std::string& out, std::string_view text,
                          std::string_view line_ending) {
  if (line_ending == "\n") {
    out.append(text);
    return;
  }
  std::string converted;
  converted.reserve(text.size() + 8);
  for (const char ch : text) {
    if (ch == '\n' && (converted.empty() || converted.back() != '\r')) {
      converted.append(line_ending);
      continue;
    }
    converted.push_back(ch);
  }
  out.append(converted);
}

// Re-applies LF-space replacements to the original bytes, keeping untouched
// bytes byte-identical and converting inserted newlines to the local ending.
[[nodiscard]] std::optional<std::string> ApplyReplacementsToOriginal(
    std::string_view original_content,
    std::span<const TextReplacement> replacements) {
  const std::vector<std::size_t> crlf_positions =
      CrlfPositions(original_content);
  std::string result;
  result.reserve(original_content.size());
  std::size_t cursor = 0;
  for (const TextReplacement& replacement : replacements) {
    const std::size_t start =
        ToOriginalOffset(crlf_positions, replacement.index);
    const std::size_t end = ToOriginalOffset(
        crlf_positions, replacement.index + replacement.length);
    if (start < cursor || end < start || end > original_content.size()) {
      return std::nullopt;
    }
    result.append(original_content.substr(cursor, start - cursor));
    AppendWithLineEnding(result, replacement.new_text,
                         LineEndingAt(original_content, start));
    cursor = end;
  }
  result.append(original_content.substr(cursor));
  return result;
}

[[nodiscard]] std::string EmptyOldTextMessage(std::string_view path,
                                              std::size_t edit_index,
                                              std::size_t total_edits) {
  if (total_edits == 1) {
    return "oldText must not be empty in " + std::string{path} + ".";
  }
  return "edits[" + std::to_string(edit_index) +
         "].oldText must not be empty in " + std::string{path} + ".";
}

[[nodiscard]] std::string NotFoundMessage(std::string_view path,
                                          std::size_t edit_index,
                                          std::size_t total_edits) {
  if (total_edits == 1) {
    return "Could not find the exact text in " + std::string{path} +
           ". The old text must match exactly including all whitespace and "
           "newlines.";
  }
  return "Could not find edits[" + std::to_string(edit_index) + "] in " +
         std::string{path} +
         ". The oldText must match exactly including all whitespace and "
         "newlines.";
}

[[nodiscard]] std::string DuplicateMessage(std::string_view path,
                                           std::size_t edit_index,
                                           std::size_t total_edits,
                                           std::size_t occurrences) {
  if (total_edits == 1) {
    return "Found " + std::to_string(occurrences) +
           " occurrences of the text in " + std::string{path} +
           ". The text must be unique. Please provide more context to make it "
           "unique.";
  }
  return "Found " + std::to_string(occurrences) + " occurrences of edits[" +
         std::to_string(edit_index) + "] in " + std::string{path} +
         ". Each oldText must be unique. Please provide more context to make "
         "it unique.";
}

[[nodiscard]] std::string OverlapMessage(std::string_view path,
                                         std::size_t first_edit,
                                         std::size_t second_edit) {
  return "edits[" + std::to_string(first_edit) + "] and edits[" +
         std::to_string(second_edit) + "] overlap in " + std::string{path} +
         ". Merge them into one edit or target disjoint regions.";
}

[[nodiscard]] std::string NoChangeMessage(std::string_view path,
                                          std::size_t total_edits) {
  if (total_edits == 1) {
    return "No changes made to " + std::string{path} +
           ". The replacement produced identical content. This might indicate "
           "an issue with special characters or the text not existing as "
           "expected.";
  }
  return "No changes made to " + std::string{path} +
         ". The replacements produced identical content.";
}

struct MatchedEdit {
  std::size_t edit_index{0};
  std::size_t index{0};
  std::size_t length{0};
  std::string new_text{};
};

bool HasUtf8Bom(std::string_view text) noexcept {
  return text.size() >= kUtf8Bom.size() &&
         text.substr(0, kUtf8Bom.size()) == kUtf8Bom;
}

// Verbatim match first; otherwise look for the folded target in the folded
// view.
[[nodiscard]] TextMatch FindText(std::string_view content,
                                 std::string_view fuzzy_content,
                                 std::string_view old_text,
                                 std::string_view fuzzy_old_text) {
  if (old_text.empty()) {
    return TextMatch{};
  }
  const std::size_t exact = content.find(old_text);
  if (exact != std::string_view::npos) {
    return TextMatch{.found = true, .index = exact, .length = old_text.size()};
  }
  const std::size_t hit = fuzzy_content.find(fuzzy_old_text);
  if (fuzzy_old_text.empty() || hit == std::string_view::npos) {
    return TextMatch{};
  }
  return TextMatch{
      .found = true, .index = hit, .length = fuzzy_old_text.size()};
}

std::string NormalizeLineEndingsToLf(std::string_view text) {
  if (text.find('\r') == std::string_view::npos) {
    return std::string{text};
  }
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      out.push_back('\n');
      if (i + 1 < text.size() && text[i + 1] == '\n') {
        ++i;
      }
      continue;
    }
    out.push_back(text[i]);
  }
  return out;
}

std::string NormalizeForFuzzyMatch(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  std::string line;
  std::size_t index = 0;
  while (index < text.size()) {
    const std::size_t start = index;
    char32_t code_point = 0;
    if (!DecodeUtf8(text, index, code_point)) {
      index = start + 1;
      line.push_back(text[start]);
      continue;
    }
    if (code_point == U'\n') {
      TrimTrailingWhitespace(line);
      out.append(line);
      line.clear();
      out.push_back('\n');
      continue;
    }
    AppendUtf8(line, FoldCodePoint(code_point));
  }
  TrimTrailingWhitespace(line);
  out.append(line);
  return out;
}

}  // namespace

pike::Result<EditPlan> BuildEditPlan(std::string_view raw_file,
                                     std::span<const EditPair> edits,
                                     std::string_view display_path) {
  const bool has_bom = HasUtf8Bom(raw_file);
  const std::string_view original =
      has_bom ? raw_file.substr(kUtf8Bom.size()) : raw_file;
  const std::string content = NormalizeLineEndingsToLf(original);
  const std::size_t total_edits = edits.size();

  std::vector<std::string> old_texts;
  std::vector<std::string> new_texts;
  old_texts.reserve(total_edits);
  new_texts.reserve(total_edits);
  for (std::size_t i = 0; i < total_edits; ++i) {
    old_texts.push_back(NormalizeLineEndingsToLf(edits[i].old_text));
    new_texts.push_back(NormalizeLineEndingsToLf(edits[i].new_text));
    if (old_texts.back().empty()) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        EmptyOldTextMessage(display_path, i, total_edits));
    }
  }

  // One folded view serves both the fallback match and the uniqueness count, so
  // every edit resolves against the same frozen content.
  const std::string fuzzy_content = NormalizeForFuzzyMatch(content);
  std::vector<std::string> fuzzy_old_texts;
  fuzzy_old_texts.reserve(total_edits);
  for (const std::string& old_text : old_texts) {
    fuzzy_old_texts.push_back(NormalizeForFuzzyMatch(old_text));
  }

  // Any fuzzy hit switches the whole batch into the fuzzy view.
  bool used_fuzzy = false;
  for (std::size_t i = 0; i < total_edits; ++i) {
    if (content.find(old_texts[i]) != std::string::npos) {
      continue;
    }
    if (!fuzzy_old_texts[i].empty() &&
        fuzzy_content.find(fuzzy_old_texts[i]) != std::string::npos) {
      used_fuzzy = true;
      break;
    }
  }
  const std::string_view base_content =
      used_fuzzy ? std::string_view{fuzzy_content} : std::string_view{content};

  std::vector<MatchedEdit> matched;
  matched.reserve(total_edits);
  for (std::size_t i = 0; i < total_edits; ++i) {
    const TextMatch match =
        FindText(base_content, fuzzy_content, old_texts[i], fuzzy_old_texts[i]);
    if (!match.found) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        NotFoundMessage(display_path, i, total_edits));
    }
    const std::size_t occurrences =
        CountOccurrences(fuzzy_content, fuzzy_old_texts[i]);
    if (occurrences > 1) {
      return pike::Fail(
          pike::ErrorCode::kToolExecutionFailed,
          DuplicateMessage(display_path, i, total_edits, occurrences));
    }
    matched.push_back(MatchedEdit{.edit_index = i,
                                  .index = match.index,
                                  .length = match.length,
                                  .new_text = new_texts[i]});
  }

  std::sort(matched.begin(), matched.end(),
            [](const MatchedEdit& lhs, const MatchedEdit& rhs) {
              return lhs.index < rhs.index;
            });
  for (std::size_t i = 1; i < matched.size(); ++i) {
    const MatchedEdit& previous = matched[i - 1];
    if (previous.index + previous.length > matched[i].index) {
      return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                        OverlapMessage(display_path, previous.edit_index,
                                       matched[i].edit_index));
    }
  }

  std::vector<TextReplacement> replacements;
  replacements.reserve(matched.size());
  for (const MatchedEdit& edit : matched) {
    replacements.push_back(TextReplacement{
        .index = edit.index, .length = edit.length, .new_text = edit.new_text});
  }
  if (used_fuzzy) {
    std::optional<std::vector<TextReplacement>> widened =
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
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      NoChangeMessage(display_path, total_edits));
  }

  std::string updated;
  if (content == original) {
    updated = new_text;
  } else {
    std::optional<std::string> spliced =
        ApplyReplacementsToOriginal(original, replacements);
    if (!spliced.has_value()) {
      return pike::Fail(pike::ErrorCode::kInternal,
                        "edit: replacement range is outside the original "
                        "content");
    }
    updated = std::move(*spliced);
  }
  if (has_bom) {
    updated.insert(0, kUtf8Bom);
  }

  return EditPlan{.updated = std::move(updated),
                  .old_text = content,
                  .new_text = std::move(new_text),
                  .edit_count = matched.size()};
}

}  // namespace pike::tools::detail
