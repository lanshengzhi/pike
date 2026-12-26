#include "PropertyTest.hpp"
#include "pike/tui/internal/FullscreenViewport.hpp"
#include "pike/tui/internal/TranscriptLayout.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// The operator's place in a transcript that is laid out again and again,
// against a model that knows text only. No two words are the same, so a word
// tells which row it is on in any layout.

namespace {

using namespace pike::test;
using pike::tui::FullscreenViewport;
using pike::tui::TranscriptBlock;
using pike::tui::TranscriptCard;
using pike::tui::TranscriptLayout;

struct ViewedMessage {
  std::string id{};
  std::string live_id{};
  std::vector<std::string> words{};
  bool is_prompt{false};
  bool is_card{false};  // A word a row. The first is its header.
  bool expanded{false};
};

TranscriptLayout LayOutMessages(const std::vector<ViewedMessage>& messages,
                                int width) {
  TranscriptLayout out{.width = width};
  for (const ViewedMessage& message : messages) {
    if (!out.lines.empty()) out.lines.emplace_back();
    TranscriptBlock block{.id = message.id,
                          .live_id = message.live_id,
                          .first_row = out.rows(),
                          .is_prompt = message.is_prompt};
    std::string row;
    for (const std::string& word : message.words) {
      const std::size_t columns = row.size() + 1 + word.size();
      if (!row.empty() &&
          (message.is_card || columns > static_cast<std::size_t>(width))) {
        out.lines.push_back(std::exchange(row, {}));
        if (message.is_card && !message.expanded) break;
      }
      row += (row.empty() ? "" : " ") + word;
    }
    if (!row.empty()) out.lines.push_back(std::move(row));
    block.rows = out.rows() - block.first_row;
    if (message.is_card) {
      block.card = TranscriptCard{.expanded = message.expanded,
                                  .header_rows = 1,
                                  .body_rows = block.rows - 1,
                                  .total_body_rows = block.rows - 1};
    }
    out.blocks.push_back(std::move(block));
  }
  return out;
}

std::string TrimRight(std::string text) {
  text.erase(text.find_last_not_of(' ') + 1);
  return text;
}

// The text of a screen row, without its colors and the scrollbar.
std::string PlainRow(std::string_view row) {
  std::string out;
  for (std::size_t at = 0; at < row.size();) {
    if (row[at] == '\x1b') {
      at = row.find('m', at) + 1;
    } else {
      out += row[at++];
    }
  }
  for (const std::string_view bar : {"│", "┃"}) {
    if (out.ends_with(bar)) out.erase(out.size() - bar.size());
  }
  return TrimRight(std::move(out));
}

std::string Between(std::string_view row, std::string_view open,
                    std::string_view close) {
  const std::size_t from = row.find(open);
  if (from == std::string_view::npos) return {};
  const std::size_t begin = from + open.size();
  return std::string{row.substr(begin, row.find(close, begin) - begin)};
}

enum class ViewOpKind : std::uint8_t {
  kOlder = 0,  // History is loaded above what is there.
  kPrompt,
  kCard,
  kWrite,   // More of an answer arrives.
  kCommit,  // That answer becomes a record.
  kFold,
  kWidth,
  kHeight,
  kScroll,
  kTop,
  kBottom,
  kJump,
  kSelect,
  kSelectNarrowed,  // The width changes before the button is up.
  kFind,
  kFindNext,
  kFindEnd,
  kCount,
};

struct ViewOp {
  ViewOpKind kind{ViewOpKind::kOlder};
  int a{0};
  int b{0};
};

constexpr std::array<std::string_view, 17> kViewOpNames = {
    "load older history",
    "add a prompt",
    "add a card",
    "write more of the answer",
    "commit the answer",
    "fold or unfold a card",
    "set the width",
    "set the height",
    "scroll",
    "go to the top",
    "go to the bottom",
    "jump to a prompt",
    "select",
    "select while the width changes",
    "find",
    "find the next",
    "close the search"};

constexpr std::array<int, 5> kViewWidths = {41, 12, 17, 25, 60};
constexpr std::array<int, 5> kViewHeights = {7, 4, 11, 24, 90};

class ViewedTranscript {
 public:
  ViewedTranscript() {
    for (int i = 0; i < 3; ++i) {
      Add({.id = "prompt", .is_prompt = true}, 2);
      Add({.id = "answer"}, 9);
      Add({.id = "card", .is_card = true, .expanded = i == 1}, 6);
    }
    (void)Redraw();
  }

