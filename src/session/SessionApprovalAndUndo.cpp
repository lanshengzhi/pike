#include "SessionCoordinatorImpl.hpp"

#include "ConversationHistory.hpp"
#include "GeneratedId.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/WorkspaceSnapshotter.hpp"

#include <coroutine>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

constexpr std::string_view kBaselineLabelTag = ";baseline=";

std::optional<std::string> ExtractBaselineShaFromLabel(std::string_view label) {
  const std::size_t pos = label.find(kBaselineLabelTag);
  if (pos == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view rest = label.substr(pos + kBaselineLabelTag.size());
  const std::size_t end = rest.find(';');
  const std::string_view sha =
      end == std::string_view::npos ? rest : rest.substr(0, end);
  if (sha.empty()) {
    return std::nullopt;
  }
  return std::string{sha};
}

std::vector<ReadBackgroundProcess> ProjectBackgroundProcesses(
    const std::vector<pike::tools::BackgroundProcessInfo>& list) {
  std::vector<ReadBackgroundProcess> out;
  out.reserve(list.size());
  for (const pike::tools::BackgroundProcessInfo& item : list) {
    out.push_back(ReadBackgroundProcess{
        .session_id = item.session_id,
        .command = item.command,
        .workdir = item.workdir,
        .tty = item.tty,
        .running = item.running,
        .exit_code = item.exit_code,
    });
  }
  return out;
}

std::string FormatBackgroundCompletionMessage(
    const pike::tools::BackgroundProcessCompletion& completed) {
  std::string msg = "<background_process_completed session_id=\"" +
                    completed.session_id + "\" exit_code=\"" +
                    std::to_string(completed.exit_code) +
                    "\">\nCommand: " + completed.command;
  if (!completed.output_tail.empty()) {
    msg += "\nOutput:\n";
    msg += completed.output_tail;
  }
  msg += "\n</background_process_completed>";
  return msg;
}

pike::Task<pike::Status> RunWorkspaceRestoreTask(pike::EventLoop& loop,
                                                 pike::ProcDriver& procs,
                                                 std::string workspace_root,
                                                 std::string snapshots_dir,
                                                 std::string tree_sha) {
  pike::WorkspaceSnapshotter snapshotter{loop, procs, std::move(workspace_root),
                                         std::move(snapshots_dir)};
  co_return co_await snapshotter.RestoreTree(tree_sha);
}

}  // namespace

class SessionCoordinator::Impl::ApprovalAwaiter {
 public:
  ApprovalAwaiter(Impl& impl, PendingApproval approval,
                  pike::CancelToken token) noexcept
      : impl_(impl), approval_(std::move(approval)), token_(std::move(token)) {}

  ~ApprovalAwaiter() {
    cancel_reg_.Reset();
    if (resume_timer_id_ != 0) {
      (void)impl_.loop.CancelTimer(resume_timer_id_);
      resume_timer_id_ = 0;
    }
    if (impl_.active_approval.has_value() &&
        impl_.active_approval->approval_id == approval_.approval_id) {
      impl_.active_approval.reset();
      if (*impl_.alive) {
        impl_.Publish(ApprovalResolved{
            .approval_id = approval_.approval_id,
            .decision = ApprovalDecision::kReject,
        });
      }
    }
  }

  ApprovalAwaiter(const ApprovalAwaiter&) = delete;
  ApprovalAwaiter& operator=(const ApprovalAwaiter&) = delete;
  ApprovalAwaiter(ApprovalAwaiter&&) = delete;
  ApprovalAwaiter& operator=(ApprovalAwaiter&&) = delete;

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled() || impl_.IsInterruptRequested()) {
      result_ =
          pike::Fail(pike::ErrorCode::kCancelled, "tool approval cancelled");
      return true;
    }
    return false;
  }

  void await_suspend(std::coroutine_handle<> awaiting) {
    continuation_ = awaiting;
    impl_.Publish(ApprovalRequested{.approval = approval_});
    impl_.active_approval = ActiveApprovalWait{
        .approval_id = approval_.approval_id,
        .risk_category = approval_.risk_category,
        .complete =
            [this](pike::Result<ApprovalDecision> res) {
              Complete(std::move(res));
            },
    };
    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([this]() {
        Complete(
            pike::Fail(pike::ErrorCode::kCancelled, "tool approval cancelled"));
      });
    }
  }

  [[nodiscard]] pike::Result<ApprovalDecision> await_resume() {
    cancel_reg_.Reset();
    return std::move(result_);
  }

 private:
  void Complete(pike::Result<ApprovalDecision> res) {
    if (completed_) {
      return;
    }
    completed_ = true;
    result_ = std::move(res);
    cancel_reg_.Reset();
    if (impl_.active_approval.has_value() &&
        impl_.active_approval->approval_id == approval_.approval_id) {
      impl_.active_approval.reset();
      if (!result_.has_value() && *impl_.alive) {
        impl_.Publish(ApprovalResolved{
            .approval_id = approval_.approval_id,
            .decision = ApprovalDecision::kReject,
        });
      }
    }
    resume_timer_id_ = impl_.loop.ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{0}, [this]() {
          resume_timer_id_ = 0;
          continuation_.resume();
        });
  }

  Impl& impl_;
  PendingApproval approval_;
  pike::CancelToken token_;
  pike::CancelToken::Registration cancel_reg_{};
  pike::OpId resume_timer_id_{0};
  std::coroutine_handle<> continuation_{};
  pike::Result<ApprovalDecision> result_{ApprovalDecision::kReject};
  bool completed_{false};
};

