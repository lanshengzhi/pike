#include "OverlayController.hpp"

#include "PromptEditor.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tui::detail {
namespace {

constexpr double kTierNameScore = 0.0;
constexpr double kTierTextScore = 1'000'000.0;
constexpr double kTierFuzzyScore = 2'000'000.0;
constexpr std::size_t kMaxRegexPatternLen = 512;
constexpr std::size_t kMaxRegexStates = 4096;
constexpr int kMaxRegexRepeat = 64;
constexpr int kMaxRegexDepth = 64;

char ToLowerAsciiChar(char c) noexcept {
  return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

bool IsAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
         c == '\v';
}

std::string TrimLocal(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && IsAsciiSpace(text[begin])) {
    ++begin;
  }
  while (end > begin && IsAsciiSpace(text[end - 1])) {
    --end;
  }
  return std::string{text.substr(begin, end - begin)};
}

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(ToLowerAsciiChar(c));
  }
  return out;
}

std::string NormalizeWhitespaceLower(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool pending_space = false;
  for (const char c : text) {
    if (IsAsciiSpace(c)) {
      if (!out.empty()) {
        pending_space = true;
      }
    } else {
      if (pending_space) {
        out.push_back(' ');
        pending_space = false;
      }
      out.push_back(ToLowerAsciiChar(c));
    }
  }
  return out;
}

std::string ShortenHomePathLocal(std::string_view path) {
  const char* home = std::getenv("HOME");
  if (home != nullptr && home[0] != '\0') {
    const std::string_view h{home};
    if (path == h) {
      return "~";
    }
    if (path.size() > h.size() && path.starts_with(h) &&
        path[h.size()] == '/') {
      return "~" + std::string{path.substr(h.size())};
    }
  }
  return std::string{path};
}

std::string CanonicalPathKey(std::string_view path) {
  if (path.empty()) {
    return {};
  }
  std::error_code ec;
  std::filesystem::path p{path};
  std::filesystem::path canon = std::filesystem::weakly_canonical(p, ec);
  if (ec) {
    canon = p.lexically_normal();
  }
  std::string out = canon.string();
  while (out.size() > 1 && out.back() == '/') {
    out.pop_back();
  }
  return out;
}

bool IsActiveSession(const pike::session::SessionSummary& summary,
                     std::string_view current_path,
                     std::string_view current_id) {
  if (!current_path.empty() && !summary.path.empty()) {
    return CanonicalPathKey(summary.path) == CanonicalPathKey(current_path);
  }
  return !current_id.empty() && summary.session_id == current_id;
}

std::string FormatRelativeAge(std::int64_t timestamp_ms, std::int64_t now_ms) {
  if (timestamp_ms <= 0 || now_ms <= timestamp_ms) {
    return "now";
  }
  const std::int64_t diff_ms = now_ms - timestamp_ms;
  const std::int64_t diff_mins = diff_ms / 60'000;
  if (diff_mins < 1) return "now";
  if (diff_mins < 60) return std::to_string(diff_mins) + "m";
  const std::int64_t diff_hours = diff_ms / 3'600'000;
  if (diff_hours < 24) return std::to_string(diff_hours) + "h";
  const std::int64_t diff_days = diff_ms / 86'400'000;
  if (diff_days < 7) return std::to_string(diff_days) + "d";
  if (diff_days < 30) return std::to_string(diff_days / 7) + "w";
  if (diff_days < 365) return std::to_string(diff_days / 30) + "mo";
  return std::to_string(diff_days / 365) + "y";
}

std::string CompactTailPath(std::string_view raw_path, int max_width) {
  const std::string shortened =
      SanitizeUntrustedOneLine(ShortenHomePathLocal(raw_path));
  if (max_width <= 0 || VisibleWidth(shortened) <= max_width) {
    return shortened;
  }
  if (max_width <= 3) {
    return TruncateToWidth(shortened, max_width, "");
  }
  const int target_tail = max_width - 3;
  std::size_t pos = shortened.size();
  while (pos > 0) {
    const std::size_t prev = PreviousCodepoint(shortened, pos);
    if (VisibleWidth(std::string_view{shortened}.substr(prev)) > target_tail) {
      break;
    }
    pos = prev;
  }
  return "..." + shortened.substr(pos);
}

bool IsWordCharForErase(char c) noexcept {
  const unsigned char uc = static_cast<unsigned char>(c);
  return uc >= 0x80 || std::isalnum(uc) != 0 || c == '_';
}

bool EraseLastWordFromBuffer(std::string& buffer) {
  if (buffer.empty()) {
    return false;
  }
  std::size_t pos = buffer.size();
  while (pos > 0) {
    const std::size_t prev = PreviousCodepoint(buffer, pos);
    if (pos - prev == 1 && IsAsciiSpace(buffer[prev])) {
      pos = prev;
    } else {
      break;
    }
  }
  if (pos > 0) {
    const std::size_t first_prev = PreviousCodepoint(buffer, pos);
    const bool word_class =
        (pos - first_prev > 1) || IsWordCharForErase(buffer[first_prev]);
    pos = first_prev;
    while (pos > 0) {
      const std::size_t prev = PreviousCodepoint(buffer, pos);
      const bool same_class =
          (pos - prev > 1) || IsWordCharForErase(buffer[prev]);
      if (same_class != word_class ||
          (pos - prev == 1 && IsAsciiSpace(buffer[prev]))) {
        break;
      }
      pos = prev;
    }
  }
  buffer.resize(pos);
  return true;
}

bool ApplyLineBufferEdit(std::string& buffer, const InputEvent& event,
                         const KeybindingsManager& keybindings) {
  if (event.key == Key::kCtrlU) {
    if (buffer.empty()) return false;
    buffer.clear();
    return true;
  }
  if (event.key == Key::kCtrlW ||
      (event.key == Key::kBackspace && (event.alt || event.ctrl)) ||
      keybindings.Matches(event, "tui.editor.deleteWordBackward")) {
    return EraseLastWordFromBuffer(buffer);
  }
  if (event.key == Key::kBackspace && !event.ctrl && !event.alt) {
    if (buffer.empty()) return false;
    buffer.resize(PreviousCodepoint(buffer, buffer.size()));
    return true;
  }
  if (event.key == Key::kPaste) {
    const std::string one = OneLine(event.text);
    if (one.empty()) return false;
    buffer += one;
    return true;
  }
  if (event.key == Key::kText && !event.alt && !event.ctrl) {
    buffer += event.text;
    return true;
  }
  return false;
}

// ---- Noexcept Thompson NFA regex engine for `re:<pattern>` ---------------

struct CharBitmap {
  std::array<std::uint64_t, 4> words{};

  void Set(unsigned char b) noexcept {
    words[b >> 6U] |= (std::uint64_t{1} << (b & 63U));
  }

  void SetCaseInsensitive(unsigned char b) noexcept {
    Set(b);
    if (b >= 'a' && b <= 'z') Set(static_cast<unsigned char>(b - 'a' + 'A'));
    if (b >= 'A' && b <= 'Z') Set(static_cast<unsigned char>(b - 'A' + 'a'));
  }

  [[nodiscard]] bool Test(unsigned char b) const noexcept {
    return (words[b >> 6U] & (std::uint64_t{1} << (b & 63U))) != 0;
  }

  template <typename Pred>
  void AddMatching(Pred pred, bool invert) noexcept {
    for (int i = 0; i < 256; ++i) {
      if (pred(i) != invert) {
        Set(static_cast<unsigned char>(i));
      }
    }
  }