  // Empty, or what went wrong.
  std::optional<std::string> Apply(const ViewOp& op) {
    const int a = op.a;
    switch (op.kind) {
      case ViewOpKind::kOlder:
        Add({.id = "older", .is_prompt = a % 2 == 0}, 1 + a % 12, true);
        return Redraw();
      case ViewOpKind::kPrompt:
        Commit();
        Add({.id = "prompt", .is_prompt = true}, 1 + a % 6);
        return Redraw();
      case ViewOpKind::kCard:
        Commit();
        Add({.id = "card", .is_card = true, .expanded = a % 2 == 0}, 2 + a % 8);
        return Redraw();
      case ViewOpKind::kWrite:
        if (!IsLive()) Add({.id = "live"}, 0);
        for (int i = 0; i <= a % 5; ++i) {
          messages_.back().words.push_back(NewWord());
        }
        return Redraw();
      case ViewOpKind::kCommit:
        Commit();
        // Both can come in one frame.
        if (a % 2 == 1) Add({.id = "older"}, 1 + a % 12, true);
        return Redraw();
      case ViewOpKind::kFold:
        if (const auto cards = Indices(&ViewedMessage::is_card);
            !cards.empty()) {
          ViewedMessage& card = messages_[cards[Pick(a, cards.size())]];
          card.expanded = !card.expanded;
        }
        return Redraw();
      case ViewOpKind::kWidth:
        return Redraw(
            std::exchange(width_, kViewWidths[Pick(a, kViewWidths.size())]));
      case ViewOpKind::kHeight:
        height_ = kViewHeights[Pick(a, kViewHeights.size())];
        return Redraw();
      case ViewOpKind::kScroll:
        viewport_.ScrollBy(a % 2 == 0 ? op.b % 20 : -(op.b % 20));
        return Scrolled(top_ + (a % 2 == 0 ? op.b % 20 : -(op.b % 20)));
      case ViewOpKind::kTop:
        viewport_.ScrollToTop();
        return Scrolled(0);
      case ViewOpKind::kBottom:
        viewport_.ScrollToBottom();
        return Scrolled(End());
      case ViewOpKind::kJump:
        return Jump(a % 3 == 0 ? 1 : -1);
      case ViewOpKind::kSelect:
        return Select(a, op.b);
      case ViewOpKind::kSelectNarrowed:
        return Select(a, op.b, kViewWidths[Pick(a + op.b, kViewWidths.size())]);
      case ViewOpKind::kFind:
        return Find(std::string(1, "abc"[a % 3]) +
                    (op.b % 2 == 0 ? "" : std::to_string(op.b % 10)));
      case ViewOpKind::kFindNext:
        return FindNext();
      case ViewOpKind::kFindEnd:
        viewport_.CloseSearch();
        if (search_ && held_) {
          following_ = true;
          held_ = false;
        }
        search_.reset();
        return Redraw();
      case ViewOpKind::kCount:
        break;
    }
    return std::nullopt;
  }

 private:
  // A row, told by the next word at or below it.
  struct Mark {
    std::string word{};
    int above{0};
  };
  // A character: its word, and which of that.
  struct Character {
    std::string word{};
    int number{0};
  };
  struct Selection {
    Character first{};
    Character last{};
    std::string text{};  // Without blanks.
  };
  struct Search {
    std::string query{};
    std::string current{};  // Empty when the match is not known.
  };

  static std::size_t Pick(int n, std::size_t size) {
    return static_cast<std::size_t>(n) % size;
  }

  std::string NewWord() {
    const int n = ++words_;
    return std::string(1, "abc"[n % 3]) + std::to_string(n) +
           std::string(Pick(n * 7, 5), '-');
  }

  void Add(ViewedMessage message, int words, bool on_top = false) {
    message.id += std::to_string(++ids_);
    for (int i = 0; i < words; ++i) message.words.push_back(NewWord());
    messages_.insert(on_top ? messages_.begin() : messages_.end(),
                     std::move(message));
  }

  bool IsLive() const { return messages_.back().id.starts_with("live"); }

  void Commit() {
    if (!IsLive()) return;
    messages_.back().live_id =
        std::exchange(messages_.back().id, "answer" + std::to_string(++ids_));
  }

