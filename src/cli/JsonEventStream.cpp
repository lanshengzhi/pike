#include "JsonEventStream.hpp"

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Json.hpp"

#include <chrono>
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

namespace pike::cli::detail {
namespace {
namespace ev_json {

template <typename Fn>
void EmitObj(std::vector<std::string>& out, Fn&& write_fields) {
  pike::json::Writer w;
  w.BeginObject();
  std::forward<Fn>(write_fields)(w);
  w.EndObject();
  out.push_back(w.Finish());
}

void WriteOptNonEmpty(pike::json::Writer& w, std::string_view key,
                      const std::string& s) {
  if (!s.empty()) {
    w.Field(key, std::string_view{s});
  }
}

void WriteOptNonEmpty(pike::json::Writer& w, std::string_view key,
                      const std::optional<std::string>& opt) {
  if (opt.has_value() && !opt->empty()) {
    w.Field(key, *opt);
  }
}

void WriteRawArrayField(pike::json::Writer& w, std::string_view key,
                        const std::vector<pike::json::RawJson>& items) {
  w.BeginArray(key);
  for (const pike::json::RawJson& item : items) {
    w.Elem(item);
  }
  w.EndArray();
}

pike::json::RawJson RawJsonOrEmptyObject(std::string_view raw) {
  if (!raw.empty() && pike::json::ParseDoc(raw).has_value()) {
    return pike::json::RawJson{std::string{raw}};
  }
  return pike::json::RawJson{"{}"};
}

std::int64_t NowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

void WriteUsageBody(pike::json::Writer& w, const pike::ai::TokenUsage& u) {
  w.Field("input", u.input);
  w.Field("output", u.output);
  w.Field("cacheRead", u.cache_read);
  w.Field("cacheWrite", u.cache_write);
  w.OptField("cacheWrite1h", u.cache_write_1h);
  w.OptField("reasoning", u.reasoning);
  w.Field("totalTokens", u.total_tokens);
  w.BeginObject("cost");
  if (u.cost.has_value()) {
    w.Field("input", u.cost->input);
    w.Field("output", u.cost->output);
    w.Field("cacheRead", u.cost->cache_read);
    w.Field("cacheWrite", u.cost->cache_write);
    w.Field("total", u.cost->total);
    if (u.cost->total_from_provider) {
      w.Field("totalFromProvider", true);
    }
  } else {
    w.Field("input", 0.0);
    w.Field("output", 0.0);
    w.Field("cacheRead", 0.0);
    w.Field("cacheWrite", 0.0);
    w.Field("total", 0.0);
  }
  w.EndObject();
}

void WriteUsageField(pike::json::Writer& w, std::string_view key,
                     const pike::ai::TokenUsage& u) {
  w.BeginObject(key);
  WriteUsageBody(w, u);
  w.EndObject();
}

std::string BuildToolResultJson(const pike::session::ToolExecutionRecord& rec) {
  pike::json::Writer w;
  w.BeginObject();
  w.BeginArray("content");
  if (!rec.content_blocks.empty()) {
    for (const pike::ai::ContentBlock& blk : rec.content_blocks) {
      std::visit(
          [&w](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            w.BeginObject();
            if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
              w.Field("type", "text");
              w.Field("text", item.text);
            } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
              w.Field("type", "image");
              w.Field("data", item.data);
              w.Field("mimeType", item.mime_type);
            } else {
              static_assert(false, "unhandled content block");
            }
            w.EndObject();
          },
          blk);
    }
  } else {
    w.BeginObject();
    w.Field("type", "text");
    w.Field("text", rec.content);
    w.EndObject();
  }
  w.EndArray();
  w.Field("details", RawJsonOrEmptyObject(rec.details_json));
  w.EndObject();
  return w.Finish();
}

void WriteTreeNode(
    pike::json::Writer& w, std::size_t idx,
    const std::vector<pike::session::ReadRecord>& records,
    const std::vector<std::vector<std::size_t>>& children_by_idx,
    const std::unordered_map<std::string_view, const pike::session::ReadLabel*>&
        labels_by_target) {
  const pike::session::ReadRecord& rec = records[idx];
  w.BeginObject();
  w.RawField("entry", pike::session::EncodeSessionEntryJson(
                          rec.id, rec.parent_id, rec.timestamp, rec.record));
  w.BeginArray("children");
  for (const std::size_t child_idx : children_by_idx[idx]) {
    WriteTreeNode(w, child_idx, records, children_by_idx, labels_by_target);
  }
  w.EndArray();
  if (const auto it = labels_by_target.find(rec.id);
      it != labels_by_target.end() && it->second != nullptr) {
    w.Field("label", it->second->label);
    WriteOptNonEmpty(w, "labelTimestamp", it->second->timestamp);
  }
  w.EndObject();
}

}  // namespace ev_json
}  // namespace

