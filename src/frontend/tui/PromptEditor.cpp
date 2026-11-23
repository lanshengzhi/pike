#include "PromptEditor.hpp"

#include "TextLayout.hpp"

#include <utf8proc.h>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::size_t kLargePasteLineThreshold = 10;
constexpr std::size_t kLargePasteCharThreshold = 1000;

bool IsContinuation(unsigned char byte) { return (byte & 0xC0) == 0x80; }

bool IsHorizontalWhitespaceByte(char c) {
  return c == ' ' || c == '\t' || c == '\r';
}

enum class WordCharClass : std::uint8_t {
  kWhitespace = 0,
  kWord,
  kPunctuation,
};

bool IsPiAsciiPunctuation(char c) {
  constexpr std::string_view kPunctuation = "(){}[]<>.,;:'\"!?+-=*/\\|&%^$#@~`";
  return kPunctuation.find(c) != std::string_view::npos;
}

WordCharClass ClassifyCodepointAt(std::string_view text, std::size_t index,
                                  std::size_t* next_out = nullptr) {
  const std::size_t next = NextCodepoint(text, index);
  if (next_out != nullptr) {
    *next_out = next;
  }
  const std::size_t len = next - index;
  if (len == 1 && static_cast<unsigned char>(text[index]) < 0x80) {
    const char c = text[index];
    if (IsHorizontalWhitespaceByte(c) || c == '\n') {
      return WordCharClass::kWhitespace;
    }
    if (IsPiAsciiPunctuation(c)) {
      return WordCharClass::kPunctuation;
    }
    return WordCharClass::kWord;
  }
  utf8proc_int32_t cp = -1;
  const utf8proc_ssize_t decoded = utf8proc_iterate(
      reinterpret_cast<const utf8proc_uint8_t*>(text.data() + index),
      static_cast<utf8proc_ssize_t>(len), &cp);
  if (decoded <= 0 || cp < 0) {
    return WordCharClass::kWord;
  }
  switch (utf8proc_category(cp)) {
    case UTF8PROC_CATEGORY_ZS:
      return WordCharClass::kWhitespace;
    case UTF8PROC_CATEGORY_PD:
    case UTF8PROC_CATEGORY_PS:
    case UTF8PROC_CATEGORY_PE:
    case UTF8PROC_CATEGORY_PI:
    case UTF8PROC_CATEGORY_PF:
    case UTF8PROC_CATEGORY_PO:
    case UTF8PROC_CATEGORY_SM:
    case UTF8PROC_CATEGORY_SC:
    case UTF8PROC_CATEGORY_SK:
    case UTF8PROC_CATEGORY_SO:
      return WordCharClass::kPunctuation;
    default:
      return WordCharClass::kWord;
  }
}

bool ContainsHorizontalWhitespace(std::string_view text) {
  for (std::size_t i = 0; i < text.size();) {
    std::size_t next = i;
    if (ClassifyCodepointAt(text, i, &next) == WordCharClass::kWhitespace) {
      return true;
    }
    i = next;
  }
  return false;
}

std::string NormalizeEditorText(std::string_view text) {
  std::string normalized;
  normalized.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '\r') {
      // Pasted CRLF collapses to one newline; a lone CR is a newline too.
      if (i + 1 < text.size() && text[i + 1] == '\n') {
        continue;
      }
      normalized += '\n';
      continue;
    }
    if (c == '\t') {
      normalized += ' ';
      continue;
    }
    const unsigned char uc = static_cast<unsigned char>(c);
    if ((uc < 0x20 && c != '\n') || uc == 0x7F) {
      continue;
    }
    normalized += c;
  }
  return normalized;
}

std::size_t CountLines(std::string_view text) {
  if (text.empty()) {
    return 0;
  }
  return 1 +
         static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
}

std::size_t CountCodepoints(std::string_view text) {
  std::size_t count = 0;
  for (std::size_t i = 0; i < text.size(); i = NextCodepoint(text, i)) {
    ++count;
  }
  return count;
}

struct PasteMarkerSpan {
  std::size_t begin{0};
  std::size_t end{0};  // one byte past ']'
  std::size_t id{0};
};

