#include "Keybindings.hpp"

#include "TextLayout.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr std::array<KeybindingSpec, 90> kSupportedKeybindings = {{
    {"tui.editor.cursor_up", "Move cursor up", {"up"}},
    {"tui.editor.cursor_down", "Move cursor down", {"down"}},
    {"tui.editor.history_previous", "Select previous prompt history entry", {}},
    {"tui.editor.history_next", "Select next prompt history entry", {}},
    {"tui.editor.cursor_left", "Move cursor left", {"left", "ctrl+b"}},
    {"tui.editor.cursor_right", "Move cursor right", {"right", "ctrl+f"}},
    {"tui.editor.cursor_word_left",
     "Move cursor word left",
     {"alt+left", "ctrl+left", "alt+b"}},
    {"tui.editor.cursor_word_right",
     "Move cursor word right",
     {"alt+right", "ctrl+right", "alt+f"}},
    {"tui.editor.cursor_line_start", "Move to line start", {"home", "ctrl+a"}},
    {"tui.editor.cursor_line_end", "Move to line end", {"end", "ctrl+e"}},
    {"tui.editor.jump_forward", "Jump forward to character", {"ctrl+]"}},
    {"tui.editor.jump_backward", "Jump backward to character", {"ctrl+alt+]"}},
    {"tui.editor.page_up", "Page up", {"page_up", "ctrl+page_up"}},
    {"tui.editor.page_down", "Page down", {"page_down", "ctrl+page_down"}},
    {"tui.editor.delete_char_backward", "Delete char backward", {"backspace"}},
    {"tui.editor.delete_char_forward",
     "Delete char forward",
     {"delete", "ctrl+d"}},
    {"tui.editor.delete_word_backward",
     "Delete word backward",
     {"ctrl+w", "alt+backspace"}},
    {"tui.editor.delete_word_forward",
     "Delete word forward",
     {"alt+d", "alt+delete"}},
    {"tui.editor.delete_to_line_start", "Delete to line start", {"ctrl+u"}},
    {"tui.editor.delete_to_line_end", "Delete to line end", {"ctrl+k"}},
    {"tui.editor.yank", "Yank", {"ctrl+y"}},
    {"tui.editor.yank_pop", "Yank pop", {"alt+y"}},
    {"tui.editor.undo", "Undo", {"ctrl+-"}},
    {"tui.input.new_line", "Insert newline", {"shift+enter", "ctrl+j"}},
    {"tui.input.submit", "Submit prompt", {"enter"}},
    {"tui.input.tab", "Autocomplete / toggle scope", {"tab"}},
    {"tui.input.copy", "Copy selection", {"ctrl+c"}},
    {"tui.select.up", "Move selection up", {"up"}},
    {"tui.select.down", "Move selection down", {"down"}},
    {"tui.select.page_up", "Selection page up", {"page_up"}},
    {"tui.select.page_down", "Selection page down", {"page_down"}},
    {"tui.select.confirm", "Confirm selection", {"enter"}},
    {"tui.select.cancel", "Cancel overlay", {"escape", "ctrl+c"}},
    {"tui.alt_screen.page_up", "Scroll transcript up a page", {"page_up"}},
    {"tui.alt_screen.page_down",
     "Scroll transcript down a page",
     {"page_down"}},
    {"tui.alt_screen.half_page_up", "Scroll transcript up half a page", {}},
    {"tui.alt_screen.half_page_down", "Scroll transcript down half a page", {}},
    {"tui.alt_screen.line_up", "Scroll transcript up one line", {}},
    {"tui.alt_screen.line_down", "Scroll transcript down one line", {}},
    {"tui.alt_screen.previous_prompt",
     "Jump to previous prompt",
     {"shift+ctrl+up", "ctrl+up"}},
    {"tui.alt_screen.next_prompt",
     "Jump to next prompt",
     {"shift+ctrl+down", "ctrl+down"}},
    {"tui.alt_screen.search", "Search transcript", {"shift+ctrl+f"}},
    {"tui.alt_screen.search_next",
     "Select next search match",
     {"enter", "ctrl+g"}},
    {"tui.alt_screen.search_previous",
     "Select previous search match",
     {"shift+enter", "shift+ctrl+g"}},
    {"tui.alt_screen.search_close", "Close transcript search", {"escape"}},
    {"tui.alt_screen.top", "Scroll transcript to top", {"ctrl+home"}},
    {"tui.alt_screen.bottom", "Scroll transcript to bottom", {"ctrl+end"}},
    {"app.interrupt", "Cancel or abort active run", {"escape"}},
    {"app.clear", "Clear editor / interrupt", {"ctrl+c"}},
    {"app.exit", "Exit when editor is empty", {"ctrl+d"}},
    {"app.suspend", "Suspend to background", {"ctrl+z"}},
    {"app.thinking.cycle", "Cycle thinking level", {"shift+tab"}},
    {"app.thinking.save", "Save thinking level", {"ctrl+s"}},
    {"app.model.cycle_forward", "Cycle to next model", {"ctrl+p"}},
    {"app.model.cycle_backward", "Cycle to previous model", {"shift+ctrl+p"}},
    {"app.model.select", "Open model selector", {"ctrl+l"}},
    {"app.tools.expand", "Toggle tool output folding", {"ctrl+o"}},
    {"app.thinking.toggle", "Toggle thinking block folding", {"ctrl+t"}},
    {"app.editor.external", "Open external editor", {"ctrl+g"}},
    {"app.message.copy",
     "Copy selection or last assistant message",
     {"ctrl+x"}},
    {"app.message.follow_up", "Queue follow-up message", {"alt+enter"}},
    {"app.message.dequeue", "Restore queued messages to editor", {"alt+up"}},
    {"app.clipboard.paste_image",
     "Paste image or text from clipboard",
     {"ctrl+v"}},
    {"app.session.new", "Start a new session", {}},
    {"app.session.tree", "Open session tree", {}},
    {"app.session.fork", "Fork current session", {}},
    {"app.session.resume", "Resume a session", {}},
    {"app.session.toggle_path", "Toggle session path display", {"ctrl+p"}},
    {"app.session.toggle_sort", "Toggle session sort mode", {"ctrl+s"}},
    {"app.session.toggle_named_filter",
     "Toggle named session filter",
     {"ctrl+n"}},
    {"app.session.rename", "Rename session", {"ctrl+r"}},
    {"app.session.delete", "Delete session in /resume", {"ctrl+d"}},
    {"app.session.delete_noninvasive",
     "Delete session when query is empty",
     {"ctrl+backspace"}},
    {"app.tree.fold_or_up",
     "Fold tree branch or move up",
     {"ctrl+left", "alt+left"}},
    {"app.tree.unfold_or_down",
     "Unfold tree branch or move down",
     {"ctrl+right", "alt+right"}},
    {"app.tree.edit_label", "Edit bookmark label in /tree", {"shift+l"}},
    {"app.tree.toggle_label_timestamp",
     "Toggle tree label timestamps",
     {"shift+t"}},
    {"app.tree.filter.default", "Tree filter: default view", {"ctrl+d"}},
    {"app.tree.filter.no_tools", "Tree filter: hide tool results", {"ctrl+t"}},
    {"app.tree.filter.user_only",
     "Tree filter: user messages only",
     {"ctrl+u"}},
    {"app.tree.filter.labeled_only",
     "Tree filter: labeled entries only",
     {"ctrl+l"}},
    {"app.tree.filter.all", "Tree filter: show all entries", {"ctrl+a"}},
    {"app.tree.filter.cycle_forward", "Tree filter: cycle forward", {"ctrl+o"}},
    {"app.tree.filter.cycle_backward",
     "Tree filter: cycle backward",
     {"shift+ctrl+o"}},
    {"app.models.save", "Save model selection", {"ctrl+s"}},
    {"app.models.enable_all", "Enable all scoped models", {"ctrl+a"}},
    {"app.models.clear_all", "Clear all scoped models", {"ctrl+x"}},
    {"app.models.toggle_provider",
     "Toggle all models for provider",
     {"ctrl+p"}},
    {"app.models.reorder_up", "Move model up in order", {"alt+up"}},
    {"app.models.reorder_down", "Move model down in order", {"alt+down"}},
}};

