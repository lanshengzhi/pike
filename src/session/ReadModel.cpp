#include "SessionInternal.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace rm_detail {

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
                                    std::string_view id) noexcept {
  for (ActiveToolExecution& tool : base.active_tools) {
    if (tool.tool_call_id == id) {
      return &tool;
    }
  }
  return nullptr;
}

void UpdateLabel(std::vector<ReadLabel>& labels, std::string_view target_id,
                 const std::optional<std::string>& label,
                 std::string_view timestamp = {}) {
  const auto it = std::find_if(
      labels.begin(), labels.end(),
      [&](const ReadLabel& item) { return item.target_id == target_id; });
  if (!label || label->empty()) {
    if (it != labels.end()) {
      labels.erase(it);
    }
    return;
  }
  if (it != labels.end()) {
    it->label = *label;
    it->timestamp = std::string{timestamp};
  } else {
    labels.push_back({.target_id = std::string{target_id},
                      .label = *label,
                      .timestamp = std::string{timestamp}});
  }
}

bool HasCommittedGenesis(const ReadModelBase& base) {
  for (const ReadRecord* rec : ActiveLineageRecords(base)) {
    if (rec->record &&
        std::holds_alternative<SessionGenesisRecord>(*rec->record)) {
      return true;
    }
  }
  return false;
}