struct JsonEventEmitter::State {
  enum class BlockKind : std::uint8_t { kNone = 0, kThinking, kText };

  struct ActiveToolInfo {
    std::string tool_name{};
    pike::json::RawJson args{"{}"};
  };

  bool in_run{false};
  bool in_turn{false};
  bool in_assistant_msg{false};
  BlockKind active_block{BlockKind::kNone};
  std::size_t content_index{0};
  std::string block_buffer{};
  pike::ai::TokenUsage current_usage{};
  std::size_t active_tools_in_flight{0};
  std::unordered_map<std::string, ActiveToolInfo> active_tools{};
  std::optional<pike::json::RawJson> last_turn_assistant{};
  std::vector<pike::json::RawJson> turn_tool_results{};
  std::vector<pike::json::RawJson> run_messages{};
  bool in_retry{false};
  std::uint32_t retry_attempt{0};

  void Reset() { *this = State{}; }

  void EmitEntryAppended(std::string_view record_id, std::string_view parent_id,
                         std::string_view timestamp,
                         const pike::session::ConversationRecord& record,
                         std::vector<std::string>& out) const {
    if (!record_id.empty()) {
      ev_json::EmitObj(out, [&](pike::json::Writer& w) {
        w.Field("type", "entry_appended");
        w.RawField("entry", pike::session::EncodeSessionEntryJson(
                                record_id, parent_id, timestamp, record));
      });
    }
  }

  template <typename Fn>
  void EmitMessageUpdate(std::vector<std::string>& out,
                         Fn&& write_event_fields) const {
    ev_json::EmitObj(out, [&](pike::json::Writer& w) {
      w.Field("type", "message_update");
      ev_json::WriteUsageField(w, "usage", current_usage);
      w.BeginObject("assistantMessageEvent");
      std::forward<Fn>(write_event_fields)(w);
      w.EndObject();
    });
  }

  void EnsureTurnStarted(std::vector<std::string>& out) {
    if (!in_turn) {
      in_turn = true;
      ev_json::EmitObj(
          out, [](pike::json::Writer& w) { w.Field("type", "turn_start"); });
    }
  }

  void EnsureAssistantStarted(const pike::session::ReadModelBase& snap,
                              pike::ai::ModelRuntime::ConstCatalogView catalog,
                              std::vector<std::string>& out) {
    EnsureTurnStarted(out);
    if (!in_assistant_msg) {
      in_assistant_msg = true;
      active_block = BlockKind::kNone;
      content_index = 0;
      block_buffer.clear();
      current_usage = {};
      const pike::ai::ProviderWireInfo wire =
          catalog.ResolveWireInfo(snap.provider);
      ev_json::EmitObj(out, [&](pike::json::Writer& w) {
        w.Field("type", "message_start");
        w.BeginObject("message");
        w.Field("role", "assistant");
        w.BeginArray("content");
        w.EndArray();
        w.Field("api", wire.api);
        w.Field("provider", snap.provider);
        w.Field("model", snap.model);
        ev_json::WriteUsageField(w, "usage", current_usage);
        w.Field("stopReason", "pending");
        w.Field("timestamp", ev_json::NowMs());
        w.EndObject();
      });
    }
  }

  void CloseActiveBlock(std::vector<std::string>& out) {
    if (active_block == BlockKind::kNone) {
      return;
    }
    EmitMessageUpdate(out, [&](pike::json::Writer& w) {
      w.Field("type", active_block == BlockKind::kThinking ? "thinking_end"
                                                           : "text_end");
      w.Field("contentIndex", content_index);
      w.Field("content", block_buffer);
    });
    active_block = BlockKind::kNone;
    block_buffer.clear();
    ++content_index;
  }