consteval std::array<std::size_t, kSupportedKeybindings.size()> BuildIndex() {
  std::array<std::size_t, kSupportedKeybindings.size()> o{};
  for (std::size_t i = 0; i < o.size(); ++i) o[i] = i;
  std::sort(o.begin(), o.end(), [](std::size_t a, std::size_t b) {
    return kSupportedKeybindings[a].id < kSupportedKeybindings[b].id;
  });
  return o;
}
constexpr auto kSortedSpecIndex = BuildIndex();

consteval bool AllIdsUnique() {
  for (std::size_t i = 1; i < kSortedSpecIndex.size(); ++i) {
    if (kSupportedKeybindings[kSortedSpecIndex[i - 1]].id ==
        kSupportedKeybindings[kSortedSpecIndex[i]].id) {
      return false;
    }
  }
  return true;
}
static_assert(AllIdsUnique(), "duplicate keybinding action id");

const KeybindingSpec* FindSpec(std::string_view id) noexcept {
  const auto it =
      std::lower_bound(kSortedSpecIndex.begin(), kSortedSpecIndex.end(), id,
                       [](std::size_t i, std::string_view t) {
                         return kSupportedKeybindings[i].id < t;
                       });
  return (it != kSortedSpecIndex.end() && kSupportedKeybindings[*it].id == id)
             ? &kSupportedKeybindings[*it]
             : nullptr;
}

