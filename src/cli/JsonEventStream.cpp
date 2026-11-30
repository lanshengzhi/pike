#include "JsonEventStream.hpp"

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <glaze/glaze.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli::detail {
namespace {

// Preserve exact 64-bit unsigned/signed integers (e.g., file_identity.mtime_ns)
// across JSON event serialization without IEEE-754 double rounding.
using JsonValue = glz::generic_u64;

std::int64_t NowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string WriteJson(const JsonValue& v) {
  std::string out;
  (void)glz::write_json(v, out);
  return out;
}

JsonValue ParseJsonOrObject(std::string_view raw) {
  if (raw.empty()) {
    return JsonValue::object_t{};
  }
  JsonValue parsed{};
  if (!glz::read_json(parsed, raw)) {
    return parsed;
  }
  return JsonValue::object_t{};
}

std::string ProtocolToWireApi(pike::ai::ProviderProtocol protocol) {
  switch (protocol) {
    case pike::ai::ProviderProtocol::kAnthropicMessages:
      return "anthropic-messages";
    case pike::ai::ProviderProtocol::kOpenAiChatCompletions:
      return "openai-completions";
    case pike::ai::ProviderProtocol::kOpenAiResponses:
      return "openai-responses";
    case pike::ai::ProviderProtocol::kGeminiGenerateContent:
      return "google-generative-ai";
  }
  return "openai-completions";
}

struct ResolvedProviderWire {
  std::string api{};
  std::string base_url{};
};

ResolvedProviderWire ResolveProviderWire(
    std::string_view provider,
    std::span<const pike::ai::ProviderStatus> providers) {
  for (const pike::ai::ProviderStatus& status : providers) {
    if (status.name == provider) {
      std::string url = status.base_url;
      if (url.empty()) {
        url = std::string{pike::ai::DefaultBaseUrlForProtocol(status.protocol)};
      }
      return ResolvedProviderWire{
          .api = ProtocolToWireApi(status.protocol),
          .base_url = std::move(url),
      };
    }
  }
  if (const auto* preset = pike::ai::FindProviderPreset(provider);
      preset != nullptr) {
    return ResolvedProviderWire{
        .api = ProtocolToWireApi(preset->protocol),
        .base_url = std::string{preset->default_base_url},
    };
  }
  if (provider == "google") {
    return ResolvedProviderWire{
        .api = "google-generative-ai",
        .base_url = std::string{pike::ai::DefaultBaseUrlForProtocol(
            pike::ai::ProviderProtocol::kGeminiGenerateContent)},
    };
  }
  return ResolvedProviderWire{
      .api = "openai-completions",
      .base_url = {},
  };
}

JsonValue::object_t BuildUsageObj(const pike::ai::TokenUsage& u) {
  JsonValue::object_t obj;
  obj["input"] = static_cast<double>(u.input);
  obj["output"] = static_cast<double>(u.output);
  obj["cacheRead"] = static_cast<double>(u.cache_read);
  obj["cacheWrite"] = static_cast<double>(u.cache_write);
  if (u.cache_write_1h.has_value()) {
    obj["cacheWrite1h"] = static_cast<double>(*u.cache_write_1h);
  }
  if (u.reasoning.has_value()) {
    obj["reasoning"] = static_cast<double>(*u.reasoning);
  }
  obj["totalTokens"] = static_cast<double>(u.total_tokens);
  JsonValue::object_t cost;
  if (u.cost.has_value()) {
    cost["input"] = u.cost->input;
    cost["output"] = u.cost->output;
    cost["cacheRead"] = u.cost->cache_read;
    cost["cacheWrite"] = u.cost->cache_write;
    cost["total"] = u.cost->total;
    if (u.cost->total_from_provider) {
      cost["totalFromProvider"] = true;
    }
  } else {
    cost["input"] = 0.0;
    cost["output"] = 0.0;
    cost["cacheRead"] = 0.0;
    cost["cacheWrite"] = 0.0;
    cost["total"] = 0.0;
  }
  obj["cost"].data = std::move(cost);
  return obj;
}

JsonValue::object_t BuildPendingAssistantMsg(
    const pike::session::ReadModelBase& snap,
    std::span<const pike::ai::ProviderStatus> providers,
    const pike::ai::TokenUsage& usage) {
  const ResolvedProviderWire wire =
      ResolveProviderWire(snap.provider, providers);
  JsonValue::object_t msg;
  msg["role"] = "assistant";
  msg["content"].data = JsonValue::array_t{};
  msg["api"] = wire.api;
  msg["provider"] = snap.provider;
  msg["model"] = snap.model;
  msg["usage"].data = BuildUsageObj(usage);
  msg["stopReason"] = "pending";
  msg["timestamp"] = static_cast<double>(NowMs());
  return msg;
}

JsonValue::object_t BuildToolResultObj(
    const pike::session::ToolExecutionRecord& rec) {
  JsonValue::object_t res;
  JsonValue::array_t content;
  if (!rec.content_blocks.empty()) {
    for (const pike::ai::ContentBlock& blk : rec.content_blocks) {
      std::visit(
          [&content](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
              JsonValue::object_t b;
              b["type"] = "text";
              b["text"] = item.text;
              content.emplace_back(std::move(b));
            } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
              JsonValue::object_t b;
              b["type"] = "image";
              b["data"] = item.data;
              b["mimeType"] = item.mime_type;
              content.emplace_back(std::move(b));
            } else {
              static_assert(false, "unhandled content block");
            }
          },
          blk);
    }
  } else {
    JsonValue::object_t tb;
    tb["type"] = "text";
    tb["text"] = rec.content;
    content.emplace_back(std::move(tb));
  }
  res["content"].data = std::move(content);
  res["details"] = ParseJsonOrObject(rec.details_json);
  return res;
}

