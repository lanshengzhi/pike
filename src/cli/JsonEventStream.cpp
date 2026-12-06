#include "JsonEventStream.hpp"

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::json {

template <>
struct JsonStruct<pike::session::ActiveBackgroundJob> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ActiveBackgroundJob;
    return std::make_tuple(
        Field("job_id", &T::job_id), Field("tool_call_id", &T::tool_call_id),
        Field("display_command", &T::display_command),
        Field("started_ms", &T::started_ms),
        Field("spill_path", &T::spill_path, {.omit_empty = true}),
        Field("running", &T::running),
        Field("auto_backgrounded", &T::auto_backgrounded));
  }
};

template <>
struct JsonStruct<pike::tools::BackgroundJobSummary> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::BackgroundJobSummary;
    return std::make_tuple(
        Field("job_id", &T::job_id), Field("tool_call_id", &T::tool_call_id),
        Field("display_command", &T::display_command),
        Field("execution_stop", &T::execution_stop),
        Field("exit_code", &T::exit_code), Field("signal", &T::signal),
        Field("signal_name", &T::signal_name, {.omit_empty = true}),
        Field("wall_time_ms", &T::wall_time_ms), Field("success", &T::success),
        Field("truncated", &T::truncated), Field("binary", &T::binary),
        Field("orphaned_processes_killed", &T::orphaned_processes_killed),
        Field("stopped_by_request", &T::stopped_by_request),
        Field("spill_path", &T::spill_path, {.omit_empty = true}));
  }
};

}  // namespace pike::json

namespace pike::cli::detail {
namespace {

template <typename Fn>
void EmitEvent(std::vector<std::string>& out, std::string_view type,
               const Fn& fn) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", type);
  fn(w);
  w.EndObject();
  out.push_back(w.Finish());
}

void EmitSimpleEvent(std::vector<std::string>& out, std::string_view type) {
  EmitEvent(out, type, [](pike::json::Writer&) {});
}

template <typename Fn>
void EmitMsgUpdate(std::vector<std::string>& out,
                   const pike::ai::TokenUsage& usage, std::string_view kind,
                   std::size_t idx, const Fn& fn) {
  EmitEvent(out, "message_update", [&](pike::json::Writer& w) {
    w.Key("usage");
    pike::session::WriteTokenUsageJson(w, usage, true);
    w.BeginObject("assistantMessageEvent");
    w.Field("type", kind);
    w.Field("contentIndex", idx);
    fn(w);
    w.EndObject();
  });
}

pike::json::RawJson RawJsonOrEmpty(std::string_view raw) {
  return (!raw.empty() && pike::json::ParseDoc(raw).has_value())
             ? pike::json::RawJson{std::string{raw}}
             : pike::json::RawJson{"{}"};
}

void EmitEntryAppended(std::string_view id, std::string_view parent_id,
                       std::string_view ts,
                       const pike::session::ConversationRecord& rec,
                       std::vector<std::string>& out) {
  if (id.empty()) return;
  EmitEvent(out, "entry_appended", [&](pike::json::Writer& w) {
    w.Key("entry");
    pike::session::WriteSessionEntryJson(w, id, parent_id, ts, rec);
  });
}

void EmitMessageStartEnd(const pike::json::RawJson& msg,
                         std::vector<std::string>& out) {
  for (std::string_view t : {"message_start", "message_end"}) {
    EmitEvent(out, t, [&](pike::json::Writer& w) { w.Field("message", msg); });
  }
}

void WriteTreeNode(
    pike::json::Writer& w, std::size_t idx,
    const std::vector<pike::session::ReadRecord>& records,
    const std::vector<std::vector<std::size_t>>& children,
    const std::unordered_map<std::string_view, const pike::session::ReadLabel*>&
        labels) {
  const auto& rec = records[idx];
  w.BeginObject();
  w.Key("entry");
  if (rec.record) {
    pike::session::WriteSessionEntryJson(w, rec.id, rec.parent_id,
                                         rec.timestamp, *rec.record);
  } else {
    w.BeginObject();
    w.EndObject();
  }
  w.BeginArray("children");
  for (const std::size_t c : children[idx]) {
    WriteTreeNode(w, c, records, children, labels);
  }
  w.EndArray();
  if (const auto it = labels.find(rec.id);
      it != labels.end() && it->second != nullptr) {
    w.Field("label", it->second->label);
    WriteOptNonEmpty(w, "labelTimestamp", it->second->timestamp);
  }
  w.EndObject();
}

}  // namespace

