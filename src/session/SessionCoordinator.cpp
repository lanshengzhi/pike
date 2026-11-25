#include "SessionCoordinatorImpl.hpp"

#include "CompactionRunner.hpp"
#include "ContextCompaction.hpp"
#include "ConversationHistory.hpp"
#include "GeneratedId.hpp"
#include "SqliteSessionStore.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {

namespace detail {

std::vector<std::string> ProjectLineage(const Lineage& lineage) {
  return std::vector<std::string>(lineage.begin(), lineage.end());
}

std::vector<ReadLabel> ProjectLabels(const ConversationHistory& history) {
  std::vector<ReadLabel> labels;
  labels.reserve(history.ResolvedLabels().size());
  for (const auto& [target_id, pair] : history.ResolvedLabels()) {
    labels.push_back(ReadLabel{
        .target_id = target_id, .label = pair.first, .timestamp = pair.second});
  }
  std::sort(labels.begin(), labels.end(),
            [](const ReadLabel& a, const ReadLabel& b) {
              return a.target_id < b.target_id;
            });
  return labels;
}

std::vector<ReadRecord> ProjectRecords(const ConversationHistory& history) {
  std::vector<ReadRecord> records;
  records.reserve(history.entries().size());
  for (const HistoryEntry& entry : history.entries()) {
    records.push_back(ReadRecord{
        .id = entry.id,
        .parent_id = entry.parent_id,
        .record = entry.record,
        .timestamp = entry.timestamp,
    });
  }
  return records;
}

std::string QueueDeliveryModeName(pike::config::QueueDeliveryMode mode) {
  return std::string{pike::config::QueueDeliveryModeName(mode)};
}

}  // namespace detail

namespace {

std::string UserBashOutput(const pike::ProcDriver::Outcome& outcome) {
  if (outcome.reason == pike::ProcDriver::ExitReason::kSpawnFailed) {
    return outcome.SpawnError("failed to exec subprocess").message;
  }
  std::string output = outcome.stdout_data;
  if (!outcome.stderr_data.empty()) {
    if (!output.empty() && output.back() != '\n') {
      output += '\n';
    }
    output += "[stderr]\n";
    output += outcome.stderr_data;
  }
  if (outcome.stdout_truncated || outcome.stderr_truncated) {
    output += "\n[output truncated]\n";
  }
  return output;
}

void ApplyModelMetadataToConfig(SessionCoordinator::Config& config,
                                const pike::ai::ModelInfo& info) {
  if (config.model.empty()) {
    config.model = info.id;
  }
  if (!info.provider.empty()) {
    config.provider = info.provider;
  }
  config.compaction.context_window_tokens =
      info.context_window > 0 ? static_cast<std::size_t>(info.context_window)
                              : 0;
}

ReadModelBase BuildInitialReadModel(
    const ConversationHistory& history, pike::ai::ProviderAdapter& adapter,
    pike::tools::ToolPipeline& pipeline, SessionCoordinator::Config& config,
    const SqliteSessionStore* store,
    std::unique_ptr<pike::config::ResourceLoader>& resource_loader,
    std::optional<pike::config::ResourceSnapshot>& current_resources,
    std::vector<std::string>& base_sandbox_writable_paths) {
  if (const auto info = adapter.ResolveModel(config.model); info.has_value()) {
    ApplyModelMetadataToConfig(config, *info);
  }

  const std::optional<std::string> initial_thinking_override =
      detail::InitializeResourcesForReadModel(
          history, pipeline, config, resource_loader, current_resources,
          base_sandbox_writable_paths);

  const SessionContextSettings ctx = history.ContextSettings();
  ReadModelBase base;
  base.session_id = std::string{history.session_id()};
  base.session_timestamp = history.header().timestamp;
  base.session_locator = std::string{history.session_locator()};
  base.session_dir =
      store != nullptr ? std::string{store->session_dir()} : std::string{};
  base.cwd = std::string{history.cwd()};
  base.parent_session = std::string{history.parent_session()};
  base.session_name = history.SessionName();
  base.provider = !ctx.provider.empty() ? ctx.provider : config.provider;
  base.model = !ctx.model_id.empty() ? ctx.model_id : config.model;
  if (initial_thinking_override.has_value()) {
    base.thinking_level = *initial_thinking_override;
  } else {
    base.thinking_level =
        !ctx.thinking_level.empty() && ctx.thinking_level != "off"
            ? ctx.thinking_level
            : std::string{pike::ai::ThinkingLevelName(config.thinking)};
  }
  base.steering_mode = detail::QueueDeliveryModeName(config.steering_mode);
  base.follow_up_mode = detail::QueueDeliveryModeName(config.follow_up_mode);
  base.auto_compaction_enabled = config.compaction.enabled;
  base.auto_retry_enabled = config.auto_retry_enabled;
  base.persisted = store != nullptr ? store->is_persisted() : false;
  base.active_cursor = std::string{history.active_cursor()};
  base.lineage = detail::ProjectLineage(history.LineageIds());
  base.records = detail::ProjectRecords(history);
  base.labels = detail::ProjectLabels(history);
  if (current_resources.has_value()) {
    base.resources = detail::ProjectResources(*current_resources, 0);
  }
  if (config.mcp_runtime != nullptr) {
    base.mcp_servers = config.mcp_runtime->SnapshotServers();
  }
  for (const pike::tools::BackgroundProcessInfo& proc :
       pipeline.ListBackgroundProcesses()) {
    base.background_processes.push_back(ReadBackgroundProcess{
        .session_id = proc.session_id,
        .command = proc.command,
        .workdir = proc.workdir,
        .tty = proc.tty,
        .running = proc.running,
        .exit_code = proc.exit_code,
    });
  }
  return base;
}

enum class CommandAdmission : std::uint8_t {
  kAlways = 0,
  kOpenSession,
  kIdleOnly,
};

CommandAdmission AdmissionFor(const SessionCommand& command) noexcept {
  return std::visit(
      [](const auto& value) -> CommandAdmission {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, InterruptRun> ||
                      std::is_same_v<T, AbortRetry> ||
                      std::is_same_v<T, AbortUserBash> ||
                      std::is_same_v<T, ClearQueuedPrompts>) {
          return CommandAdmission::kAlways;
        } else if constexpr (std::is_same_v<T, SubmitPrompt> ||
                             std::is_same_v<T, ResolveApproval> ||
                             std::is_same_v<T, SetThinkingLevel> ||
                             std::is_same_v<T, SetQueueMode> ||
                             std::is_same_v<T, SetAutoCompaction> ||
                             std::is_same_v<T, SetAutoRetry> ||
                             std::is_same_v<T, UpdateUserSettings> ||
                             std::is_same_v<T, SetSessionName>) {
          return CommandAdmission::kOpenSession;
        } else if constexpr (std::is_same_v<T, SwitchBranch> ||
                             std::is_same_v<T, UndoLastTurn> ||
                             std::is_same_v<T, RunUserBash> ||
                             std::is_same_v<T, SwitchModel> ||
                             std::is_same_v<T, CompactSession> ||
                             std::is_same_v<T, AppendBranchSummary> ||
                             std::is_same_v<T, NewSession> ||
                             std::is_same_v<T, ResumeSession> ||
                             std::is_same_v<T, SetEntryLabel> ||
                             std::is_same_v<T, ForkSession> ||
                             std::is_same_v<T, CloneSession> ||
                             std::is_same_v<T, ImportSession> ||
                             std::is_same_v<T, ExportSession> ||
                             std::is_same_v<T, SetProjectTrust> ||
                             std::is_same_v<T, ReloadResources> ||
                             std::is_same_v<T, CloseSession>) {
          return CommandAdmission::kIdleOnly;
        } else if constexpr (std::is_same_v<T, ManageMcp>) {
          return value.action == McpAction::kSync
                     ? CommandAdmission::kOpenSession
                     : CommandAdmission::kIdleOnly;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled session command admission");
        }
      },
      command);
}