PolicyVerdict SessionCoordinator::Impl::EvaluateToolPolicy(
    const pike::tools::ToolCallRequest& call) const {
  return policy_gate.Evaluate(call.name, call.arguments);
}

pike::Task<pike::Result<ApprovalDecision>>
SessionCoordinator::Impl::AwaitToolApproval(PendingApproval approval,
                                            pike::CancelToken token) {
  if (approval.approval_id.empty()) {
    approval.approval_id = "appr_" + std::to_string(++next_approval_seq);
  }
  co_return co_await ApprovalAwaiter{*this, std::move(approval),
                                     std::move(token)};
}

std::string SessionCoordinator::Impl::ResolveWorkspaceRootForSnapshots() const {
  if (!config.sandbox.workspace_root.empty()) {
    return config.sandbox.workspace_root;
  }
  if (!broker.State().cwd.empty()) {
    return broker.State().cwd;
  }
  return config.user_bash_working_directory;
}

pike::Task<pike::Result<std::optional<std::string>>>
SessionCoordinator::Impl::CaptureWorkspaceTree(pike::CancelToken token) {
  if (config.snapshots_dir.empty()) {
    co_return std::optional<std::string>{std::nullopt};
  }
  const std::string ws = ResolveWorkspaceRootForSnapshots();
  if (ws.empty()) {
    co_return std::optional<std::string>{std::nullopt};
  }
  pike::WorkspaceSnapshotter snapshotter{loop, snapshot_procs, ws,
                                         config.snapshots_dir};
  co_return co_await snapshotter.CaptureTree(std::move(token));
}

void SessionCoordinator::Impl::AttachBackgroundProcessObserver() {
  const std::shared_ptr<ObserverGate> gate_ref = gate;
  pipeline.SetBackgroundProcessObserver(
      [gate_ref](
          const std::vector<pike::tools::BackgroundProcessInfo>& active_list,
          const std::optional<pike::tools::BackgroundProcessCompletion>&
              completed) {
        Impl* self = gate_ref->owner;
        if (self == nullptr || !*self->alive) {
          return;
        }
        self->Publish(BackgroundProcessesUpdated{
            .processes = ProjectBackgroundProcesses(active_list),
        });
        if (!completed.has_value()) {
          return;
        }
        std::string msg = FormatBackgroundCompletionMessage(*completed);
        if (self->broker.State().status == SessionStatus::kRunning) {
          self->EnqueueBackgroundNotification(std::move(msg));
        } else if (self->broker.State().status == SessionStatus::kIdle) {
          (void)self->CommitRecord(ConversationRecord{RuntimeContextDeltaRecord{
              .kind = "background_process_completed",
              .content = std::move(msg),
              .timestamp_ms = detail::NowMs(),
          }});
        }
      });
}

void SessionCoordinator::Impl::EnqueueBackgroundNotification(
    std::string message) {
  if (broker.State().queued_prompts.size() >= config.max_queued_prompts) {
    return;
  }
  std::vector<QueuedPrompt> queued = broker.State().queued_prompts;
  queued.push_back(QueuedPrompt{
      .id = next_queued_prompt_id++,
      .delivery = PromptDelivery::kFollowUp,
      .text = std::move(message),
  });
  PublishQueue(std::move(queued));
}

std::optional<std::string>
SessionCoordinator::Impl::ResolveTargetTreeShaForLineage(
    const std::vector<const HistoryEntry*>& target_lineage) const {
  for (auto it = target_lineage.rbegin(); it != target_lineage.rend(); ++it) {
    if (*it == nullptr) {
      continue;
    }
    if (const auto* cp = std::get_if<CheckpointRecord>(&(*it)->record);
        cp != nullptr && !cp->git_tree_sha.empty()) {
      return cp->git_tree_sha;
    }
  }
  if (baseline_workspace_tree.has_value() &&
      !baseline_workspace_tree->empty()) {
    return baseline_workspace_tree;
  }
  for (const HistoryEntry& entry : history.entries()) {
    if (const auto* cp = std::get_if<CheckpointRecord>(&entry.record)) {
      if (const auto base = ExtractBaselineShaFromLabel(cp->label);
          base.has_value()) {
        return base;
      }
    }
  }
  return std::nullopt;
}