std::optional<std::size_t> ParseUnsignedSize(std::string_view digits) {
  if (digits.empty()) {
    return std::nullopt;
  }
  std::size_t value = 0;
  constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
  for (const char c : digits) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    const std::size_t digit = static_cast<std::size_t>(c - '0');
    if (value > (kMax - digit) / 10) {
      return std::nullopt;
    }
    value = value * 10 + digit;
  }
  return value;
}

std::optional<PasteMarkerSpan> ParsePasteMarkerAt(std::string_view text,
                                                  std::size_t pos) {
  constexpr std::string_view kPrefix = "[paste #";
  if (!text.substr(pos).starts_with(kPrefix)) {
    return std::nullopt;
  }
  std::size_t p = pos + kPrefix.size();
  const std::size_t id_start = p;
  while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
    ++p;
  }
  const auto id = ParseUnsignedSize(text.substr(id_start, p - id_start));
  if (!id.has_value() || *id == 0 || p >= text.size() || text[p] != ' ') {
    return std::nullopt;
  }
  ++p;
  constexpr std::string_view kLinesSuffix = " lines]";
  constexpr std::string_view kCharsSuffix = " chars]";
  std::string_view expected_suffix = kCharsSuffix;
  if (p < text.size() && text[p] == '+') {
    expected_suffix = kLinesSuffix;
    ++p;
  }
  const std::size_t count_start = p;
  while (p < text.size() && text[p] >= '0' && text[p] <= '9') {
    ++p;
  }
  if (p == count_start || !text.substr(p).starts_with(expected_suffix)) {
    return std::nullopt;
  }
  return PasteMarkerSpan{
      .begin = pos, .end = p + expected_suffix.size(), .id = *id};
}

std::vector<PasteMarkerSpan> FindValidPasteMarkers(
    std::string_view text, const std::map<std::size_t, std::string>& pastes) {
  std::vector<PasteMarkerSpan> markers;
  if (pastes.empty()) {
    return markers;
  }
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t bracket = text.find("[paste #", pos);
    if (bracket == std::string_view::npos) {
      break;
    }
    if (const auto span = ParsePasteMarkerAt(text, bracket);
        span.has_value() && pastes.contains(span->id)) {
      markers.push_back(*span);
      pos = span->end;
    } else {
      pos = bracket + 1;
    }
  }
  return markers;
}

enum class MarkerBoundary { kStartingAt, kEndingAt, kContaining };

std::optional<PasteMarkerSpan> FindMarkerInSpans(
    const std::vector<PasteMarkerSpan>& markers, std::size_t cursor,
    MarkerBoundary boundary) {
  for (const PasteMarkerSpan& m : markers) {
    const bool matches = [&]() {
      switch (boundary) {
        case MarkerBoundary::kStartingAt:
          return m.begin == cursor;
        case MarkerBoundary::kEndingAt:
          return m.end == cursor;
        case MarkerBoundary::kContaining:
          return m.begin < cursor && cursor < m.end;
      }
      return false;
    }();
    if (matches) {
      return m;
    }
  }
  return std::nullopt;
}

std::optional<PasteMarkerSpan> FindValidPasteMarker(
    std::string_view text, std::size_t cursor, MarkerBoundary boundary,
    const std::map<std::size_t, std::string>& pastes) {
  return FindMarkerInSpans(FindValidPasteMarkers(text, pastes), cursor,
                           boundary);
}

std::size_t LineStartFor(std::string_view text, std::size_t cursor) {
  if (cursor > text.size()) {
    cursor = text.size();
  }
  if (cursor == 0) {
    return 0;
  }
  const std::size_t newline = text.rfind('\n', cursor - 1);
  return newline == std::string_view::npos ? 0 : newline + 1;
}

std::size_t LineEndFor(std::string_view text, std::size_t cursor) {
  const std::size_t from = std::min(cursor, text.size());
  const std::size_t newline = text.find('\n', from);
  return newline == std::string_view::npos ? text.size() : newline;
}

// Byte offset inside [line.begin, line.end] that renders at `column`, clamped
// to the line end when the column falls inside a wide glyph.
std::size_t OffsetForColumn(std::string_view text, const EditorLine& line,
                            int column) {
  if (column <= 0) {
    return line.begin;
  }
  std::size_t index = line.begin;
  int width = 0;
  while (index < line.end) {
    const std::size_t next = NextCodepoint(text, index);
    const int glyph = DisplayWidth(text.substr(index, next - index));
    if (width + glyph > column) {
      break;
    }
    width += glyph;
    index = next;
  }
  return index;
}

