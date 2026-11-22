#include "pike/session/ReadModel.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace pike::session {
namespace {

void AppendTail(std::string& tail, std::string_view text) {
  if (text.empty()) {
    return;
  }
  if (text.size() >= kToolTailBytes) {
    tail.assign(text.data() + (text.size() - kToolTailBytes), kToolTailBytes);
    return;
  }
  if (tail.size() + text.size() > kToolTailBytes) {
    tail.erase(0, tail.size() + text.size() - kToolTailBytes);
  }
  tail.append(text.data(), text.size());
}

ActiveToolExecution* FindActiveTool(ReadModelBase& base,
                                    std::string_view tool_call_id) {
  for (ActiveToolExecution& tool : base.active_tools) {
    if (tool.tool_call_id == tool_call_id) {
      return &tool;
    }
  }
  return nullptr;
}

void RemoveActiveTool(ReadModelBase& base, std::string_view tool_call_id) {
  for (auto it = base.active_tools.begin(); it != base.active_tools.end();
       ++it) {
    if (it->tool_call_id == tool_call_id) {
      base.active_tools.erase(it);
      return;
    }
  }
}

void UpdateLabel(std::vector<ReadLabel>& labels, std::string_view target_id,
                 const std::optional<std::string>& label) {
  const auto it = std::find_if(
      labels.begin(), labels.end(),
      [&](const ReadLabel& item) { return item.target_id == target_id; });
  if (!label.has_value() || label->empty()) {
    if (it != labels.end()) {
      labels.erase(it);
    }
    return;
  }
  if (it != labels.end()) {
    it->label = *label;
  } else {
    labels.push_back(
        ReadLabel{.target_id = std::string{target_id}, .label = *label});
  }
}

void AppendRecord(ReadModelBase& base, std::string record_id,
                  std::string parent_id, ConversationRecord record) {
  if (std::holds_alternative<AssistantTurnRecord>(record)) {
    base.streaming_text.clear();
    base.streaming_reasoning.clear();
  } else if (const auto* info = std::get_if<SessionInfoRecord>(&record)) {
    base.session_name = info->name.value_or("");
  } else if (const auto* lbl = std::get_if<LabelRecord>(&record)) {
    UpdateLabel(base.labels, lbl->target_id, lbl->label);
  } else if (const auto* mc = std::get_if<ModelChangeRecord>(&record)) {
    if (!mc->provider.empty()) {
      base.provider = mc->provider;
    }
    if (!mc->model_id.empty()) {
      base.model = mc->model_id;
    }
  } else if (const auto* tc = std::get_if<ThinkingLevelChangeRecord>(&record)) {
    if (!tc->thinking_level.empty()) {
      base.thinking_level = tc->thinking_level;
    }
  }
  base.lineage.push_back(record_id);
  base.records.push_back(ReadRecord{
      .id = std::move(record_id),
      .parent_id = std::move(parent_id),
      .record = std::move(record),
  });
}

void ApplyRecordAppendedPatch(ReadModelBase& next,
                              const RecordAppended& value) {
  next.active_cursor = value.record_id;
  AppendRecord(next, value.record_id, value.parent_id, value.record);
  if (std::holds_alternative<CompactionBoundaryRecord>(value.record)) {
    next.recovery.phase = RecoveryPhase::kIdle;
    next.recovery.retry_remaining_ms = 0;
    next.recovery.error_code.clear();
    ++next.recovery.compaction_count;
  }
}

void ApplyToolOutputDeltaPatch(ReadModelBase& next,
                               const ToolOutputDelta& value) {
  ActiveToolExecution* tool = FindActiveTool(next, value.tool_call_id);
  if (tool == nullptr) {
    return;
  }
  if (value.stream == ReadToolStream::kStdout) {
    AppendTail(tool->stdout_tail, value.text);
  } else {
    AppendTail(tool->stderr_tail, value.text);
  }
}

void ApplyToolPhaseChangedPatch(ReadModelBase& next,
                                const ToolPhaseChanged& value) {
  if (ActiveToolExecution* tool = FindActiveTool(next, value.tool_call_id);
      tool != nullptr) {
    tool->running = value.running;
  }
}

void ApplySettingsChangedPatch(ReadModelBase& next,
                               const SessionSettingsChanged& value) {
  if (value.provider.has_value()) {
    next.provider = *value.provider;
  }
  if (value.model.has_value()) {
    next.model = *value.model;
  }
  if (value.thinking_level.has_value()) {
    next.thinking_level = *value.thinking_level;
  }
  if (value.steering_mode.has_value()) {
    next.steering_mode = *value.steering_mode;
  }
  if (value.follow_up_mode.has_value()) {
    next.follow_up_mode = *value.follow_up_mode;
  }
  if (value.auto_compaction_enabled.has_value()) {
    next.auto_compaction_enabled = *value.auto_compaction_enabled;
  }
  if (value.auto_retry_enabled.has_value()) {
    next.auto_retry_enabled = *value.auto_retry_enabled;
  }
  if (value.session_file.has_value()) {
    next.session_file = *value.session_file;
  }
  if (value.user_settings.has_value()) {
    next.resources.settings = *value.user_settings;
  }
}

void ApplyRunFinishedPatch(ReadModelBase& next, const RunFinished& value) {
  next.status = SessionStatus::kIdle;
  next.streaming_text.clear();
  next.streaming_reasoning.clear();
  next.active_tools.clear();
  next.interrupt_requested = false;
  next.recovery.phase = RecoveryPhase::kIdle;
  next.recovery.retry_remaining_ms = 0;
  next.last_outcome = value.outcome;
  if (value.outcome == RunOutcome::kError) {
    next.last_error_code = value.error_code;
    next.last_error_message = value.error_message;
    next.recovery.error_code = value.error_code;
  } else {
    next.last_error_code.clear();
    next.last_error_message.clear();
    next.recovery.error_code.clear();
  }
}

void ApplySessionReplacedPatch(ReadModelBase& next,
                               const SessionReplaced& value) {
  next.session_id = value.session_id;
  next.session_timestamp = value.session_timestamp;
  next.session_file = value.session_file;
  next.session_dir = value.session_dir;
  next.cwd = value.cwd;
  next.parent_session = value.parent_session;
  next.session_name = value.session_name;
  next.provider = value.provider;
  next.model = value.model;
  next.thinking_level = value.thinking_level;
  next.persisted = value.persisted;
  next.status = SessionStatus::kIdle;
  next.active_cursor = value.active_cursor;
  next.lineage = value.lineage;
  next.records = value.records;
  next.labels = value.labels;
  next.prompt.clear();
  next.streaming_text.clear();
  next.streaming_reasoning.clear();
  next.active_tools.clear();
  next.recovery = ReadRecoveryState{};
  next.queued_prompts.clear();
  next.interrupt_requested = false;
  next.last_outcome = RunOutcome::kCompleted;
  next.last_error_code.clear();
  next.last_error_message.clear();
  next.forked_editor_text = value.forked_editor_text;
}

void ApplyRecoveryRetryCountdownPatch(ReadModelBase& next,
                                      const RecoveryRetryCountdown& value) {
  if (next.recovery.phase == RecoveryPhase::kRetryScheduled) {
    next.recovery.retry_attempt = value.attempt;
    next.recovery.retry_remaining_ms = value.remaining_ms;
  }
}

void ApplyResourcesReloadedPatch(ReadModelBase& next,
                                 const ResourcesReloaded& value) {
  next.resources = value.resources;
  const pike::config::Settings& merged = value.resources.settings;
  next.steering_mode =
      merged.steering_mode == pike::config::QueueDeliveryMode::kAll
          ? "all"
          : "one-at-a-time";
  next.follow_up_mode =
      merged.follow_up_mode == pike::config::QueueDeliveryMode::kAll
          ? "all"
          : "one-at-a-time";
  next.auto_compaction_enabled = merged.compaction.enabled;
  next.auto_retry_enabled = merged.retry.enabled;
  if (value.thinking_level.has_value()) {
    next.thinking_level = *value.thinking_level;
  }
}

}  // namespace