constexpr std::array<std::pair<Key, std::string_view>, 27> kNamedKeys = {{
    {Key::kEnter, "enter"},
    {Key::kTab, "tab"},
    {Key::kBackspace, "backspace"},
    {Key::kDelete, "delete"},
    {Key::kInsert, "insert"},
    {Key::kClear, "clear"},
    {Key::kLeft, "left"},
    {Key::kRight, "right"},
    {Key::kUp, "up"},
    {Key::kDown, "down"},
    {Key::kHome, "home"},
    {Key::kEnd, "end"},
    {Key::kPageUp, "page_up"},
    {Key::kPageDown, "page_down"},
    {Key::kEscape, "escape"},
    {Key::kF1, "f1"},
    {Key::kF2, "f2"},
    {Key::kF3, "f3"},
    {Key::kF4, "f4"},
    {Key::kF5, "f5"},
    {Key::kF6, "f6"},
    {Key::kF7, "f7"},
    {Key::kF8, "f8"},
    {Key::kF9, "f9"},
    {Key::kF10, "f10"},
    {Key::kF11, "f11"},
    {Key::kF12, "f12"},
}};

std::string_view FormatKeyToBuf(std::array<char, 48>& buf,
                                std::string_view base, bool sh, bool ct,
                                bool al, bool su) noexcept {
  std::size_t n = 0;
  auto push = [&](std::string_view s) noexcept {
    if (n + s.size() <= buf.size()) {
      std::copy(s.begin(), s.end(), buf.data() + n);
      n += s.size();
    }
  };
  if (sh) push("shift+");
  if (ct) push("ctrl+");
  if (al) push("alt+");
  if (su) push("super+");
  push(base);
  return {buf.data(), n};
}