std::size_t WordBoundaryBackward(std::string_view text, std::size_t cursor,
                                 const std::vector<PasteMarkerSpan>& markers) {
  if (cursor == 0) {
    return 0;
  }
  const std::size_t line_start = LineStartFor(text, cursor);
  if (cursor == line_start) {
    // Caret sits immediately after '\n'; step onto the end of the previous
    // line.
    return cursor - 1;
  }
  std::size_t pos = cursor;
  while (
      pos > line_start &&
      !FindMarkerInSpans(markers, pos, MarkerBoundary::kEndingAt).has_value()) {
    const std::size_t prev = PreviousCodepoint(text, pos);
    if (ClassifyCodepointAt(text, prev) != WordCharClass::kWhitespace) {
      break;
    }
    pos = prev;
  }
  if (pos == line_start) {
    return line_start;
  }
  if (const auto marker =
          FindMarkerInSpans(markers, pos, MarkerBoundary::kEndingAt);
      marker.has_value()) {
    return marker->begin;
  }
  const std::size_t first_prev = PreviousCodepoint(text, pos);
  const WordCharClass target_class = ClassifyCodepointAt(text, first_prev);
  pos = first_prev;
  while (
      pos > line_start &&
      !FindMarkerInSpans(markers, pos, MarkerBoundary::kEndingAt).has_value()) {
    const std::size_t prev = PreviousCodepoint(text, pos);
    if (ClassifyCodepointAt(text, prev) != target_class) {
      break;
    }
    pos = prev;
  }
  return pos;
}

std::size_t WordBoundaryForward(std::string_view text, std::size_t cursor,
                                const std::vector<PasteMarkerSpan>& markers) {
  if (cursor >= text.size()) {
    return text.size();
  }
  const std::size_t line_end = LineEndFor(text, cursor);
  if (cursor == line_end) {
    // Caret sits on '\n'; step onto the start of the next line.
    return cursor + 1;
  }
  std::size_t pos = cursor;
  while (pos < line_end &&
         !FindMarkerInSpans(markers, pos, MarkerBoundary::kStartingAt)
              .has_value()) {
    std::size_t next = pos;
    if (ClassifyCodepointAt(text, pos, &next) != WordCharClass::kWhitespace) {
      break;
    }
    pos = next;
  }
  if (pos >= line_end) {
    return line_end;
  }
  if (const auto marker =
          FindMarkerInSpans(markers, pos, MarkerBoundary::kStartingAt);
      marker.has_value()) {
    return marker->end;
  }
  std::size_t first_next = pos;
  const WordCharClass target_class =
      ClassifyCodepointAt(text, pos, &first_next);
  pos = first_next;
  while (pos < line_end &&
         !FindMarkerInSpans(markers, pos, MarkerBoundary::kStartingAt)
              .has_value()) {
    std::size_t next = pos;
    if (ClassifyCodepointAt(text, pos, &next) != target_class) {
      break;
    }
    pos = next;
  }
  return pos;
}

