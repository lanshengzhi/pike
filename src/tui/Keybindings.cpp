#include "Keybindings.hpp"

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

// Supported TUI keybinding actions (display order for `/hotkeys`).
// All `default_keys` entries are already canonical lowercase key IDs.
constexpr std::array<KeybindingSpec, 90> kSupportedKeybindings = {{
    // Editor
    {"tui.editor.cursor_up", "Move cursor up", {"up", "", ""}},
    {"tui.editor.cursor_down", "Move cursor down", {"down", "", ""}},
    {"tui.editor.history_previous",
     "Select previous prompt history entry",
     {"", "", ""}},
    {"tui.editor.history_next",
     "Select next prompt history entry",
     {"", "", ""}},
    {"tui.editor.cursor_left", "Move cursor left", {"left", "ctrl+b", ""}},
    {"tui.editor.cursor_right", "Move cursor right", {"right", "ctrl+f", ""}},
    {"tui.editor.cursor_word_left",
     "Move cursor word left",
     {"alt+left", "ctrl+left", "alt+b"}},
    {"tui.editor.cursor_word_right",
     "Move cursor word right",
     {"alt+right", "ctrl+right", "alt+f"}},
    {"tui.editor.cursor_line_start",
     "Move to line start",
     {"home", "ctrl+a", ""}},
    {"tui.editor.cursor_line_end", "Move to line end", {"end", "ctrl+e", ""}},
    {"tui.editor.jump_forward",
     "Jump forward to character",
     {"ctrl+]", "", ""}},
    {"tui.editor.jump_backward",
     "Jump backward to character",
     {"ctrl+alt+]", "", ""}},
    {"tui.editor.page_up", "Page up", {"page_up", "ctrl+page_up", ""}},
    {"tui.editor.page_down", "Page down", {"page_down", "ctrl+page_down", ""}},
    {"tui.editor.delete_char_backward",
     "Delete char backward",
     {"backspace", "", ""}},
    {"tui.editor.delete_char_forward",
     "Delete char forward",
     {"delete", "ctrl+d", ""}},
    {"tui.editor.delete_word_backward",
     "Delete word backward",
     {"ctrl+w", "alt+backspace", ""}},
    {"tui.editor.delete_word_forward",
     "Delete word forward",
     {"alt+d", "alt+delete", ""}},
    {"tui.editor.delete_to_line_start",
     "Delete to line start",
     {"ctrl+u", "", ""}},
    {"tui.editor.delete_to_line_end", "Delete to line end", {"ctrl+k", "", ""}},
    {"tui.editor.yank", "Yank", {"ctrl+y", "", ""}},
    {"tui.editor.yank_pop", "Yank pop", {"alt+y", "", ""}},
    {"tui.editor.undo", "Undo", {"ctrl+-", "", ""}},
    // Input
    {"tui.input.new_line", "Insert newline", {"shift+enter", "ctrl+j", ""}},
    {"tui.input.submit", "Submit prompt", {"enter", "", ""}},
    {"tui.input.tab", "Autocomplete / toggle scope", {"tab", "", ""}},
    {"tui.input.copy", "Copy selection", {"ctrl+c", "", ""}},
    // Select overlays
    {"tui.select.up", "Move selection up", {"up", "", ""}},
    {"tui.select.down", "Move selection down", {"down", "", ""}},
    {"tui.select.page_up", "Selection page up", {"page_up", "", ""}},
    {"tui.select.page_down", "Selection page down", {"page_down", "", ""}},
    {"tui.select.confirm", "Confirm selection", {"enter", "", ""}},
    {"tui.select.cancel", "Cancel overlay", {"escape", "ctrl+c", ""}},
    // Fullscreen viewport navigation
    {"tui.alt_screen.page_up",
     "Scroll transcript up a page",
     {"page_up", "", ""}},
    {"tui.alt_screen.page_down",
     "Scroll transcript down a page",
     {"page_down", "", ""}},
    {"tui.alt_screen.half_page_up",
     "Scroll transcript up half a page",
     {"", "", ""}},
    {"tui.alt_screen.half_page_down",
     "Scroll transcript down half a page",
     {"", "", ""}},
    {"tui.alt_screen.line_up", "Scroll transcript up one line", {"", "", ""}},
    {"tui.alt_screen.line_down",
     "Scroll transcript down one line",
     {"", "", ""}},
    {"tui.alt_screen.previous_prompt",
     "Jump to previous prompt",
     {"shift+ctrl+up", "ctrl+up", ""}},
    {"tui.alt_screen.next_prompt",
     "Jump to next prompt",
     {"shift+ctrl+down", "ctrl+down", ""}},
    {"tui.alt_screen.search", "Search transcript", {"shift+ctrl+f", "", ""}},
    {"tui.alt_screen.search_next",
     "Select next search match",
     {"enter", "ctrl+g", ""}},
    {"tui.alt_screen.search_previous",
     "Select previous search match",
     {"shift+enter", "shift+ctrl+g", ""}},
    {"tui.alt_screen.search_close",
     "Close transcript search",
     {"escape", "", ""}},
    {"tui.alt_screen.top", "Scroll transcript to top", {"ctrl+home", "", ""}},
    {"tui.alt_screen.bottom",
     "Scroll transcript to bottom",
     {"ctrl+end", "", ""}},
    // App actions
    {"app.interrupt", "Cancel or abort active run", {"escape", "", ""}},
    {"app.clear", "Clear editor / interrupt", {"ctrl+c", "", ""}},
    {"app.exit", "Exit when editor is empty", {"ctrl+d", "", ""}},
    {"app.suspend", "Suspend to background", {"ctrl+z", "", ""}},
    {"app.thinking.cycle", "Cycle thinking level", {"shift+tab", "", ""}},
    {"app.thinking.save", "Save thinking level", {"ctrl+s", "", ""}},
    {"app.model.cycle_forward", "Cycle to next model", {"ctrl+p", "", ""}},
    {"app.model.cycle_backward",
     "Cycle to previous model",
     {"shift+ctrl+p", "", ""}},
    {"app.model.select", "Open model selector", {"ctrl+l", "", ""}},
    {"app.tools.expand", "Toggle tool output folding", {"ctrl+o", "", ""}},
    {"app.thinking.toggle",
     "Toggle thinking block folding",
     {"ctrl+t", "", ""}},
    {"app.editor.external", "Open external editor", {"ctrl+g", "", ""}},
    {"app.message.copy",
     "Copy selection or last assistant message",
     {"ctrl+x", "", ""}},
    {"app.message.follow_up", "Queue follow-up message", {"alt+enter", "", ""}},
    {"app.message.dequeue",
     "Restore queued messages to editor",
     {"alt+up", "", ""}},
    {"app.clipboard.paste_image",
     "Paste image or text from clipboard",
     {"ctrl+v", "", ""}},
    {"app.session.new", "Start a new session", {"", "", ""}},
    {"app.session.tree", "Open session tree", {"", "", ""}},
    {"app.session.fork", "Fork current session", {"", "", ""}},
    {"app.session.resume", "Resume a session", {"", "", ""}},
    {"app.session.toggle_path",
     "Toggle session path display",
     {"ctrl+p", "", ""}},
    {"app.session.toggle_sort", "Toggle session sort mode", {"ctrl+s", "", ""}},
    {"app.session.toggle_named_filter",
     "Toggle named session filter",
     {"ctrl+n", "", ""}},
    {"app.session.rename", "Rename session", {"ctrl+r", "", ""}},
    {"app.session.delete", "Delete session in /resume", {"ctrl+d", "", ""}},
    {"app.session.delete_noninvasive",
     "Delete session when query is empty",
     {"ctrl+backspace", "", ""}},
    {"app.tree.fold_or_up",
     "Fold tree branch or move up",
     {"ctrl+left", "alt+left", ""}},
    {"app.tree.unfold_or_down",
     "Unfold tree branch or move down",
     {"ctrl+right", "alt+right", ""}},
    {"app.tree.edit_label",
     "Edit bookmark label in /tree",
     {"shift+l", "", ""}},
    {"app.tree.toggle_label_timestamp",
     "Toggle tree label timestamps",
     {"shift+t", "", ""}},
    {"app.tree.filter.default",
     "Tree filter: default view",
     {"ctrl+d", "", ""}},
    {"app.tree.filter.no_tools",
     "Tree filter: hide tool results",
     {"ctrl+t", "", ""}},
    {"app.tree.filter.user_only",
     "Tree filter: user messages only",
     {"ctrl+u", "", ""}},
    {"app.tree.filter.labeled_only",
     "Tree filter: labeled entries only",
     {"ctrl+l", "", ""}},
    {"app.tree.filter.all",
     "Tree filter: show all entries",
     {"ctrl+a", "", ""}},
    {"app.tree.filter.cycle_forward",
     "Tree filter: cycle forward",
     {"ctrl+o", "", ""}},
    {"app.tree.filter.cycle_backward",
     "Tree filter: cycle backward",
     {"shift+ctrl+o", "", ""}},
    {"app.models.save", "Save model selection", {"ctrl+s", "", ""}},
    {"app.models.enable_all", "Enable all scoped models", {"ctrl+a", "", ""}},
    {"app.models.clear_all", "Clear all scoped models", {"ctrl+x", "", ""}},
    {"app.models.toggle_provider",
     "Toggle all models for provider",
     {"ctrl+p", "", ""}},
    {"app.models.reorder_up", "Move model up in order", {"alt+up", "", ""}},
    {"app.models.reorder_down",
     "Move model down in order",
     {"alt+down", "", ""}},
}};

