#pragma once

#include "TerminalInput.hpp"

#include <array>
#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

struct KeybindingSpec {
  std::string_view id{};
  std::string_view description{};
  std::array<std::string_view, 3> default_keys{};
};

struct KeybindingConflict {
  std::string key{};
  std::vector<std::string> actions{};
};

// Manages TUI keybindings (`<agent-dir>/keybindings.json`), unknown-key
// diagnostics, conflict reporting, InputEvent matching, and `/hotkeys`
// formatting. Built-in defaults live in a compile-time `constexpr` table so
// default construction and matching incur zero heap allocations.
class KeybindingsManager {
 public:
  KeybindingsManager() = default;

  // Loads overrides from a JSON string (the contents of `keybindings.json`).
  // Malformed JSON, unknown/typo keys, or invalid per-key values are isolated
  // gracefully while recording diagnostics in `Warnings()` and `error_out`.
  void LoadFromJsonString(std::string_view json_text,
                          std::string* error_out = nullptr);

  // Loads overrides from `<agent-dir>/keybindings.json` if present.
  void LoadFromFile(std::string_view path, std::string* error_out = nullptr);

  // Resets to built-in defaults.
  void ResetDefaults();

  // Returns true if `canonical_key_id` (produced by `CanonicalKeyId(event)`)
  // matches any key currently bound to `action_id`.
  [[nodiscard]] bool MatchesKeyId(std::string_view canonical_key_id,
                                  std::string_view action_id) const noexcept;

  // Returns true if `event` matches any key currently bound to `action_id`.
  [[nodiscard]] bool Matches(const InputEvent& event,
                             std::string_view action_id) const;

  [[nodiscard]] std::vector<std::string> KeysFor(
      std::string_view action_id) const;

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
  void RebuildConflicts();

  std::map<std::string, std::vector<std::string>, std::less<>>
      user_overrides_{};
  std::vector<KeybindingConflict> conflicts_{};
  std::vector<std::string> warnings_{};
};

// Formats an InputEvent as a canonical key ID (e.g. "shift+tab", "alt+up",
// "ctrl+o", "page_up", "enter"), or empty string for non-key / plain multi-char
// text.
[[nodiscard]] std::string CanonicalKeyId(const InputEvent& event);

// Normalizes a user key ID string (e.g. "Shift+Ctrl+P" -> "shift+ctrl+p").
[[nodiscard]] std::string NormalizeKeyId(std::string_view key_id);

}  // namespace pike::tui
