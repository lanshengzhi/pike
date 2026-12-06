#include "PromptEditor.hpp"

#include "TextLayout.hpp"
#include "Unicode.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui {
namespace {

enum class WordCharClass : std::uint8_t { kWhitespace = 0, kWord, kPunct };

WordCharClass ClassifyAt(std::string_view text, std::size_t idx,
                         std::size_t* next_out = nullptr) {
  const std::size_t next = NextCodepoint(text, idx);
  if (next_out) *next_out = next;
  if (next - idx == 1 && static_cast<unsigned char>(text[idx]) < 0x80) {
    const char c = text[idx];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      return WordCharClass::kWhitespace;
    }
    return std::string_view{"(){}[]<>.,;:'\"!?+-=*/\\|&%^$#@~`"}.find(c) !=
                   std::string_view::npos
               ? WordCharClass::kPunct
               : WordCharClass::kWord;
  }
  const auto d = DecodeUtf8(text.substr(idx, next - idx));
  if (d.bytes == 0 || d.codepoint < 0) return WordCharClass::kWord;
  switch (Category(d.codepoint)) {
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
      return WordCharClass::kPunct;
    default:
      return WordCharClass::kWord;
  }
}

std::string NormalizeEditorText(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '\r') {
      if (i + 1 < text.size() && text[i + 1] == '\n') continue;
      out.push_back('\n');
    } else if (c == '\t') {
      out.push_back(' ');
    } else if (const auto u = static_cast<unsigned char>(c);
               (u >= 0x20 || c == '\n') && u != 0x7F) {
      out.push_back(c);
    }
  }
  return out;
}

struct PasteSpan {
  std::size_t begin{0}, end{0}, id{0};
};

std::optional<PasteSpan> ParsePasteAt(std::string_view text,
                                      std::size_t pos) noexcept {
  constexpr std::string_view kPre = "[paste #";
  if (!text.substr(pos).starts_with(kPre)) return std::nullopt;
  std::size_t p = pos + kPre.size();
  const std::size_t is = p;
  while (p < text.size() && text[p] >= '0' && text[p] <= '9') ++p;
  const auto id = ParseIntExact<std::size_t>(text.substr(is, p - is));
  if (!id || *id == 0 || p >= text.size() || text[p] != ' ')
    return std::nullopt;
  ++p;
  std::string_view suf = " chars]";
  if (p < text.size() && text[p] == '+') {
    suf = " lines]";
    ++p;
  }
  const std::size_t cs = p;
  while (p < text.size() && text[p] >= '0' && text[p] <= '9') ++p;
  if (p == cs || !text.substr(p).starts_with(suf)) return std::nullopt;
  return PasteSpan{pos, p + suf.size(), *id};
}

std::vector<PasteSpan> FindPastes(
    std::string_view text, const std::map<std::size_t, std::string>& pastes) {
  std::vector<PasteSpan> out;
  if (pastes.empty()) return out;
  for (std::size_t pos = 0; pos < text.size();) {
    const auto b = text.find("[paste #", pos);
    if (b == std::string_view::npos) break;
    if (const auto sp = ParsePasteAt(text, b); sp && pastes.contains(sp->id)) {
      out.push_back(*sp);
      pos = sp->end;
    } else {
      pos = b + 1;
    }
  }
  return out;
}

enum class Boundary : std::uint8_t { kStart, kEnd, kInside, kCover };

const PasteSpan* FindSpan(const std::vector<PasteSpan>& spans, std::size_t cur,
                          Boundary b) noexcept {
  for (const auto& m : spans) {
    if ((b == Boundary::kStart && m.begin == cur) ||
        (b == Boundary::kEnd && m.end == cur) ||
        (b == Boundary::kInside && m.begin < cur && cur < m.end) ||
        (b == Boundary::kCover && m.begin <= cur && cur < m.end)) {
      return &m;
    }
  }
  return nullptr;
}