consteval std::array<std::size_t, kSupportedKeybindings.size()>
BuildSortedSpecIndex() {
  std::array<std::size_t, kSupportedKeybindings.size()> order{};
  for (std::size_t i = 0; i < order.size(); ++i) {
    order[i] = i;
  }
  std::sort(order.begin(), order.end(), [](std::size_t a, std::size_t b) {
    return kSupportedKeybindings[a].id < kSupportedKeybindings[b].id;
  });
  return order;
}

constexpr auto kSortedSpecIndex = BuildSortedSpecIndex();

consteval bool AllSpecIdsUnique() {
  for (std::size_t i = 1; i < kSortedSpecIndex.size(); ++i) {
    if (kSupportedKeybindings[kSortedSpecIndex[i - 1]].id ==
        kSupportedKeybindings[kSortedSpecIndex[i]].id) {
      return false;
    }
  }
  return true;
}
static_assert(AllSpecIdsUnique(), "duplicate keybinding action id");

[[nodiscard]] const KeybindingSpec* FindSpec(
    std::string_view action_id) noexcept {
  const auto it =
      std::lower_bound(kSortedSpecIndex.begin(), kSortedSpecIndex.end(),
                       action_id, [](std::size_t idx, std::string_view target) {
                         return kSupportedKeybindings[idx].id < target;
                       });
  if (it == kSortedSpecIndex.end() ||
      kSupportedKeybindings[*it].id != action_id) {
    return nullptr;
  }
  return &kSupportedKeybindings[*it];
}