JsonValue::object_t BuildCompactionResultObj(
    const pike::session::CompactionFinished& fin) {
  JsonValue::object_t res;
  res["summary"] = fin.summary;
  res["firstKeptEntryId"] = fin.first_kept_record_id;
  res["tokensBefore"] = static_cast<double>(fin.tokens_before);
  if (fin.estimated_tokens_after.has_value()) {
    res["estimatedTokensAfter"] =
        static_cast<double>(*fin.estimated_tokens_after);
  }
  if (fin.usage.has_value()) {
    res["usage"].data = BuildUsageObj(*fin.usage);
  }
  if (!fin.details_json.empty()) {
    res["details"] = ParseJsonOrObject(fin.details_json);
  }
  return res;
}

JsonValue BuildTreeNode(
    std::size_t idx, const std::vector<pike::session::ReadRecord>& records,
    const std::vector<std::vector<std::size_t>>& children_by_idx,
    const std::unordered_map<std::string_view, const pike::session::ReadLabel*>&
        labels_by_target) {
  const pike::session::ReadRecord& rec = records[idx];
  JsonValue::object_t node;
  node["entry"] = ParseJsonOrObject(pike::session::EncodeSessionEntryJson(
      rec.id, rec.parent_id, rec.timestamp, rec.record));
  JsonValue::array_t kids;
  kids.reserve(children_by_idx[idx].size());
  for (const std::size_t child_idx : children_by_idx[idx]) {
    kids.emplace_back(
        BuildTreeNode(child_idx, records, children_by_idx, labels_by_target));
  }
  node["children"].data = std::move(kids);
  if (const auto it = labels_by_target.find(rec.id);
      it != labels_by_target.end() && it->second != nullptr) {
    node["label"] = it->second->label;
    if (!it->second->timestamp.empty()) {
      node["labelTimestamp"] = it->second->timestamp;
    }
  }
  JsonValue wrapped;
  wrapped.data = std::move(node);
  return wrapped;
}

}  // namespace

struct JsonEventEmitter::State {
  enum class BlockKind : std::uint8_t {
    kNone = 0,
    kThinking,
    kText,
  };

