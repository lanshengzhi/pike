#include "Keybindings.hpp"

#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui {

// ---- Declarative keybindings Wire types (ADR-0013) --------------------------
// Mirrors `#/$defs/KeybindingValue` in
// `spec/pi/schemas/keybindings.schema.json` (pi v1.6.0).
namespace keybindings_wire {

using KeybindingList = std::vector<std::string>;
using KeybindingValueWire = std::variant<std::string, KeybindingList>;

}  // namespace keybindings_wire

namespace {

struct KeybindingSpec {
  std::string_view id;
  std::string_view description;
  std::array<std::string_view, 2> default_keys;
};

// Supported pi v1.6.0 keybinding actions. Mechanically checked against
// `spec/pi/parity/keybindings.parity.json` by `scripts/check_pi_parity.py`.
constexpr std::array<KeybindingSpec, 46> kSupportedKeybindings = {{
    // Editor
    {.id = "tui.editor.cursorUp",
     .description = "Move cursor up",
     .default_keys = {"up", ""}},
    {.id = "tui.editor.cursorDown",
     .description = "Move cursor down",
     .default_keys = {"down", ""}},
    {.id = "tui.editor.cursorLeft",
     .description = "Move cursor left",
     .default_keys = {"left", "ctrl+b"}},
    {.id = "tui.editor.cursorRight",
     .description = "Move cursor right",
     .default_keys = {"right", "ctrl+f"}},
    {.id = "tui.editor.cursorLineStart",
     .description = "Move to line start",
     .default_keys = {"home", "ctrl+a"}},
    {.id = "tui.editor.cursorLineEnd",
     .description = "Move to line end",
     .default_keys = {"end", "ctrl+e"}},
    {.id = "tui.editor.deleteCharBackward",
     .description = "Delete char backward",
     .default_keys = {"backspace", ""}},
    {.id = "tui.editor.deleteCharForward",
     .description = "Delete char forward",
     .default_keys = {"delete", "ctrl+d"}},
    {.id = "tui.editor.deleteWordBackward",
     .description = "Delete word backward",
     .default_keys = {"ctrl+w", "alt+backspace"}},
    {.id = "tui.editor.deleteToLineStart",
     .description = "Delete to line start",
     .default_keys = {"ctrl+u", ""}},
    {.id = "tui.editor.deleteToLineEnd",
     .description = "Delete to line end",
     .default_keys = {"ctrl+k", ""}},
    // Input
    {.id = "tui.input.newLine",
     .description = "Insert newline",
     .default_keys = {"shift+enter", "ctrl+j"}},
    {.id = "tui.input.submit",
     .description = "Submit prompt",
     .default_keys = {"enter", ""}},
    {.id = "tui.input.tab",
     .description = "Autocomplete / toggle scope",
     .default_keys = {"tab", ""}},
    // Select overlays
    {.id = "tui.select.up",
     .description = "Move selection up",
     .default_keys = {"up", ""}},
    {.id = "tui.select.down",
     .description = "Move selection down",
     .default_keys = {"down", ""}},
    {.id = "tui.select.pageUp",
     .description = "Selection page up",
     .default_keys = {"pageUp", ""}},
    {.id = "tui.select.pageDown",
     .description = "Selection page down",
     .default_keys = {"pageDown", ""}},
    {.id = "tui.select.confirm",
     .description = "Confirm selection",
     .default_keys = {"enter", ""}},
    {.id = "tui.select.cancel",
     .description = "Cancel overlay",
     .default_keys = {"escape", "ctrl+c"}},
    // Fullscreen viewport navigation
    {.id = "tui.altScreen.pageUp",
     .description = "Scroll transcript up a page",
     .default_keys = {"pageUp", ""}},
    {.id = "tui.altScreen.pageDown",
     .description = "Scroll transcript down a page",
     .default_keys = {"pageDown", ""}},
    {.id = "tui.altScreen.top",
     .description = "Scroll transcript to top",
     .default_keys = {"ctrl+home", ""}},
    {.id = "tui.altScreen.bottom",
     .description = "Scroll transcript to bottom",
     .default_keys = {"ctrl+end", ""}},
    // App actions (pi parity)
    {.id = "app.interrupt",
     .description = "Cancel or abort active run",
     .default_keys = {"escape", ""}},
    {.id = "app.clear",
     .description = "Clear editor / interrupt",
     .default_keys = {"ctrl+c", ""}},
    {.id = "app.exit",
     .description = "Exit when editor is empty",
     .default_keys = {"ctrl+d", ""}},
    {.id = "app.thinking.cycle",
     .description = "Cycle thinking level",
     .default_keys = {"shift+tab", ""}},
    {.id = "app.model.cycleForward",
     .description = "Cycle to next model",
     .default_keys = {"ctrl+p", ""}},
    {.id = "app.model.cycleBackward",
     .description = "Cycle to previous model",
     .default_keys = {"shift+ctrl+p", ""}},
    {.id = "app.model.select",
     .description = "Open model selector",
     .default_keys = {"ctrl+l", ""}},
    {.id = "app.tools.expand",
     .description = "Toggle tool output folding",
     .default_keys = {"ctrl+o", ""}},
    {.id = "app.thinking.toggle",
     .description = "Toggle thinking block folding",
     .default_keys = {"ctrl+t", ""}},
    {.id = "app.editor.external",
     .description = "Open external editor",
     .default_keys = {"ctrl+g", ""}},
    {.id = "app.message.copy",
     .description = "Copy selection or last assistant message",
     .default_keys = {"ctrl+x", ""}},
    {.id = "app.message.followUp",
     .description = "Queue follow-up message",
     .default_keys = {"alt+enter", ""}},
    {.id = "app.message.dequeue",
     .description = "Restore queued messages to editor",
     .default_keys = {"alt+up", ""}},
    {.id = "app.session.new",
     .description = "Start a new session",
     .default_keys = {"", ""}},
    {.id = "app.session.tree",
     .description = "Open session tree",
     .default_keys = {"", ""}},
    {.id = "app.session.fork",
     .description = "Fork current session",
     .default_keys = {"", ""}},
    {.id = "app.session.resume",
     .description = "Resume a session",
     .default_keys = {"", ""}},
    {.id = "app.session.delete",
     .description = "Delete session in /resume",
     .default_keys = {"ctrl+d", ""}},
    {.id = "app.tree.editLabel",
     .description = "Edit bookmark label in /tree",
     .default_keys = {"shift+l", ""}},
    {.id = "app.models.save",
     .description = "Save scoped models",
     .default_keys = {"ctrl+s", ""}},
    {.id = "app.models.enableAll",
     .description = "Enable all scoped models",
     .default_keys = {"ctrl+a", ""}},
    {.id = "app.models.clearAll",
     .description = "Clear all scoped models",
     .default_keys = {"ctrl+x", ""}},
}};

// Upstream pi v1.6.0 keybinding keys intentionally excluded from Pike
// (ADR-0013). Mechanically verified against
// `spec/pi/parity/keybindings.parity.json`.
constexpr std::array<std::string_view, 0> kExcludedPiKeybindings = {};

// Valid upstream pi v1.6.0 keybinding actions deferred to Phase 7 (#28).
// Silently ignored on load so shared pi keybindings.json files interoperate
// without false warnings. Mechanically verified against
// `spec/pi/parity/keybindings.parity.json`.
constexpr std::array<std::string_view, 44> kDeferredPiKeybindings = {
    "app.clipboard.pasteImage",
    "app.models.reorderDown",
    "app.models.reorderUp",
    "app.models.toggleProvider",
    "app.session.deleteNoninvasive",
    "app.session.rename",
    "app.session.toggleNamedFilter",
    "app.session.togglePath",
    "app.session.toggleSort",
    "app.suspend",
    "app.thinking.save",
    "app.tree.filter.all",
    "app.tree.filter.cycleBackward",
    "app.tree.filter.cycleForward",
    "app.tree.filter.default",
    "app.tree.filter.labeledOnly",
    "app.tree.filter.noTools",
    "app.tree.filter.userOnly",
    "app.tree.foldOrUp",
    "app.tree.toggleLabelTimestamp",
    "app.tree.unfoldOrDown",
    "tui.altScreen.halfPageDown",
    "tui.altScreen.halfPageUp",
    "tui.altScreen.lineDown",
    "tui.altScreen.lineUp",
    "tui.altScreen.nextPrompt",
    "tui.altScreen.previousPrompt",
    "tui.altScreen.search",
    "tui.altScreen.searchClose",
    "tui.altScreen.searchNext",
    "tui.altScreen.searchPrevious",
    "tui.editor.cursorWordLeft",
    "tui.editor.cursorWordRight",
    "tui.editor.deleteWordForward",
    "tui.editor.historyNext",
    "tui.editor.historyPrevious",
    "tui.editor.jumpBackward",
    "tui.editor.jumpForward",
    "tui.editor.pageDown",
    "tui.editor.pageUp",
    "tui.editor.undo",
    "tui.editor.yank",
    "tui.editor.yankPop",
    "tui.input.copy",
};

[[nodiscard]] bool IsSupportedKeybinding(std::string_view key) noexcept {
  return std::any_of(
      kSupportedKeybindings.begin(), kSupportedKeybindings.end(),
      [key](const KeybindingSpec& spec) { return spec.id == key; });
}

[[nodiscard]] bool IsSilentlyIgnoredPiKeybinding(
    std::string_view key) noexcept {
  return std::find(kExcludedPiKeybindings.begin(), kExcludedPiKeybindings.end(),
                   key) != kExcludedPiKeybindings.end() ||
         std::find(kDeferredPiKeybindings.begin(), kDeferredPiKeybindings.end(),
                   key) != kDeferredPiKeybindings.end();
}

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string JoinDiagnostics(const std::vector<std::string>& items) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      out += "; ";
    }
    out += items[i];
  }
  return out;
}