constexpr std::array<std::pair<Key, std::string_view>, 27> kNamedKeyNames = {{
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

constexpr std::array<std::pair<std::string_view, std::uint8_t>, 7>
    kModifierPrefixes = {{
        {"shift+", 1U},
        {"ctrl+", 2U},
        {"control+", 2U},
        {"alt+", 4U},
        {"meta+", 4U},
        {"option+", 4U},
        {"super+", 8U},
    }};

constexpr std::array<std::pair<std::string_view, std::string_view>, 6>
    kKeyNameAliases = {{
        {"esc", "escape"},
        {"return", "enter"},
        {"pageup", "page_up"},
        {"pgup", "page_up"},
        {"pagedown", "page_down"},
        {"pgdn", "page_down"},
    }};

std::string JoinStrings(const std::vector<std::string>& items,
                        std::string_view sep) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      out += sep;
    }
    out += items[i];
  }
  return out;
}

std::string FormatKeyWithModifiers(std::string_view base, bool shift, bool ctrl,
                                   bool alt, bool super) {
  std::string out;
  out.reserve(base.size() + 24);
  if (shift) out += "shift+";
  if (ctrl) out += "ctrl+";
  if (alt) out += "alt+";
  if (super) out += "super+";
  out += base;
  return out;
}

std::optional<std::vector<std::string>> ParseKeybindingValue(
    pike::json::View value) {
  if (const auto s = value.AsString(); s.has_value()) {
    std::vector<std::string> keys;
    if (std::string norm = NormalizeKeyId(*s); !norm.empty()) {
      keys.push_back(std::move(norm));
    }
    return keys;
  }
  if (value.IsArray()) {
    std::vector<std::string> keys;
    keys.reserve(value.Size());
    for (auto it = value.ArrayIter(); it.Next();) {
      const auto item = it.Value().AsString();
      if (!item.has_value()) {
        return std::nullopt;
      }
      if (std::string norm = NormalizeKeyId(*item); !norm.empty()) {
        keys.push_back(std::move(norm));
      }
    }
    return keys;
  }
  return std::nullopt;
}