void ApplyReadModelPatchInPlace(ReadModelBase& next,
                                const ReadModelPatch& patch) {
  next.revision = patch.revision;
  std::visit(
      [&next](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, PromptAdmitted>) {
          next.status = SessionStatus::kRunning;
          next.prompt = value.prompt;
          next.streaming_text.clear();
          next.streaming_reasoning.clear();
          next.active_tools.clear();
          next.recovery = ReadRecoveryState{};
          ++next.prompt_runs;
          next.interrupt_requested = false;
          next.last_error_code.clear();
          next.last_error_message.clear();
        } else if constexpr (std::is_same_v<T, QueuedPromptsChanged>) {
          next.queued_prompts = value.prompts;
        } else if constexpr (std::is_same_v<T, AssistantTextDelta>) {
          next.streaming_text += value.text;
        } else if constexpr (std::is_same_v<T, AssistantReasoningDelta>) {
          next.streaming_reasoning += value.text;
        } else if constexpr (std::is_same_v<T, RecordAppended>) {
          ApplyRecordAppendedPatch(next, value);
        } else if constexpr (std::is_same_v<T, ToolStarted>) {
          RemoveActiveTool(next, value.tool.tool_call_id);
          next.active_tools.push_back(value.tool);
        } else if constexpr (std::is_same_v<T, ToolOutputDelta>) {
          ApplyToolOutputDeltaPatch(next, value);
        } else if constexpr (std::is_same_v<T, ToolPhaseChanged>) {
          ApplyToolPhaseChangedPatch(next, value);
        } else if constexpr (std::is_same_v<T, ToolCompleted>) {
          RemoveActiveTool(next, value.tool_call_id);
          next.active_cursor = value.record_id;
          AppendRecord(next, value.record_id, value.parent_id, value.record);
        } else if constexpr (std::is_same_v<T, BranchSwitched>) {
          next.active_cursor = value.active_cursor;
          next.lineage = value.lineage;
        } else if constexpr (std::is_same_v<T, InterruptRequested>) {
          next.interrupt_requested = true;
        } else if constexpr (std::is_same_v<T, RecoveryRetryScheduled>) {
          next.recovery.phase = RecoveryPhase::kRetryScheduled;
          next.recovery.retry_attempt = value.attempt;
          next.recovery.retry_budget = value.budget;
          next.recovery.retry_delay_ms = value.delay_ms;
          next.recovery.retry_remaining_ms = value.remaining_ms;
          next.recovery.error_code = value.error_code;
          // Output from the failed attempt is not part of the retried stream.
          next.streaming_text.clear();
          next.streaming_reasoning.clear();
        } else if constexpr (std::is_same_v<T, RecoveryRetryCountdown>) {
          ApplyRecoveryRetryCountdownPatch(next, value);
        } else if constexpr (std::is_same_v<T, RecoveryRetryStarted>) {
          next.recovery.phase = RecoveryPhase::kIdle;
          next.recovery.retry_remaining_ms = 0;
        } else if constexpr (std::is_same_v<T, CompactionStarted>) {
          next.recovery.phase = RecoveryPhase::kCompacting;
          next.recovery.retry_remaining_ms = 0;
          next.recovery.error_code = value.error_code;
        } else if constexpr (std::is_same_v<T, CompactionFinished>) {
          next.recovery.phase = RecoveryPhase::kIdle;
          next.recovery.retry_remaining_ms = 0;
          next.recovery.error_code.clear();
        } else if constexpr (std::is_same_v<T, SessionSettingsChanged>) {
          ApplySettingsChangedPatch(next, value);
        } else if constexpr (std::is_same_v<T, RunFinished>) {
          ApplyRunFinishedPatch(next, value);
        } else if constexpr (std::is_same_v<T, SessionReplaced>) {
          ApplySessionReplacedPatch(next, value);
        } else if constexpr (std::is_same_v<T, SessionExported>) {
          next.last_export_path = value.output_path;
        } else if constexpr (std::is_same_v<T, ResourcesReloaded>) {
          ApplyResourcesReloadedPatch(next, value);
        } else if constexpr (std::is_same_v<T, McpStateUpdated>) {
          next.mcp_servers = value.servers;
          next.last_mcp_status = value.status_message;
        } else if constexpr (std::is_same_v<T, SessionClosed>) {
          next.status = SessionStatus::kClosed;
          next.streaming_text.clear();
          next.streaming_reasoning.clear();
          next.active_tools.clear();
          next.recovery.phase = RecoveryPhase::kIdle;
          next.recovery.retry_remaining_ms = 0;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled read model patch");
        }
      },
      patch.payload);
}

ReadModelBase ApplyReadModelPatch(const ReadModelBase& base,
                                  const ReadModelPatch& patch) {
  ReadModelBase next = base;
  ApplyReadModelPatchInPlace(next, patch);
  return next;
}

Result<ReadModelBase> ApplyReadModelPatches(
    ReadModelBase base, std::span<const ReadModelPatch> patches) {
  for (const ReadModelPatch& patch : patches) {
    if (patch.revision != base.revision + 1) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "read model patch revision " + std::to_string(patch.revision) +
              " does not follow revision " + std::to_string(base.revision));
    }
    ApplyReadModelPatchInPlace(base, patch);
  }
  return base;
}

}  // namespace pike::session