  struct ActiveToolInfo {
    std::string tool_name{};
    JsonValue args{JsonValue::object_t{}};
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
  std::optional<JsonValue> last_turn_assistant{};
  JsonValue::array_t turn_tool_results{};
  JsonValue::array_t run_messages{};
  bool in_retry{false};
  std::uint32_t retry_attempt{0};

  void Reset() {
    in_run = false;
    in_turn = false;
    in_assistant_msg = false;
    active_block = BlockKind::kNone;
    content_index = 0;
    block_buffer.clear();
    current_usage = {};
    active_tools_in_flight = 0;
    active_tools.clear();
    last_turn_assistant.reset();
    turn_tool_results.clear();
    run_messages.clear();
    in_retry = false;
    retry_attempt = 0;
  }

  static void EmitObj(const JsonValue::object_t& obj,
                      std::vector<std::string>& out) {
    JsonValue wrapped;
    wrapped.data = obj;
    out.push_back(WriteJson(wrapped));
  }

  void EmitEntryAppended(std::string_view record_id, std::string_view parent_id,
                         std::string_view timestamp,
                         const pike::session::ConversationRecord& record,
                         std::vector<std::string>& out) const {
    if (record_id.empty()) {
      return;
    }
    JsonValue::object_t ev;
    ev["type"] = "entry_appended";
    ev["entry"] = ParseJsonOrObject(pike::session::EncodeSessionEntryJson(
        record_id, parent_id, timestamp, record));
    EmitObj(ev, out);
  }

  void EmitMessageUpdate(JsonValue::object_t ame,
                         std::vector<std::string>& out) const {
    JsonValue::object_t ev;
    ev["type"] = "message_update";
    ev["usage"].data = BuildUsageObj(current_usage);
    ev["assistantMessageEvent"].data = std::move(ame);
    EmitObj(ev, out);
  }

  void EnsureTurnStarted(std::vector<std::string>& out) {
    if (!in_turn) {
      in_turn = true;
      JsonValue::object_t ev;
      ev["type"] = "turn_start";
      EmitObj(ev, out);
    }
  }

  void EnsureAssistantStarted(
      const pike::session::ReadModelBase& snap,
      std::span<const pike::ai::ProviderStatus> providers,
      std::vector<std::string>& out) {
    EnsureTurnStarted(out);
    if (!in_assistant_msg) {
      in_assistant_msg = true;
      active_block = BlockKind::kNone;
      content_index = 0;
      block_buffer.clear();
      current_usage = {};
      JsonValue::object_t ev;
      ev["type"] = "message_start";
      ev["message"].data =
          BuildPendingAssistantMsg(snap, providers, current_usage);
      EmitObj(ev, out);
    }
  }

  void CloseActiveBlock(std::vector<std::string>& out) {
    if (active_block == BlockKind::kNone) {
      return;
    }
    JsonValue::object_t ame;
    ame["type"] =
        active_block == BlockKind::kThinking ? "thinking_end" : "text_end";
    ame["contentIndex"] = static_cast<double>(content_index);
    ame["content"] = block_buffer;
    EmitMessageUpdate(std::move(ame), out);
    active_block = BlockKind::kNone;
    block_buffer.clear();
    ++content_index;
  }

  void EmitToolCallUpdates(
      const std::vector<pike::session::ToolCallRecord>& tcs,
      std::vector<std::string>& out) {
    for (const pike::session::ToolCallRecord& tc : tcs) {
      JsonValue::object_t start_ame;
      start_ame["type"] = "toolcall_start";
      start_ame["contentIndex"] = static_cast<double>(content_index);
      start_ame["id"] = tc.id;
      start_ame["toolName"] = tc.name;
      EmitMessageUpdate(std::move(start_ame), out);

      if (!tc.arguments.empty()) {
        JsonValue::object_t delta_ame;
        delta_ame["type"] = "toolcall_delta";
        delta_ame["contentIndex"] = static_cast<double>(content_index);
        delta_ame["delta"] = tc.arguments;
        EmitMessageUpdate(std::move(delta_ame), out);
      }

      JsonValue::object_t tc_obj;
      tc_obj["type"] = "toolCall";
      tc_obj["id"] = tc.id;
      tc_obj["name"] = tc.name;
      tc_obj["arguments"] = ParseJsonOrObject(tc.arguments);
      if (!tc.thought_signature.empty()) {
        tc_obj["thoughtSignature"] = tc.thought_signature;
      }
      if (!tc.tool_namespace.empty()) {
        tc_obj["namespace"] = tc.tool_namespace;
      }

      JsonValue::object_t end_ame;
      end_ame["type"] = "toolcall_end";
      end_ame["contentIndex"] = static_cast<double>(content_index);
      end_ame["toolCall"].data = std::move(tc_obj);
      EmitMessageUpdate(std::move(end_ame), out);
      ++content_index;
    }
  }