std::string_view FormatKeyToBuf(std::array<char, 48>& buf,
                                std::string_view base, bool shift, bool ctrl,
                                bool alt, bool super) noexcept {
  std::size_t n = 0;
  auto push = [&](std::string_view s) noexcept {
    if (n + s.size() <= buf.size()) {
      std::copy(s.begin(), s.end(), buf.data() + n);
      n += s.size();
    }
  };
  if (shift) push("shift+");
  if (ctrl) push("ctrl+");
  if (alt) push("alt+");
  if (super) push("super+");
  push(base);
  return {buf.data(), n};
}

std::string_view CanonicalKeyIdToBuf(const InputEvent& event,
                                     std::array<char, 48>& buf) noexcept {
  if (event.key == Key::kText || event.key == Key::kModifiedChar) {
    if (event.text.size() != 1) return {};
    const unsigned char raw = static_cast<unsigned char>(event.text[0]);
    if (raw < 0x20 || raw > 0x7E) return {};
    const char ch = static_cast<char>(raw);
    const bool shift = event.shift || (ch >= 'A' && ch <= 'Z');
    if (ch == ' ') {
      return FormatKeyToBuf(buf, "space", shift, event.ctrl, event.alt,
                            event.super);
    }
    const char lower = static_cast<char>(std::tolower(raw));
    return FormatKeyToBuf(buf, std::string_view{&lower, 1}, shift, event.ctrl,
                          event.alt, event.super);
  }
  if (event.key == Key::kNewline) {
    return event.from_ctrl_j
               ? FormatKeyToBuf(buf, "j", event.shift, /*ctrl=*/true, event.alt,
                                event.super)
               : FormatKeyToBuf(buf, "enter", /*shift=*/true, event.ctrl,
                                event.alt, event.super);
  }
  if (event.key == Key::kAltEnter) {
    return FormatKeyToBuf(buf, "enter", event.shift, event.ctrl, /*alt=*/true,
                          event.super);
  }
  if (event.key == Key::kShiftTab) {
    return FormatKeyToBuf(buf, "tab", /*shift=*/true, event.ctrl, event.alt,
                          event.super);
  }
  for (const auto& [k, name] : kNamedKeyNames) {
    if (k == event.key) {
      return FormatKeyToBuf(buf, name, event.shift, event.ctrl, event.alt,
                            event.super);
    }
  }
  return {};
}

}  // namespace

std::string NormalizeKeyId(std::string_view key_id) {
  std::uint8_t mods = 0U;
  std::string lower = pike::ToLowerAscii(key_id);
  std::string_view rest{lower};

  bool matched = true;
  while (matched) {
    matched = false;
    for (const auto& [prefix, bit] : kModifierPrefixes) {
      if (rest.starts_with(prefix)) {
        mods = static_cast<std::uint8_t>(mods | bit);
        rest.remove_prefix(prefix.size());
        matched = true;
        break;
      }
    }
  }
  if (rest.empty()) {
    return {};
  }

  for (const auto& [alias, canonical] : kKeyNameAliases) {
    if (rest == alias) {
      rest = canonical;
      break;
    }
  }
  return FormatKeyWithModifiers(rest, (mods & 1U) != 0U, (mods & 2U) != 0U,
                                (mods & 4U) != 0U, (mods & 8U) != 0U);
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
  if (json_text.empty()) {
    return;
  }

  auto doc = pike::json::ParseDoc(json_text);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    constexpr std::string_view kErr =
        "invalid keybindings.json: expected JSON object";
    warnings_.emplace_back(kErr);
    if (error_out != nullptr) {
      *error_out = std::string{kErr};
    }
    return;
  }

  std::map<std::string_view, pike::json::View> raw_entries;
  for (auto it = doc->Root().ObjectIter(); it.Next();) {
    raw_entries.insert_or_assign(it.Key(), it.Value());
  }

  for (const auto& [raw_key, raw_val] : raw_entries) {
    if (raw_key == "$schema") {
      continue;
    }
    if (FindSpec(raw_key) != nullptr) {
      auto parsed_keys = ParseKeybindingValue(raw_val);
      if (!parsed_keys.has_value()) {
        warnings_.push_back("invalid value for keybindings.json key '" +
                            std::string{raw_key} +
                            "': expected key string or string array");
        continue;
      }
      user_overrides_[std::string{raw_key}] = std::move(*parsed_keys);
      continue;
    }
    warnings_.push_back("unknown keybindings.json key '" +
                        std::string{raw_key} + "' (check spelling)");
  }

  if (error_out != nullptr && !warnings_.empty()) {
    *error_out = JoinStrings(warnings_, "; ");
  }
  RebuildConflicts();
}

