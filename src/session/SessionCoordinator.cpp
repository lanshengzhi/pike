#include "SessionCoordinatorImpl.hpp"

#include "CompactionRunner.hpp"
#include "ContextCompaction.hpp"
#include "ConversationHistory.hpp"
#include "GeneratedId.hpp"
#include "JsonlSessionStore.hpp"
#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/BashDetailsWire.hpp"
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

std::string FormatBackgroundJobCompletedMessage(
    const pike::tools::BackgroundJobCompleted& completed) {
  const pike::tools::BackgroundJobSummary& summary = completed.summary;
  const std::optional<std::string_view> sig_name =
      summary.signal_name.has_value()
          ? std::optional<std::string_view>{*summary.signal_name}
          : std::nullopt;
  std::string out =
      "Background job " + summary.job_id + " finished (" +
      pike::tools::bash_kernel::DescribeBashStopStatus(
          summary.execution_stop, summary.exit_code, summary.signal, sig_name) +
      "; wall_time_ms=" + std::to_string(summary.wall_time_ms) + ").\n";
  if (!summary.display_command.empty()) {
    out += "Command: " + summary.display_command + "\n";
  }
  if (summary.spill_path.has_value() && !summary.spill_path->empty()) {
    out += "Output log: " + *summary.spill_path + "\n";
  }
  if (!completed.rendered_output.empty()) {
    out += "\n";
    out += completed.rendered_output;
  }
  return out;
}

std::string FormatBackgroundJobCleanupNote(
    std::span<const pike::tools::BackgroundJobSnapshot> terminated,
    std::string_view reason) {
  std::string out = "Terminated ";
  out += std::to_string(terminated.size());
  out += terminated.size() == 1U ? " running background job ("
                                 : " running background jobs (";
  out += reason;
  out += "); these jobs are no longer running:\n";
  for (const pike::tools::BackgroundJobSnapshot& job : terminated) {
    out += "- " + job.job_id;
    if (!job.display_command.empty()) {
      out += ": " + job.display_command;
    }
    if (job.spill_path.has_value() && !job.spill_path->empty()) {
      out += " (log: " + *job.spill_path + ")";
    }
    out += "\n";
  }
  return out;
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
    const ConversationHistory& history, pike::ai::ModelRuntime& models,
    pike::tools::ToolPipeline& pipeline, SessionCoordinator::Config& config,
    const JsonlSessionStore* store,
    std::unique_ptr<pike::config::ResourceLoader>& resource_loader,
    std::optional<pike::config::ResourceSnapshot>& current_resources) {
  if (const auto info = models.Catalog().ResolveModel(config.model);
      info.has_value()) {
    ApplyModelMetadataToConfig(config, *info);
  }

  const std::optional<std::string> initial_thinking_override =
      detail::InitializeResourcesForReadModel(
          history, pipeline, config, resource_loader, current_resources);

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
  detail::SyncUnknownContextWindowDiagnostic(base.resources, config);
  if (config.mcp_runtime != nullptr) {
    base.mcp_servers = config.mcp_runtime->SnapshotServers();
  }
  base.active_background_jobs = pipeline.ActiveBackgroundJobs();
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
                             std::is_same_v<T, StopBackgroundJob> ||
                             std::is_same_v<T, SetThinkingLevel> ||
                             std::is_same_v<T, SetQueueMode> ||
                             std::is_same_v<T, SetAutoCompaction> ||
                             std::is_same_v<T, SetAutoRetry> ||
                             std::is_same_v<T, UpdateUserSettings> ||
                             std::is_same_v<T, SetSessionName>) {
          return CommandAdmission::kOpenSession;
        } else if constexpr (std::is_same_v<T, SwitchBranch> ||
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
          static_assert(false, "unhandled session command admission");
        }
      },
      command);
}

}  // namespace

SessionCoordinator::Impl::Impl(pike::EventLoop& loop_ref,
                               pike::ai::ModelRuntime& models_ref,
                               pike::tools::ToolPipeline& pipeline_ref,
                               std::unique_ptr<Owned> owned_in,
                               SessionCoordinator::Config cfg)
    : loop(loop_ref),
      models(models_ref),
      pipeline(pipeline_ref),
      user_bash_procs(loop_ref),
      owned(std::move(owned_in)),
      history(owned->history),
      config(std::move(cfg)),
      broker(BuildInitialReadModel(history, models, pipeline, config,
                                   owned->store, resource_loader,
                                   current_resources)) {
  FinishConstruction();
}