  std::vector<std::size_t> Indices(bool ViewedMessage::* flag) const {
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < messages_.size(); ++i) {
      if (messages_[i].*flag) out.push_back(i);
    }
    return out;
  }

  int End() const { return std::max(0, layout_.rows() - height_); }

  std::string LineAt(int row) const {
    return row < layout_.rows() ? layout_.lines[static_cast<std::size_t>(row)]
                                : std::string{};
  }

  static std::string FirstWord(const std::string& line) {
    return line.substr(0, line.find(' '));
  }

  Mark MarkOf(int row) const {
    Mark mark;
    while (LineAt(row + mark.above).empty()) ++mark.above;
    mark.word = FirstWord(LineAt(row + mark.above));
    return mark;
  }

  std::optional<int> RowOf(const Mark& mark) const {
    const auto found = row_of_.find(mark.word);
    return found == row_of_.end() ? std::nullopt
                                  : std::optional{found->second - mark.above};
  }

  std::string TextBetween(int first, int first_col, int last,
                          int last_col) const {
    std::string out;
    for (int row = first; row <= last; ++row) {
      std::string line = LineAt(row);
      if (row == last)
        line = line.substr(0, static_cast<std::size_t>(last_col));
      if (row == first) {
        line.erase(0, static_cast<std::size_t>(first_col));
      }
      out += (row == first ? "" : "\n") + TrimRight(std::move(line));
    }
    return out;
  }

  // Draws a frame, and finds which rows of the transcript it shows.
  std::optional<std::string> Draw() {
    layout_ = viewport_.LayOutTranscript(width_, height_, [&](int width) {
      return LayOutMessages(messages_, width);
    });
    screen_.clear();
    (void)viewport_.ComposeTranscript(layout_, width_, height_, nullptr,
                                      screen_);
    row_of_.clear();
    for (int row = 0; row < layout_.rows(); ++row) {
      const std::string line = LineAt(row);
      for (std::size_t at = 0; at < line.size();) {
        const std::size_t end = std::min(line.find(' ', at), line.size());
        row_of_.emplace(line.substr(at, end - at), row);
        at = end + 1;
      }
    }
    int y = 0;
    while (PlainRow(screen_[static_cast<std::size_t>(y)]).empty()) {
      if (++y == height_) return "the screen is empty";
    }
    const auto row = RowOf(
        {.word = FirstWord(PlainRow(screen_[static_cast<std::size_t>(y)])),
         .above = y});
    if (!row || *row < 0) return "the screen shows something else";
    top_ = *row;
    for (y = 0; y < height_; ++y) {
      if (PlainRow(screen_[static_cast<std::size_t>(y)]) != LineAt(top_ + y)) {
        return "the screen is not one part of the transcript";
      }
    }
    return std::nullopt;
  }

  // Draws a changed transcript or another size, given the old width if that is
  // what changed.
  std::optional<std::string> Redraw(std::optional<int> old_width = {},
                                    bool check_selection = true) {
    const int old_layout_width = layout_.width;
    const bool showed_all = std::exchange(showed_all_, false);
    const bool resized = old_width && *old_width != width_;
    if (auto error = Draw()) return error;
    const int end = End();
    showed_all_ = end == 0;
    if (held_ && showed_all && end > 0 && !resized && !search_) {
      following_ = true;
      held_ = false;
    }
    const bool rewrapped = layout_.width != old_layout_width;
    if (rewrapped && !(resized_from_ && RowOf(*resized_from_))) {
      resized_from_ = on_top_;
    }
    const Mark& expected = rewrapped ? *resized_from_ : on_top_;
    if (following_) {
      if (top_ != end) return "the end is not followed";
    } else if (const auto row = RowOf(expected)) {
      if (top_ != std::min(*row, end)) {
        return "the row of " + expected.word + " is not on top any more";
      }
    } else {
      const TranscriptBlock& card = *layout_.Find(MessageOf(expected.word));
      if (top_ != end && layout_.BlockAt(top_) != &card) {
        return "the folded card is not on top any more";
      }
    }
    if (!following_) {
      held_ = top_ == end && (held_ || resized || search_);
      following_ = top_ == end && !held_;
    }
    if (following_ ||
        (resized_from_ &&
         std::min(RowOf(*resized_from_).value_or(-1), end) != top_)) {
      resized_from_.reset();
    }
    on_top_ = MarkOf(top_);
    if (!check_selection) return std::nullopt;
    if (auto error = CheckSelection()) return error;
    return CheckSearch();
  }

