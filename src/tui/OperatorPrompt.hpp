#pragma once

#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "Theme.hpp"
#include "pike/session/ReadModel.hpp"

#include <string>
#include <string_view>
#include <variant>
#include <vector>

// What the prompts that take the editor's place have in common.
namespace pike::tui::detail {

using PromptLines = std::vector<std::string>;

// The open Interaction Request, if it asks for a `Payload`.
template <typename Payload>
[[nodiscard]] const pike::session::PendingInteraction* OpenInteraction(
    const pike::session::ReadModelBase& base) {
  const auto& pending = base.pending_interactions;
  return !pending.empty() &&
                 std::holds_alternative<Payload>(pending.front().payload)
             ? &pending.front()
             : nullptr;
}

// Wraps untrusted text behind `label`, which is ours. Every further line is
// indented by `indent`, so the text cannot pass for a line of the prompt.
void AppendUntrusted(PromptLines& out, const Theme& theme,
                     std::string_view label, std::string_view text, int width,
                     int indent = 2, ThemeToken color = ThemeToken::kText);

// One line of typed text behind `prefix`. Keeps the end of a long text visible:
// that is where the typing is. Points `cursor` at it, in row 0.
[[nodiscard]] std::string RenderInputLine(const Theme& theme,
                                          std::string_view prefix,
                                          std::string_view text, int width,
                                          CursorPosition& cursor);

// Text the operator must be able to read in full, in less room than it needs.
class ScrollingText {
 public:
  // Takes PageUp and PageDown.
  bool HandleKey(std::string_view key_id, const KeybindingsManager& keys);
  // Shows `body` in at most `room` lines, but always one of its own. Says how
  // many lines are hidden.
  void Append(PromptLines& out, const PromptLines& body, int room, int width,
              const Theme& theme, const KeybindingsManager& keys);

 private:
  int first_{0};
  int page_{1};
};

}  // namespace pike::tui::detail