constexpr std::string_view kBranchSummarySystemPrompt =
    "You are pike's context compaction summarizer. The messages you receive "
    "are a conversation to summarize, not a conversation to continue. Create "
    "a structured checkpoint summary that another model will use to understand "
    "what was explored on this branch. Never call tools. Respond with the "
    "summary only.";

constexpr std::string_view kBranchSummaryPrompt =
    "Create a structured summary of this conversation branch for context when "
    "returning later.\n\n"
    "Use this EXACT format:\n\n"
    "## Goal\n"
    "[What was the user trying to accomplish in this branch?]\n\n"
    "## Constraints & Preferences\n"
    "- [Any constraints, preferences, or requirements mentioned]\n"
    "- [Or \"(none)\" if none were mentioned]\n\n"
    "## Progress\n"
    "### Done\n"
    "- [x] [Completed tasks/changes]\n\n"
    "### In Progress\n"
    "- [ ] [Work that was started but not finished]\n\n"
    "### Blocked\n"
    "- [Issues preventing progress, if any]\n\n"
    "## Key Decisions\n"
    "- **[Decision]**: [Brief rationale]\n\n"
    "## Next Steps\n"
    "1. [What should happen next to continue this work]\n\n"
    "Keep each section concise. Preserve exact file paths, function names, "
    "and error messages.";

constexpr std::string_view kBranchSummaryPreamble =
    "The user explored a different conversation branch before returning here.\n"
    "Summary of that exploration:\n\n";

std::string TruncateBranchUtf8(std::string_view text, std::size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return std::string{text};
  }
  if (max_bytes == 0) {
    return {};
  }
  std::size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0U) == 0x80U) {
    --cut;
  }
  return std::string{text.substr(0, cut)};
}

std::vector<const HistoryEntry*> CollectAbandonedBranchEntries(
    const ConversationHistory& history, std::string_view old_leaf_id,
    std::string_view target_id) {
  if (old_leaf_id.empty() || old_leaf_id == target_id) {
    return {};
  }
  const std::vector<const HistoryEntry*> old_lineage =
      history.BranchLineage(old_leaf_id);
  if (old_lineage.empty()) {
    return {};
  }
  std::string common_ancestor_id;
  if (!target_id.empty()) {
    std::unordered_set<std::string_view> old_ids;
    old_ids.reserve(old_lineage.size());
    for (const HistoryEntry* entry : old_lineage) {
      old_ids.insert(entry->id);
    }
    const std::vector<const HistoryEntry*> target_lineage =
        history.BranchLineage(target_id);
    for (auto it = target_lineage.rbegin(); it != target_lineage.rend(); ++it) {
      if (old_ids.contains((*it)->id)) {
        common_ancestor_id = (*it)->id;
        break;
      }
    }
  }
  std::size_t start_idx = 0;
  if (!common_ancestor_id.empty()) {
    bool found = false;
    for (std::size_t i = 0; i < old_lineage.size(); ++i) {
      if (old_lineage[i]->id == common_ancestor_id) {
        start_idx = i + 1;
        found = true;
        break;
      }
    }
    if (!found) {
      return {};
    }
  }
  return std::vector<const HistoryEntry*>(
      old_lineage.begin() + static_cast<std::ptrdiff_t>(start_idx),
      old_lineage.end());
}

std::string RenderBranchEntryForSummary(const ConversationRecord& record,
                                        std::size_t max_record_bytes) {
  std::string text;
  std::visit(
      [&text](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          text = "User: ";
          text += value.text;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          if (value.stop_reason == "aborted" || value.stop_reason == "error") {
            return;
          }
          text = "Assistant: ";
          text += value.text;
          for (const ToolCallRecord& call : value.tool_calls) {
            text += "\nAssistant tool call: ";
            text += call.name;
            text += "(";
            text += call.arguments;
            text += ")";
          }
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          if (value.exclude_from_context) {
            return;
          }
          text = "User shell: ";
          text += value.command;
          text += "\nOutput: ";
          text += value.output;
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          text = "Branch summary: ";
          text += value.summary;
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          text = "Previous compaction summary: ";
          text += value.summary;
        } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
          text = "Subagent ";
          text += value.agent_role;
          text += ": ";
          text += value.result_summary;
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord> ||
                             std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, RuntimeContextDeltaRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CheckpointRecord>) {
          // Tool results and non-conversation metadata are omitted from branch
          // summary digests.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return TruncateBranchUtf8(text, max_record_bytes);
}

struct BranchDigestPlan {
  std::size_t visible_count{0};
  std::string digest{};
  std::string fallback_summary{};
};

BranchDigestPlan BuildBranchSummaryDigest(
    const std::vector<const HistoryEntry*>& abandoned,
    const CompactionConfig& compaction, std::size_t token_budget) {
  std::vector<std::string> rendered;
  rendered.reserve(abandoned.size());
  for (const HistoryEntry* entry : abandoned) {
    if (entry == nullptr) {
      continue;
    }
    std::string line =
        RenderBranchEntryForSummary(entry->record, compaction.max_record_bytes);
    if (!line.empty()) {
      rendered.push_back(std::move(line));
    }
  }

  BranchDigestPlan plan;
  plan.visible_count = rendered.size();
  if (rendered.empty()) {
    return plan;
  }

  constexpr std::string_view kOmittedMarker = "[Earlier records omitted]\n";
  const std::size_t marker_bytes = kOmittedMarker.size();
  const std::size_t byte_budget =
      compaction.max_digest_bytes > marker_bytes
          ? compaction.max_digest_bytes - marker_bytes
          : 0;
  std::vector<std::string> selected;
  std::size_t used_bytes = 0;
  std::size_t used_tokens = 0;
  bool omitted = false;
  for (auto it = rendered.rbegin(); it != rendered.rend(); ++it) {
    const std::size_t sep = selected.empty() ? 0 : 1;
    const std::size_t entry_tokens = compaction.token_estimator
                                         ? compaction.token_estimator(*it)
                                         : (it->size() + 3) / 4;
    const bool over_bytes = used_bytes + sep + it->size() > byte_budget;
    const bool over_tokens =
        token_budget > 0 && used_tokens + entry_tokens > token_budget;
    if (over_bytes || over_tokens) {
      if (selected.empty()) {
        const std::size_t cap = token_budget > 0
                                    ? std::min(byte_budget, token_budget * 4)
                                    : byte_budget;
        if (cap > 0) {
          selected.push_back(TruncateBranchUtf8(*it, cap));
        }
      }
      omitted = true;
      break;
    }
    used_bytes += sep + it->size();
    used_tokens += entry_tokens;
    selected.push_back(*it);
  }
  std::reverse(selected.begin(), selected.end());

  if (omitted && !selected.empty()) {
    plan.digest = std::string{kOmittedMarker};
  }
  for (const std::string& part : selected) {
    if (!plan.digest.empty() && plan.digest.back() != '\n') {
      plan.digest.push_back('\n');
    }
    plan.digest += part;
  }
  plan.digest = TruncateBranchUtf8(plan.digest, compaction.max_digest_bytes);

  std::string fallback = "Abandoned branch summary after " +
                         std::to_string(plan.visible_count) +
                         (plan.visible_count == 1 ? " record." : " records.");
  if (!plan.digest.empty()) {
    fallback += "\n";
    fallback += plan.digest;
  }
  plan.fallback_summary =
      TruncateBranchUtf8(fallback, compaction.max_summary_bytes);
  return plan;
}

pike::ai::InferenceRequest BuildBranchSummaryRequest(
    std::string_view model, std::string_view digest,
    std::string_view custom_instructions, std::size_t max_summary_tokens) {
  pike::ai::InferenceRequest request;
  request.model.assign(model.data(), model.size());
  request.system = std::string{kBranchSummarySystemPrompt};

  std::string prompt;
  if (!digest.empty()) {
    prompt += "<conversation>\n";
    prompt += digest;
    prompt += "\n</conversation>\n\n";
  }
  prompt += kBranchSummaryPrompt;
  if (!custom_instructions.empty()) {
    prompt += "\n\nAdditional focus: ";
    prompt += custom_instructions;
  }
  request.messages.push_back(pike::ai::ModelMessage{
      .role = pike::ai::MessageRole::kUser,
      .content = std::move(prompt),
  });
  const std::size_t bounded_tokens =
      std::max<std::size_t>(256, max_summary_tokens);
  request.sampling.max_tokens = static_cast<std::int32_t>(std::min<std::size_t>(
      bounded_tokens,
      static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())));
  return request;
}

