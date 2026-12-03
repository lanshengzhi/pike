#include "JsonEventStream.hpp"

#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike_json/JsonWrite.hpp"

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

namespace pike::cli::detail::ev_wire {

struct CostWire {
  double input{0.0};
  double output{0.0};
  double cacheRead{0.0};
  double cacheWrite{0.0};
  double total{0.0};
  std::optional<bool> totalFromProvider{};
};

struct UsageWire {
  std::int64_t input{0};
  std::int64_t output{0};
  std::int64_t cacheRead{0};
  std::int64_t cacheWrite{0};
  std::optional<std::int64_t> cacheWrite1h{};
  std::optional<std::int64_t> reasoning{};
  std::int64_t totalTokens{0};
  CostWire cost{};
};

struct ContentBlockWire {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<std::string> data{};
  std::optional<std::string> mimeType{};
};

struct TreeNodeWire {
  glz::raw_json entry{"{}"};
  std::vector<TreeNodeWire> children{};
  std::optional<std::string> label{};
  std::optional<std::string> labelTimestamp{};
};

}  // namespace pike::cli::detail::ev_wire

namespace pike::cli::detail {
namespace {

namespace w = ev_wire;

template <typename T>
std::string WriteJson(const T& v) {
  return pike::json::WriteOrEmpty<pike::json::kSkipNullOpts>(v);
}

template <typename... Args>
std::string ObjJson(Args&&... args) {
  return WriteJson(glz::obj{std::forward<Args>(args)...});
}

template <typename... Args>
void EmitObj(std::vector<std::string>& out, Args&&... args) {
  out.push_back(ObjJson(std::forward<Args>(args)...));
}

std::optional<std::string> OptNonEmpty(std::string_view sv) {
  return sv.empty() ? std::nullopt : std::optional<std::string>{sv};
}

glz::raw_json RawJsonOrEmptyObject(std::string_view raw) {
  if (!raw.empty() && !glz::validate_json(raw)) {
    return glz::raw_json{std::string{raw}};
  }
  return glz::raw_json{"{}"};
}

std::int64_t NowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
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
    if (status.name == provider && status.protocol.has_value()) {
      std::string url = status.base_url;
      if (url.empty()) {
        url =
            std::string{pike::ai::DefaultBaseUrlForProtocol(*status.protocol)};
      }
      return {.api = ProtocolToWireApi(*status.protocol),
              .base_url = std::move(url)};
    }
  }
  if (const auto* preset = pike::ai::FindProviderPreset(provider);
      preset != nullptr) {
    return {.api = ProtocolToWireApi(preset->protocol),
            .base_url = std::string{preset->default_base_url}};
  }
  if (provider == "google") {
    return {.api = "google-generative-ai",
            .base_url = std::string{pike::ai::DefaultBaseUrlForProtocol(
                pike::ai::ProviderProtocol::kGeminiGenerateContent)}};
  }
  return {.api = "openai-completions", .base_url = {}};
}

w::UsageWire BuildUsage(const pike::ai::TokenUsage& u) {
  w::CostWire cost{};
  if (u.cost.has_value()) {
    cost = {.input = u.cost->input,
            .output = u.cost->output,
            .cacheRead = u.cost->cache_read,
            .cacheWrite = u.cost->cache_write,
            .total = u.cost->total,
            .totalFromProvider = u.cost->total_from_provider
                                     ? std::optional<bool>{true}
                                     : std::nullopt};
  }
  return {.input = u.input,
          .output = u.output,
          .cacheRead = u.cache_read,
          .cacheWrite = u.cache_write,
          .cacheWrite1h = u.cache_write_1h,
          .reasoning = u.reasoning,
          .totalTokens = u.total_tokens,
          .cost = cost};
}

std::string BuildToolResultJson(const pike::session::ToolExecutionRecord& rec) {
  std::vector<w::ContentBlockWire> content;
  if (!rec.content_blocks.empty()) {
    content.reserve(rec.content_blocks.size());
    for (const pike::ai::ContentBlock& blk : rec.content_blocks) {
      std::visit(
          [&content](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
              content.push_back({.type = "text", .text = item.text});
            } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
              content.push_back({.type = "image",
                                 .data = item.data,
                                 .mimeType = item.mime_type});
            } else {
              static_assert(false, "unhandled content block");
            }
          },
          blk);
    }
  } else {
    content.push_back({.type = "text", .text = rec.content});
  }
  return ObjJson("content", content, "details",
                 RawJsonOrEmptyObject(rec.details_json));
}