bool MarkerContainsPosition(const std::vector<PasteMarkerSpan>& markers,
                            std::size_t pos) {
  for (const PasteMarkerSpan& m : markers) {
    if (pos >= m.begin && pos < m.end) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::size_t PreviousCodepoint(std::string_view text, std::size_t index) {
  if (index == 0) {
    return 0;
  }
  index = std::min(index, text.size());
  --index;
  while (index > 0 && IsContinuation(static_cast<unsigned char>(text[index]))) {
    --index;
  }
  return index;
}

std::size_t NextCodepoint(std::string_view text, std::size_t index) {
  if (index >= text.size()) {
    return text.size();
  }
  ++index;
  while (index < text.size() &&
         IsContinuation(static_cast<unsigned char>(text[index]))) {
    ++index;
  }
  return index;
}

int DisplayWidth(std::string_view text) { return VisibleWidth(text); }

EditorLayout LayoutEditor(std::string_view text, std::size_t cursor,
                          int wrap_width) {
  if (wrap_width < 1) {
    wrap_width = 1;
  }
  cursor = std::min(cursor, text.size());

  EditorLayout layout;
  std::size_t line_begin = 0;
  int line_width = 0;
  std::size_t index = 0;
  while (true) {
    if (index >= text.size() || text[index] == '\n') {
      layout.lines.push_back(
          EditorLine{.begin = line_begin, .end = index, .width = line_width});
      if (index >= text.size()) {
        break;
      }
      ++index;
      line_begin = index;
      line_width = 0;
      continue;
    }
    const std::size_t next = NextCodepoint(text, index);
    const int glyph = DisplayWidth(text.substr(index, next - index));
    if (line_width > 0 && line_width + glyph > wrap_width) {
      layout.lines.push_back(
          EditorLine{.begin = line_begin, .end = index, .width = line_width});
      line_begin = index;
      line_width = 0;
      continue;
    }
    line_width += glyph;
    index = next;
  }

  // The caret belongs to the last line whose byte range contains it, so a
  // soft wrap boundary puts the caret at the start of the next visual line.
  std::size_t cursor_line = 0;
  for (std::size_t i = 0; i < layout.lines.size(); ++i) {
    const EditorLine& line = layout.lines[i];
    if (cursor >= line.begin && cursor <= line.end) {
      cursor_line = i;
    }
  }
  layout.cursor_line = cursor_line;
  layout.cursor_column =
      DisplayWidth(text.substr(layout.lines[cursor_line].begin,
                               cursor - layout.lines[cursor_line].begin));
  return layout;
}

int AdjustEditorScroll(int scroll, int cursor_line, int visible_lines,
                       int total_lines) {
  if (visible_lines < 1) {
    visible_lines = 1;
  }
  if (total_lines < 1) {
    total_lines = 1;
  }
  const int max_scroll = std::max(0, total_lines - visible_lines);
  scroll = std::clamp(scroll, 0, max_scroll);
  if (cursor_line < scroll) {
    scroll = cursor_line;
  }
  if (cursor_line >= scroll + visible_lines) {
    scroll = cursor_line - visible_lines + 1;
  }
  return std::clamp(scroll, 0, max_scroll);
}

void PromptEditor::SnapCursor() {
  cursor_ = std::min(cursor_, text_.size());
  while (cursor_ > 0 && cursor_ < text_.size() &&
         IsContinuation(static_cast<unsigned char>(text_[cursor_]))) {
    --cursor_;
  }
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kContaining, pastes_);
      marker.has_value()) {
    cursor_ = marker->begin;
  }
}

void PromptEditor::PruneOrphanedPastes() {
  if (pastes_.empty()) {
    return;
  }
  std::set<std::size_t> active_ids;
  for (const PasteMarkerSpan& m : FindValidPasteMarkers(text_, pastes_)) {
    active_ids.insert(m.id);
  }
  std::erase_if(pastes_, [&active_ids](const auto& entry) {
    return !active_ids.contains(entry.first);
  });
}

std::string PromptEditor::ExpandedText() const {
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(text_, pastes_);
  if (markers.empty()) {
    return text_;
  }
  std::string expanded;
  expanded.reserve(text_.size());
  std::size_t pos = 0;
  for (const PasteMarkerSpan& m : markers) {
    expanded.append(text_, pos, m.begin - pos);
    expanded.append(pastes_.at(m.id));
    pos = m.end;
  }
  expanded.append(text_, pos, text_.size() - pos);
  return expanded;
}

void PromptEditor::PushUndoSnapshot() {
  if (undo_stack_.size() >= kMaxUndoSnapshots) {
    undo_stack_.erase(undo_stack_.begin());
  }
  undo_stack_.push_back(UndoSnapshot{
      .text = text_,
      .cursor = cursor_,
      .pastes = pastes_,
      .paste_counter = paste_counter_,
  });
}

void PromptEditor::PushKill(std::string deleted, bool prepend,
                            bool accumulate) {
  if (deleted.empty()) {
    return;
  }
  std::map<std::size_t, std::string> entry_pastes;
  for (const PasteMarkerSpan& m : FindValidPasteMarkers(deleted, pastes_)) {
    if (const auto it = pastes_.find(m.id); it != pastes_.end()) {
      entry_pastes.emplace(it->first, it->second);
    }
  }
  if (accumulate && !kill_ring_.empty()) {
    KillEntry& top = kill_ring_.back();
    for (const auto& [id, payload] : entry_pastes) {
      top.pastes.insert_or_assign(id, payload);
    }
    if (prepend) {
      top.text = std::move(deleted) + top.text;
    } else {
      top.text += deleted;
    }
    return;
  }
  if (kill_ring_.size() >= kMaxKillRingEntries) {
    kill_ring_.erase(kill_ring_.begin());
  }
  kill_ring_.push_back(KillEntry{
      .text = std::move(deleted),
      .pastes = std::move(entry_pastes),
  });
}