std::optional<PasteSpan> FindPaste(
    std::string_view text, std::size_t cur, Boundary b,
    const std::map<std::size_t, std::string>& pastes) {
  const auto spans = FindPastes(text, pastes);
  const auto* m = FindSpan(spans, cur, b);
  return m ? std::optional{*m} : std::nullopt;
}

std::size_t LineStart(std::string_view t, std::size_t c) noexcept {
  c = std::min(c, t.size());
  if (c == 0) return 0;
  const auto nl = t.rfind('\n', c - 1);
  return nl == std::string_view::npos ? 0 : nl + 1;
}
std::size_t LineEnd(std::string_view t, std::size_t c) noexcept {
  const auto nl = t.find('\n', std::min(c, t.size()));
  return nl == std::string_view::npos ? t.size() : nl;
}

std::size_t OffsetForCol(std::string_view text, const EditorLine& l, int col) {
  if (col <= 0) return l.begin;
  std::size_t idx = l.begin;
  int w = 0;
  while (idx < l.end) {
    const std::size_t nxt = NextCodepoint(text, idx);
    const int g = DisplayWidth(text.substr(idx, nxt - idx));
    if (w + g > col) break;
    w += g;
    idx = nxt;
  }
  return idx;
}

std::size_t WordBoundary(std::string_view text, std::size_t cur,
                         const std::vector<PasteSpan>& spans, bool fwd) {
  if (fwd ? (cur >= text.size()) : (cur == 0)) return fwd ? text.size() : 0;
  const std::size_t limit = fwd ? LineEnd(text, cur) : LineStart(text, cur);
  if (cur == limit) return fwd ? cur + 1 : cur - 1;
  const Boundary bnd = fwd ? Boundary::kStart : Boundary::kEnd;
  auto step = [&](std::size_t p) {
    return fwd ? NextCodepoint(text, p) : PreviousCodepoint(text, p);
  };
  auto cls_step = [&](std::size_t p) {
    return ClassifyAt(text, fwd ? p : PreviousCodepoint(text, p));
  };
  std::size_t pos = cur;
  while (pos != limit && !FindSpan(spans, pos, bnd) &&
         cls_step(pos) == WordCharClass::kWhitespace) {
    pos = step(pos);
  }
  if (pos == limit) return limit;
  if (const auto* m = FindSpan(spans, pos, bnd)) return fwd ? m->end : m->begin;
  const WordCharClass target = cls_step(pos);
  pos = step(pos);
  while (pos != limit && !FindSpan(spans, pos, bnd) &&
         cls_step(pos) == target) {
    pos = step(pos);
  }
  return pos;
}

}  // namespace

// ---- InputHistory ---------------------------------------------------------

void InputHistory::Add(std::string_view entry) {
  const auto tr = pike::TrimAscii(entry);
  if (tr.empty()) return;
  std::string val{tr.substr(0U, pike::utf8::SafeCutHead(tr, kMaxEntryBytes))};
  if (const auto it = std::find(entries_.begin(), entries_.end(), val);
      it != entries_.end()) {
    entries_.erase(it);
  }
  while (entries_.size() >= kMaxEntries) entries_.erase(entries_.begin());
  entries_.push_back(std::move(val));
}

void InputHistory::SeedFromRecords(const pike::session::ReadModelBase& base) {
  auto add_rec = [&](const pike::session::ReadRecord& rec) {
    if (const auto* p =
            std::get_if<pike::session::UserPromptRecord>(rec.record.get())) {
      Add(p->text);
    }
  };
  if (!base.lineage.empty()) {
    for (const auto* rec : pike::session::ActiveLineageRecords(base)) {
      add_rec(*rec);
    }
  } else {
    for (const auto& rec : base.records) add_rec(rec);
  }
}

void ResetHistoryCursor(HistoryCursor& c, const InputHistory& h) {
  c = {h.size(), {}, false};
}

