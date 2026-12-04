#include "PromptEditor.hpp"

#include "TextLayout.hpp"
#include "Unicode.hpp"
#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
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

enum class WordCharClass : std::uint8_t {
  kWhitespace = 0,
  kWord,
  kPunctuation,
};

WordCharClass ClassifyCodepointAt(std::string_view text, std::size_t index,
                                  std::size_t* next_out = nullptr) {
  const std::size_t next = NextCodepoint(text, index);
  if (next_out != nullptr) {
    *next_out = next;
  }
  const std::size_t len = next - index;
  if (len == 1 && static_cast<unsigned char>(text[index]) < 0x80) {
    const char c = text[index];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      return WordCharClass::kWhitespace;
    }
    constexpr std::string_view kPunctuation =
        "(){}[]<>.,;:'\"!?+-=*/\\|&%^$#@~`";
    return kPunctuation.find(c) != std::string_view::npos
               ? WordCharClass::kPunctuation
               : WordCharClass::kWord;
  }
  const Utf8Decoded decoded = DecodeUtf8(text.substr(index, len));
  if (decoded.bytes == 0 || decoded.codepoint < 0) {
    return WordCharClass::kWord;
  }
  switch (Category(decoded.codepoint)) {
    case UnicodeCategory::kZs:
      return WordCharClass::kWhitespace;
    case UnicodeCategory::kPd:
    case UnicodeCategory::kPs:
    case UnicodeCategory::kPe:
    case UnicodeCategory::kPi:
    case UnicodeCategory::kPf:
    case UnicodeCategory::kPo:
    case UnicodeCategory::kSm:
    case UnicodeCategory::kSc:
    case UnicodeCategory::kSk:
    case UnicodeCategory::kSo:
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
      if (i + 1 < text.size() && text[i + 1] == '\n') {
        continue;
      }
      normalized.push_back('\n');
    } else if (c == '\t') {
      normalized.push_back(' ');
    } else {
      const unsigned char uc = static_cast<unsigned char>(c);
      if ((uc >= 0x20 || c == '\n') && uc != 0x7F) {
        normalized.push_back(c);
      }
    }
  }
  return normalized;
}

std::size_t CountLines(std::string_view text) noexcept {
  return text.empty() ? 0
                      : 1 + static_cast<std::size_t>(
                                std::count(text.begin(), text.end(), '\n'));
}

struct PasteMarkerSpan {
  std::size_t begin{0};
  std::size_t end{0};
  std::size_t id{0};
};

std::optional<std::size_t> ParseUnsignedSize(std::string_view digits) noexcept {
  if (digits.empty()) {
    return std::nullopt;
  }
  std::size_t value = 0;
  const char* begin = digits.data();
  const char* end = begin + digits.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  return (ec == std::errc{} && ptr == end) ? std::optional<std::size_t>{value}
                                           : std::nullopt;
}

std::optional<PasteMarkerSpan> ParsePasteMarkerAt(std::string_view text,
                                                  std::size_t pos) noexcept {
  constexpr std::string_view kPrefix = "[paste #";
  if (!text.substr(pos).starts_with(kPrefix)) {
    return std::nullopt;
  }
  std::size_t p = pos + kPrefix.size();
  const std::size_t id_start = p;
  while (p < text.size() && text[p] >= '0' && text[p] <= '9') ++p;
  const auto id = ParseUnsignedSize(text.substr(id_start, p - id_start));
  if (!id.has_value() || *id == 0 || p >= text.size() || text[p] != ' ') {
    return std::nullopt;
  }
  ++p;
  std::string_view suffix = " chars]";
  if (p < text.size() && text[p] == '+') {
    suffix = " lines]";
    ++p;
  }
  const std::size_t count_start = p;
  while (p < text.size() && text[p] >= '0' && text[p] <= '9') ++p;
  if (p == count_start || !text.substr(p).starts_with(suffix)) {
    return std::nullopt;
  }
  return PasteMarkerSpan{.begin = pos, .end = p + suffix.size(), .id = *id};
}