void SessionCoordinator::Impl::FinishConstruction() {
  if (config.system_prompt.empty() && !config.system_prompt_sections.empty()) {
    config.system_prompt =
        pike::config::RenderSystemPromptSections(config.system_prompt_sections);
  }
  // A host that pins a working directory but loads a session recorded in
  // another directory follows the session's cwd.
  if (const std::string& cwd = broker.State().cwd;
      !config.user_bash_working_directory.empty() && !cwd.empty() &&
      cwd != config.user_bash_working_directory) {
    SyncRuntimeWorkspace(cwd);
  }
  const auto weak = lifetime.Weak();
  catalog_subscription = models.Catalog().SubscribeUpdated([weak]() {
    if (Impl* self = weak.Get()) {
      self->OnCatalogUpdated();
    }
  });
  AttachPipelineObservers();
  SyncActiveToolsFromHistory();
}

void SessionCoordinator::Impl::SyncRuntimeWorkspace(std::string_view cwd) {
  config.user_bash_working_directory = std::string{cwd};
  pipeline.UpdateWorkspaceRoot(std::string{cwd});
}

void SessionCoordinator::Impl::Publish(ReadModelPatchPayload payload) {
  broker.Publish(std::move(payload));
}

pike::tools::ToolBatchContext SessionCoordinator::Impl::BeginToolBatch() {
  pending_tools_added.clear();
  const std::optional<pike::ai::ModelInfo> info =
      models.Catalog().ResolveModel(config.model);
  return pike::tools::ToolBatchContext{
      .bash_session_env = BuildBashSessionEnv(),
      .supports_image_input = info.has_value() && info->SupportsImageInput(),
  };
}

std::vector<pike::ai::ToolSchema>
SessionCoordinator::Impl::TakePendingToolsAdded() {
  std::vector<pike::ai::ToolSchema> added = std::move(pending_tools_added);
  pending_tools_added.clear();
  return added;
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
}