std::optional<std::string> HistoryPrevious(const InputHistory& h,
                                           HistoryCursor& c,
                                           std::string_view cur) {
  if (h.empty()) return std::nullopt;
  if (!c.browsing) c = {h.size(), std::string{cur}, true};
  if (c.position == 0) return std::nullopt;
  return h.at(--c.position);
}

std::optional<std::string> HistoryNext(const InputHistory& h, HistoryCursor& c,
                                       std::string_view) {
  if (!c.browsing) return std::nullopt;
  if (c.position + 1 < h.size()) return h.at(++c.position);
  if (c.position + 1 == h.size()) {
    c.position = h.size();
    c.browsing = false;
    return c.draft;
  }
  return std::nullopt;
}

// ---- Layout & PromptEditor ------------------------------------------------

int DisplayWidth(std::string_view text) { return VisibleWidth(text); }

EditorLayout LayoutEditor(std::string_view text, std::size_t cursor,
                          int wrap_w) {
  wrap_w = std::max(1, wrap_w);
  cursor = std::min(cursor, text.size());
  EditorLayout layout;
  std::size_t lb = 0, idx = 0;
  int lw = 0;
  for (;;) {
    if (idx >= text.size() || text[idx] == '\n') {
      layout.lines.push_back({lb, idx, lw});
      if (idx >= text.size()) break;
      lb = ++idx;
      lw = 0;
      continue;
    }
    const std::size_t nxt = NextCodepoint(text, idx);
    const int g = DisplayWidth(text.substr(idx, nxt - idx));
    if (lw > 0 && lw + g > wrap_w) {
      layout.lines.push_back({lb, idx, lw});
      lb = idx;
      lw = 0;
      continue;
    }
    lw += g;
    idx = nxt;
  }
  for (std::size_t i = 0; i < layout.lines.size(); ++i) {
    if (cursor >= layout.lines[i].begin && cursor <= layout.lines[i].end) {
      layout.cursor_line = i;
    }
  }
  layout.cursor_column = DisplayWidth(
      text.substr(layout.lines[layout.cursor_line].begin,
                  cursor - layout.lines[layout.cursor_line].begin));
  return layout;
}

int AdjustEditorScroll(int scroll, int cursor_line, int visible_lines,
                       int total_lines) {
  visible_lines = std::max(1, visible_lines);
  const int max_s = std::max(0, std::max(1, total_lines) - visible_lines);
  scroll = std::clamp(scroll, 0, max_s);
  if (cursor_line < scroll) scroll = cursor_line;
  if (cursor_line >= scroll + visible_lines) {
    scroll = cursor_line - visible_lines + 1;
  }
  return std::clamp(scroll, 0, max_s);
}

void PromptEditor::SnapCursor() {
  cursor_ = std::min(cursor_, text_.size());
  while (cursor_ > 0 && cursor_ < text_.size() &&
         pike::utf8::IsContinuationByte(
             static_cast<unsigned char>(text_[cursor_]))) {
    --cursor_;
  }
  if (const auto m = FindPaste(text_, cursor_, Boundary::kInside, pastes_)) {
    cursor_ = m->begin;
  }
}

void PromptEditor::PruneOrphanedPastes() {
  if (pastes_.empty()) return;
  std::set<std::size_t> active;
  for (const auto& m : FindPastes(text_, pastes_)) active.insert(m.id);
  std::erase_if(pastes_,
                [&](const auto& e) { return !active.contains(e.first); });
}

std::string PromptEditor::ExpandedText() const {
  const auto spans = FindPastes(text_, pastes_);
  if (spans.empty()) return text_;
  std::string out;
  out.reserve(text_.size());
  std::size_t pos = 0;
  for (const auto& m : spans) {
    out.append(text_, pos, m.begin - pos);
    out.append(pastes_.at(m.id));
    pos = m.end;
  }
  return out.append(text_, pos, text_.size() - pos);
}

