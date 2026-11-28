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

pike::Task<pike::Status> RunWorkspaceRestoreTask(
    pike::EventLoop& loop, pike::ProcDriver& procs, std::string workspace_root,
    std::string snapshots_dir, pike::OffloadPool* offload_pool,
    std::string tree_sha) {
  pike::WorkspaceSnapshotter snapshotter{loop, procs, std::move(workspace_root),
                                         std::move(snapshots_dir),
                                         offload_pool};
  co_return co_await snapshotter.RestoreTree(tree_sha);
}

}  // namespace

std::string SessionCoordinator::Impl::EnqueueApprovalWait(
    PendingApproval approval, bool record_local_policy_decision,
    std::move_only_function<void(pike::Result<ApprovalDecision>)> on_decision) {
  if (approval.approval_id.empty()) {
    approval.approval_id = "appr_" + std::to_string(++next_approval_seq);
  }
  const std::string assigned_id = approval.approval_id;
  approval_queue.push_back(QueuedApprovalWait{
      .approval = std::move(approval),
      .record_local_policy_decision = record_local_policy_decision,
      .complete = std::move(on_decision),
  });
  if (approval_queue.size() == 1 && lifetime.Alive()) {
    Publish(ApprovalRequested{.approval = approval_queue.front().approval});
  }
  return assigned_id;
}

void SessionCoordinator::Impl::CancelApprovalWait(
    std::string_view approval_id) {
  if (approval_id.empty() || approval_queue.empty()) {
    return;
  }
  for (std::size_t i = 0; i < approval_queue.size(); ++i) {
    if (approval_queue[i].approval.approval_id != approval_id) {
      continue;
    }
    const bool was_head = (i == 0);
    const std::string removed_id = approval_queue[i].approval.approval_id;
    approval_queue.erase(approval_queue.begin() +
                         static_cast<std::ptrdiff_t>(i));
    if (was_head && lifetime.Alive()) {
      Publish(ApprovalResolved{
          .approval_id = removed_id,
          .decision = ApprovalDecision::kReject,
      });
      if (!approval_queue.empty()) {
        Publish(ApprovalRequested{.approval = approval_queue.front().approval});
      }
    }
    return;
  }
}

void SessionCoordinator::Impl::CancelAllApprovals(bool include_local) {
  if (approval_queue.empty()) {
    return;
  }
  std::vector<std::move_only_function<void(pike::Result<ApprovalDecision>)>>
      cancelled_callbacks;
  bool cancelled_head = false;
  std::string head_id;

  for (auto it = approval_queue.begin(); it != approval_queue.end();) {
    if (!include_local && it->record_local_policy_decision) {
      ++it;
      continue;
    }
    if (it == approval_queue.begin()) {
      cancelled_head = true;
      head_id = it->approval.approval_id;
    }
    if (it->complete) {
      cancelled_callbacks.push_back(std::move(it->complete));
    }
    it = approval_queue.erase(it);
  }

  if (cancelled_head && lifetime.Alive()) {
    Publish(ApprovalResolved{
        .approval_id = head_id,
        .decision = ApprovalDecision::kReject,
    });
    if (!approval_queue.empty()) {
      Publish(ApprovalRequested{.approval = approval_queue.front().approval});
    }
  }

  for (auto& cb : cancelled_callbacks) {
    if (cb) {
      cb(pike::Fail(pike::ErrorCode::kCancelled, "tool approval cancelled"));
    }
  }
}

void SessionCoordinator::Impl::RepublishPendingApprovalIfNeeded() {
  if (lifetime.Alive() && !approval_queue.empty() &&
      !broker.State().pending_approval.has_value()) {
    broker.Publish(
        ApprovalRequested{.approval = approval_queue.front().approval});
  }
}

PolicyVerdict SessionCoordinator::Impl::EvaluateToolPolicy(
    const pike::tools::ToolCallRequest& call) const {
  return policy_gate.Evaluate(call.name, call.arguments);
}

std::string SessionCoordinator::Impl::EnqueueLocalApproval(
    PendingApproval approval,
    std::move_only_function<void(pike::Result<ApprovalDecision>)> on_decision) {
  return EnqueueApprovalWait(std::move(approval),
                             /*record_local_policy_decision=*/true,
                             std::move(on_decision));
}

void SessionCoordinator::Impl::CancelLocalApproval(
    std::string_view approval_id) {
  CancelApprovalWait(approval_id);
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

void SessionCoordinator::Impl::AttachBackgroundProcessObserver() {
  const auto weak = lifetime.Weak();
  pipeline.SetBackgroundProcessObserver(
      [weak](const std::vector<pike::tools::BackgroundProcessInfo>& active_list,
             const std::optional<pike::tools::BackgroundProcessCompletion>&
                 completed) {
        Impl* self = weak.Get();
        if (self == nullptr) {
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
      .text = message,
      .raw_text = std::move(message),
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
  const auto weak = lifetime.Weak();
  std::string sha_copy = tree_sha;
  pike::AsyncOp op = pike::StartTask(
      loop,
      RunWorkspaceRestoreTask(loop, snapshot_procs, ws, config.snapshots_dir,
                              config.offload_pool, std::move(tree_sha)),
      [weak, sha = std::move(sha_copy)](pike::Status st) {
        Impl* self = weak.Get();
        if (self == nullptr) {
          return;
        }
        self->active_workspace_restore_in_flight = false;
        self->active_workspace_restore_op = {};
        if (!st.has_value()) {
          self->last_run_error = st.error();
        }
        self->Publish(WorkspaceRestored{
            .tree_sha = sha,
            .success = st.has_value(),
            .error_message =
                st.has_value() ? std::string{} : st.error().message,
        });
      });
  if (weak.Alive() && active_workspace_restore_in_flight) {
    active_workspace_restore_op = std::move(op);
  }
}

Result<void> SessionCoordinator::Impl::SubmitResolveApproval(
    const ResolveApproval& command) {
  if (approval_queue.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "no tool call is awaiting approval");
  }
  const QueuedApprovalWait& current = approval_queue.front();
  if (!command.approval_id.empty() &&
      command.approval_id != current.approval.approval_id) {
    return Fail(ErrorCode::kInvalidArgument,
                "approval_id '" + command.approval_id +
                    "' does not match pending approval '" +
                    current.approval.approval_id + "'");
  }
  QueuedApprovalWait resolved_wait = std::move(approval_queue.front());
  approval_queue.pop_front();

  if (resolved_wait.record_local_policy_decision) {
    policy_gate.RecordDecision(resolved_wait.approval.risk_category,
                               command.decision);
  }
  Publish(ApprovalResolved{
      .approval_id = resolved_wait.approval.approval_id,
      .decision = command.decision,
  });
  if (!approval_queue.empty()) {
    Publish(ApprovalRequested{.approval = approval_queue.front().approval});
  }
  if (resolved_wait.complete) {
    resolved_wait.complete(command.decision);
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
