#pragma once

#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "OverlayEngine.hpp"
#include "TerminalInput.hpp"
#include "Theme.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/tools/ExecutionPolicy.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui::detail {

// Asks the operator about the open Tool Approval, in the editor's place. It
// opens and closes with the request in the Read Model and never on its own.
class ApprovalPrompt {
 public:
  // Follows the Read Model. True when a new request has just appeared.
  bool Follow(const pike::session::ReadModelBase& base);
  [[nodiscard]] bool IsOpen() const noexcept { return !id_.empty(); }

  // Takes every key while open. The result, if any, is the operator's answer.
  [[nodiscard]] std::optional<pike::session::ResolveInteraction> HandleKey(
      const InputEvent& event, std::string_view key_id,
      const KeybindingsManager& keys);

  // With the two borders around it, at most half of the terminal's `rows`,
  // unless the options alone need more. Scrolls the request to fit.
  [[nodiscard]] std::vector<std::string> Render(const Theme& theme,
                                                const KeybindingsManager& keys,
                                                int width, int rows,
                                                CursorPosition& cursor);

 private:
  enum class Choice : std::uint8_t {
    kAllow = 0,
    kAllowForSession,
    kDecline,
    kDeclineWithFeedback,
  };
  struct Option {
    Choice choice{Choice::kDecline};
    std::string text{};  // Empty for kAllowForSession: it depends on the width.
  };

  void Close() { *this = {}; }
  [[nodiscard]] pike::session::ResolveInteraction Answer(
      pike::tools::ToolApprovalDecisionKind kind,
      std::string feedback = {}) const;

  std::string id_{};
  pike::tools::ToolApprovalRequest request_{};
  std::vector<Option> options_{};
  std::size_t selected_{0};
  bool writing_feedback_{false};
  overlay_storage::TextInputState feedback_{};
  // First visible line of the request, and how far a page key moves it.
  int scroll_{0};
  int page_{1};
};

}  // namespace pike::tui::detail