void PromptEditor::PushUndoSnapshot() {
  if (undo_stack_.size() >= kMaxUndoSnapshots) {
    undo_stack_.erase(undo_stack_.begin());
  }
  undo_stack_.push_back({text_, cursor_, pastes_, paste_counter_});
}

void PromptEditor::PushKill(std::string del, bool prepend, bool accum) {
  if (del.empty()) return;
  std::map<std::size_t, std::string> ep;
  for (const auto& m : FindPastes(del, pastes_)) {
    if (const auto it = pastes_.find(m.id); it != pastes_.end()) {
      ep.emplace(it->first, it->second);
    }
  }
  if (accum && !kill_ring_.empty()) {
    auto& top = kill_ring_.back();
    for (const auto& [id, p] : ep) top.pastes.insert_or_assign(id, p);
    top.text = prepend ? (std::move(del) + top.text) : (top.text + del);
    return;
  }
  if (kill_ring_.size() >= kMaxKillRingEntries) {
    kill_ring_.erase(kill_ring_.begin());
  }
  kill_ring_.push_back({std::move(del), std::move(ep)});
}

bool PromptEditor::DeleteRange(std::size_t begin, std::size_t end, bool to_kill,
                               bool prepend) {
  if (begin >= end || end > text_.size()) {
    ResetActionState();
    return false;
  }
  const bool accum = to_kill && last_action_ == LastAction::kKill;
  PushUndoSnapshot();
  if (to_kill) PushKill(text_.substr(begin, end - begin), prepend, accum);
  text_.erase(begin, end - begin);
  cursor_ = begin;
  PruneOrphanedPastes();
  ResetActionState(to_kill ? LastAction::kKill : LastAction::kNone);
  return true;
}

void PromptEditor::InsertTopKillEntry() {
  const std::string entry = MaterializeKillEntry(kill_ring_.back());
  const std::size_t b = cursor_;
  text_.insert(b, entry);
  cursor_ = b + entry.size();
  yank_range_ = {b, cursor_};
  SnapCursor();
  last_action_ = LastAction::kYank;
}

std::string PromptEditor::MaterializeKillEntry(const KillEntry& e) {
  if (e.pastes.empty()) return e.text;
  const auto spans = FindPastes(e.text, e.pastes);
  if (spans.empty()) return e.text;
  std::map<std::size_t, std::size_t> remap;
  std::string out;
  out.reserve(e.text.size());
  std::size_t pos = 0;
  for (const auto& m : spans) {
    out.append(e.text, pos, m.begin - pos);
    const std::string& payload = e.pastes.at(m.id);
    std::size_t rid = m.id;
    if (const auto rm = remap.find(m.id); rm != remap.end()) {
      rid = rm->second;
    } else if (const auto ex = pastes_.find(m.id); ex == pastes_.end()) {
      pastes_.emplace(m.id, payload);
      paste_counter_ = std::max(paste_counter_, m.id);
    } else if (ex->second != payload) {
      rid = ++paste_counter_;
      pastes_.emplace(rid, payload);
      remap.emplace(m.id, rid);
    }
    const auto sv = std::string_view{e.text}.substr(m.begin, m.end - m.begin);
    const std::string old_pre = "[paste #" + std::to_string(m.id);
    if (rid != m.id && sv.starts_with(old_pre)) {
      out += "[paste #" + std::to_string(rid);
      out.append(sv.substr(old_pre.size()));
    } else {
      out.append(sv);
    }
    pos = m.end;
  }
  return out.append(e.text, pos, e.text.size() - pos);
}

