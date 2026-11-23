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
  std::array<std::string_view, 3> default_keys;
};

// Supported pi v1.6.0 keybinding actions. Mechanically checked against
// `spec/pi/parity/keybindings.parity.json` by `scripts/check_pi_parity.py`.
constexpr std::array<KeybindingSpec, 90> kSupportedKeybindings = {{
    // Editor
    {.id = "tui.editor.cursorUp",
     .description = "Move cursor up",
     .default_keys = {"up", "", ""}},
    {.id = "tui.editor.cursorDown",
     .description = "Move cursor down",
     .default_keys = {"down", "", ""}},
    {.id = "tui.editor.historyPrevious",
     .description = "Select previous prompt history entry",
     .default_keys = {"", "", ""}},
    {.id = "tui.editor.historyNext",
     .description = "Select next prompt history entry",
     .default_keys = {"", "", ""}},
    {.id = "tui.editor.cursorLeft",
     .description = "Move cursor left",
     .default_keys = {"left", "ctrl+b", ""}},
    {.id = "tui.editor.cursorRight",
     .description = "Move cursor right",
     .default_keys = {"right", "ctrl+f", ""}},
    {.id = "tui.editor.cursorWordLeft",
     .description = "Move cursor word left",
     .default_keys = {"alt+left", "ctrl+left", "alt+b"}},
    {.id = "tui.editor.cursorWordRight",
     .description = "Move cursor word right",
     .default_keys = {"alt+right", "ctrl+right", "alt+f"}},
    {.id = "tui.editor.cursorLineStart",
     .description = "Move to line start",
     .default_keys = {"home", "ctrl+a", ""}},
    {.id = "tui.editor.cursorLineEnd",
     .description = "Move to line end",
     .default_keys = {"end", "ctrl+e", ""}},
    {.id = "tui.editor.jumpForward",
     .description = "Jump forward to character",
     .default_keys = {"ctrl+]", "", ""}},
    {.id = "tui.editor.jumpBackward",
     .description = "Jump backward to character",
     .default_keys = {"ctrl+alt+]", "", ""}},
    {.id = "tui.editor.pageUp",
     .description = "Page up",
     .default_keys = {"pageUp", "ctrl+pageUp", ""}},
    {.id = "tui.editor.pageDown",
     .description = "Page down",
     .default_keys = {"pageDown", "ctrl+pageDown", ""}},
    {.id = "tui.editor.deleteCharBackward",
     .description = "Delete char backward",
     .default_keys = {"backspace", "", ""}},
    {.id = "tui.editor.deleteCharForward",
     .description = "Delete char forward",
     .default_keys = {"delete", "ctrl+d", ""}},
    {.id = "tui.editor.deleteWordBackward",
     .description = "Delete word backward",
     .default_keys = {"ctrl+w", "alt+backspace", ""}},
    {.id = "tui.editor.deleteWordForward",
     .description = "Delete word forward",
     .default_keys = {"alt+d", "alt+delete", ""}},
    {.id = "tui.editor.deleteToLineStart",
     .description = "Delete to line start",
     .default_keys = {"ctrl+u", "", ""}},
    {.id = "tui.editor.deleteToLineEnd",
     .description = "Delete to line end",
     .default_keys = {"ctrl+k", "", ""}},
    {.id = "tui.editor.yank",
     .description = "Yank",
     .default_keys = {"ctrl+y", "", ""}},
    {.id = "tui.editor.yankPop",
     .description = "Yank pop",
     .default_keys = {"alt+y", "", ""}},
    {.id = "tui.editor.undo",
     .description = "Undo",
     .default_keys = {"ctrl+-", "", ""}},
    // Input
    {.id = "tui.input.newLine",
     .description = "Insert newline",
     .default_keys = {"shift+enter", "ctrl+j", ""}},
    {.id = "tui.input.submit",
     .description = "Submit prompt",
     .default_keys = {"enter", "", ""}},
    {.id = "tui.input.tab",
     .description = "Autocomplete / toggle scope",
     .default_keys = {"tab", "", ""}},
    {.id = "tui.input.copy",
     .description = "Copy selection",
     .default_keys = {"ctrl+c", "", ""}},
    // Select overlays
    {.id = "tui.select.up",
     .description = "Move selection up",
     .default_keys = {"up", "", ""}},
    {.id = "tui.select.down",
     .description = "Move selection down",
     .default_keys = {"down", "", ""}},
    {.id = "tui.select.pageUp",
     .description = "Selection page up",
     .default_keys = {"pageUp", "", ""}},
    {.id = "tui.select.pageDown",
     .description = "Selection page down",
     .default_keys = {"pageDown", "", ""}},
    {.id = "tui.select.confirm",
     .description = "Confirm selection",
     .default_keys = {"enter", "", ""}},
    {.id = "tui.select.cancel",
     .description = "Cancel overlay",
     .default_keys = {"escape", "ctrl+c", ""}},
    // Fullscreen viewport navigation
    {.id = "tui.altScreen.pageUp",
     .description = "Scroll transcript up a page",
     .default_keys = {"pageUp", "", ""}},
    {.id = "tui.altScreen.pageDown",
     .description = "Scroll transcript down a page",
     .default_keys = {"pageDown", "", ""}},
    {.id = "tui.altScreen.halfPageUp",
     .description = "Scroll transcript up half a page",
     .default_keys = {"", "", ""}},
    {.id = "tui.altScreen.halfPageDown",
     .description = "Scroll transcript down half a page",
     .default_keys = {"", "", ""}},
    {.id = "tui.altScreen.lineUp",
     .description = "Scroll transcript up one line",
     .default_keys = {"", "", ""}},
    {.id = "tui.altScreen.lineDown",
     .description = "Scroll transcript down one line",
     .default_keys = {"", "", ""}},
    {.id = "tui.altScreen.previousPrompt",
     .description = "Jump to previous prompt",
     .default_keys = {"shift+ctrl+up", "ctrl+up", ""}},
    {.id = "tui.altScreen.nextPrompt",
     .description = "Jump to next prompt",
     .default_keys = {"shift+ctrl+down", "ctrl+down", ""}},
    {.id = "tui.altScreen.search",
     .description = "Search transcript",
     .default_keys = {"shift+ctrl+f", "", ""}},
    {.id = "tui.altScreen.searchNext",
     .description = "Select next search match",
     .default_keys = {"enter", "ctrl+g", ""}},
    {.id = "tui.altScreen.searchPrevious",
     .description = "Select previous search match",
     .default_keys = {"shift+enter", "shift+ctrl+g", ""}},
    {.id = "tui.altScreen.searchClose",
     .description = "Close transcript search",
     .default_keys = {"escape", "", ""}},
    {.id = "tui.altScreen.top",
     .description = "Scroll transcript to top",
     .default_keys = {"ctrl+home", "", ""}},
    {.id = "tui.altScreen.bottom",
     .description = "Scroll transcript to bottom",
     .default_keys = {"ctrl+end", "", ""}},
    // App actions (pi parity)
    {.id = "app.interrupt",
     .description = "Cancel or abort active run",
     .default_keys = {"escape", "", ""}},
    {.id = "app.clear",
     .description = "Clear editor / interrupt",
     .default_keys = {"ctrl+c", "", ""}},
    {.id = "app.exit",
     .description = "Exit when editor is empty",
     .default_keys = {"ctrl+d", "", ""}},
    {.id = "app.suspend",
     .description = "Suspend to background",
     .default_keys = {"ctrl+z", "", ""}},
    {.id = "app.thinking.cycle",
     .description = "Cycle thinking level",
     .default_keys = {"shift+tab", "", ""}},
    {.id = "app.thinking.save",
     .description = "Save thinking level",
     .default_keys = {"ctrl+s", "", ""}},
    {.id = "app.model.cycleForward",
     .description = "Cycle to next model",
     .default_keys = {"ctrl+p", "", ""}},
    {.id = "app.model.cycleBackward",
     .description = "Cycle to previous model",
     .default_keys = {"shift+ctrl+p", "", ""}},
    {.id = "app.model.select",
     .description = "Open model selector",
     .default_keys = {"ctrl+l", "", ""}},
    {.id = "app.tools.expand",
     .description = "Toggle tool output folding",
     .default_keys = {"ctrl+o", "", ""}},
    {.id = "app.thinking.toggle",
     .description = "Toggle thinking block folding",
     .default_keys = {"ctrl+t", "", ""}},
    {.id = "app.editor.external",
     .description = "Open external editor",
     .default_keys = {"ctrl+g", "", ""}},
    {.id = "app.message.copy",
     .description = "Copy selection or last assistant message",
     .default_keys = {"ctrl+x", "", ""}},
    {.id = "app.message.followUp",
     .description = "Queue follow-up message",
     .default_keys = {"alt+enter", "", ""}},
    {.id = "app.message.dequeue",
     .description = "Restore queued messages to editor",
     .default_keys = {"alt+up", "", ""}},
    {.id = "app.clipboard.pasteImage",
     .description = "Paste image or text from clipboard",
     .default_keys = {"ctrl+v", "", ""}},
    {.id = "app.session.new",
     .description = "Start a new session",
     .default_keys = {"", "", ""}},
    {.id = "app.session.tree",
     .description = "Open session tree",
     .default_keys = {"", "", ""}},
    {.id = "app.session.fork",
     .description = "Fork current session",
     .default_keys = {"", "", ""}},
    {.id = "app.session.resume",
     .description = "Resume a session",
     .default_keys = {"", "", ""}},
    {.id = "app.session.togglePath",
     .description = "Toggle session path display",
     .default_keys = {"ctrl+p", "", ""}},
    {.id = "app.session.toggleSort",
     .description = "Toggle session sort mode",
     .default_keys = {"ctrl+s", "", ""}},
    {.id = "app.session.toggleNamedFilter",
     .description = "Toggle named session filter",
     .default_keys = {"ctrl+n", "", ""}},
    {.id = "app.session.rename",
     .description = "Rename session",
     .default_keys = {"ctrl+r", "", ""}},
    {.id = "app.session.delete",
     .description = "Delete session in /resume",
     .default_keys = {"ctrl+d", "", ""}},
    {.id = "app.session.deleteNoninvasive",
     .description = "Delete session when query is empty",
     .default_keys = {"ctrl+backspace", "", ""}},
    {.id = "app.tree.foldOrUp",
     .description = "Fold tree branch or move up",
     .default_keys = {"ctrl+left", "alt+left", ""}},
    {.id = "app.tree.unfoldOrDown",
     .description = "Unfold tree branch or move down",
     .default_keys = {"ctrl+right", "alt+right", ""}},
    {.id = "app.tree.editLabel",
     .description = "Edit bookmark label in /tree",
     .default_keys = {"shift+l", "", ""}},
    {.id = "app.tree.toggleLabelTimestamp",
     .description = "Toggle tree label timestamps",
     .default_keys = {"shift+t", "", ""}},
    {.id = "app.tree.filter.default",
     .description = "Tree filter: default view",
     .default_keys = {"ctrl+d", "", ""}},
    {.id = "app.tree.filter.noTools",
     .description = "Tree filter: hide tool results",
     .default_keys = {"ctrl+t", "", ""}},
    {.id = "app.tree.filter.userOnly",
     .description = "Tree filter: user messages only",
     .default_keys = {"ctrl+u", "", ""}},
    {.id = "app.tree.filter.labeledOnly",
     .description = "Tree filter: labeled entries only",
     .default_keys = {"ctrl+l", "", ""}},
    {.id = "app.tree.filter.all",
     .description = "Tree filter: show all entries",
     .default_keys = {"ctrl+a", "", ""}},
    {.id = "app.tree.filter.cycleForward",
     .description = "Tree filter: cycle forward",
     .default_keys = {"ctrl+o", "", ""}},
    {.id = "app.tree.filter.cycleBackward",
     .description = "Tree filter: cycle backward",
     .default_keys = {"shift+ctrl+o", "", ""}},
    {.id = "app.models.save",
     .description = "Save model selection",
     .default_keys = {"ctrl+s", "", ""}},
    {.id = "app.models.enableAll",
     .description = "Enable all scoped models",
     .default_keys = {"ctrl+a", "", ""}},
    {.id = "app.models.clearAll",
     .description = "Clear all scoped models",
     .default_keys = {"ctrl+x", "", ""}},
    {.id = "app.models.toggleProvider",
     .description = "Toggle all models for provider",
     .default_keys = {"ctrl+p", "", ""}},
    {.id = "app.models.reorderUp",
     .description = "Move model up in order",
     .default_keys = {"alt+up", "", ""}},
    {.id = "app.models.reorderDown",
     .description = "Move model down in order",
     .default_keys = {"alt+down", "", ""}},
}};