void WriteOptNonEmpty(pike::json::Writer& w, std::string_view key,
                      std::string_view s) {
  if (!s.empty()) w.Field(key, s);
}

void WriteNullableString(pike::json::Writer& w, std::string_view key,
                         std::string_view s) {
  if (s.empty())
    w.NullField(key);
  else
    w.Field(key, s);
}

void WriteActiveBackgroundJobJson(pike::json::Writer& w,
                                  const pike::session::ActiveBackgroundJob& j) {
  pike::json::ToJson(w, j);
}

void JsonEventEmitter::Reset() { *this = JsonEventEmitter{}; }

void JsonEventEmitter::EnsureTurnStarted(std::vector<std::string>& out) {
  if (in_turn_) return;
  in_turn_ = true;
  EmitSimpleEvent(out, "turn_start");
}

void JsonEventEmitter::EnsureAssistantStarted(
    const pike::session::ReadModelBase& snap,
    pike::ai::ModelRuntime::ConstCatalogView catalog,
    std::vector<std::string>& out) {
  EnsureTurnStarted(out);
  if (in_assistant_msg_) return;
  in_assistant_msg_ = true;
  active_block_ = BlockKind::kNone;
  content_index_ = 0;
  block_buffer_.clear();
  current_usage_ = {};
  const auto wire = catalog.ResolveWireInfo(snap.provider);
  const std::int64_t now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  EmitEvent(out, "message_start", [&](pike::json::Writer& w) {
    w.BeginObject("message");
    w.Field("role", "assistant");
    w.BeginArray("content");
    w.EndArray();
    w.Field("api", wire.api);
    w.Field("provider", snap.provider);
    w.Field("model", snap.model);
    w.Key("usage");
    pike::session::WriteTokenUsageJson(w, current_usage_, true);
    w.Field("stopReason", "pending");
    w.Field("timestamp", now_ms);
    w.EndObject();
  });
}

void JsonEventEmitter::CloseActiveBlock(std::vector<std::string>& out) {
  if (active_block_ == BlockKind::kNone) return;
  EmitMsgUpdate(
      out, current_usage_,
      active_block_ == BlockKind::kThinking ? "thinking_end" : "text_end",
      content_index_,
      [&](pike::json::Writer& w) { w.Field("content", block_buffer_); });
  active_block_ = BlockKind::kNone;
  block_buffer_.clear();
  ++content_index_;
}

void JsonEventEmitter::EmitTurnEnd(std::vector<std::string>& out) {
  if (!in_turn_ || !last_turn_assistant_) return;
  EmitEvent(out, "turn_end", [&](pike::json::Writer& w) {
    w.Field("message", *last_turn_assistant_);
    w.BeginArray("toolResults");
    for (const auto& item : turn_tool_results_) w.Elem(item);
    w.EndArray();
  });
  turn_tool_results_.clear();
  last_turn_assistant_.reset();
  in_turn_ = false;
}

void JsonEventEmitter::HandleDelta(
    BlockKind kind, std::string_view text,
    const pike::session::ReadModelBase& snap,
    pike::ai::ModelRuntime::ConstCatalogView catalog,
    std::vector<std::string>& out) {
  EnsureAssistantStarted(snap, catalog, out);
  const bool thinking = kind == BlockKind::kThinking;
  if (active_block_ != kind) {
    CloseActiveBlock(out);
    active_block_ = kind;
    block_buffer_.clear();
    EmitMsgUpdate(out, current_usage_,
                  thinking ? "thinking_start" : "text_start", content_index_,
                  [](pike::json::Writer&) {});
  }
  block_buffer_.append(text);
  EmitMsgUpdate(out, current_usage_, thinking ? "thinking_delta" : "text_delta",
                content_index_,
                [&](pike::json::Writer& w) { w.Field("delta", text); });
}

