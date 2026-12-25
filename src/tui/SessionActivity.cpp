#include "SessionActivity.hpp"

#include "pike/session/Interaction.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace pike::tui::detail {

using Kind = SessionActivity::Kind;

SessionActivity CurrentActivity(const pike::session::ReadModelBase& base,
                                bool needs_authorization) {
  using pike::session::RecoveryPhase;
  if (!base.pending_interactions.empty()) {
    const bool approval =
        std::holds_alternative<pike::session::ToolApprovalInteraction>(
            base.pending_interactions.front().payload);
    return {.kind =
                approval ? Kind::kWaitingForApproval : Kind::kWaitingForAnswer,
            .busy = std::ranges::any_of(
                base.active_tools,
                [](const pike::session::ActiveToolExecution& t) {
                  return t.running && !t.awaiting_interaction_id;
                })};
  }
  const Kind work =
      base.recovery.phase == RecoveryPhase::kRetryScheduled ? Kind::kRetrying
      : base.recovery.phase == RecoveryPhase::kCompacting   ? Kind::kCompacting
      : base.summarizing_branch ? Kind::kSummarizingBranch
      : base.status == pike::session::SessionStatus::kRunning ? Kind::kRunning
      : base.user_bash                                        ? Kind::kUserBash
                                                              : Kind::kIdle;
  if (work != Kind::kIdle) return {.kind = work, .busy = true};
  return {.kind = needs_authorization ? Kind::kWaitingForAuthorization
                                      : Kind::kIdle};
}

ActivityLabel LabelActivity(const SessionActivity& activity,
                            const pike::session::ReadModelBase& base,
                            std::string_view interrupt_key) {
  const std::string to_cancel =
      " (" + std::string{interrupt_key} + " to cancel)";
  switch (activity.kind) {
    case Kind::kIdle:
      break;
    case Kind::kWaitingForApproval:
      return {ThemeToken::kWarning, "Waiting for approval"};
    case Kind::kWaitingForAnswer:
      return {ThemeToken::kWarning, "Waiting for an answer"};
    case Kind::kWaitingForAuthorization:
      return {ThemeToken::kWarning, "Waiting for authorization"};
    case Kind::kRetrying: {
      const auto& r = base.recovery;
      const auto left =
          r.retry_remaining_ms > 0 ? r.retry_remaining_ms : r.retry_delay_ms;
      return {ThemeToken::kWarning,
              "Retrying (" + std::to_string(r.retry_attempt) + "/" +
                  std::to_string(r.retry_budget) + ") in " +
                  std::to_string((left + 999) / 1000) + "s..." + to_cancel};
    }
    case Kind::kCompacting: {
      const std::string_view reason = base.recovery.compaction_reason;
      const std::string_view what =
          reason == "overflow"
              ? "Context overflow detected, Auto-compacting..."
          : reason == "threshold" ? "Auto-compacting..."
                                  : "Compacting context...";
      return {ThemeToken::kAccent, std::string{what} + to_cancel};
    }
    case Kind::kSummarizingBranch:
      return {ThemeToken::kAccent, "Summarizing branch..." + to_cancel};
    case Kind::kRunning:
      return {ThemeToken::kAccent,
              base.interrupt_requested ? "Stopping..." : "Working..."};
    case Kind::kUserBash:
      return {ThemeToken::kAccent, "Running shell command..." + to_cancel};
  }
  return {};
}

ProgramStatus ActivityProgramStatus(const SessionActivity& activity,
                                    const pike::session::ReadModelBase& base,
                                    const ProgramStatus& resting,
                                    std::string_view authorization_message) {
  const auto working = [](std::string message) {
    return ProgramStatus{.state = ProgramStatusState::kWorking,
                         .app = "pike",
                         .message = std::move(message)};
  };
  const auto blocked = [](ProgramStatusBlockedKind kind, std::string message) {
    return ProgramStatus{.state = ProgramStatusState::kBlocked,
                         .app = "pike",
                         .kind = kind,
                         .message = std::move(message)};
  };
  switch (activity.kind) {
    case Kind::kIdle:
      break;
    case Kind::kWaitingForApproval:
      return blocked(ProgramStatusBlockedKind::kPermission,
                     "Waiting for approval");
    case Kind::kWaitingForAnswer:
      return blocked(ProgramStatusBlockedKind::kQuestion,
                     "Waiting for an answer");
    case Kind::kWaitingForAuthorization:
      return blocked(ProgramStatusBlockedKind::kAuth,
                     std::string{authorization_message});
    case Kind::kCompacting:
      return working("Compacting context");
    case Kind::kSummarizingBranch:
      return working("Summarizing branch");
    case Kind::kUserBash:
      return working("Running shell command");
    case Kind::kRetrying:
    case Kind::kRunning:
      return working(base.session_name);
  }
  ProgramStatus status = resting;
  status.app = "pike";
  if (status.state == ProgramStatusState::kDone) {
    status.message = base.session_name;
  }
  return status;
}

}  // namespace pike::tui::detail