std::string PromptEditor::MaterializeKillEntry(const KillEntry& entry) {
  if (entry.pastes.empty()) {
    return entry.text;
  }
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(entry.text, entry.pastes);
  if (markers.empty()) {
    return entry.text;
  }
  std::map<std::size_t, std::size_t> remapped_ids;
  std::string out;
  out.reserve(entry.text.size());
  std::size_t pos = 0;
  for (const PasteMarkerSpan& m : markers) {
    out.append(entry.text, pos, m.begin - pos);
    const std::string& payload = entry.pastes.at(m.id);
    std::size_t resolved_id = m.id;
    if (const auto mapped = remapped_ids.find(m.id);
        mapped != remapped_ids.end()) {
      resolved_id = mapped->second;
    } else if (const auto existing = pastes_.find(m.id);
               existing == pastes_.end()) {
      pastes_.emplace(m.id, payload);
      paste_counter_ = std::max(paste_counter_, m.id);
    } else if (existing->second != payload) {
      resolved_id = ++paste_counter_;
      pastes_.emplace(resolved_id, payload);
      remapped_ids.emplace(m.id, resolved_id);
    }
    if (resolved_id == m.id) {
      out.append(entry.text, m.begin, m.end - m.begin);
    } else {
      const std::string old_prefix = "[paste #" + std::to_string(m.id);
      const std::string_view marker_sv =
          std::string_view{entry.text}.substr(m.begin, m.end - m.begin);
      if (marker_sv.starts_with(old_prefix)) {
        out += "[paste #" + std::to_string(resolved_id);
        out.append(marker_sv.substr(old_prefix.size()));
      } else {
        out.append(marker_sv);
      }
    }
    pos = m.end;
  }
  out.append(entry.text, pos, entry.text.size() - pos);
  return out;
}

void PromptEditor::ResetActionState(LastAction next) {
  last_action_ = next;
  if (next != LastAction::kYank) {
    yank_range_.reset();
  }
}

void PromptEditor::SetText(std::string text, std::size_t cursor) {
  if (text != text_) {
    PushUndoSnapshot();
  }
  ResetActionState();
  pastes_.clear();
  paste_counter_ = 0;
  text_ = std::move(text);
  cursor_ = cursor == kEditorEnd ? text_.size() : cursor;
  SnapCursor();
}

void PromptEditor::Clear() {
  if (!text_.empty()) {
    PushUndoSnapshot();
  }
  text_.clear();
  cursor_ = 0;
  pastes_.clear();
  paste_counter_ = 0;
  ResetActionState();
}

void PromptEditor::InsertText(std::string_view text) {
  const std::string normalized = NormalizeEditorText(text);
  if (normalized.empty()) {
    return;
  }
  const bool has_newline = normalized.find('\n') != std::string::npos;
  const bool is_single_cp = NextCodepoint(normalized, 0) == normalized.size();
  const bool has_ws = ContainsHorizontalWhitespace(normalized);
  if (has_newline || (!is_single_cp && has_ws)) {
    PushUndoSnapshot();
    ResetActionState(LastAction::kNone);
  } else {
    if (has_ws || last_action_ != LastAction::kTypeWord) {
      PushUndoSnapshot();
    }
    ResetActionState(LastAction::kTypeWord);
  }
  text_.insert(cursor_, normalized);
  cursor_ += normalized.size();
}

void PromptEditor::InsertPaste(std::string_view text) {
  std::string normalized = NormalizeEditorText(text);
  if (normalized.empty()) {
    return;
  }
  PushUndoSnapshot();
  ResetActionState();
  const std::size_t lines = CountLines(normalized);
  const std::size_t chars = CountCodepoints(normalized);
  if (lines <= kLargePasteLineThreshold && chars <= kLargePasteCharThreshold) {
    text_.insert(cursor_, normalized);
    cursor_ += normalized.size();
    return;
  }
  const std::size_t id = ++paste_counter_;
  const std::string marker = lines > kLargePasteLineThreshold
                                 ? ("[paste #" + std::to_string(id) + " +" +
                                    std::to_string(lines) + " lines]")
                                 : ("[paste #" + std::to_string(id) + " " +
                                    std::to_string(chars) + " chars]");
  pastes_.emplace(id, std::move(normalized));
  text_.insert(cursor_, marker);
  cursor_ += marker.size();
}