void AppendRecord(ReadModelBase& base, std::string record_id,
                  std::string parent_id, ConversationRecord record,
                  std::string timestamp = {},
                  std::optional<std::string> turn_id = std::nullopt) {
  const bool is_branch_head = std::holds_alternative<BranchHeadRecord>(record);
  if (std::holds_alternative<AssistantTurnRecord>(record)) {
    base.streaming_text.clear();
    base.streaming_reasoning.clear();
    base.streaming_tool_calls.clear();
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
  if (!is_branch_head) {
    base.lineage.push_back(record_id);
  }
  base.records.push_back(
      {.id = std::move(record_id),
       .parent_id = std::move(parent_id),
       .record = std::make_shared<const ConversationRecord>(std::move(record)),
       .timestamp = std::move(timestamp),
       .turn_id = std::move(turn_id)});
}

void AccumulateStatsUsage(
    const pike::ai::TokenUsage& u, SessionStats& stats,
    std::string_view record_model,
    const std::optional<pike::ai::ModelInfo>& active_model) noexcept {
  stats.input_tokens += u.input;
  stats.output_tokens += u.output;
  stats.cache_read_tokens += u.cache_read;
  stats.cache_write_tokens += u.cache_write;
  const std::int64_t sum = u.input + u.output + u.cache_read + u.cache_write;
  stats.total_tokens += sum > 0 ? sum : u.total_tokens;
  if (u.cost) {
    stats.total_cost_usd += u.cost->total;
    stats.has_known_cost = true;
    if (u.cost->Source() == pike::ai::CostSource::kEstimated ||
        stats.cost_source == pike::ai::CostSource::kUnknown) {
      stats.cost_source = u.cost->Source();
    }
    if (u.cost->list_total) {
      // Earlier turns without a list price count at their total.
      if (!stats.list_cost_usd) {
        stats.list_cost_usd = stats.total_cost_usd - u.cost->total;
      }
      *stats.list_cost_usd += *u.cost->list_total;
    } else if (stats.list_cost_usd) {
      *stats.list_cost_usd += u.cost->total;
    }
  } else if (active_model && active_model->pricing &&
             (record_model.empty() || active_model->id.empty() ||
              record_model == active_model->id)) {
    const pike::ai::ModelPricing& p = *active_model->pricing;
    const std::int64_t write_1h =
        std::max<std::int64_t>(0, u.cache_write_1h.value_or(0));
    const std::int64_t write_5m =
        std::max<std::int64_t>(0, u.cache_write - write_1h);
    const double rate_1h =
        p.cache_write_1h_per_million.value_or(p.cache_write_per_million);
    const double est =
        (static_cast<double>(u.input) * p.input_per_million +
         static_cast<double>(u.output) * p.output_per_million +
         static_cast<double>(u.cache_read) * p.cache_read_per_million +
         static_cast<double>(write_5m) * p.cache_write_per_million +
         static_cast<double>(write_1h) * rate_1h) /
        1'000'000.0;
    stats.total_cost_usd += est;
    if (stats.list_cost_usd) *stats.list_cost_usd += est;
    stats.has_known_cost = true;
    stats.cost_source = pike::ai::CostSource::kEstimated;
  }
}

void AccumulateBilledUsage(
    const pike::ai::TokenUsage& u, TurnBilledUsage& billed,
    std::string_view record_model,
    const std::optional<pike::ai::ModelInfo>& active_model) noexcept {
  billed.input_tokens += u.input;
  billed.output_tokens += u.output;
  billed.cache_read_tokens += u.cache_read;
  billed.cache_write_tokens += u.cache_write;
  if (u.cache_write_1h) {
    billed.cache_write_1h_tokens =
        billed.cache_write_1h_tokens.value_or(0) + *u.cache_write_1h;
  }
  if (u.reasoning) {
    billed.reasoning_tokens =
        billed.reasoning_tokens.value_or(0) + *u.reasoning;
  }
  const std::int64_t sum = u.input + u.output + u.cache_read + u.cache_write;
  billed.total_tokens += sum > 0 ? sum : u.total_tokens;
  if (u.cost) {
    billed.total_cost_usd += u.cost->total;
    billed.has_known_cost = true;
    if (u.cost->Source() == pike::ai::CostSource::kEstimated ||
        billed.cost_source == pike::ai::CostSource::kUnknown) {
      billed.cost_source = u.cost->Source();
    }
    if (u.cost->list_total) {
      if (!billed.list_cost_usd) {
        billed.list_cost_usd = billed.total_cost_usd - u.cost->total;
      }
      *billed.list_cost_usd += *u.cost->list_total;
    } else if (billed.list_cost_usd) {
      *billed.list_cost_usd += u.cost->total;
    }
  } else if (active_model && active_model->pricing &&
             (record_model.empty() || active_model->id.empty() ||
              record_model == active_model->id)) {
    const pike::ai::ModelPricing& p = *active_model->pricing;
    const std::int64_t write_1h =
        std::max<std::int64_t>(0, u.cache_write_1h.value_or(0));
    const std::int64_t write_5m =
        std::max<std::int64_t>(0, u.cache_write - write_1h);
    const double rate_1h =
        p.cache_write_1h_per_million.value_or(p.cache_write_per_million);
    const double est =
        (static_cast<double>(u.input) * p.input_per_million +
         static_cast<double>(u.output) * p.output_per_million +
         static_cast<double>(u.cache_read) * p.cache_read_per_million +
         static_cast<double>(write_5m) * p.cache_write_per_million +
         static_cast<double>(write_1h) * rate_1h) /
        1'000'000.0;
    billed.total_cost_usd += est;
    if (billed.list_cost_usd) *billed.list_cost_usd += est;
    billed.has_known_cost = true;
    billed.cost_source = pike::ai::CostSource::kEstimated;
  }
}

std::optional<std::int64_t> ResolvePromptCacheTtlMs(
    const pike::ai::TokenUsage& u,
    const TurnTelemetryOptions& options) noexcept {
  if (u.cache_read <= 0 && u.cache_write <= 0) {
    return std::nullopt;
  }
  constexpr std::int64_t kShortDefaultMs = 300'000;
  constexpr std::int64_t kAnthropicLongMs = 3'600'000;
  constexpr std::int64_t kOpenAiLongMs = 86'400'000;

  const auto& meta =
      options.active_model ? options.active_model->prompt_cache : std::nullopt;
  if (u.cache_write_1h.value_or(0) > 0) {
    if (meta && meta->long_ttl_seconds && *meta->long_ttl_seconds > 0) {
      return *meta->long_ttl_seconds * 1000LL;
    }
    return kAnthropicLongMs;
  }
  const pike::ai::CacheRetention retention =
      options.cache_retention.value_or(pike::ai::CacheRetention::kShort);
  if (retention == pike::ai::CacheRetention::kLong) {
    if (meta && meta->long_ttl_seconds && *meta->long_ttl_seconds > 0) {
      return *meta->long_ttl_seconds * 1000LL;
    }
    if (options.protocol) {
      switch (*options.protocol) {
        case pike::ai::ProviderProtocol::kAnthropicMessages:
          return kAnthropicLongMs;
        case pike::ai::ProviderProtocol::kOpenAiResponses:
          return kOpenAiLongMs;
        case pike::ai::ProviderProtocol::kOpenAiChatCompletions:
        case pike::ai::ProviderProtocol::kGeminiGenerateContent:
          if (meta && meta->short_ttl_seconds && *meta->short_ttl_seconds > 0) {
            return *meta->short_ttl_seconds * 1000LL;
          }
          return kShortDefaultMs;
      }
    }
    return kAnthropicLongMs;
  }
  if (meta && meta->short_ttl_seconds && *meta->short_ttl_seconds > 0) {
    return *meta->short_ttl_seconds * 1000LL;
  }
  return kShortDefaultMs;
}

ContextOccupancy BuildContextOccupancyFromRecord(
    const ReadRecord& entry, const AssistantTurnRecord& asst,
    const pike::ai::TokenUsage& u, const TurnTelemetryOptions& options) {
  ContextOccupancy occ{
      .used_tokens = detail::CalculateContextTokens(u),
      .input_tokens = u.input,
      .output_tokens = u.output,
      .cache_read_tokens = u.cache_read,
      .cache_write_tokens = u.cache_write,
      .cache_write_1h_tokens = u.cache_write_1h,
      .reasoning_tokens = u.reasoning,
  };
  if (options.active_model && options.active_model->context_window > 0) {
    occ.max_tokens = options.active_model->context_window;
    const auto reserve = static_cast<std::int64_t>(options.reserve_tokens);
    if (options.auto_compaction_enabled && *occ.max_tokens > reserve) {
      occ.auto_compact_threshold = *occ.max_tokens - reserve;
    }
  }
  const std::optional<std::int64_t> parsed_ts =
      !entry.timestamp.empty() ? detail::ParseIsoTimestampMs(entry.timestamp)
                               : std::nullopt;
  const std::int64_t ts_ms =
      parsed_ts ? *parsed_ts : (asst.timestamp_ms > 0 ? asst.timestamp_ms : 0);
  if (!entry.timestamp.empty()) {
    occ.updated_at = entry.timestamp;
  } else if (ts_ms > 0) {
    occ.updated_at = detail::FormatIsoTimestampMs(ts_ms);
  }
  occ.prompt_cache_ttl_ms = ResolvePromptCacheTtlMs(u, options);
  if (occ.prompt_cache_ttl_ms && ts_ms > 0) {
    occ.prompt_cache_expires_at =
        detail::FormatIsoTimestampMs(ts_ms + *occ.prompt_cache_ttl_ms);
  }
  return occ;
}

void ApplyAssistantToolCallDelta(ReadModelBase& next,
                                 const AssistantToolCallDelta& v) {
  for (StreamingToolCall& tc : next.streaming_tool_calls) {
    if (tc.index == v.index) {
      if (tc.id.empty() && !v.id.empty()) tc.id = v.id;
      if (tc.name.empty() && !v.name.empty()) tc.name = v.name;
      tc.arguments_json += v.arguments_delta;
      return;
    }
  }
  next.streaming_tool_calls.push_back({.index = v.index,
                                       .id = v.id,
                                       .name = v.name,
                                       .arguments_json = v.arguments_delta});
}

void ApplyBranchSwitched(ReadModelBase& next, const BranchSwitched& v) {
  next.active_cursor = v.active_cursor;
  next.lineage = v.lineage;
  next.has_committed_genesis = HasCommittedGenesis(next);
  if (v.session_name.has_value()) {
    next.session_name = *v.session_name;
  }
  if (v.provider.has_value()) {
    next.provider = *v.provider;
  }
  if (v.model.has_value()) {
    next.model = *v.model;
  }
  if (v.thinking_level.has_value()) {
    next.thinking_level = *v.thinking_level;
  }
  if (v.plan_mode.has_value()) {
    next.plan_mode = *v.plan_mode;
  }
  if (v.has_planning_state) {
    next.todo_list = v.todo_list;
    next.proposed_plan = v.proposed_plan;
  } else {
    next.todo_list = ReplayTodoList(next);
    next.proposed_plan = ReplayProposedPlan(next);
  }
  if (v.compaction_count.has_value()) {
    next.recovery.compaction_count = *v.compaction_count;
    return;
  }
  std::uint64_t compactions = 0;
  for (const ReadRecord* rec : ActiveLineageRecords(next)) {
    if (rec != nullptr && rec->record != nullptr &&
        std::holds_alternative<CompactionBoundaryRecord>(*rec->record)) {
      ++compactions;
    }
  }
  next.recovery.compaction_count = compactions;
}

}  // namespace rm_detail

