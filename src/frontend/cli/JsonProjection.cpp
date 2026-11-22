#include "pike/cli/JsonProjection.hpp"

#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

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

namespace pike::cli {
namespace {

using JsonObj = glz::generic::object_t;
using JsonArr = glz::generic::array_t;

std::int64_t NowEpochMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string DumpJson(const glz::generic& value) {
  auto dumped = value.dump();
  return dumped.has_value() ? std::move(*dumped) : std::string{"{}"};
}

glz::generic ParseJsonOrObject(std::string_view raw) {
  if (raw.empty()) {
    return JsonObj{};
  }
  glz::generic parsed{};
  if (glz::read_json(parsed, raw)) {
    return JsonObj{};
  }
  return parsed;
}

glz::generic MakeUsageJson(const std::optional<pike::ai::TokenUsage>& usage) {
  JsonObj u;
  JsonObj cost;
  if (usage.has_value()) {
    u["input"] = static_cast<double>(usage->input);
    u["output"] = static_cast<double>(usage->output);
    u["cacheRead"] = static_cast<double>(usage->cache_read);
    u["cacheWrite"] = static_cast<double>(usage->cache_write);
    if (usage->cache_write_1h.has_value()) {
      u["cacheWrite1h"] = static_cast<double>(*usage->cache_write_1h);
    }
    if (usage->reasoning.has_value()) {
      u["reasoning"] = static_cast<double>(*usage->reasoning);
    }
    const std::int64_t total = usage->total_tokens > 0
                                   ? usage->total_tokens
                                   : (usage->input + usage->output +
                                      usage->cache_read + usage->cache_write);
    u["totalTokens"] = static_cast<double>(total);
    if (usage->cost.has_value()) {
      cost["input"] = usage->cost->input;
      cost["output"] = usage->cost->output;
      cost["cacheRead"] = usage->cost->cache_read;
      cost["cacheWrite"] = usage->cost->cache_write;
      cost["total"] = usage->cost->total;
      if (usage->cost->total_from_provider) {
        cost["totalFromProvider"] = true;
      }
    } else {
      cost["input"] = 0.0;
      cost["output"] = 0.0;
      cost["cacheRead"] = 0.0;
      cost["cacheWrite"] = 0.0;
      cost["total"] = 0.0;
    }
  } else {
    u["input"] = 0.0;
    u["output"] = 0.0;
    u["cacheRead"] = 0.0;
    u["cacheWrite"] = 0.0;
    u["totalTokens"] = 0.0;
    cost["input"] = 0.0;
    cost["output"] = 0.0;
    cost["cacheRead"] = 0.0;
    cost["cacheWrite"] = 0.0;
    cost["total"] = 0.0;
  }
  u["cost"] = std::move(cost);
  return u;
}

glz::generic MakeContentBlocksJson(
    const std::vector<pike::ai::ContentBlock>& blocks) {
  JsonArr arr;
  arr.reserve(blocks.size());
  for (const pike::ai::ContentBlock& blk : blocks) {
    std::visit(
        [&arr](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            JsonObj obj;
            obj["type"] = std::string{"text"};
            obj["text"] = item.text;
            if (!item.signature.empty()) {
              obj["textSignature"] = item.signature;
            }
            arr.push_back(std::move(obj));
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            JsonObj obj;
            obj["type"] = std::string{"image"};
            obj["data"] = item.data;
            obj["mimeType"] = item.mime_type;
            arr.push_back(std::move(obj));
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled content block");
          }
        },
        blk);
  }
  return arr;
}

glz::generic MakeUserMessageJson(const pike::session::UserPromptRecord& rec) {
  JsonObj msg;
  msg["role"] = std::string{"user"};
  if (!rec.content_blocks.empty()) {
    msg["content"] = MakeContentBlocksJson(rec.content_blocks);
  } else {
    msg["content"] = rec.text;
  }
  msg["timestamp"] = static_cast<double>(rec.timestamp_ms > 0 ? rec.timestamp_ms
                                                              : NowEpochMs());
  return msg;
}

glz::generic MakeAssistantMessageJson(
    const pike::session::AssistantTurnRecord& rec,
    const pike::session::ReadModelBase& base) {
  JsonObj msg;
  msg["role"] = std::string{"assistant"};
  JsonArr content;
  if (!rec.reasoning.empty() || !rec.reasoning_signature.empty()) {
    JsonObj blk;
    blk["type"] = std::string{"thinking"};
    blk["thinking"] = rec.reasoning;
    if (!rec.reasoning_signature.empty()) {
      blk["thinkingSignature"] = rec.reasoning_signature;
    }
    content.push_back(std::move(blk));
  }
  if (!rec.text.empty() || !rec.text_signature.empty()) {
    JsonObj blk;
    blk["type"] = std::string{"text"};
    blk["text"] = rec.text;
    if (!rec.text_signature.empty()) {
      blk["textSignature"] = rec.text_signature;
    }
    content.push_back(std::move(blk));
  }
  for (const pike::session::ToolCallRecord& tc : rec.tool_calls) {
    JsonObj blk;
    blk["type"] = std::string{"toolCall"};
    blk["id"] = tc.id;
    blk["name"] = tc.name;
    blk["arguments"] = ParseJsonOrObject(tc.arguments);
    if (!tc.thought_signature.empty()) {
      blk["thoughtSignature"] = tc.thought_signature;
    }
    content.push_back(std::move(blk));
  }
  msg["content"] = std::move(content);
  msg["api"] = rec.api.empty() ? std::string{"openai-completions"} : rec.api;
  msg["provider"] =
      !rec.provider.empty()
          ? rec.provider
          : (!base.provider.empty() ? base.provider : std::string{"gateway"});
  msg["model"] = !rec.model.empty() ? rec.model : base.model;
  msg["usage"] = MakeUsageJson(rec.usage);
  msg["stopReason"] =
      rec.stop_reason.empty() ? std::string{"stop"} : rec.stop_reason;
  if (!rec.error_message.empty()) {
    msg["errorMessage"] = rec.error_message;
  }
  msg["timestamp"] = static_cast<double>(rec.timestamp_ms > 0 ? rec.timestamp_ms
                                                              : NowEpochMs());
  return msg;
}

glz::generic MakeToolResultContentJson(
    const pike::session::ToolExecutionRecord& rec) {
  if (!rec.content_blocks.empty()) {
    return MakeContentBlocksJson(rec.content_blocks);
  }
  JsonArr arr;
  JsonObj text;
  text["type"] = std::string{"text"};
  text["text"] = rec.content;
  arr.push_back(std::move(text));
  return arr;
}

glz::generic MakeToolResultMessageJson(
    const pike::session::ToolExecutionRecord& rec) {
  JsonObj msg;
  msg["role"] = std::string{"toolResult"};
  msg["toolCallId"] = rec.tool_call_id;
  msg["toolName"] = rec.tool_name;
  msg["content"] = MakeToolResultContentJson(rec);
  msg["details"] = ParseJsonOrObject(rec.details_json);
  msg["isError"] = !rec.success;
  msg["timestamp"] = static_cast<double>(rec.timestamp_ms > 0 ? rec.timestamp_ms
                                                              : NowEpochMs());
  return msg;
}

glz::generic MakeBashMessageJson(const pike::session::UserBashRecord& rec) {
  JsonObj msg;
  msg["role"] = std::string{"bashExecution"};
  msg["command"] = rec.command;
  msg["output"] = rec.output;
  if (!rec.cancelled && rec.exit_code >= 0) {
    msg["exitCode"] = static_cast<double>(rec.exit_code);
  } else {
    msg["exitCode"] = nullptr;
  }
  msg["cancelled"] = rec.cancelled;
  msg["truncated"] = rec.truncated;
  if (!rec.full_output_path.empty()) {
    msg["fullOutputPath"] = rec.full_output_path;
  }
  if (rec.exclude_from_context) {
    msg["excludeFromContext"] = true;
  }
  msg["timestamp"] = static_cast<double>(rec.timestamp_ms > 0 ? rec.timestamp_ms
                                                              : NowEpochMs());
  return msg;
}

glz::generic MakeBranchSummaryMessageJson(
    const pike::session::BranchSummaryRecord& rec) {
  JsonObj msg;
  msg["role"] = std::string{"branchSummary"};
  msg["summary"] = rec.summary;
  if (rec.source_record_id.empty()) {
    msg["fromId"] = nullptr;
  } else {
    msg["fromId"] = rec.source_record_id;
  }
  msg["timestamp"] = static_cast<double>(NowEpochMs());
  return msg;
}

glz::generic MakeCompactionSummaryMessageJson(
    const pike::session::CompactionBoundaryRecord& rec) {
  JsonObj msg;
  msg["role"] = std::string{"compactionSummary"};
  msg["summary"] = rec.summary;
  msg["tokensBefore"] = static_cast<double>(rec.tokens_before);
  msg["timestamp"] = static_cast<double>(NowEpochMs());
  return msg;
}

glz::generic MakeCustomMessageJson(
    const pike::session::CustomMessageRecord& rec) {
  JsonObj msg;
  msg["role"] = std::string{"custom"};
  msg["customType"] = rec.custom_type;
  if (rec.content_is_array && !rec.content_blocks.empty()) {
    msg["content"] = MakeContentBlocksJson(rec.content_blocks);
  } else {
    msg["content"] = rec.content_text;
  }
  msg["display"] = rec.display;
  if (!rec.details_json.empty()) {
    msg["details"] = ParseJsonOrObject(rec.details_json);
  }
  msg["timestamp"] = static_cast<double>(NowEpochMs());
  return msg;
}

std::optional<glz::generic> RecordToAgentMessageJson(
    const pike::session::ConversationRecord& record,
    const pike::session::ReadModelBase& base) {
  return std::visit(
      [&base](const auto& rec) -> std::optional<glz::generic> {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          return MakeUserMessageJson(rec);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTurnRecord>) {
          return MakeAssistantMessageJson(rec, base);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          return MakeToolResultMessageJson(rec);
        } else if constexpr (std::is_same_v<T, pike::session::UserBashRecord>) {
          return MakeBashMessageJson(rec);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BranchSummaryRecord>) {
          return MakeBranchSummaryMessageJson(rec);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionBoundaryRecord>) {
          return MakeCompactionSummaryMessageJson(rec);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CustomMessageRecord>) {
          return MakeCustomMessageJson(rec);
        } else if constexpr (
            std::is_same_v<T, pike::session::SystemMessageRecord> ||
            std::is_same_v<T, pike::session::ModelChangeRecord> ||
            std::is_same_v<T, pike::session::ThinkingLevelChangeRecord> ||
            std::is_same_v<T, pike::session::UsageRecord> ||
            std::is_same_v<T, pike::session::ContextEditRecord> ||
            std::is_same_v<T, pike::session::LabelRecord> ||
            std::is_same_v<T, pike::session::SessionInfoRecord> ||
            std::is_same_v<T, pike::session::CustomEntryRecord> ||
            std::is_same_v<T, pike::session::UnknownEntryRecord>) {
          return std::nullopt;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

std::vector<const pike::session::ReadRecord*> ActiveLineageRecords(
    const pike::session::ReadModelBase& base) {
  std::unordered_map<std::string_view, const pike::session::ReadRecord*> by_id;
  by_id.reserve(base.records.size());
  for (const pike::session::ReadRecord& rec : base.records) {
    by_id.emplace(rec.id, &rec);
  }
  std::vector<const pike::session::ReadRecord*> out;
  out.reserve(base.lineage.size());
  for (const std::string& id : base.lineage) {
    if (const auto it = by_id.find(id); it != by_id.end()) {
      out.push_back(it->second);
    }
  }
  return out;
}

std::string_view TrimAscii(std::string_view s) {
  const std::size_t begin = s.find_first_not_of(" \t\r\n\v\f");
  if (begin == std::string_view::npos) {
    return {};
  }
  const std::size_t end = s.find_last_not_of(" \t\r\n\v\f");
  return s.substr(begin, end - begin + 1);
}

glz::generic MakeModelInfoJsonObj(const pike::ai::ModelInfo& info,
                                  std::string_view fallback_provider) {
  JsonObj obj;
  obj["id"] = info.id;
  obj["name"] = info.name.empty() ? info.id : info.name;
  obj["api"] = std::string{"openai-completions"};
  obj["provider"] =
      !info.provider.empty() ? info.provider : std::string{fallback_provider};
  obj["reasoning"] = info.SupportsReasoning();
  JsonArr inputs;
  for (const pike::ai::InputModality mod : info.input_modalities) {
    inputs.push_back(std::string{pike::ai::InputModalityName(mod)});
  }
  if (inputs.empty()) {
    inputs.push_back(std::string{"text"});
  }
  obj["input"] = std::move(inputs);
  JsonObj cost;
  if (info.pricing.has_value()) {
    cost["input"] = info.pricing->input_per_million;
    cost["output"] = info.pricing->output_per_million;
    cost["cacheRead"] = info.pricing->cache_read_per_million;
    cost["cacheWrite"] = info.pricing->cache_write_per_million;
  } else {
    cost["input"] = 0.0;
    cost["output"] = 0.0;
    cost["cacheRead"] = 0.0;
    cost["cacheWrite"] = 0.0;
  }
  obj["cost"] = std::move(cost);
  obj["contextWindow"] = static_cast<double>(info.context_window);
  obj["maxTokens"] = static_cast<double>(info.max_output_tokens);
  return obj;
}

}  // namespace

std::string SerializeSessionHeaderJson(
    const pike::session::ReadModelBase& base) {
  JsonObj header;
  header["type"] = std::string{"session"};
  header["version"] = 3.0;
  header["id"] = base.session_id;
  header["timestamp"] = base.session_timestamp;
  header["cwd"] = base.cwd;
  if (!base.parent_session.empty()) {
    header["parentSession"] = base.parent_session;
  }
  return DumpJson(header);
}

std::string SerializeModelInfoJson(const pike::ai::ModelInfo& info,
                                   std::string_view fallback_provider) {
  return DumpJson(MakeModelInfoJsonObj(info, fallback_provider));
}

std::string SerializeBranchMessagesJson(
    const pike::session::ReadModelBase& base) {
  JsonArr messages;
  for (const pike::session::ReadRecord* rec : ActiveLineageRecords(base)) {
    if (auto msg = RecordToAgentMessageJson(rec->record, base);
        msg.has_value()) {
      messages.push_back(std::move(*msg));
    }
  }
  return DumpJson(messages);
}

std::optional<std::string> ExtractLastAssistantText(
    const pike::session::ReadModelBase& base) {
  const auto records = ActiveLineageRecords(base);
  for (auto it = records.rbegin(); it != records.rend(); ++it) {
    const auto* assistant =
        std::get_if<pike::session::AssistantTurnRecord>(&(*it)->record);
    if (assistant == nullptr) {
      continue;
    }
    const std::string_view trimmed = TrimAscii(assistant->text);
    // Match pi's getLastAssistantText(): skip messages without text from a turn
    // that did not end normally (aborted, error, or tool-call-only turns).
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

namespace {

struct SessionStatsCounters {
  std::int64_t user_messages = 0;
  std::int64_t assistant_messages = 0;
  std::int64_t tool_calls = 0;
  std::int64_t tool_results = 0;
  std::int64_t total_messages = 0;
  std::int64_t input_tokens = 0;
  std::int64_t output_tokens = 0;
  std::int64_t cache_read = 0;
  std::int64_t cache_write = 0;
  double total_cost = 0.0;

  void AddUsage(const pike::ai::TokenUsage& u) {
    input_tokens += u.input;
    output_tokens += u.output;
    cache_read += u.cache_read;
    cache_write += u.cache_write;
    if (u.cost.has_value()) {
      total_cost += u.cost->total;
    }
  }
};

void AccumulateRecordStats(const pike::session::ConversationRecord& record,
                           SessionStatsCounters& c) {
  std::visit(
      [&c](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          ++c.user_messages;
          ++c.total_messages;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTurnRecord>) {
          ++c.assistant_messages;
          ++c.total_messages;
          c.tool_calls += static_cast<std::int64_t>(rec.tool_calls.size());
          if (rec.usage.has_value()) {
            c.AddUsage(*rec.usage);
          }
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          ++c.tool_results;
          ++c.total_messages;
        } else if constexpr (std::is_same_v<T, pike::session::UserBashRecord> ||
                             std::is_same_v<
                                 T, pike::session::SystemMessageRecord> ||
                             std::is_same_v<
                                 T, pike::session::CustomMessageRecord>) {
          ++c.total_messages;
        } else if constexpr (std::is_same_v<T, pike::session::UsageRecord>) {
          c.AddUsage(rec.usage);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BranchSummaryRecord> ||
                             std::is_same_v<
                                 T, pike::session::CompactionBoundaryRecord>) {
          if (rec.usage.has_value()) {
            c.AddUsage(*rec.usage);
          }
        } else if constexpr (
            std::is_same_v<T, pike::session::ModelChangeRecord> ||
            std::is_same_v<T, pike::session::ThinkingLevelChangeRecord> ||
            std::is_same_v<T, pike::session::ContextEditRecord> ||
            std::is_same_v<T, pike::session::LabelRecord> ||
            std::is_same_v<T, pike::session::SessionInfoRecord> ||
            std::is_same_v<T, pike::session::CustomEntryRecord> ||
            std::is_same_v<T, pike::session::UnknownEntryRecord>) {
          // Non-message bookkeeping.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

std::optional<std::int64_t> FindLastActiveContextTokens(
    const pike::session::ReadModelBase& base) {
  const auto lineage = ActiveLineageRecords(base);
  for (auto it = lineage.rbegin(); it != lineage.rend(); ++it) {
    if (std::holds_alternative<pike::session::CompactionBoundaryRecord>(
            (*it)->record)) {
      break;
    }
    if (const auto* asst =
            std::get_if<pike::session::AssistantTurnRecord>(&(*it)->record);
        asst != nullptr && asst->usage.has_value()) {
      const auto& u = *asst->usage;
      return u.total_tokens > 0
                 ? u.total_tokens
                 : (u.input + u.output + u.cache_read + u.cache_write);
    }
  }
  return std::nullopt;
}

}  // namespace

std::string SerializeSessionStatsJson(
    const pike::session::ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& model_info) {
  SessionStatsCounters c;
  for (const pike::session::ReadRecord& entry : base.records) {
    AccumulateRecordStats(entry.record, c);
  }

  JsonObj stats;
  if (!base.session_file.empty()) {
    stats["sessionFile"] = base.session_file;
  }
  stats["sessionId"] = base.session_id;
  stats["userMessages"] = static_cast<double>(c.user_messages);
  stats["assistantMessages"] = static_cast<double>(c.assistant_messages);
  stats["toolCalls"] = static_cast<double>(c.tool_calls);
  stats["toolResults"] = static_cast<double>(c.tool_results);
  stats["totalMessages"] = static_cast<double>(c.total_messages);
  JsonObj tokens;
  tokens["input"] = static_cast<double>(c.input_tokens);
  tokens["output"] = static_cast<double>(c.output_tokens);
  tokens["cacheRead"] = static_cast<double>(c.cache_read);
  tokens["cacheWrite"] = static_cast<double>(c.cache_write);
  tokens["total"] = static_cast<double>(c.input_tokens + c.output_tokens +
                                        c.cache_read + c.cache_write);
  stats["tokens"] = std::move(tokens);
  stats["cost"] = c.total_cost;

  if (model_info.has_value() && model_info->context_window > 0) {
    JsonObj ctx;
    ctx["contextWindow"] = static_cast<double>(model_info->context_window);
    if (const auto last_tokens = FindLastActiveContextTokens(base);
        last_tokens.has_value()) {
      ctx["tokens"] = static_cast<double>(*last_tokens);
      ctx["percent"] = (static_cast<double>(*last_tokens) /
                        static_cast<double>(model_info->context_window)) *
                       100.0;
    } else {
      ctx["tokens"] = nullptr;
      ctx["percent"] = nullptr;
    }
    stats["contextUsage"] = std::move(ctx);
  }

  return DumpJson(stats);
}

std::string SerializeForkMessagesJson(
    const pike::session::ReadModelBase& base) {
  JsonArr messages;
  for (const pike::session::ReadRecord* rec : ActiveLineageRecords(base)) {
    if (const auto* user =
            std::get_if<pike::session::UserPromptRecord>(&rec->record)) {
      JsonObj item;
      item["entryId"] = rec->id;
      item["text"] = user->text;
      messages.push_back(std::move(item));
    }
  }
  return DumpJson(messages);
}

std::string SerializeCommandsJson(const pike::session::ReadModelBase& base) {
  JsonArr commands;
  for (const pike::session::ReadPromptTemplate& pt :
       base.resources.prompt_templates) {
    JsonObj cmd;
    cmd["name"] = pt.name;
    if (!pt.description.empty()) {
      cmd["description"] = pt.description;
    }
    cmd["source"] = std::string{"prompt"};
    JsonObj src;
    src["path"] = pt.file_path;
    src["source"] = std::string{"local"};
    src["scope"] = std::string{"user"};
    src["origin"] = std::string{"top-level"};
    cmd["sourceInfo"] = std::move(src);
    commands.push_back(std::move(cmd));
  }
  if (base.resources.enable_skill_commands) {
    for (const pike::session::ReadSkill& skill : base.resources.skills) {
      JsonObj cmd;
      cmd["name"] = "skill:" + skill.name;
      if (!skill.description.empty()) {
        cmd["description"] = skill.description;
      }
      cmd["source"] = std::string{"skill"};
      JsonObj src;
      src["path"] = skill.file_path;
      src["source"] = std::string{"local"};
      src["scope"] = std::string{"user"};
      src["origin"] = std::string{"top-level"};
      cmd["sourceInfo"] = std::move(src);
      commands.push_back(std::move(cmd));
    }
  }
  return DumpJson(commands);
}

std::string SerializeBashResultJson(
    const pike::session::UserBashRecord& record) {
  JsonObj obj;
  obj["output"] = record.output;
  if (!record.cancelled && record.exit_code >= 0) {
    obj["exitCode"] = static_cast<double>(record.exit_code);
  } else {
    obj["exitCode"] = nullptr;
  }
  obj["cancelled"] = record.cancelled;
  obj["truncated"] = record.truncated;
  if (!record.full_output_path.empty()) {
    obj["fullOutputPath"] = record.full_output_path;
  }
  return DumpJson(obj);
}

std::string SerializeCompactionResultJson(
    const pike::session::CompactionFinished& finished) {
  JsonObj obj;
  obj["summary"] = finished.summary;
  obj["firstKeptEntryId"] = finished.first_kept_record_id;
  obj["tokensBefore"] = static_cast<double>(finished.tokens_before);
  if (finished.usage.has_value()) {
    obj["usage"] = MakeUsageJson(finished.usage);
  }
  return DumpJson(obj);
}

struct JsonEventProjector::Impl {
  enum class OpenBlock : std::uint8_t {
    kNone = 0,
    kThinking,
    kText,
  };

  struct TrackedTool {
    std::string tool_name{};
    std::string args_json{};
  };

  pike::session::ReadModelBase base{};
  bool run_active{false};
  bool turn_open{false};
  bool assistant_started{false};
  OpenBlock open_block{OpenBlock::kNone};
  int content_index{-1};
  std::string current_thinking{};
  std::string current_text{};

  std::optional<glz::generic> pending_assistant{};
  std::size_t expected_tool_calls{0};
  JsonArr pending_tool_results{};
  JsonArr run_messages{};
  std::unordered_map<std::string, TrackedTool> active_tools{};

  bool in_retry{false};
  std::uint32_t retry_attempt{0};

  void Emit(std::vector<std::string>& out, const glz::generic& obj) {
    out.push_back(DumpJson(obj));
  }

  void EnsureTurnOpen(std::vector<std::string>& out) {
    if (!turn_open) {
      turn_open = true;
      JsonObj ev;
      ev["type"] = std::string{"turn_start"};
      Emit(out, ev);
    }
  }

  void EnsureAssistantStarted(std::vector<std::string>& out) {
    EnsureTurnOpen(out);
    if (assistant_started) {
      return;
    }
    assistant_started = true;
    open_block = OpenBlock::kNone;
    content_index = -1;
    current_thinking.clear();
    current_text.clear();

    JsonObj msg;
    msg["role"] = std::string{"assistant"};
    msg["content"] = JsonArr{};
    msg["api"] = std::string{"openai-completions"};
    msg["provider"] =
        base.provider.empty() ? std::string{"gateway"} : base.provider;
    msg["model"] = base.model;
    msg["usage"] = MakeUsageJson(std::nullopt);
    msg["stopReason"] = std::string{"stop"};
    msg["timestamp"] = static_cast<double>(NowEpochMs());

    JsonObj ev;
    ev["type"] = std::string{"message_start"};
    ev["message"] = std::move(msg);
    Emit(out, ev);
  }

  void EmitMessageUpdate(
      std::vector<std::string>& out, glz::generic assistant_event,
      const std::optional<pike::ai::TokenUsage>& usage = std::nullopt) {
    JsonObj ev;
    ev["type"] = std::string{"message_update"};
    ev["usage"] = MakeUsageJson(usage);
    ev["assistantMessageEvent"] = std::move(assistant_event);
    Emit(out, ev);
  }

  void CloseOpenBlock(
      std::vector<std::string>& out,
      const std::optional<pike::ai::TokenUsage>& usage = std::nullopt) {
    if (open_block == OpenBlock::kThinking) {
      JsonObj ae;
      ae["type"] = std::string{"thinking_end"};
      ae["contentIndex"] = static_cast<double>(content_index);
      ae["content"] = current_thinking;
      EmitMessageUpdate(out, std::move(ae), usage);
      current_thinking.clear();
      open_block = OpenBlock::kNone;
    } else if (open_block == OpenBlock::kText) {
      JsonObj ae;
      ae["type"] = std::string{"text_end"};
      ae["contentIndex"] = static_cast<double>(content_index);
      ae["content"] = current_text;
      EmitMessageUpdate(out, std::move(ae), usage);
      current_text.clear();
      open_block = OpenBlock::kNone;
    }
  }

  void EmitTurnEnd(std::vector<std::string>& out, glz::generic message,
                   JsonArr tool_results) {
    JsonObj ev;
    ev["type"] = std::string{"turn_end"};
    ev["message"] = std::move(message);
    ev["toolResults"] = std::move(tool_results);
    Emit(out, ev);
    turn_open = false;
    pending_assistant.reset();
    expected_tool_calls = 0;
    pending_tool_results.clear();
  }

  void HandleRecordAppended(const pike::session::RecordAppended& payload,
                            std::vector<std::string>& out) {
    if (const auto* user =
            std::get_if<pike::session::UserPromptRecord>(&payload.record)) {
      if (run_active) {
        EnsureTurnOpen(out);
      }
      glz::generic msg = MakeUserMessageJson(*user);
      if (run_active) {
        run_messages.push_back(msg);
      }
      JsonObj start;
      start["type"] = std::string{"message_start"};
      start["message"] = msg;
      Emit(out, start);
      JsonObj end;
      end["type"] = std::string{"message_end"};
      end["message"] = std::move(msg);
      Emit(out, end);
      return;
    }

    if (const auto* assistant =
            std::get_if<pike::session::AssistantTurnRecord>(&payload.record)) {
      if (in_retry && assistant->stop_reason != "error" &&
          assistant->stop_reason != "aborted") {
        JsonObj re;
        re["type"] = std::string{"auto_retry_end"};
        re["success"] = true;
        re["attempt"] = static_cast<double>(retry_attempt);
        Emit(out, re);
        in_retry = false;
      }

      EnsureAssistantStarted(out);
      CloseOpenBlock(out, assistant->usage);

      for (const pike::session::ToolCallRecord& tc : assistant->tool_calls) {
        ++content_index;
        JsonObj start_ae;
        start_ae["type"] = std::string{"toolcall_start"};
        start_ae["contentIndex"] = static_cast<double>(content_index);
        start_ae["id"] = tc.id;
        start_ae["toolName"] = tc.name;
        EmitMessageUpdate(out, std::move(start_ae), assistant->usage);

        JsonObj tc_obj;
        tc_obj["type"] = std::string{"toolCall"};
        tc_obj["id"] = tc.id;
        tc_obj["name"] = tc.name;
        tc_obj["arguments"] = ParseJsonOrObject(tc.arguments);

        JsonObj end_ae;
        end_ae["type"] = std::string{"toolcall_end"};
        end_ae["contentIndex"] = static_cast<double>(content_index);
        end_ae["toolCall"] = std::move(tc_obj);
        EmitMessageUpdate(out, std::move(end_ae), assistant->usage);
      }

      glz::generic msg = MakeAssistantMessageJson(*assistant, base);
      if (run_active) {
        run_messages.push_back(msg);
      }
      JsonObj end_ev;
      end_ev["type"] = std::string{"message_end"};
      end_ev["message"] = msg;
      Emit(out, end_ev);

      assistant_started = false;
      open_block = OpenBlock::kNone;
      content_index = -1;
      current_thinking.clear();
      current_text.clear();

      if (assistant->tool_calls.empty()) {
        EmitTurnEnd(out, std::move(msg), JsonArr{});
      } else {
        pending_assistant = std::move(msg);
        expected_tool_calls = assistant->tool_calls.size();
        pending_tool_results.clear();
      }
      return;
    }

    if (const auto* bash =
            std::get_if<pike::session::UserBashRecord>(&payload.record)) {
      glz::generic msg = MakeBashMessageJson(*bash);
      JsonObj start;
      start["type"] = std::string{"message_start"};
      start["message"] = msg;
      Emit(out, start);
      JsonObj end;
      end["type"] = std::string{"message_end"};
      end["message"] = std::move(msg);
      Emit(out, end);
      return;
    }

    if (const auto* info =
            std::get_if<pike::session::SessionInfoRecord>(&payload.record)) {
      JsonObj ev;
      ev["type"] = std::string{"session_info_changed"};
      if (info->name.has_value() && !info->name->empty()) {
        ev["name"] = *info->name;
      } else {
        ev["name"] = nullptr;
      }
      Emit(out, ev);
      return;
    }

    if (const auto* tc = std::get_if<pike::session::ThinkingLevelChangeRecord>(
            &payload.record)) {
      JsonObj ev;
      ev["type"] = std::string{"thinking_level_changed"};
      ev["level"] = tc->thinking_level;
      Emit(out, ev);
      return;
    }

    if (const auto* bs =
            std::get_if<pike::session::BranchSummaryRecord>(&payload.record)) {
      glz::generic msg = MakeBranchSummaryMessageJson(*bs);
      JsonObj start;
      start["type"] = std::string{"message_start"};
      start["message"] = msg;
      Emit(out, start);
      JsonObj end;
      end["type"] = std::string{"message_end"};
      end["message"] = std::move(msg);
      Emit(out, end);
      return;
    }

    if (const auto* cm =
            std::get_if<pike::session::CustomMessageRecord>(&payload.record)) {
      glz::generic msg = MakeCustomMessageJson(*cm);
      JsonObj start;
      start["type"] = std::string{"message_start"};
      start["message"] = msg;
      Emit(out, start);
      JsonObj end;
      end["type"] = std::string{"message_end"};
      end["message"] = std::move(msg);
      Emit(out, end);
    }
  }

  void HandlePromptAdmitted(std::vector<std::string>& out) {
    run_active = true;
    turn_open = false;
    assistant_started = false;
    open_block = OpenBlock::kNone;
    content_index = -1;
    current_thinking.clear();
    current_text.clear();
    pending_assistant.reset();
    expected_tool_calls = 0;
    pending_tool_results.clear();
    run_messages.clear();
    active_tools.clear();
    in_retry = false;
    retry_attempt = 0;

    JsonObj ev;
    ev["type"] = std::string{"agent_start"};
    Emit(out, ev);
  }

  void HandleQueuedPromptsChanged(
      const pike::session::QueuedPromptsChanged& payload,
      std::vector<std::string>& out) {
    JsonArr steering;
    JsonArr follow_up;
    for (const pike::session::QueuedPrompt& qp : payload.prompts) {
      if (qp.delivery == pike::session::PromptDelivery::kSteer) {
        steering.push_back(qp.text);
      } else {
        follow_up.push_back(qp.text);
      }
    }
    JsonObj ev;
    ev["type"] = std::string{"queue_update"};
    ev["steering"] = std::move(steering);
    ev["followUp"] = std::move(follow_up);
    Emit(out, ev);
  }

  void HandleReasoningDelta(
      const pike::session::AssistantReasoningDelta& payload,
      std::vector<std::string>& out) {
    EnsureAssistantStarted(out);
    if (open_block != OpenBlock::kThinking) {
      CloseOpenBlock(out);
      open_block = OpenBlock::kThinking;
      ++content_index;
      JsonObj start_ae;
      start_ae["type"] = std::string{"thinking_start"};
      start_ae["contentIndex"] = static_cast<double>(content_index);
      EmitMessageUpdate(out, std::move(start_ae));
    }
    current_thinking += payload.text;
    JsonObj delta_ae;
    delta_ae["type"] = std::string{"thinking_delta"};
    delta_ae["contentIndex"] = static_cast<double>(content_index);
    delta_ae["delta"] = payload.text;
    EmitMessageUpdate(out, std::move(delta_ae));
  }

  void HandleTextDelta(const pike::session::AssistantTextDelta& payload,
                       std::vector<std::string>& out) {
    EnsureAssistantStarted(out);
    if (open_block != OpenBlock::kText) {
      CloseOpenBlock(out);
      open_block = OpenBlock::kText;
      ++content_index;
      JsonObj start_ae;
      start_ae["type"] = std::string{"text_start"};
      start_ae["contentIndex"] = static_cast<double>(content_index);
      EmitMessageUpdate(out, std::move(start_ae));
    }
    current_text += payload.text;
    JsonObj delta_ae;
    delta_ae["type"] = std::string{"text_delta"};
    delta_ae["contentIndex"] = static_cast<double>(content_index);
    delta_ae["delta"] = payload.text;
    EmitMessageUpdate(out, std::move(delta_ae));
  }

  void HandleToolStarted(const pike::session::ToolStarted& payload,
                         std::vector<std::string>& out) {
    active_tools[payload.tool.tool_call_id] = TrackedTool{
        .tool_name = payload.tool.tool_name,
        .args_json = payload.tool.arguments_json,
    };
    JsonObj ev;
    ev["type"] = std::string{"tool_execution_start"};
    ev["toolCallId"] = payload.tool.tool_call_id;
    ev["toolName"] = payload.tool.tool_name;
    ev["args"] = ParseJsonOrObject(payload.tool.arguments_json);
    Emit(out, ev);
  }

  void HandleToolOutputDelta(const pike::session::ToolOutputDelta& payload,
                             std::vector<std::string>& out) {
    const auto it = active_tools.find(payload.tool_call_id);
    JsonObj partial;
    JsonArr content;
    JsonObj text;
    text["type"] = std::string{"text"};
    text["text"] = payload.text;
    content.push_back(std::move(text));
    partial["content"] = std::move(content);
    partial["details"] = JsonObj{};

    JsonObj ev;
    ev["type"] = std::string{"tool_execution_update"};
    ev["toolCallId"] = payload.tool_call_id;
    ev["toolName"] =
        it != active_tools.end() ? it->second.tool_name : std::string{};
    ev["args"] = it != active_tools.end()
                     ? ParseJsonOrObject(it->second.args_json)
                     : glz::generic(JsonObj{});
    ev["partialResult"] = std::move(partial);
    Emit(out, ev);
  }

  void HandleToolCompleted(const pike::session::ToolCompleted& payload,
                           std::vector<std::string>& out) {
    active_tools.erase(payload.tool_call_id);
    const auto* tool =
        std::get_if<pike::session::ToolExecutionRecord>(&payload.record);
    if (tool == nullptr) {
      return;
    }
    JsonObj result_obj;
    result_obj["content"] = MakeToolResultContentJson(*tool);
    result_obj["details"] = ParseJsonOrObject(tool->details_json);

    JsonObj end_ev;
    end_ev["type"] = std::string{"tool_execution_end"};
    end_ev["toolCallId"] = tool->tool_call_id;
    end_ev["toolName"] = tool->tool_name;
    end_ev["result"] = std::move(result_obj);
    end_ev["isError"] = !tool->success;
    Emit(out, end_ev);

    glz::generic tr_msg = MakeToolResultMessageJson(*tool);
    if (run_active) {
      run_messages.push_back(tr_msg);
    }
    JsonObj msg_start;
    msg_start["type"] = std::string{"message_start"};
    msg_start["message"] = tr_msg;
    Emit(out, msg_start);
    JsonObj msg_end;
    msg_end["type"] = std::string{"message_end"};
    msg_end["message"] = tr_msg;
    Emit(out, msg_end);

    if (pending_assistant.has_value()) {
      pending_tool_results.push_back(std::move(tr_msg));
      if (pending_tool_results.size() >= expected_tool_calls) {
        EmitTurnEnd(out, std::move(*pending_assistant),
                    std::move(pending_tool_results));
      }
    }
  }

  void HandleRecoveryRetryScheduled(
      const pike::session::RecoveryRetryScheduled& payload,
      std::vector<std::string>& out) {
    in_retry = true;
    retry_attempt = payload.attempt;
    JsonObj ev;
    ev["type"] = std::string{"auto_retry_start"};
    ev["attempt"] = static_cast<double>(payload.attempt);
    ev["maxAttempts"] = static_cast<double>(payload.budget);
    ev["delayMs"] = static_cast<double>(payload.delay_ms);
    ev["errorMessage"] = payload.error_code;
    Emit(out, ev);
  }

  void HandleCompactionStarted(const pike::session::CompactionStarted& payload,
                               std::vector<std::string>& out) {
    JsonObj ev;
    ev["type"] = std::string{"compaction_start"};
    ev["reason"] =
        payload.reason.empty() ? std::string{"overflow"} : payload.reason;
    Emit(out, ev);
  }

  void HandleCompactionFinished(
      const pike::session::CompactionFinished& payload,
      std::vector<std::string>& out) {
    JsonObj ev;
    ev["type"] = std::string{"compaction_end"};
    ev["reason"] =
        payload.reason.empty() ? std::string{"manual"} : payload.reason;
    if (payload.success) {
      JsonObj res;
      res["summary"] = payload.summary;
      res["firstKeptEntryId"] = payload.first_kept_record_id;
      res["tokensBefore"] = static_cast<double>(payload.tokens_before);
      if (payload.usage.has_value()) {
        res["usage"] = MakeUsageJson(payload.usage);
      }
      ev["result"] = std::move(res);
    } else {
      ev["result"] = nullptr;
    }
    ev["aborted"] = payload.aborted;
    ev["willRetry"] = payload.will_retry;
    if (!payload.error_message.empty()) {
      ev["errorMessage"] = payload.error_message;
    }
    Emit(out, ev);
  }

  void HandleSettingsChanged(
      const pike::session::SessionSettingsChanged& payload,
      std::vector<std::string>& out) {
    if (payload.thinking_level.has_value()) {
      JsonObj ev;
      ev["type"] = std::string{"thinking_level_changed"};
      ev["level"] = *payload.thinking_level;
      Emit(out, ev);
    }
  }

  void HandleRunFinished(const pike::session::RunFinished& payload,
                         std::vector<std::string>& out) {
    if (in_retry) {
      JsonObj re;
      re["type"] = std::string{"auto_retry_end"};
      re["success"] = payload.outcome == pike::session::RunOutcome::kCompleted;
      re["attempt"] = static_cast<double>(retry_attempt);
      if (payload.outcome != pike::session::RunOutcome::kCompleted &&
          !payload.error_message.empty()) {
        re["finalError"] = payload.error_message;
      }
      Emit(out, re);
      in_retry = false;
    }
    if (turn_open && pending_assistant.has_value()) {
      EmitTurnEnd(out, std::move(*pending_assistant),
                  std::move(pending_tool_results));
    }
    JsonObj end_ev;
    end_ev["type"] = std::string{"agent_end"};
    end_ev["messages"] = std::move(run_messages);
    end_ev["willRetry"] = false;
    Emit(out, end_ev);

    JsonObj settled_ev;
    settled_ev["type"] = std::string{"agent_settled"};
    settled_ev["aborted"] =
        payload.outcome == pike::session::RunOutcome::kAborted;
    Emit(out, settled_ev);

    run_active = false;
    turn_open = false;
    assistant_started = false;
    open_block = OpenBlock::kNone;
    content_index = -1;
    active_tools.clear();
  }

  std::vector<std::string> OnEvent(const pike::session::ReadModelEvent& event) {
    std::vector<std::string> out;
    if (const auto* snap = std::get_if<pike::session::ReadModelBase>(&event)) {
      base = *snap;
      return out;
    }

    const auto& patch = std::get<pike::session::ReadModelPatch>(event);
    pike::session::ApplyReadModelPatchInPlace(base, patch);

    std::visit(
        [&](const auto& payload) {
          using T = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
            HandlePromptAdmitted(out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::QueuedPromptsChanged>) {
            HandleQueuedPromptsChanged(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::AssistantReasoningDelta>) {
            HandleReasoningDelta(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::AssistantTextDelta>) {
            HandleTextDelta(payload, out);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::RecordAppended>) {
            HandleRecordAppended(payload, out);
          } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
            HandleToolStarted(payload, out);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::ToolOutputDelta>) {
            HandleToolOutputDelta(payload, out);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::ToolCompleted>) {
            HandleToolCompleted(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::RecoveryRetryScheduled>) {
            HandleRecoveryRetryScheduled(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::CompactionStarted>) {
            HandleCompactionStarted(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::CompactionFinished>) {
            HandleCompactionFinished(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::SessionSettingsChanged>) {
            HandleSettingsChanged(payload, out);
          } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
            HandleRunFinished(payload, out);
          } else if constexpr (
              std::is_same_v<T, pike::session::ToolPhaseChanged> ||
              std::is_same_v<T, pike::session::BranchSwitched> ||
              std::is_same_v<T, pike::session::InterruptRequested> ||
              std::is_same_v<T, pike::session::RecoveryRetryCountdown> ||
              std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
              std::is_same_v<T, pike::session::SessionReplaced> ||
              std::is_same_v<T, pike::session::SessionExported> ||
              std::is_same_v<T, pike::session::ResourcesReloaded> ||
              std::is_same_v<T, pike::session::McpStateUpdated> ||
              std::is_same_v<T, pike::session::SessionClosed>) {
            // ReadModel state updated; no pi wire event emitted.
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled read model patch");
          }
        },
        patch.payload);

    return out;
  }
};

JsonEventProjector::JsonEventProjector() : impl_(std::make_unique<Impl>()) {}
JsonEventProjector::~JsonEventProjector() = default;
JsonEventProjector::JsonEventProjector(JsonEventProjector&&) noexcept = default;
JsonEventProjector& JsonEventProjector::operator=(
    JsonEventProjector&&) noexcept = default;

std::vector<std::string> JsonEventProjector::OnEvent(
    const pike::session::ReadModelEvent& event) {
  return impl_->OnEvent(event);
}

const pike::session::ReadModelBase& JsonEventProjector::State() const noexcept {
  return impl_->base;
}

}  // namespace pike::cli
