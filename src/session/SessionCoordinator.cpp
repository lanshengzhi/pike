#include "SessionCoordinatorImpl.hpp"

#include "CompactionRunner.hpp"
#include "GeneratedId.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/config/PromptTemplates.hpp"
#include "pike/config/Settings.hpp"
#include "pike/config/Skills.hpp"
#include "pike/session/ContextCompaction.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/session/JournalWriter.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

std::vector<std::string> ProjectLineage(const Lineage& lineage) {
  return std::vector<std::string>(lineage.begin(), lineage.end());
}

std::vector<ReadLabel> ProjectLabels(const ConversationHistory& history) {
  std::vector<ReadLabel> labels;
  labels.reserve(history.ResolvedLabels().size());
  for (const auto& [target_id, pair] : history.ResolvedLabels()) {
    labels.push_back(ReadLabel{.target_id = target_id, .label = pair.first});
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
    });
  }
  return records;
}

std::string UserBashOutput(const pike::ProcDriver::Outcome& outcome) {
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

std::string SeverityName(pike::config::DiagnosticSeverity sev) {
  switch (sev) {
    case pike::config::DiagnosticSeverity::kWarning:
      return "warning";
    case pike::config::DiagnosticSeverity::kError:
      return "error";
    case pike::config::DiagnosticSeverity::kCollision:
      return "collision";
  }
  return "warning";
}

ReadResources ProjectResources(const pike::config::ResourceSnapshot& snap,
                               std::uint64_t reload_generation) {
  ReadResources out;
  out.agent_dir = snap.agent_dir;
  out.project_trusted = snap.trust.trusted;
  out.has_trust_requiring_resources = snap.trust.has_trust_requiring_resources;
  out.enable_skill_commands = snap.settings.merged.enable_skill_commands;
  out.reload_generation = reload_generation;
  out.context_files.reserve(snap.context_files.size());
  for (const pike::config::ContextFile& cf : snap.context_files) {
    out.context_files.push_back(ReadContextFile{.path = cf.path});
  }
  out.skills.reserve(snap.skills.size());
  for (const pike::config::Skill& s : snap.skills) {
    out.skills.push_back(ReadSkill{
        .name = s.name,
        .description = s.description,
        .file_path = s.file_path,
        .base_dir = s.base_dir,
        .disable_model_invocation = s.disable_model_invocation,
    });
  }
  out.prompt_templates.reserve(snap.prompt_templates.size());
  for (const pike::config::PromptTemplate& pt : snap.prompt_templates) {
    out.prompt_templates.push_back(ReadPromptTemplate{
        .name = pt.name,
        .description = pt.description,
        .argument_hint = pt.argument_hint.value_or(std::string{}),
        .file_path = pt.file_path,
    });
  }
  out.themes.reserve(snap.themes.size());
  for (const pike::config::ThemeResource& t : snap.themes) {
    out.themes.push_back(ReadTheme{
        .name = t.name,
        .file_path = t.file_path,
    });
  }
  out.keybindings = ReadKeybindings{
      .file_path = snap.keybindings.file_path,
      .exists = snap.keybindings.exists,
      .raw_json = snap.keybindings.raw_json,
  };
  out.settings = snap.settings.merged;
  out.diagnostics.reserve(snap.diagnostics.size());
  for (const pike::config::ResourceDiagnostic& d : snap.diagnostics) {
    out.diagnostics.push_back(ReadResourceDiagnostic{
        .severity = SeverityName(d.severity),
        .scope = d.scope,
        .path = d.path,
        .message = d.message,
    });
  }
  return out;
}

std::string JoinAppendSystemPrompts(const std::vector<std::string>& parts) {
  std::string out;
  for (const std::string& p : parts) {
    if (p.empty()) {
      continue;
    }
    if (!out.empty()) {
      out += "\n\n";
    }
    out += p;
  }
  return out;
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

void ApplySettingsToConfig(SessionCoordinator::Config& config,
                           pike::tools::ToolPipeline& pipeline,
                           const pike::config::Settings& merged) {
  config.compaction.enabled = merged.compaction.enabled;
  config.compaction.reserve_tokens = merged.compaction.reserve_tokens;
  config.compaction.keep_recent_tokens = merged.compaction.keep_recent_tokens;
  config.steering_mode = merged.steering_mode;
  config.follow_up_mode = merged.follow_up_mode;
  if (config.env_recovery_max_retries.has_value()) {
    config.recovery.max_retries = *config.env_recovery_max_retries;
  } else {
    config.recovery.max_retries =
        merged.retry.enabled ? merged.retry.max_retries : 0;
  }
  config.auto_retry_enabled = merged.retry.enabled;
  config.recovery.base_retry_delay =
      std::chrono::milliseconds{merged.retry.base_delay_ms};
  config.recovery.max_retry_delay =
      std::chrono::milliseconds{merged.retry.max_agent_delay_ms};
  pipeline.SetCodemodeConfig(merged.codemode.mode,
                             merged.codemode.inline_budget);
}

void RebuildSystemPromptForSnapshot(
    SessionCoordinator::Config& config,
    const pike::tools::ToolPipeline& pipeline,
    const pike::config::ResourceSnapshot& snapshot) {
  std::vector<std::string> selected_tools;
  for (const pike::ai::ToolSchema& schema : pipeline.ToolSchemas()) {
    selected_tools.push_back(schema.name);
  }
  const bool has_mcp_tools =
      config.mcp_runtime != nullptr && config.mcp_runtime->HasTools();
  const std::string mcp_section =
      config.mcp_runtime != nullptr ? config.mcp_runtime->RenderServersSection()
                                    : std::string{};
  config.system_prompt_sections = pike::config::BuildSystemPromptSections({
      .custom_prompt = snapshot.system_prompt,
      .append_system_prompt =
          JoinAppendSystemPrompts(snapshot.append_system_prompt),
      .selected_tools = std::move(selected_tools),
      .has_mcp_tools = has_mcp_tools,
      .mcp_servers_section = mcp_section,
      .cwd = snapshot.cwd,
      .context_files = snapshot.context_files,
      .skills = snapshot.skills,
  });
  config.system_prompt =
      pike::config::RenderSystemPromptSections(config.system_prompt_sections);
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

  std::optional<std::string> initial_thinking_override;
  if (config.resources.has_value()) {
    pike::config::ResourceLoaderOptions opts = *config.resources;
    if (opts.cwd.empty() && !history.cwd().empty()) {
      opts.cwd = std::string{history.cwd()};
    }
    resource_loader = std::make_unique<pike::config::ResourceLoader>(opts);
    std::optional<pike::config::ResourceSnapshot> snapshot;
    if (config.initial_resources.has_value()) {
      snapshot = std::move(*config.initial_resources);
      config.initial_resources.reset();
    } else if (auto loaded = resource_loader->Reload(); loaded.has_value()) {
      snapshot = std::move(*loaded);
    }
    if (snapshot.has_value()) {
      const pike::config::Settings& merged = snapshot->settings.merged;
      ApplySettingsToConfig(config, pipeline, merged);
      if (config.thinking == pike::ai::ThinkingLevel::kOff &&
          merged.default_thinking_level.has_value()) {
        if (const auto parsed =
                pike::ai::ParseThinkingLevel(*merged.default_thinking_level);
            parsed.has_value()) {
          config.thinking = *parsed;
          if (history.entries().empty()) {
            initial_thinking_override =
                std::string{pike::ai::ThinkingLevelName(*parsed)};
          }
        }
      }
      RebuildSystemPromptForSnapshot(config, pipeline, *snapshot);
      current_resources = std::move(*snapshot);
    }
  }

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
  base.steering_mode = QueueDeliveryModeName(config.steering_mode);
  base.follow_up_mode = QueueDeliveryModeName(config.follow_up_mode);
  base.auto_compaction_enabled = config.compaction.enabled;
  base.auto_retry_enabled = config.auto_retry_enabled;
  base.persisted = journal != nullptr ? journal->is_persisted() : false;
  base.active_cursor = std::string{history.active_cursor()};
  base.lineage = ProjectLineage(history.LineageIds());
  base.records = ProjectRecords(history);
  base.labels = ProjectLabels(history);
  if (current_resources.has_value()) {
    base.resources = ProjectResources(*current_resources, 0);
  }
  if (config.mcp_runtime != nullptr) {
    base.mcp_servers = config.mcp_runtime->SnapshotServers();
  }
  return base;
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
  RefreshBashSessionEnv();
}

void SessionCoordinator::Impl::PrepareToolBatch() {
  RefreshBashSessionEnv();
  pipeline.SetCodemodeStoreJson(BuildCodemodeStoreJson());
  pending_tools_added.clear();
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

void SessionCoordinator::Impl::EnsureResourceLoader() {
  if (resource_loader) {
    return;
  }
  pike::config::ResourceLoaderOptions opts =
      config.resources.value_or(pike::config::ResourceLoaderOptions{});
  if (opts.cwd.empty() && !broker.State().cwd.empty()) {
    opts.cwd = broker.State().cwd;
  }
  resource_loader = std::make_unique<pike::config::ResourceLoader>(opts);
}

void SessionCoordinator::Impl::ApplySettingsToRuntime(
    const pike::config::Settings& merged) {
  ApplySettingsToConfig(config, pipeline, merged);
}

void SessionCoordinator::Impl::RebuildSystemPromptSections() {
  if (!current_resources.has_value()) {
    return;
  }
  RebuildSystemPromptForSnapshot(config, pipeline, *current_resources);
  RefreshBashSessionEnv();
}

void SessionCoordinator::Impl::ApplyResourceSnapshot(
    pike::config::ResourceSnapshot snapshot) {
  const pike::config::Settings& merged = snapshot.settings.merged;
  ApplySettingsToRuntime(merged);

  std::optional<std::string> updated_thinking;
  if (config.thinking == pike::ai::ThinkingLevel::kOff &&
      merged.default_thinking_level.has_value()) {
    if (const auto parsed =
            pike::ai::ParseThinkingLevel(*merged.default_thinking_level);
        parsed.has_value()) {
      config.thinking = *parsed;
      if (history.entries().empty()) {
        updated_thinking = std::string{pike::ai::ThinkingLevelName(*parsed)};
      }
    }
  }

  RebuildSystemPromptForSnapshot(config, pipeline, snapshot);
  RefreshBashSessionEnv();

  ++reload_generation;
  ReadResources projected = ProjectResources(snapshot, reload_generation);
  current_resources = std::move(snapshot);

  Publish(ResourcesReloaded{
      .resources = std::move(projected),
      .thinking_level = std::move(updated_thinking),
  });
}

std::string SessionCoordinator::Impl::ExpandUserPrompt(std::string_view text) {
  if (!current_resources.has_value()) {
    return std::string{text};
  }
  std::string expanded{text};
  if (current_resources->settings.merged.enable_skill_commands) {
    expanded =
        pike::config::ExpandSkillCommand(expanded, current_resources->skills);
  }
  expanded = pike::config::ExpandPromptTemplate(
      expanded, current_resources->prompt_templates);
  return expanded;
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

void SessionCoordinator::Impl::RefreshBashSessionEnv() {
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
  pipeline.SetBashSessionEnv(std::move(env));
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

namespace {

void MergeCodemodeStoreObject(const glz::generic::object_t& obj,
                              glz::generic::object_t& merged_obj) {
  const auto set_it = obj.find("set");
  const auto del_it = obj.find("delete");
  const bool has_set = set_it != obj.end() && set_it->second.is_object();
  const bool has_del = del_it != obj.end() && del_it->second.is_array();
  if (has_set || has_del) {
    if (has_set) {
      for (const auto& [k, v] : set_it->second.get_object()) {
        merged_obj[k] = v;
      }
    }
    if (has_del) {
      for (const glz::generic& item : del_it->second.get_array()) {
        if (item.is_string()) {
          merged_obj.erase(item.get<std::string>());
        }
      }
    }
    return;
  }
  for (const auto& [k, v] : obj) {
    if (v.is_null()) {
      merged_obj.erase(k);
    } else {
      merged_obj[k] = v;
    }
  }
}

}  // namespace

std::string SessionCoordinator::Impl::BuildCodemodeStoreJson() const {
  glz::generic merged = glz::generic::object_t{};
  constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
  for (const HistoryEntry* entry : history.ActiveLineage()) {
    if (entry == nullptr) {
      continue;
    }
    const auto* custom = std::get_if<CustomEntryRecord>(&entry->record);
    if (custom == nullptr || custom->custom_type != "codemode-store" ||
        custom->data_json.empty()) {
      continue;
    }
    glz::generic parsed{};
    if (glz::read<kReadOpts>(parsed, custom->data_json) ||
        !parsed.is_object()) {
      continue;
    }
    MergeCodemodeStoreObject(parsed.get_object(), merged.get_object());
  }
  if (merged.get_object().empty()) {
    return "{}";
  }
  auto dumped = merged.dump();
  return dumped.has_value() ? std::move(*dumped) : std::string{"{}"};
}

void SessionCoordinator::Impl::PublishSessionReplaced(
    std::string reason, std::string forked_editor_text) {
  adapter.SetSessionAffinity(history.session_id());
  const SessionContextSettings ctx = history.ContextSettings();
  const std::string effective_provider =
      !ctx.provider.empty() ? ctx.provider : config.provider;
  const std::string effective_model =
      !ctx.model_id.empty() ? ctx.model_id : config.model;
  const std::string effective_thinking =
      !ctx.thinking_level.empty() && ctx.thinking_level != "off"
          ? ctx.thinking_level
          : std::string{pike::ai::ThinkingLevelName(config.thinking)};
  Publish(SessionReplaced{
      .reason = std::move(reason),
      .session_id = std::string{history.session_id()},
      .session_timestamp = history.header().timestamp,
      .session_file = std::string{history.session_file()},
      .session_dir = owned != nullptr
                         ? std::string{owned->journal.session_dir()}
                         : std::string{},
      .cwd = std::string{history.cwd()},
      .parent_session = std::string{history.parent_session()},
      .session_name = history.SessionName(),
      .provider = effective_provider,
      .model = effective_model,
      .thinking_level = effective_thinking,
      .persisted = owned != nullptr && owned->journal.is_persisted(),
      .active_cursor = std::string{history.active_cursor()},
      .lineage = ProjectLineage(history.LineageIds()),
      .records = ProjectRecords(history),
      .labels = ProjectLabels(history),
      .forked_editor_text = std::move(forked_editor_text),
  });
  SyncActiveToolsFromHistory();
  RefreshBashSessionEnv();
}

Result<std::string> SessionCoordinator::Impl::CommitRecord(
    const ConversationRecord& record) {
  const std::size_t before_count = history.entries().size();
  const std::string before_file = broker.State().session_file;
  PIKE_ASSIGN_OR_RETURN(const std::string id, history.Append(record));
  const std::string after_file{history.session_file()};
  if (after_file != before_file) {
    Publish(SessionSettingsChanged{.session_file = after_file});
    RefreshBashSessionEnv();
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
      });
    } else {
      Publish(RecordAppended{
          .record_id = entry.id,
          .parent_id = entry.parent_id,
          .record = entry.record,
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
  RefreshBashSessionEnv();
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
  RefreshBashSessionEnv();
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
    spawn.working_directory = config.user_bash_working_directory;
  }
  const std::shared_ptr<bool> alive_ref = alive;
  auto done = std::make_shared<bool>(false);
  std::string cmd_copy = command.command;
  const bool exclude_from_context = command.exclude_from_context;
  auto spawned = user_bash_procs.Spawn(
      {"/bin/sh", "-c", command.command}, std::move(spawn), {},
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

Result<void> SessionCoordinator::Impl::SubmitNewSession(
    const NewSession& command) {
  if (owned != nullptr) {
    PIKE_ASSIGN_OR_RETURN(ConversationHistory next,
                          ConversationHistory::Create(
                              owned->journal, command.name, command.session_id,
                              command.parent_session));
    owned->history = std::move(next);
  } else {
    std::string id = command.session_id.empty() ? detail::GenerateSessionId()
                                                : command.session_id;
    history = ConversationHistory{std::move(id)};
    if (!command.name.empty()) {
      PIKE_TRY(history.Append(SessionInfoRecord{.name = command.name}));
    }
  }
  PublishSessionReplaced("new");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitResumeSession(
    const ResumeSession& command) {
  if (command.session_path_or_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path or id must not be empty");
  }
  if (owned == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot resume persisted sessions on a detached history");
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(command.session_path_or_id, owned->journal.cwd(),
                         owned->journal.session_dir()));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "session '" + command.session_path_or_id + "' does not exist");
  }
  PIKE_ASSIGN_OR_RETURN(
      ConversationHistory loaded,
      ConversationHistory::Load(owned->journal, resolved.path));
  owned->history = std::move(loaded);
  PublishSessionReplaced("resume");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitForkSession(
    const ForkSession& command) {
  std::string target_leaf_id;
  std::string forked_editor_text;
  if (command.entry_id.empty()) {
    target_leaf_id = std::string{history.active_cursor()};
  } else {
    const HistoryEntry* selected = history.Find(command.entry_id);
    if (selected == nullptr) {
      return Fail(ErrorCode::kNotFound,
                  "entry '" + command.entry_id + "' not found for forking");
    }
    if (command.at_entry) {
      target_leaf_id = selected->id;
    } else {
      const auto* user = std::get_if<UserPromptRecord>(&selected->record);
      if (user == nullptr) {
        return Fail(ErrorCode::kInvalidArgument,
                    "entry '" + command.entry_id +
                        "' is not a user message for before-entry forking");
      }
      target_leaf_id = selected->parent_id;
      forked_editor_text = user->text;
    }
  }

  const std::string previous_file{history.session_file()};
  std::vector<HistoryEntry> branch_entries;
  if (!target_leaf_id.empty()) {
    for (const HistoryEntry* entry : history.BranchLineage(target_leaf_id)) {
      branch_entries.push_back(*entry);
    }
  }

  if (owned != nullptr && owned->journal.is_persisted()) {
    if (target_leaf_id.empty()) {
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory next,
          ConversationHistory::Create(owned->journal, {}, {}, previous_file));
      owned->history = std::move(next);
    } else {
      PIKE_ASSIGN_OR_RETURN(std::string forked_path,
                            owned->journal.CreateBranchedSessionFile(
                                history.header(), previous_file, branch_entries,
                                history.ResolvedLabels()));
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory loaded,
          ConversationHistory::Load(owned->journal, forked_path));
      owned->history = std::move(loaded);
    }
  } else {
    // In-memory / borrowed fork: build a new session with fresh id and the
    // retained branch path.
    ConversationHistory next{detail::GenerateSessionId()};
    for (const HistoryEntry& entry : branch_entries) {
      if (std::holds_alternative<LabelRecord>(entry.record)) {
        continue;
      }
      PIKE_TRY(next.Append(entry.record));
    }
    history = std::move(next);
  }

  PublishSessionReplaced("fork", std::move(forked_editor_text));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitCloneSession(
    const CloneSession& /*command*/) {
  const std::string previous_file{history.session_file()};
  const std::string previous_cursor{history.active_cursor()};

  if (owned != nullptr && owned->journal.is_persisted()) {
    if (history.entries().empty()) {
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory next,
          ConversationHistory::Create(owned->journal, history.SessionName(), {},
                                      previous_file));
      owned->history = std::move(next);
    } else {
      PIKE_ASSIGN_OR_RETURN(
          std::string cloned_path,
          owned->journal.CloneSessionFile(history.header(), previous_file,
                                          history.entries()));
      PIKE_ASSIGN_OR_RETURN(
          ConversationHistory loaded,
          ConversationHistory::Load(owned->journal, cloned_path));
      if (!previous_cursor.empty() && loaded.Find(previous_cursor) != nullptr) {
        PIKE_TRY(loaded.MoveCursor(previous_cursor));
      }
      owned->history = std::move(loaded);
    }
  } else {
    ConversationHistory next{detail::GenerateSessionId()};
    for (const HistoryEntry& entry : history.entries()) {
      PIKE_TRY(next.Append(entry.record));
    }
    history = std::move(next);
  }

  PublishSessionReplaced("clone");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitImportSession(
    const ImportSession& command) {
  if (command.input_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "import path must not be empty");
  }
  if (owned != nullptr) {
    PIKE_ASSIGN_OR_RETURN(std::string imported_path,
                          owned->journal.ImportSessionFile(command.input_path));
    PIKE_ASSIGN_OR_RETURN(
        ConversationHistory loaded,
        ConversationHistory::Load(owned->journal, imported_path));
    owned->history = std::move(loaded);
  } else {
    JournalWriter reader = JournalWriter::InMemory(history.cwd());
    PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap,
                          reader.LoadSessionFile(command.input_path));
    ConversationHistory next{snap.header.id};
    for (StoredRecord& rec : snap.records) {
      PIKE_TRY(next.Append(std::move(rec.record)));
    }
    history = std::move(next);
  }

  PublishSessionReplaced("import");
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitExportSession(
    const ExportSession& command) {
  const bool as_jsonl = command.format == SessionExportFormat::kJsonl ||
                        (command.format == SessionExportFormat::kAuto &&
                         command.output_path.ends_with(".jsonl"));

  JournalWriter fallback_writer = JournalWriter::InMemory(history.cwd());
  const JournalWriter* writer =
      owned != nullptr ? &owned->journal : &fallback_writer;

  if (as_jsonl) {
    std::vector<HistoryEntry> branch;
    for (const HistoryEntry* e : history.ActiveLineage()) {
      branch.push_back(*e);
    }
    PIKE_ASSIGN_OR_RETURN(std::string written,
                          writer->ExportBranchToJsonl(history.header(), branch,
                                                      command.output_path));
    Publish(SessionExported{.format = "jsonl", .output_path = written});
    return Ok();
  }

  PIKE_ASSIGN_OR_RETURN(
      std::string written,
      writer->ExportToHtml(history.header(), history.entries(),
                           history.active_cursor(), config.system_prompt,
                           command.output_path));
  Publish(SessionExported{.format = "html", .output_path = written});
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetProjectTrust(
    const SetProjectTrust& command) {
  EnsureResourceLoader();

  const std::string cwd = pike::config::ResolvePath(
      !resource_loader->options().cwd.empty() ? resource_loader->options().cwd
                                              : broker.State().cwd);
  PIKE_ASSIGN_OR_RETURN(
      std::string agent_dir,
      pike::config::ResolveAgentDir(resource_loader->options().agent_dir));
  const pike::config::ProjectTrustStore store{agent_dir};

  switch (command.action) {
    case ProjectTrustAction::kTrust:
      PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kTrusted));
      resource_loader->ClearCliTrustOverride();
      resource_loader->SetSessionTrustOverride(std::nullopt);
      break;
    case ProjectTrustAction::kTrustParent: {
      const auto parent = pike::config::GetProjectTrustParentPath(cwd);
      if (!parent.has_value()) {
        PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kTrusted));
      } else {
        PIKE_TRY(store.SetMany({
            pike::config::ProjectTrustUpdate{
                .path = *parent,
                .decision = pike::config::TrustDecision::kTrusted},
            pike::config::ProjectTrustUpdate{
                .path = cwd,
                .decision = pike::config::TrustDecision::kUndecided},
        }));
      }
      resource_loader->ClearCliTrustOverride();
      resource_loader->SetSessionTrustOverride(std::nullopt);
      break;
    }
    case ProjectTrustAction::kTrustSessionOnly:
      resource_loader->SetSessionTrustOverride(true);
      break;
    case ProjectTrustAction::kUntrust:
      PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kUntrusted));
      resource_loader->ClearCliTrustOverride();
      resource_loader->SetSessionTrustOverride(std::nullopt);
      break;
    case ProjectTrustAction::kUntrustSessionOnly:
      resource_loader->SetSessionTrustOverride(false);
      break;
    case ProjectTrustAction::kClear:
      PIKE_TRY(store.Set(cwd, pike::config::TrustDecision::kUndecided));
      resource_loader->ClearCliTrustOverride();
      resource_loader->SetSessionTrustOverride(std::nullopt);
      break;
  }

  return SubmitReloadResources(ReloadResources{});
}