std::vector<KeybindingDefinition> DefaultDefinitions() {
  std::vector<KeybindingDefinition> defs;
  defs.reserve(kSupportedKeybindings.size());
  for (const KeybindingSpec& spec : kSupportedKeybindings) {
    KeybindingDefinition def;
    def.id = std::string{spec.id};
    def.description = std::string{spec.description};
    for (const std::string_view key : spec.default_keys) {
      if (!key.empty()) {
        def.default_keys.emplace_back(key);
      }
    }
    defs.push_back(std::move(def));
  }
  return defs;
}

std::vector<std::string> NormalizeWireValue(
    const keybindings_wire::KeybindingValueWire& wire_val) {
  std::vector<std::string> keys;
  std::visit(
      [&](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, std::string>) {
          const std::string norm = NormalizeKeyId(v);
          if (!norm.empty()) {
            keys.push_back(norm);
          }
        } else if constexpr (std::is_same_v<T,
                                            keybindings_wire::KeybindingList>) {
          keys.reserve(v.size());
          for (const std::string& item : v) {
            const std::string norm = NormalizeKeyId(item);
            if (!norm.empty()) {
              keys.push_back(norm);
            }
          }
        } else {
          static_assert(kAlwaysFalse<T>,
                        "unhandled KeybindingValueWire alternative");
        }
      },
      wire_val);
  return keys;
}

}  // namespace