  bool AddEscapeClass(char esc) noexcept {
    switch (esc) {
      case 'd':
      case 'D':
        AddMatching([](int c) { return c >= '0' && c <= '9'; }, esc == 'D');
        return true;
      case 'w':
      case 'W':
        AddMatching(
            [](int c) {
              return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '_';
            },
            esc == 'W');
        return true;
      case 's':
      case 'S':
        AddMatching([](int c) { return IsAsciiSpace(static_cast<char>(c)); },
                    esc == 'S');
        return true;
      default:
        return false;
    }
  }
};

struct NfaState {
  enum class Op : std::uint8_t {
    kSplit = 0,
    kMatch,
    kLiteral,
    kDot,
    kClass,
    kAnchorStart,
    kAnchorEnd,
  };

  Op op{Op::kMatch};
  char ch{0};
  bool negated{false};
  int out{-1};
  int out1{-1};
  CharBitmap bitmap{};
};

struct PatchSlot {
  int state{-1};
  bool out1{false};
};

class CompiledRegex {
 public:
  bool Compile(std::string_view pattern, std::string& error_out) {
    states_.clear();
    start_ = -1;
    error_out.clear();
    if (pattern.empty()) {
      error_out = "Empty regex";
      return false;
    }
    if (pattern.size() > kMaxRegexPatternLen) {
      error_out = "Regex pattern too long";
      return false;
    }
    pattern_ = pattern;
    pos_ = 0;
    error_.clear();
    Frag frag = ParseAlt(0);
    if (!error_.empty()) {
      error_out = error_;
      states_.clear();
      return false;
    }
    if (pos_ != pattern_.size()) {
      error_out = "Unexpected ')' in regex";
      states_.clear();
      return false;
    }
    const int match_idx = AddState(NfaState{.op = NfaState::Op::kMatch});
    if (match_idx < 0) {
      error_out = error_;
      states_.clear();
      return false;
    }
    Patch(frag.outs, match_idx);
    start_ = frag.start;
    return true;
  }

  [[nodiscard]] bool Match(std::string_view text) const {
    if (start_ < 0 || states_.empty()) {
      return false;
    }
    std::vector<std::uint32_t> visited(states_.size(), 0);
    std::vector<int> cur;
    std::vector<int> next;
    std::vector<int> stack;
    cur.reserve(states_.size());
    next.reserve(states_.size());
    stack.reserve(states_.size());
    std::uint32_t gen = 1;

    auto add_epsilon = [&](std::vector<int>& target, int state_id,
                           std::size_t text_pos) {
      if (state_id < 0) return;
      stack.assign(1, state_id);
      while (!stack.empty()) {
        const int id = stack.back();
        stack.pop_back();
        if (id < 0 || static_cast<std::size_t>(id) >= states_.size() ||
            visited[static_cast<std::size_t>(id)] == gen) {
          continue;
        }
        visited[static_cast<std::size_t>(id)] = gen;
        const NfaState& st = states_[static_cast<std::size_t>(id)];
        if (st.op == NfaState::Op::kSplit) {
          stack.push_back(st.out1);
          stack.push_back(st.out);
        } else if (st.op == NfaState::Op::kAnchorStart) {
          if (text_pos == 0) stack.push_back(st.out);
        } else if (st.op == NfaState::Op::kAnchorEnd) {
          if (text_pos == text.size()) stack.push_back(st.out);
        } else {
          target.push_back(id);
        }
      }
    };

    for (std::size_t i = 0; i <= text.size(); ++i) {
      ++gen;
      if (gen == 0) {
        std::fill(visited.begin(), visited.end(), 0);
        gen = 1;
      }
      add_epsilon(cur, start_, i);
      for (const int id : cur) {
        if (states_[static_cast<std::size_t>(id)].op == NfaState::Op::kMatch) {
          return true;
        }
      }
      if (i == text.size()) {
        break;
      }
      next.clear();
      ++gen;
      if (gen == 0) {
        std::fill(visited.begin(), visited.end(), 0);
        gen = 1;
      }
      const unsigned char uc = static_cast<unsigned char>(text[i]);
      const char lower = ToLowerAsciiChar(text[i]);
      for (const int id : cur) {
        const NfaState& st = states_[static_cast<std::size_t>(id)];
        bool matched = false;
        if (st.op == NfaState::Op::kLiteral) {
          matched = (lower == st.ch);
        } else if (st.op == NfaState::Op::kDot) {
          matched = (text[i] != '\n' && text[i] != '\r');
        } else if (st.op == NfaState::Op::kClass) {
          matched = st.bitmap.Test(uc) != st.negated;
        }
        if (matched) {
          add_epsilon(next, st.out, i + 1);
        }
      }
      cur.swap(next);
    }
    return false;
  }

 private:
  struct Frag {
    int start{-1};
    std::vector<PatchSlot> outs{};
  };

  int AddState(const NfaState& st) {
    if (states_.size() >= kMaxRegexStates) {
      if (error_.empty()) error_ = "Regex too complex";
      return -1;
    }
    states_.push_back(st);
    return static_cast<int>(states_.size() - 1);
  }

  Frag MakeSingleStateFrag(const NfaState& st) {
    const int idx = AddState(st);
    if (idx < 0) return {};
    return Frag{.start = idx, .outs = {PatchSlot{.state = idx, .out1 = false}}};
  }

  void Patch(const std::vector<PatchSlot>& outs, int target) {
    for (const PatchSlot& slot : outs) {
      if (slot.state >= 0 &&
          static_cast<std::size_t>(slot.state) < states_.size()) {
        NfaState& st = states_[static_cast<std::size_t>(slot.state)];
        if (slot.out1) {
          st.out1 = target;
        } else {
          st.out = target;
        }
      }
    }
  }

  Frag ConcatFrags(Frag a, Frag b) {
    if (!error_.empty()) return {};
    if (a.start < 0) return b;
    if (b.start < 0) return a;
    Patch(a.outs, b.start);
    return Frag{.start = a.start, .outs = std::move(b.outs)};
  }

  Frag CloneSubgraph(const Frag& orig, int begin_state, int end_state) {
    if (!error_.empty()) return {};
    const int count = end_state - begin_state;
    if (states_.size() + static_cast<std::size_t>(count) > kMaxRegexStates) {
      error_ = "Regex too complex";
      return {};
    }
    const int delta = static_cast<int>(states_.size()) - begin_state;
    for (int i = begin_state; i < end_state; ++i) {
      NfaState copy = states_[static_cast<std::size_t>(i)];
      if (copy.out >= begin_state) copy.out += delta;
      if (copy.out1 >= begin_state) copy.out1 += delta;
      states_.push_back(copy);
    }
    Frag cloned{.start = orig.start + delta};
    cloned.outs.reserve(orig.outs.size());
    for (const PatchSlot& slot : orig.outs) {
      cloned.outs.push_back(
          PatchSlot{.state = slot.state + delta, .out1 = slot.out1});
    }
    return cloned;
  }

  Frag WrapOptional(Frag frag) {
    const int sp = AddState(
        NfaState{.op = NfaState::Op::kSplit, .out = frag.start, .out1 = -1});
    if (sp < 0) return {};
    frag.outs.push_back(PatchSlot{.state = sp, .out1 = true});
    return Frag{.start = sp, .outs = std::move(frag.outs)};
  }