void PromptEditor::InsertNewline() { InsertText("\n"); }

bool PromptEditor::Backspace() {
  ResetActionState();
  if (cursor_ == 0) {
    return false;
  }
  PushUndoSnapshot();
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kEndingAt, pastes_);
      marker.has_value()) {
    text_.erase(marker->begin, marker->end - marker->begin);
    cursor_ = marker->begin;
    PruneOrphanedPastes();
    return true;
  }
  const std::size_t previous = PreviousCodepoint(text_, cursor_);
  text_.erase(previous, cursor_ - previous);
  cursor_ = previous;
  return true;
}

bool PromptEditor::DeleteAtCursor() {
  ResetActionState();
  if (cursor_ >= text_.size()) {
    return false;
  }
  PushUndoSnapshot();
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kStartingAt, pastes_);
      marker.has_value()) {
    text_.erase(marker->begin, marker->end - marker->begin);
    PruneOrphanedPastes();
    return true;
  }
  const std::size_t next = NextCodepoint(text_, cursor_);
  text_.erase(cursor_, next - cursor_);
  return true;
}

bool PromptEditor::EraseToLineStart() {
  const std::size_t start = LineStartFor(text_, cursor_);
  if (start == cursor_) {
    ResetActionState();
    return false;
  }
  const bool accumulate = last_action_ == LastAction::kKill;
  PushUndoSnapshot();
  std::string deleted = text_.substr(start, cursor_ - start);
  PushKill(std::move(deleted), /*prepend=*/true, accumulate);
  text_.erase(start, cursor_ - start);
  cursor_ = start;
  PruneOrphanedPastes();
  ResetActionState(LastAction::kKill);
  return true;
}

bool PromptEditor::EraseToLineEnd() {
  const std::size_t end = LineEndFor(text_, cursor_);
  if (end == cursor_) {
    ResetActionState();
    return false;
  }
  const bool accumulate = last_action_ == LastAction::kKill;
  PushUndoSnapshot();
  std::string deleted = text_.substr(cursor_, end - cursor_);
  PushKill(std::move(deleted), /*prepend=*/false, accumulate);
  text_.erase(cursor_, end - cursor_);
  PruneOrphanedPastes();
  ResetActionState(LastAction::kKill);
  return true;
}

bool PromptEditor::ErasePreviousWord() {
  if (cursor_ == 0) {
    ResetActionState();
    return false;
  }
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(text_, pastes_);
  const std::size_t begin = WordBoundaryBackward(text_, cursor_, markers);
  if (begin == cursor_) {
    ResetActionState();
    return false;
  }
  const bool accumulate = last_action_ == LastAction::kKill;
  PushUndoSnapshot();
  std::string deleted = text_.substr(begin, cursor_ - begin);
  PushKill(std::move(deleted), /*prepend=*/true, accumulate);
  text_.erase(begin, cursor_ - begin);
  cursor_ = begin;
  PruneOrphanedPastes();
  ResetActionState(LastAction::kKill);
  return true;
}

bool PromptEditor::EraseNextWord() {
  if (cursor_ >= text_.size()) {
    ResetActionState();
    return false;
  }
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(text_, pastes_);
  const std::size_t end = WordBoundaryForward(text_, cursor_, markers);
  if (end == cursor_) {
    ResetActionState();
    return false;
  }
  const bool accumulate = last_action_ == LastAction::kKill;
  PushUndoSnapshot();
  std::string deleted = text_.substr(cursor_, end - cursor_);
  PushKill(std::move(deleted), /*prepend=*/false, accumulate);
  text_.erase(cursor_, end - cursor_);
  PruneOrphanedPastes();
  ResetActionState(LastAction::kKill);
  return true;
}