// ---- RunOutcome -------------------------------------------------------------

RunOutcome ClassifyRunOutcome(const pike::Error& terminal_error,
                              bool interrupt_requested) noexcept {
  return (interrupt_requested ||
          terminal_error.code == pike::ErrorCode::kCancelled)
             ? RunOutcome::kAborted
             : RunOutcome::kError;
}

std::string_view FormatStopReason(pike::ai::FinishReason reason,
                                  RunOutcome outcome) noexcept {
  switch (outcome) {
    case RunOutcome::kAborted:
      return "aborted";
    case RunOutcome::kError:
      return "error";
    case RunOutcome::kCompleted:
      break;
  }
  switch (reason) {
    case pike::ai::FinishReason::kStop:
      return "stop";
    case pike::ai::FinishReason::kLength:
      return "length";
    case pike::ai::FinishReason::kToolCalls:
      return "tool_calls";
    case pike::ai::FinishReason::kContentFilter:
      return "error";
  }
  return "stop";
}

// ---- ReadModel projections --------------------------------------------------

void ApplyReadModelPatchInPlace(ReadModelBase& next,
                                const ReadModelPatch& patch) {
  auto clear_transient = [&]() {
    next.streaming_text.clear();
    next.streaming_reasoning.clear();
    next.streaming_tool_calls.clear();
    next.active_tools.clear();
    next.pending_interactions.clear();
  };
  auto clear_error = [&]() {
    next.last_error_code.clear();
    next.last_error_message.clear();
  };
  next.revision = patch.revision;
  std::visit(
      pike::Overloaded{
          [&](const PromptAdmitted& v) {
            next.status = SessionStatus::kRunning;
            next.prompt = v.prompt;
            next.active_turn_id = v.turn_id;
            next.last_prompt_dropped = false;
            clear_transient();
            const std::uint64_t compactions = next.recovery.compaction_count;
            next.recovery = ReadRecoveryState{};
            next.recovery.compaction_count = compactions;
            ++next.prompt_runs;
            next.interrupt_requested = false;
            clear_error();
          },
          [&](const QueuedPromptsChanged& v) {
            next.queued_prompts = v.prompts;
          },
          [&](const AssistantTextDelta& v) { next.streaming_text += v.text; },
          [&](const AssistantReasoningDelta& v) {
            next.streaming_reasoning += v.text;
          },
          [&](const AssistantToolCallDelta& v) {
            rm_detail::ApplyAssistantToolCallDelta(next, v);
          },
          [&](const RecordAppended& v) {
            if (const auto* bh = std::get_if<BranchHeadRecord>(&v.record)) {
              next.active_cursor = bh->target_id.value_or("");
              rm_detail::AppendRecord(next, v.record_id, v.parent_id, v.record,
                                      v.timestamp, v.turn_id);
              const auto active = ActiveLineageRecords(next);
              next.lineage.clear();
              next.lineage.reserve(active.size());
              for (const ReadRecord* r : active) {
                next.lineage.push_back(r->id);
              }
              next.has_committed_genesis = rm_detail::HasCommittedGenesis(next);
              next.todo_list = ReplayTodoList(next);
              next.proposed_plan = ReplayProposedPlan(next);
            } else {
              next.active_cursor = v.record_id;
              rm_detail::AppendRecord(next, v.record_id, v.parent_id, v.record,
                                      v.timestamp, v.turn_id);
              if (std::holds_alternative<SessionGenesisRecord>(v.record)) {
                next.has_committed_genesis = true;
              }
            }
            if (std::holds_alternative<CompactionBoundaryRecord>(v.record)) {
              next.recovery.phase = RecoveryPhase::kIdle;
              next.recovery.retry_remaining_ms = 0;
              next.recovery.error_code.clear();
              ++next.recovery.compaction_count;
            }
          },
          [&](const ToolStarted& v) {
            std::erase_if(next.active_tools, [&](const ActiveToolExecution& t) {
              return t.tool_call_id == v.tool.tool_call_id;
            });
            next.active_tools.push_back(v.tool);
          },
          [&](const ToolOutputDelta& v) {
            if (auto* t = rm_detail::FindActiveTool(next, v.tool_call_id)) {
              rm_detail::AppendTail(v.stream == ReadToolStream::kStdout
                                        ? t->stdout_tail
                                        : t->stderr_tail,
                                    v.text);
            }
          },
          [&](const ToolProgressUpdated& v) {
            if (auto* t = rm_detail::FindActiveTool(next, v.tool_call_id)) {
              t->progress_json = v.progress_json;
            }
          },
          [&](const ToolPhaseChanged& v) {
            if (auto* t = rm_detail::FindActiveTool(next, v.tool_call_id)) {
              t->running = v.running;
            }
          },
          [&](const ToolCompleted& v) {
            std::erase_if(next.active_tools, [&](const ActiveToolExecution& t) {
              return t.tool_call_id == v.tool_call_id;
            });
            next.active_cursor = v.record_id;
            rm_detail::AppendRecord(next, v.record_id, v.parent_id, v.record,
                                    v.timestamp, v.turn_id);
          },
          [&](const BackgroundJobStarted& v) {
            std::erase_if(next.active_background_jobs,
                          [&](const pike::tools::BackgroundJobSnapshot& j) {
                            return j.job_id == v.job.job_id;
                          });
            next.active_background_jobs.push_back(v.job);
          },
          [&](const BackgroundJobFinished& v) {
            std::erase_if(next.active_background_jobs,
                          [&](const pike::tools::BackgroundJobSnapshot& j) {
                            return j.job_id == v.job.job_id;
                          });
          },
          [](const UserBashOutputDelta&) {},
          [](const UserBashFinished&) {},
          [&](const BranchSwitched& v) {
            rm_detail::ApplyBranchSwitched(next, v);
          },
          [&](const InterruptRequested&) { next.interrupt_requested = true; },
          [&](const RecoveryRetryScheduled& v) {
            next.recovery.phase = RecoveryPhase::kRetryScheduled;
            next.recovery.retry_attempt = v.attempt;
            next.recovery.retry_budget = v.budget;
            next.recovery.retry_delay_ms = v.delay_ms;
            next.recovery.retry_remaining_ms = v.remaining_ms;
            next.recovery.error_code = v.error_code;
            next.streaming_text.clear();
            next.streaming_reasoning.clear();
            next.streaming_tool_calls.clear();
          },
          [&](const RecoveryRetryCountdown& v) {
            if (next.recovery.phase == RecoveryPhase::kRetryScheduled) {
              next.recovery.retry_attempt = v.attempt;
              next.recovery.retry_remaining_ms = v.remaining_ms;
            }
          },
          [&](const RecoveryRetryStarted&) {
            next.recovery.phase = RecoveryPhase::kIdle;
            next.recovery.retry_remaining_ms = 0;
          },
          [&](const CompactionStarted& v) {
            next.recovery.phase = RecoveryPhase::kCompacting;
            next.recovery.retry_remaining_ms = 0;
            next.recovery.error_code = v.error_code;
          },
          [&](const CompactionFinished&) {
            next.recovery.phase = RecoveryPhase::kIdle;
            next.recovery.retry_remaining_ms = 0;
            next.recovery.error_code.clear();
          },
          [&](const CompactionCompleted&) {
            next.recovery.phase = RecoveryPhase::kIdle;
            next.recovery.retry_remaining_ms = 0;
            next.recovery.error_code.clear();
          },
          [&](const SessionSettingsChanged& v) {
            auto assign = [](auto& dst, const auto& opt) {
              if (opt.has_value()) {
                dst = *opt;
              }
            };
            assign(next.provider, v.provider);
            assign(next.model, v.model);
            assign(next.thinking_level, v.thinking_level);
            assign(next.cache_retention, v.cache_retention);
            assign(next.prompt_cache_scope, v.prompt_cache_scope);
            assign(next.steering_mode, v.steering_mode);
            assign(next.follow_up_mode, v.follow_up_mode);
            assign(next.auto_compaction_enabled, v.auto_compaction_enabled);
            assign(next.auto_retry_enabled, v.auto_retry_enabled);
            assign(next.session_locator, v.session_locator);
            if (v.user_settings) {
              next.resources.settings = *v.user_settings;
              next.resources.enable_skill_commands =
                  v.user_settings->tui.enable_skill_commands;
            }
          },
          [&](const RunFinished& v) {
            next.status = SessionStatus::kIdle;
            next.last_turn_id =
                !v.turn_id.empty() ? v.turn_id : next.active_turn_id;
            next.active_turn_id.clear();
            next.last_prompt_dropped = v.prompt_dropped;
            clear_transient();
            next.interrupt_requested = false;
            next.recovery.phase = RecoveryPhase::kIdle;
            next.recovery.retry_remaining_ms = 0;
            next.last_outcome = v.outcome;
            if (next.proposed_plan.has_value() &&
                next.proposed_plan->streaming) {
              next.proposed_plan = ReplayProposedPlan(next);
            }
            if (v.outcome == RunOutcome::kError) {
              next.last_error_code = v.error_code;
              next.last_error_message = v.error_message;
              next.recovery.error_code = v.error_code;
            } else {
              clear_error();
              next.recovery.error_code.clear();
            }
          },
          [&](const SessionReplaced& v) {
            next.session_id = v.session_id;
            next.session_timestamp = v.session_timestamp;
            next.session_locator = v.session_locator;
            next.session_dir = v.session_dir;
            next.cwd = v.cwd;
            next.parent_session = v.parent_session;
            next.session_name = v.session_name;
            next.provider = v.provider;
            next.model = v.model;
            next.thinking_level = v.thinking_level;
            next.plan_mode = v.plan_mode;
            next.persisted = v.persisted;
            next.status = SessionStatus::kIdle;
            next.active_cursor = v.active_cursor;
            next.lineage = v.lineage;
            next.records = v.records;
            next.unsupported_record_count = v.unsupported_record_count;
            next.has_deferred_prefix = v.has_deferred_prefix;
            next.has_committed_genesis = rm_detail::HasCommittedGenesis(next);
            next.labels = v.labels;
            next.prompt.clear();
            next.active_turn_id.clear();
            next.last_turn_id.clear();
            next.last_prompt_dropped = false;
            clear_transient();
            next.active_background_jobs.clear();
            next.recovery = ReadRecoveryState{};
            next.recovery.compaction_count = v.compaction_count;
            next.queued_prompts.clear();
            next.interrupt_requested = false;
            next.last_outcome = RunOutcome::kCompleted;
            clear_error();
            next.forked_editor_text = v.forked_editor_text;
            next.context_occupancy = v.context_occupancy;
            next.turn_telemetry = v.turn_telemetry;
            next.todo_list = v.todo_list;
            next.proposed_plan = v.proposed_plan;
          },
          [&](const SessionHistoryHydrated& v) {
            next.session_name = v.session_name;
            next.active_cursor = v.active_cursor;
            next.lineage = v.lineage;
            next.records = v.records;
            next.unsupported_record_count = v.unsupported_record_count;
            next.has_deferred_prefix = false;
            next.has_committed_genesis = rm_detail::HasCommittedGenesis(next);
            next.labels = v.labels;
            next.todo_list = ReplayTodoList(next);
            if (!next.proposed_plan.has_value() ||
                !next.proposed_plan->streaming) {
              next.proposed_plan = ReplayProposedPlan(next);
            }
          },
          [&](const SessionExported& v) {
            next.last_export_path = v.output_path;
          },
          [&](const ResourcesReloaded& v) {
            next.resources = v.resources;
            const auto& m = v.resources.settings;
            next.steering_mode = std::string{
                pike::config::QueueDeliveryModeName(m.steering_mode)};
            next.follow_up_mode = std::string{
                pike::config::QueueDeliveryModeName(m.follow_up_mode)};
            next.auto_compaction_enabled = m.compaction.enabled;
            next.auto_retry_enabled = m.retry.enabled;
            if (v.thinking_level) {
              next.thinking_level = *v.thinking_level;
            }
            if (v.cache_retention) {
              next.cache_retention = *v.cache_retention;
            }
            if (v.prompt_cache_scope) {
              next.prompt_cache_scope = *v.prompt_cache_scope;
            }
          },
          [&](const McpStateUpdated& v) {
            next.mcp_servers = v.servers;
            next.last_mcp_status = v.status_message;
          },
          [&](const TurnTelemetryUpdated& v) {
            next.context_occupancy = v.context_occupancy;
            next.turn_telemetry = v.turn_telemetry;
          },
          [&](const ExecutionPolicyChanged& v) {
            next.execution_policy = v.policy;
          },
          [&](const PlanModeChanged& v) { next.plan_mode = v.plan_mode; },
          [&](const InteractionOpened& v) {
            std::erase_if(
                next.pending_interactions, [&](const PendingInteraction& p) {
                  return p.interaction_id == v.interaction.interaction_id;
                });
            next.pending_interactions.push_back(v.interaction);
            if (!v.interaction.tool_call_id.empty()) {
              if (auto* t = rm_detail::FindActiveTool(
                      next, v.interaction.tool_call_id)) {
                t->awaiting_interaction_id = v.interaction.interaction_id;
              }
            }
          },
          [&](const InteractionResolved& v) {
            std::erase_if(next.pending_interactions,
                          [&](const PendingInteraction& p) {
                            return p.interaction_id == v.interaction_id;
                          });
            for (ActiveToolExecution& t : next.active_tools) {
              if (t.awaiting_interaction_id ==
                  std::optional<std::string>{v.interaction_id}) {
                t.awaiting_interaction_id.reset();
              }
            }
          },
          [&](const TodoListUpdated& v) {
            next.todo_list = TodoListState{
                .explanation = v.explanation,
                .items = v.items,
            };
          },
          [&](const ProposedPlanDelta& v) {
            next.proposed_plan = ProposedPlanState{
                .plan_id = v.plan_id,
                .title = v.title,
                .plan_markdown = v.plan_markdown,
                .streaming = v.streaming,
            };
          },
          [&](const ProposedPlanCommitted& v) {
            next.proposed_plan = ProposedPlanState{
                .plan_id = v.plan_id,
                .title = v.title,
                .plan_markdown = v.plan_markdown,
                .streaming = v.streaming,
            };
          },
          [&](const SessionClosed&) {
            next.status = SessionStatus::kClosed;
            next.active_turn_id.clear();
            clear_transient();
            next.active_background_jobs.clear();
            next.recovery.phase = RecoveryPhase::kIdle;
            next.recovery.retry_remaining_ms = 0;
          },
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

bool ActiveBranchHasTurn(const ReadModelBase& base, std::string_view turn_id) {
  if (turn_id.empty()) {
    return false;
  }
  const auto active = ActiveLineageRecords(base);
  return std::any_of(active.begin(), active.end(), [&](const ReadRecord* rec) {
    return rec != nullptr && rec->turn_id.has_value() &&
           *rec->turn_id == turn_id;
  });
}

std::vector<const ReadRecord*> ActiveContextRecords(const ReadModelBase& base) {
  std::vector<const ReadRecord*> lineage;
  const bool dense_lineage =
      base.lineage.size() == base.records.size() &&
      std::equal(base.lineage.begin(), base.lineage.end(), base.records.begin(),
                 [](const std::string& id, const ReadRecord& rec) {
                   return id == rec.id;
                 });
  if (dense_lineage) {
    lineage.reserve(base.records.size());
    for (const ReadRecord& rec : base.records) {
      lineage.push_back(&rec);
    }
  } else {
    lineage = ActiveLineageRecords(base);
  }
  std::vector<detail::LineageEntry> entries;
  entries.reserve(lineage.size());
  for (const ReadRecord* rec : lineage) {
    if (!rec->record) {
      continue;
    }
    entries.push_back({.record_id = rec->id, .record = rec->record.get()});
  }
  const detail::ActiveWindow window = detail::ResolveActiveWindow(entries);
  if (window.last_boundary == lineage.size()) {
    return lineage;
  }

  std::vector<const ReadRecord*> out;
  out.reserve((lineage.size() - window.span_start) + 1U);
  out.push_back(lineage[window.last_boundary]);
  for (std::size_t i = window.span_start; i < lineage.size(); ++i) {
    const ReadRecord* rec = lineage[i];
    if (!rec->record ||
        std::holds_alternative<CompactionBoundaryRecord>(*rec->record)) {
      continue;
    }
    if (i < window.last_boundary &&
        std::holds_alternative<SessionGenesisRecord>(*rec->record)) {
      continue;
    }
    out.push_back(rec);
  }
  return out;
}

SessionStats ComputeSessionStats(
    const ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& active_model) {
  SessionStats stats;
  if (active_model) {
    stats.context_window = active_model->context_window;
  }
  for (const ReadRecord& entry : base.records) {
    if (!entry.record) {
      continue;
    }
    std::visit(
        pike::Overloaded{
            [&](const UserPromptRecord&) {
              ++stats.user_messages;
              ++stats.total_messages;
            },
            [&](const AssistantTurnRecord& rec) {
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
              if (rec.usage) {
                rm_detail::AccumulateStatsUsage(*rec.usage, stats, rec.model,
                                                active_model);
              }
            },
            [&](const ToolExecutionRecord&) {
              ++stats.tool_results;
              ++stats.total_messages;
            },
            [&](const UserBashRecord&) {
              ++stats.bash_commands;
              ++stats.total_messages;
            },
            [&](const UsageRecord& rec) {
              rm_detail::AccumulateStatsUsage(rec.usage, stats, rec.model,
                                              active_model);
            },
            [&](const BranchSummaryRecord& rec) {
              if (rec.usage) {
                rm_detail::AccumulateStatsUsage(*rec.usage, stats, rec.model,
                                                active_model);
              }
            },
            [](const BranchHeadRecord&) {},
            [&](const CompactionBoundaryRecord& rec) {
              if (rec.usage) {
                rm_detail::AccumulateStatsUsage(*rec.usage, stats, rec.model,
                                                active_model);
              }
            },
            [](const SessionGenesisRecord&) {},
            [](const RuntimeContextDeltaRecord&) {},
            [](const CustomMessageRecord&) {},
            [](const ModelChangeRecord&) {},
            [](const ThinkingLevelChangeRecord&) {},
            [](const LabelRecord&) {},
            [](const SessionInfoRecord&) {},
            [](const CodemodeStoreRecord&) {},
            [](const ContextHandoffRecord&) {},
        },
        *entry.record);
  }
  const auto lineage = ActiveLineageRecords(base);
  for (auto it = lineage.rbegin(); it != lineage.rend(); ++it) {
    if ((*it)->record &&
        std::holds_alternative<CompactionBoundaryRecord>(*(*it)->record)) {
      break;
    }
    const auto* asst = std::get_if<AssistantTurnRecord>((*it)->record.get());
    if (!asst || !asst->usage || asst->stop_reason == "aborted" ||
        asst->stop_reason == "error") {
      continue;
    }
    if (const std::int64_t tokens =
            detail::CalculateContextTokens(*asst->usage);
        tokens > 0) {
      stats.context_tokens = tokens;
      break;
    }
  }
  return stats;
}

std::optional<ContextOccupancy> ComputeContextOccupancy(
    const ReadModelBase& base, const TurnTelemetryOptions& options) {
  const auto lineage = ActiveLineageRecords(base);
  for (auto it = lineage.rbegin(); it != lineage.rend(); ++it) {
    if (!(*it)->record) {
      continue;
    }
    if (std::holds_alternative<CompactionBoundaryRecord>(*(*it)->record)) {
      break;
    }
    const auto* asst = std::get_if<AssistantTurnRecord>((*it)->record.get());
    if (!asst || !asst->usage || asst->stop_reason == "aborted" ||
        asst->stop_reason == "error") {
      continue;
    }
    if (detail::CalculateContextTokens(*asst->usage) <= 0) {
      continue;
    }
    return rm_detail::BuildContextOccupancyFromRecord(**it, *asst, *asst->usage,
                                                      options);
  }
  return std::nullopt;
}

TurnTelemetry ComputeTurnTelemetry(const ReadModelBase& base,
                                   std::string_view turn_id,
                                   const TurnTelemetryOptions& options) {
  TurnTelemetry out{
      .turn_id = std::string{turn_id},
      .billed_usage = {.turn_id = std::string{turn_id}},
  };
  if (turn_id.empty()) {
    return out;
  }
  const ReadRecord* latest_asst_entry = nullptr;
  const AssistantTurnRecord* latest_asst = nullptr;
  for (const ReadRecord& entry : base.records) {
    if (!entry.record || !entry.turn_id || *entry.turn_id != turn_id) {
      continue;
    }
    std::visit(
        pike::Overloaded{
            [&](const AssistantTurnRecord& rec) {
              if (rec.usage) {
                rm_detail::AccumulateBilledUsage(*rec.usage, out.billed_usage,
                                                 rec.model,
                                                 options.active_model);
                if (rec.stop_reason != "aborted" &&
                    rec.stop_reason != "error" &&
                    detail::CalculateContextTokens(*rec.usage) > 0) {
                  latest_asst_entry = &entry;
                  latest_asst = &rec;
                }
              }
            },
            [&](const UsageRecord& rec) {
              rm_detail::AccumulateBilledUsage(rec.usage, out.billed_usage,
                                               rec.model, options.active_model);
            },
            [&](const CompactionBoundaryRecord& rec) {
              latest_asst_entry = nullptr;
              latest_asst = nullptr;
              if (rec.usage) {
                rm_detail::AccumulateBilledUsage(*rec.usage, out.billed_usage,
                                                 rec.model,
                                                 options.active_model);
              }
            },
            [&](const BranchSummaryRecord& rec) {
              if (rec.usage) {
                rm_detail::AccumulateBilledUsage(*rec.usage, out.billed_usage,
                                                 rec.model,
                                                 options.active_model);
              }
            },
            [](const auto&) {},
        },
        *entry.record);
  }
  if (latest_asst_entry != nullptr && latest_asst != nullptr &&
      latest_asst->usage.has_value()) {
    out.context_occupancy = rm_detail::BuildContextOccupancyFromRecord(
        *latest_asst_entry, *latest_asst, *latest_asst->usage, options);
  }
  return out;
}

std::optional<std::string> ExtractLastAssistantText(const ReadModelBase& base) {
  const auto records = ActiveLineageRecords(base);
  for (auto it = records.rbegin(); it != records.rend(); ++it) {
    const auto* asst = std::get_if<AssistantTurnRecord>((*it)->record.get());
    if (!asst) {
      continue;
    }
    const std::string_view trimmed = pike::TrimAscii(asst->text);
    if (asst->stop_reason != "stop" && trimmed.empty()) {
      continue;
    }
    return trimmed.empty() ? std::nullopt
                           : std::optional<std::string>{std::string{trimmed}};
  }
  return std::nullopt;
}

std::vector<ForkableUserMessage> ListForkableUserMessages(
    const ReadModelBase& base) {
  std::vector<ForkableUserMessage> out;
  for (const ReadRecord& rec : base.records) {
    if (const auto* user = std::get_if<UserPromptRecord>(rec.record.get());
        user && !user->text.empty()) {
      out.push_back({.entry_id = rec.id, .text = user->text});
    }
  }
  return out;
}

std::vector<ResourceCommand> ListResourceCommands(const ReadModelBase& base) {
  std::vector<ResourceCommand> out;
  out.reserve(2U + base.resources.prompt_templates.size() +
              (base.resources.enable_skill_commands
                   ? base.resources.skills.size()
                   : 0U));
  out.push_back(
      {.name = "plan",
       .description =
           "Toggle Plan Mode or submit a prompt in read-only Plan Mode",
       .file_path = {},
       .source = ResourceCommandSource::kBuiltin});
  out.push_back({.name = "compact",
                 .description = "Compact conversation history",
                 .file_path = {},
                 .source = ResourceCommandSource::kBuiltin});
  for (const pike::config::PromptTemplate& pt :
       base.resources.prompt_templates) {
    out.push_back({.name = pt.name,
                   .description = pt.description,
                   .file_path = pt.file_path,
                   .source = ResourceCommandSource::kPrompt});
  }
  if (base.resources.enable_skill_commands) {
    for (const pike::config::Skill& s : base.resources.skills) {
      out.push_back({.name = "skill:" + s.name,
                     .description = s.description,
                     .file_path = s.file_path,
                     .source = ResourceCommandSource::kSkill});
    }
  }
  return out;
}

// ---- ReadModelBroker --------------------------------------------------------

ReadModelBroker::ReadModelBroker(ReadModelBase initial_state)
    : state_(std::move(initial_state)) {}

ReadModelBroker::~ReadModelBroker() { lifetime_.Invalidate(); }

void ReadModelBroker::DrainOutbox() {
  const auto self = lifetime_.Weak();
  notifying_ = true;
  while (!outbox_.empty()) {
    ReadModelPatch next = std::move(outbox_.front());
    outbox_.pop_front();
    Notify(next);
    if (!self.Alive()) {
      return;
    }
  }
  notifying_ = false;
  std::erase_if(subscribers_, [](const std::unique_ptr<Subscriber>& sub) {
    return sub->unsubscribed;
  });
}

void ReadModelBroker::Publish(ReadModelPatchPayload payload) {
  ReadModelPatch patch{.revision = state_.revision + 1,
                       .payload = std::move(payload)};
  ApplyReadModelPatchInPlace(state_, patch);
  outbox_.push_back(std::move(patch));
  if (!notifying_) {
    DrainOutbox();
  }
}

void ReadModelBroker::Notify(const ReadModelPatch& patch) {
  const auto self = lifetime_.Weak();
  for (std::size_t i = 0; i < subscribers_.size(); ++i) {
    Subscriber* sub = subscribers_[i].get();
    if (sub->unsubscribed || patch.revision <= sub->notified_revision) {
      continue;
    }
    sub->notified_revision = patch.revision;
    if (sub->live) {
      auto live_cb = sub->live;
      live_cb(ReadModelEvent{patch});
      if (!self.Alive()) {
        return;
      }
    }
  }
}

std::uint64_t ReadModelBroker::Subscribe(
    std::function<void(const ReadModelEvent&)> live) {
  auto sub = std::make_unique<Subscriber>();
  sub->id = next_subscription_id_++;
  sub->live = std::move(live);
  sub->notified_revision = state_.revision;
  const std::uint64_t id = sub->id;
  subscribers_.push_back(std::move(sub));
  if (Subscriber& reg = *subscribers_.back(); reg.live) {
    const auto self = lifetime_.Weak();
    auto live_cb = reg.live;
    const bool was_notifying = notifying_;
    notifying_ = true;
    live_cb(ReadModelEvent{state_});
    if (!self.Alive()) {
      return id;
    }
    notifying_ = was_notifying;
    if (!notifying_) {
      DrainOutbox();
    }
  }
  return id;
}

void ReadModelBroker::Unsubscribe(std::uint64_t id) noexcept {
  for (auto it = subscribers_.begin(); it != subscribers_.end(); ++it) {
    if ((*it)->id != id) {
      continue;
    }
    (*it)->unsubscribed = true;
    (*it)->live = {};
    if (!notifying_) {
      subscribers_.erase(it);
    }
    return;
  }
}

std::optional<TodoListState> ParseTodoListDetailsJson(
    std::string_view details_json) {
  if (details_json.empty()) {
    return std::nullopt;
  }
  auto doc = pike::json::ParseDoc(details_json);
  if (!doc || !doc->Root().IsObject()) {
    return std::nullopt;
  }
  const pike::json::View root = doc->Root();
  if (root.GetString("kind") != std::optional<std::string_view>{"todo_list"}) {
    return std::nullopt;
  }
  const pike::json::View items_view = root.Find("items");
  if (!items_view.IsArray()) {
    return std::nullopt;
  }
  TodoListState out;
  if (const auto exp = root.GetString("explanation")) {
    out.explanation = std::string{*exp};
  }
  for (auto it = items_view.ArrayIter(); it.Next();) {
    const pike::json::View item = it.Value();
    if (!item.IsObject()) {
      return std::nullopt;
    }
    const auto text = item.GetString("text");
    const auto status = item.GetString("status");
    if (!text || !status) {
      return std::nullopt;
    }
    TodoListItem parsed{
        .text = std::string{*text},
        .status = std::string{*status},
    };
    if (const auto id = item.GetString("id")) {
      parsed.id = std::string{*id};
    }
    out.items.push_back(std::move(parsed));
  }
  return out;
}

std::optional<ProposedPlanState> ParseProposedPlanDetailsJson(
    std::string_view details_json) {
  if (details_json.empty()) {
    return std::nullopt;
  }
  auto doc = pike::json::ParseDoc(details_json);
  if (!doc || !doc->Root().IsObject()) {
    return std::nullopt;
  }
  const pike::json::View root = doc->Root();
  if (root.GetString("kind") !=
      std::optional<std::string_view>{"proposed_plan"}) {
    return std::nullopt;
  }
  const auto plan_id = root.GetString("plan_id");
  const auto plan_markdown = root.GetString("plan_markdown");
  if (!plan_id || !plan_markdown) {
    return std::nullopt;
  }
  ProposedPlanState out{
      .plan_id = std::string{*plan_id},
      .plan_markdown = std::string{*plan_markdown},
      .streaming = false,
  };
  if (const auto title = root.GetString("title")) {
    out.title = std::string{*title};
  }
  return out;
}

std::optional<TodoListState> ReplayTodoList(const ReadModelBase& base) {
  const auto active = ActiveLineageRecords(base);
  for (auto it = active.rbegin(); it != active.rend(); ++it) {
    const ReadRecord* rec = *it;
    if (!rec || !rec->record) {
      continue;
    }
    const auto* tool = std::get_if<ToolExecutionRecord>(rec->record.get());
    if (!tool || !tool->success || tool->tool_name != "update_todo" ||
        tool->details_json.empty()) {
      continue;
    }
    if (auto parsed = ParseTodoListDetailsJson(tool->details_json)) {
      return parsed;
    }
  }
  return std::nullopt;
}

std::optional<ProposedPlanState> ReplayProposedPlan(const ReadModelBase& base) {
  const auto active = ActiveLineageRecords(base);
  for (auto it = active.rbegin(); it != active.rend(); ++it) {
    const ReadRecord* rec = *it;
    if (!rec || !rec->record) {
      continue;
    }
    const auto* tool = std::get_if<ToolExecutionRecord>(rec->record.get());
    if (!tool || !tool->success || tool->tool_name != "propose_plan" ||
        tool->details_json.empty()) {
      continue;
    }
    if (auto parsed = ParseProposedPlanDetailsJson(tool->details_json)) {
      return parsed;
    }
  }
  return std::nullopt;
}

}  // namespace pike::session