std::string NormalizeKeyId(std::string_view key_id) {
  bool shift = false;
  bool ctrl = false;
  bool alt = false;
  bool super = false;
  std::string base;

  std::size_t pos = 0;
  while (pos <= key_id.size()) {
    const std::size_t plus = key_id.find('+', pos);
    const std::string_view part = plus == std::string_view::npos
                                      ? key_id.substr(pos)
                                      : key_id.substr(pos, plus - pos);
    const std::string lower = ToLowerAscii(part);
    if (lower == "shift") {
      shift = true;
    } else if (lower == "ctrl" || lower == "control") {
      ctrl = true;
    } else if (lower == "alt" || lower == "meta" || lower == "option") {
      alt = true;
    } else if (lower == "super") {
      super = true;
    } else if (!lower.empty()) {
      if (lower == "esc") {
        base = "escape";
      } else if (lower == "return") {
        base = "enter";
      } else if (lower == "pageup" || lower == "pgup") {
        base = "pageUp";
      } else if (lower == "pagedown" || lower == "pgdn") {
        base = "pageDown";
      } else {
        base = lower;
      }
    }
    if (plus == std::string_view::npos) {
      break;
    }
    pos = plus + 1;
  }

  std::string out;
  if (shift) out += "shift+";
  if (ctrl) out += "ctrl+";
  if (alt) out += "alt+";
  if (super) out += "super+";
  out += base;
  return out;
}