bool PromptEditor::Yank() {
  if (kill_ring_.empty()) {
    ResetActionState();
    return false;
  }
  PushUndoSnapshot();
  const std::string entry = MaterializeKillEntry(kill_ring_.back());
  const std::size_t begin = cursor_;
  text_.insert(begin, entry);
  cursor_ = begin + entry.size();
  yank_range_ = YankRange{.begin = begin, .end = cursor_};
  ResetActionState(LastAction::kYank);
  return true;
}

bool PromptEditor::YankPop() {
  if (last_action_ != LastAction::kYank || kill_ring_.size() <= 1 ||
      !yank_range_.has_value()) {
    return false;
  }
  const YankRange prev_range = *yank_range_;
  if (prev_range.begin > prev_range.end || prev_range.end > text_.size()) {
    return false;
  }
  PushUndoSnapshot();
  text_.erase(prev_range.begin, prev_range.end - prev_range.begin);
  cursor_ = prev_range.begin;
  PruneOrphanedPastes();
  std::rotate(kill_ring_.begin(), kill_ring_.end() - 1, kill_ring_.end());
  const std::string entry = MaterializeKillEntry(kill_ring_.back());
  const std::size_t begin = cursor_;
  text_.insert(begin, entry);
  cursor_ = begin + entry.size();
  yank_range_ = YankRange{.begin = begin, .end = cursor_};
  SnapCursor();
  last_action_ = LastAction::kYank;
  return true;
}

bool PromptEditor::Undo() {
  ResetActionState();
  if (undo_stack_.empty()) {
    return false;
  }
  UndoSnapshot snap = std::move(undo_stack_.back());
  undo_stack_.pop_back();
  text_ = std::move(snap.text);
  cursor_ = snap.cursor;
  pastes_ = std::move(snap.pastes);
  paste_counter_ = snap.paste_counter;
  SnapCursor();
  return true;
}

void PromptEditor::ReplaceRange(std::size_t begin, std::size_t end,
                                std::string_view replacement,
                                std::size_t cursor_offset) {
  begin = std::min(begin, text_.size());
  end = std::min(std::max(end, begin), text_.size());
  PushUndoSnapshot();
  ResetActionState();
  text_.replace(begin, end - begin, replacement);
  const std::size_t clamped_offset =
      cursor_offset == kEditorEnd ? replacement.size()
                                  : std::min(cursor_offset, replacement.size());
  cursor_ = begin + clamped_offset;
  PruneOrphanedPastes();
  SnapCursor();
}

bool PromptEditor::MoveLeft() {
  ResetActionState();
  if (cursor_ == 0) {
    return false;
  }
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kEndingAt, pastes_);
      marker.has_value()) {
    cursor_ = marker->begin;
    return true;
  }
  cursor_ = PreviousCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveRight() {
  ResetActionState();
  if (cursor_ >= text_.size()) {
    return false;
  }
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kStartingAt, pastes_);
      marker.has_value()) {
    cursor_ = marker->end;
    return true;
  }
  cursor_ = NextCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveVisualLines(int wrap_width, int delta_lines) {
  ResetActionState();
  if (delta_lines == 0) {
    return false;
  }
  const EditorLayout layout = LayoutEditor(text_, cursor_, wrap_width);
  if (layout.lines.empty()) {
    return false;
  }
  const int current = static_cast<int>(layout.cursor_line);
  const int max_line = static_cast<int>(layout.lines.size()) - 1;
  const int target_idx_signed = std::clamp(current + delta_lines, 0, max_line);
  if (target_idx_signed == current) {
    return false;
  }
  const std::size_t prev_cursor = cursor_;
  const std::size_t target_line_idx =
      static_cast<std::size_t>(target_idx_signed);
  const EditorLine& target = layout.lines[target_line_idx];
  std::size_t candidate = OffsetForColumn(text_, target, layout.cursor_column);
  if (const auto marker = FindValidPasteMarker(
          text_, candidate, MarkerBoundary::kContaining, pastes_);
      marker.has_value()) {
    if (delta_lines > 0 && marker->begin < target.begin) {
      std::size_t next_line = target_line_idx + 1;
      while (next_line < layout.lines.size() &&
             layout.lines[next_line].begin < marker->end) {
        ++next_line;
      }
      if (next_line < layout.lines.size()) {
        candidate = OffsetForColumn(text_, layout.lines[next_line],
                                    layout.cursor_column);
      } else {
        candidate = marker->end;
      }
    } else {
      candidate = marker->begin;
    }
  }
  cursor_ = candidate;
  SnapCursor();
  return cursor_ != prev_cursor;
}

