#include "SessionCoordinatorImpl.hpp"

#include "CodemodeStoreState.hpp"
#include "CompactionRunner.hpp"
#include "ContextCompaction.hpp"
#include "ConversationHistory.hpp"
#include "GeneratedId.hpp"
#include "JournalWriter.hpp"
#include "pike/ai/ProviderAdapter.hpp"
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
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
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
  switch (mode) {
    case pike::config::QueueDeliveryMode::kOneAtATime:
      return "one-at-a-time";
    case pike::config::QueueDeliveryMode::kAll:
      return "all";
  }
  return "one-at-a-time";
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
    const JournalWriter* journal,
    std::unique_ptr<pike::config::ResourceLoader>& resource_loader,
    std::optional<pike::config::ResourceSnapshot>& current_resources) {
  if (const auto info = adapter.ResolveModel(config.model); info.has_value()) {
    ApplyModelMetadataToConfig(config, *info);
  }

  const std::optional<std::string> initial_thinking_override =
      detail::InitializeResourcesForReadModel(
          history, pipeline, config, resource_loader, current_resources);

  const SessionContextSettings ctx = history.ContextSettings();
  ReadModelBase base;
  base.session_id = std::string{history.session_id()};
  base.session_timestamp = history.header().timestamp;
  base.session_file = std::string{history.session_file()};
  base.session_dir =
      journal != nullptr ? std::string{journal->session_dir()} : std::string{};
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
  base.persisted = journal != nullptr ? journal->is_persisted() : false;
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
          static_assert(kAlwaysFalse<T>, "unhandled session command admission");
        }
      },
      command);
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
      history(history_ref),
      config(std::move(cfg)),
      broker(BuildInitialReadModel(history, adapter, pipeline, config, nullptr,
                                   resource_loader, current_resources),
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
      owned(std::move(owned_in)),
      history(owned->history),
      config(std::move(cfg)),
      broker(BuildInitialReadModel(history, adapter, pipeline, config,
                                   &owned->journal, resource_loader,
                                   current_resources),
             config.subscription_capacity) {
  FinishConstruction();
}

void SessionCoordinator::Impl::FinishConstruction() {
  AttachPipelineObservers();
  SyncActiveToolsFromHistory();
}

pike::tools::ToolBatchContext SessionCoordinator::Impl::BeginToolBatch() {
  pending_tools_added.clear();
  return pike::tools::ToolBatchContext{
      .bash_session_env = BuildBashSessionEnv(),
      .codemode_store_json = BuildCodemodeStoreJson(history),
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
  gate = std::make_shared<ObserverGate>(ObserverGate{this});
  const std::shared_ptr<ObserverGate> gate_ref = gate;
  adapter.SetSessionAffinity(broker.State().session_id);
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
}

pike::tools::BashSessionEnv SessionCoordinator::Impl::BuildBashSessionEnv()
    const {
  const std::optional<pike::ai::ModelInfo> info =
      adapter.ResolveModel(config.model);
  pike::tools::BashSessionEnv env;
  env.session_id = std::string{history.session_id()};
  env.session_file = std::string{history.session_file()};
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
    const auto* sys = std::get_if<SystemMessageRecord>(&entry->record);
    if (sys == nullptr || sys->tools_added.empty()) {
      continue;
    }
    for (const pike::ai::ToolSchema& schema : sys->tools_added) {
      if (!schema.name.empty()) {
        to_activate.push_back(schema.name);
      }
    }
  }
  pipeline.SyncPromotedTools(to_activate);
}

Result<std::string> SessionCoordinator::Impl::CommitRecord(
    const ConversationRecord& record) {
  const std::size_t before_count = history.entries().size();
  const std::string before_file = broker.State().session_file;
  PIKE_ASSIGN_OR_RETURN(const std::string id, history.Append(record));
  const std::string after_file{history.session_file()};
  if (after_file != before_file) {
    Publish(SessionSettingsChanged{.session_file = after_file});
  }
  // If a pending explicit session name was auto-flushed as an extra preceding
  // SessionInfoRecord, publish every newly appended entry in order.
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
  return id;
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
  if (broker.State().status == SessionStatus::kRunning || command.queue_only) {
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
  spawn.env_unset = {"PIKE_SESSION_ID", "PIKE_SESSION_FILE", "PIKE_MODEL",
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
         static_cast<bool>(active_compact_cancel) || active_reload_in_flight ||
         active_mcp_in_flight;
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
  CancelInFlightMcpWork();
  if (broker.State().status != SessionStatus::kRunning) {
    return Ok();
  }
  Publish(InterruptRequested{});
  CancelActiveRun();
  (void)adapter.CancelActive();
  (void)pipeline.CancelActive();
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSwitchBranch(
    const SwitchBranch& value) {
  const std::string previous_leaf{history.active_cursor()};
  if (value.record_id.empty()) {
    history.ResetCursor();
  } else {
    PIKE_TRY(history.Fork(value.record_id));
  }
  Publish(BranchSwitched{
      .active_cursor = std::string{history.active_cursor()},
      .lineage = detail::ProjectLineage(history.LineageIds()),
  });
  SyncActiveToolsFromHistory();
  if (!value.summary.empty()) {
    BranchSummaryRecord rec{
        .summary = value.summary,
        .source_branch_id = std::string{history.session_id()},
        .source_record_id =
            previous_leaf.empty() ? std::string{"root"} : previous_leaf,
    };
    PIKE_TRY(CommitRecord(ConversationRecord{std::move(rec)}));
  }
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
  impl_->CancelActiveRun();
  if (impl_->active_compact_cancel) {
    auto cancel_fn = std::move(impl_->active_compact_cancel);
    impl_->active_compact_cancel = {};
    cancel_fn();
  }
  impl_->CancelInFlightMcpWork();
  (void)impl_->user_bash_procs.CancelAll();
  impl_->gate->owner = nullptr;
}

Result<void> SessionCoordinator::Submit(const SessionCommand& command) {
  return impl_->Submit(command);
}

bool SessionCoordinator::HasActiveWork() const noexcept {
  return impl_->HasActiveWork();
}

std::optional<pike::Error> SessionCoordinator::LastRunError() const {
  return impl_->last_run_error;
}

ReadModelBase SessionCoordinator::Snapshot() const {
  return impl_->broker.State();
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
