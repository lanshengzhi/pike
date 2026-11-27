#include "pike/session/ReadModel.hpp"
#include "GeneratedId.hpp"
#include "SqliteSessionStore.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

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
                 const std::optional<std::string>& label,
                 std::string_view timestamp = {}) {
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
    it->timestamp = std::string{timestamp};
  } else {
    labels.push_back(ReadLabel{.target_id = std::string{target_id},
                               .label = *label,
                               .timestamp = std::string{timestamp}});
  }
}

void AppendRecord(ReadModelBase& base, std::string record_id,
                  std::string parent_id, ConversationRecord record,
                  std::string timestamp = {}) {
  if (std::holds_alternative<AssistantTurnRecord>(record)) {
    base.streaming_text.clear();
    base.streaming_reasoning.clear();
  } else if (const auto* info = std::get_if<SessionInfoRecord>(&record)) {
    base.session_name = info->name.value_or("");
  } else if (const auto* lbl = std::get_if<LabelRecord>(&record)) {
    UpdateLabel(base.labels, lbl->target_id, lbl->label, timestamp);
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
      .timestamp = std::move(timestamp),
  });
}

void ApplyRecordAppendedPatch(ReadModelBase& next,
                              const RecordAppended& value) {
  next.active_cursor = value.record_id;
  AppendRecord(next, value.record_id, value.parent_id, value.record,
               value.timestamp);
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
  if (value.session_locator.has_value()) {
    next.session_locator = *value.session_locator;
  }
  if (value.user_settings.has_value()) {
    next.resources.settings = *value.user_settings;
    next.resources.enable_skill_commands =
        value.user_settings->tui.enable_skill_commands;
  }
}