void SessionCoordinator::Impl::CancelInFlightMcpWork() {
  if (active_reload_cancelled != nullptr) {
    *active_reload_cancelled = true;
    active_reload_cancelled.reset();
  }
  active_reload_in_flight = false;
  if (active_reload_cancel) {
    auto cancel_fn = std::move(active_reload_cancel);
    active_reload_cancel = {};
    cancel_fn();
  }
  if (active_mcp_cancelled != nullptr) {
    *active_mcp_cancelled = true;
    active_mcp_cancelled.reset();
  }
  active_mcp_in_flight = false;
  if (active_mcp_cancel) {
    auto cancel_fn = std::move(active_mcp_cancel);
    active_mcp_cancel = {};
    cancel_fn();
  }
}

Result<void> SessionCoordinator::Impl::SubmitReloadResources(
    const ReloadResources& /*command*/) {
  EnsureResourceLoader();

  PIKE_ASSIGN_OR_RETURN(pike::config::ResourceSnapshot next,
                        resource_loader->Reload());

  if (config.mcp_runtime == nullptr) {
    ApplyResourceSnapshot(std::move(next));
    return Ok();
  }

  active_reload_in_flight = true;
  auto cancelled = std::make_shared<bool>(false);
  active_reload_cancelled = cancelled;
  const std::shared_ptr<bool> alive_ref = alive;
  auto next_ptr =
      std::make_shared<pike::config::ResourceSnapshot>(std::move(next));
  const bool trusted = next_ptr->trust.trusted;
  auto cancel = config.mcp_runtime->StartReload(
      trusted, [this, alive_ref, cancelled,
                next_ptr](pike::Result<std::size_t> mcp_res) {
        if (!*alive_ref || *cancelled) {
          return;
        }
        active_reload_in_flight = false;
        active_reload_cancel = {};
        active_reload_cancelled.reset();
        if (!mcp_res.has_value()) {
          next_ptr->diagnostics.push_back(pike::config::ResourceDiagnostic{
              .severity = pike::config::DiagnosticSeverity::kError,
              .scope = "mcp",
              .path = {},
              .message = mcp_res.error().message,
          });
        }
        ApplyResourceSnapshot(std::move(*next_ptr));
        if (config.mcp_runtime != nullptr) {
          Publish(McpStateUpdated{
              .servers = config.mcp_runtime->SnapshotServers(),
              .status_message = {},
          });
        }
      });
  if (active_reload_in_flight && !*cancelled && cancel) {
    active_reload_cancel = std::move(cancel);
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitManageMcp(
    const ManageMcp& command) {
  if (command.action == McpAction::kStatus) {
    std::vector<ReadMcpServer> servers =
        config.mcp_runtime != nullptr ? config.mcp_runtime->SnapshotServers()
                                      : broker.State().mcp_servers;
    std::string msg;
    if (servers.empty()) {
      msg = "no MCP servers configured";
    } else {
      std::size_t connected = 0;
      for (const ReadMcpServer& s : servers) {
        if (s.state == "connected") {
          ++connected;
        }
      }
      msg = "MCP: " + std::to_string(connected) + "/" +
            std::to_string(servers.size()) + " connected";
    }
    Publish(McpStateUpdated{
        .servers = std::move(servers),
        .status_message = std::move(msg),
    });
    return Ok();
  }
  if (config.mcp_runtime == nullptr) {
    return Fail(ErrorCode::kInvalidArgument,
                "MCP management is not configured on this runtime");
  }
  active_mcp_in_flight = true;
  auto cancelled = std::make_shared<bool>(false);
  active_mcp_cancelled = cancelled;
  const std::shared_ptr<bool> alive_ref = alive;
  auto cancel = config.mcp_runtime->StartManage(
      command, [this, alive_ref, cancelled](pike::Result<std::string> res) {
        if (!*alive_ref || *cancelled) {
          return;
        }
        active_mcp_in_flight = false;
        active_mcp_cancel = {};
        active_mcp_cancelled.reset();
        RebuildSystemPromptSections();
        std::vector<ReadMcpServer> servers =
            config.mcp_runtime != nullptr
                ? config.mcp_runtime->SnapshotServers()
                : std::vector<ReadMcpServer>{};
        std::string msg =
            res.has_value() ? *res : pike::FormatError(res.error());
        Publish(McpStateUpdated{
            .servers = std::move(servers),
            .status_message = std::move(msg),
        });
      });
  if (active_mcp_in_flight && !*cancelled && cancel) {
    active_mcp_cancel = std::move(cancel);
  }
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitUpdateUserSettings(
    const UpdateUserSettings& command) {
  std::string agent_dir;
  if (current_resources.has_value() && !current_resources->agent_dir.empty()) {
    agent_dir = current_resources->agent_dir;
  } else {
    EnsureResourceLoader();
    PIKE_ASSIGN_OR_RETURN(agent_dir, pike::config::ResolveAgentDir(
                                         resource_loader->options().agent_dir));
  }
  if (agent_dir.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "agent directory is not configured");
  }
  PIKE_TRY(pike::config::UpdateUserSettings(agent_dir, command.patch));

  const std::string cwd =
      current_resources.has_value() && !current_resources->cwd.empty()
          ? current_resources->cwd
          : std::string{history.cwd()};
  const bool trusted =
      current_resources.has_value() ? current_resources->trust.trusted : false;
  pike::config::LoadedSettings reloaded =
      pike::config::LoadSettings(cwd, agent_dir, trusted);
  const pike::config::Settings merged = reloaded.merged;
  if (current_resources.has_value()) {
    current_resources->settings = std::move(reloaded);
  }

  SessionSettingsChanged patch_event;
  if (command.patch.steering_mode.has_value()) {
    config.steering_mode = merged.steering_mode;
    patch_event.steering_mode = QueueDeliveryModeName(config.steering_mode);
  }
  if (command.patch.follow_up_mode.has_value()) {
    config.follow_up_mode = merged.follow_up_mode;
    patch_event.follow_up_mode = QueueDeliveryModeName(config.follow_up_mode);
  }
  if (command.patch.auto_compaction_enabled.has_value()) {
    config.compaction.enabled = merged.compaction.enabled;
    patch_event.auto_compaction_enabled = config.compaction.enabled;
  }
  if (command.patch.auto_retry_enabled.has_value()) {
    config.auto_retry_enabled = merged.retry.enabled;
    if (!config.env_recovery_max_retries.has_value()) {
      config.recovery.max_retries =
          merged.retry.enabled ? merged.retry.max_retries : 0;
    }
    patch_event.auto_retry_enabled = config.auto_retry_enabled;
  }
  patch_event.user_settings = merged;
  Publish(std::move(patch_event));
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
      .lineage = ProjectLineage(history.LineageIds()),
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

Result<void> SessionCoordinator::Impl::SubmitSetAutoCompaction(
    const SetAutoCompaction& value) {
  config.compaction.enabled = value.enabled;
  Publish(SessionSettingsChanged{
      .auto_compaction_enabled = value.enabled,
  });
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetQueueMode(
    const SetQueueMode& value) {
  SessionSettingsChanged patch;
  if (value.steering_mode.has_value()) {
    config.steering_mode = *value.steering_mode;
    patch.steering_mode = QueueDeliveryModeName(config.steering_mode);
  }
  if (value.follow_up_mode.has_value()) {
    config.follow_up_mode = *value.follow_up_mode;
    patch.follow_up_mode = QueueDeliveryModeName(config.follow_up_mode);
  }
  Publish(std::move(patch));
  return Ok();
}

Result<void> SessionCoordinator::Impl::SubmitSetAutoRetry(
    const SetAutoRetry& value) {
  config.auto_retry_enabled = value.enabled;
  Publish(SessionSettingsChanged{
      .auto_retry_enabled = value.enabled,
  });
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

namespace {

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
                             std::is_same_v<T, ManageMcp> ||
                             std::is_same_v<T, CloseSession>) {
          return CommandAdmission::kIdleOnly;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled session command admission");
        }
      },
      command);
}

}  // namespace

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

namespace {

Result<ConversationHistory> OpenSessionModeOpen(JournalWriter& journal,
                                                const SessionOpenSpec& spec) {
  if (spec.session_arg.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path or id must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(spec.session_arg, spec.cwd, journal.session_dir()));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "session '" + spec.session_arg + "' does not exist");
  }
  std::error_code ec;
  const bool exists = std::filesystem::exists(resolved.path, ec) && !ec;
  const bool empty_file =
      exists && std::filesystem::file_size(resolved.path, ec) == 0 && !ec;
  if (resolved.kind == ResolvedSessionPath::Kind::kPath &&
      (!exists || empty_file)) {
    return ConversationHistory::Create(journal, spec.name, spec.session_id, {},
                                       resolved.path);
  }
  PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                        ConversationHistory::Load(journal, resolved.path));
  if (!spec.fork_record_id.empty()) {
    PIKE_TRY(history.Fork(spec.fork_record_id));
  }
  if (!spec.name.empty()) {
    PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
  }
  return history;
}