  // Draws after the operator moved to `row`.
  std::optional<std::string> Scrolled(int row) {
    const int before = top_;
    if (auto error = Draw()) return error;
    if (top_ != std::clamp(row, 0, End())) return "scrolled to another row";
    showed_all_ = End() == 0;
    following_ = top_ == End();
    held_ = false;
    if (top_ != before || following_) resized_from_.reset();
    on_top_ = MarkOf(top_);
    jumped_to_.clear();
    return CheckSelection();
  }

  std::string MessageOf(const std::string& word) const {
    for (const ViewedMessage& message : messages_) {
      if (std::find(message.words.begin(), message.words.end(), word) !=
          message.words.end()) {
        return message.id;
      }
    }
    return {};
  }

  std::optional<std::string> Jump(int direction) {
    std::vector<std::string> prompts;
    for (const std::size_t i : Indices(&ViewedMessage::is_prompt)) {
      prompts.push_back(messages_[i].words.front());
    }
    const auto row = [&](std::size_t i) { return row_of_.at(prompts[i]); };
    const int count = static_cast<int>(prompts.size());
    int expected = -1;
    const auto last = std::find(prompts.begin(), prompts.end(), jumped_to_);
    if (last != prompts.end() && prompts.back() == newest_prompt_ &&
        row_of_.at(*last) >= top_ && row_of_.at(*last) < top_ + height_) {
      expected = static_cast<int>(last - prompts.begin()) + direction;
    } else if (direction < 0) {
      // At the end, prompts on screen can still be above the operator.
      for (std::size_t i = 0; i < prompts.size(); ++i) {
        if (row(i) < top_) expected = static_cast<int>(i);
      }
      if (top_ == End() && row(prompts.size() - 1) > top_) expected = count - 1;
    } else if (End() == 0 || top_ < End()) {
      for (std::size_t i = prompts.size(); i-- > 0;) {
        if (row(i) > top_) expected = static_cast<int>(i);
      }
    }
    const auto jump = viewport_.JumpToPrompt(direction);
    if (expected < 0 || expected >= count) {
      if (jump) return "jumped to prompt " + std::to_string(jump->number);
      return Redraw();
    }
    if (!jump) return "no prompt to jump to";
    if (jump->number != expected + 1 || jump->count != count) {
      return "jumped to prompt " + std::to_string(jump->number) + "/" +
             std::to_string(jump->count) + ", not " +
             std::to_string(expected + 1) + "/" + std::to_string(count);
    }
    const std::string& prompt = prompts[static_cast<std::size_t>(expected)];
    auto error = Scrolled(row_of_.at(prompt));
    jumped_to_ = prompt;
    newest_prompt_ = prompts.back();
    return error;
  }

  static std::string WithoutBlanks(std::string text) {
    std::erase_if(text, [](char c) { return c == ' ' || c == '\n'; });
    return text;
  }

  // The first character from (row, col) on, or the last one before it.
  std::optional<Character> CharacterFrom(int row, int col) const {
    for (; row < layout_.rows(); ++row, col = 0) {
      const std::string line = LineAt(row);
      const std::size_t at =
          line.find_first_not_of(' ', static_cast<std::size_t>(col));
      if (at != std::string::npos) return CharacterAt(line, at);
    }
    return std::nullopt;
  }
  std::optional<Character> CharacterBefore(int row, int col) const {
    for (; row >= 0; --row, col = layout_.width) {
      const std::string line = LineAt(row);
      const std::size_t at =
          col == 0
              ? std::string::npos
              : line.find_last_not_of(' ', static_cast<std::size_t>(col) - 1);
      if (at != std::string::npos) return CharacterAt(line, at);
    }
    return std::nullopt;
  }
  static Character CharacterAt(const std::string& line, std::size_t at) {
    const std::size_t space = line.rfind(' ', at);
    const std::size_t begin = space == std::string::npos ? 0 : space + 1;
    return {.word = line.substr(begin, line.find(' ', begin) - begin),
            .number = static_cast<int>(at - begin)};
  }

