#pragma once

#include "TerminalInput.hpp"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace pike::tui {

struct KeybindingDefinition {
  std::string id{};
  std::string description{};
  std::vector<std::string> default_keys{};
};

struct KeybindingConflict {
  std::string key{};
  std::vector<std::string> actions{};
};

// Manages pi v1.6.0-compatible keybindings (`<agent-dir>/keybindings.json`),
// three-state key triage (supported / deferred-or-excluded silent interop /
// unknown warning), conflict reporting, InputEvent matching, and `/hotkeys`
// formatting.
class KeybindingsManager {
 public:
  KeybindingsManager();

  // Loads overrides from a JSON string (the contents of `keybindings.json`).
  // Malformed JSON, unknown/typo keys, or invalid per-key values are isolated
  // gracefully while recording diagnostics in `Warnings()` and `error_out`.
  void LoadFromJsonString(std::string_view json_text,
                          std::string* error_out = nullptr);

  // Loads overrides from `<agent-dir>/keybindings.json` if present.
  void LoadFromFile(std::string_view path, std::string* error_out = nullptr);

  // Resets to built-in defaults.
  void ResetDefaults();

  // Returns true if `event` matches any key currently bound to `action_id`.
  [[nodiscard]] bool Matches(const InputEvent& event,
                             std::string_view action_id) const;

  [[nodiscard]] std::vector<std::string> KeysFor(
      std::string_view action_id) const;
  [[nodiscard]] const std::vector<KeybindingDefinition>& Definitions()
      const noexcept {
    return definitions_;
  }
  [[nodiscard]] const std::vector<KeybindingConflict>& Conflicts()
      const noexcept {
    return conflicts_;
  }
  [[nodiscard]] const std::vector<std::string>& Warnings() const noexcept {
    return warnings_;
  }

  // Formats all active keybindings as human-readable lines for `/hotkeys`.
  [[nodiscard]] std::vector<std::string> FormatHotkeysLines() const;

 private:
  void Rebuild();

  std::vector<KeybindingDefinition> definitions_{};
  std::unordered_map<std::string, std::vector<std::string>> user_overrides_{};
  std::unordered_map<std::string, std::vector<std::string>> resolved_{};
  std::vector<KeybindingConflict> conflicts_{};
  std::vector<std::string> warnings_{};
};

// Formats an InputEvent as a canonical pi key ID (e.g. "shift+tab", "alt+up",
// "ctrl+o", "enter"), or empty string for non-key / plain multi-char text.
[[nodiscard]] std::string CanonicalKeyId(const InputEvent& event);

// Normalizes a user key ID string (e.g. "Shift+Ctrl+P" -> "shift+ctrl+p").
[[nodiscard]] std::string NormalizeKeyId(std::string_view key_id);

}  // namespace pike::tui