  void EmitTurnEnd(std::vector<std::string>& out) {
    if (!in_turn || !last_turn_assistant.has_value()) {
      return;
    }
    JsonValue::object_t ev;
    ev["type"] = "turn_end";
    ev["message"] = *last_turn_assistant;
    ev["toolResults"].data = std::move(turn_tool_results);
    turn_tool_results.clear();
    last_turn_assistant.reset();
    in_turn = false;
    EmitObj(ev, out);
  }

  void HandleDelta(BlockKind kind, std::string_view text,
                   const pike::session::ReadModelBase& snap,
                   std::span<const pike::ai::ProviderStatus> providers,
                   std::vector<std::string>& out) {
    EnsureAssistantStarted(snap, providers, out);
    if (active_block != kind) {
      CloseActiveBlock(out);
      active_block = kind;
      block_buffer.clear();
      JsonValue::object_t start_ame;
      start_ame["type"] =
          kind == BlockKind::kThinking ? "thinking_start" : "text_start";
      start_ame["contentIndex"] = static_cast<double>(content_index);
      EmitMessageUpdate(std::move(start_ame), out);
    }
    block_buffer.append(text);
    JsonValue::object_t delta_ame;
    delta_ame["type"] =
        kind == BlockKind::kThinking ? "thinking_delta" : "text_delta";
    delta_ame["contentIndex"] = static_cast<double>(content_index);
    delta_ame["delta"] = std::string{text};
    EmitMessageUpdate(std::move(delta_ame), out);
  }