  // Its row and column.
  std::optional<std::pair<int, int>> CellOf(const Character& c) const {
    const auto row = row_of_.find(c.word);
    if (row == row_of_.end()) return std::nullopt;
    const std::string line = " " + LineAt(row->second) + " ";
    return std::pair{
        row->second,
        static_cast<int>(line.find(" " + c.word + " ")) + c.number};
  }

  // Drags from one cell of the screen to another.
  std::optional<std::string> Select(int from, int to,
                                    std::optional<int> width = {}) {
    const int rows = std::min(height_, layout_.rows() - top_);
    const auto cell = [&](int n) {
      return std::pair{n / 64 % rows, n % 64 % layout_.width};
    };
    const auto pressed = cell(from);
    const auto released = cell(to);
    viewport_.BeginSelection(pressed.second, pressed.first);
    viewport_.UpdateSelection(released.second, released.first);
    const auto first = std::min(pressed, released);
    const auto last = std::max(pressed, released);
    const std::string text = TextBetween(top_ + first.first, first.second,
                                         top_ + last.first, last.second);
    const auto first_character =
        CharacterFrom(top_ + first.first, first.second);
    const auto last_character = CharacterBefore(top_ + last.first, last.second);
    selection_.reset();
    if (width) {
      if (auto error = Redraw(std::exchange(width_, *width), false)) {
        return error;
      }
    }
    const auto copied = viewport_.FinishSelection();
    if (first == last || WithoutBlanks(text).empty()) {
      viewport_.ClearSelection();
      if (copied && !WithoutBlanks(*copied).empty()) {
        return "copied from nothing";
      }
    } else {
      if (width ? WithoutBlanks(copied.value_or("")) != WithoutBlanks(text)
                : copied != text) {
        return "copied other text";
      }
      selection_ = Selection{.first = *first_character,
                             .last = *last_character,
                             .text = WithoutBlanks(text)};
    }
    return Redraw();
  }

  std::optional<std::string> CheckSelection() {
    const auto selected = viewport_.SelectedText();
    if (!selection_) {
      return selected ? std::optional<std::string>{"something is selected"}
                      : std::nullopt;
    }
    const std::string now = WithoutBlanks(selected.value_or(""));
    const auto first = CellOf(selection_->first);
    const auto last = CellOf(selection_->last);
    if (!first || !last ||
        WithoutBlanks(TextBetween(first->first, first->second, last->first,
                                  last->second + 1)) != selection_->text) {
      const std::string text = std::exchange(selection_, std::nullopt)->text;
      if (now.empty()) return std::nullopt;
      if (now != text) return "other text is selected";
      // The same text elsewhere will do.
      viewport_.ClearSelection();
      return Draw();
    }
    if (now != selection_->text) return "the selection is lost";
    for (int y = 0; y < height_; ++y) {
      const int row = top_ + y;
      const std::string shown =
          row < first->first || row > last->first
              ? std::string{}
              : TextBetween(row, row == first->first ? first->second : 0, row,
                            row == last->first ? last->second + 1 : width_);
      if (WithoutBlanks(Between(screen_[static_cast<std::size_t>(y)], "\x1b[7m",
                                "\x1b[27m")) != WithoutBlanks(shown)) {
        return "other text looks selected";
      }
    }
    return std::nullopt;
  }

  // Every match, from top to bottom.
  std::vector<std::string> Matches() const {
    std::vector<std::string> out;
    for (const ViewedMessage& message : messages_) {
      for (const std::string& word : message.words) {
        if (row_of_.contains(word) && word.starts_with(search_->query)) {
          out.push_back(word);
        }
      }
    }
    return out;
  }

  // The word that looks like the current match.
  std::string MarkedMatch() const {
    for (const std::string& row : screen_) {
      if (const std::string text = Between(row, "\x1b[1;7m", "\x1b[22;27m");
          !text.empty()) {
        // The rest of the word follows the match.
        const std::string plain = PlainRow(row);
        const std::string before =
            PlainRow(row.substr(0, row.find("\x1b[1;7m")));
        const std::size_t at =
            plain.find(text, before.empty() ? 0 : before.size());
        return plain.substr(at, plain.find(' ', at) - at);
      }
    }
    return {};
  }