std::vector<PasteMarkerSpan> FindValidPasteMarkers(
    std::string_view text, const std::map<std::size_t, std::string>& pastes) {
  std::vector<PasteMarkerSpan> markers;
  if (pastes.empty()) {
    return markers;
  }
  for (std::size_t pos = 0; pos < text.size();) {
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

enum class MarkerBoundary : std::uint8_t {
  kStartingAt,
  kEndingAt,
  kContaining,
  kCovering,
};

const PasteMarkerSpan* FindMarkerInSpans(
    const std::vector<PasteMarkerSpan>& markers, std::size_t cursor,
    MarkerBoundary boundary) noexcept {
  for (const PasteMarkerSpan& m : markers) {
    const bool hit =
        (boundary == MarkerBoundary::kStartingAt && m.begin == cursor) ||
        (boundary == MarkerBoundary::kEndingAt && m.end == cursor) ||
        (boundary == MarkerBoundary::kContaining && m.begin < cursor &&
         cursor < m.end) ||
        (boundary == MarkerBoundary::kCovering && m.begin <= cursor &&
         cursor < m.end);
    if (hit) {
      return &m;
    }
  }
  return nullptr;
}

std::optional<PasteMarkerSpan> FindValidPasteMarker(
    std::string_view text, std::size_t cursor, MarkerBoundary boundary,
    const std::map<std::size_t, std::string>& pastes) {
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(text, pastes);
  const PasteMarkerSpan* m = FindMarkerInSpans(markers, cursor, boundary);
  return m != nullptr ? std::optional<PasteMarkerSpan>{*m} : std::nullopt;
}

std::size_t LineStartFor(std::string_view text, std::size_t cursor) noexcept {
  cursor = std::min(cursor, text.size());
  if (cursor == 0) return 0;
  const std::size_t nl = text.rfind('\n', cursor - 1);
  return nl == std::string_view::npos ? 0 : nl + 1;
}

std::size_t LineEndFor(std::string_view text, std::size_t cursor) noexcept {
  const std::size_t nl = text.find('\n', std::min(cursor, text.size()));
  return nl == std::string_view::npos ? text.size() : nl;
}

std::size_t OffsetForColumn(std::string_view text, const EditorLine& line,
                            int column) {
  if (column <= 0) return line.begin;
  std::size_t index = line.begin;
  int width = 0;
  while (index < line.end) {
    const std::size_t next = NextCodepoint(text, index);
    const int glyph = DisplayWidth(text.substr(index, next - index));
    if (width + glyph > column) break;
    width += glyph;
    index = next;
  }
  return index;
}

std::size_t WordBoundary(std::string_view text, std::size_t cursor,
                         const std::vector<PasteMarkerSpan>& markers,
                         bool forward) {
  if (forward) {
    if (cursor >= text.size()) return text.size();
    const std::size_t limit = LineEndFor(text, cursor);
    if (cursor == limit) return cursor + 1;
    std::size_t pos = cursor;
    while (pos < limit &&
           FindMarkerInSpans(markers, pos, MarkerBoundary::kStartingAt) ==
               nullptr) {
      std::size_t next = pos;
      if (ClassifyCodepointAt(text, pos, &next) != WordCharClass::kWhitespace) {
        break;
      }
      pos = next;
    }
    if (pos >= limit) return limit;
    if (const auto* m =
            FindMarkerInSpans(markers, pos, MarkerBoundary::kStartingAt)) {
      return m->end;
    }
    std::size_t next = pos;
    const WordCharClass target = ClassifyCodepointAt(text, pos, &next);
    pos = next;
    while (pos < limit &&
           FindMarkerInSpans(markers, pos, MarkerBoundary::kStartingAt) ==
               nullptr) {
      if (ClassifyCodepointAt(text, pos, &next) != target) break;
      pos = next;
    }
    return pos;
  }

  if (cursor == 0) return 0;
  const std::size_t limit = LineStartFor(text, cursor);
  if (cursor == limit) return cursor - 1;
  std::size_t pos = cursor;
  while (pos > limit &&
         FindMarkerInSpans(markers, pos, MarkerBoundary::kEndingAt) ==
             nullptr) {
    const std::size_t prev = PreviousCodepoint(text, pos);
    if (ClassifyCodepointAt(text, prev) != WordCharClass::kWhitespace) break;
    pos = prev;
  }
  if (pos == limit) return limit;
  if (const auto* m =
          FindMarkerInSpans(markers, pos, MarkerBoundary::kEndingAt)) {
    return m->begin;
  }
  const std::size_t first_prev = PreviousCodepoint(text, pos);
  const WordCharClass target = ClassifyCodepointAt(text, first_prev);
  pos = first_prev;
  while (pos > limit &&
         FindMarkerInSpans(markers, pos, MarkerBoundary::kEndingAt) ==
             nullptr) {
    const std::size_t prev = PreviousCodepoint(text, pos);
    if (ClassifyCodepointAt(text, prev) != target) break;
    pos = prev;
  }
  return pos;
}

}  // namespace

int DisplayWidth(std::string_view text) { return VisibleWidth(text); }

EditorLayout LayoutEditor(std::string_view text, std::size_t cursor,
                          int wrap_width) {
  wrap_width = std::max(1, wrap_width);
  cursor = std::min(cursor, text.size());

  EditorLayout layout;
  std::size_t line_begin = 0;
  int line_width = 0;
  std::size_t index = 0;
  while (true) {
    if (index >= text.size() || text[index] == '\n') {
      layout.lines.push_back(
          EditorLine{.begin = line_begin, .end = index, .width = line_width});
      if (index >= text.size()) break;
      line_begin = ++index;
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
  visible_lines = std::max(1, visible_lines);
  total_lines = std::max(1, total_lines);
  const int max_scroll = std::max(0, total_lines - visible_lines);
  scroll = std::clamp(scroll, 0, max_scroll);
  if (cursor_line < scroll) scroll = cursor_line;
  if (cursor_line >= scroll + visible_lines) {
    scroll = cursor_line - visible_lines + 1;
  }
  return std::clamp(scroll, 0, max_scroll);
}

void PromptEditor::SnapCursor() {
  cursor_ = std::min(cursor_, text_.size());
  while (cursor_ > 0 && cursor_ < text_.size() &&
         pike::utf8::IsContinuationByte(
             static_cast<unsigned char>(text_[cursor_]))) {
    --cursor_;
  }
  if (const auto marker = FindValidPasteMarker(
          text_, cursor_, MarkerBoundary::kContaining, pastes_);
      marker.has_value()) {
    cursor_ = marker->begin;
  }
}

void PromptEditor::PruneOrphanedPastes() {
  if (pastes_.empty()) return;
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
  if (markers.empty()) return text_;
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
  if (deleted.empty()) return;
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
    top.text = prepend ? (std::move(deleted) + top.text) : (top.text + deleted);
    return;
  }
  if (kill_ring_.size() >= kMaxKillRingEntries) {
    kill_ring_.erase(kill_ring_.begin());
  }
  kill_ring_.push_back(
      KillEntry{.text = std::move(deleted), .pastes = std::move(entry_pastes)});
}

bool PromptEditor::DeleteRange(std::size_t begin, std::size_t end,
                               bool to_kill_ring, bool prepend_kill) {
  if (begin >= end || end > text_.size()) {
    ResetActionState();
    return false;
  }
  const bool accumulate = to_kill_ring && last_action_ == LastAction::kKill;
  PushUndoSnapshot();
  if (to_kill_ring) {
    PushKill(text_.substr(begin, end - begin), prepend_kill, accumulate);
  }
  text_.erase(begin, end - begin);
  cursor_ = begin;
  PruneOrphanedPastes();
  ResetActionState(to_kill_ring ? LastAction::kKill : LastAction::kNone);
  return true;
}

void PromptEditor::InsertTopKillEntry() {
  const std::string entry = MaterializeKillEntry(kill_ring_.back());
  const std::size_t begin = cursor_;
  text_.insert(begin, entry);
  cursor_ = begin + entry.size();
  yank_range_ = YankRange{.begin = begin, .end = cursor_};
  SnapCursor();
  last_action_ = LastAction::kYank;
}

std::string PromptEditor::MaterializeKillEntry(const KillEntry& entry) {
  if (entry.pastes.empty()) return entry.text;
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(entry.text, entry.pastes);
  if (markers.empty()) return entry.text;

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
    const std::string_view marker_sv =
        std::string_view{entry.text}.substr(m.begin, m.end - m.begin);
    if (resolved_id == m.id) {
      out.append(marker_sv);
    } else {
      const std::string old_prefix = "[paste #" + std::to_string(m.id);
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
  if (text != text_) PushUndoSnapshot();
  ResetActionState();
  pastes_.clear();
  paste_counter_ = 0;
  text_ = std::move(text);
  cursor_ = cursor == kEditorEnd ? text_.size() : cursor;
  SnapCursor();
}

void PromptEditor::Clear() {
  if (!text_.empty()) PushUndoSnapshot();
  text_.clear();
  cursor_ = 0;
  pastes_.clear();
  paste_counter_ = 0;
  ResetActionState();
}

void PromptEditor::InsertText(std::string_view text) {
  const std::string normalized = NormalizeEditorText(text);
  if (normalized.empty()) return;
  const bool has_newline = normalized.find('\n') != std::string::npos;
  const bool is_single_cp = NextCodepoint(normalized, 0) == normalized.size();
  const bool has_ws = ContainsHorizontalWhitespace(normalized);
  if (has_newline || (!is_single_cp && has_ws)) {
    PushUndoSnapshot();
    ResetActionState(LastAction::kNone);
  } else {
    if (has_ws || last_action_ != LastAction::kTypeWord) PushUndoSnapshot();
    ResetActionState(LastAction::kTypeWord);
  }
  text_.insert(cursor_, normalized);
  cursor_ += normalized.size();
}

void PromptEditor::InsertPaste(std::string_view text) {
  std::string normalized = NormalizeEditorText(text);
  if (normalized.empty()) return;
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
  if (cursor_ == 0) {
    ResetActionState();
    return false;
  }
  const auto marker =
      FindValidPasteMarker(text_, cursor_, MarkerBoundary::kEndingAt, pastes_);
  const std::size_t begin =
      marker.has_value() ? marker->begin : PreviousCodepoint(text_, cursor_);
  return DeleteRange(begin, cursor_, /*to_kill_ring=*/false,
                     /*prepend_kill=*/false);
}

bool PromptEditor::DeleteAtCursor() {
  if (cursor_ >= text_.size()) {
    ResetActionState();
    return false;
  }
  const auto marker = FindValidPasteMarker(
      text_, cursor_, MarkerBoundary::kStartingAt, pastes_);
  const std::size_t end =
      marker.has_value() ? marker->end : NextCodepoint(text_, cursor_);
  return DeleteRange(cursor_, end, /*to_kill_ring=*/false,
                     /*prepend_kill=*/false);
}

bool PromptEditor::EraseToLineStart() {
  return DeleteRange(LineStartFor(text_, cursor_), cursor_,
                     /*to_kill_ring=*/true, /*prepend_kill=*/true);
}

bool PromptEditor::EraseToLineEnd() {
  return DeleteRange(cursor_, LineEndFor(text_, cursor_),
                     /*to_kill_ring=*/true, /*prepend_kill=*/false);
}

bool PromptEditor::ErasePreviousWord() {
  const std::size_t begin = WordBoundary(
      text_, cursor_, FindValidPasteMarkers(text_, pastes_), /*forward=*/false);
  return DeleteRange(begin, cursor_, /*to_kill_ring=*/true,
                     /*prepend_kill=*/true);
}

bool PromptEditor::EraseNextWord() {
  const std::size_t end = WordBoundary(
      text_, cursor_, FindValidPasteMarkers(text_, pastes_), /*forward=*/true);
  return DeleteRange(cursor_, end, /*to_kill_ring=*/true,
                     /*prepend_kill=*/false);
}

bool PromptEditor::Yank() {
  if (kill_ring_.empty()) {
    ResetActionState();
    return false;
  }
  PushUndoSnapshot();
  InsertTopKillEntry();
  return true;
}

bool PromptEditor::YankPop() {
  if (last_action_ != LastAction::kYank || kill_ring_.size() <= 1 ||
      !yank_range_.has_value()) {
    return false;
  }
  const YankRange prev = *yank_range_;
  if (prev.begin > prev.end || prev.end > text_.size()) {
    return false;
  }
  PushUndoSnapshot();
  text_.erase(prev.begin, prev.end - prev.begin);
  cursor_ = prev.begin;
  PruneOrphanedPastes();
  std::rotate(kill_ring_.begin(), kill_ring_.end() - 1, kill_ring_.end());
  InsertTopKillEntry();
  return true;
}

bool PromptEditor::Undo() {
  ResetActionState();
  if (undo_stack_.empty()) return false;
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
  if (cursor_ == 0) return false;
  const auto marker =
      FindValidPasteMarker(text_, cursor_, MarkerBoundary::kEndingAt, pastes_);
  cursor_ =
      marker.has_value() ? marker->begin : PreviousCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveRight() {
  ResetActionState();
  if (cursor_ >= text_.size()) return false;
  const auto marker = FindValidPasteMarker(
      text_, cursor_, MarkerBoundary::kStartingAt, pastes_);
  cursor_ = marker.has_value() ? marker->end : NextCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveVisualLines(int wrap_width, int delta_lines) {
  ResetActionState();
  if (delta_lines == 0) return false;
  const EditorLayout layout = LayoutEditor(text_, cursor_, wrap_width);
  if (layout.lines.empty()) return false;
  const int current = static_cast<int>(layout.cursor_line);
  const int target_idx_signed = std::clamp(
      current + delta_lines, 0, static_cast<int>(layout.lines.size()) - 1);
  if (target_idx_signed == current) return false;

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
      candidate = next_line < layout.lines.size()
                      ? OffsetForColumn(text_, layout.lines[next_line],
                                        layout.cursor_column)
                      : marker->end;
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
  const std::size_t next = WordBoundary(
      text_, cursor_, FindValidPasteMarkers(text_, pastes_), /*forward=*/false);
  if (next == cursor_) return false;
  cursor_ = next;
  return true;
}

bool PromptEditor::MoveWordRight() {
  ResetActionState();
  const std::size_t next = WordBoundary(
      text_, cursor_, FindValidPasteMarkers(text_, pastes_), /*forward=*/true);
  if (next == cursor_) return false;
  cursor_ = next;
  return true;
}

bool PromptEditor::MoveHome() {
  ResetActionState();
  const std::size_t start = LineStartFor(text_, cursor_);
  if (start == cursor_) return false;
  cursor_ = start;
  return true;
}

bool PromptEditor::MoveEnd() {
  ResetActionState();
  const std::size_t end = LineEndFor(text_, cursor_);
  if (end == cursor_) return false;
  cursor_ = end;
  return true;
}

bool PromptEditor::JumpTo(std::string_view ch, bool forward) {
  ResetActionState();
  if (ch.empty() || (forward ? cursor_ >= text_.size() : cursor_ == 0)) {
    return false;
  }
  const std::string_view needle = ch.substr(0, NextCodepoint(ch, 0));
  const std::vector<PasteMarkerSpan> markers =
      FindValidPasteMarkers(text_, pastes_);
  std::size_t search_from = 0;
  if (forward) {
    const auto* m =
        FindMarkerInSpans(markers, cursor_, MarkerBoundary::kStartingAt);
    search_from = m != nullptr ? m->end : NextCodepoint(text_, cursor_);
  } else {
    search_from = cursor_ - 1;
  }

  while (true) {
    const std::size_t hit = forward ? text_.find(needle, search_from)
                                    : text_.rfind(needle, search_from);
    if (hit == std::string::npos) return false;
    if (const auto* m =
            FindMarkerInSpans(markers, hit, MarkerBoundary::kCovering)) {
      if (forward) {
        search_from = m->end;
        if (search_from >= text_.size()) return false;
      } else {
        if (m->begin == 0) return false;
        search_from = m->begin - 1;
      }
      continue;
    }
    cursor_ = hit;
    SnapCursor();
    return true;
  }
}

bool PromptEditor::JumpForward(std::string_view ch) {
  return JumpTo(ch, /*forward=*/true);
}

bool PromptEditor::JumpBackward(std::string_view ch) {
  return JumpTo(ch, /*forward=*/false);
}

bool PromptEditor::AtFirstVisualLine(int wrap_width) const {
  return LayoutEditor(text_, cursor_, wrap_width).cursor_line == 0;
}

bool PromptEditor::AtLastVisualLine(int wrap_width) const {
  const EditorLayout layout = LayoutEditor(text_, cursor_, wrap_width);
  return layout.cursor_line + 1 >= layout.lines.size();
}

}  // namespace pike::tui
