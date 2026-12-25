#pragma once

#include "TerminalCapabilities.hpp"
#include "Theme.hpp"
#include "pike/session/ReadModel.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace pike::tui::detail {

// The one thing a session is doing right now, most urgent first. Every status
// indicator (editor border, spinner, progress bar, program status, keep-awake)
// is derived from it, so they cannot disagree.
struct SessionActivity {
  enum class Kind : std::uint8_t {
    kIdle = 0,
    kWaitingForApproval,
    kWaitingForAnswer,
    kRetrying,
    kCompacting,
    kSummarizingBranch,
    kRunning,
    kUserBash,
    kWaitingForAuthorization,
  };
  Kind kind{Kind::kIdle};
  // Something is running, so the machine must stay awake. Also true while the
  // operator is asked about one tool and another one still runs.
  bool busy{false};

  // Nothing happens until the operator acts.
  [[nodiscard]] bool WaitsForOperator() const noexcept {
    return kind == Kind::kWaitingForApproval ||
           kind == Kind::kWaitingForAnswer ||
           kind == Kind::kWaitingForAuthorization;
  }
  // The spinner and the terminal's progress bar are shown.
  [[nodiscard]] bool ShowsProgress() const noexcept {
    return kind != Kind::kIdle && !WaitsForOperator();
  }
  // InterruptRun would end it.
  [[nodiscard]] bool Interruptible() const noexcept {
    return kind != Kind::kIdle && kind != Kind::kWaitingForAuthorization;
  }
  bool operator==(const SessionActivity&) const = default;
};

// `needs_authorization`: an MCP server waits for the operator to authorize it.
// That only counts while the session does nothing else.
[[nodiscard]] SessionActivity CurrentActivity(
    const pike::session::ReadModelBase& base, bool needs_authorization);

// The text in the editor's top border; empty when idle.
struct ActivityLabel {
  ThemeToken color{ThemeToken::kAccent};
  std::string text{};
};
[[nodiscard]] ActivityLabel LabelActivity(
    const SessionActivity& activity, const pike::session::ReadModelBase& base,
    std::string_view interrupt_key);

// `resting` is what an idle session reports: the outcome of its last work.
[[nodiscard]] ProgramStatus ActivityProgramStatus(
    const SessionActivity& activity, const pike::session::ReadModelBase& base,
    const ProgramStatus& resting, std::string_view authorization_message);

}  // namespace pike::tui::detail