  void HandleRecordAppended(const pike::session::RecordAppended& p,
                            const pike::session::ReadModelBase& snap,
                            std::span<const pike::ai::ProviderStatus> providers,
                            std::vector<std::string>& out) {
    EmitEntryAppended(p.record_id, p.parent_id, p.timestamp, p.record, out);

    if (const auto* user =
            std::get_if<pike::session::UserPromptRecord>(&p.record)) {
      if (const auto encoded = pike::session::EncodeSessionMessageJson(
              p.record, user->timestamp_ms);
          encoded.has_value()) {
        JsonValue msg = ParseJsonOrObject(*encoded);
        JsonValue::object_t start_ev;
        start_ev["type"] = "message_start";
        start_ev["message"] = msg;
        EmitObj(start_ev, out);

        JsonValue::object_t end_ev;
        end_ev["type"] = "message_end";
        end_ev["message"] = msg;
        EmitObj(end_ev, out);
        if (in_run) {
          run_messages.emplace_back(std::move(msg));
        }
      }
      return;
    }

    if (const auto* asst =
            std::get_if<pike::session::AssistantTurnRecord>(&p.record)) {
      if (in_retry) {
        in_retry = false;
        JsonValue::object_t retry_end;
        retry_end["type"] = "auto_retry_end";
        retry_end["success"] = true;
        retry_end["attempt"] = static_cast<double>(retry_attempt);
        EmitObj(retry_end, out);
      }
      EnsureAssistantStarted(snap, providers, out);
      if (asst->usage.has_value()) {
        current_usage = *asst->usage;
      }
      CloseActiveBlock(out);
      if (!asst->tool_calls.empty()) {
        EmitToolCallUpdates(asst->tool_calls, out);
      }
      in_assistant_msg = false;

      if (const auto encoded = pike::session::EncodeSessionMessageJson(
              p.record, asst->timestamp_ms);
          encoded.has_value()) {
        JsonValue msg = ParseJsonOrObject(*encoded);
        JsonValue::object_t end_ev;
        end_ev["type"] = "message_end";
        end_ev["message"] = msg;
        EmitObj(end_ev, out);

        last_turn_assistant = msg;
        if (in_run) {
          run_messages.emplace_back(std::move(msg));
        }
        if (asst->tool_calls.empty()) {
          EmitTurnEnd(out);
        }
      }
      return;
    }

    if (const auto* bash =
            std::get_if<pike::session::UserBashRecord>(&p.record)) {
      if (const auto encoded = pike::session::EncodeSessionMessageJson(
              p.record, bash->timestamp_ms);
          encoded.has_value()) {
        JsonValue msg = ParseJsonOrObject(*encoded);
        JsonValue::object_t start_ev;
        start_ev["type"] = "message_start";
        start_ev["message"] = msg;
        EmitObj(start_ev, out);

        JsonValue::object_t end_ev;
        end_ev["type"] = "message_end";
        end_ev["message"] = std::move(msg);
        EmitObj(end_ev, out);
      }
      return;
    }

    if (const auto* info =
            std::get_if<pike::session::SessionInfoRecord>(&p.record)) {
      JsonValue::object_t ev;
      ev["type"] = "session_info_changed";
      if (info->name.has_value() && !info->name->empty()) {
        ev["name"] = *info->name;
      }
      EmitObj(ev, out);
      return;
    }

    if (const auto* th =
            std::get_if<pike::session::ThinkingLevelChangeRecord>(&p.record)) {
      JsonValue::object_t ev;
      ev["type"] = "thinking_level_changed";
      ev["level"] = th->thinking_level;
      EmitObj(ev, out);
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
    JsonValue::object_t end_ev;
    end_ev["type"] = "tool_execution_end";
    end_ev["toolCallId"] = tool->tool_call_id;
    end_ev["toolName"] = tool->tool_name;
    end_ev["result"].data = BuildToolResultObj(*tool);
    end_ev["isError"] = !tool->success;
    EmitObj(end_ev, out);

    if (const auto encoded = pike::session::EncodeSessionMessageJson(
            p.record, tool->timestamp_ms);
        encoded.has_value()) {
      JsonValue msg = ParseJsonOrObject(*encoded);
      JsonValue::object_t ms;
      ms["type"] = "message_start";
      ms["message"] = msg;
      EmitObj(ms, out);

      JsonValue::object_t me;
      me["type"] = "message_end";
      me["message"] = msg;
      EmitObj(me, out);

      turn_tool_results.emplace_back(msg);
      if (in_run) {
        run_messages.emplace_back(std::move(msg));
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
      JsonValue::object_t retry_end;
      retry_end["type"] = "auto_retry_end";
      retry_end["success"] = p.outcome == pike::session::RunOutcome::kCompleted;
      retry_end["attempt"] = static_cast<double>(retry_attempt);
      if (p.outcome != pike::session::RunOutcome::kCompleted &&
          !p.error_message.empty()) {
        retry_end["finalError"] = p.error_message;
      }
      EmitObj(retry_end, out);
    }
    CloseActiveBlock(out);
    in_assistant_msg = false;
    EmitTurnEnd(out);

    JsonValue::object_t agent_end;
    agent_end["type"] = "agent_end";
    agent_end["messages"].data = std::move(run_messages);
    agent_end["willRetry"] = false;
    run_messages.clear();
    in_run = false;
    EmitObj(agent_end, out);

    // Emit `agent_settled` only when the session is truly settled (no active
    // run and no queued steering/follow-up prompts left behind).
    if (snap.settled()) {
      JsonValue::object_t settled;
      settled["type"] = "agent_settled";
      settled["aborted"] = p.outcome == pike::session::RunOutcome::kAborted;
      EmitObj(settled, out);
    }
  }

  static void EmitBackgroundJobStarted(
      const pike::session::BackgroundJobStarted& payload,
      std::vector<std::string>& out) {
    JsonValue::object_t ev;
    ev["type"] = "background_job_started";
    ev["job_id"] = payload.job.job_id;
    ev["tool_call_id"] = payload.job.tool_call_id;
    ev["display_command"] = payload.job.display_command;
    ev["started_ms"] = payload.job.started_ms;
    if (payload.job.spill_path.has_value() &&
        !payload.job.spill_path->empty()) {
      ev["spill_path"] = *payload.job.spill_path;
    }
    ev["running"] = payload.job.running;
    ev["auto_backgrounded"] = payload.job.auto_backgrounded;
    EmitObj(ev, out);
  }

  static void EmitBackgroundJobFinished(
      const pike::session::BackgroundJobFinished& payload,
      std::vector<std::string>& out) {
    JsonValue::object_t ev;
    ev["type"] = "background_job_finished";
    ev["job_id"] = payload.job_id;
    ev["tool_call_id"] = payload.tool_call_id;
    ev["display_command"] = payload.display_command;
    ev["execution_stop"] = payload.execution_stop;
    if (payload.exit_code.has_value()) {
      ev["exit_code"] = static_cast<double>(*payload.exit_code);
    }
    if (payload.signal.has_value()) {
      ev["signal"] = static_cast<double>(*payload.signal);
    }
    if (payload.signal_name.has_value() && !payload.signal_name->empty()) {
      ev["signal_name"] = *payload.signal_name;
    }
    ev["wall_time_ms"] = payload.wall_time_ms;
    ev["success"] = payload.success;
    ev["truncated"] = payload.truncated;
    ev["binary"] = payload.binary;
    ev["orphaned_processes_killed"] = payload.orphaned_processes_killed;
    ev["stopped_by_request"] = payload.stopped_by_request;
    if (payload.spill_path.has_value() && !payload.spill_path->empty()) {
      ev["spill_path"] = *payload.spill_path;
    }
    ev["details"] = ParseJsonOrObject(payload.details_json);
    EmitObj(ev, out);
  }
};

JsonEventEmitter::JsonEventEmitter() : state_(std::make_unique<State>()) {}
JsonEventEmitter::~JsonEventEmitter() = default;

void JsonEventEmitter::Reset() { state_->Reset(); }

void JsonEventEmitter::OnEvent(
    const pike::session::ReadModelEvent& event,
    const pike::session::ReadModelBase& snap,
    std::vector<std::string>& out_lines,
    std::span<const pike::ai::ProviderStatus> providers) {
  const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
  if (patch == nullptr) {
    return;
  }

  std::visit(
      [this, &snap, &out_lines, providers](const auto& payload) {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
          state_->Reset();
          state_->in_run = true;
          JsonValue::object_t start;
          start["type"] = "agent_start";
          State::EmitObj(start, out_lines);
          state_->EnsureTurnStarted(out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantReasoningDelta>) {
          state_->HandleDelta(State::BlockKind::kThinking, payload.text, snap,
                              providers, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTextDelta>) {
          state_->HandleDelta(State::BlockKind::kText, payload.text, snap,
                              providers, out_lines);
        } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
          ++state_->active_tools_in_flight;
          JsonValue args = ParseJsonOrObject(payload.tool.arguments_json);
          state_->active_tools[payload.tool.tool_call_id] =
              State::ActiveToolInfo{
                  .tool_name = payload.tool.tool_name,
                  .args = args,
          };
          JsonValue::object_t ev;
          ev["type"] = "tool_execution_start";
          ev["toolCallId"] = payload.tool.tool_call_id;
          ev["toolName"] = payload.tool.tool_name;
          ev["args"] = std::move(args);
          State::EmitObj(ev, out_lines);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::ToolOutputDelta>) {
          JsonValue::object_t ev;
          ev["type"] = "tool_execution_update";
          ev["toolCallId"] = payload.tool_call_id;
          if (const auto it = state_->active_tools.find(payload.tool_call_id);
              it != state_->active_tools.end()) {
            ev["toolName"] = it->second.tool_name;
            ev["args"] = it->second.args;
          } else {
            ev["toolName"] = "";
            ev["args"].data = JsonValue::object_t{};
          }
          JsonValue::array_t content;
          JsonValue::object_t tb;
          tb["type"] = "text";
          tb["text"] = payload.text;
          content.emplace_back(std::move(tb));
          JsonValue::object_t partial;
          partial["content"].data = std::move(content);
          partial["details"].data = JsonValue::object_t{};
          ev["partialResult"].data = std::move(partial);
          State::EmitObj(ev, out_lines);
        } else if constexpr (std::is_same_v<T, pike::session::ToolCompleted>) {
          state_->HandleToolCompleted(payload, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BackgroundJobStarted>) {
          State::EmitBackgroundJobStarted(payload, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BackgroundJobFinished>) {
          State::EmitBackgroundJobFinished(payload, out_lines);
        } else if constexpr (std::is_same_v<T, pike::session::RecordAppended>) {
          state_->HandleRecordAppended(payload, snap, providers, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::QueuedPromptsChanged>) {
          JsonValue::array_t steering;
          JsonValue::array_t follow_up;
          for (const pike::session::QueuedPrompt& qp : payload.prompts) {
            if (qp.delivery == pike::session::PromptDelivery::kFollowUp) {
              follow_up.emplace_back(qp.text);
            } else {
              steering.emplace_back(qp.text);
            }
          }
          JsonValue::object_t ev;
          ev["type"] = "queue_update";
          ev["steering"].data = std::move(steering);
          ev["followUp"].data = std::move(follow_up);
          State::EmitObj(ev, out_lines);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::CompactionStarted>) {
          JsonValue::object_t ev;
          ev["type"] = "compaction_start";
          ev["reason"] = payload.reason;
          State::EmitObj(ev, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionFinished>) {
          JsonValue::object_t ev;
          ev["type"] = "compaction_end";
          ev["reason"] = payload.reason;
          if (payload.success) {
            ev["result"].data = BuildCompactionResultObj(payload);
          }
          ev["aborted"] = payload.aborted;
          ev["willRetry"] = payload.will_retry;
          if (!payload.success && !payload.error_message.empty()) {
            ev["errorMessage"] = payload.error_message;
          }
          State::EmitObj(ev, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::RecoveryRetryScheduled>) {
          state_->in_retry = true;
          state_->retry_attempt = payload.attempt;
          JsonValue::object_t ev;
          ev["type"] = "auto_retry_start";
          ev["attempt"] = static_cast<double>(payload.attempt);
          ev["maxAttempts"] = static_cast<double>(payload.budget);
          ev["delayMs"] = static_cast<double>(payload.delay_ms);
          ev["errorMessage"] = payload.error_code;
          State::EmitObj(ev, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::UserBashOutputDelta>) {
          JsonValue::object_t ev;
          ev["type"] = "bash_execution_update";
          if (payload.request_id.has_value() && !payload.request_id->empty()) {
            ev["id"] = *payload.request_id;
          }
          ev["delta"] = payload.text;
          State::EmitObj(ev, out_lines);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::SessionSettingsChanged>) {
          if (payload.thinking_level.has_value()) {
            JsonValue::object_t ev;
            ev["type"] = "thinking_level_changed";
            ev["level"] = *payload.thinking_level;
            State::EmitObj(ev, out_lines);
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
    std::span<const pike::ai::ProviderStatus> providers) {
  const ResolvedProviderWire wire = ResolveProviderWire(m.provider, providers);
  JsonValue::object_t obj;
  obj["id"] = m.id;
  obj["name"] = m.name.empty() ? m.id : m.name;
  obj["api"] = wire.api;
  obj["provider"] = m.provider;
  obj["baseUrl"] = wire.base_url;
  obj["reasoning"] = m.SupportsReasoning();
  JsonValue::array_t input;
  if (m.input_modalities.empty()) {
    input.emplace_back("text");
  } else {
    for (const pike::ai::InputModality mod : m.input_modalities) {
      input.emplace_back(mod == pike::ai::InputModality::kImage ? "image"
                                                                : "text");
    }
  }
  obj["input"].data = std::move(input);
  obj["contextWindow"] = static_cast<double>(m.context_window);
  obj["maxTokens"] = static_cast<double>(m.max_output_tokens);
  // Only include `cost` when pricing is actually known (ADR-0008 §3: never
  // conflate unknown pricing with $0 free models).
  if (m.pricing.has_value()) {
    JsonValue::object_t cost;
    cost["input"] = m.pricing->input_per_million;
    cost["output"] = m.pricing->output_per_million;
    cost["cacheRead"] = m.pricing->cache_read_per_million;
    cost["cacheWrite"] = m.pricing->cache_write_per_million;
    obj["cost"].data = std::move(cost);
  }
  JsonValue wrapped;
  wrapped.data = std::move(obj);
  return WriteJson(wrapped);
}

std::string EncodeWireUsageJson(const pike::ai::TokenUsage& u) {
  JsonValue wrapped;
  wrapped.data = BuildUsageObj(u);
  return WriteJson(wrapped);
}

std::string EncodeWireSessionStatsJson(
    const pike::session::SessionStats& stats,
    const pike::session::ReadModelBase& snap) {
  JsonValue::object_t obj;
  if (snap.persisted && !snap.session_locator.empty()) {
    obj["sessionFile"] = snap.session_locator;
  }
  obj["sessionId"] = snap.session_id;
  obj["userMessages"] = static_cast<double>(stats.user_messages);
  obj["assistantMessages"] = static_cast<double>(stats.assistant_messages);
  obj["toolCalls"] = static_cast<double>(stats.tool_calls);
  obj["toolResults"] = static_cast<double>(stats.tool_results);
  obj["totalMessages"] = static_cast<double>(stats.total_messages);

  JsonValue::object_t tokens;
  tokens["input"] = static_cast<double>(stats.input_tokens);
  tokens["output"] = static_cast<double>(stats.output_tokens);
  tokens["cacheRead"] = static_cast<double>(stats.cache_read_tokens);
  tokens["cacheWrite"] = static_cast<double>(stats.cache_write_tokens);
  tokens["total"] = static_cast<double>(stats.total_tokens);
  obj["tokens"].data = std::move(tokens);

  obj["cost"] = stats.total_cost_usd;

  if (stats.context_window > 0) {
    JsonValue::object_t ctx;
    if (stats.context_tokens.has_value()) {
      ctx["tokens"] = static_cast<double>(*stats.context_tokens);
      ctx["percent"] = (static_cast<double>(*stats.context_tokens) * 100.0) /
                       static_cast<double>(stats.context_window);
    } else {
      ctx["tokens"] = nullptr;
      ctx["percent"] = nullptr;
    }
    ctx["contextWindow"] = static_cast<double>(stats.context_window);
    obj["contextUsage"].data = std::move(ctx);
  }
  JsonValue wrapped;
  wrapped.data = std::move(obj);
  return WriteJson(wrapped);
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

  JsonValue::array_t tree;
  tree.reserve(roots.size());
  for (const std::size_t root_idx : roots) {
    tree.emplace_back(BuildTreeNode(root_idx, records, children, labels));
  }
  JsonValue wrapped;
  wrapped.data = std::move(tree);
  return WriteJson(wrapped);
}

std::string EncodeWireCompactionResultJson(
    const pike::session::CompactionFinished& finished) {
  JsonValue wrapped;
  wrapped.data = BuildCompactionResultObj(finished);
  return WriteJson(wrapped);
}

std::string FormatWireQueueMode(std::string_view internal_mode) {
  if (internal_mode == "all") {
    return "all";
  }
  return "one-at-a-time";
}

}  // namespace pike::cli::detail