bool PromptEditor::MoveUp(int wrap_width) {
  return MoveVisualLines(wrap_width, -1);
}

bool PromptEditor::MoveDown(int wrap_width) {
  return MoveVisualLines(wrap_width, 1);
}

bool PromptEditor::MovePageUp(int wrap_width, int page_lines) {
  return MoveVisualLines(wrap_width, -std::max(1, page_lines));
}

bool PromptEditor::MovePageDown(int wrap_width, int page_lines) {
  return MoveVisualLines(wrap_width, std::max(1, page_lines));
}

bool PromptEditor::MoveWordLeft() {
  ResetActionState();
  if (cursor_ == 0) {
    return false;
  }
  const std::size_t next = WordBoundaryBackward(
      text_, cursor_, FindValidPasteMarkers(text_, pastes_));
  if (next == cursor_) {
    return false;
  }
  cursor_ = next;
  return true;
}

bool PromptEditor::MoveWordRight() {
  ResetActionState();
  if (cursor_ >= text_.size()) {
    return false;
  }
  const std::size_t next = WordBoundaryForward(
      text_, cursor_, FindValidPasteMarkers(text_, pastes_));
  if (next == cursor_) {
    return false;
  }
  cursor_ = next;
  return true;
}

bool PromptEditor::MoveHome() {
  ResetActionState();
  const std::size_t start = LineStartFor(text_, cursor_);
  if (start == cursor_) {
    return false;
  }
  cursor_ = start;
  return true;
}

bool PromptEditor::MoveEnd() {
  ResetActionState();
  const std::size_t end = LineEndFor(text_, cursor_);
  if (end == cursor_) {
    return false;
  }
  cursor_ = end;
  return true;
}

bool PromptEditor::JumpForward(std::string_view ch) {
  ResetActionState();
  if (ch.empty() || cursor_ >= text_.size()) {
    return false;
  }
  const std::string_view needle = ch.substr(0, NextCodepoint(ch, 0));
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(text_, pastes_);
  std::size_t search_from = NextCodepoint(text_, cursor_);
  if (const auto marker =
          FindMarkerInSpans(markers, cursor_, MarkerBoundary::kStartingAt);
      marker.has_value()) {
    search_from = marker->end;
  }
  while (search_from < text_.size()) {
    const std::size_t hit = text_.find(needle, search_from);
    if (hit == std::string::npos) {
      return false;
    }
    if (MarkerContainsPosition(markers, hit)) {
      const auto it = std::find_if(markers.begin(), markers.end(),
                                   [hit](const PasteMarkerSpan& m) {
                                     return hit >= m.begin && hit < m.end;
                                   });
      search_from = it != markers.end() ? it->end : hit + 1;
      continue;
    }
    cursor_ = hit;
    SnapCursor();
    return true;
  }
  return false;
}

bool PromptEditor::JumpBackward(std::string_view ch) {
  ResetActionState();
  if (ch.empty() || cursor_ == 0) {
    return false;
  }
  const std::string_view needle = ch.substr(0, NextCodepoint(ch, 0));
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(text_, pastes_);
  std::size_t search_from = cursor_ - 1;
  while (true) {
    const std::size_t hit = text_.rfind(needle, search_from);
    if (hit == std::string::npos) {
      return false;
    }
    if (MarkerContainsPosition(markers, hit)) {
      const auto it = std::find_if(markers.begin(), markers.end(),
                                   [hit](const PasteMarkerSpan& m) {
                                     return hit >= m.begin && hit < m.end;
                                   });
      if (it == markers.end() || it->begin == 0) {
        return false;
      }
      search_from = it->begin - 1;
      continue;
    }
    cursor_ = hit;
    SnapCursor();
    return true;
  }
}

bool PromptEditor::AtFirstVisualLine(int wrap_width) const {
  return LayoutEditor(text_, cursor_, wrap_width).cursor_line == 0;
}

bool PromptEditor::AtLastVisualLine(int wrap_width) const {
  const EditorLayout layout = LayoutEditor(text_, cursor_, wrap_width);
  return layout.cursor_line + 1 >= layout.lines.size();
}

}  // namespace pike::tui