  Frag WrapRepeat(Frag frag, bool allow_empty) {
    const int sp = AddState(
        NfaState{.op = NfaState::Op::kSplit, .out = frag.start, .out1 = -1});
    if (sp < 0) return {};
    Patch(frag.outs, sp);
    return Frag{.start = allow_empty ? sp : frag.start,
                .outs = {PatchSlot{.state = sp, .out1 = true}}};
  }

  Frag ParseAlt(int depth) {
    if (depth > kMaxRegexDepth) {
      error_ = "Regex nesting too deep";
      return {};
    }
    Frag left = ParseConcat(depth);
    while (error_.empty() && pos_ < pattern_.size() && pattern_[pos_] == '|') {
      ++pos_;
      Frag right = ParseConcat(depth);
      if (!error_.empty()) return {};
      const int sp = AddState(NfaState{
          .op = NfaState::Op::kSplit, .out = left.start, .out1 = right.start});
      if (sp < 0) return {};
      left.outs.insert(left.outs.end(), right.outs.begin(), right.outs.end());
      left.start = sp;
    }
    return left;
  }

  bool TryParseBracedQuantifier(int& min_rep, int& max_rep, bool& unbounded) {
    if (pos_ >= pattern_.size() || pattern_[pos_] != '{') return false;
    std::size_t p = pos_ + 1;
    auto read_uint = [&](int& out) -> bool {
      if (p >= pattern_.size() || pattern_[p] < '0' || pattern_[p] > '9') {
        return false;
      }
      int v = 0;
      while (p < pattern_.size() && pattern_[p] >= '0' && pattern_[p] <= '9') {
        if (v <= kMaxRegexRepeat) v = v * 10 + (pattern_[p] - '0');
        ++p;
      }
      out = v;
      return true;
    };
    int m = 0;
    if (!read_uint(m)) return false;
    if (p < pattern_.size() && pattern_[p] == '}') {
      pos_ = p + 1;
      min_rep = max_rep = m;
      unbounded = false;
      return true;
    }
    if (p >= pattern_.size() || pattern_[p] != ',') return false;
    ++p;
    if (p < pattern_.size() && pattern_[p] == '}') {
      pos_ = p + 1;
      min_rep = max_rep = m;
      unbounded = true;
      return true;
    }
    int n = 0;
    if (!read_uint(n) || p >= pattern_.size() || pattern_[p] != '}') {
      return false;
    }
    pos_ = p + 1;
    min_rep = m;
    max_rep = n;
    unbounded = false;
    return true;
  }

  Frag ApplyRepeatBounds(Frag atom, int atom_begin, int atom_end, int min_rep,
                         int max_rep, bool unbounded) {
    if (min_rep > kMaxRegexRepeat ||
        (!unbounded && max_rep > kMaxRegexRepeat)) {
      error_ = "Regex quantifier bound too large";
      return {};
    }
    if (!unbounded && max_rep < min_rep) {
      error_ = "Regex quantifier out of order";
      return {};
    }
    if (min_rep == 0 && !unbounded && max_rep == 0) {
      return MakeSingleStateFrag(NfaState{.op = NfaState::Op::kSplit});
    }
    Frag result;
    bool used_orig = false;
    auto next_copy = [&]() -> Frag {
      if (!used_orig) {
        used_orig = true;
        return atom;
      }
      return CloneSubgraph(atom, atom_begin, atom_end);
    };
    for (int i = 0; i < min_rep && error_.empty(); ++i) {
      result = ConcatFrags(std::move(result), next_copy());
    }
    if (!error_.empty()) return {};
    if (unbounded) {
      return ConcatFrags(std::move(result), WrapRepeat(next_copy(), true));
    }
    for (int i = min_rep; i < max_rep && error_.empty(); ++i) {
      result = ConcatFrags(std::move(result), WrapOptional(next_copy()));
    }
    return result;
  }

  Frag ParseConcat(int depth) {
    Frag acc;
    while (pos_ < pattern_.size() && pattern_[pos_] != '|' &&
           pattern_[pos_] != ')') {
      const char ch = pattern_[pos_];
      if (ch == '*' || ch == '+' || ch == '?') {
        error_ = "Nothing to repeat in regex";
        return {};
      }
      if (ch == '{') {
        int m = 0, n = 0;
        bool unb = false;
        const std::size_t saved = pos_;
        if (TryParseBracedQuantifier(m, n, unb)) {
          error_ = "Nothing to repeat in regex";
          return {};
        }
        pos_ = saved;
      }
      bool repeatable = true;
      const int atom_begin = static_cast<int>(states_.size());
      Frag atom = ParseAtom(depth, repeatable);
      if (!error_.empty()) return {};
      const int atom_end = static_cast<int>(states_.size());

      if (pos_ < pattern_.size()) {
        const char q = pattern_[pos_];
        if (q == '*' || q == '+' || q == '?') {
          if (!repeatable) {
            error_ = "Nothing to repeat in regex";
            return {};
          }
          ++pos_;
          if (pos_ < pattern_.size() && pattern_[pos_] == '?') ++pos_;
          atom = (q == '?') ? WrapOptional(std::move(atom))
                            : WrapRepeat(std::move(atom), q == '*');
        } else if (q == '{') {
          int min_rep = 0, max_rep = 0;
          bool unbounded = false;
          const std::size_t saved = pos_;
          if (TryParseBracedQuantifier(min_rep, max_rep, unbounded)) {
            if (!repeatable) {
              error_ = "Nothing to repeat in regex";
              return {};
            }
            if (pos_ < pattern_.size() && pattern_[pos_] == '?') ++pos_;
            atom = ApplyRepeatBounds(std::move(atom), atom_begin, atom_end,
                                     min_rep, max_rep, unbounded);
          } else {
            pos_ = saved;
          }
        }
      }
      if (!error_.empty()) return {};
      acc = ConcatFrags(std::move(acc), std::move(atom));
    }
    return acc.start < 0
               ? MakeSingleStateFrag(NfaState{.op = NfaState::Op::kSplit})
               : acc;
  }

  bool ReadEscapeSequence(CharBitmap& bitmap, bool& is_single,
                          unsigned char& single) {
    if (pos_ >= pattern_.size()) {
      error_ = "Trailing backslash in regex";
      return false;
    }
    const char esc = pattern_[pos_++];
    if (bitmap.AddEscapeClass(esc)) {
      is_single = false;
      return true;
    }
    is_single = true;
    if (esc == 'n')
      single = '\n';
    else if (esc == 'r')
      single = '\r';
    else if (esc == 't')
      single = '\t';
    else
      single = static_cast<unsigned char>(esc);
    return true;
  }

  bool ReadClassItem(CharBitmap& bitmap, bool& is_single,
                     unsigned char& single) {
    if (pos_ >= pattern_.size()) {
      error_ = "Unterminated character class";
      return false;
    }
    const char c = pattern_[pos_++];
    if (c == '\\') {
      return ReadEscapeSequence(bitmap, is_single, single);
    }
    is_single = true;
    single = static_cast<unsigned char>(c);
    return true;
  }

