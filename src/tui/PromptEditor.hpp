#pragma once

#include "pike/session/ReadModel.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

inline constexpr std::size_t kEditorEnd = std::string::npos;

[[nodiscard]] int DisplayWidth(std::string_view text);

struct EditorLine {
  std::size_t begin{0}, end{0};
  int width{0};
};

struct EditorLayout {
  std::vector<EditorLine> lines{};
  std::size_t cursor_line{0};
  int cursor_column{0};
};

[[nodiscard]] EditorLayout LayoutEditor(std::string_view text,
                                        std::size_t cursor, int wrap_width);
[[nodiscard]] int AdjustEditorScroll(int scroll, int cursor_line,
                                     int visible_lines, int total_lines);

// Process-local prompt history + browsing cursor (merged from InputHistory).
class InputHistory {
 public:
  static constexpr std::size_t kMaxEntries = 100;
  static constexpr std::size_t kMaxEntryBytes = 8192;

  void Add(std::string_view entry);
  void SeedFromRecords(const pike::session::ReadModelBase& base);
  [[nodiscard]] std::size_t size() const { return entries_.size(); }
  [[nodiscard]] const std::string& at(std::size_t index) const {
    return entries_[index];
  }
  [[nodiscard]] const std::vector<std::string>& entries() const {
    return entries_;
  }
  [[nodiscard]] bool empty() const { return entries_.empty(); }
  void Clear() { entries_.clear(); }

 private:
  std::vector<std::string> entries_{};
};

struct HistoryCursor {
  std::size_t position{0};
  std::string draft{};
  bool browsing{false};
};

void ResetHistoryCursor(HistoryCursor& cursor, const InputHistory& history);
[[nodiscard]] std::optional<std::string> HistoryPrevious(
    const InputHistory& history, HistoryCursor& cursor,
    std::string_view current_text);
[[nodiscard]] std::optional<std::string> HistoryNext(
    const InputHistory& history, HistoryCursor& cursor,
    std::string_view current_text);

class PromptEditor {
 public:
  [[nodiscard]] const std::string& text() const { return text_; }
  [[nodiscard]] std::string ExpandedText() const;
  [[nodiscard]] std::size_t cursor() const { return cursor_; }
  [[nodiscard]] bool empty() const { return text_.empty(); }

  void SetText(std::string text, std::size_t cursor = kEditorEnd);
  void Clear();
  void InsertText(std::string_view text);
  void InsertPaste(std::string_view text);
  void InsertNewline() { InsertText("\n"); }

  bool Backspace();
  bool DeleteAtCursor();
  bool EraseToLineStart();
  bool EraseToLineEnd();
  bool ErasePreviousWord();
  bool EraseNextWord();
  bool Yank();
  bool YankPop();
  bool Undo();
  void ReplaceRange(std::size_t begin, std::size_t end,
                    std::string_view replacement,
                    std::size_t cursor_offset = kEditorEnd);

  bool MoveLeft();
  bool MoveRight();
  bool MoveUp(int wrap_width) { return MoveVisualLines(wrap_width, -1); }
  bool MoveDown(int wrap_width) { return MoveVisualLines(wrap_width, 1); }
  bool MovePageUp(int wrap_width, int page_lines) {
    return MoveVisualLines(wrap_width, -std::max(1, page_lines));
  }
  bool MovePageDown(int wrap_width, int page_lines) {
    return MoveVisualLines(wrap_width, std::max(1, page_lines));
  }
  bool MoveWordLeft();
  bool MoveWordRight();
  bool MoveHome();
  bool MoveEnd();
  bool JumpForward(std::string_view ch) { return JumpTo(ch, true); }
  bool JumpBackward(std::string_view ch) { return JumpTo(ch, false); }
  bool JumpForward(char ch) { return JumpForward(std::string_view{&ch, 1}); }
  bool JumpBackward(char ch) { return JumpBackward(std::string_view{&ch, 1}); }

  [[nodiscard]] bool AtFirstVisualLine(int wrap_width) const;
  [[nodiscard]] bool AtLastVisualLine(int wrap_width) const;

 private:
  static constexpr std::size_t kMaxKillRingEntries = 60;
  static constexpr std::size_t kMaxUndoSnapshots = 200;

  enum class LastAction : std::uint8_t { kNone = 0, kKill, kYank, kTypeWord };
  struct YankRange {
    std::size_t begin{0}, end{0};
  };
  struct UndoSnapshot {
    std::string text{};
    std::size_t cursor{0};
    std::map<std::size_t, std::string> pastes{};
    std::size_t paste_counter{0};
  };
  struct KillEntry {
    std::string text{};
    std::map<std::size_t, std::string> pastes{};
  };

  void SnapCursor();
  void PruneOrphanedPastes();
  void PushUndoSnapshot();
  void PushKill(std::string deleted, bool prepend, bool accumulate);
  bool DeleteRange(std::size_t begin, std::size_t end, bool to_kill_ring,
                   bool prepend_kill);
  void InsertTopKillEntry();
  [[nodiscard]] std::string MaterializeKillEntry(const KillEntry& entry);
  void ResetActionState(LastAction next = LastAction::kNone);
  bool MoveVisualLines(int wrap_width, int delta_lines);
  bool JumpTo(std::string_view ch, bool forward);

  std::string text_{};
  std::size_t cursor_{0};
  std::map<std::size_t, std::string> pastes_{};
  std::size_t paste_counter_{0};
  std::vector<KillEntry> kill_ring_{};
  std::vector<UndoSnapshot> undo_stack_{};
  LastAction last_action_{LastAction::kNone};
  std::optional<YankRange> yank_range_{};
};

}  // namespace pike::tui