std::string_view CanonicalKeyIdToBuf(const InputEvent& e,
                                     std::array<char, 48>& buf) noexcept {
  if (e.key == Key::kText || e.key == Key::kModifiedChar) {
    if (e.text.size() != 1) return {};
    const auto raw = static_cast<unsigned char>(e.text[0]);
    if (raw < 0x20 || raw > 0x7E) return {};
    const bool sh = e.shift || (raw >= 'A' && raw <= 'Z');
    if (raw == ' ')
      return FormatKeyToBuf(buf, "space", sh, e.ctrl, e.alt, e.super);
    const char low = static_cast<char>(std::tolower(raw));
    return FormatKeyToBuf(buf, {&low, 1}, sh, e.ctrl, e.alt, e.super);
  }
  if (e.key == Key::kNewline) {
    return e.from_ctrl_j
               ? FormatKeyToBuf(buf, "j", e.shift, true, e.alt, e.super)
               : FormatKeyToBuf(buf, "enter", true, e.ctrl, e.alt, e.super);
  }
  if (e.key == Key::kAltEnter) {
    return FormatKeyToBuf(buf, "enter", e.shift, e.ctrl, true, e.super);
  }
  if (e.key == Key::kShiftTab) {
    return FormatKeyToBuf(buf, "tab", true, e.ctrl, e.alt, e.super);
  }
  for (const auto& [k, name] : kNamedKeys) {
    if (k == e.key)
      return FormatKeyToBuf(buf, name, e.shift, e.ctrl, e.alt, e.super);
  }
  return {};
}

std::optional<std::vector<std::string>> ParseKeyValue(pike::json::View v) {
  std::vector<std::string> keys;
  if (const auto s = v.AsString()) {
    if (auto n = NormalizeKeyId(*s); !n.empty()) keys.push_back(std::move(n));
    return keys;
  }
  if (!v.IsArray()) return std::nullopt;
  keys.reserve(v.Size());
  for (auto it = v.ArrayIter(); it.Next();) {
    const auto item = it.Value().AsString();
    if (!item) return std::nullopt;
    if (auto n = NormalizeKeyId(*item); !n.empty())
      keys.push_back(std::move(n));
  }
  return keys;
}

}  // namespace

std::string NormalizeKeyId(std::string_view key_id) {
  constexpr std::array<std::pair<std::string_view, std::uint8_t>, 7> kMods = {{
      {"shift+", 1},
      {"ctrl+", 2},
      {"control+", 2},
      {"alt+", 4},
      {"meta+", 4},
      {"option+", 4},
      {"super+", 8},
  }};
  constexpr std::array<std::pair<std::string_view, std::string_view>, 6> kAli =
      {{
          {"esc", "escape"},
          {"return", "enter"},
          {"pageup", "page_up"},
          {"pgup", "page_up"},
          {"pagedown", "page_down"},
          {"pgdn", "page_down"},
      }};
  std::uint8_t mods = 0;
  std::string lower = pike::ToLowerAscii(key_id);
  std::string_view rest{lower};
  for (bool hit = true; hit;) {
    hit = false;
    for (const auto& [pre, bit] : kMods) {
      if (rest.starts_with(pre)) {
        mods = static_cast<std::uint8_t>(mods | bit);
        rest.remove_prefix(pre.size());
        hit = true;
        break;
      }
    }
  }
  if (rest.empty()) return {};
  for (const auto& [a, c] : kAli) {
    if (rest == a) {
      rest = c;
      break;
    }
  }
  std::array<char, 48> buf{};
  return std::string{FormatKeyToBuf(buf, rest, (mods & 1) != 0, (mods & 2) != 0,
                                    (mods & 4) != 0, (mods & 8) != 0)};
}

std::string CanonicalKeyId(const InputEvent& event) {
  std::array<char, 48> buf{};
  return std::string{CanonicalKeyIdToBuf(event, buf)};
}

void KeybindingsManager::ResetDefaults() {
  user_overrides_.clear();
  conflicts_.clear();
  warnings_.clear();
}