  Frag ParseCharClass() {
    ++pos_;  // skip '['
    bool negated = false;
    if (pos_ < pattern_.size() && pattern_[pos_] == '^') {
      negated = true;
      ++pos_;
    }
    CharBitmap bitmap;
    bool first = true;
    while (pos_ < pattern_.size()) {
      if (pattern_[pos_] == ']' && !first) {
        ++pos_;
        return MakeSingleStateFrag(NfaState{
            .op = NfaState::Op::kClass, .negated = negated, .bitmap = bitmap});
      }
      first = false;
      bool lhs_single = false;
      unsigned char lhs = 0;
      if (!ReadClassItem(bitmap, lhs_single, lhs)) return {};
      if (lhs_single && pos_ + 1 < pattern_.size() && pattern_[pos_] == '-' &&
          pattern_[pos_ + 1] != ']') {
        ++pos_;  // skip '-'
        bool rhs_single = false;
        unsigned char rhs = 0;
        if (!ReadClassItem(bitmap, rhs_single, rhs)) return {};
        if (!rhs_single) {
          error_ = "Invalid range in character class";
          return {};
        }
        if (lhs > rhs) {
          error_ = "Character class range out of order";
          return {};
        }
        for (int b = lhs; b <= rhs; ++b) {
          bitmap.SetCaseInsensitive(static_cast<unsigned char>(b));
        }
      } else if (lhs_single) {
        bitmap.SetCaseInsensitive(lhs);
      }
    }
    error_ = "Unterminated character class";
    return {};
  }

  Frag ParseAtom(int depth, bool& repeatable) {
    const char c = pattern_[pos_];
    if (c == '(') {
      ++pos_;
      if (pos_ + 1 < pattern_.size() && pattern_[pos_] == '?' &&
          pattern_[pos_ + 1] == ':') {
        pos_ += 2;
      }
      Frag inner = ParseAlt(depth + 1);
      if (!error_.empty()) return {};
      if (pos_ >= pattern_.size() || pattern_[pos_] != ')') {
        error_ = "Unterminated '(' in regex";
        return {};
      }
      ++pos_;
      repeatable = true;
      return inner;
    }
    if (c == '[') {
      repeatable = true;
      return ParseCharClass();
    }
    if (c == '\\') {
      ++pos_;
      CharBitmap bitmap;
      bool is_single = false;
      unsigned char single = 0;
      if (!ReadEscapeSequence(bitmap, is_single, single)) return {};
      repeatable = true;
      if (!is_single) {
        return MakeSingleStateFrag(
            NfaState{.op = NfaState::Op::kClass, .bitmap = bitmap});
      }
      return MakeSingleStateFrag(NfaState{
          .op = NfaState::Op::kLiteral,
          .ch = ToLowerAsciiChar(static_cast<char>(single)),
      });
    }
    ++pos_;
    if (c == '^' || c == '$') {
      repeatable = false;
      return MakeSingleStateFrag(
          NfaState{.op = (c == '^') ? NfaState::Op::kAnchorStart
                                    : NfaState::Op::kAnchorEnd});
    }
    repeatable = true;
    if (c == '.') {
      return MakeSingleStateFrag(NfaState{.op = NfaState::Op::kDot});
    }
    return MakeSingleStateFrag(
        NfaState{.op = NfaState::Op::kLiteral, .ch = ToLowerAsciiChar(c)});
  }

  std::vector<NfaState> states_{};
  int start_{-1};
  std::string_view pattern_{};
  std::size_t pos_{0};
  std::string error_{};
};

// ---- Search query parser & multi-field scoring ----------------------------

struct SearchToken {
  enum class Kind : std::uint8_t { kFuzzy = 0, kPhrase };
  Kind kind{Kind::kFuzzy};
  std::string value{};
};

struct ParsedSessionQuery {
  enum class Mode : std::uint8_t { kAll = 0, kTokens, kRegex };
  Mode mode{Mode::kAll};
  std::vector<SearchToken> tokens{};
  CompiledRegex regex{};
  std::string error{};
};

ParsedSessionQuery ParseSessionSearchQuery(std::string_view raw_query) {
  const std::string trimmed = TrimLocal(raw_query);
  if (trimmed.empty()) {
    return ParsedSessionQuery{.mode = ParsedSessionQuery::Mode::kAll};
  }
  if (trimmed.starts_with("re:")) {
    ParsedSessionQuery parsed{.mode = ParsedSessionQuery::Mode::kRegex};
    const std::string pattern = TrimLocal(std::string_view{trimmed}.substr(3));
    parsed.regex.Compile(pattern, parsed.error);
    return parsed;
  }

  ParsedSessionQuery parsed{.mode = ParsedSessionQuery::Mode::kTokens};
  std::string buf;
  bool in_quote = false;
  auto flush = [&](SearchToken::Kind kind) {
    const std::string val = TrimLocal(buf);
    buf.clear();
    if (!val.empty()) {
      parsed.tokens.push_back(SearchToken{.kind = kind, .value = val});
    }
  };
  for (const char ch : trimmed) {
    if (ch == '"') {
      flush(in_quote ? SearchToken::Kind::kPhrase : SearchToken::Kind::kFuzzy);
      in_quote = !in_quote;
      continue;
    }
    if (!in_quote && IsAsciiSpace(ch)) {
      flush(SearchToken::Kind::kFuzzy);
      continue;
    }
    buf.push_back(ch);
  }
  if (in_quote) {
    // Unbalanced quotes fall back to plain whitespace-split fuzzy tokens.
    parsed.tokens.clear();
    std::string tok;
    for (const char ch : trimmed) {
      if (IsAsciiSpace(ch)) {
        if (!tok.empty()) {
          parsed.tokens.push_back(SearchToken{.kind = SearchToken::Kind::kFuzzy,
                                              .value = std::move(tok)});
          tok.clear();
        }
      } else {
        tok.push_back(ch);
      }
    }
    if (!tok.empty()) {
      parsed.tokens.push_back(SearchToken{.kind = SearchToken::Kind::kFuzzy,
                                          .value = std::move(tok)});
    }
    return parsed;
  }
  flush(SearchToken::Kind::kFuzzy);
  return parsed;
}

std::optional<double> MatchRegexSession(
    const pike::session::SessionSummary& summary, const CompiledRegex& regex) {
  if (!summary.name.empty() && regex.Match(summary.name)) {
    return kTierNameScore;
  }
  if ((!summary.title.empty() && regex.Match(summary.title)) ||
      (!summary.session_id.empty() && regex.Match(summary.session_id)) ||
      (!summary.first_message.empty() && regex.Match(summary.first_message)) ||
      (!summary.cwd.empty() && regex.Match(summary.cwd))) {
    return kTierTextScore;
  }
  return std::nullopt;
}

std::optional<double> MatchPhraseToken(
    const pike::session::SessionSummary& summary, std::string_view phrase) {
  const std::string name_norm = NormalizeWhitespaceLower(summary.name);
  if (!name_norm.empty() && name_norm.find(phrase) != std::string::npos) {
    return kTierNameScore + FuzzyMatch(phrase, name_norm).score;
  }
  const std::string id_lower = ToLowerAscii(summary.session_id);
  const std::string title_norm = NormalizeWhitespaceLower(summary.title);
  const std::string msg_norm = NormalizeWhitespaceLower(summary.first_message);
  const std::string cwd_norm = NormalizeWhitespaceLower(summary.cwd);
  if ((!title_norm.empty() && title_norm.find(phrase) != std::string::npos) ||
      (!id_lower.empty() && id_lower.find(phrase) != std::string::npos) ||
      (!msg_norm.empty() && msg_norm.find(phrase) != std::string::npos) ||
      (!cwd_norm.empty() && cwd_norm.find(phrase) != std::string::npos)) {
    return kTierTextScore;
  }
  return std::nullopt;
}

