#include "Keybindings.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string MigrateLegacyName(std::string_view name) {
  static const std::unordered_map<std::string_view, std::string_view> kMap = {
      {"cursorUp", "tui.editor.cursorUp"},
      {"cursorDown", "tui.editor.cursorDown"},
      {"cursorLeft", "tui.editor.cursorLeft"},
      {"cursorRight", "tui.editor.cursorRight"},
      {"cursorWordLeft", "tui.editor.cursorWordLeft"},
      {"cursorWordRight", "tui.editor.cursorWordRight"},
      {"cursorLineStart", "tui.editor.cursorLineStart"},
      {"cursorLineEnd", "tui.editor.cursorLineEnd"},
      {"deleteCharBackward", "tui.editor.deleteCharBackward"},
      {"deleteCharForward", "tui.editor.deleteCharForward"},
      {"deleteWordBackward", "tui.editor.deleteWordBackward"},
      {"deleteToLineStart", "tui.editor.deleteToLineStart"},
      {"deleteToLineEnd", "tui.editor.deleteToLineEnd"},
      {"newLine", "tui.input.newLine"},
      {"submit", "tui.input.submit"},
      {"tab", "tui.input.tab"},
      {"selectUp", "tui.select.up"},
      {"selectDown", "tui.select.down"},
      {"selectPageUp", "tui.select.pageUp"},
      {"selectPageDown", "tui.select.pageDown"},
      {"selectConfirm", "tui.select.confirm"},
      {"selectCancel", "tui.select.cancel"},
      {"interrupt", "app.interrupt"},
      {"clear", "app.clear"},
      {"exit", "app.exit"},
      {"cycleThinkingLevel", "app.thinking.cycle"},
      {"cycleModelForward", "app.model.cycleForward"},
      {"cycleModelBackward", "app.model.cycleBackward"},
      {"selectModel", "app.model.select"},
      {"expandTools", "app.tools.expand"},
      {"toggleThinking", "app.thinking.toggle"},
      {"externalEditor", "app.editor.external"},
      {"followUp", "app.message.followUp"},
      {"dequeue", "app.message.dequeue"},
      {"newSession", "app.session.new"},
      {"tree", "app.session.tree"},
      {"fork", "app.session.fork"},
      {"resume", "app.session.resume"},
      {"deleteSession", "app.session.delete"},
      {"treeEditLabel", "app.tree.editLabel"},
  };
  if (const auto it = kMap.find(name); it != kMap.end()) {
    return std::string{it->second};
  }
  return std::string{name};
}