  std::optional<std::string> Find(std::string query) {
    viewport_.ClearSelection();
    selection_.reset();
    if (!search_) viewport_.OpenSearch();
    const bool same = search_ && search_->query == query;
    // From the match that is shown, or else from the top row.
    int from = top_;
    bool known = true;
    if (search_ && row_of_.contains(search_->current)) {
      from = row_of_.at(search_->current);
    } else if (search_) {
      // The first match came or the shown one went with a new layout.
      known = Matches().empty();
    }
    if (!search_) search_ = Search{};
    search_->query = query;
    viewport_.SetSearchQuery(std::move(query));
    if (same) return Redraw();
    const auto matches = Matches();
    if (matches.empty()) {
      search_->current.clear();
      return Redraw();
    }
    const auto next = std::find_if(
        matches.begin(), matches.end(),
        [&](const auto& word) { return row_of_.at(word) >= from; });
    if (!known) return Found({});
    return Found(next == matches.end() ? matches.front() : *next);
  }

  std::optional<std::string> FindNext() {
    if (!search_) return std::nullopt;
    viewport_.ClearSelection();
    selection_.reset();
    const auto matches = Matches();
    viewport_.NextSearchMatch();
    if (matches.empty()) return Redraw();
    const auto at = std::find(matches.begin(), matches.end(), search_->current);
    if (at == matches.end()) return Found({});
    return Found(at + 1 == matches.end() ? matches.front() : *(at + 1));
  }

  // Draws after the search went to a match.
  std::optional<std::string> Found(const std::string& word) {
    const int before = top_;
    if (auto error = Draw()) return error;
    search_->current = MarkedMatch();
    if (search_->current.empty()) return "the match is not on screen";
    if (!word.empty() && search_->current != word) {
      return "found " + search_->current + ", not " + word;
    }
    if (top_ != before) resized_from_.reset();
    on_top_ = MarkOf(top_);
    following_ = false;
    held_ = top_ == End();
    jumped_to_.clear();
    return std::nullopt;
  }

  std::optional<std::string> CheckSearch() {
    if (!search_) return std::nullopt;
    const auto row = row_of_.find(search_->current);
    if (row == row_of_.end()) search_->current.clear();  // Folded away.
    if (selection_) return std::nullopt;                 // It may cover it.
    const std::string marked = MarkedMatch();
    if (search_->current.empty()) {
      search_->current = marked;
      return std::nullopt;
    }
    const bool visible = row->second >= top_ && row->second < top_ + height_;
    return marked == (visible ? search_->current : std::string{})
               ? std::nullopt
               : std::optional<std::string>{"the match moved to " + marked};
  }

  std::vector<ViewedMessage> messages_{};
  int words_{0};
  int ids_{0};
  int width_{kViewWidths[0]};
  int height_{kViewHeights[0]};

  FullscreenViewport viewport_{};
  TranscriptLayout layout_{};
  std::vector<std::string> screen_{};
  std::unordered_map<std::string, int> row_of_{};

  int top_{0};
  Mark on_top_{};
  // On top before the width changed. It is again when the width comes back.
  std::optional<Mark> resized_from_{};
  bool following_{true};
  // The end is on screen, but the operator did not go there.
  bool held_{false};
  bool showed_all_{false};
  std::string jumped_to_{};
  std::string newest_prompt_{};
  std::optional<Selection> selection_{};
  std::optional<Search> search_{};
};

property::Property<ViewOp> StaysOnItsText() {
  return {
      .generate =
          [](property::Rng& rng) {
            const auto kinds = static_cast<std::uint32_t>(ViewOpKind::kCount);
            return ViewOp{.kind = static_cast<ViewOpKind>(rng.Below(kinds)),
                          .a = static_cast<int>(rng.Below(1024)),
                          .b = static_cast<int>(rng.Below(1024))};
          },
      .run = [](const std::vector<ViewOp>& ops) -> std::optional<std::string> {
        ViewedTranscript transcript;
        for (const ViewOp& op : ops) {
          if (auto error = transcript.Apply(op)) return error;
        }
        return std::nullopt;
      },
      .print =
          [](const ViewOp& op) {
            return std::string{
                       kViewOpNames[static_cast<std::size_t>(op.kind)]} +
                   " " + std::to_string(op.a) + " " + std::to_string(op.b);
          },
      .simplify =
          [](const ViewOp& op) {
            std::vector<ViewOp> out;
            for (const int n : {0, 1, 2}) {
              if (n < op.a) out.push_back({op.kind, n, op.b});
              if (n < op.b) out.push_back({op.kind, op.a, n});
            }
            return out;
          },
  };
}

}  // namespace