std::optional<double> MatchFuzzyToken(
    const pike::session::SessionSummary& summary, std::string_view token) {
  const std::string needle = ToLowerAscii(token);
  const std::string name_lower = ToLowerAscii(summary.name);
  if (!name_lower.empty() && name_lower.find(needle) != std::string::npos) {
    return kTierNameScore + FuzzyMatch(needle, name_lower).score;
  }
  const std::string title_lower = ToLowerAscii(summary.title);
  const std::string id_lower = ToLowerAscii(summary.session_id);
  const std::string msg_lower = ToLowerAscii(summary.first_message);
  const std::string cwd_lower = ToLowerAscii(summary.cwd);
  if ((!title_lower.empty() && title_lower.find(needle) != std::string::npos) ||
      (!id_lower.empty() && id_lower.find(needle) != std::string::npos) ||
      (!msg_lower.empty() && msg_lower.find(needle) != std::string::npos) ||
      (!cwd_lower.empty() && cwd_lower.find(needle) != std::string::npos)) {
    return kTierTextScore;
  }
  double best_fuzzy = std::numeric_limits<double>::infinity();
  bool found = false;
  for (const std::string_view field :
       {std::string_view{summary.name}, std::string_view{summary.title},
        std::string_view{summary.first_message},
        std::string_view{summary.session_id}, std::string_view{summary.cwd}}) {
    if (field.empty()) continue;
    const FuzzyMatchResult res = FuzzyMatch(token, field);
    if (res.matches && (!found || res.score < best_fuzzy)) {
      found = true;
      best_fuzzy = res.score;
    }
  }
  return found ? std::optional<double>{kTierFuzzyScore + best_fuzzy}
               : std::nullopt;
}

std::optional<double> ScoreSession(const pike::session::SessionSummary& summary,
                                   const ParsedSessionQuery& query) {
  if (query.mode == ParsedSessionQuery::Mode::kAll) return 0.0;
  if (query.mode == ParsedSessionQuery::Mode::kRegex) {
    return query.error.empty() ? MatchRegexSession(summary, query.regex)
                               : std::nullopt;
  }
  double total_score = 0.0;
  for (const SearchToken& token : query.tokens) {
    std::optional<double> score;
    if (token.kind == SearchToken::Kind::kPhrase) {
      const std::string phrase = NormalizeWhitespaceLower(token.value);
      if (phrase.empty()) continue;
      score = MatchPhraseToken(summary, phrase);
    } else {
      score = MatchFuzzyToken(summary, token.value);
    }
    if (!score.has_value()) return std::nullopt;
    total_score += *score;
  }
  return total_score;
}

// ---- Threaded forest builder ----------------------------------------------

struct TreeNode {
  std::size_t summary_index{0};
  int parent{-1};
  std::vector<int> children{};
  std::int64_t latest_activity{0};
};

bool WouldCreateTreeCycle(const std::vector<TreeNode>& nodes, int node_idx,
                          int candidate_parent) {
  int cur = candidate_parent;
  std::size_t steps = 0;
  while (cur >= 0 && steps < nodes.size()) {
    if (cur == node_idx) return true;
    cur = nodes[static_cast<std::size_t>(cur)].parent;
    ++steps;
  }
  return steps >= nodes.size();
}

std::vector<SessionRow> BuildThreadedRows(
    const std::vector<pike::session::SessionSummary>& summaries,
    const std::vector<std::size_t>& candidate_indices) {
  std::vector<TreeNode> nodes;
  nodes.reserve(candidate_indices.size());
  std::unordered_map<std::string, int> by_path;
  by_path.reserve(candidate_indices.size());
  for (const std::size_t idx : candidate_indices) {
    const int node_idx = static_cast<int>(nodes.size());
    nodes.push_back(TreeNode{
        .summary_index = idx,
        .latest_activity = summaries[idx].updated_ms,
    });
    if (!summaries[idx].path.empty()) {
      by_path.try_emplace(CanonicalPathKey(summaries[idx].path), node_idx);
    }
  }

  std::vector<int> roots;
  for (int node_idx = 0; node_idx < static_cast<int>(nodes.size());
       ++node_idx) {
    const auto& summary =
        summaries[nodes[static_cast<std::size_t>(node_idx)].summary_index];
    int parent_idx = -1;
    if (!summary.parent_session_path.empty()) {
      const auto it =
          by_path.find(CanonicalPathKey(summary.parent_session_path));
      if (it != by_path.end() &&
          !WouldCreateTreeCycle(nodes, node_idx, it->second)) {
        parent_idx = it->second;
      }
    }
    if (parent_idx >= 0) {
      nodes[static_cast<std::size_t>(node_idx)].parent = parent_idx;
      nodes[static_cast<std::size_t>(parent_idx)].children.push_back(node_idx);
    } else {
      roots.push_back(node_idx);
    }
  }

  std::vector<bool> visited(nodes.size(), false);
  auto compute_activity = [&](auto& self, int node_idx) -> std::int64_t {
    TreeNode& node = nodes[static_cast<std::size_t>(node_idx)];
    if (visited[static_cast<std::size_t>(node_idx)]) {
      return node.latest_activity;
    }
    visited[static_cast<std::size_t>(node_idx)] = true;
    std::int64_t latest = summaries[node.summary_index].updated_ms;
    for (const int child_idx : node.children) {
      latest = std::max(latest, self(self, child_idx));
    }
    node.latest_activity = latest;
    return latest;
  };
  for (const int root_idx : roots) compute_activity(compute_activity, root_idx);

  auto compare_nodes = [&](int a_idx, int b_idx) {
    const TreeNode& na = nodes[static_cast<std::size_t>(a_idx)];
    const TreeNode& nb = nodes[static_cast<std::size_t>(b_idx)];
    if (na.latest_activity != nb.latest_activity) {
      return na.latest_activity > nb.latest_activity;
    }
    const auto& sa = summaries[na.summary_index];
    const auto& sb = summaries[nb.summary_index];
    if (sa.updated_ms != sb.updated_ms) return sa.updated_ms > sb.updated_ms;
    if (sa.created_ms != sb.created_ms) return sa.created_ms > sb.created_ms;
    return sa.session_id < sb.session_id;
  };
  auto sort_subtree = [&](auto& self, std::vector<int>& siblings) -> void {
    std::sort(siblings.begin(), siblings.end(), compare_nodes);
    for (const int id : siblings) {
      self(self, nodes[static_cast<std::size_t>(id)].children);
    }
  };
  sort_subtree(sort_subtree, roots);

  std::vector<SessionRow> rows;
  rows.reserve(nodes.size());
  auto flatten = [&](auto& self, int node_idx, int depth,
                     std::vector<bool> ancestor_continues,
                     bool is_last) -> void {
    const TreeNode& node = nodes[static_cast<std::size_t>(node_idx)];
    rows.push_back(SessionRow{
        .is_new_session = false,
        .summary_index = node.summary_index,
        .depth = depth,
        .is_last = is_last,
        .ancestor_continues = ancestor_continues,
    });
    for (std::size_t i = 0; i < node.children.size(); ++i) {
      const bool child_is_last = (i + 1 == node.children.size());
      std::vector<bool> child_anc = ancestor_continues;
      if (child_anc.size() < 8) {
        child_anc.push_back(depth > 0 ? !is_last : false);
      }
      self(self, node.children[i], depth + 1, std::move(child_anc),
           child_is_last);
    }
  };
  for (std::size_t i = 0; i < roots.size(); ++i) {
    flatten(flatten, roots[i], 0, {}, i + 1 == roots.size());
  }
  return rows;
}