std::string FinalizeBranchSummaryText(std::string_view raw_summary,
                                      std::string_view fallback_summary,
                                      std::size_t max_summary_bytes) {
  std::string combined;
  if (!raw_summary.empty()) {
    combined = std::string{kBranchSummaryPreamble};
    combined += raw_summary;
  } else {
    combined = std::string{fallback_summary};
  }
  return TruncateBranchUtf8(combined, max_summary_bytes);
}

}  // namespace

SessionCoordinator::Impl::Impl(pike::EventLoop& loop_ref,
                               pike::ai::ProviderAdapter& adapter_ref,
                               pike::tools::ToolPipeline& pipeline_ref,
                               ConversationHistory& history_ref,
                               SessionCoordinator::Config cfg)
    : loop(loop_ref),
      adapter(adapter_ref),
      pipeline(pipeline_ref),
      user_bash_procs(loop_ref),
      snapshot_procs(loop_ref),
      history(history_ref),
      config(std::move(cfg)),
      base_sandbox_writable_paths(config.sandbox.writable_paths),
      policy_gate(config.approval_mode, config.sandbox),
      broker(BuildInitialReadModel(history, adapter, pipeline, config, nullptr,
                                   resource_loader, current_resources,
                                   base_sandbox_writable_paths),
             config.subscription_capacity) {
  FinishConstruction();
}

SessionCoordinator::Impl::Impl(pike::EventLoop& loop_ref,
                               pike::ai::ProviderAdapter& adapter_ref,
                               pike::tools::ToolPipeline& pipeline_ref,
                               std::unique_ptr<Owned> owned_in,
                               SessionCoordinator::Config cfg)
    : loop(loop_ref),
      adapter(adapter_ref),
      pipeline(pipeline_ref),
      user_bash_procs(loop_ref),
      snapshot_procs(loop_ref),
      owned(std::move(owned_in)),
      history(owned->history),
      config(std::move(cfg)),
      base_sandbox_writable_paths(config.sandbox.writable_paths),
      policy_gate(config.approval_mode, config.sandbox),
      broker(BuildInitialReadModel(history, adapter, pipeline, config,
                                   owned != nullptr ? owned->store : nullptr,
                                   resource_loader, current_resources,
                                   base_sandbox_writable_paths),
             config.subscription_capacity) {
  FinishConstruction();
}

void SessionCoordinator::Impl::FinishConstruction() {
  if (config.system_prompt.empty() && !config.system_prompt_sections.empty()) {
    config.system_prompt =
        pike::config::RenderSystemPromptSections(config.system_prompt_sections);
  }
  if (config.sandbox.workspace_root.empty() &&
      config.sandbox.readable_paths.empty() && !broker.State().cwd.empty()) {
    config.sandbox.workspace_root = broker.State().cwd;
  }
  // A host that pins a working directory (WorkspaceEngine) but loads a
  // session recorded in another directory follows the session's cwd.
  if (const std::string& cwd = broker.State().cwd;
      !config.user_bash_working_directory.empty() && !cwd.empty() &&
      cwd != config.user_bash_working_directory) {
    SyncRuntimeWorkspace(cwd);
  } else if (current_resources.has_value()) {
    SyncPipelineSandbox();
  }
  policy_gate.SetSandboxSpec(config.sandbox);
  AttachPipelineObservers();
  AttachBackgroundProcessObserver();
  SyncActiveToolsFromHistory();
}

void SessionCoordinator::Impl::SyncRuntimeWorkspace(std::string_view cwd) {
  if (!config.sandbox.workspace_root.empty() ||
      config.sandbox.readable_paths.empty()) {
    config.sandbox.workspace_root = std::string{cwd};
  }
  config.user_bash_working_directory = std::string{cwd};
  policy_gate.SetSandboxSpec(config.sandbox);
  pipeline.UpdateWorkspaceAndSandbox(std::string{cwd}, config.sandbox);
}

void SessionCoordinator::Impl::SyncPipelineSandbox() {
  pipeline.UpdateWorkspaceAndSandbox(pipeline.WorkspaceRoot(), config.sandbox);
}

void SessionCoordinator::Impl::Publish(ReadModelPatchPayload payload) {
  const bool clears_pending_approval =
      std::holds_alternative<PromptAdmitted>(payload) ||
      std::holds_alternative<RunFinished>(payload);
  broker.Publish(std::move(payload));
  if (clears_pending_approval) {
    RepublishPendingApprovalIfNeeded();
  }
}

pike::tools::ToolBatchContext SessionCoordinator::Impl::BeginToolBatch() {
  pending_tools_added.clear();
  return pike::tools::ToolBatchContext{
      .bash_session_env = BuildBashSessionEnv(),
  };
}