Result<ConversationHistory> OpenSessionModeFork(JournalWriter& journal,
                                                const SessionOpenSpec& spec) {
  if (spec.session_arg.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "--fork requires a session path or id");
  }
  if (!spec.session_id.empty()) {
    PIKE_ASSIGN_OR_RETURN(
        auto existing,
        FindSessionByExactId(spec.session_id, spec.cwd, journal.session_dir()));
    if (existing.has_value()) {
      return Fail(ErrorCode::kAlreadyExists,
                  "session already exists with id '" + spec.session_id + "'");
    }
  }
  PIKE_ASSIGN_OR_RETURN(
      ResolvedSessionPath resolved,
      ResolveSessionPath(spec.session_arg, spec.cwd, journal.session_dir()));
  if (resolved.kind == ResolvedSessionPath::Kind::kNotFound) {
    return Fail(ErrorCode::kNotFound,
                "no session found matching '" + spec.session_arg + "'");
  }
  PIKE_ASSIGN_OR_RETURN(
      std::string forked_file,
      journal.ForkSessionFile(resolved.path, spec.cwd, spec.session_id));
  PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                        ConversationHistory::Load(journal, forked_file));
  if (!spec.name.empty()) {
    PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
  }
  return history;
}

Result<ConversationHistory> OpenSessionHistory(JournalWriter& journal,
                                               const SessionOpenSpec& spec) {
  switch (spec.mode) {
    case SessionOpenSpec::Mode::kNew:
      return ConversationHistory::Create(journal, spec.name, spec.session_id);
    case SessionOpenSpec::Mode::kContinue: {
      PIKE_ASSIGN_OR_RETURN(
          auto most_recent,
          FindMostRecentSession(spec.cwd, journal.session_dir()));
      if (!most_recent.has_value()) {
        return ConversationHistory::Create(journal, spec.name, spec.session_id);
      }
      PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                            ConversationHistory::Load(journal, *most_recent));
      if (!spec.name.empty()) {
        PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
      }
      return history;
    }
    case SessionOpenSpec::Mode::kOpen:
      return OpenSessionModeOpen(journal, spec);
    case SessionOpenSpec::Mode::kFork:
      return OpenSessionModeFork(journal, spec);
    case SessionOpenSpec::Mode::kSessionId: {
      if (spec.session_id.empty()) {
        return Fail(ErrorCode::kInvalidArgument,
                    "--session-id requires a valid session id");
      }
      PIKE_ASSIGN_OR_RETURN(auto existing,
                            FindSessionByExactId(spec.session_id, spec.cwd,
                                                 journal.session_dir()));
      if (!existing.has_value()) {
        return ConversationHistory::Create(journal, spec.name, spec.session_id);
      }
      PIKE_ASSIGN_OR_RETURN(ConversationHistory history,
                            ConversationHistory::Load(journal, *existing));
      if (!spec.name.empty()) {
        PIKE_TRY(history.Append(SessionInfoRecord{.name = spec.name}));
      }
      return history;
    }
    case SessionOpenSpec::Mode::kInMemory:
      return ConversationHistory::Create(journal, spec.name, spec.session_id);
  }
  return ConversationHistory::Create(journal, spec.name, spec.session_id);
}

}  // namespace