std::string BuildSessionTreePrefix(const SessionRow& row) {
  if (row.depth <= 0) return {};
  std::string prefix;
  for (const bool continues : row.ancestor_continues) {
    prefix += continues ? "│  " : "   ";
  }
  prefix += row.is_last ? "└─ " : "├─ ";
  return prefix;
}

std::string_view SortModeLabel(SessionSortMode mode) noexcept {
  switch (mode) {
    case SessionSortMode::kThreaded:
      return "Threaded";
    case SessionSortMode::kRecent:
      return "Recent";
    case SessionSortMode::kMessages:
      return "Messages";
  }
  return "Threaded";
}

void AppendSessionRenameBody(std::vector<std::string>& lines,
                             const SessionOverlayState& session,
                             const Theme& theme, int inner_w) {
  std::string target_label = ShortenHomePathLocal(session.rename_target_path);
  for (const auto& summary : session.summaries) {
    if (CanonicalPathKey(summary.path) ==
        CanonicalPathKey(session.rename_target_path)) {
      if (!summary.title.empty()) target_label = summary.title;
      break;
    }
  }
  lines.push_back(WrapModalRow(
      theme.Dim("Target: " + SanitizeUntrustedOneLine(target_label)), theme,
      inner_w));
  lines.push_back(WrapModalRow("", theme, inner_w));
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kWarning, "name: ") +
          theme.Fg(ThemeToken::kText,
                   SanitizeUntrustedOneLine(session.rename_buffer)) +
          theme.Fg(ThemeToken::kAccent, "_"),
      theme, inner_w));
}

std::string SessionEmptyStateMessage(const SessionOverlayState& session,
                                     std::string_view filter) {
  if (!session.search_error.empty()) {
    return "  Invalid regex: " + session.search_error;
  }
  if (session.named_only) {
    return session.all_dirs
               ? "  No named sessions found (Ctrl+N to show all)."
               : "  No named sessions here (Ctrl+N all, Tab all dirs).";
  }
  if (!filter.empty()) {
    return "  No matching sessions.";
  }
  if (session.all_dirs) {
    return "  No sessions found.";
  }
  return "  No sessions in current folder (Tab to view all).";
}

std::string RenderSessionRowLine(const SessionRow& row,
                                 const SessionOverlayState& session,
                                 const pike::session::ReadModelBase& base,
                                 const Theme& theme, int inner_w,
                                 std::int64_t now_ms, bool sel) {
  if (row.is_new_session) {
    const std::string cursor = sel ? "› " : "  ";
    const std::string fitted =
        PadToWidth(TruncateToWidth(cursor + "+ new session", inner_w), inner_w);
    return theme.Fg(ThemeToken::kBorderAccent, "│ ") +
           (sel ? theme.Bg(ThemeToken::kSelectedBg, theme.Inverse(fitted))
                : theme.Fg(ThemeToken::kAccent, fitted)) +
           theme.Fg(ThemeToken::kBorderAccent, " │");
  }

  const pike::session::SessionSummary& summary =
      session.summaries[row.summary_index];
  const bool is_active =
      IsActiveSession(summary, base.session_file, base.session_id);
  const bool is_confirming = !session.pending_delete_path.empty() &&
                             !summary.path.empty() &&
                             CanonicalPathKey(summary.path) ==
                                 CanonicalPathKey(session.pending_delete_path);
  const std::string tree_prefix = BuildSessionTreePrefix(row);

  const std::size_t count_val =
      summary.message_count > 0 ? summary.message_count : summary.record_count;
  std::string right_part = std::to_string(count_val) + " " +
                           FormatRelativeAge(summary.updated_ms, now_ms);
  const int max_right_w = std::max(12, inner_w - 22);
  if (session.all_dirs && !summary.cwd.empty()) {
    const int remain = std::max(8, max_right_w - VisibleWidth(right_part) - 1);
    right_part = CompactTailPath(summary.cwd, remain) + " " + right_part;
  }
  if (session.show_path && !summary.path.empty()) {
    const int remain = std::max(10, max_right_w - VisibleWidth(right_part) - 1);
    right_part = CompactTailPath(summary.path, remain) + " " + right_part;
  }

  const std::string raw_display =
      !summary.name.empty()
          ? summary.name
          : (!summary.first_message.empty()
                 ? summary.first_message
                 : (!summary.title.empty() ? summary.title : "(untitled)"));
  const std::string display_text = SanitizeUntrustedOneLine(raw_display);

  const int prefix_w = VisibleWidth(tree_prefix);
  const int right_w = VisibleWidth(right_part);
  const int avail_msg = std::max(8, inner_w - 2 - prefix_w - right_w - 2);
  const std::string truncated_msg =
      TruncateToWidth(display_text, avail_msg, "...");
  const int gap = std::max(
      1, inner_w - VisibleWidth("  " + tree_prefix + truncated_msg) - right_w);
  const std::string cursor =
      sel ? theme.Fg(ThemeToken::kAccent, "› ") : std::string{"  "};

  std::string styled_msg = truncated_msg;
  if (is_confirming) {
    styled_msg = theme.Fg(ThemeToken::kError, truncated_msg);
  } else if (is_active) {
    styled_msg = theme.Fg(ThemeToken::kAccent, truncated_msg);
  } else if (!summary.name.empty()) {
    styled_msg = theme.Fg(ThemeToken::kWarning, truncated_msg);
  }
  if (sel) styled_msg = theme.Bold(styled_msg);

  const std::string styled_right = theme.Fg(
      is_confirming ? ThemeToken::kError : ThemeToken::kDim, right_part);
  const std::string content = cursor + theme.Dim(tree_prefix) + styled_msg +
                              std::string(static_cast<std::size_t>(gap), ' ') +
                              styled_right;
  const std::string fitted =
      PadToWidth(TruncateToWidth(content, inner_w), inner_w);
  return theme.Fg(ThemeToken::kBorderAccent, "│ ") +
         (sel ? theme.Bg(ThemeToken::kSelectedBg, fitted) : fitted) +
         theme.Fg(ThemeToken::kBorderAccent, " │");
}

void HandleSessionRenameKey(SessionOverlayState& session,
                            const InputEvent& event,
                            const KeybindingsManager& keybindings,
                            OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    session.renaming = false;
    session.rename_target_path.clear();
    session.rename_buffer.clear();
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    const std::string trimmed = TrimLocal(session.rename_buffer);
    if (trimmed.empty()) {
      host.OnStatusMessage("session name cannot be empty");
      host.OnRequestRender();
      return;
    }
    const std::string target = session.rename_target_path;
    const bool all_dirs = session.all_dirs;
    session.renaming = false;
    session.rename_target_path.clear();
    session.rename_buffer.clear();
    host.OnRenameSession(target, trimmed, all_dirs);
    return;
  }
  if (ApplyLineBufferEdit(session.rename_buffer, event, keybindings)) {
    host.OnRequestRender();
  }
}