void PromptEditor::ResetActionState(LastAction next) {
  last_action_ = next;
  if (next != LastAction::kYank) yank_range_.reset();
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
  const std::string norm = NormalizeEditorText(text);
  if (norm.empty()) return;
  bool has_ws = false;
  for (std::size_t i = 0; i < norm.size();) {
    std::size_t nxt = i;
    if (ClassifyAt(norm, i, &nxt) == WordCharClass::kWhitespace) {
      has_ws = true;
      break;
    }
    i = nxt;
  }
  const bool multi_ws = norm.find('\n') != std::string::npos ||
                        (NextCodepoint(norm, 0) != norm.size() && has_ws);
  if (multi_ws) {
    PushUndoSnapshot();
    ResetActionState(LastAction::kNone);
  } else {
    if (has_ws || last_action_ != LastAction::kTypeWord) PushUndoSnapshot();
    ResetActionState(LastAction::kTypeWord);
  }
  text_.insert(cursor_, norm);
  cursor_ += norm.size();
}

void PromptEditor::InsertPaste(std::string_view text) {
  std::string norm = NormalizeEditorText(text);
  if (norm.empty()) return;
  PushUndoSnapshot();
  ResetActionState();
  const std::size_t lines =
      1 + static_cast<std::size_t>(std::count(norm.begin(), norm.end(), '\n'));
  const std::size_t chars = CountCodepoints(norm);
  if (lines <= 10 && chars <= 1000) {
    text_.insert(cursor_, norm);
    cursor_ += norm.size();
    return;
  }
  const std::size_t id = ++paste_counter_;
  const std::string marker = lines > 10
                                 ? ("[paste #" + std::to_string(id) + " +" +
                                    std::to_string(lines) + " lines]")
                                 : ("[paste #" + std::to_string(id) + " " +
                                    std::to_string(chars) + " chars]");
  pastes_.emplace(id, std::move(norm));
  text_.insert(cursor_, marker);
  cursor_ += marker.size();
}

bool PromptEditor::Backspace() {
  if (cursor_ == 0) {
    ResetActionState();
    return false;
  }
  const auto m = FindPaste(text_, cursor_, Boundary::kEnd, pastes_);
  return DeleteRange(m ? m->begin : PreviousCodepoint(text_, cursor_), cursor_,
                     false, false);
}

bool PromptEditor::DeleteAtCursor() {
  if (cursor_ >= text_.size()) {
    ResetActionState();
    return false;
  }
  const auto m = FindPaste(text_, cursor_, Boundary::kStart, pastes_);
  return DeleteRange(cursor_, m ? m->end : NextCodepoint(text_, cursor_), false,
                     false);
}

bool PromptEditor::EraseToLineStart() {
  return DeleteRange(LineStart(text_, cursor_), cursor_, true, true);
}
bool PromptEditor::EraseToLineEnd() {
  return DeleteRange(cursor_, LineEnd(text_, cursor_), true, false);
}
bool PromptEditor::ErasePreviousWord() {
  return DeleteRange(
      WordBoundary(text_, cursor_, FindPastes(text_, pastes_), false), cursor_,
      true, true);
}
bool PromptEditor::EraseNextWord() {
  return DeleteRange(
      cursor_, WordBoundary(text_, cursor_, FindPastes(text_, pastes_), true),
      true, false);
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
      !yank_range_ || yank_range_->begin > yank_range_->end ||
      yank_range_->end > text_.size()) {
    return false;
  }
  const auto prev = *yank_range_;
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
  auto snap = std::move(undo_stack_.back());
  undo_stack_.pop_back();
  text_ = std::move(snap.text);
  cursor_ = snap.cursor;
  pastes_ = std::move(snap.pastes);
  paste_counter_ = snap.paste_counter;
  SnapCursor();
  return true;
}

void PromptEditor::ReplaceRange(std::size_t begin, std::size_t end,
                                std::string_view rep, std::size_t off) {
  begin = std::min(begin, text_.size());
  end = std::min(std::max(end, begin), text_.size());
  PushUndoSnapshot();
  ResetActionState();
  text_.replace(begin, end - begin, rep);
  cursor_ =
      begin + (off == kEditorEnd ? rep.size() : std::min(off, rep.size()));
  PruneOrphanedPastes();
  SnapCursor();
}