void JsonEventEmitter::HandleRecordAppended(
    const pike::session::RecordAppended& p,
    const pike::session::ReadModelBase& snap,
    pike::ai::ModelRuntime::ConstCatalogView catalog,
    std::vector<std::string>& out) {
  EmitEntryAppended(p.record_id, p.parent_id, p.timestamp, p.record, out);
  if (const auto* user =
          std::get_if<pike::session::UserPromptRecord>(&p.record)) {
    if (auto enc = pike::session::EncodeSessionMessageJson(
            p.record, user->timestamp_ms)) {
      pike::json::RawJson msg{std::move(*enc)};
      EmitMessageStartEnd(msg, out);
      if (in_run_) run_messages_.push_back(std::move(msg));
    }
  } else if (const auto* asst =
                 std::get_if<pike::session::AssistantTurnRecord>(&p.record)) {
    if (in_retry_) {
      in_retry_ = false;
      EmitEvent(out, "auto_retry_end", [&](pike::json::Writer& w) {
        w.Field("success", true);
        w.Field("attempt", retry_attempt_);
      });
    }
    EnsureAssistantStarted(snap, catalog, out);
    if (asst->usage) current_usage_ = *asst->usage;
    CloseActiveBlock(out);
    for (const auto& tc : asst->tool_calls) {
      EmitMsgUpdate(out, current_usage_, "toolcall_start", content_index_,
                    [&](pike::json::Writer& w) {
                      w.Field("id", tc.id);
                      w.Field("toolName", tc.name);
                    });
      if (!tc.arguments.empty()) {
        EmitMsgUpdate(
            out, current_usage_, "toolcall_delta", content_index_,
            [&](pike::json::Writer& w) { w.Field("delta", tc.arguments); });
      }
      EmitMsgUpdate(out, current_usage_, "toolcall_end", content_index_,
                    [&](pike::json::Writer& w) {
                      w.Key("toolCall");
                      pike::session::WriteToolCallBlockJson(
                          w, tc.id, tc.name, tc.arguments, tc.thought_signature,
                          tc.tool_namespace);
                    });
      ++content_index_;
    }
    in_assistant_msg_ = false;
    if (auto enc = pike::session::EncodeSessionMessageJson(
            p.record, asst->timestamp_ms)) {
      pike::json::RawJson msg{std::move(*enc)};
      EmitEvent(out, "message_end",
                [&](pike::json::Writer& w) { w.Field("message", msg); });
      last_turn_assistant_ = msg;
      if (in_run_) run_messages_.push_back(std::move(msg));
      if (asst->tool_calls.empty()) EmitTurnEnd(out);
    }
  } else if (const auto* bash =
                 std::get_if<pike::session::UserBashRecord>(&p.record)) {
    if (auto enc = pike::session::EncodeSessionMessageJson(
            p.record, bash->timestamp_ms)) {
      EmitMessageStartEnd(pike::json::RawJson{std::move(*enc)}, out);
    }
  } else if (const auto* info =
                 std::get_if<pike::session::SessionInfoRecord>(&p.record)) {
    EmitEvent(out, "session_info_changed", [&](pike::json::Writer& w) {
      if (info->name) WriteOptNonEmpty(w, "name", *info->name);
    });
  } else if (const auto* th =
                 std::get_if<pike::session::ThinkingLevelChangeRecord>(
                     &p.record)) {
    EmitEvent(out, "thinking_level_changed", [&](pike::json::Writer& w) {
      w.Field("level", th->thinking_level);
    });
  }
}

void JsonEventEmitter::HandleToolCompleted(
    const pike::session::ToolCompleted& p, std::vector<std::string>& out) {
  EmitEntryAppended(p.record_id, p.parent_id, p.timestamp, p.record, out);
  if (active_tools_in_flight_ > 0) --active_tools_in_flight_;
  active_tools_.erase(p.tool_call_id);

  const auto* tool = std::get_if<pike::session::ToolExecutionRecord>(&p.record);
  if (!tool) return;
  EmitEvent(out, "tool_execution_end", [&](pike::json::Writer& w) {
    w.Field("toolCallId", tool->tool_call_id);
    w.Field("toolName", tool->tool_name);
    w.BeginObject("result");
    w.Key("content");
    const pike::ai::ContentBlock fb{pike::ai::TextBlock{.text = tool->content}};
    pike::session::WriteContentBlocksJson(
        w,
        !tool->content_blocks.empty()
            ? std::span<const pike::ai::ContentBlock>{tool->content_blocks}
            : std::span<const pike::ai::ContentBlock>{&fb, 1},
        false);
    w.Field("details", RawJsonOrEmpty(tool->details_json));
    w.EndObject();
    w.Field("isError", !tool->success);
  });
  if (auto enc = pike::session::EncodeSessionMessageJson(p.record,
                                                         tool->timestamp_ms)) {
    pike::json::RawJson msg{std::move(*enc)};
    EmitMessageStartEnd(msg, out);
    turn_tool_results_.push_back(msg);
    if (in_run_) run_messages_.push_back(std::move(msg));
  }
  if (active_tools_in_flight_ == 0) EmitTurnEnd(out);
}