  void EmitToolCallUpdates(
      const std::vector<pike::session::ToolCallRecord>& tcs,
      std::vector<std::string>& out) {
    for (const pike::session::ToolCallRecord& tc : tcs) {
      EmitMessageUpdate(out, [&](pike::json::Writer& w) {
        w.Field("type", "toolcall_start");
        w.Field("contentIndex", content_index);
        w.Field("id", tc.id);
        w.Field("toolName", tc.name);
      });
      if (!tc.arguments.empty()) {
        EmitMessageUpdate(out, [&](pike::json::Writer& w) {
          w.Field("type", "toolcall_delta");
          w.Field("contentIndex", content_index);
          w.Field("delta", tc.arguments);
        });
      }
      EmitMessageUpdate(out, [&](pike::json::Writer& w) {
        w.Field("type", "toolcall_end");
        w.Field("contentIndex", content_index);
        w.BeginObject("toolCall");
        w.Field("type", "toolCall");
        w.Field("id", tc.id);
        w.Field("name", tc.name);
        w.Field("arguments", ev_json::RawJsonOrEmptyObject(tc.arguments));
        ev_json::WriteOptNonEmpty(w, "thoughtSignature", tc.thought_signature);
        ev_json::WriteOptNonEmpty(w, "namespace", tc.tool_namespace);
        w.EndObject();
      });
      ++content_index;
    }
  }

  void EmitTurnEnd(std::vector<std::string>& out) {
    if (!in_turn || !last_turn_assistant.has_value()) {
      return;
    }
    ev_json::EmitObj(out, [&](pike::json::Writer& w) {
      w.Field("type", "turn_end");
      w.Field("message", *last_turn_assistant);
      ev_json::WriteRawArrayField(w, "toolResults", turn_tool_results);
    });
    turn_tool_results.clear();
    last_turn_assistant.reset();
    in_turn = false;
  }

  void HandleDelta(BlockKind kind, std::string_view text,
                   const pike::session::ReadModelBase& snap,
                   pike::ai::ModelRuntime::ConstCatalogView catalog,
                   std::vector<std::string>& out) {
    EnsureAssistantStarted(snap, catalog, out);
    if (active_block != kind) {
      CloseActiveBlock(out);
      active_block = kind;
      block_buffer.clear();
      EmitMessageUpdate(out, [&](pike::json::Writer& w) {
        w.Field("type",
                kind == BlockKind::kThinking ? "thinking_start" : "text_start");
        w.Field("contentIndex", content_index);
      });
    }
    block_buffer.append(text);
    EmitMessageUpdate(out, [&](pike::json::Writer& w) {
      w.Field("type",
              kind == BlockKind::kThinking ? "thinking_delta" : "text_delta");
      w.Field("contentIndex", content_index);
      w.Field("delta", text);
    });
  }

  void EmitMessageStartEnd(const pike::json::RawJson& msg,
                           std::vector<std::string>& out) const {
    ev_json::EmitObj(out, [&](pike::json::Writer& w) {
      w.Field("type", "message_start");
      w.Field("message", msg);
    });
    ev_json::EmitObj(out, [&](pike::json::Writer& w) {
      w.Field("type", "message_end");
      w.Field("message", msg);
    });
  }