// Upstream pi v1.6.0 keybinding keys intentionally excluded from Pike
// (ADR-0013). Mechanically verified against
// `spec/pi/parity/keybindings.parity.json`.
constexpr std::array<std::string_view, 0> kExcludedPiKeybindings = {};

// Valid upstream pi v1.6.0 keybinding actions deferred to future work.
// All upstream pi v1.6.0 keybinding actions are supported. Mechanically
// verified against `spec/pi/parity/keybindings.parity.json`.
constexpr std::array<std::string_view, 0> kDeferredPiKeybindings = {};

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

std::string FormatKeyWithModifiers(std::string_view base, bool shift, bool ctrl,
                                   bool alt, bool super) {
  std::string out;
  if (shift) out += "shift+";
  if (ctrl) out += "ctrl+";
  if (alt) out += "alt+";
  if (super) out += "super+";
  out += base;
  return out;
}

}  // namespace

std::string NormalizeKeyId(std::string_view key_id) {
  bool shift = false;
  bool ctrl = false;
  bool alt = false;
  bool super = false;
  std::string rest = ToLowerAscii(key_id);

  while (true) {
    if (rest.starts_with("shift+")) {
      shift = true;
      rest.erase(0, 6);
    } else if (rest.starts_with("ctrl+")) {
      ctrl = true;
      rest.erase(0, 5);
    } else if (rest.starts_with("control+")) {
      ctrl = true;
      rest.erase(0, 8);
    } else if (rest.starts_with("alt+")) {
      alt = true;
      rest.erase(0, 4);
    } else if (rest.starts_with("meta+")) {
      alt = true;
      rest.erase(0, 5);
    } else if (rest.starts_with("option+")) {
      alt = true;
      rest.erase(0, 7);
    } else if (rest.starts_with("super+")) {
      super = true;
      rest.erase(0, 6);
    } else {
      break;
    }
  }

  if (rest.empty()) {
    return {};
  }

  std::string base;
  if (rest == "esc") {
    base = "escape";
  } else if (rest == "return") {
    base = "enter";
  } else if (rest == "pageup" || rest == "pgup") {
    base = "pageUp";
  } else if (rest == "pagedown" || rest == "pgdn") {
    base = "pageDown";
  } else {
    base = std::move(rest);
  }

  return FormatKeyWithModifiers(base, shift, ctrl, alt, super);
}