void JsonEventEmitter::HandleRunFinished(
    const pike::session::RunFinished& p,
    const pike::session::ReadModelBase& snap, std::vector<std::string>& out) {
  if (in_retry_) {
    in_retry_ = false;
    const bool ok = p.outcome == pike::session::RunOutcome::kCompleted;
    EmitEvent(out, "auto_retry_end", [&](pike::json::Writer& w) {
      w.Field("success", ok);
      w.Field("attempt", retry_attempt_);
      if (!ok) WriteOptNonEmpty(w, "finalError", p.error_message);
    });
  }
  CloseActiveBlock(out);
  in_assistant_msg_ = false;
  EmitTurnEnd(out);
  EmitEvent(out, "agent_end", [&](pike::json::Writer& w) {
    w.BeginArray("messages");
    for (const auto& item : run_messages_) w.Elem(item);
    w.EndArray();
    w.Field("willRetry", false);
  });
  run_messages_.clear();
  in_run_ = false;
  if (snap.settled()) {
    EmitEvent(out, "agent_settled", [&](pike::json::Writer& w) {
      w.Field("aborted", p.outcome == pike::session::RunOutcome::kAborted);
    });
  }
}

void JsonEventEmitter::OnEvent(
    const pike::session::ReadModelEvent& event,
    const pike::session::ReadModelBase& snap,
    std::vector<std::string>& out_lines,
    pike::ai::ModelRuntime::ConstCatalogView catalog) {
  const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
  if (!patch) return;

  auto emit_tool_update = [&](std::string_view cid, std::string_view name,
                              const pike::json::RawJson& args,
                              std::optional<std::string_view> text,
                              std::string_view details) {
    EmitEvent(out_lines, "tool_execution_update", [&](pike::json::Writer& w) {
      w.Field("toolCallId", cid);
      w.Field("toolName", name);
      w.Field("args", args);
      w.BeginObject("partialResult");
      w.Key("content");
      if (text) {
        const pike::ai::ContentBlock blk{
            pike::ai::TextBlock{.text = std::string{*text}}};
        pike::session::WriteContentBlocksJson(
            w, std::span<const pike::ai::ContentBlock>{&blk, 1}, false);
      } else {
        w.BeginArray();
        w.EndArray();
      }
      w.Field("details", RawJsonOrEmpty(details));
      w.EndObject();
    });
  };

  std::visit(
      [&](const auto& p) {
        using T = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
          Reset();
          in_run_ = true;
          EmitSimpleEvent(out_lines, "agent_start");
          EnsureTurnStarted(out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantReasoningDelta>) {
          HandleDelta(BlockKind::kThinking, p.text, snap, catalog, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTextDelta>) {
          HandleDelta(BlockKind::kText, p.text, snap, catalog, out_lines);
        } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
          ++active_tools_in_flight_;
          auto args = RawJsonOrEmpty(p.tool.arguments_json);
          active_tools_[p.tool.tool_call_id] = {p.tool.tool_name, args};
          EmitEvent(out_lines, "tool_execution_start",
                    [&](pike::json::Writer& w) {
                      w.Field("toolCallId", p.tool.tool_call_id);
                      w.Field("toolName", p.tool.tool_name);
                      w.Field("args", args);
                    });
        } else if constexpr (std::is_same_v<T,
                                            pike::session::ToolOutputDelta>) {
          const auto it = active_tools_.find(p.tool_call_id);
          emit_tool_update(
              p.tool_call_id,
              it != active_tools_.end() ? std::string_view{it->second.tool_name}
                                        : std::string_view{},
              it != active_tools_.end() ? it->second.args
                                        : pike::json::RawJson{"{}"},
              p.text, "{}");
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolProgressUpdated>) {
          if (const auto it = active_tools_.find(p.tool_call_id);
              it != active_tools_.end()) {
            emit_tool_update(p.tool_call_id, it->second.tool_name,
                             it->second.args, std::nullopt, p.progress_json);
          }
        } else if constexpr (std::is_same_v<T, pike::session::ToolCompleted>) {
          HandleToolCompleted(p, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BackgroundJobStarted>) {
          EmitEvent(out_lines, "background_job_started",
                    [&](pike::json::Writer& w) {
                      pike::json::ToJsonFields(w, p.job);
                    });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BackgroundJobFinished>) {
          EmitEvent(out_lines, "background_job_finished",
                    [&](pike::json::Writer& w) {
                      pike::json::ToJsonFields(w, p.job);
                      w.Field("details", RawJsonOrEmpty(p.job.details_json));
                    });
        } else if constexpr (std::is_same_v<T, pike::session::RecordAppended>) {
          HandleRecordAppended(p, snap, catalog, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::QueuedPromptsChanged>) {
          std::vector<std::string> steering, follow_up;
          for (const auto& qp : p.prompts) {
            (qp.delivery == pike::session::PromptDelivery::kFollowUp ? follow_up
                                                                     : steering)
                .push_back(qp.text);
          }
          EmitEvent(out_lines, "queue_update", [&](pike::json::Writer& w) {
            w.StrArrayField("steering", steering);
            w.StrArrayField("followUp", follow_up);
          });
        } else if constexpr (std::is_same_v<T,
                                            pike::session::CompactionStarted>) {
          EmitEvent(out_lines, "compaction_start", [&](pike::json::Writer& w) {
            w.Field("reason", p.reason);
          });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionFinished>) {
          EmitEvent(out_lines, "compaction_end", [&](pike::json::Writer& w) {
            w.Field("reason", p.reason);
            if (p.success) {
              w.Key("result");
              WriteWireCompactionResultJson(w, p);
            }
            w.Field("aborted", p.aborted);
            w.Field("willRetry", p.will_retry);
            if (!p.success)
              WriteOptNonEmpty(w, "errorMessage", p.error_message);
          });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::RecoveryRetryScheduled>) {
          in_retry_ = true;
          retry_attempt_ = p.attempt;
          EmitEvent(out_lines, "auto_retry_start", [&](pike::json::Writer& w) {
            w.Field("attempt", p.attempt);
            w.Field("maxAttempts", p.budget);
            w.Field("delayMs", p.delay_ms);
            w.Field("errorMessage", p.error_code);
          });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::UserBashOutputDelta>) {
          EmitEvent(out_lines, "bash_execution_update",
                    [&](pike::json::Writer& w) {
                      if (p.request_id)
                        WriteOptNonEmpty(w, "id", *p.request_id);
                      w.Field("delta", p.text);
                    });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::SessionSettingsChanged>) {
          if (p.thinking_level) {
            EmitEvent(out_lines, "thinking_level_changed",
                      [&](pike::json::Writer& w) {
                        w.Field("level", *p.thinking_level);
                      });
          }
        } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
          HandleRunFinished(p, snap, out_lines);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::SessionReplaced>) {
          Reset();
        } else if constexpr (
            std::is_same_v<T, pike::session::ToolPhaseChanged> ||
            std::is_same_v<T, pike::session::UserBashFinished> ||
            std::is_same_v<T, pike::session::BranchSwitched> ||
            std::is_same_v<T, pike::session::InterruptRequested> ||
            std::is_same_v<T, pike::session::RecoveryRetryCountdown> ||
            std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
            std::is_same_v<T, pike::session::SessionHistoryHydrated> ||
            std::is_same_v<T, pike::session::SessionExported> ||
            std::is_same_v<T, pike::session::ResourcesReloaded> ||
            std::is_same_v<T, pike::session::McpStateUpdated> ||
            std::is_same_v<T, pike::session::SessionClosed>) {
        } else {
          static_assert(false, "unhandled read model patch");
        }
      },
      patch->payload);
}

void WriteWireModelJson(pike::json::Writer& w, const pike::ai::ModelInfo& m,
                        pike::ai::ModelRuntime::ConstCatalogView catalog) {
  const auto wire = catalog.ResolveWireInfo(m.provider);
  w.BeginObject();
  w.Field("id", m.id);
  w.Field("name", m.name.empty() ? m.id : m.name);
  w.Field("api", wire.api);
  w.Field("provider", m.provider);
  w.Field("baseUrl", wire.base_url);
  w.Field("reasoning", m.SupportsReasoning());
  w.BeginArray("input");
  if (m.input_modalities.empty()) {
    w.Elem("text");
  } else {
    for (const auto mod : m.input_modalities) {
      w.Elem(mod == pike::ai::InputModality::kImage ? "image" : "text");
    }
  }
  w.EndArray();
  w.Field("contextWindow", m.context_window);
  w.Field("maxTokens", m.max_output_tokens);
  if (m.pricing) {
    w.Key("cost");
    w.BeginObject();
    w.Field("input", m.pricing->input_per_million);
    w.Field("output", m.pricing->output_per_million);
    w.Field("cacheRead", m.pricing->cache_read_per_million);
    w.Field("cacheWrite", m.pricing->cache_write_per_million);
    w.EndObject();
  }
  w.EndObject();
}

void WriteWireSessionStatsJson(pike::json::Writer& w,
                               const pike::session::SessionStats& stats,
                               const pike::session::ReadModelBase& snap) {
  w.BeginObject();
  if (snap.persisted) WriteOptNonEmpty(w, "sessionFile", snap.session_locator);
  w.Field("sessionId", snap.session_id);
  w.Field("userMessages", stats.user_messages);
  w.Field("assistantMessages", stats.assistant_messages);
  w.Field("toolCalls", stats.tool_calls);
  w.Field("toolResults", stats.tool_results);
  w.Field("totalMessages", stats.total_messages);
  w.BeginObject("tokens");
  w.Field("input", stats.input_tokens);
  w.Field("output", stats.output_tokens);
  w.Field("cacheRead", stats.cache_read_tokens);
  w.Field("cacheWrite", stats.cache_write_tokens);
  w.Field("total", stats.total_tokens);
  w.EndObject();
  w.Field("cost", stats.total_cost_usd);
  w.Field("cost_source", pike::ai::CostSourceName(stats.cost_source));
  w.OptField("list_cost", stats.list_cost_usd);
  if (stats.context_window > 0) {
    w.BeginObject("contextUsage");
    if (stats.context_tokens) {
      w.Field("tokens", *stats.context_tokens);
      w.Field("percent", (static_cast<double>(*stats.context_tokens) * 100.0) /
                             static_cast<double>(stats.context_window));
    } else {
      w.NullField("tokens");
      w.NullField("percent");
    }
    w.Field("contextWindow", stats.context_window);
    w.EndObject();
  }
  w.EndObject();
}

void WriteWireSessionTreeJson(pike::json::Writer& w,
                              const pike::session::ReadModelBase& snap) {
  const auto& records = snap.records;
  std::unordered_map<std::string_view, std::size_t> idx_by_id;
  idx_by_id.reserve(records.size());
  for (std::size_t i = 0; i < records.size(); ++i) idx_by_id[records[i].id] = i;
  std::vector<std::vector<std::size_t>> children(records.size());
  std::vector<std::size_t> roots;
  for (std::size_t i = 0; i < records.size(); ++i) {
    const auto pit = records[i].parent_id.empty()
                         ? idx_by_id.end()
                         : idx_by_id.find(records[i].parent_id);
    if (pit != idx_by_id.end() && pit->second != i) {
      children[pit->second].push_back(i);
    } else {
      roots.push_back(i);
    }
  }
  std::unordered_map<std::string_view, const pike::session::ReadLabel*> labels;
  labels.reserve(snap.labels.size());
  for (const auto& lbl : snap.labels) labels[lbl.target_id] = &lbl;
  w.BeginArray();
  for (const std::size_t r : roots) {
    WriteTreeNode(w, r, records, children, labels);
  }
  w.EndArray();
}

void WriteWireCompactionResultJson(
    pike::json::Writer& w, const pike::session::CompactionFinished& fin) {
  w.BeginObject();
  w.Field("summary", fin.summary);
  w.Field("firstKeptEntryId", fin.first_kept_record_id);
  w.Field("tokensBefore", fin.tokens_before);
  w.OptField("estimatedTokensAfter", fin.estimated_tokens_after);
  if (fin.usage) {
    w.Key("usage");
    pike::session::WriteTokenUsageJson(w, *fin.usage, true);
  }
  if (!fin.details_json.empty()) {
    w.Field("details", RawJsonOrEmpty(fin.details_json));
  }
  w.EndObject();
}

std::string_view FormatWireQueueMode(std::string_view internal_mode) noexcept {
  return internal_mode == "all" ? "all" : "one-at-a-time";
}

}  // namespace pike::cli::detail