  void HandleRecordAppended(const pike::session::RecordAppended& p,
                            const pike::session::ReadModelBase& snap,
                            pike::ai::ModelRuntime::ConstCatalogView catalog,
                            std::vector<std::string>& out) {
    EmitEntryAppended(p.record_id, p.parent_id, p.timestamp, p.record, out);

    if (const auto* user =
            std::get_if<pike::session::UserPromptRecord>(&p.record)) {
      if (auto enc = pike::session::EncodeSessionMessageJson(
              p.record, user->timestamp_ms);
          enc.has_value()) {
        pike::json::RawJson msg{std::move(*enc)};
        EmitMessageStartEnd(msg, out);
        if (in_run) {
          run_messages.push_back(std::move(msg));
        }
      }
      return;
    }

    if (const auto* asst =
            std::get_if<pike::session::AssistantTurnRecord>(&p.record)) {
      if (in_retry) {
        in_retry = false;
        ev_json::EmitObj(out, [&](pike::json::Writer& w) {
          w.Field("type", "auto_retry_end");
          w.Field("success", true);
          w.Field("attempt", retry_attempt);
        });
      }
      EnsureAssistantStarted(snap, catalog, out);
      if (asst->usage.has_value()) {
        current_usage = *asst->usage;
      }
      CloseActiveBlock(out);
      if (!asst->tool_calls.empty()) {
        EmitToolCallUpdates(asst->tool_calls, out);
      }
      in_assistant_msg = false;

      if (auto enc = pike::session::EncodeSessionMessageJson(
              p.record, asst->timestamp_ms);
          enc.has_value()) {
        pike::json::RawJson msg{std::move(*enc)};
        ev_json::EmitObj(out, [&](pike::json::Writer& w) {
          w.Field("type", "message_end");
          w.Field("message", msg);
        });
        last_turn_assistant = msg;
        if (in_run) {
          run_messages.push_back(std::move(msg));
        }
        if (asst->tool_calls.empty()) {
          EmitTurnEnd(out);
        }
      }
      return;
    }

    if (const auto* bash =
            std::get_if<pike::session::UserBashRecord>(&p.record)) {
      if (auto enc = pike::session::EncodeSessionMessageJson(
              p.record, bash->timestamp_ms);
          enc.has_value()) {
        EmitMessageStartEnd(pike::json::RawJson{std::move(*enc)}, out);
      }
      return;
    }

    if (const auto* info =
            std::get_if<pike::session::SessionInfoRecord>(&p.record)) {
      ev_json::EmitObj(out, [&](pike::json::Writer& w) {
        w.Field("type", "session_info_changed");
        ev_json::WriteOptNonEmpty(w, "name", info->name);
      });
      return;
    }

    if (const auto* th =
            std::get_if<pike::session::ThinkingLevelChangeRecord>(&p.record)) {
      ev_json::EmitObj(out, [&](pike::json::Writer& w) {
        w.Field("type", "thinking_level_changed");
        w.Field("level", th->thinking_level);
      });
    }
  }

  void HandleToolCompleted(const pike::session::ToolCompleted& p,
                           std::vector<std::string>& out) {
    EmitEntryAppended(p.record_id, p.parent_id, p.timestamp, p.record, out);
    if (active_tools_in_flight > 0) {
      --active_tools_in_flight;
    }
    active_tools.erase(p.tool_call_id);

    const auto* tool =
        std::get_if<pike::session::ToolExecutionRecord>(&p.record);
    if (tool == nullptr) {
      return;
    }
    ev_json::EmitObj(out, [&](pike::json::Writer& w) {
      w.Field("type", "tool_execution_end");
      w.Field("toolCallId", tool->tool_call_id);
      w.Field("toolName", tool->tool_name);
      w.RawField("result", ev_json::BuildToolResultJson(*tool));
      w.Field("isError", !tool->success);
    });

    if (auto enc = pike::session::EncodeSessionMessageJson(p.record,
                                                           tool->timestamp_ms);
        enc.has_value()) {
      pike::json::RawJson msg{std::move(*enc)};
      EmitMessageStartEnd(msg, out);
      turn_tool_results.push_back(msg);
      if (in_run) {
        run_messages.push_back(std::move(msg));
      }
    }
    if (active_tools_in_flight == 0) {
      EmitTurnEnd(out);
    }
  }

  void HandleRunFinished(const pike::session::RunFinished& p,
                         const pike::session::ReadModelBase& snap,
                         std::vector<std::string>& out) {
    if (in_retry) {
      in_retry = false;
      const bool ok = p.outcome == pike::session::RunOutcome::kCompleted;
      ev_json::EmitObj(out, [&](pike::json::Writer& w) {
        w.Field("type", "auto_retry_end");
        w.Field("success", ok);
        w.Field("attempt", retry_attempt);
        if (!ok) {
          ev_json::WriteOptNonEmpty(w, "finalError", p.error_message);
        }
      });
    }
    CloseActiveBlock(out);
    in_assistant_msg = false;
    EmitTurnEnd(out);

    ev_json::EmitObj(out, [&](pike::json::Writer& w) {
      w.Field("type", "agent_end");
      ev_json::WriteRawArrayField(w, "messages", run_messages);
      w.Field("willRetry", false);
    });
    run_messages.clear();
    in_run = false;

    if (snap.settled()) {
      ev_json::EmitObj(out, [&](pike::json::Writer& w) {
        w.Field("type", "agent_settled");
        w.Field("aborted", p.outcome == pike::session::RunOutcome::kAborted);
      });
    }
  }

