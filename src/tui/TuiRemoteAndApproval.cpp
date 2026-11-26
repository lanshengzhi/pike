#include "TuiController.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"

#include <array>
#include <string>
#include <string_view>

namespace pike::tui::detail {
namespace {

constexpr std::array<std::string_view, 10> kSubagentSpinnerFrames = {
    "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"};

std::string_view SubagentLifecycleLabel(
    pike::session::SubagentLifecycle status) noexcept {
  switch (status) {
    case pike::session::SubagentLifecycle::kRunning:
      return "running";
    case pike::session::SubagentLifecycle::kCompleted:
      return "done";
    case pike::session::SubagentLifecycle::kAborted:
      return "cancelled";
    case pike::session::SubagentLifecycle::kError:
      return "failed";
  }
  return "running";
}

}  // namespace

void TuiController::HandleSuspendSignal() {
  if (channel_.IsRemote()) {
    DetachFromRemoteSession();
    return;
  }
  host_.SuspendProcess();
  input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
  SyncTerminalProgress();
  Render();
}

void TuiController::DetachFromRemoteSession() {
  const std::string short_id = base_.session_id.empty()
                                   ? std::string{"daemon"}
                                   : ShortSessionId(base_.session_id);
  status_message_ = "detached from daemon session " + short_id;
  channel_.Disconnect();
  RequestExit(0);
}

void TuiController::OnChannelError(const pike::Error& error,
                                   bool disconnected) {
  base_.last_error_code = std::string{pike::ErrorCodeName(error.code)};
  base_.last_error_message = error.message;
  if (disconnected) {
    host_.SetKeepAwake(false);
    interrupt_retries_ = 0;
    status_message_ = "disconnected from daemon: " + error.message;
    transcript_.AddNotice(TranscriptNotice{
        .kind = TranscriptNotice::Kind::kError,
        .title = "Daemon disconnected",
        .body = error.message,
    });
  } else {
    status_message_ = ResultMessage(error);
  }
  resting_program_status_ = ProgramStatus{
      .state = ProgramStatusState::kError,
      .message = OneLine(error.message),
  };
  SyncTerminalProgress();
  UpdateProgramStatus();
  Render();
}

void TuiController::SubmitApprovalDecision(
    pike::session::ApprovalDecision decision,
    std::optional<std::string> explicit_approval_id) {
  std::string approval_id =
      explicit_approval_id.has_value()
          ? std::move(*explicit_approval_id)
          : (base_.pending_approval ? base_.pending_approval->approval_id
                                    : std::string{});
  auto res = channel_.Submit(
      pike::session::SessionCommand{pike::session::ResolveApproval{
          .approval_id = std::move(approval_id),
          .decision = decision,
      }});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
  }
  Render();
}

bool TuiController::TryHandlePendingApprovalKey(const InputEvent& event) {
  if (!base_.pending_approval.has_value() || overlays_.IsModalOpen() ||
      !editor_.empty() || !pending_images_.empty()) {
    return false;
  }
  if (event.key != Key::kText || event.ctrl || event.alt || event.super ||
      event.text.size() != 1) {
    return false;
  }
  const char ch = event.text[0];
  if (ch == 'y' || ch == 'Y') {
    SubmitApprovalDecision(pike::session::ApprovalDecision::kApproveOnce);
    return true;
  }
  if (ch == 'a' || ch == 'A') {
    SubmitApprovalDecision(pike::session::ApprovalDecision::kApproveForSession);
    return true;
  }
  if (ch == 'n' || ch == 'N') {
    SubmitApprovalDecision(pike::session::ApprovalDecision::kReject);
    return true;
  }
  return false;
}

void TuiController::AppendSubagentsAndApprovalDock(
    std::vector<std::string>& dock, int width) {
  if (width <= 0) {
    return;
  }

  for (const pike::session::ActiveSubagent& sub : base_.active_subagents) {
    const std::string_view badge =
        sub.status == pike::session::SubagentLifecycle::kRunning
            ? kSubagentSpinnerFrames[spinner_frame_index_ %
                                     kSubagentSpinnerFrames.size()]
            : (sub.status == pike::session::SubagentLifecycle::kCompleted
                   ? "✓"
                   : "✗");
    const ThemeToken badge_token =
        sub.status == pike::session::SubagentLifecycle::kRunning
            ? ThemeToken::kAccent
            : (sub.status == pike::session::SubagentLifecycle::kCompleted
                   ? ThemeToken::kSuccess
                   : ThemeToken::kWarning);

    std::string detail =
        sub.result_summary.empty() ? sub.task : sub.result_summary;
    detail = SanitizeUntrustedOneLine(detail);
    std::string plain = " [" + sub.role + " " + ShortSessionId(sub.agent_id) +
                        " " + std::string{SubagentLifecycleLabel(sub.status)} +
                        "] " + detail;
    if (!sub.worktree_path.empty()) {
      plain += " (" + ShortenHomePath(sub.worktree_path) + ")";
    }
    const std::string line =
        " " + theme_.Fg(badge_token, badge) +
        theme_.Fg(ThemeToken::kMuted,
                  TruncateToWidth(OneLine(plain), std::max(1, width - 3)));
    dock.push_back(line);
  }

  if (base_.pending_approval.has_value()) {
    const pike::session::PendingApproval& req = *base_.pending_approval;
    const std::string header = " ⚠ Approval required [" +
                               SanitizeUntrustedOneLine(req.risk_category) +
                               "] " + SanitizeUntrustedOneLine(req.tool_name) +
                               ": " + SanitizeUntrustedOneLine(req.summary);
    dock.push_back(theme_.Fg(ThemeToken::kWarning,
                             TruncateToWidth(OneLine(header), width)));
    const std::string hint =
        "   [y] Approve  [a] Always in session  [n] Reject  (or /approve | "
        "/reject)";
    dock.push_back(
        theme_.Fg(ThemeToken::kAccent, TruncateToWidth(hint, width)));
  }
}

}  // namespace pike::tui::detail