namespace {

std::string CanonicalVerticalNavId(std::string_view dir,
                                   const InputEvent& event) {
  if (event.alt) return "alt+" + std::string{dir};
  if (event.ctrl && event.shift) return "shift+ctrl+" + std::string{dir};
  if (event.ctrl) return "ctrl+" + std::string{dir};
  return std::string{dir};
}

std::string CanonicalHorizontalNavId(std::string_view dir,
                                     const InputEvent& event) {
  if (event.ctrl) return "ctrl+" + std::string{dir};
  if (event.alt) return "alt+" + std::string{dir};
  return std::string{dir};
}

std::string CanonicalTextKeyId(const InputEvent& event) {
  if (event.text.size() != 1) {
    return {};
  }
  const char ch = event.text[0];
  const char lower =
      static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  if (event.alt) {
    return std::string{"alt+"} + lower;
  }
  if (ch >= 'A' && ch <= 'Z') {
    return std::string{"shift+"} + lower;
  }
  return std::string{1, ch};
}

}  // namespace

std::string CanonicalKeyId(const InputEvent& event) {
  switch (event.key) {
    case Key::kEnter:
      return "enter";
    case Key::kNewline:
      return event.from_ctrl_j ? "ctrl+j" : "shift+enter";
    case Key::kAltEnter:
      return "alt+enter";
    case Key::kTab:
      return "tab";
    case Key::kShiftTab:
      return "shift+tab";
    case Key::kBackspace:
      return event.alt ? "alt+backspace" : "backspace";
    case Key::kDelete:
      return "delete";
    case Key::kLeft:
      return CanonicalHorizontalNavId("left", event);
    case Key::kRight:
      return CanonicalHorizontalNavId("right", event);
    case Key::kUp:
      return CanonicalVerticalNavId("up", event);
    case Key::kDown:
      return CanonicalVerticalNavId("down", event);
    case Key::kHome:
      return event.ctrl ? "ctrl+home" : "home";
    case Key::kEnd:
      return event.ctrl ? "ctrl+end" : "end";
    case Key::kPageUp:
      return event.ctrl ? "ctrl+pageUp" : "pageUp";
    case Key::kPageDown:
      return event.ctrl ? "ctrl+pageDown" : "pageDown";
    case Key::kEscape:
      return "escape";
    case Key::kCtrlA:
      return "ctrl+a";
    case Key::kCtrlB:
      return "ctrl+b";
    case Key::kCtrlC:
      return "ctrl+c";
    case Key::kCtrlD:
      return "ctrl+d";
    case Key::kCtrlE:
      return "ctrl+e";
    case Key::kCtrlF:
      return "ctrl+f";
    case Key::kCtrlG:
      return "ctrl+g";
    case Key::kCtrlK:
      return "ctrl+k";
    case Key::kCtrlL:
      return "ctrl+l";
    case Key::kCtrlN:
      return "ctrl+n";
    case Key::kCtrlO:
      return "ctrl+o";
    case Key::kCtrlP:
      return event.shift ? "shift+ctrl+p" : "ctrl+p";
    case Key::kCtrlS:
      return "ctrl+s";
    case Key::kCtrlT:
      return "ctrl+t";
    case Key::kCtrlU:
      return "ctrl+u";
    case Key::kCtrlW:
      return "ctrl+w";
    case Key::kCtrlX:
      return "ctrl+x";
    case Key::kText:
      return CanonicalTextKeyId(event);
    case Key::kMouse:
    case Key::kTerminalColorReply:
    case Key::kTerminalDeviceAttributes:
    case Key::kTerminalColorScheme:
      return {};
  }
  return {};
}

KeybindingsManager::KeybindingsManager() : definitions_(DefaultDefinitions()) {
  Rebuild();
}

void KeybindingsManager::ResetDefaults() {
  user_overrides_.clear();
  warnings_.clear();
  Rebuild();
}