  static void EmitBackgroundJobStarted(
      const pike::session::BackgroundJobStarted& payload,
      std::vector<std::string>& out) {
    ev_json::EmitObj(out, [&](pike::json::Writer& w) {
      w.Field("type", "background_job_started");
      w.Field("job_id", payload.job.job_id);
      w.Field("tool_call_id", payload.job.tool_call_id);
      w.Field("display_command", payload.job.display_command);
      w.Field("started_ms", payload.job.started_ms);
      ev_json::WriteOptNonEmpty(w, "spill_path", payload.job.spill_path);
      w.Field("running", payload.job.running);
      w.Field("auto_backgrounded", payload.job.auto_backgrounded);
    });
  }

  static void EmitBackgroundJobFinished(
      const pike::session::BackgroundJobFinished& payload,
      std::vector<std::string>& out) {
    const pike::tools::BackgroundJobSummary& job = payload.job;
    ev_json::EmitObj(out, [&](pike::json::Writer& w) {
      w.Field("type", "background_job_finished");
      w.Field("job_id", job.job_id);
      w.Field("tool_call_id", job.tool_call_id);
      w.Field("display_command", job.display_command);
      w.Field("execution_stop", job.execution_stop);
      w.OptField("exit_code", job.exit_code);
      w.OptField("signal", job.signal);
      ev_json::WriteOptNonEmpty(w, "signal_name", job.signal_name);
      w.Field("wall_time_ms", job.wall_time_ms);
      w.Field("success", job.success);
      w.Field("truncated", job.truncated);
      w.Field("binary", job.binary);
      w.Field("orphaned_processes_killed", job.orphaned_processes_killed);
      w.Field("stopped_by_request", job.stopped_by_request);
      ev_json::WriteOptNonEmpty(w, "spill_path", job.spill_path);
      w.Field("details", ev_json::RawJsonOrEmptyObject(job.details_json));
    });
  }
};

JsonEventEmitter::JsonEventEmitter() : state_(std::make_unique<State>()) {}
JsonEventEmitter::~JsonEventEmitter() = default;

void JsonEventEmitter::Reset() { state_->Reset(); }