std::vector<pike::ai::ToolSchema>
SessionCoordinator::Impl::TakePendingToolsAdded() {
  std::vector<pike::ai::ToolSchema> added = std::move(pending_tools_added);
  pending_tools_added.clear();
  return added;
}

std::vector<SubagentExecutionRecord>
SessionCoordinator::Impl::TakePendingSubagentRecords() {
  std::vector<SubagentExecutionRecord> out =
      std::move(pending_subagent_records);
  pending_subagent_records.clear();
  return out;
}

void SessionCoordinator::Impl::OnPromptRunFinished(
    const void* run_ptr, std::optional<pike::Error> error) {
  if (active_run.get() == run_ptr) {
    active_run.reset();
  }
  if (error.has_value()) {
    last_run_error = std::move(*error);
  } else {
    last_run_error.reset();
  }
  std::vector<SubagentExecutionRecord> remaining = TakePendingSubagentRecords();
  for (const SubagentExecutionRecord& rec : remaining) {
    (void)CommitRecord(rec);
  }
}

void SessionCoordinator::Impl::AttachPipelineObservers() {
  gate = std::make_shared<ObserverGate>(ObserverGate{this});
  const std::shared_ptr<ObserverGate> gate_ref = gate;
  pipeline.SetExecutionObserver(
      [gate_ref](const pike::tools::ToolCallRequest& call,
                 pike::tools::ToolPipeline::ExecutionPhase phase) {
        Impl* self = gate_ref->owner;
        if (self == nullptr) {
          return;
        }
        if (phase == pike::tools::ToolPipeline::ExecutionPhase::kStarted) {
          self->Publish(ToolStarted{.tool = ActiveToolExecution{
                                        .tool_call_id = call.id,
                                        .tool_name = call.name,
                                        .arguments_json = call.arguments,
                                    }});
        } else {
          self->Publish(
              ToolPhaseChanged{.tool_call_id = call.id, .running = false});
        }
      });
  pipeline.SetOutputObserver(
      [gate_ref](const pike::tools::ToolOutputChunk& chunk) {
        Impl* self = gate_ref->owner;
        if (self == nullptr) {
          return;
        }
        self->Publish(ToolOutputDelta{
            .tool_call_id = chunk.tool_call_id,
            .stream = chunk.stream == pike::tools::ToolOutputStream::kStdout
                          ? ReadToolStream::kStdout
                          : ReadToolStream::kStderr,
            .text = chunk.text,
        });
      });
  pipeline.SetToolsActivatedObserver(
      [gate_ref](const std::vector<pike::ai::ToolSchema>& added) {
        Impl* self = gate_ref->owner;
        if (self == nullptr || added.empty()) {
          return;
        }
        for (const pike::ai::ToolSchema& schema : added) {
          self->pending_tools_added.push_back(schema);
        }
      });
  pipeline.SetSessionSearchHandler([gate_ref](
                                       const pike::tools::SessionSearchQuery& q)
                                       -> pike::Result<std::string> {
    Impl* self = gate_ref->owner;
    if (self == nullptr || self->owned == nullptr ||
        self->owned->store == nullptr) {
      return std::string{"No persisted session store attached."};
    }
    const std::string ws_filter =
        q.all_workspaces ? std::string{} : std::string{self->history.cwd()};
    PIKE_ASSIGN_OR_RETURN(
        std::vector<SessionSearchHit> hits,
        self->owned->store->SearchSessions(q.query, ws_filter, q.limit));
    if (hits.empty()) {
      return std::string{"No matching session entries found."};
    }
    std::string out = "Found " + std::to_string(hits.size()) +
                      " matching session hit" + (hits.size() == 1 ? "" : "s") +
                      ":";
    for (std::size_t i = 0; i < hits.size(); ++i) {
      const SessionSearchHit& hit = hits[i];
      out += "\n" + std::to_string(i + 1) + ". session_id=" + hit.session_id;
      if (!hit.title.empty()) {
        out += " | title=\"" + hit.title + "\"";
      }
      out += " | kind=" + hit.kind +
             " | timestamp=" + detail::FormatIsoTimestampMs(hit.created_at_ms);
      if (!hit.snippet.empty()) {
        out += "\n   " + hit.snippet;
      }
    }
    return out;
  });
}

pike::tools::BashSessionEnv SessionCoordinator::Impl::BuildBashSessionEnv()
    const {
  const std::optional<pike::ai::ModelInfo> info =
      adapter.ResolveModel(config.model);
  pike::tools::BashSessionEnv env;
  env.session_id = std::string{history.session_id()};
  env.session_locator = std::string{history.session_locator()};
  env.model = config.model;
  env.reasoning_level =
      std::string{pike::ai::ThinkingLevelName(config.thinking)};
  if (info.has_value() && !info->provider.empty()) {
    env.provider = info->provider;
  }
  return env;
}

void SessionCoordinator::Impl::SyncActiveToolsFromHistory() {
  std::vector<std::string> to_activate;
  for (const HistoryEntry* entry : history.ActiveLineage()) {
    if (entry == nullptr) {
      continue;
    }
    if (const auto* delta =
            std::get_if<RuntimeContextDeltaRecord>(&entry->record)) {
      for (const std::string& removed : delta->removed_tools) {
        std::erase(to_activate, removed);
      }
      for (const pike::ai::ToolSchema& schema : delta->added_tools) {
        if (!schema.name.empty() &&
            std::find(to_activate.begin(), to_activate.end(), schema.name) ==
                to_activate.end()) {
          to_activate.push_back(schema.name);
        }
      }
    }
  }
  pipeline.SyncPromotedTools(to_activate);
}

const std::vector<pike::config::SystemPromptSection>*
SessionCoordinator::Impl::FindPromptSections(
    std::string_view record_id) const noexcept {
  if (record_id.empty()) {
    return nullptr;
  }
  const auto it = prompt_sections_by_record_id.find(std::string{record_id});
  if (it == prompt_sections_by_record_id.end()) {
    return nullptr;
  }
  return &it->second;
}

void SessionCoordinator::Impl::RecordPromptSections(
    std::string record_id,
    std::vector<pike::config::SystemPromptSection> sections) {
  if (record_id.empty() || sections.empty()) {
    return;
  }
  prompt_sections_by_record_id.insert_or_assign(std::move(record_id),
                                                std::move(sections));
}

Result<std::vector<std::string>> SessionCoordinator::Impl::CommitRecords(
    std::span<const ConversationRecord> records) {
  if (records.empty()) {
    return std::vector<std::string>{};
  }
  const std::size_t before_count = history.entries().size();
  const std::string before_file = broker.State().session_locator;
  PIKE_ASSIGN_OR_RETURN(std::vector<std::string> ids,
                        history.AppendBatch(records));
  const std::string after_file{history.session_locator()};
  if (after_file != before_file) {
    Publish(SessionSettingsChanged{.session_locator = after_file});
  }
  // Publish every newly appended entry in exact revision order.
  for (std::size_t idx = before_count; idx < history.entries().size(); ++idx) {
    const HistoryEntry& entry = history.entries()[idx];
    if (const auto* tool = std::get_if<ToolExecutionRecord>(&entry.record)) {
      Publish(ToolCompleted{
          .tool_call_id = tool->tool_call_id,
          .record_id = entry.id,
          .parent_id = entry.parent_id,
          .record = entry.record,
          .timestamp = entry.timestamp,
      });
    } else {
      Publish(RecordAppended{
          .record_id = entry.id,
          .parent_id = entry.parent_id,
          .record = entry.record,
          .timestamp = entry.timestamp,
      });
    }
  }
  return ids;
}