Result<std::unique_ptr<SessionCoordinator>> SessionCoordinator::Open(
    pike::EventLoop& loop, pike::ai::ProviderAdapter& adapter,
    pike::tools::ToolPipeline& pipeline, Config config, SessionOpenSpec spec) {
  if (!spec.session_id.empty() && !IsValidSessionId(spec.session_id)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "Session id must be non-empty, contain only alphanumeric characters, "
        "'-', '_', and '.', and start and end with an alphanumeric character");
  }

  std::unique_ptr<Impl::Owned> owned;
  if (spec.mode == SessionOpenSpec::Mode::kInMemory) {
    JournalWriter journal = JournalWriter::InMemory(spec.cwd);
    owned = std::make_unique<Impl::Owned>(
        Impl::Owned{.journal = std::move(journal)});
    PIKE_ASSIGN_OR_RETURN(owned->history,
                          ConversationHistory::Create(owned->journal, spec.name,
                                                      spec.session_id));
  } else {
    PIKE_ASSIGN_OR_RETURN(std::string dir,
                          ResolveSessionDir(spec.session_dir, spec.cwd));
    PIKE_ASSIGN_OR_RETURN(JournalWriter journal,
                          JournalWriter::Open(dir, spec.cwd));
    owned = std::make_unique<Impl::Owned>(
        Impl::Owned{.journal = std::move(journal)});
    PIKE_ASSIGN_OR_RETURN(owned->history,
                          OpenSessionHistory(owned->journal, spec));
  }

  auto impl = std::make_unique<Impl>(loop, adapter, pipeline, std::move(owned),
                                     std::move(config));
  return std::unique_ptr<SessionCoordinator>{
      new SessionCoordinator(std::move(impl))};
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