w::TreeNodeWire BuildTreeNode(
    std::size_t idx, const std::vector<pike::session::ReadRecord>& records,
    const std::vector<std::vector<std::size_t>>& children_by_idx,
    const std::unordered_map<std::string_view, const pike::session::ReadLabel*>&
        labels_by_target) {
  const pike::session::ReadRecord& rec = records[idx];
  w::TreeNodeWire node{
      .entry = glz::raw_json{pike::session::EncodeSessionEntryJson(
          rec.id, rec.parent_id, rec.timestamp, rec.record)},
  };
  node.children.reserve(children_by_idx[idx].size());
  for (const std::size_t child_idx : children_by_idx[idx]) {
    node.children.push_back(
        BuildTreeNode(child_idx, records, children_by_idx, labels_by_target));
  }
  if (const auto it = labels_by_target.find(rec.id);
      it != labels_by_target.end() && it->second != nullptr) {
    node.label = it->second->label;
    node.labelTimestamp = OptNonEmpty(it->second->timestamp);
  }
  return node;
}

}  // namespace

struct JsonEventEmitter::State {
  enum class BlockKind : std::uint8_t { kNone = 0, kThinking, kText };

  struct ActiveToolInfo {
    std::string tool_name{};
    glz::raw_json args{"{}"};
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
  std::optional<glz::raw_json> last_turn_assistant{};
  std::vector<glz::raw_json> turn_tool_results{};
  std::vector<glz::raw_json> run_messages{};
  bool in_retry{false};
  std::uint32_t retry_attempt{0};

  void Reset() { *this = State{}; }

  void EmitEntryAppended(std::string_view record_id, std::string_view parent_id,
                         std::string_view timestamp,
                         const pike::session::ConversationRecord& record,
                         std::vector<std::string>& out) const {
    if (!record_id.empty()) {
      EmitObj(out, "type", "entry_appended", "entry",
              glz::raw_json{pike::session::EncodeSessionEntryJson(
                  record_id, parent_id, timestamp, record)});
    }
  }

  template <typename... Args>
  void EmitMessageUpdate(std::vector<std::string>& out, Args&&... ame) const {
    EmitObj(out, "type", "message_update", "usage", BuildUsage(current_usage),
            "assistantMessageEvent", glz::obj{std::forward<Args>(ame)...});
  }

  void EnsureTurnStarted(std::vector<std::string>& out) {
    if (!in_turn) {
      in_turn = true;
      EmitObj(out, "type", "turn_start");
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
      const ResolvedProviderWire wire =
          ResolveProviderWire(snap.provider, providers);
      EmitObj(out, "type", "message_start", "message",
              glz::obj{"role", "assistant", "content", glz::raw_json{"[]"},
                       "api", wire.api, "provider", snap.provider, "model",
                       snap.model, "usage", BuildUsage(current_usage),
                       "stopReason", "pending", "timestamp", NowMs()});
    }
  }

  void CloseActiveBlock(std::vector<std::string>& out) {
    if (active_block == BlockKind::kNone) {
      return;
    }
    EmitMessageUpdate(
        out, "type",
        active_block == BlockKind::kThinking ? "thinking_end" : "text_end",
        "contentIndex", content_index, "content", block_buffer);
    active_block = BlockKind::kNone;
    block_buffer.clear();
    ++content_index;
  }

  void EmitToolCallUpdates(
      const std::vector<pike::session::ToolCallRecord>& tcs,
      std::vector<std::string>& out) {
    for (const pike::session::ToolCallRecord& tc : tcs) {
      EmitMessageUpdate(out, "type", "toolcall_start", "contentIndex",
                        content_index, "id", tc.id, "toolName", tc.name);
      if (!tc.arguments.empty()) {
        EmitMessageUpdate(out, "type", "toolcall_delta", "contentIndex",
                          content_index, "delta", tc.arguments);
      }
      EmitMessageUpdate(
          out, "type", "toolcall_end", "contentIndex", content_index,
          "toolCall",
          glz::obj{"type", "toolCall", "id", tc.id, "name", tc.name,
                   "arguments", RawJsonOrEmptyObject(tc.arguments),
                   "thoughtSignature", OptNonEmpty(tc.thought_signature),
                   "namespace", OptNonEmpty(tc.tool_namespace)});
      ++content_index;
    }
  }