TEST_CASE("Fullscreen viewport: every place stays on its text") {
  property::Check(StaysOnItsText(), {.runs = 400, .max_ops = 40});
}

TEST_CASE("Fullscreen viewport: no short sequence loses a place") {
  // Row 4, column 3 to the start of row 2 of the screen.
  const ViewOp select{ViewOpKind::kSelect, 4 * 64 + 3, 2 * 64};
  // The last prompt is on screen, and an answer is being written.
  const std::vector<ViewOp> start{{ViewOpKind::kWrite, 4},
                                  {ViewOpKind::kHeight, 2}};
  property::CheckExhaustive<ViewOp>(
      StaysOnItsText(),
      {{ViewOpKind::kOlder, 6},
       {ViewOpKind::kPrompt},
       {ViewOpKind::kWrite, 4},
       {ViewOpKind::kCommit, 1},
       {ViewOpKind::kFold, 1},
       {ViewOpKind::kWidth, 1},
       {ViewOpKind::kWidth, 0},
       {ViewOpKind::kHeight, 3},
       {ViewOpKind::kHeight, 0},
       {ViewOpKind::kScroll, 1, 5},
       {ViewOpKind::kJump, 1},
       select,
       {ViewOpKind::kSelectNarrowed, select.a, select.b},
       {ViewOpKind::kFind},
       {ViewOpKind::kFindEnd}},
      {.depth = 3}, start);
}

TEST_CASE("Fullscreen viewport: sequences that once lost a place") {
  const auto run = StaysOnItsText().run;
  // The width it was read at before is of no use once the end is followed.
  CHECK(run({{ViewOpKind::kTop},
             {ViewOpKind::kWidth, 4},
             {ViewOpKind::kOlder},
             {ViewOpKind::kHeight, 3},
             {ViewOpKind::kFind},
             {ViewOpKind::kWrite}}) == std::nullopt);
  // Nor once the card it was in is folded.
  CHECK(run({{ViewOpKind::kHeight, 2},
             {ViewOpKind::kFind},
             {ViewOpKind::kWidth, 4},
             {ViewOpKind::kFold, 1},
             {ViewOpKind::kWidth}}) == std::nullopt);
  // The blank row below a card stays there while the scrollbar comes and goes.
  CHECK(run({{ViewOpKind::kSelect, 0, 10 * 64 + 23},
             {ViewOpKind::kHeight, 3},
             {ViewOpKind::kFold, 1},
             {ViewOpKind::kFold, 1}}) == std::nullopt);
}

TEST_CASE("Fullscreen viewport: a scrollbar is dragged on as history loads") {
  FullscreenViewport viewport;
  std::vector<std::string> screen;
  // One row for each number from `first` to 400.
  const auto draw = [&](int first) {
    screen.clear();
    (void)viewport.ComposeTranscript(
        viewport.LayOutTranscript(20, 10,
                                  [&](int width) {
                                    TranscriptLayout out{.width = width};
                                    for (int n = first; n <= 400; ++n) {
                                      out.blocks.push_back(
                                          {.id = std::to_string(n),
                                           .first_row = out.rows(),
                                           .rows = 1});
                                      out.lines.push_back(std::to_string(n));
                                    }
                                    return out;
                                  }),
        20, 10, nullptr, screen);
    return PlainRow(screen.front());
  };
  REQUIRE(draw(361) == "391");
  // The thumb is at the end, three rows high.
  REQUIRE(viewport.IsOnScrollbar(19, 8));
  REQUIRE(viewport.BeginScrollbarDrag(19, 8));
  REQUIRE(draw(1) == "391");
  SUBCASE("without a jump while the pointer rests") {
    CHECK_FALSE(viewport.UpdateScrollbarDrag(8));
    CHECK(draw(1) == "391");
  }
  SUBCASE("a ninth of the way for each row") {
    CHECK_FALSE(viewport.UpdateScrollbarDrag(7));
    CHECK(draw(1) == "348");
    CHECK_FALSE(viewport.UpdateScrollbarDrag(8));
    CHECK(draw(1) == "391");
  }
  SUBCASE("to the top") {
    CHECK_FALSE(viewport.UpdateScrollbarDrag(-4));
    CHECK(draw(1) == "1");
  }
}

