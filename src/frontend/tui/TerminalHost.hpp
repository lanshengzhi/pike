#pragma once

#include "TerminalCapabilities.hpp"
#include "pike/support/Result.hpp"

#include <string>
#include <string_view>

namespace pike::tui::detail {

// Narrow port isolating headless TuiController from POSIX terminal and
// subprocess operations (clipboard, external editor, keep-awake, completion
// notifications, and event-loop exit).
class TerminalHost {
 public:
  virtual ~TerminalHost() = default;

  [[nodiscard]] virtual pike::Status CopyToClipboard(
      std::string_view text, const TerminalCapabilities& caps) = 0;

  [[nodiscard]] virtual pike::Result<std::string> EditExternally(
      std::string_view editor_cmd, std::string_view initial_text) = 0;

  virtual void SetKeepAwake(bool active) = 0;

  virtual void NotifyTurnComplete() = 0;

  virtual void SuspendProcess() = 0;

  virtual void RequestExit(int code) = 0;
};

}  // namespace pike::tui::detail