Result<std::string> SessionCoordinator::Impl::CommitRecord(
    const ConversationRecord& record) {
  PIKE_ASSIGN_OR_RETURN(
      std::vector<std::string> ids,
      CommitRecords(std::span<const ConversationRecord>{&record, 1}));
  return ids.empty() ? std::string{} : std::move(ids.back());
}

void SessionCoordinator::Impl::PublishQueue(std::vector<QueuedPrompt> prompts) {
  Publish(QueuedPromptsChanged{.prompts = std::move(prompts)});
}

Result<void> SessionCoordinator::Impl::EnqueuePrompt(
    const SubmitPrompt& command, std::uint64_t* queued_prompt_id) {
  if (broker.State().queued_prompts.size() >= config.max_queued_prompts) {
    return Fail(ErrorCode::kInvalidArgument, "prompt queue is full");
  }
  std::vector<QueuedPrompt> queued = broker.State().queued_prompts;
  const std::uint64_t restored_id = command.restore_queued_id;
  if (restored_id != 0 &&
      (restored_id >= next_queued_prompt_id ||
       std::any_of(queued.begin(), queued.end(),
                   [restored_id](const QueuedPrompt& prompt) {
                     return prompt.id == restored_id;
                   }))) {
    return Fail(ErrorCode::kInvalidArgument,
                "restored queued prompt id is invalid or already live");
  }
  const std::uint64_t id =
      restored_id != 0 ? restored_id : next_queued_prompt_id++;
  queued.push_back(QueuedPrompt{
      .id = id,
      .delivery = command.delivery,
      .text = ExpandUserPrompt(command.prompt),
      .raw_text = command.prompt,
      .images = command.images,
  });
  if (queued_prompt_id != nullptr) {
    *queued_prompt_id = id;
  }
  PublishQueue(std::move(queued));
  return Ok();
}

std::vector<QueuedPrompt> SessionCoordinator::Impl::TakeQueuedPrompts(
    PromptDelivery delivery) {
  const pike::config::QueueDeliveryMode mode =
      delivery == PromptDelivery::kSteer ? config.steering_mode
                                         : config.follow_up_mode;
  std::vector<QueuedPrompt> taken;
  std::vector<QueuedPrompt> remaining;
  remaining.reserve(broker.State().queued_prompts.size());
  for (const QueuedPrompt& item : broker.State().queued_prompts) {
    if (item.delivery == delivery &&
        (mode == pike::config::QueueDeliveryMode::kAll || taken.empty())) {
      taken.push_back(item);
    } else {
      remaining.push_back(item);
    }
  }
  if (!taken.empty()) {
    PublishQueue(std::move(remaining));
  }
  return taken;
}