TEST_CASE("Fullscreen viewport: a card's own scrollbar scrolls the card") {
  FullscreenViewport viewport;
  std::vector<std::string> screen;
  int scrolled = 0;
  const auto draw = [&] {
    TranscriptLayout layout{.width = 20, .lines = {"before", "", "header"}};
    for (int i = 0; i < 5; ++i) layout.lines.emplace_back("body");
    layout.blocks = {{.id = "before", .first_row = 0, .rows = 1},
                     {.id = "card",
                      .first_row = 2,
                      .rows = 6,
                      .card = TranscriptCard{.expanded = true,
                                             .header_rows = 1,
                                             .body_rows = 5,
                                             .total_body_rows = 50,
                                             .scroll_top = scrolled,
                                             .scrollbar_col = 9}}};
    screen.clear();
    (void)viewport.ComposeTranscript(std::move(layout), 20, 10, nullptr,
                                     screen);
  };
  const auto drag_to = [&](int y) {
    const auto card = viewport.UpdateScrollbarDrag(y);
    if (card) {
      CHECK(card->record_id == "card");
      scrolled = card->offset;
      draw();
    }
    return card.has_value();
  };
  draw();
  CHECK_FALSE(viewport.BeginScrollbarDrag(9, 2));  // Its header.
  CHECK_FALSE(viewport.BeginScrollbarDrag(8, 4));
  SUBCASE("from its thumb") {
    REQUIRE(viewport.BeginScrollbarDrag(9, 3));
    CHECK_FALSE(drag_to(3));
    CHECK(drag_to(7));
    CHECK(scrolled == 45);
    CHECK(drag_to(3));
    CHECK(scrolled == 0);
  }
  SUBCASE("to a press beside its thumb") {
    REQUIRE(viewport.BeginScrollbarDrag(9, 7));
    CHECK(drag_to(7));
    CHECK(scrolled == 45);
  }
}

TEST_CASE("Fullscreen viewport: a click folds a card by its header") {
  FullscreenViewport viewport;
  std::vector<std::string> screen;
  const auto draw = [&](bool expanded) {
    screen.clear();
    (void)viewport.ComposeTranscript(
        {.width = 20,
         .lines = {"before", "", "header", "body", "", "after"},
         .blocks = {{.id = "before", .first_row = 0, .rows = 1},
                    {.id = "card",
                     .first_row = 2,
                     .rows = 2,
                     .card = TranscriptCard{.expanded = expanded,
                                            .header_rows = 1,
                                            .body_rows = 1,
                                            .total_body_rows = 1}},
                    {.id = "after", .first_row = 5, .rows = 1}}},
        20, 10, nullptr, screen);
  };
  draw(true);
  CHECK(viewport.FoldableCardAt(8, 0) == std::nullopt);
  CHECK(viewport.FoldableCardAt(8, 2) == "card");
  CHECK(viewport.FoldableCardAt(8, 3) == std::nullopt);
  // All of a folded one unfolds it.
  draw(false);
  CHECK(viewport.FoldableCardAt(8, 3) == "card");
  CHECK(viewport.FoldableCardAt(8, 4) == std::nullopt);
}

TEST_CASE("Fullscreen viewport: a selection ends with its row") {
  FullscreenViewport viewport;
  std::vector<std::string> screen;
  const auto draw = [&](int width, std::vector<std::string> lines) {
    const int rows = static_cast<int>(lines.size());
    screen.clear();
    (void)viewport.ComposeTranscript(
        {.width = width,
         .lines = std::move(lines),
         .blocks = {{.id = "text", .first_row = 0, .rows = rows}}},
        width, 10, nullptr, screen);
  };
  draw(20, {"one two three"});
  SUBCASE("dragged to the right") {
    viewport.BeginSelection(0, 0);
    viewport.UpdateSelection(7, 0);
  }
  SUBCASE("dragged to the left") {
    viewport.BeginSelection(7, 0);
    viewport.UpdateSelection(0, 0);
  }
  REQUIRE(viewport.FinishSelection() == "one two");
  // No line end after it, though the next word is on another row now.
  draw(8, {"one two", "three"});
  CHECK(viewport.SelectedText() == "one two");
}