std::vector<KeybindingDefinition> DefaultDefinitions() {
  return {
      // Editor
      {"tui.editor.cursorUp", "Move cursor up", {"up"}},
      {"tui.editor.cursorDown", "Move cursor down", {"down"}},
      {"tui.editor.cursorLeft", "Move cursor left", {"left", "ctrl+b"}},
      {"tui.editor.cursorRight", "Move cursor right", {"right", "ctrl+f"}},
      {"tui.editor.cursorLineStart", "Move to line start", {"home", "ctrl+a"}},
      {"tui.editor.cursorLineEnd", "Move to line end", {"end", "ctrl+e"}},
      {"tui.editor.deleteCharBackward", "Delete char backward", {"backspace"}},
      {"tui.editor.deleteCharForward",
       "Delete char forward",
       {"delete", "ctrl+d"}},
      {"tui.editor.deleteWordBackward",
       "Delete word backward",
       {"ctrl+w", "alt+backspace"}},
      {"tui.editor.deleteToLineStart", "Delete to line start", {"ctrl+u"}},
      {"tui.editor.deleteToLineEnd", "Delete to line end", {"ctrl+k"}},
      // Input
      {"tui.input.newLine", "Insert newline", {"shift+enter", "ctrl+j"}},
      {"tui.input.submit", "Submit prompt", {"enter"}},
      {"tui.input.tab", "Autocomplete / toggle scope", {"tab"}},
      // Select overlays
      {"tui.select.up", "Move selection up", {"up"}},
      {"tui.select.down", "Move selection down", {"down"}},
      {"tui.select.pageUp", "Selection page up", {"pageUp"}},
      {"tui.select.pageDown", "Selection page down", {"pageDown"}},
      {"tui.select.confirm", "Confirm selection", {"enter"}},
      {"tui.select.cancel", "Cancel overlay", {"escape", "ctrl+c"}},
      // Fullscreen viewport navigation
      {"tui.altScreen.pageUp", "Scroll transcript up a page", {"pageUp"}},
      {"tui.altScreen.pageDown", "Scroll transcript down a page", {"pageDown"}},
      {"tui.altScreen.top", "Scroll transcript to top", {"ctrl+home"}},
      {"tui.altScreen.bottom", "Scroll transcript to bottom", {"ctrl+end"}},
      // App actions (pi parity)
      {"app.interrupt", "Cancel or abort active run", {"escape"}},
      {"app.clear", "Clear editor / interrupt", {"ctrl+c"}},
      {"app.exit", "Exit when editor is empty", {"ctrl+d"}},
      {"app.thinking.cycle", "Cycle thinking level", {"shift+tab"}},
      {"app.model.cycleForward", "Cycle to next model", {"ctrl+p"}},
      {"app.model.cycleBackward", "Cycle to previous model", {"shift+ctrl+p"}},
      {"app.model.select", "Open model selector", {"ctrl+l"}},
      {"app.tools.expand", "Toggle tool output folding", {"ctrl+o"}},
      {"app.thinking.toggle", "Toggle thinking block folding", {"ctrl+t"}},
      {"app.editor.external", "Open external editor", {"ctrl+g"}},
      {"app.message.copy",
       "Copy selection or last assistant message",
       {"ctrl+x"}},
      {"app.message.followUp", "Queue follow-up message", {"alt+enter"}},
      {"app.message.dequeue", "Restore queued messages to editor", {"alt+up"}},
      {"app.session.new", "Start a new session", {}},
      {"app.session.tree", "Open session tree", {}},
      {"app.session.fork", "Fork current session", {}},
      {"app.session.resume", "Resume a session", {}},
      {"app.session.delete", "Delete session in /resume", {"ctrl+d"}},
      {"app.tree.editLabel", "Edit bookmark label in /tree", {"shift+l"}},
      {"app.models.save", "Save scoped models", {"ctrl+s"}},
      {"app.models.enableAll", "Enable all scoped models", {"ctrl+a"}},
      {"app.models.clearAll", "Clear all scoped models", {"ctrl+x"}},
  };
}

}  // namespace

std::string NormalizeKeyId(std::string_view key_id) {
  bool shift = false;
  bool ctrl = false;
  bool alt = false;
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
  Rebuild();
}

void KeybindingsManager::LoadFromJsonString(std::string_view json_text,
                                            std::string* error_out) {
  user_overrides_.clear();
  if (json_text.empty()) {
    Rebuild();
    return;
  }
  glz::generic parsed{};
  if (const auto ec = glz::read_json(parsed, json_text);
      ec || !parsed.is_object()) {
    if (error_out != nullptr) {
      *error_out = "invalid keybindings.json: expected JSON object";
    }
    Rebuild();
    return;
  }

  for (const auto& [raw_key, val] : parsed.get_object()) {
    if (raw_key == "$schema") {
      continue;
    }
    const std::string action = MigrateLegacyName(raw_key);
    std::vector<std::string> keys;
    if (val.is_string()) {
      const std::string norm = NormalizeKeyId(val.get_string());
      if (!norm.empty()) {
        keys.push_back(norm);
      }
    } else if (val.is_array()) {
      for (const glz::generic& item : val.get_array()) {
        if (item.is_string()) {
          const std::string norm = NormalizeKeyId(item.get_string());
          if (!norm.empty()) {
            keys.push_back(norm);
          }
        }
      }
    } else {
      continue;
    }
    user_overrides_[action] = std::move(keys);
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
