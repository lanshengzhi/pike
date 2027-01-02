#pragma once

#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "OperatorPrompt.hpp"
#include "TerminalInput.hpp"
#include "Theme.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/tools/McpForm.hpp"
#include "pike/tools/McpHost.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui::detail {

using tools::ElicitationField;

// Asks the operator what an MCP server wants to know, in the editor's place.
// It opens and closes with the question in the Read Model and never on its own.
class QuestionPrompt {
 public:
  // Follows the Read Model. True when a new question has just appeared.
  bool Follow(const pike::session::ReadModelBase& base);
  [[nodiscard]] bool IsOpen() const noexcept { return !id_.empty(); }

  // Takes every key while open. The result, if any, is the operator's answer.
  [[nodiscard]] std::optional<pike::session::ResolveInteraction> HandleKey(
      const InputEvent& event, std::string_view key_id,
      const KeybindingsManager& keys);

  // About half of the terminal's `rows` with the two borders around it, and
  // more if the selected field needs it. What does not fit scrolls.
  [[nodiscard]] std::vector<std::string> Render(const Theme& theme,
                                                const KeybindingsManager& keys,
                                                int width, int rows,
                                                CursorPosition& cursor);

 private:
  enum class Action : std::uint8_t { kAccept = 0, kDecline };

  [[nodiscard]] ElicitationField* SelectedField() noexcept {
    return selected_ < fields_.size() ? &fields_[selected_] : nullptr;
  }
  void Select(std::size_t row);
  void EditField(ElicitationField& field, const InputEvent& event,
                 std::string_view key_id, const KeybindingsManager& keys);
  // The answer, unless a field has a problem: then selects that field.
  std::optional<pike::session::ResolveInteraction> Accept();
  [[nodiscard]] pike::session::ResolveInteraction Answer(
      pike::tools::McpElicitationAction action,
      std::optional<std::string> content_json = std::nullopt) const;

  [[nodiscard]] PromptLines RenderFields(const Theme& theme, int width,
                                         int visible, CursorPosition& cursor);
  // What the selected field's row has no room for.
  [[nodiscard]] PromptLines DescribeField(const Theme& theme, int width);
  // The options of the selected field, in at most `most` lines.
  [[nodiscard]] PromptLines RenderOptions(const Theme& theme, int width,
                                          int most);
  [[nodiscard]] std::string OptionsLine(const Theme& theme,
                                        const ElicitationField& field,
                                        int visible) const;
  // Where the operator is in the options of `field`.
  [[nodiscard]] std::size_t FocusedOption(const ElicitationField& field) const;
  [[nodiscard]] std::string Hint(const KeybindingsManager& keys);

  std::string id_{};
  pike::tools::McpElicitationRequest request_{};
  std::vector<ElicitationField> fields_{};
  std::string cannot_show_{};  // Why there is no form, although one is wanted.
  std::vector<Action> actions_{};
  std::size_t selected_{0};  // A field, or behind them an action.
  std::size_t option_{0};    // Where Space chooses in a kSelectMany.
  std::string problem_{};    // Of the selected field, until it changes.
  ScrollingText question_{};
  ScrollingText details_{};
};

}  // namespace pike::tui::detail