  void EmitTurnEnd(std::vector<std::string>& out) {
    if (!in_turn || !last_turn_assistant.has_value()) {
      return;
    }
    EmitObj(out, "type", "turn_end", "message", *last_turn_assistant,
            "toolResults", turn_tool_results);
    turn_tool_results.clear();
    last_turn_assistant.reset();
    in_turn = false;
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
      EmitMessageUpdate(
          out, "type",
          kind == BlockKind::kThinking ? "thinking_start" : "text_start",
          "contentIndex", content_index);
    }
    block_buffer.append(text);
    EmitMessageUpdate(
        out, "type",
        kind == BlockKind::kThinking ? "thinking_delta" : "text_delta",
        "contentIndex", content_index, "delta", text);
  }

  void EmitMessageStartEnd(const glz::raw_json& msg,
                           std::vector<std::string>& out) const {
    EmitObj(out, "type", "message_start", "message", msg);
    EmitObj(out, "type", "message_end", "message", msg);
  }

  void HandleRecordAppended(const pike::session::RecordAppended& p,
                            const pike::session::ReadModelBase& snap,
                            std::span<const pike::ai::ProviderStatus> providers,
                            std::vector<std::string>& out) {
    EmitEntryAppended(p.record_id, p.parent_id, p.timestamp, p.record, out);

    if (const auto* user =
            std::get_if<pike::session::UserPromptRecord>(&p.record)) {
      if (auto enc = pike::session::EncodeSessionMessageJson(
              p.record, user->timestamp_ms);
          enc.has_value()) {
        glz::raw_json msg{std::move(*enc)};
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
        EmitObj(out, "type", "auto_retry_end", "success", true, "attempt",
                retry_attempt);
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

      if (auto enc = pike::session::EncodeSessionMessageJson(
              p.record, asst->timestamp_ms);
          enc.has_value()) {
        glz::raw_json msg{std::move(*enc)};
        EmitObj(out, "type", "message_end", "message", msg);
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
        EmitMessageStartEnd(glz::raw_json{std::move(*enc)}, out);
      }
      return;
    }

    if (const auto* info =
            std::get_if<pike::session::SessionInfoRecord>(&p.record)) {
      const auto name = (info->name.has_value() && !info->name->empty())
                            ? info->name
                            : std::nullopt;
      EmitObj(out, "type", "session_info_changed", "name", name);
      return;
    }

    if (const auto* th =
            std::get_if<pike::session::ThinkingLevelChangeRecord>(&p.record)) {
      EmitObj(out, "type", "thinking_level_changed", "level",
              th->thinking_level);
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
    EmitObj(out, "type", "tool_execution_end", "toolCallId", tool->tool_call_id,
            "toolName", tool->tool_name, "result",
            glz::raw_json{BuildToolResultJson(*tool)}, "isError",
            !tool->success);

    if (auto enc = pike::session::EncodeSessionMessageJson(p.record,
                                                           tool->timestamp_ms);
        enc.has_value()) {
      glz::raw_json msg{std::move(*enc)};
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
      EmitObj(out, "type", "auto_retry_end", "success", ok, "attempt",
              retry_attempt, "finalError",
              !ok ? OptNonEmpty(p.error_message) : std::nullopt);
    }
    CloseActiveBlock(out);
    in_assistant_msg = false;
    EmitTurnEnd(out);

    EmitObj(out, "type", "agent_end", "messages", run_messages, "willRetry",
            false);
    run_messages.clear();
    in_run = false;

    if (snap.settled()) {
      EmitObj(out, "type", "agent_settled", "aborted",
              p.outcome == pike::session::RunOutcome::kAborted);
    }
  }

  static void EmitBackgroundJobStarted(
      const pike::session::BackgroundJobStarted& payload,
      std::vector<std::string>& out) {
    EmitObj(
        out, "type", "background_job_started", "job_id", payload.job.job_id,
        "tool_call_id", payload.job.tool_call_id, "display_command",
        payload.job.display_command, "started_ms", payload.job.started_ms,
        "spill_path",
        (payload.job.spill_path.has_value() && !payload.job.spill_path->empty())
            ? payload.job.spill_path
            : std::nullopt,
        "running", payload.job.running, "auto_backgrounded",
        payload.job.auto_backgrounded);
  }

  static void EmitBackgroundJobFinished(
      const pike::session::BackgroundJobFinished& payload,
      std::vector<std::string>& out) {
    const pike::tools::BackgroundJobSummary& job = payload.job;
    EmitObj(out, "type", "background_job_finished", "job_id", job.job_id,
            "tool_call_id", job.tool_call_id, "display_command",
            job.display_command, "execution_stop", job.execution_stop,
            "exit_code", job.exit_code, "signal", job.signal, "signal_name",
            (job.signal_name.has_value() && !job.signal_name->empty())
                ? job.signal_name
                : std::nullopt,
            "wall_time_ms", job.wall_time_ms, "success", job.success,
            "truncated", job.truncated, "binary", job.binary,
            "orphaned_processes_killed", job.orphaned_processes_killed,
            "stopped_by_request", job.stopped_by_request, "spill_path",
            (job.spill_path.has_value() && !job.spill_path->empty())
                ? job.spill_path
                : std::nullopt,
            "details", RawJsonOrEmptyObject(job.details_json));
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
          EmitObj(out_lines, "type", "agent_start");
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
          glz::raw_json args =
              RawJsonOrEmptyObject(payload.tool.arguments_json);
          state_->active_tools[payload.tool.tool_call_id] = {
              .tool_name = payload.tool.tool_name, .args = args};
          EmitObj(out_lines, "type", "tool_execution_start", "toolCallId",
                  payload.tool.tool_call_id, "toolName", payload.tool.tool_name,
                  "args", args);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::ToolOutputDelta>) {
          std::string_view tool_name{};
          glz::raw_json args{"{}"};
          if (const auto it = state_->active_tools.find(payload.tool_call_id);
              it != state_->active_tools.end()) {
            tool_name = it->second.tool_name;
            args = it->second.args;
          }
          const std::vector<w::ContentBlockWire> blocks{
              {.type = "text", .text = payload.text}};
          EmitObj(out_lines, "type", "tool_execution_update", "toolCallId",
                  payload.tool_call_id, "toolName", tool_name, "args", args,
                  "partialResult",
                  glz::obj{"content", blocks, "details", glz::raw_json{"{}"}});
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolProgressUpdated>) {
          const auto it = state_->active_tools.find(payload.tool_call_id);
          if (it == state_->active_tools.end()) {
            return;
          }
          EmitObj(out_lines, "type", "tool_execution_update", "toolCallId",
                  payload.tool_call_id, "toolName", it->second.tool_name,
                  "args", it->second.args, "partialResult",
                  glz::obj{"content", glz::raw_json{"[]"}, "details",
                           RawJsonOrEmptyObject(payload.progress_json)});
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
          std::vector<std::string> steering;
          std::vector<std::string> follow_up;
          for (const pike::session::QueuedPrompt& qp : payload.prompts) {
            (qp.delivery == pike::session::PromptDelivery::kFollowUp ? follow_up
                                                                     : steering)
                .push_back(qp.text);
          }
          EmitObj(out_lines, "type", "queue_update", "steering", steering,
                  "followUp", follow_up);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::CompactionStarted>) {
          EmitObj(out_lines, "type", "compaction_start", "reason",
                  payload.reason);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionFinished>) {
          const auto result =
              payload.success
                  ? std::optional<glz::raw_json>{EncodeWireCompactionResultJson(
                        payload)}
                  : std::nullopt;
          EmitObj(out_lines, "type", "compaction_end", "reason", payload.reason,
                  "result", result, "aborted", payload.aborted, "willRetry",
                  payload.will_retry, "errorMessage",
                  !payload.success ? OptNonEmpty(payload.error_message)
                                   : std::nullopt);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::RecoveryRetryScheduled>) {
          state_->in_retry = true;
          state_->retry_attempt = payload.attempt;
          EmitObj(out_lines, "type", "auto_retry_start", "attempt",
                  payload.attempt, "maxAttempts", payload.budget, "delayMs",
                  payload.delay_ms, "errorMessage", payload.error_code);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::UserBashOutputDelta>) {
          const auto req_id =
              (payload.request_id.has_value() && !payload.request_id->empty())
                  ? payload.request_id
                  : std::nullopt;
          EmitObj(out_lines, "type", "bash_execution_update", "id", req_id,
                  "delta", payload.text);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::SessionSettingsChanged>) {
          if (payload.thinking_level.has_value()) {
            EmitObj(out_lines, "type", "thinking_level_changed", "level",
                    *payload.thinking_level);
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
  std::vector<std::string> input;
  if (m.input_modalities.empty()) {
    input.emplace_back("text");
  } else {
    input.reserve(m.input_modalities.size());
    for (const pike::ai::InputModality mod : m.input_modalities) {
      input.emplace_back(mod == pike::ai::InputModality::kImage ? "image"
                                                                : "text");
    }
  }
  const std::optional<glz::raw_json> cost =
      m.pricing.has_value()
          ? std::optional<glz::raw_json>{ObjJson(
                "input", m.pricing->input_per_million, "output",
                m.pricing->output_per_million, "cacheRead",
                m.pricing->cache_read_per_million, "cacheWrite",
                m.pricing->cache_write_per_million)}
          : std::nullopt;
  return ObjJson("id", m.id, "name", m.name.empty() ? m.id : m.name, "api",
                 wire.api, "provider", m.provider, "baseUrl", wire.base_url,
                 "reasoning", m.SupportsReasoning(), "input", input,
                 "contextWindow", m.context_window, "maxTokens",
                 m.max_output_tokens, "cost", cost);
}

std::string EncodeWireUsageJson(const pike::ai::TokenUsage& u) {
  return WriteJson(BuildUsage(u));
}

std::string EncodeWireSessionStatsJson(
    const pike::session::SessionStats& stats,
    const pike::session::ReadModelBase& snap) {
  std::optional<glz::raw_json> ctx_usage;
  if (stats.context_window > 0) {
    glz::raw_json tok{"null"};
    glz::raw_json pct{"null"};
    if (stats.context_tokens.has_value()) {
      tok = glz::raw_json{WriteJson(*stats.context_tokens)};
      pct = glz::raw_json{
          WriteJson((static_cast<double>(*stats.context_tokens) * 100.0) /
                    static_cast<double>(stats.context_window))};
    }
    ctx_usage = glz::raw_json{ObjJson("tokens", tok, "percent", pct,
                                      "contextWindow", stats.context_window)};
  }
  return ObjJson(
      "sessionFile",
      snap.persisted ? OptNonEmpty(snap.session_locator) : std::nullopt,
      "sessionId", snap.session_id, "userMessages", stats.user_messages,
      "assistantMessages", stats.assistant_messages, "toolCalls",
      stats.tool_calls, "toolResults", stats.tool_results, "totalMessages",
      stats.total_messages, "tokens",
      glz::obj{"input", stats.input_tokens, "output", stats.output_tokens,
               "cacheRead", stats.cache_read_tokens, "cacheWrite",
               stats.cache_write_tokens, "total", stats.total_tokens},
      "cost", stats.total_cost_usd, "contextUsage", ctx_usage);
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

  std::vector<w::TreeNodeWire> tree;
  tree.reserve(roots.size());
  for (const std::size_t root_idx : roots) {
    tree.push_back(BuildTreeNode(root_idx, records, children, labels));
  }
  return WriteJson(tree);
}

std::string EncodeWireCompactionResultJson(
    const pike::session::CompactionFinished& fin) {
  const auto usage = fin.usage.has_value()
                         ? std::optional{BuildUsage(*fin.usage)}
                         : std::nullopt;
  const auto details =
      !fin.details_json.empty()
          ? std::optional<glz::raw_json>{RawJsonOrEmptyObject(fin.details_json)}
          : std::nullopt;
  return ObjJson("summary", fin.summary, "firstKeptEntryId",
                 fin.first_kept_record_id, "tokensBefore", fin.tokens_before,
                 "estimatedTokensAfter", fin.estimated_tokens_after, "usage",
                 usage, "details", details);
}

std::string FormatWireQueueMode(std::string_view internal_mode) {
  return internal_mode == "all" ? "all" : "one-at-a-time";
}

}  // namespace pike::cli::detail