void KeybindingsManager::LoadFromJsonString(std::string_view json_text,
                                            std::string* error_out) {
  ResetDefaults();
  if (json_text.empty()) return;
  auto doc = pike::json::ParseDoc(json_text);
  if (!doc || !doc->Root().IsObject()) {
    constexpr std::string_view kErr =
        "invalid keybindings.json: expected JSON object";
    warnings_.emplace_back(kErr);
    if (error_out) *error_out = std::string{kErr};
    return;
  }
  std::map<std::string_view, pike::json::View> raw;
  for (auto it = doc->Root().ObjectIter(); it.Next();) {
    raw.insert_or_assign(it.Key(), it.Value());
  }
  for (const auto& [k, v] : raw) {
    if (k == "$schema") continue;
    if (!FindSpec(k)) {
      warnings_.push_back("unknown keybindings.json key '" + std::string{k} +
                          "' (check spelling)");
    } else if (auto parsed = ParseKeyValue(v)) {
      user_overrides_[std::string{k}] = std::move(*parsed);
    } else {
      warnings_.push_back("invalid value for keybindings.json key '" +
                          std::string{k} +
                          "': expected key string or string array");
    }
  }
  if (error_out && !warnings_.empty())
    *error_out = JoinStrings(warnings_, "; ");
  RebuildConflicts();
}

void KeybindingsManager::LoadFromFile(std::string_view path,
                                      std::string* error_out) {
  auto content = pike::ReadFileToString(std::string{path});
  if (!content) return ResetDefaults();
  LoadFromJsonString(pike::StripUtf8BomView(*content), error_out);
}

void KeybindingsManager::RebuildConflicts() {
  conflicts_.clear();
  if (user_overrides_.empty()) return;
  std::unordered_map<std::string, std::vector<std::string>> claims;
  for (const auto& spec : kSupportedKeybindings) {
    if (const auto it = user_overrides_.find(spec.id);
        it != user_overrides_.end()) {
      for (const auto& k : it->second) claims[k].emplace_back(spec.id);
    }
  }
  for (auto& [k, acts] : claims) {
    if (acts.size() > 1) conflicts_.push_back({k, std::move(acts)});
  }
}

bool KeybindingsManager::MatchesKeyId(std::string_view kid,
                                      std::string_view action) const noexcept {
  if (kid.empty()) return false;
  if (!user_overrides_.empty()) {
    if (const auto it = user_overrides_.find(action);
        it != user_overrides_.end()) {
      return std::find(it->second.begin(), it->second.end(), kid) !=
             it->second.end();
    }
  }
  const auto* spec = FindSpec(action);
  return spec && std::find(spec->default_keys.begin(), spec->default_keys.end(),
                           kid) != spec->default_keys.end();
}

bool KeybindingsManager::Matches(const InputEvent& e,
                                 std::string_view action) const {
  std::array<char, 48> buf{};
  return MatchesKeyId(CanonicalKeyIdToBuf(e, buf), action);
}

std::vector<std::string> KeybindingsManager::KeysFor(
    std::string_view action) const {
  if (!user_overrides_.empty()) {
    if (const auto it = user_overrides_.find(action);
        it != user_overrides_.end()) {
      return it->second;
    }
  }
  const auto* spec = FindSpec(action);
  if (!spec) return {};
  std::vector<std::string> out;
  for (const auto k : spec->default_keys) {
    if (!k.empty()) out.emplace_back(k);
  }
  return out;
}

std::vector<std::string> KeybindingsManager::FormatHotkeysLines() const {
  std::vector<std::string> lines;
  lines.reserve(kSupportedKeybindings.size() + conflicts_.size() + 4);
  for (const auto& spec : kSupportedKeybindings) {
    const auto keys = KeysFor(spec.id);
    std::string row = keys.empty() ? "(unbound)" : JoinStrings(keys, ", ");
    row.append(row.size() < 22 ? 22 - row.size() : 2, ' ');
    row.append(spec.description).append("  [").append(spec.id).push_back(']');
    lines.push_back(std::move(row));
  }
  if (!conflicts_.empty()) {
    lines.emplace_back();
    lines.push_back("Conflicts in keybindings.json:");
    for (const auto& c : conflicts_) {
      lines.push_back("  " + c.key + ": " + JoinStrings(c.actions, ", "));
    }
  }
  return lines;
}

}  // namespace pike::tui