bool PromptEditor::MoveLeft() {
  ResetActionState();
  if (cursor_ == 0) return false;
  const auto m = FindPaste(text_, cursor_, Boundary::kEnd, pastes_);
  cursor_ = m ? m->begin : PreviousCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveRight() {
  ResetActionState();
  if (cursor_ >= text_.size()) return false;
  const auto m = FindPaste(text_, cursor_, Boundary::kStart, pastes_);
  cursor_ = m ? m->end : NextCodepoint(text_, cursor_);
  return true;
}

bool PromptEditor::MoveVisualLines(int wrap_w, int delta) {
  ResetActionState();
  if (delta == 0) return false;
  const auto layout = LayoutEditor(text_, cursor_, wrap_w);
  if (layout.lines.empty()) return false;
  const int cur = static_cast<int>(layout.cursor_line);
  const int ti =
      std::clamp(cur + delta, 0, static_cast<int>(layout.lines.size()) - 1);
  if (ti == cur) return false;
  const std::size_t prev = cursor_, tidx = static_cast<std::size_t>(ti);
  std::size_t cand =
      OffsetForCol(text_, layout.lines[tidx], layout.cursor_column);
  if (const auto m = FindPaste(text_, cand, Boundary::kInside, pastes_)) {
    if (delta > 0 && m->begin < layout.lines[tidx].begin) {
      std::size_t nl = tidx + 1;
      while (nl < layout.lines.size() && layout.lines[nl].begin < m->end) ++nl;
      cand = nl < layout.lines.size()
                 ? OffsetForCol(text_, layout.lines[nl], layout.cursor_column)
                 : m->end;
    } else {
      cand = m->begin;
    }
  }
  cursor_ = cand;
  SnapCursor();
  return cursor_ != prev;
}

bool PromptEditor::MoveWordLeft() {
  ResetActionState();
  const auto n =
      WordBoundary(text_, cursor_, FindPastes(text_, pastes_), false);
  return std::exchange(cursor_, n) != n;
}
bool PromptEditor::MoveWordRight() {
  ResetActionState();
  const auto n = WordBoundary(text_, cursor_, FindPastes(text_, pastes_), true);
  return std::exchange(cursor_, n) != n;
}
bool PromptEditor::MoveHome() {
  ResetActionState();
  const auto n = LineStart(text_, cursor_);
  return std::exchange(cursor_, n) != n;
}
bool PromptEditor::MoveEnd() {
  ResetActionState();
  const auto n = LineEnd(text_, cursor_);
  return std::exchange(cursor_, n) != n;
}

bool PromptEditor::JumpTo(std::string_view ch, bool fwd) {
  ResetActionState();
  if (ch.empty() || (fwd ? cursor_ >= text_.size() : cursor_ == 0))
    return false;
  const auto needle = ch.substr(0, NextCodepoint(ch, 0));
  const auto spans = FindPastes(text_, pastes_);
  std::size_t from = fwd ? [&] {
    const auto* m = FindSpan(spans, cursor_, Boundary::kStart);
    return m ? m->end : NextCodepoint(text_, cursor_);
  }()
                         : cursor_ - 1;
  for (;;) {
    const auto hit = fwd ? text_.find(needle, from) : text_.rfind(needle, from);
    if (hit == std::string::npos) return false;
    if (const auto* m = FindSpan(spans, hit, Boundary::kCover)) {
      if (fwd) {
        from = m->end;
        if (from >= text_.size()) return false;
      } else {
        if (m->begin == 0) return false;
        from = m->begin - 1;
      }
      continue;
    }
    cursor_ = hit;
    SnapCursor();
    return true;
  }
}

bool PromptEditor::AtFirstVisualLine(int wrap_w) const {
  return LayoutEditor(text_, cursor_, wrap_w).cursor_line == 0;
}
bool PromptEditor::AtLastVisualLine(int wrap_w) const {
  const auto l = LayoutEditor(text_, cursor_, wrap_w);
  return l.cursor_line + 1 >= l.lines.size();
}

}  // namespace pike::tui