void ApplyRunFinishedPatch(ReadModelBase& next, const RunFinished& value) {
  next.status = SessionStatus::kIdle;
  next.streaming_text.clear();
  next.streaming_reasoning.clear();
  next.active_tools.clear();
  next.pending_approval.reset();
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
  next.session_locator = value.session_locator;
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
  next.pending_approval.reset();
  next.active_subagents.clear();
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
      std::string{pike::config::QueueDeliveryModeName(merged.steering_mode)};
  next.follow_up_mode =
      std::string{pike::config::QueueDeliveryModeName(merged.follow_up_mode)};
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
          next.pending_approval.reset();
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
          AppendRecord(next, value.record_id, value.parent_id, value.record,
                       value.timestamp);
        } else if constexpr (std::is_same_v<T, UserBashOutputDelta>) {
          // Transient output chunk streamed to live observers; no durable
          // state change in ReadModelBase.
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
        } else if constexpr (std::is_same_v<T, ApprovalRequested>) {
          next.pending_approval = value.approval;
        } else if constexpr (std::is_same_v<T, ApprovalResolved>) {
          if (next.pending_approval.has_value() &&
              (value.approval_id.empty() ||
               next.pending_approval->approval_id == value.approval_id)) {
            next.pending_approval.reset();
          }
        } else if constexpr (std::is_same_v<T, BackgroundProcessesUpdated>) {
          next.background_processes = value.processes;
        } else if constexpr (std::is_same_v<T, SubagentStateChanged>) {
          auto it = std::find_if(
              next.active_subagents.begin(), next.active_subagents.end(),
              [&](const ActiveSubagent& item) {
                return item.agent_id == value.subagent.agent_id;
              });
          if (it != next.active_subagents.end()) {
            *it = value.subagent;
          } else {
            next.active_subagents.push_back(value.subagent);
          }
        } else if constexpr (std::is_same_v<T, WorkspaceRestored>) {
          if (!value.success) {
            next.last_error_code = "SubprocessFailed";
            next.last_error_message = value.error_message;
          }
        } else if constexpr (std::is_same_v<T, SessionClosed>) {
          next.status = SessionStatus::kClosed;
          next.streaming_text.clear();
          next.streaming_reasoning.clear();
          next.active_tools.clear();
          next.pending_approval.reset();
          next.recovery.phase = RecoveryPhase::kIdle;
          next.recovery.retry_remaining_ms = 0;
        } else {
          static_assert(false, "unhandled read model patch");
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

std::vector<const ReadRecord*> ActiveLineageRecords(const ReadModelBase& base) {
  std::unordered_map<std::string_view, const ReadRecord*> by_id;
  by_id.reserve(base.records.size());
  for (const ReadRecord& rec : base.records) {
    by_id.emplace(rec.id, &rec);
  }
  std::vector<const ReadRecord*> out;
  out.reserve(base.lineage.size());
  for (const std::string& id : base.lineage) {
    if (const auto it = by_id.find(id); it != by_id.end()) {
      out.push_back(it->second);
    }
  }
  return out;
}

std::string SerializeReadRecordJson(const ReadRecord& record) {
  const std::string timestamp = record.timestamp.empty()
                                    ? detail::FormatIsoTimestampMs(0)
                                    : record.timestamp;
  return detail::SerializeRecordJsonObject(record.id, record.parent_id,
                                           timestamp, record.record);
}

namespace {

std::string_view TrimAscii(std::string_view s) noexcept {
  const std::size_t begin = s.find_first_not_of(" \t\r\n\v\f");
  if (begin == std::string_view::npos) {
    return {};
  }
  const std::size_t end = s.find_last_not_of(" \t\r\n\v\f");
  return s.substr(begin, end - begin + 1);
}

std::int64_t CalculateContextTokens(const pike::ai::TokenUsage& u) noexcept {
  return u.total_tokens > 0
             ? u.total_tokens
             : (u.input + u.output + u.cache_read + u.cache_write);
}

void AccumulateStatsUsage(
    const pike::ai::TokenUsage& u, SessionStats& stats,
    std::string_view record_model,
    const std::optional<pike::ai::ModelInfo>& active_model) noexcept {
  stats.input_tokens += u.input;
  stats.output_tokens += u.output;
  stats.cache_read_tokens += u.cache_read;
  stats.cache_write_tokens += u.cache_write;
  const std::int64_t component_sum =
      u.input + u.output + u.cache_read + u.cache_write;
  stats.total_tokens += component_sum > 0 ? component_sum : u.total_tokens;
  if (u.cost.has_value()) {
    stats.total_cost_usd += u.cost->total;
    stats.has_known_cost = true;
  } else if (active_model.has_value() && active_model->pricing.has_value() &&
             (record_model.empty() || active_model->id.empty() ||
              record_model == active_model->id)) {
    // Only apply active_model pricing fallback when the record has no explicit
    // cost AND was not produced by a different model id (prevents repricing
    // historical turns after a model switch).
    const pike::ai::ModelPricing& p = *active_model->pricing;
    const std::int64_t write_1h =
        std::max<std::int64_t>(0, u.cache_write_1h.value_or(0));
    const std::int64_t write_5m =
        std::max<std::int64_t>(0, u.cache_write - write_1h);
    const double rate_1h =
        p.cache_write_1h_per_million.value_or(p.cache_write_per_million);
    stats.total_cost_usd +=
        (static_cast<double>(u.input) * p.input_per_million +
         static_cast<double>(u.output) * p.output_per_million +
         static_cast<double>(u.cache_read) * p.cache_read_per_million +
         static_cast<double>(write_5m) * p.cache_write_per_million +
         static_cast<double>(write_1h) * rate_1h) /
        1'000'000.0;
    stats.has_known_cost = true;
  }
}

void AccumulateRecordStats(
    const ConversationRecord& record, SessionStats& stats,
    const std::optional<pike::ai::ModelInfo>& active_model) {
  std::visit(
      [&stats, &active_model](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          ++stats.user_messages;
          ++stats.total_messages;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          ++stats.assistant_messages;
          ++stats.total_messages;
          if (!rec.tool_calls.empty()) {
            stats.tool_calls +=
                static_cast<std::int64_t>(rec.tool_calls.size());
          } else {
            for (const pike::ai::AssistantBlock& blk : rec.blocks) {
              if (std::holds_alternative<pike::ai::ToolUseBlock>(blk)) {
                ++stats.tool_calls;
              }
            }
          }
          if (rec.usage.has_value()) {
            AccumulateStatsUsage(*rec.usage, stats, rec.model, active_model);
          }
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          ++stats.tool_results;
          ++stats.total_messages;
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          ++stats.bash_commands;
          ++stats.total_messages;
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          AccumulateStatsUsage(rec.usage, stats, rec.model, active_model);
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord> ||
                             std::is_same_v<T, CompactionBoundaryRecord>) {
          if (rec.usage.has_value()) {
            AccumulateStatsUsage(*rec.usage, stats, {}, active_model);
          }
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, RuntimeContextDeltaRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CheckpointRecord> ||
                             std::is_same_v<T, SubagentExecutionRecord>) {
          // Non-message bookkeeping.
        } else {
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
}

std::optional<std::int64_t> FindLastActiveContextTokens(
    const ReadModelBase& base) {
  const auto lineage = ActiveLineageRecords(base);
  for (auto it = lineage.rbegin(); it != lineage.rend(); ++it) {
    if (std::holds_alternative<CompactionBoundaryRecord>((*it)->record)) {
      break;
    }
    const auto* asst = std::get_if<AssistantTurnRecord>(&(*it)->record);
    if (asst == nullptr || !asst->usage.has_value()) {
      continue;
    }
    if (asst->stop_reason == "aborted" || asst->stop_reason == "error") {
      continue;
    }
    const std::int64_t tokens = CalculateContextTokens(*asst->usage);
    if (tokens > 0) {
      return tokens;
    }
  }
  return std::nullopt;
}

}  // namespace

SessionStats ComputeSessionStats(
    const ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& active_model) {
  SessionStats stats;
  if (active_model.has_value()) {
    stats.context_window = active_model->context_window;
  }
  for (const ReadRecord& entry : base.records) {
    AccumulateRecordStats(entry.record, stats, active_model);
  }
  stats.context_tokens = FindLastActiveContextTokens(base);
  return stats;
}

std::optional<std::string> ExtractLastAssistantText(const ReadModelBase& base) {
  const auto records = ActiveLineageRecords(base);
  for (auto it = records.rbegin(); it != records.rend(); ++it) {
    const auto* assistant = std::get_if<AssistantTurnRecord>(&(*it)->record);
    if (assistant == nullptr) {
      continue;
    }
    const std::string_view trimmed = TrimAscii(assistant->text);
    // Skip messages without text from a turn that did not end normally
    // (aborted, error, or tool-call-only turns).
    if (assistant->stop_reason != "stop" && trimmed.empty()) {
      continue;
    }
    if (trimmed.empty()) {
      return std::nullopt;
    }
    return std::string{trimmed};
  }
  return std::nullopt;
}

std::vector<ForkableUserMessage> ListForkableUserMessages(
    const ReadModelBase& base) {
  std::vector<ForkableUserMessage> out;
  for (const ReadRecord& rec : base.records) {
    if (const auto* user = std::get_if<UserPromptRecord>(&rec.record)) {
      if (!user->text.empty()) {
        out.push_back(ForkableUserMessage{
            .entry_id = rec.id,
            .text = user->text,
        });
      }
    }
  }
  return out;
}

std::vector<ResourceCommand> ListResourceCommands(const ReadModelBase& base) {
  std::vector<ResourceCommand> out;
  out.reserve(base.resources.prompt_templates.size() +
              (base.resources.enable_skill_commands
                   ? base.resources.skills.size()
                   : std::size_t{0}));
  for (const ReadPromptTemplate& pt : base.resources.prompt_templates) {
    out.push_back(ResourceCommand{
        .name = pt.name,
        .description = pt.description,
        .file_path = pt.file_path,
        .source = ResourceCommandSource::kPrompt,
    });
  }
  if (base.resources.enable_skill_commands) {
    for (const ReadSkill& skill : base.resources.skills) {
      out.push_back(ResourceCommand{
          .name = "skill:" + skill.name,
          .description = skill.description,
          .file_path = skill.file_path,
          .source = ResourceCommandSource::kSkill,
      });
    }
  }
  return out;
}

}  // namespace pike::session