void HandleSessionDeleteConfirmKey(SessionOverlayState& session,
                                   const InputEvent& event,
                                   const KeybindingsManager& keybindings,
                                   OverlayHost& host) {
  if (keybindings.Matches(event, "app.session.delete") ||
      event.key == Key::kCtrlD ||
      keybindings.Matches(event, "tui.select.confirm")) {
    const std::string path = session.pending_delete_path;
    const bool all_dirs = session.all_dirs;
    session.pending_delete_path.clear();
    host.OnDeleteSession(path, all_dirs);
    return;
  }
  session.pending_delete_path.clear();
  if (keybindings.Matches(event, "tui.select.cancel")) {
    host.OnStatusMessage("delete cancelled");
  }
  host.OnRequestRender();
}

bool HandleSessionListMoveKey(const InputEvent& event,
                              const KeybindingsManager& keybindings,
                              std::size_t row_count,
                              std::size_t& selector_index, OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.up")) {
    if (row_count > 0) {
      selector_index = (selector_index + row_count - 1) % row_count;
      host.OnRequestRender();
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.down")) {
    if (row_count > 0) {
      selector_index = (selector_index + 1) % row_count;
      host.OnRequestRender();
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.pageUp")) {
    if (row_count > 0) {
      const int cur = static_cast<int>(selector_index);
      selector_index = static_cast<std::size_t>(std::max(0, cur - 10));
      host.OnRequestRender();
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.pageDown")) {
    if (row_count > 0) {
      const int cur = static_cast<int>(selector_index);
      const int max_idx = static_cast<int>(row_count - 1);
      selector_index = static_cast<std::size_t>(std::min(max_idx, cur + 10));
      host.OnRequestRender();
    }
    return true;
  }
  return false;
}

}  // namespace

void OverlayController::ResetSessionState() {
  session_ = SessionOverlayState{};
}

SessionSelectionTarget OverlayController::CaptureSessionSelection() const {
  SessionSelectionTarget target;
  if (selector_index_ < session_.rows.size()) {
    const SessionRow& row = session_.rows[selector_index_];
    if (row.is_new_session) {
      target.preserve_new_session = true;
    } else if (row.summary_index < session_.summaries.size()) {
      const auto& summary = session_.summaries[row.summary_index];
      target.preserve_path = summary.path;
      target.preserve_id = summary.session_id;
    }
  }
  return target;
}

void OverlayController::OpenSessionOverlay(
    std::vector<pike::session::SessionSummary> sessions, bool all_dirs,
    std::string_view current_session_path,
    std::string_view current_session_id) {
  ResetSessionState();
  kind_ = OverlayKind::kSession;
  filter_.clear();
  selector_items_.clear();
  selector_index_ = 0;
  session_.all_dirs = all_dirs;
  session_.summaries = std::move(sessions);
  RebuildSessionRows(SessionSelectionTarget{
      .preserve_new_session = false,
      .preserve_path = std::string{current_session_path},
      .preserve_id = std::string{current_session_id},
  });
}

void OverlayController::RefreshSessionOverlay(
    std::vector<pike::session::SessionSummary> sessions, bool all_dirs) {
  const SessionSelectionTarget target = (kind_ == OverlayKind::kSession)
                                            ? CaptureSessionSelection()
                                            : SessionSelectionTarget{};
  session_.pending_delete_path.clear();
  session_.renaming = false;
  session_.rename_target_path.clear();
  session_.rename_buffer.clear();
  session_.all_dirs = all_dirs;
  session_.summaries = std::move(sessions);
  RebuildSessionRows(target);
}

void OverlayController::RebuildSessionRows(
    const SessionSelectionTarget& target) {
  session_.rows.clear();
  session_.search_error.clear();

  const std::string trimmed_filter = TrimLocal(filter_);
  const ParsedSessionQuery parsed = ParseSessionSearchQuery(trimmed_filter);
  if (!parsed.error.empty()) {
    session_.search_error = parsed.error;
  }

  struct ScoredCandidate {
    std::size_t index{0};
    double score{0.0};
  };
  std::vector<ScoredCandidate> candidates;
  candidates.reserve(session_.summaries.size());
  for (std::size_t i = 0; i < session_.summaries.size(); ++i) {
    const pike::session::SessionSummary& summary = session_.summaries[i];
    if (session_.named_only && TrimLocal(summary.name).empty()) continue;
    const std::optional<double> score = ScoreSession(summary, parsed);
    if (score.has_value()) {
      candidates.push_back(ScoredCandidate{.index = i, .score = *score});
    }
  }

  if (trimmed_filter.empty() && !session_.named_only) {
    session_.rows.push_back(SessionRow{.is_new_session = true});
  }

  if (session_.sort_mode == SessionSortMode::kThreaded &&
      trimmed_filter.empty()) {
    std::vector<std::size_t> indices;
    indices.reserve(candidates.size());
    for (const ScoredCandidate& cand : candidates)
      indices.push_back(cand.index);
    std::vector<SessionRow> tree_rows =
        BuildThreadedRows(session_.summaries, indices);
    session_.rows.insert(session_.rows.end(),
                         std::make_move_iterator(tree_rows.begin()),
                         std::make_move_iterator(tree_rows.end()));
  } else {
    auto cmp_recent = [&](const ScoredCandidate& a, const ScoredCandidate& b) {
      const auto& sa = session_.summaries[a.index];
      const auto& sb = session_.summaries[b.index];
      if (sa.updated_ms != sb.updated_ms) return sa.updated_ms > sb.updated_ms;
      if (sa.created_ms != sb.created_ms) return sa.created_ms > sb.created_ms;
      return sa.session_id < sb.session_id;
    };
    if (session_.sort_mode == SessionSortMode::kRecent) {
      std::sort(candidates.begin(), candidates.end(), cmp_recent);
    } else if (session_.sort_mode == SessionSortMode::kMessages) {
      std::sort(candidates.begin(), candidates.end(),
                [&](const ScoredCandidate& a, const ScoredCandidate& b) {
                  const auto& sa = session_.summaries[a.index];
                  const auto& sb = session_.summaries[b.index];
                  if (sa.message_count != sb.message_count) {
                    return sa.message_count > sb.message_count;
                  }
                  if (sa.record_count != sb.record_count) {
                    return sa.record_count > sb.record_count;
                  }
                  return cmp_recent(a, b);
                });
    } else {
      std::sort(candidates.begin(), candidates.end(),
                [&](const ScoredCandidate& a, const ScoredCandidate& b) {
                  if (a.score != b.score) return a.score < b.score;
                  return cmp_recent(a, b);
                });
    }
    for (const ScoredCandidate& cand : candidates) {
      session_.rows.push_back(
          SessionRow{.is_new_session = false, .summary_index = cand.index});
    }
  }

  if (session_.rows.empty()) {
    selector_index_ = 0;
    return;
  }
  if (target.preserve_new_session && session_.rows.front().is_new_session) {
    selector_index_ = 0;
    return;
  }
  if (!target.preserve_path.empty() || !target.preserve_id.empty()) {
    const std::string target_key = CanonicalPathKey(target.preserve_path);
    for (std::size_t i = 0; i < session_.rows.size(); ++i) {
      const SessionRow& row = session_.rows[i];
      if (row.is_new_session) continue;
      const auto& summary = session_.summaries[row.summary_index];
      if ((!target_key.empty() && !summary.path.empty() &&
           CanonicalPathKey(summary.path) == target_key) ||
          (!target.preserve_id.empty() &&
           summary.session_id == target.preserve_id)) {
        selector_index_ = i;
        return;
      }
    }
  }
  selector_index_ = std::min(selector_index_, session_.rows.size() - 1);
}

std::pair<std::string, std::string> OverlayController::SessionHeaderMeta()
    const {
  if (session_.renaming) {
    return {"Rename session", "Enter save · Esc cancel"};
  }
  std::string title =
      session_.all_dirs ? "Select session (all directories)" : "Select session";
  title += "  [" + std::string{SortModeLabel(session_.sort_mode)} + " · " +
           (session_.named_only ? "Named" : "All") + "]";
  if (!session_.pending_delete_path.empty()) {
    return {std::move(title),
            "Delete session? Enter/Ctrl+D confirm · Esc cancel"};
  }
  std::string hint = "Tab scope · Ctrl+S sort · Ctrl+N named · Ctrl+P path (" +
                     std::string{session_.show_path ? "on" : "off"} +
                     ") · Ctrl+R rename · Ctrl+D del";
  return {std::move(title), std::move(hint)};
}

void OverlayController::AppendSessionOverlayBody(
    std::vector<std::string>& lines, const pike::session::ReadModelBase& base,
    const Theme& theme, int inner_w, int max_h) {
  if (session_.renaming) {
    AppendSessionRenameBody(lines, session_, theme, inner_w);
    return;
  }

  const std::string safe_filter = SanitizeUntrustedOneLine(filter_);
  if (!session_.search_error.empty()) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kWarning, "search: " + safe_filter + "_") + "  " +
            theme.Fg(ThemeToken::kError, session_.search_error),
        theme, inner_w));
  } else if (filter_.empty()) {
    lines.push_back(
        WrapModalRow(theme.Fg(ThemeToken::kMuted,
                              "search: _  (fuzzy, \"phrase\", re:<pattern>)"),
                     theme, inner_w));
  } else {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kWarning, "search: " + safe_filter + "_"), theme,
        inner_w));
  }

  int reserved_rows = 5;
  if (!session_.pending_delete_path.empty()) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kError,
                 "Confirm delete? Press Ctrl+D or Enter (Esc to cancel)"),
        theme, inner_w));
    ++reserved_rows;
  }

  const int body_rows = std::max(1, max_h - reserved_rows);
  if (session_.rows.empty()) {
    lines.push_back(
        WrapModalRow(theme.Dim(SessionEmptyStateMessage(session_, filter_)),
                     theme, inner_w));
    return;
  }

  const int count = static_cast<int>(session_.rows.size());
  selector_index_ =
      std::min(selector_index_, static_cast<std::size_t>(count - 1));
  const bool need_scroll = count > body_rows;
  const int list_rows = need_scroll ? std::max(1, body_rows - 1) : body_rows;
  const int start =
      count > list_rows
          ? std::clamp(static_cast<int>(selector_index_) - list_rows / 2, 0,
                       count - list_rows)
          : 0;
  const std::int64_t now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();

  for (int i = start; i < std::min(count, start + list_rows); ++i) {
    const SessionRow& row = session_.rows[static_cast<std::size_t>(i)];
    const bool sel = static_cast<std::size_t>(i) == selector_index_;
    lines.push_back(
        RenderSessionRowLine(row, session_, base, theme, inner_w, now_ms, sel));
  }

  if (need_scroll) {
    const std::string scroll_info = "  (" +
                                    std::to_string(selector_index_ + 1) + "/" +
                                    std::to_string(session_.rows.size()) + ")";
    lines.push_back(WrapModalRow(theme.Dim(scroll_info), theme, inner_w));
  }
}