void SessionCoordinator::Impl::CancelActiveWorkspaceRestore() {
  active_workspace_restore_in_flight = false;
  pike::AsyncOp op = std::move(active_workspace_restore_op);
  active_workspace_restore_op = {};
  op.Cancel();
}

void SessionCoordinator::Impl::StartWorkspaceRestore(std::string tree_sha) {
  CancelActiveWorkspaceRestore();
  if (tree_sha.empty() || config.snapshots_dir.empty()) {
    return;
  }
  const std::string ws = ResolveWorkspaceRootForSnapshots();
  if (ws.empty()) {
    return;
  }
  active_workspace_restore_in_flight = true;
  const std::shared_ptr<bool> alive_ref = alive;
  std::string sha_copy = tree_sha;
  pike::AsyncOp op = pike::StartTask(
      loop,
      RunWorkspaceRestoreTask(loop, snapshot_procs, ws, config.snapshots_dir,
                              std::move(tree_sha)),
      [this, alive_ref, sha = std::move(sha_copy)](pike::Status st) {
        if (!*alive_ref) {
          return;
        }
        active_workspace_restore_in_flight = false;
        active_workspace_restore_op = {};
        if (!st.has_value()) {
          last_run_error = st.error();
        }
        Publish(WorkspaceRestored{
            .tree_sha = sha,
            .success = st.has_value(),
            .error_message =
                st.has_value() ? std::string{} : st.error().message,
        });
      });
  if (*alive_ref && active_workspace_restore_in_flight) {
    active_workspace_restore_op = std::move(op);
  }
}

Result<void> SessionCoordinator::Impl::SubmitResolveApproval(
    const ResolveApproval& command) {
  if (!active_approval.has_value()) {
    return Fail(ErrorCode::kInvalidArgument,
                "no tool call is awaiting approval");
  }
  if (!command.approval_id.empty() &&
      command.approval_id != active_approval->approval_id) {
    return Fail(ErrorCode::kInvalidArgument,
                "approval_id '" + command.approval_id +
                    "' does not match pending approval '" +
                    active_approval->approval_id + "'");
  }
  const std::string approval_id = active_approval->approval_id;
  policy_gate.RecordDecision(active_approval->risk_category, command.decision);
  auto complete = std::move(active_approval->complete);
  active_approval.reset();
  Publish(ApprovalResolved{
      .approval_id = approval_id,
      .decision = command.decision,
  });
  if (complete) {
    complete(command.decision);
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitUndoLastTurn(
    const UndoLastTurn& command) {
  const std::vector<const HistoryEntry*> lineage = history.ActiveLineage();
  std::optional<std::size_t> last_user_idx{};
  for (std::size_t i = lineage.size(); i > 0; --i) {
    if (lineage[i - 1] != nullptr &&
        std::holds_alternative<UserPromptRecord>(lineage[i - 1]->record)) {
      last_user_idx = i - 1;
      break;
    }
  }
  if (!last_user_idx.has_value()) {
    return Fail(ErrorCode::kInvalidArgument, "no turn to undo");
  }

  std::size_t rewind_end = *last_user_idx;
  while (rewind_end > 0 && lineage[rewind_end - 1] != nullptr &&
         std::holds_alternative<RuntimeContextDeltaRecord>(
             lineage[rewind_end - 1]->record)) {
    --rewind_end;
  }

  bool has_earlier_conversation = false;
  for (std::size_t i = 0; i < rewind_end; ++i) {
    if (lineage[i] != nullptr &&
        (std::holds_alternative<UserPromptRecord>(lineage[i]->record) ||
         std::holds_alternative<UserBashRecord>(lineage[i]->record))) {
      has_earlier_conversation = true;
      break;
    }
  }

  if (!has_earlier_conversation || rewind_end == 0) {
    history.ResetCursor();
  } else {
    PIKE_TRY(history.Fork(lineage[rewind_end - 1]->id));
  }

  Publish(BranchSwitched{
      .active_cursor = std::string{history.active_cursor()},
      .lineage = detail::ProjectLineage(history.LineageIds()),
  });
  SyncActiveToolsFromHistory();

  if (command.restore_workspace && !config.snapshots_dir.empty()) {
    if (auto target_sha =
            ResolveTargetTreeShaForLineage(history.ActiveLineage());
        target_sha.has_value() && !target_sha->empty()) {
      StartWorkspaceRestore(std::move(*target_sha));
    }
  }
  return Ok();
}

}  // namespace pike::session