Result<void> SessionCoordinator::Impl::SubmitPromptRun(
    const SubmitPrompt& command, std::uint64_t* queued_prompt_id) {
  if (broker.State().status == SessionStatus::kRunning || command.queue_only) {
    return EnqueuePrompt(command, queued_prompt_id);
  }
  const std::string expanded = ExpandUserPrompt(command.prompt);
  last_run_error.reset();
  Publish(PromptAdmitted{.prompt = expanded});
  StartPromptRun(expanded, command.images);
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSwitchModel(
    const SwitchModel& command) {
  const std::optional<pike::ai::ModelInfo> previous_info =
      adapter.ResolveModel(config.model);
  const std::optional<pike::ai::ModelInfo> selected_info =
      adapter.ResolveModel(command.model);
  if (previous_info.has_value() && !selected_info.has_value()) {
    return Fail(ErrorCode::kNotFound,
                "model '" + command.model +
                    "' has no resolvable metadata on the active adapter");
  }
  PIKE_TRY(adapter.SelectModel(command.model));
  config.model = command.model;
  if (selected_info.has_value()) {
    ApplyModelMetadataToConfig(config, *selected_info);
  }
  if (!history.entries().empty()) {
    PIKE_TRY(CommitRecord(ConversationRecord{ModelChangeRecord{
        .provider = config.provider,
        .model_id = config.model,
    }}));
  } else {
    Publish(SessionSettingsChanged{
        .provider = config.provider,
        .model = config.model,
    });
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetThinkingLevel(
    const SetThinkingLevel& command) {
  pike::ai::ThinkingLevel effective = command.level;
  if (const auto info = adapter.ResolveModel(config.model); info.has_value()) {
    effective = info->ClampThinking(command.level);
  }
  config.thinking = effective;
  const std::string level_name{pike::ai::ThinkingLevelName(effective)};
  if (!history.entries().empty()) {
    PIKE_TRY(CommitRecord(ConversationRecord{
        ThinkingLevelChangeRecord{.thinking_level = level_name}}));
  } else {
    Publish(SessionSettingsChanged{.thinking_level = level_name});
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitCompact(
    const CompactSession& command) {
  Publish(CompactionStarted{
      .reason = "manual",
      .error_code = {},
      .compaction_attempt = 1,
  });

  auto sync_result = std::make_shared<std::optional<Result<void>>>();
  const std::shared_ptr<bool> alive_ref = alive;
  auto cancel = StartCompactionCommit(
      config.compaction, history, adapter,
      CompactionRunSpec{
          .reason = "manual",
          .model = config.model,
          .custom_instructions = command.instructions,
          .force = false,
          .will_retry_on_success = false,
          .nothing_to_compact_error =
              "nothing to compact: the active context already fits the "
              "keep-recent budget",
          .summarizer = config.summarizer,
      },
      CompactionRunCallbacks{
          .is_active = [alive_ref]() { return *alive_ref; },
          .commit = [this](const ConversationRecord& rec) -> pike::Status {
            PIKE_TRY(CommitRecord(rec));
            return pike::Ok();
          },
          .publish =
              [this](ReadModelPatchPayload payload) {
                Publish(std::move(payload));
              },
          .on_done =
              [this, sync_result](Result<bool> outcome) {
                active_compact_cancel = {};
                if (!outcome.has_value()) {
                  *sync_result = std::unexpected(std::move(outcome.error()));
                } else {
                  *sync_result = Ok();
                }
              },
      });
  auto& res = *sync_result;
  if (res.has_value()) {
    return std::move(*res);
  }
  active_compact_cancel = std::move(cancel);
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitAbortUserBash() {
  if (active_user_bash_cancel) {
    auto cancel_fn = std::move(active_user_bash_cancel);
    active_user_bash_cancel = {};
    cancel_fn();
  } else if (active_user_bash_op.has_value()) {
    const pike::OpId op = *active_user_bash_op;
    active_user_bash_op.reset();
    (void)user_bash_procs.Cancel(op);
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitUserBash(
    const RunUserBash& command) {
  if (command.command.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "user bash command must not be empty");
  }
  const auto timeout = command.timeout_ms.has_value()
                           ? std::chrono::milliseconds{*command.timeout_ms}
                           : config.user_bash_timeout;
  pike::ProcDriver::SpawnConfig spawn{
      .deadline = pike::EventLoop::Now() + timeout,
  };
  // Operator `!` / `!!` shell commands never receive LLM bash session env vars.
  spawn.env_unset = {"PIKE_SESSION_ID", "PIKE_SESSION_LOCATOR", "PIKE_MODEL",
                     "PIKE_REASONING_LEVEL", "PIKE_PROVIDER"};
  if (!config.user_bash_working_directory.empty()) {
    std::error_code ec;
    const std::filesystem::file_status st =
        std::filesystem::status(config.user_bash_working_directory, ec);
    if (ec || st.type() != std::filesystem::file_type::directory) {
      return Fail(ErrorCode::kSubprocessFailed,
                  "user bash working directory '" +
                      config.user_bash_working_directory +
                      "' does not exist or is not a directory")
          .WithSysOrHttpCode(ec ? ec.value() : ENOTDIR);
    }
    spawn.working_directory = config.user_bash_working_directory;
  }
  const std::shared_ptr<bool> alive_ref = alive;
  auto done = std::make_shared<bool>(false);
  std::string cmd_copy = command.command;
  const bool exclude_from_context = command.exclude_from_context;
  std::optional<std::string> req_id = command.request_id;
  auto spawned = user_bash_procs.Spawn(
      {"/bin/sh", "-c", command.command}, std::move(spawn),
      [this, alive_ref, done, req_id = std::move(req_id)](
          pike::ProcDriver::Stream stream, std::string_view data) {
        if (!*alive_ref || *done || data.empty()) {
          return;
        }
        Publish(UserBashOutputDelta{
            .request_id = req_id,
            .stream = stream == pike::ProcDriver::Stream::kStderr
                          ? ReadToolStream::kStderr
                          : ReadToolStream::kStdout,
            .text = std::string{data},
        });
      },
      [this, alive_ref, done, cmd = cmd_copy, exclude_from_context](
          pike::OpId op, const pike::ProcDriver::Outcome& outcome) {
        if (!*alive_ref || *done) {
          return;
        }
        *done = true;
        if (active_user_bash_op.has_value() && *active_user_bash_op == op) {
          active_user_bash_op.reset();
          active_user_bash_cancel = {};
        }
        std::string output = UserBashOutput(outcome);
        const bool cancelled =
            outcome.reason == pike::ProcDriver::ExitReason::kCancelled;
        if (cancelled) {
          if (!output.empty() && output.back() != '\n') {
            output += '\n';
          }
          output += "Operation aborted";
        }
        UserBashRecord record{
            .command = cmd,
            .output = std::move(output),
            .exit_code = outcome.reason == pike::ProcDriver::ExitReason::kExited
                             ? outcome.exit_code
                             : -1,
            .success =
                outcome.reason == pike::ProcDriver::ExitReason::kExited &&
                outcome.exit_code == 0,
            .cancelled = cancelled,
            .truncated = outcome.stdout_truncated || outcome.stderr_truncated,
            .exclude_from_context = exclude_from_context,
            .timestamp_ms = detail::NowMs(),
        };
        (void)CommitRecord(ConversationRecord{std::move(record)});
      });
  if (!spawned.has_value()) {
    return std::unexpected(spawned.error());
  }
  const pike::OpId op = *spawned;
  active_user_bash_op = op;
  active_user_bash_cancel = [this, alive_ref, done, op,
                             cmd = std::move(cmd_copy),
                             exclude_from_context]() {
    if (!*alive_ref || *done) {
      return;
    }
    *done = true;
    if (active_user_bash_op.has_value() && *active_user_bash_op == op) {
      active_user_bash_op.reset();
    }
    (void)user_bash_procs.Cancel(op);
    UserBashRecord record{
        .command = cmd,
        .output = "Operation aborted",
        .exit_code = -1,
        .success = false,
        .cancelled = true,
        .exclude_from_context = exclude_from_context,
        .timestamp_ms = detail::NowMs(),
    };
    (void)CommitRecord(ConversationRecord{std::move(record)});
  };
  return Ok();
}

bool SessionCoordinator::Impl::HasActiveWork() const noexcept {
  return broker.State().status == SessionStatus::kRunning ||
         active_user_bash_op.has_value() ||
         static_cast<bool>(active_compact_cancel) ||
         static_cast<bool>(active_branch_summary_cancel) ||
         active_reload_in_flight || active_mcp_in_flight ||
         active_workspace_restore_in_flight;
}

Result<void> SessionCoordinator::Impl::SubmitInterruptRun() {
  if (active_user_bash_cancel) {
    auto cancel_fn = std::move(active_user_bash_cancel);
    active_user_bash_cancel = {};
    cancel_fn();
  } else if (active_user_bash_op.has_value()) {
    const pike::OpId op = *active_user_bash_op;
    active_user_bash_op.reset();
    (void)user_bash_procs.Cancel(op);
  }
  if (active_compact_cancel) {
    auto cancel_fn = std::move(active_compact_cancel);
    active_compact_cancel = {};
    cancel_fn();
  }
  if (active_branch_summary_cancel) {
    auto cancel_fn = std::move(active_branch_summary_cancel);
    active_branch_summary_cancel = {};
    cancel_fn();
  }
  CancelActiveWorkspaceRestore();
  CancelInFlightMcpWork();
  CancelAllApprovals(/*include_local=*/false);
  if (broker.State().status != SessionStatus::kRunning) {
    return Ok();
  }
  Publish(InterruptRequested{});
  CancelActiveRun();
  (void)pipeline.CancelActive();
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSwitchBranch(
    const SwitchBranch& value) {
  if (!value.record_id.empty() && history.Find(value.record_id) == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "record '" + value.record_id +
                    "' is not part of this conversation history");
  }
  if (active_branch_summary_cancel) {
    auto cancel_fn = std::move(active_branch_summary_cancel);
    active_branch_summary_cancel = {};
    cancel_fn();
  }
  const std::string previous_leaf{history.active_cursor()};

  auto complete_switch =
      [this, target_id = value.record_id, previous_leaf,
       restore_ws = value.restore_workspace](
          std::string summary,
          std::optional<pike::ai::TokenUsage> usage) -> Result<void> {
    if (target_id.empty()) {
      history.ResetCursor();
    } else {
      PIKE_TRY(history.Fork(target_id));
    }
    Publish(BranchSwitched{
        .active_cursor = std::string{history.active_cursor()},
        .lineage = detail::ProjectLineage(history.LineageIds()),
    });
    SyncActiveToolsFromHistory();
    if (!summary.empty()) {
      BranchSummaryRecord rec{
          .summary = std::move(summary),
          .source_branch_id = std::string{history.session_id()},
          .source_record_id =
              previous_leaf.empty() ? std::string{"root"} : previous_leaf,
          .usage = std::move(usage),
      };
      PIKE_TRY(CommitRecord(ConversationRecord{std::move(rec)}));
    }
    if (restore_ws && !config.snapshots_dir.empty()) {
      if (auto target_sha =
              ResolveTargetTreeShaForLineage(history.ActiveLineage());
          target_sha.has_value() && !target_sha->empty()) {
        StartWorkspaceRestore(std::move(*target_sha));
      }
    }
    return Ok();
  };

  if (!value.generate_summary || !value.summary.empty()) {
    return complete_switch(value.summary, std::nullopt);
  }

  const std::vector<const HistoryEntry*> abandoned =
      CollectAbandonedBranchEntries(history, previous_leaf, value.record_id);
  const std::size_t reserve_tokens =
      broker.State().resources.settings.tui.branch_summary.reserve_tokens;
  const std::size_t context_window =
      config.compaction.context_window_tokens > 0
          ? config.compaction.context_window_tokens
          : 128000;
  const std::size_t token_budget =
      context_window > reserve_tokens ? context_window - reserve_tokens : 1024;
  const BranchDigestPlan digest_plan =
      BuildBranchSummaryDigest(abandoned, config.compaction, token_budget);
  if (digest_plan.visible_count == 0) {
    return complete_switch({}, std::nullopt);
  }

  const std::size_t max_summary_tokens =
      std::max<std::size_t>(256, config.compaction.max_summary_bytes / 4);
  if (config.summarizer) {
    CompactionPlan plan;
    plan.compacted_record_count = digest_plan.visible_count;
    plan.transcript_digest = digest_plan.digest;
    plan.fallback_summary = digest_plan.fallback_summary;
    plan.custom_instructions = value.summary_instructions;
    plan.max_summary_tokens = max_summary_tokens;
    PIKE_ASSIGN_OR_RETURN(std::string raw_summary, config.summarizer(plan));
    std::string final_summary =
        FinalizeBranchSummaryText(raw_summary, digest_plan.fallback_summary,
                                  config.compaction.max_summary_bytes);
    return complete_switch(std::move(final_summary), std::nullopt);
  }

  struct BranchSummaryState {
    std::string fallback_summary{};
    std::size_t max_summary_bytes{8192};
    std::string summary{};
    std::optional<pike::ai::TokenUsage> usage{};
    bool done{false};
  };

  auto state = std::make_shared<BranchSummaryState>(BranchSummaryState{
      .fallback_summary = digest_plan.fallback_summary,
      .max_summary_bytes = config.compaction.max_summary_bytes,
  });
  auto sync_result = std::make_shared<std::optional<Result<void>>>();
  const std::shared_ptr<bool> alive_ref = alive;
  const pike::ai::InferenceRequest req =
      BuildBranchSummaryRequest(config.model, digest_plan.digest,
                                value.summary_instructions, max_summary_tokens);
  auto started = adapter.StartStream(
      req,
      [state, alive_ref](const pike::ai::StreamEvent& event) {
        if (!*alive_ref || state->done) {
          return;
        }
        if (const auto* delta = std::get_if<pike::ai::TextDelta>(&event)) {
          state->summary += delta->text;
        } else if (const auto* usage =
                       std::get_if<pike::ai::TokenUsage>(&event)) {
          state->usage = *usage;
        }
      },
      [this, state, alive_ref, sync_result,
       complete_switch](pike::Result<void> status) mutable {
        if (!*alive_ref || state->done) {
          return;
        }
        state->done = true;
        active_branch_summary_cancel = {};
        if (!status.has_value()) {
          last_run_error = status.error();
          *sync_result = std::unexpected(std::move(status.error()));
          return;
        }
        std::string final_summary = FinalizeBranchSummaryText(
            state->summary, state->fallback_summary, state->max_summary_bytes);
        auto done_res =
            complete_switch(std::move(final_summary), std::move(state->usage));
        if (!done_res.has_value()) {
          last_run_error = done_res.error();
        }
        *sync_result = std::move(done_res);
      });
  if (!started.has_value()) {
    state->done = true;
    last_run_error = started.error();
    return std::unexpected(std::move(started.error()));
  }
  auto& res = *sync_result;
  if (res.has_value()) {
    return std::move(*res);
  }
  const pike::OpId op = *started;
  active_branch_summary_cancel = [this, state, alive_ref, op]() {
    if (!*alive_ref || state->done) {
      return;
    }
    state->done = true;
    (void)adapter.Cancel(op);
  };
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitAppendBranchSummary(
    const AppendBranchSummary& value) {
  BranchSummaryRecord record{
      .summary = value.summary,
      .source_branch_id = value.source_branch_id.empty()
                              ? std::string{history.session_id()}
                              : value.source_branch_id,
      .source_record_id = value.source_record_id.empty()
                              ? std::string{history.active_cursor()}
                              : value.source_record_id,
  };
  PIKE_TRY(CommitRecord(ConversationRecord{std::move(record)}));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetSessionName(
    const SetSessionName& value) {
  PIKE_TRY(
      CommitRecord(ConversationRecord{SessionInfoRecord{.name = value.name}}));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetEntryLabel(
    const SetEntryLabel& value) {
  if (history.Find(value.target_id) == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "entry '" + value.target_id + "' not found");
  }
  PIKE_TRY(CommitRecord(ConversationRecord{
      LabelRecord{.target_id = value.target_id, .label = value.label}}));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitCloseSession() {
  CancelAllApprovals(/*include_local=*/true);
  Publish(SessionClosed{});
  return Ok();
}

Result<void> SessionCoordinator::Impl::Submit(const SessionCommand& command,
                                              std::uint64_t* queued_prompt_id) {
  if (queued_prompt_id != nullptr) {
    *queued_prompt_id = 0;
  }
  const CommandAdmission admission = AdmissionFor(command);
  if (admission != CommandAdmission::kAlways &&
      broker.State().status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (admission == CommandAdmission::kIdleOnly && HasActiveWork()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot execute command while work is active");
  }
  return std::visit(
      [this, queued_prompt_id](const auto& value) -> Result<void> {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, SubmitPrompt>) {
          return SubmitPromptRun(value, queued_prompt_id);
        } else if constexpr (std::is_same_v<T, InterruptRun>) {
          return SubmitInterruptRun();
        } else if constexpr (std::is_same_v<T, SwitchBranch>) {
          return SubmitSwitchBranch(value);
        } else if constexpr (std::is_same_v<T, ResolveApproval>) {
          return SubmitResolveApproval(value);
        } else if constexpr (std::is_same_v<T, UndoLastTurn>) {
          return SubmitUndoLastTurn(value);
        } else if constexpr (std::is_same_v<T, RunUserBash>) {
          return SubmitUserBash(value);
        } else if constexpr (std::is_same_v<T, AbortUserBash>) {
          return SubmitAbortUserBash();
        } else if constexpr (std::is_same_v<T, SwitchModel>) {
          return SubmitSwitchModel(value);
        } else if constexpr (std::is_same_v<T, SetThinkingLevel>) {
          return SubmitSetThinkingLevel(value);
        } else if constexpr (std::is_same_v<T, CompactSession>) {
          return SubmitCompact(value);
        } else if constexpr (std::is_same_v<T, SetAutoCompaction>) {
          return SubmitSetAutoCompaction(value);
        } else if constexpr (std::is_same_v<T, SetQueueMode>) {
          return SubmitSetQueueMode(value);
        } else if constexpr (std::is_same_v<T, SetAutoRetry>) {
          return SubmitSetAutoRetry(value);
        } else if constexpr (std::is_same_v<T, AbortRetry>) {
          AbortActiveRetry();
          return Ok();
        } else if constexpr (std::is_same_v<T, ClearQueuedPrompts>) {
          if (!broker.State().queued_prompts.empty()) {
            PublishQueue({});
          }
          return Ok();
        } else if constexpr (std::is_same_v<T, AppendBranchSummary>) {
          return SubmitAppendBranchSummary(value);
        } else if constexpr (std::is_same_v<T, NewSession>) {
          return SubmitNewSession(value);
        } else if constexpr (std::is_same_v<T, ResumeSession>) {
          return SubmitResumeSession(value);
        } else if constexpr (std::is_same_v<T, SetSessionName>) {
          return SubmitSetSessionName(value);
        } else if constexpr (std::is_same_v<T, SetEntryLabel>) {
          return SubmitSetEntryLabel(value);
        } else if constexpr (std::is_same_v<T, ForkSession>) {
          return SubmitForkSession(value);
        } else if constexpr (std::is_same_v<T, CloneSession>) {
          return SubmitCloneSession(value);
        } else if constexpr (std::is_same_v<T, ImportSession>) {
          return SubmitImportSession(value);
        } else if constexpr (std::is_same_v<T, ExportSession>) {
          return SubmitExportSession(value);
        } else if constexpr (std::is_same_v<T, SetProjectTrust>) {
          return SubmitSetProjectTrust(value);
        } else if constexpr (std::is_same_v<T, ReloadResources>) {
          return SubmitReloadResources(value);
        } else if constexpr (std::is_same_v<T, ManageMcp>) {
          return SubmitManageMcp(value);
        } else if constexpr (std::is_same_v<T, UpdateUserSettings>) {
          return SubmitUpdateUserSettings(value);
        } else if constexpr (std::is_same_v<T, CloseSession>) {
          return SubmitCloseSession();
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled session command variant");
        }
      },
      command);
}

ReadModelSubscription SessionCoordinator::Impl::Subscribe(
    std::size_t capacity, std::function<void(const ReadModelEvent&)> live) {
  const std::uint64_t id = broker.Subscribe(capacity, std::move(live));
  return ReadModelSubscription{this_owner, alive, id};
}

SessionCoordinator::SessionCoordinator(pike::EventLoop& loop,
                                       pike::ai::ProviderAdapter& adapter,
                                       pike::tools::ToolPipeline& pipeline,
                                       ConversationHistory& history,
                                       Config config)
    : impl_(std::make_unique<Impl>(loop, adapter, pipeline, history,
                                   std::move(config))) {
  impl_->this_owner = this;
}

SessionCoordinator::SessionCoordinator(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {
  impl_->this_owner = this;
}

SessionCoordinator::~SessionCoordinator() {
  *impl_->alive = false;
  impl_->ShutdownActiveRun();
  impl_->CancelAllApprovals(/*include_local=*/true);
  if (impl_->active_compact_cancel) {
    auto cancel_fn = std::move(impl_->active_compact_cancel);
    impl_->active_compact_cancel = {};
    cancel_fn();
  }
  if (impl_->active_branch_summary_cancel) {
    auto cancel_fn = std::move(impl_->active_branch_summary_cancel);
    impl_->active_branch_summary_cancel = {};
    cancel_fn();
  }
  impl_->CancelActiveWorkspaceRestore();
  impl_->CancelInFlightMcpWork();
  (void)impl_->user_bash_procs.CancelAll();
  (void)impl_->snapshot_procs.CancelAll();
  impl_->gate->owner = nullptr;
}

Result<void> SessionCoordinator::Submit(const SessionCommand& command,
                                        std::uint64_t* queued_prompt_id) {
  return impl_->Submit(command, queued_prompt_id);
}

bool SessionCoordinator::HasActiveWork() const noexcept {
  return impl_->HasActiveWork();
}

std::optional<pike::Error> SessionCoordinator::LastRunError() const {
  return impl_->last_run_error;
}

const ReadModelBase& SessionCoordinator::Snapshot() const noexcept {
  return impl_->broker.State();
}

ApprovalPolicyMode SessionCoordinator::ApprovalMode() const noexcept {
  return impl_->policy_gate.Mode();
}

std::string SessionCoordinator::EnqueueDelegatedApproval(
    PendingApproval approval,
    std::move_only_function<void(pike::Result<ApprovalDecision>)> on_decision) {
  return impl_->EnqueueApprovalWait(std::move(approval),
                                    /*record_local_policy_decision=*/false,
                                    std::move(on_decision));
}

void SessionCoordinator::CancelDelegatedApproval(std::string_view approval_id) {
  impl_->CancelApprovalWait(approval_id);
}

const SessionCoordinator::Config& SessionCoordinator::CurrentConfig()
    const noexcept {
  return impl_->config;
}

std::optional<pike::ai::ModelInfo> SessionCoordinator::CurrentModelInfo()
    const {
  return impl_->adapter.ResolveModel(impl_->config.model);
}

ReadModelSubscription SessionCoordinator::Subscribe(
    std::size_t queue_capacity,
    std::function<void(const ReadModelEvent&)> live) {
  return impl_->Subscribe(queue_capacity, std::move(live));
}

ReadModelSubscription::~ReadModelSubscription() { Reset(); }

ReadModelSubscription::ReadModelSubscription(
    ReadModelSubscription&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)),
      alive_(std::move(other.alive_)),
      id_(std::exchange(other.id_, 0)) {}

ReadModelSubscription& ReadModelSubscription::operator=(
    ReadModelSubscription&& other) noexcept {
  if (this != &other) {
    Reset();
    owner_ = std::exchange(other.owner_, nullptr);
    alive_ = std::move(other.alive_);
    id_ = std::exchange(other.id_, 0);
  }
  return *this;
}

void ReadModelSubscription::Reset() noexcept {
  if (owner_ != nullptr) {
    if (const auto live_flag = alive_.lock(); live_flag && *live_flag) {
      owner_->impl_->broker.Unsubscribe(id_);
    }
  }
  owner_ = nullptr;
  alive_.reset();
  id_ = 0;
}

std::vector<ReadModelEvent> ReadModelSubscription::Drain() {
  if (owner_ == nullptr) {
    return {};
  }
  const auto live_flag = alive_.lock();
  if (!live_flag || !*live_flag) {
    owner_ = nullptr;
    id_ = 0;
    return {};
  }
  return owner_->impl_->broker.Drain(id_);
}

bool ReadModelSubscription::overflowed() const {
  if (owner_ == nullptr) {
    return false;
  }
  const auto live_flag = alive_.lock();
  if (!live_flag || !*live_flag) {
    return false;
  }
  return owner_->impl_->broker.Overflowed(id_);
}

}  // namespace pike::session