void OverlayController::StartSessionDeleteConfirmation(
    const pike::session::ReadModelBase& base, OverlayHost& host) {
  if (session_.rows.empty() || selector_index_ >= session_.rows.size()) return;
  const SessionRow& row = session_.rows[selector_index_];
  if (row.is_new_session || row.summary_index >= session_.summaries.size()) {
    return;
  }
  const pike::session::SessionSummary& summary =
      session_.summaries[row.summary_index];
  if (!summary.path.ends_with(".jsonl")) return;
  if (IsActiveSession(summary, base.session_file, base.session_id)) {
    host.OnStatusMessage("cannot delete active session");
    host.OnRequestRender();
    return;
  }
  session_.pending_delete_path = summary.path;
  host.OnStatusMessage("press Ctrl+D again to delete session");
  host.OnRequestRender();
}

void OverlayController::HandleSessionOverlayKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    const pike::session::ReadModelBase& base, OverlayHost& host) {
  if (session_.renaming) {
    HandleSessionRenameKey(session_, event, keybindings, host);
    return;
  }

  if (!session_.pending_delete_path.empty()) {
    HandleSessionDeleteConfirmKey(session_, event, keybindings, host);
    return;
  }

  if (keybindings.Matches(event, "tui.select.cancel")) {
    Close();
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.input.tab")) {
    host.OnToggleSessionScope(!session_.all_dirs);
    return;
  }
  if (keybindings.Matches(event, "app.session.toggleSort")) {
    switch (session_.sort_mode) {
      case SessionSortMode::kThreaded:
        session_.sort_mode = SessionSortMode::kRecent;
        break;
      case SessionSortMode::kRecent:
        session_.sort_mode = SessionSortMode::kMessages;
        break;
      case SessionSortMode::kMessages:
        session_.sort_mode = SessionSortMode::kThreaded;
        break;
    }
    RebuildSessionRows(CaptureSessionSelection());
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "app.session.toggleNamedFilter")) {
    session_.named_only = !session_.named_only;
    SessionSelectionTarget target = CaptureSessionSelection();
    target.preserve_new_session = false;
    RebuildSessionRows(target);
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "app.session.togglePath")) {
    session_.show_path = !session_.show_path;
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "app.session.rename")) {
    if (selector_index_ < session_.rows.size()) {
      const SessionRow& row = session_.rows[selector_index_];
      if (!row.is_new_session &&
          row.summary_index < session_.summaries.size()) {
        const auto& summary = session_.summaries[row.summary_index];
        if (!summary.path.empty()) {
          session_.renaming = true;
          session_.rename_target_path = summary.path;
          session_.rename_buffer = summary.name;
          host.OnRequestRender();
        }
      }
    }
    return;
  }
  if (keybindings.Matches(event, "app.session.delete")) {
    StartSessionDeleteConfirmation(base, host);
    return;
  }
  if (keybindings.Matches(event, "app.session.deleteNoninvasive")) {
    if (filter_.empty()) {
      StartSessionDeleteConfirmation(base, host);
      return;
    }
    if (ApplyLineBufferEdit(filter_, event, keybindings)) {
      RebuildSessionRows();
      selector_index_ = 0;
      host.OnRequestRender();
    }
    return;
  }

  if (HandleSessionListMoveKey(event, keybindings, session_.rows.size(),
                               selector_index_, host)) {
    return;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    if (session_.rows.empty()) {
      Close();
      host.OnRequestRender();
      return;
    }
    const SessionRow& row = session_.rows[selector_index_];
    if (row.is_new_session) {
      Close();
      host.OnSessionSelected("@new");
      return;
    }
    if (row.summary_index < session_.summaries.size()) {
      const auto& summary = session_.summaries[row.summary_index];
      const std::string target =
          summary.path.empty() ? summary.session_id : summary.path;
      Close();
      host.OnSessionSelected(target);
      return;
    }
    Close();
    host.OnRequestRender();
    return;
  }

  if (ApplyLineBufferEdit(filter_, event, keybindings)) {
    RebuildSessionRows();
    selector_index_ = 0;
    host.OnRequestRender();
  }
}

}  // namespace pike::tui::detail
