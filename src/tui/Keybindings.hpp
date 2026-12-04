#pragma once

#include "TerminalInput.hpp"

#include <array>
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

class KeybindingsManager {
 public:
  KeybindingsManager() = default;

  void LoadFromJsonString(std::string_view json_text,
                          std::string* error_out = nullptr);
  void LoadFromFile(std::string_view path, std::string* error_out = nullptr);
  void ResetDefaults();
  [[nodiscard]] bool MatchesKeyId(std::string_view canonical_key_id,
                                  std::string_view action_id) const noexcept;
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
  [[nodiscard]] std::vector<std::string> FormatHotkeysLines() const;

 private:
  void RebuildConflicts();

  std::map<std::string, std::vector<std::string>, std::less<>>
      user_overrides_{};
  std::vector<KeybindingConflict> conflicts_{};
  std::vector<std::string> warnings_{};
};

[[nodiscard]] std::string CanonicalKeyId(const InputEvent& event);
[[nodiscard]] std::string NormalizeKeyId(std::string_view key_id);

}  // namespace pike::tui