void KeybindingsManager::LoadFromFile(std::string_view path,
                                      std::string* error_out) {
  auto content = pike::ReadFileToString(std::string{path});
  if (!content.has_value()) {
    ResetDefaults();
    return;
  }
  LoadFromJsonString(pike::StripUtf8BomView(*content), error_out);
}

void KeybindingsManager::RebuildConflicts() {
  conflicts_.clear();
  if (user_overrides_.empty()) {
    return;
  }
  std::unordered_map<std::string, std::vector<std::string>> user_claims;
  for (const KeybindingSpec& spec : kSupportedKeybindings) {
    if (const auto it = user_overrides_.find(spec.id);
        it != user_overrides_.end()) {
      for (const std::string& k : it->second) {
        user_claims[k].emplace_back(spec.id);
      }
    }
  }
  for (auto& [key, actions] : user_claims) {
    if (actions.size() > 1) {
      conflicts_.push_back(
          KeybindingConflict{.key = key, .actions = std::move(actions)});
    }
  }
}

bool KeybindingsManager::MatchesKeyId(
    std::string_view canonical_key_id,
    std::string_view action_id) const noexcept {
  if (canonical_key_id.empty()) {
    return false;
  }
  if (!user_overrides_.empty()) {
    if (const auto it = user_overrides_.find(action_id);
        it != user_overrides_.end()) {
      for (const std::string& bound : it->second) {
        if (bound == canonical_key_id) {
          return true;
        }
      }
      return false;
    }
  }
  const KeybindingSpec* spec = FindSpec(action_id);
  if (spec == nullptr) {
    return false;
  }
  for (const std::string_view bound : spec->default_keys) {
    if (!bound.empty() && bound == canonical_key_id) {
      return true;
    }
  }
  return false;
}

bool KeybindingsManager::Matches(const InputEvent& event,
                                 std::string_view action_id) const {
  std::array<char, 48> buf{};
  return MatchesKeyId(CanonicalKeyIdToBuf(event, buf), action_id);
}

std::vector<std::string> KeybindingsManager::KeysFor(
    std::string_view action_id) const {
  if (!user_overrides_.empty()) {
    if (const auto it = user_overrides_.find(action_id);
        it != user_overrides_.end()) {
      return it->second;
    }
  }
  const KeybindingSpec* spec = FindSpec(action_id);
  if (spec == nullptr) {
    return {};
  }
  std::vector<std::string> out;
  for (const std::string_view k : spec->default_keys) {
    if (!k.empty()) {
      out.emplace_back(k);
    }
  }
  return out;
}

std::vector<std::string> KeybindingsManager::FormatHotkeysLines() const {
  std::vector<std::string> lines;
  lines.reserve(kSupportedKeybindings.size() + conflicts_.size() + 4);
  for (const KeybindingSpec& spec : kSupportedKeybindings) {
    const std::vector<std::string> keys = KeysFor(spec.id);
    std::string row =
        keys.empty() ? std::string{"(unbound)"} : JoinStrings(keys, ", ");
    if (row.size() < 22) {
      row.append(22 - row.size(), ' ');
    } else {
      row += "  ";
    }
    row.append(spec.description);
    row += "  [";
    row.append(spec.id);
    row.push_back(']');
    lines.push_back(std::move(row));
  }
  if (!conflicts_.empty()) {
    lines.emplace_back();
    lines.push_back("Conflicts in keybindings.json:");
    for (const KeybindingConflict& c : conflicts_) {
      lines.push_back("  " + c.key + ": " + JoinStrings(c.actions, ", "));
    }
  }
  return lines;
}

}  // namespace pike::tui