namespace {

std::string FormatKeyWithEventModifiers(std::string_view base,
                                        const InputEvent& event) {
  return FormatKeyWithModifiers(base, event.shift, event.ctrl, event.alt,
                                event.super);
}

std::string FormatCtrlKey(std::string_view base, const InputEvent& event) {
  return FormatKeyWithModifiers(base, event.shift, /*ctrl=*/true, event.alt,
                                event.super);
}

std::string CanonicalAsciiCharKeyId(const InputEvent& event) {
  if (event.text.size() != 1) {
    return {};
  }
  const unsigned char raw = static_cast<unsigned char>(event.text[0]);
  if (raw < 0x20 || raw > 0x7E) {
    return {};
  }
  const char ch = static_cast<char>(raw);
  const bool shift = event.shift || (ch >= 'A' && ch <= 'Z');
  if (ch == ' ') {
    return FormatKeyWithModifiers("space", shift, event.ctrl, event.alt,
                                  event.super);
  }
  const char lower = static_cast<char>(std::tolower(raw));
  return FormatKeyWithModifiers(std::string_view{&lower, 1}, shift, event.ctrl,
                                event.alt, event.super);
}

}  // namespace

std::string CanonicalKeyId(const InputEvent& event) {
  switch (event.key) {
    case Key::kEnter:
      return FormatKeyWithEventModifiers("enter", event);
    case Key::kNewline:
      return event.from_ctrl_j
                 ? FormatCtrlKey("j", event)
                 : FormatKeyWithModifiers("enter", /*shift=*/true, event.ctrl,
                                          event.alt, event.super);
    case Key::kAltEnter:
      return FormatKeyWithModifiers("enter", event.shift, event.ctrl,
                                    /*alt=*/true, event.super);
    case Key::kTab:
      return FormatKeyWithEventModifiers("tab", event);
    case Key::kShiftTab:
      return FormatKeyWithModifiers("tab", /*shift=*/true, event.ctrl,
                                    event.alt, event.super);
    case Key::kBackspace:
      return FormatKeyWithEventModifiers("backspace", event);
    case Key::kDelete:
      return FormatKeyWithEventModifiers("delete", event);
    case Key::kInsert:
      return FormatKeyWithEventModifiers("insert", event);
    case Key::kClear:
      return FormatKeyWithEventModifiers("clear", event);
    case Key::kLeft:
      return FormatKeyWithEventModifiers("left", event);
    case Key::kRight:
      return FormatKeyWithEventModifiers("right", event);
    case Key::kUp:
      return FormatKeyWithEventModifiers("up", event);
    case Key::kDown:
      return FormatKeyWithEventModifiers("down", event);
    case Key::kHome:
      return FormatKeyWithEventModifiers("home", event);
    case Key::kEnd:
      return FormatKeyWithEventModifiers("end", event);
    case Key::kPageUp:
      return FormatKeyWithEventModifiers("pageUp", event);
    case Key::kPageDown:
      return FormatKeyWithEventModifiers("pageDown", event);
    case Key::kEscape:
      return FormatKeyWithEventModifiers("escape", event);
    case Key::kF1:
      return FormatKeyWithEventModifiers("f1", event);
    case Key::kF2:
      return FormatKeyWithEventModifiers("f2", event);
    case Key::kF3:
      return FormatKeyWithEventModifiers("f3", event);
    case Key::kF4:
      return FormatKeyWithEventModifiers("f4", event);
    case Key::kF5:
      return FormatKeyWithEventModifiers("f5", event);
    case Key::kF6:
      return FormatKeyWithEventModifiers("f6", event);
    case Key::kF7:
      return FormatKeyWithEventModifiers("f7", event);
    case Key::kF8:
      return FormatKeyWithEventModifiers("f8", event);
    case Key::kF9:
      return FormatKeyWithEventModifiers("f9", event);
    case Key::kF10:
      return FormatKeyWithEventModifiers("f10", event);
    case Key::kF11:
      return FormatKeyWithEventModifiers("f11", event);
    case Key::kF12:
      return FormatKeyWithEventModifiers("f12", event);
    case Key::kCtrlA:
      return FormatCtrlKey("a", event);
    case Key::kCtrlB:
      return FormatCtrlKey("b", event);
    case Key::kCtrlC:
      return FormatCtrlKey("c", event);
    case Key::kCtrlD:
      return FormatCtrlKey("d", event);
    case Key::kCtrlE:
      return FormatCtrlKey("e", event);
    case Key::kCtrlF:
      return FormatCtrlKey("f", event);
    case Key::kCtrlG:
      return FormatCtrlKey("g", event);
    case Key::kCtrlK:
      return FormatCtrlKey("k", event);
    case Key::kCtrlL:
      return FormatCtrlKey("l", event);
    case Key::kCtrlN:
      return FormatCtrlKey("n", event);
    case Key::kCtrlO:
      return FormatCtrlKey("o", event);
    case Key::kCtrlP:
      return FormatCtrlKey("p", event);
    case Key::kCtrlR:
      return FormatCtrlKey("r", event);
    case Key::kCtrlS:
      return FormatCtrlKey("s", event);
    case Key::kCtrlT:
      return FormatCtrlKey("t", event);
    case Key::kCtrlU:
      return FormatCtrlKey("u", event);
    case Key::kCtrlV:
      return FormatCtrlKey("v", event);
    case Key::kCtrlW:
      return FormatCtrlKey("w", event);
    case Key::kCtrlX:
      return FormatCtrlKey("x", event);
    case Key::kCtrlY:
      return FormatCtrlKey("y", event);
    case Key::kCtrlZ:
      return FormatCtrlKey("z", event);
    case Key::kCtrlMinus:
      return FormatCtrlKey("-", event);
    case Key::kCtrlRightBracket:
      return FormatCtrlKey("]", event);
    case Key::kText:
    case Key::kModifiedChar:
      return CanonicalAsciiCharKeyId(event);
    case Key::kMouse:
    case Key::kTerminalColorReply:
    case Key::kTerminalDeviceAttributes:
    case Key::kTerminalColorScheme:
    case Key::kTerminalKeyboardProtocol:
    case Key::kTerminalProgramStatusReply:
    case Key::kPaste:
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