void SessionCoordinator::Impl::AttachPipelineObservers() {
  const auto weak = lifetime.Weak();
  pipeline.SetExecutionObserver(
      [weak](const pike::tools::ToolCallRequest& call,
             pike::tools::ToolPipeline::ExecutionPhase phase) {
        Impl* self = weak.Get();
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
  pipeline.SetOutputObserver([weak](const pike::tools::ToolOutputChunk& chunk) {
    Impl* self = weak.Get();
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
  pipeline.SetProgressObserver(
      [weak](const pike::tools::ToolProgressUpdate& update) {
        Impl* self = weak.Get();
        if (self == nullptr ||
            self->broker.State().status == SessionStatus::kClosed) {
          return;
        }
        self->Publish(ToolProgressUpdated{
            .tool_call_id = update.tool_call_id,
            .progress_json = update.progress_json,
        });
      });
  pipeline.SetToolsActivatedObserver(
      [weak](const std::vector<pike::ai::ToolSchema>& added) {
        Impl* self = weak.Get();
        if (self == nullptr || added.empty()) {
          return;
        }
        for (const pike::ai::ToolSchema& schema : added) {
          self->pending_tools_added.push_back(schema);
        }
      });
  pipeline.SetBackgroundJobStartedObserver(
      [weak](const pike::tools::BackgroundJobSnapshot& snap) {
        Impl* self = weak.Get();
        if (self == nullptr ||
            self->broker.State().status == SessionStatus::kClosed) {
          return;
        }
        self->Publish(BackgroundJobStarted{.job = snap});
      });
  pipeline.SetBackgroundJobCompletedObserver(
      [weak](const pike::tools::BackgroundJobCompleted& completed) {
        Impl* self = weak.Get();
        if (self == nullptr) {
          return;
        }
        self->HandleBackgroundJobCompleted(completed);
      });
}

void SessionCoordinator::Impl::EnqueueSyntheticFollowUp(
    std::string kind, std::string text, std::string details_json) {
  std::vector<QueuedPrompt> queued = broker.State().queued_prompts;
  queued.push_back(QueuedPrompt{
      .id = next_queued_prompt_id++,
      .delivery = PromptDelivery::kFollowUp,
      .text = text,
      .raw_text = std::move(text),
      .synthetic = true,
      .synthetic_kind = std::move(kind),
      .details_json = std::move(details_json),
  });
  PublishQueue(std::move(queued));
}

void SessionCoordinator::Impl::HandleBackgroundJobCompleted(
    const pike::tools::BackgroundJobCompleted& completed) {
  const auto weak = lifetime.Weak();
  const pike::tools::BackgroundJobSummary& summary = completed.summary;
  Publish(BackgroundJobFinished{.job = summary});
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed) {
    return;
  }
  // Explicit stop requests (via `bash_stop` tool or operator
  // `StopBackgroundJob`) already report their terminal status directly and do
  // not trigger an automatic synthetic wakeup turn.
  if (summary.stopped_by_request) {
    return;
  }

  // Strictly bypass ExpandUserPrompt so command text or output containing
  // `/slash` or template syntax is never expanded.
  std::string body = FormatBackgroundJobCompletedMessage(completed);
  if (broker.State().turn_settled() && !HasActiveWork()) {
    last_run_error.reset();
    const std::string label =
        "[background job " + summary.job_id + " completed]";
    Publish(PromptAdmitted{.prompt = label, .synthetic = true});
    if (!weak.Alive()) {
      return;
    }
    StartSyntheticPromptRun(RuntimeContextDeltaRecord{
        .kind = "background_job_completed",
        .content = std::move(body),
        .timestamp_ms = detail::NowMs(),
        .details_json = summary.details_json,
    });
    return;
  }

  EnqueueSyntheticFollowUp("background_job_completed", std::move(body),
                           summary.details_json);
}

void SessionCoordinator::Impl::MaybeStartNextQueuedPrompt() {
  const auto weak = lifetime.Weak();
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed ||
      active_run != nullptr || HasActiveWork() ||
      broker.State().queued_prompts.empty()) {
    return;
  }
  std::vector<QueuedPrompt> queued = broker.State().queued_prompts;
  QueuedPrompt next = std::move(queued.front());
  queued.erase(queued.begin());
  PublishQueue(std::move(queued));
  if (!weak.Alive() || broker.State().status == SessionStatus::kClosed ||
      active_run != nullptr || HasActiveWork()) {
    return;
  }
  last_run_error.reset();
  if (next.synthetic) {
    const std::string kind = next.synthetic_kind.empty()
                                 ? std::string{"background_job_completed"}
                                 : std::move(next.synthetic_kind);
    const std::string label = kind == "background_job_completed"
                                  ? std::string{"[background job completed]"}
                                  : ("[" + kind + "]");
    Publish(PromptAdmitted{.prompt = label, .synthetic = true});
    if (!weak.Alive()) {
      return;
    }
    StartSyntheticPromptRun(RuntimeContextDeltaRecord{
        .kind = kind,
        .content = std::move(next.text),
        .timestamp_ms = detail::NowMs(),
        .details_json = std::move(next.details_json),
    });
    return;
  }
  Publish(PromptAdmitted{.prompt = next.text});
  if (!weak.Alive()) {
    return;
  }
  StartPromptRun(next.text, std::move(next.images));
}

pike::tools::BashSessionEnv SessionCoordinator::Impl::BuildBashSessionEnv()
    const {
  const std::optional<pike::ai::ModelInfo> info =
      models.Catalog().ResolveModel(config.model);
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
    const SubmitPrompt& command) {
  if (broker.State().queued_prompts.size() >= config.max_queued_prompts) {
    return Fail(ErrorCode::kInvalidArgument, "prompt queue is full");
  }
  std::vector<QueuedPrompt> queued = broker.State().queued_prompts;
  queued.push_back(QueuedPrompt{
      .id = next_queued_prompt_id++,
      .delivery = command.delivery,
      .text = ExpandUserPrompt(command.prompt),
      .raw_text = command.prompt,
      .images = command.images,
  });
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
    const SubmitPrompt& command) {
  if (command.reject_if_busy &&
      (HasActiveWork() || !broker.State().queued_prompts.empty())) {
    return Fail(ErrorCode::kBusy, "Prompt already in progress");
  }
  if (broker.State().status == SessionStatus::kRunning) {
    return EnqueuePrompt(command);
  }
  const std::string expanded = ExpandUserPrompt(command.prompt);
  last_run_error.reset();
  Publish(PromptAdmitted{.prompt = expanded});
  StartPromptRun(expanded, command.images);
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSwitchModel(
    const SwitchModel& command) {
  const auto catalog = models.Catalog();
  const std::optional<pike::ai::ModelInfo> previous_info =
      catalog.ResolveModel(config.model);
  const std::optional<pike::ai::ModelInfo> selected_info =
      catalog.ResolveModel(command.model);
  if (previous_info.has_value() && !selected_info.has_value()) {
    return Fail(ErrorCode::kNotFound,
                "model '" + command.model +
                    "' has no resolvable metadata in the active model catalog");
  }
  PIKE_ASSIGN_OR_RETURN(const auto selected,
                        catalog.SelectModel(command.model));
  config.model = command.model;
  const std::optional<pike::ai::ModelInfo>& effective_info =
      selected.has_value() ? selected : selected_info;
  if (effective_info.has_value()) {
    ApplyModelMetadataToConfig(config, *effective_info);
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
  PublishUnknownContextDiagnosticIfChanged();
  return Ok();
}

namespace {

bool IsProviderReadyForModel(
    const pike::ai::ModelRuntime::ConstCatalogView& catalog,
    std::string_view provider, bool is_mock) {
  if (is_mock || provider.empty()) {
    return true;
  }
  const auto st = catalog.FindProvider(provider);
  return !st.has_value() || st->ready;
}

std::string SelectFallbackModelKey(
    const pike::ai::ModelRuntime::ConstCatalogView& catalog,
    std::span<const pike::ai::ModelInfo> available, bool is_mock) {
  if (!available.empty()) {
    if (const auto sel = catalog.ResolveSelection(pike::ai::SelectionSpec{});
        sel.has_value() && !sel->model_key.empty() &&
        IsProviderReadyForModel(catalog, sel->provider, is_mock)) {
      return sel->model_key;
    }
    for (const pike::ai::ModelInfo& m : available) {
      if (m.kind == pike::ai::ModelKind::kChat) {
        return (!is_mock && !m.provider.empty()) ? (m.provider + "/" + m.id)
                                                 : m.id;
      }
    }
    return {};
  }
  if (is_mock) {
    return {};
  }
  const std::string def_model = catalog.DefaultModel();
  if (def_model.empty()) {
    return {};
  }
  const auto info = catalog.ResolveModel(def_model);
  if (!info.has_value() || info->provider.empty()) {
    return {};
  }
  const auto st = catalog.FindProvider(info->provider);
  return (st.has_value() && st->ready) ? def_model : std::string{};
}

}  // namespace

void SessionCoordinator::Impl::OnCatalogUpdated() {
  if (broker.State().status == SessionStatus::kClosed) {
    return;
  }
  const auto catalog = models.Catalog();
  const bool is_mock = models.Inference().IsMock();
  const std::vector<pike::ai::ModelInfo> available = catalog.AvailableModels();

  if (is_mock && available.empty()) {
    RefreshModelMetadata();
    return;
  }

  const std::optional<pike::ai::ModelInfo> resolved =
      !config.model.empty() ? catalog.ResolveModel(config.model) : std::nullopt;
  const bool active_still_valid =
      resolved.has_value() &&
      IsProviderReadyForModel(catalog, resolved->provider, is_mock);

  if (active_still_valid || HasActiveWork()) {
    RefreshModelMetadata();
    return;
  }

  if (std::string fallback_key =
          SelectFallbackModelKey(catalog, available, is_mock);
      !fallback_key.empty()) {
    (void)SubmitSwitchModel(SwitchModel{.model = std::move(fallback_key)});
    return;
  }
  ClearActiveModel();
}

void SessionCoordinator::Impl::RefreshModelMetadata() {
  if (broker.State().status == SessionStatus::kClosed || config.model.empty()) {
    return;
  }
  const std::optional<pike::ai::ModelInfo> info =
      models.Catalog().ResolveModel(config.model);
  if (info.has_value()) {
    const std::string prev_provider = config.provider;
    ApplyModelMetadataToConfig(config, *info);
    if (config.provider != prev_provider) {
      Publish(SessionSettingsChanged{.provider = config.provider});
    }
  } else {
    config.compaction.context_window_tokens = 0;
  }
  PublishUnknownContextDiagnosticIfChanged();
}

void SessionCoordinator::Impl::ClearActiveModel() {
  if (broker.State().status == SessionStatus::kClosed) {
    return;
  }
  const bool changed = !config.model.empty() || !config.provider.empty() ||
                       !broker.State().model.empty() ||
                       !broker.State().provider.empty();
  config.model.clear();
  config.provider.clear();
  config.compaction.context_window_tokens = 0;
  if (changed) {
    Publish(SessionSettingsChanged{
        .provider = std::string{},
        .model = std::string{},
    });
  }
  PublishUnknownContextDiagnosticIfChanged();
}

Result<std::optional<SessionCoordinator::ModelCycleResult>>
SessionCoordinator::Impl::CycleModel(bool backward) {
  if (broker.State().status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  if (HasActiveWork()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot execute command while work is active");
  }
  const auto& snap = broker.State();
  const std::string_view active_id = !snap.model.empty()
                                         ? std::string_view{snap.model}
                                         : std::string_view{config.model};
  const pike::ai::ThinkingLevel active_thinking =
      pike::ai::ParseThinkingLevel(snap.thinking_level)
          .value_or(config.thinking);
  const std::optional<pike::ai::ModelCyclePlan> plan =
      models.Catalog().PlanModelCycle(active_id, active_thinking, backward);
  if (!plan.has_value()) {
    return std::optional<SessionCoordinator::ModelCycleResult>{std::nullopt};
  }
  PIKE_TRY(SubmitSwitchModel(SwitchModel{.model = plan->model_key}));
  if (plan->set_thinking.has_value()) {
    PIKE_TRY(
        SubmitSetThinkingLevel(SetThinkingLevel{.level = *plan->set_thinking}));
  }
  return std::optional<SessionCoordinator::ModelCycleResult>{
      SessionCoordinator::ModelCycleResult{
          .model = plan->model,
          .thinking_level = plan->effective_thinking,
          .is_scoped = plan->is_scoped,
      }};
}

Result<std::optional<pike::ai::ThinkingLevel>>
SessionCoordinator::Impl::CycleThinkingLevel() {
  if (broker.State().status == SessionStatus::kClosed) {
    return Fail(ErrorCode::kInvalidArgument, "session is closed");
  }
  const auto& snap = broker.State();
  const std::string_view active_id = !snap.model.empty()
                                         ? std::string_view{snap.model}
                                         : std::string_view{config.model};
  const pike::ai::ThinkingLevel active_thinking =
      pike::ai::ParseThinkingLevel(snap.thinking_level)
          .value_or(config.thinking);
  const std::optional<pike::ai::ThinkingLevel> next =
      models.Catalog().PlanThinkingCycle(active_id, active_thinking);
  if (!next.has_value()) {
    return std::optional<pike::ai::ThinkingLevel>{std::nullopt};
  }
  PIKE_TRY(SubmitSetThinkingLevel(SetThinkingLevel{.level = *next}));
  return next;
}

Result<void> SessionCoordinator::Impl::SubmitSetThinkingLevel(
    const SetThinkingLevel& command) {
  pike::ai::ThinkingLevel effective = command.level;
  if (const auto info = models.Catalog().ResolveModel(config.model);
      info.has_value()) {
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

CompactionConfig SessionCoordinator::Impl::EffectiveCompactionConfig() const {
  std::string provider = config.provider;
  std::string model_id = config.model;
  if (const auto info = models.Catalog().ResolveModel(config.model);
      info.has_value()) {
    if (!info->provider.empty()) {
      provider = info->provider;
    }
    if (!info->id.empty()) {
      model_id = info->id;
    }
  }
  return config.compaction.ResolvedForModel(provider, model_id);
}

pike::ai::PromptCacheScope SessionCoordinator::Impl::EffectivePromptCacheScope()
    const {
  return models.Catalog().PromptCacheScopeFor(config.model, config.provider);
}

Result<void> SessionCoordinator::Impl::SubmitCompact(
    const CompactSession& command) {
  const auto weak = lifetime.Weak();
  Publish(CompactionStarted{
      .reason = "manual",
      .error_code = {},
      .compaction_attempt = 1,
  });
  if (!weak.Alive()) {
    return Ok();
  }

  auto sync_result = std::make_shared<std::optional<Result<void>>>();
  const std::uint64_t gen = active_compact.Begin();

  auto task = RunCompactionCommit(
      EffectiveCompactionConfig(), history, models.Inference(),
      CompactionRunSpec{
          .reason = "manual",
          .model = config.model,
          .system_prompt = config.system_prompt,
          .fallback_tools = pipeline.ToolSchemas(),
          .custom_instructions = command.instructions,
          .force = false,
          .will_retry_on_success = false,
          .nothing_to_compact_error =
              "nothing to compact: the active context already fits the "
              "keep-recent budget",
      },
      [weak]() { return weak.Alive(); },
      [this](const ConversationRecord& rec) -> pike::Status {
        PIKE_TRY(CommitRecord(rec));
        return pike::Ok();
      },
      [this](ReadModelPatchPayload payload) { Publish(std::move(payload)); },
      active_compact.cancel.Token());

  pike::AsyncOp op = pike::StartTask(
      loop, std::move(task), [weak, sync_result, gen](Result<bool> outcome) {
        Impl* self = weak.Get();
        if (self == nullptr) {
          return;
        }
        self->active_compact.Clear(gen);
        if (!outcome.has_value()) {
          *sync_result = std::unexpected(std::move(outcome.error()));
        } else {
          *sync_result = Ok();
        }
        self->MaybeStartNextQueuedPrompt();
      });
  if (!weak.Alive()) {
    return Ok();
  }
  if (auto& res = *sync_result; res.has_value()) {
    active_compact.Clear(gen);
    return std::move(*res);
  }
  active_compact.AttachOp(gen, std::move(op));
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

Result<void> SessionCoordinator::Impl::SubmitStopBackgroundJob(
    const StopBackgroundJob& command) {
  const auto weak = lifetime.Weak();
  if (!command.job_id.empty()) {
    bool found = false;
    for (const pike::tools::BackgroundJobSnapshot& snap :
         pipeline.ActiveBackgroundJobs()) {
      if (snap.job_id == command.job_id) {
        found = true;
        break;
      }
    }
    if (!found) {
      return Fail(ErrorCode::kNotFound,
                  "unknown background job '" + command.job_id + "'");
    }
    const std::uint64_t stop_id = next_bg_stop_id++;
    auto done = std::make_shared<bool>(false);
    pike::AsyncOp op = pike::StartTask(
        loop, pipeline.StopBackgroundJob(command.job_id),
        [weak, stop_id,
         done](pike::Result<pike::tools::BackgroundJobCompleted> /*res*/) {
          *done = true;
          if (Impl* self = weak.Get()) {
            self->active_bg_stop_ops.erase(stop_id);
          }
        });
    if (!*done && weak.Alive()) {
      active_bg_stop_ops.emplace(stop_id, std::move(op));
    }
    return Ok();
  }

  if (!pipeline.HasActiveBackgroundJobs()) {
    return Ok();
  }
  const std::uint64_t stop_id = next_bg_stop_id++;
  auto done = std::make_shared<bool>(false);
  pike::AsyncOp op = pike::StartTask(
      loop, pipeline.StopAllBackgroundJobs(),
      [weak, stop_id,
       done](std::vector<pike::tools::BackgroundJobCompleted> /*res*/) {
        *done = true;
        if (Impl* self = weak.Get()) {
          self->active_bg_stop_ops.erase(stop_id);
        }
      });
  if (!*done && weak.Alive()) {
    active_bg_stop_ops.emplace(stop_id, std::move(op));
  }
  return Ok();
}

void SessionCoordinator::Impl::TerminateBackgroundJobsForLeave(
    std::string_view reason, bool publish_patches) {
  const auto weak = lifetime.Weak();
  auto pending_stops = std::move(active_bg_stop_ops);
  active_bg_stop_ops.clear();
  for (auto& [_, op] : pending_stops) {
    op.Cancel();
  }
  if (publish_patches && !weak.Alive()) {
    return;
  }

  const std::vector<pike::tools::BackgroundJobSnapshot> terminated =
      pipeline.TerminateAllBackgroundJobsForTeardown(/*reset_ids=*/true);
  if (terminated.empty() || (publish_patches && !weak.Alive())) {
    return;
  }

  RuntimeContextDeltaRecord note{
      .kind = "background_job_cleanup",
      .content = FormatBackgroundJobCleanupNote(terminated, reason),
      .timestamp_ms = detail::NowMs(),
  };

  if (publish_patches) {
    for (const pike::tools::BackgroundJobSnapshot& job : terminated) {
      Publish(BackgroundJobFinished{
          .job =
              pike::tools::BackgroundJobSummary{
                  .job_id = job.job_id,
                  .tool_call_id = job.tool_call_id,
                  .display_command = job.display_command,
                  .execution_stop = "aborted",
                  .success = false,
                  .stopped_by_request = true,
                  .spill_path = job.spill_path,
              },
      });
      if (!weak.Alive()) {
        return;
      }
    }
    (void)CommitRecord(ConversationRecord{std::move(note)});
  } else {
    (void)history.Append(ConversationRecord{std::move(note)});
  }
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
  const auto weak = lifetime.Weak();
  auto done = std::make_shared<bool>(false);
  std::string cmd_copy = command.command;
  const bool exclude_from_context = command.exclude_from_context;
  std::optional<std::string> req_id = command.request_id;
  auto spawned = user_bash_procs.Spawn(
      {"/bin/sh", "-c", command.command}, std::move(spawn),
      [weak, done, req_id = std::move(req_id)](pike::ProcDriver::Stream stream,
                                               std::string_view data) {
        Impl* self = weak.Get();
        if (self == nullptr || *done || data.empty()) {
          return;
        }
        self->Publish(UserBashOutputDelta{
            .request_id = req_id,
            .stream = stream == pike::ProcDriver::Stream::kStderr
                          ? ReadToolStream::kStderr
                          : ReadToolStream::kStdout,
            .text = std::string{data},
        });
      },
      [weak, done, cmd = cmd_copy, exclude_from_context,
       request_id = command.request_id](
          pike::OpId op, const pike::ProcDriver::Outcome& outcome) {
        Impl* self = weak.Get();
        if (self == nullptr || *done) {
          return;
        }
        *done = true;
        if (self->active_user_bash_op.has_value() &&
            *self->active_user_bash_op == op) {
          self->active_user_bash_op.reset();
          self->active_user_bash_cancel = {};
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
        const auto committed = self->CommitRecord(ConversationRecord{record});
        self = weak.Get();
        if (self == nullptr) {
          return;
        }
        self->Publish(UserBashFinished{
            .request_id = request_id,
            .record = std::move(record),
            .persist_error = committed.has_value() ? std::string{}
                                                   : committed.error().message,
        });
        if (Impl* live = weak.Get()) {
          live->MaybeStartNextQueuedPrompt();
        }
      });
  if (!spawned.has_value()) {
    return std::unexpected(spawned.error());
  }
  const pike::OpId op = *spawned;
  active_user_bash_op = op;
  active_user_bash_cancel = [weak, done, op, cmd = std::move(cmd_copy),
                             exclude_from_context,
                             request_id = command.request_id]() {
    Impl* self = weak.Get();
    if (self == nullptr || *done) {
      return;
    }
    *done = true;
    if (self->active_user_bash_op.has_value() &&
        *self->active_user_bash_op == op) {
      self->active_user_bash_op.reset();
    }
    (void)self->user_bash_procs.Cancel(op);
    UserBashRecord record{
        .command = cmd,
        .output = "Operation aborted",
        .exit_code = -1,
        .success = false,
        .cancelled = true,
        .exclude_from_context = exclude_from_context,
        .timestamp_ms = detail::NowMs(),
    };
    const auto committed = self->CommitRecord(ConversationRecord{record});
    self = weak.Get();
    if (self == nullptr) {
      return;
    }
    self->Publish(UserBashFinished{
        .request_id = request_id,
        .record = std::move(record),
        .persist_error =
            committed.has_value() ? std::string{} : committed.error().message,
    });
    if (Impl* live = weak.Get()) {
      live->MaybeStartNextQueuedPrompt();
    }
  };
  return Ok();
}

bool SessionCoordinator::Impl::HasActiveWork() const noexcept {
  return broker.State().status == SessionStatus::kRunning ||
         active_user_bash_op.has_value() || active_compact.active ||
         active_branch_summary.active || active_reload_in_flight ||
         active_mcp_in_flight;
}

Result<void> SessionCoordinator::Impl::SubmitInterruptRun() {
  const auto weak = lifetime.Weak();
  if (active_user_bash_cancel) {
    auto cancel_fn = std::move(active_user_bash_cancel);
    active_user_bash_cancel = {};
    cancel_fn();
    if (!weak.Alive()) {
      return Ok();
    }
  } else if (active_user_bash_op.has_value()) {
    const pike::OpId op = *active_user_bash_op;
    active_user_bash_op.reset();
    (void)user_bash_procs.Cancel(op);
  }
  active_compact.Cancel();
  if (!weak.Alive()) {
    return Ok();
  }
  active_branch_summary.Cancel();
  if (!weak.Alive()) {
    return Ok();
  }
  CancelInFlightMcpWork();
  if (!weak.Alive() || broker.State().status != SessionStatus::kRunning) {
    return Ok();
  }
  Publish(InterruptRequested{});
  if (!weak.Alive()) {
    return Ok();
  }
  CancelActiveRun();
  if (!weak.Alive()) {
    return Ok();
  }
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
  active_branch_summary.Cancel();
  const std::string previous_leaf{history.active_cursor()};

  auto complete_switch =
      [this, target_id = value.record_id, previous_leaf](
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
    return Ok();
  };

  if (!value.generate_summary || !value.summary.empty()) {
    return complete_switch(value.summary, std::nullopt);
  }

  auto sync_result = std::make_shared<std::optional<Result<void>>>();
  const auto weak = lifetime.Weak();
  const std::uint64_t gen = active_branch_summary.Begin();

  auto task = ContextCompaction{config.compaction}.SummarizeBranch(
      history, models.Inference(),
      BranchSummaryRequest{
          .model = config.model,
          .old_leaf_id = previous_leaf,
          .target_id = value.record_id,
          .custom_instructions = value.summary_instructions,
          .reserve_tokens =
              broker.State()
                  .resources.settings.tui.branch_summary.reserve_tokens,
      },
      active_branch_summary.cancel.Token());

  pike::AsyncOp op = pike::StartTask(
      loop, std::move(task),
      [weak, sync_result, gen, complete_switch = std::move(complete_switch)](
          Result<std::optional<BranchSummaryResult>> outcome) mutable {
        Impl* self = weak.Get();
        if (self == nullptr) {
          return;
        }
        self->active_branch_summary.Clear(gen);
        if (!outcome.has_value()) {
          if (outcome.error().code != ErrorCode::kCancelled) {
            self->last_run_error = outcome.error();
          }
          *sync_result = std::unexpected(std::move(outcome.error()));
          self->MaybeStartNextQueuedPrompt();
          return;
        }
        auto done_res = outcome->has_value()
                            ? complete_switch(std::move((*outcome)->summary),
                                              std::move((*outcome)->usage))
                            : complete_switch({}, std::nullopt);
        self = weak.Get();
        if (self == nullptr) {
          return;
        }
        if (!done_res.has_value()) {
          self->last_run_error = done_res.error();
        }
        *sync_result = std::move(done_res);
        self->MaybeStartNextQueuedPrompt();
      });
  if (!weak.Alive()) {
    return Ok();
  }
  if (auto& res = *sync_result; res.has_value()) {
    active_branch_summary.Clear(gen);
    return std::move(*res);
  }
  active_branch_summary.AttachOp(gen, std::move(op));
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
  const auto weak = lifetime.Weak();
  TerminateBackgroundJobsForLeave("session_closed", /*publish_patches=*/true);
  if (!weak.Alive()) {
    return Ok();
  }
  Publish(SessionClosed{});
  return Ok();
}

Result<void> SessionCoordinator::Impl::Submit(const SessionCommand& command) {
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
      [this](const auto& value) -> Result<void> {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, SubmitPrompt>) {
          return SubmitPromptRun(value);
        } else if constexpr (std::is_same_v<T, InterruptRun>) {
          return SubmitInterruptRun();
        } else if constexpr (std::is_same_v<T, SwitchBranch>) {
          return SubmitSwitchBranch(value);
        } else if constexpr (std::is_same_v<T, RunUserBash>) {
          return SubmitUserBash(value);
        } else if constexpr (std::is_same_v<T, AbortUserBash>) {
          return SubmitAbortUserBash();
        } else if constexpr (std::is_same_v<T, StopBackgroundJob>) {
          return SubmitStopBackgroundJob(value);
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
            std::vector<QueuedPrompt> remaining;
            for (const QueuedPrompt& qp : broker.State().queued_prompts) {
              if (qp.synthetic) {
                remaining.push_back(qp);
              }
            }
            if (remaining.size() != broker.State().queued_prompts.size()) {
              PublishQueue(std::move(remaining));
            }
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
          static_assert(false, "unhandled session command variant");
        }
      },
      command);
}

ReadModelSubscription SessionCoordinator::Impl::Subscribe(
    std::function<void(const ReadModelEvent&)> live) {
  const std::uint64_t id = broker.Subscribe(std::move(live));
  return ReadModelSubscription{coordinator_lifetime.Weak(), id};
}

SessionCoordinator::SessionCoordinator(PassKey, std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {
  impl_->coordinator_lifetime.Reset(this);
}

SessionCoordinator::~SessionCoordinator() {
  impl_->coordinator_lifetime.Invalidate();
  impl_->host_lifetime.Invalidate();
  impl_->lifetime.Invalidate();
  impl_->catalog_subscription.Reset();
  impl_->pipeline.SetBackgroundJobStartedObserver({});
  impl_->pipeline.SetBackgroundJobCompletedObserver({});
  impl_->TerminateBackgroundJobsForLeave("session_teardown",
                                         /*publish_patches=*/false);
  impl_->ShutdownActiveRun();
  impl_->active_compact.Cancel();
  impl_->active_branch_summary.Cancel();
  impl_->CancelInFlightMcpWork();
  (void)impl_->user_bash_procs.CancelAll();
}

Result<void> SessionCoordinator::Submit(const SessionCommand& command) {
  return impl_->Submit(command);
}

bool SessionCoordinator::HasActiveWork() const noexcept {
  return impl_->HasActiveWork();
}

bool SessionCoordinator::turn_settled() const noexcept {
  return impl_->broker.State().turn_settled();
}

bool SessionCoordinator::has_active_background_jobs() const noexcept {
  return impl_->broker.State().has_active_background_jobs() ||
         impl_->pipeline.HasActiveBackgroundJobs();
}

bool SessionCoordinator::quiescent() const noexcept {
  return turn_settled() && !has_active_background_jobs();
}

std::optional<pike::Error> SessionCoordinator::LastRunError() const {
  return impl_->last_run_error;
}

const ReadModelBase& SessionCoordinator::Snapshot() const noexcept {
  return impl_->broker.State();
}

std::optional<pike::ai::ModelInfo> SessionCoordinator::CurrentModelInfo()
    const {
  return impl_->models.Catalog().ResolveModel(impl_->config.model);
}

Result<std::optional<SessionCoordinator::ModelCycleResult>>
SessionCoordinator::CycleModel(bool backward) {
  return impl_->CycleModel(backward);
}

Result<std::optional<pike::ai::ThinkingLevel>>
SessionCoordinator::CycleThinkingLevel() {
  return impl_->CycleThinkingLevel();
}

ReadModelSubscription SessionCoordinator::Subscribe(
    std::function<void(const ReadModelEvent&)> live) {
  return impl_->Subscribe(std::move(live));
}

ReadModelSubscription::~ReadModelSubscription() { Reset(); }

ReadModelSubscription::ReadModelSubscription(
    ReadModelSubscription&& other) noexcept
    : owner_(std::move(other.owner_)), id_(std::exchange(other.id_, 0)) {
  other.owner_ = {};
}

ReadModelSubscription& ReadModelSubscription::operator=(
    ReadModelSubscription&& other) noexcept {
  if (this != &other) {
    Reset();
    owner_ = std::move(other.owner_);
    other.owner_ = {};
    id_ = std::exchange(other.id_, 0);
  }
  return *this;
}

void ReadModelSubscription::Reset() noexcept {
  if (SessionCoordinator* owner = owner_.Get()) {
    owner->impl_->broker.Unsubscribe(id_);
  }
  owner_ = {};
  id_ = 0;
}

}  // namespace pike::session