void KeybindingsManager::LoadFromJsonString(std::string_view json_text,
                                            std::string* error_out) {
  user_overrides_.clear();
  warnings_.clear();
  if (json_text.empty()) {
    Rebuild();
    return;
  }

  std::map<std::string, glz::raw_json> raw_entries{};
  if (const auto ec = glz::read_json(raw_entries, json_text); ec) {
    constexpr std::string_view kErr =
        "invalid keybindings.json: expected JSON object";
    warnings_.emplace_back(kErr);
    if (error_out != nullptr) {
      *error_out = std::string{kErr};
    }
    Rebuild();
    return;
  }

  // Three-state key triage (ADR-0013):
  // 1. Supported keys decode through `KeybindingValueWire` with per-key error
  //    isolation so one bad value never discards valid overrides.
  // 2. Valid upstream pi v1.6.0 excluded/deferred keys are silently ignored.
  // 3. Truly unknown keys (typos or retired legacy names) emit a warning.
  for (const auto& [raw_key, raw_val] : raw_entries) {
    if (raw_key == "$schema") {
      continue;
    }
    if (IsSupportedKeybinding(raw_key)) {
      keybindings_wire::KeybindingValueWire wire_val{};
      if (const auto ec = glz::read_json(wire_val, raw_val.str); ec) {
        warnings_.push_back("invalid value for keybindings.json key '" +
                            raw_key + "': expected key string or string array");
        continue;
      }
      user_overrides_[raw_key] = NormalizeWireValue(wire_val);
      continue;
    }
    if (IsSilentlyIgnoredPiKeybinding(raw_key)) {
      continue;
    }
    warnings_.push_back(
        "unknown keybindings.json key '" + raw_key +
        "' (not in pi v1.6.0 keybindings schema; check spelling)");
  }

  if (error_out != nullptr && !warnings_.empty()) {
    *error_out = JoinDiagnostics(warnings_);
  }
  Rebuild();
}

void KeybindingsManager::LoadFromFile(std::string_view path,
                                      std::string* error_out) {
  const std::string owned{path};
  std::FILE* file = std::fopen(owned.c_str(), "rb");
  if (file == nullptr) {
    ResetDefaults();
    return;
  }
  std::string content;
  char buf[4096];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), file)) {
    content.append(buf, n);
    if (n < sizeof(buf)) break;
  }
  std::fclose(file);
  if (content.starts_with("\xEF\xBB\xBF")) {
    content.erase(0, 3);
  }
  LoadFromJsonString(content, error_out);
}

void KeybindingsManager::Rebuild() {
  resolved_.clear();
  conflicts_.clear();

  std::unordered_map<std::string, std::vector<std::string>> user_claims;
  for (const KeybindingDefinition& def : definitions_) {
    const auto it = user_overrides_.find(def.id);
    std::vector<std::string> keys;
    if (it != user_overrides_.end()) {
      keys = it->second;
      for (const std::string& k : keys) {
        user_claims[k].push_back(def.id);
      }
    } else {
      for (const std::string& k : def.default_keys) {
        keys.push_back(NormalizeKeyId(k));
      }
    }
    resolved_[def.id] = std::move(keys);
  }

  for (auto& [key, actions] : user_claims) {
    if (actions.size() > 1) {
      conflicts_.push_back(
          KeybindingConflict{.key = key, .actions = std::move(actions)});
    }
  }
}

bool KeybindingsManager::Matches(const InputEvent& event,
                                 std::string_view action_id) const {
  const std::string key_id = CanonicalKeyId(event);
  if (key_id.empty()) {
    return false;
  }
  const auto it = resolved_.find(std::string{action_id});
  if (it == resolved_.end()) {
    return false;
  }
  for (const std::string& bound : it->second) {
    if (bound == key_id) {
      return true;
    }
  }
  return false;
}

std::vector<std::string> KeybindingsManager::KeysFor(
    std::string_view action_id) const {
  const auto it = resolved_.find(std::string{action_id});
  if (it == resolved_.end()) {
    return {};
  }
  return it->second;
}

std::vector<std::string> KeybindingsManager::FormatHotkeysLines() const {
  std::vector<std::string> lines;
  lines.reserve(definitions_.size() + conflicts_.size() + 4);
  for (const KeybindingDefinition& def : definitions_) {
    const std::vector<std::string> keys = KeysFor(def.id);
    std::string key_str;
    if (keys.empty()) {
      key_str = "(unbound)";
    } else {
      for (std::size_t i = 0; i < keys.size(); ++i) {
        if (i > 0) key_str += ", ";
        key_str += keys[i];
      }
    }
    std::string row = key_str;
    if (row.size() < 22) {
      row.append(22 - row.size(), ' ');
    } else {
      row += "  ";
    }
    row += def.description;
    row += "  [" + def.id + "]";
    lines.push_back(std::move(row));
  }
  if (!conflicts_.empty()) {
    lines.emplace_back();
    lines.push_back("Conflicts in keybindings.json:");
    for (const KeybindingConflict& c : conflicts_) {
      std::string line = "  " + c.key + ": ";
      for (std::size_t i = 0; i < c.actions.size(); ++i) {
        if (i > 0) line += ", ";
        line += c.actions[i];
      }
      lines.push_back(std::move(line));
    }
  }
  return lines;
}

}  // namespace pike::tui