void JsonEventEmitter::OnEvent(
    const pike::session::ReadModelEvent& event,
    const pike::session::ReadModelBase& snap,
    std::vector<std::string>& out_lines,
    pike::ai::ModelRuntime::ConstCatalogView catalog) {
  const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
  if (patch == nullptr) {
    return;
  }

  std::visit(
      [this, &snap, &out_lines, catalog](const auto& payload) {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
          state_->Reset();
          state_->in_run = true;
          ev_json::EmitObj(out_lines, [](pike::json::Writer& w) {
            w.Field("type", "agent_start");
          });
          state_->EnsureTurnStarted(out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantReasoningDelta>) {
          state_->HandleDelta(State::BlockKind::kThinking, payload.text, snap,
                              catalog, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTextDelta>) {
          state_->HandleDelta(State::BlockKind::kText, payload.text, snap,
                              catalog, out_lines);
        } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
          ++state_->active_tools_in_flight;
          pike::json::RawJson args =
              ev_json::RawJsonOrEmptyObject(payload.tool.arguments_json);
          state_->active_tools[payload.tool.tool_call_id] = {
              .tool_name = payload.tool.tool_name, .args = args};
          ev_json::EmitObj(out_lines, [&](pike::json::Writer& w) {
            w.Field("type", "tool_execution_start");
            w.Field("toolCallId", payload.tool.tool_call_id);
            w.Field("toolName", payload.tool.tool_name);
            w.Field("args", args);
          });
        } else if constexpr (std::is_same_v<T,
                                            pike::session::ToolOutputDelta>) {
          std::string_view tool_name{};
          pike::json::RawJson args{"{}"};
          if (const auto it = state_->active_tools.find(payload.tool_call_id);
              it != state_->active_tools.end()) {
            tool_name = it->second.tool_name;
            args = it->second.args;
          }
          ev_json::EmitObj(out_lines, [&](pike::json::Writer& w) {
            w.Field("type", "tool_execution_update");
            w.Field("toolCallId", payload.tool_call_id);
            w.Field("toolName", tool_name);
            w.Field("args", args);
            w.BeginObject("partialResult");
            w.BeginArray("content");
            w.BeginObject();
            w.Field("type", "text");
            w.Field("text", payload.text);
            w.EndObject();
            w.EndArray();
            w.RawField("details", "{}");
            w.EndObject();
          });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolProgressUpdated>) {
          const auto it = state_->active_tools.find(payload.tool_call_id);
          if (it == state_->active_tools.end()) {
            return;
          }
          ev_json::EmitObj(out_lines, [&](pike::json::Writer& w) {
            w.Field("type", "tool_execution_update");
            w.Field("toolCallId", payload.tool_call_id);
            w.Field("toolName", it->second.tool_name);
            w.Field("args", it->second.args);
            w.BeginObject("partialResult");
            w.BeginArray("content");
            w.EndArray();
            w.Field("details",
                    ev_json::RawJsonOrEmptyObject(payload.progress_json));
            w.EndObject();
          });
        } else if constexpr (std::is_same_v<T, pike::session::ToolCompleted>) {
          state_->HandleToolCompleted(payload, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BackgroundJobStarted>) {
          State::EmitBackgroundJobStarted(payload, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BackgroundJobFinished>) {
          State::EmitBackgroundJobFinished(payload, out_lines);
        } else if constexpr (std::is_same_v<T, pike::session::RecordAppended>) {
          state_->HandleRecordAppended(payload, snap, catalog, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::QueuedPromptsChanged>) {
          std::vector<std::string> steering;
          std::vector<std::string> follow_up;
          for (const pike::session::QueuedPrompt& qp : payload.prompts) {
            (qp.delivery == pike::session::PromptDelivery::kFollowUp ? follow_up
                                                                     : steering)
                .push_back(qp.text);
          }
          ev_json::EmitObj(out_lines, [&](pike::json::Writer& w) {
            w.Field("type", "queue_update");
            w.StrArrayField("steering", steering);
            w.StrArrayField("followUp", follow_up);
          });
        } else if constexpr (std::is_same_v<T,
                                            pike::session::CompactionStarted>) {
          ev_json::EmitObj(out_lines, [&](pike::json::Writer& w) {
            w.Field("type", "compaction_start");
            w.Field("reason", payload.reason);
          });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionFinished>) {
          ev_json::EmitObj(out_lines, [&](pike::json::Writer& w) {
            w.Field("type", "compaction_end");
            w.Field("reason", payload.reason);
            if (payload.success) {
              w.RawField("result", EncodeWireCompactionResultJson(payload));
            }
            w.Field("aborted", payload.aborted);
            w.Field("willRetry", payload.will_retry);
            if (!payload.success) {
              ev_json::WriteOptNonEmpty(w, "errorMessage",
                                        payload.error_message);
            }
          });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::RecoveryRetryScheduled>) {
          state_->in_retry = true;
          state_->retry_attempt = payload.attempt;
          ev_json::EmitObj(out_lines, [&](pike::json::Writer& w) {
            w.Field("type", "auto_retry_start");
            w.Field("attempt", payload.attempt);
            w.Field("maxAttempts", payload.budget);
            w.Field("delayMs", payload.delay_ms);
            w.Field("errorMessage", payload.error_code);
          });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::UserBashOutputDelta>) {
          ev_json::EmitObj(out_lines, [&](pike::json::Writer& w) {
            w.Field("type", "bash_execution_update");
            ev_json::WriteOptNonEmpty(w, "id", payload.request_id);
            w.Field("delta", payload.text);
          });
        } else if constexpr (std::is_same_v<
                                 T, pike::session::SessionSettingsChanged>) {
          if (payload.thinking_level.has_value()) {
            ev_json::EmitObj(out_lines, [&](pike::json::Writer& w) {
              w.Field("type", "thinking_level_changed");
              w.Field("level", *payload.thinking_level);
            });
          }
        } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
          state_->HandleRunFinished(payload, snap, out_lines);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::SessionReplaced>) {
          state_->Reset();
        } else if constexpr (
            std::is_same_v<T, pike::session::ToolPhaseChanged> ||
            std::is_same_v<T, pike::session::UserBashFinished> ||
            std::is_same_v<T, pike::session::BranchSwitched> ||
            std::is_same_v<T, pike::session::InterruptRequested> ||
            std::is_same_v<T, pike::session::RecoveryRetryCountdown> ||
            std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
            std::is_same_v<T, pike::session::SessionExported> ||
            std::is_same_v<T, pike::session::ResourcesReloaded> ||
            std::is_same_v<T, pike::session::McpStateUpdated> ||
            std::is_same_v<T, pike::session::SessionClosed>) {
          // No direct wire event counterpart.
        } else {
          static_assert(false, "unhandled read model patch");
        }
      },
      patch->payload);
}

std::string EncodeWireModelJson(
    const pike::ai::ModelInfo& m,
    pike::ai::ModelRuntime::ConstCatalogView catalog) {
  const pike::ai::ProviderWireInfo wire = catalog.ResolveWireInfo(m.provider);
  pike::json::Writer w;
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
    for (const pike::ai::InputModality mod : m.input_modalities) {
      w.Elem(mod == pike::ai::InputModality::kImage ? "image" : "text");
    }
  }
  w.EndArray();
  w.Field("contextWindow", m.context_window);
  w.Field("maxTokens", m.max_output_tokens);
  if (m.pricing.has_value()) {
    w.BeginObject("cost");
    w.Field("input", m.pricing->input_per_million);
    w.Field("output", m.pricing->output_per_million);
    w.Field("cacheRead", m.pricing->cache_read_per_million);
    w.Field("cacheWrite", m.pricing->cache_write_per_million);
    w.EndObject();
  }
  w.EndObject();
  return w.Finish();
}

std::string EncodeWireUsageJson(const pike::ai::TokenUsage& u) {
  pike::json::Writer w;
  w.BeginObject();
  ev_json::WriteUsageBody(w, u);
  w.EndObject();
  return w.Finish();
}

std::string EncodeWireSessionStatsJson(
    const pike::session::SessionStats& stats,
    const pike::session::ReadModelBase& snap) {
  pike::json::Writer w;
  w.BeginObject();
  if (snap.persisted) {
    ev_json::WriteOptNonEmpty(w, "sessionFile", snap.session_locator);
  }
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
  if (stats.context_window > 0) {
    w.BeginObject("contextUsage");
    if (stats.context_tokens.has_value()) {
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
  return w.Finish();
}

std::string EncodeWireSessionTreeJson(
    const pike::session::ReadModelBase& snap) {
  const auto& records = snap.records;
  std::unordered_map<std::string_view, std::size_t> idx_by_id;
  idx_by_id.reserve(records.size());
  for (std::size_t i = 0; i < records.size(); ++i) {
    idx_by_id.emplace(records[i].id, i);
  }
  std::vector<std::vector<std::size_t>> children(records.size());
  std::vector<std::size_t> roots;
  for (std::size_t i = 0; i < records.size(); ++i) {
    if (!records[i].parent_id.empty()) {
      if (const auto pit = idx_by_id.find(records[i].parent_id);
          pit != idx_by_id.end() && pit->second != i) {
        children[pit->second].push_back(i);
        continue;
      }
    }
    roots.push_back(i);
  }
  std::unordered_map<std::string_view, const pike::session::ReadLabel*> labels;
  labels.reserve(snap.labels.size());
  for (const pike::session::ReadLabel& lbl : snap.labels) {
    labels[lbl.target_id] = &lbl;
  }

  pike::json::Writer w;
  w.BeginArray();
  for (const std::size_t root_idx : roots) {
    ev_json::WriteTreeNode(w, root_idx, records, children, labels);
  }
  w.EndArray();
  return w.Finish();
}

std::string EncodeWireCompactionResultJson(
    const pike::session::CompactionFinished& fin) {
  pike::json::Writer w;
  w.BeginObject();
  w.Field("summary", fin.summary);
  w.Field("firstKeptEntryId", fin.first_kept_record_id);
  w.Field("tokensBefore", fin.tokens_before);
  w.OptField("estimatedTokensAfter", fin.estimated_tokens_after);
  if (fin.usage.has_value()) {
    ev_json::WriteUsageField(w, "usage", *fin.usage);
  }
  if (!fin.details_json.empty()) {
    w.Field("details", ev_json::RawJsonOrEmptyObject(fin.details_json));
  }
  w.EndObject();
  return w.Finish();
}

std::string FormatWireQueueMode(std::string_view internal_mode) {
  return internal_mode == "all" ? "all" : "one-at-a-time";
}

}  // namespace pike::cli::detail
