#include "JournalCodec.hpp"

#include "GeneratedId.hpp"
#include "JournalInternal.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session::detail {
namespace {

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

// ---- Low-level JSON builders ---------------------------------------------

void AppendJsonNumber(std::string& out, double value) {
  if (!std::isfinite(value)) {
    out += "0";
    return;
  }
  std::string encoded;
  if (!glz::write_json(value, encoded)) {
    out += encoded;
  } else {
    out += "0";
  }
}

void AppendJsonRawOrNull(std::string& out, std::string_view raw_json,
                         std::string_view fallback = "null") {
  if (raw_json.empty()) {
    out += fallback;
    return;
  }
  glz::generic parsed{};
  if (glz::read<kReadOpts>(parsed, raw_json)) {
    out += fallback;
    return;
  }
  auto dumped = parsed.dump();
  if (!dumped) {
    out += fallback;
    return;
  }
  out += *dumped;
}

void AppendJsonRawObjectOrEmpty(std::string& out, std::string_view raw_json) {
  if (raw_json.empty()) {
    out += "{}";
    return;
  }
  glz::generic parsed{};
  if (glz::read<kReadOpts>(parsed, raw_json) || !parsed.is_object()) {
    out += "{}";
    return;
  }
  auto dumped = parsed.dump();
  if (!dumped) {
    out += "{}";
    return;
  }
  out += *dumped;
}

// ---- Usage / ContentBlock / SystemMessage JSON encoders ------------------

void AppendUsageJson(std::string& out, const pike::ai::TokenUsage& usage) {
  out += "{\"input\":";
  out += std::to_string(usage.input);
  out += ",\"output\":";
  out += std::to_string(usage.output);
  out += ",\"cacheRead\":";
  out += std::to_string(usage.cache_read);
  out += ",\"cacheWrite\":";
  out += std::to_string(usage.cache_write);
  if (usage.cache_write_1h.has_value()) {
    out += ",\"cacheWrite1h\":";
    out += std::to_string(*usage.cache_write_1h);
  }
  if (usage.reasoning.has_value()) {
    out += ",\"reasoning\":";
    out += std::to_string(*usage.reasoning);
  }
  out += ",\"totalTokens\":";
  out += std::to_string(usage.total_tokens);
  out += ",\"cost\":{\"input\":";
  if (usage.cost.has_value()) {
    AppendJsonNumber(out, usage.cost->input);
    out += ",\"output\":";
    AppendJsonNumber(out, usage.cost->output);
    out += ",\"cacheRead\":";
    AppendJsonNumber(out, usage.cost->cache_read);
    out += ",\"cacheWrite\":";
    AppendJsonNumber(out, usage.cost->cache_write);
    out += ",\"total\":";
    AppendJsonNumber(out, usage.cost->total);
    if (usage.cost->total_from_provider) {
      out += ",\"totalFromProvider\":true";
    }
  } else {
    out += "0,\"output\":0,\"cacheRead\":0,\"cacheWrite\":0,\"total\":0";
  }
  out += "}}";
}

void AppendContentBlocksJson(
    std::string& out, const std::vector<pike::ai::ContentBlock>& blocks) {
  out.push_back('[');
  for (std::size_t i = 0; i < blocks.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    std::visit(
        [&out](const auto& block) {
          using T = std::decay_t<decltype(block)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            out += "{\"type\":\"text\",\"text\":";
            AppendJsonString(out, block.text);
            if (!block.signature.empty()) {
              out += ",\"textSignature\":";
              AppendJsonString(out, block.signature);
            }
            out.push_back('}');
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            out += "{\"type\":\"image\",\"data\":";
            AppendJsonString(out, block.data);
            out += ",\"mimeType\":";
            AppendJsonString(out, block.mime_type);
            out.push_back('}');
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled content block");
          }
        },
        blocks[i]);
  }
  out.push_back(']');
}

void AppendSystemMessageObjectJson(std::string& out,
                                   const SystemMessageRecord& sys) {
  out += "{\"role\":\"system\",\"content\":";
  AppendJsonString(out, sys.content);
  if (!sys.sections.empty()) {
    out += ",\"sections\":{";
    for (std::size_t i = 0; i < sys.sections.size(); ++i) {
      if (i > 0) {
        out.push_back(',');
      }
      AppendJsonString(out, sys.sections[i].name);
      out.push_back(':');
      if (const auto& val = sys.sections[i].value; val.has_value()) {
        AppendJsonString(out, *val);
      } else {
        out += "null";
      }
    }
    out.push_back('}');
  }
  if (!sys.tools_added.empty()) {
    out += ",\"toolsAdded\":[";
    for (std::size_t i = 0; i < sys.tools_added.size(); ++i) {
      if (i > 0) {
        out.push_back(',');
      }
      out += "{\"name\":";
      AppendJsonString(out, sys.tools_added[i].name);
      out += ",\"description\":";
      AppendJsonString(out, sys.tools_added[i].description);
      out += ",\"parameters\":";
      AppendJsonRawObjectOrEmpty(out, sys.tools_added[i].parameters_json);
      out.push_back('}');
    }
    out.push_back(']');
  }
  if (!sys.tools_removed.empty()) {
    out += ",\"toolsRemoved\":[";
    for (std::size_t i = 0; i < sys.tools_removed.size(); ++i) {
      if (i > 0) {
        out.push_back(',');
      }
      out += "{\"name\":";
      AppendJsonString(out, sys.tools_removed[i]);
      out.push_back('}');
    }
    out.push_back(']');
  }
  out += ",\"timestamp\":";
  out += std::to_string(sys.timestamp_ms);
  out.push_back('}');
}

// ---- Entry body serializers ----------------------------------------------

void AppendEntryEnvelope(std::string& out, std::string_view type,
                         std::string_view id, std::string_view parent_id,
                         std::string_view timestamp) {
  out += "{\"type\":";
  AppendJsonString(out, type);
  out += ",\"id\":";
  AppendJsonString(out, id);
  out += ",\"parentId\":";
  if (parent_id.empty()) {
    out += "null";
  } else {
    AppendJsonString(out, parent_id);
  }
  out += ",\"timestamp\":";
  AppendJsonString(out, timestamp);
}

void SerializeAssistantTurnBody(std::string& out,
                                const AssistantTurnRecord& value,
                                std::int64_t fallback_ms) {
  out += ",\"message\":{\"role\":\"assistant\",\"content\":[";
  bool first_block = true;
  auto emit_comma = [&]() {
    if (!first_block) {
      out.push_back(',');
    }
    first_block = false;
  };
  if (!value.reasoning.empty() || !value.reasoning_signature.empty()) {
    emit_comma();
    out += "{\"type\":\"thinking\",\"thinking\":";
    AppendJsonString(out, value.reasoning);
    if (!value.reasoning_signature.empty()) {
      out += ",\"thinkingSignature\":";
      AppendJsonString(out, value.reasoning_signature);
    }
    out.push_back('}');
  }
  if (!value.text.empty() || !value.text_signature.empty()) {
    emit_comma();
    out += "{\"type\":\"text\",\"text\":";
    AppendJsonString(out, value.text);
    if (!value.text_signature.empty()) {
      out += ",\"textSignature\":";
      AppendJsonString(out, value.text_signature);
    }
    out.push_back('}');
  }
  for (const ToolCallRecord& call : value.tool_calls) {
    emit_comma();
    out += "{\"type\":\"toolCall\",\"id\":";
    AppendJsonString(out, call.id);
    out += ",\"name\":";
    AppendJsonString(out, call.name);
    out += ",\"arguments\":";
    AppendJsonRawObjectOrEmpty(out, call.arguments);
    if (!call.thought_signature.empty()) {
      out += ",\"thoughtSignature\":";
      AppendJsonString(out, call.thought_signature);
    }
    if (!call.tool_namespace.empty()) {
      out += ",\"namespace\":";
      AppendJsonString(out, call.tool_namespace);
    }
    out.push_back('}');
  }
  out += "],\"api\":";
  AppendJsonString(out, value.api.empty() ? "openai-completions" : value.api);
  out += ",\"provider\":";
  AppendJsonString(out, value.provider);
  out += ",\"model\":";
  AppendJsonString(out, value.model);
  out += ",\"usage\":";
  AppendUsageJson(out, value.usage.value_or(pike::ai::TokenUsage{}));
  out += ",\"stopReason\":";
  AppendJsonString(out, value.stop_reason.empty() ? "stop" : value.stop_reason);
  if (!value.error_message.empty()) {
    out += ",\"errorMessage\":";
    AppendJsonString(out, value.error_message);
  }
  out += ",\"timestamp\":";
  out += std::to_string(value.timestamp_ms != 0 ? value.timestamp_ms
                                                : fallback_ms);
  out += "}}";
}

void SerializeToolExecutionBody(std::string& out,
                                const ToolExecutionRecord& value,
                                std::int64_t fallback_ms) {
  out += ",\"message\":{\"role\":\"toolResult\",\"toolCallId\":";
  AppendJsonString(out, value.tool_call_id);
  out += ",\"toolName\":";
  AppendJsonString(out, value.tool_name);
  out += ",\"content\":";
  if (!value.content_blocks.empty()) {
    AppendContentBlocksJson(out, value.content_blocks);
  } else {
    out += "[{\"type\":\"text\",\"text\":";
    AppendJsonString(out, value.content);
    out += "}]";
  }
  if (!value.details_json.empty()) {
    out += ",\"details\":";
    AppendJsonRawOrNull(out, value.details_json);
  } else if (!value.arguments_json.empty() || !value.error_code.empty() ||
             !value.error_message.empty()) {
    out += ",\"details\":{\"pike\":{";
    bool first = true;
    if (!value.arguments_json.empty()) {
      out += "\"argumentsJson\":";
      AppendJsonString(out, value.arguments_json);
      first = false;
    }
    if (!value.error_code.empty()) {
      if (!first) {
        out.push_back(',');
      }
      out += "\"errorCode\":";
      AppendJsonString(out, value.error_code);
      first = false;
    }
    if (!value.error_message.empty()) {
      if (!first) {
        out.push_back(',');
      }
      out += "\"errorMessage\":";
      AppendJsonString(out, value.error_message);
    }
    out += "}}";
  }
  out += ",\"isError\":";
  out += value.success ? "false" : "true";
  out += ",\"timestamp\":";
  out += std::to_string(value.timestamp_ms != 0 ? value.timestamp_ms
                                                : fallback_ms);
  out += "}}";
}

void SerializeUserBashBody(std::string& out, const UserBashRecord& value,
                           std::int64_t fallback_ms) {
  out += ",\"message\":{\"role\":\"bashExecution\",\"command\":";
  AppendJsonString(out, value.command);
  out += ",\"output\":";
  AppendJsonString(out, value.output);
  out += ",\"exitCode\":";
  out += std::to_string(value.exit_code);
  out += ",\"cancelled\":";
  out += value.cancelled ? "true" : "false";
  out += ",\"truncated\":";
  out += value.truncated ? "true" : "false";
  if (!value.full_output_path.empty()) {
    out += ",\"fullOutputPath\":";
    AppendJsonString(out, value.full_output_path);
  }
  out += ",\"timestamp\":";
  out += std::to_string(value.timestamp_ms != 0 ? value.timestamp_ms
                                                : fallback_ms);
  if (value.exclude_from_context) {
    out += ",\"excludeFromContext\":true";
  }
  out += "}}";
}

void SerializeCompactionBody(std::string& out, std::string_view id,
                             const CompactionBoundaryRecord& value,
                             std::int64_t fallback_ms) {
  out += ",\"summary\":";
  AppendJsonString(out, value.summary);
  out += ",\"firstKeptEntryId\":";
  AppendJsonString(out, value.first_kept_record_id.empty()
                            ? id
                            : std::string_view{value.first_kept_record_id});
  out += ",\"tokensBefore\":";
  out += std::to_string(value.tokens_before);
  if (!value.details_json.empty()) {
    out += ",\"details\":";
    AppendJsonRawOrNull(out, value.details_json);
  }
  if (value.usage.has_value()) {
    out += ",\"usage\":";
    AppendUsageJson(out, *value.usage);
  }
  if (value.from_hook) {
    out += ",\"fromHook\":true";
  }
  if (value.system_message.has_value()) {
    out += ",\"systemMessage\":";
    SystemMessageRecord sys = *value.system_message;
    if (sys.timestamp_ms == 0) {
      sys.timestamp_ms = fallback_ms;
    }
    AppendSystemMessageObjectJson(out, sys);
  }
  out.push_back('}');
}

void SerializeContextEditBody(std::string& out,
                              const ContextEditRecord& value) {
  out += ",\"targetId\":";
  AppendJsonString(out, value.target_id);
  out += ",\"replacement\":";
  if (value.omit) {
    out += "null";
  } else {
    out += "{\"content\":";
    if (!value.replacement_raw_json.empty()) {
      AppendJsonRawOrNull(out, value.replacement_raw_json, "\"\"");
    } else if (value.replacement_is_array ||
               !value.replacement_blocks.empty()) {
      AppendContentBlocksJson(out, value.replacement_blocks);
    } else {
      AppendJsonString(out, value.replacement_text);
    }
    out.push_back('}');
  }
  out.push_back('}');
}

void SerializeUnknownEntry(std::string& out, std::string_view id,
                           std::string_view parent_id,
                           std::string_view timestamp,
                           const UnknownEntryRecord& value) {
  glz::generic parsed{};
  if (!value.raw_json.empty() &&
      !glz::read<kReadOpts>(parsed, value.raw_json) && parsed.is_object()) {
    auto& obj = parsed.get_object();
    obj["id"] = std::string{id};
    if (parent_id.empty()) {
      obj["parentId"] = nullptr;
    } else {
      obj["parentId"] = std::string{parent_id};
    }
    if (!timestamp.empty()) {
      obj["timestamp"] = std::string{timestamp};
    }
    auto dumped = parsed.dump();
    out = dumped ? std::move(*dumped) : std::string{};
    return;
  }
  AppendEntryEnvelope(out,
                      value.entry_type.empty() ? "unknown" : value.entry_type,
                      id, parent_id, timestamp);
  out.push_back('}');
}

void SerializeBranchSummaryBody(std::string& out,
                                const BranchSummaryRecord& value) {
  out += ",\"fromId\":";
  AppendJsonString(
      out, value.source_record_id.empty() ? "root" : value.source_record_id);
  out += ",\"summary\":";
  AppendJsonString(out, value.summary);
  if (!value.details_json.empty()) {
    out += ",\"details\":";
    AppendJsonRawOrNull(out, value.details_json);
  }
  if (value.usage.has_value()) {
    out += ",\"usage\":";
    AppendUsageJson(out, *value.usage);
  }
  if (value.from_hook) {
    out += ",\"fromHook\":true";
  }
  out.push_back('}');
}

void SerializeCustomMessageBody(std::string& out,
                                const CustomMessageRecord& value) {
  out += ",\"customType\":";
  AppendJsonString(out, value.custom_type);
  out += ",\"content\":";
  if (value.content_is_array || !value.content_blocks.empty()) {
    AppendContentBlocksJson(out, value.content_blocks);
  } else {
    AppendJsonString(out, value.content_text);
  }
  if (!value.details_json.empty()) {
    out += ",\"details\":";
    AppendJsonRawOrNull(out, value.details_json);
  }
  out += ",\"display\":";
  out += value.display ? "true" : "false";
  out.push_back('}');
}

void SerializeUserPromptBody(std::string& out, const UserPromptRecord& value,
                             std::int64_t fallback_ms) {
  out += ",\"message\":{\"role\":\"user\",\"content\":";
  if (!value.content_blocks.empty()) {
    AppendContentBlocksJson(out, value.content_blocks);
  } else {
    AppendJsonString(out, value.text);
  }
  out += ",\"timestamp\":";
  out += std::to_string(value.timestamp_ms != 0 ? value.timestamp_ms
                                                : fallback_ms);
  out += "}}";
}

void SerializeUsageBody(std::string& out, const UsageRecord& value) {
  out += ",\"kind\":";
  AppendJsonString(out, value.kind);
  out += ",\"provider\":";
  AppendJsonString(out, value.provider);
  out += ",\"model\":";
  AppendJsonString(out, value.model);
  out += ",\"usage\":";
  AppendUsageJson(out, value.usage);
  if (!value.note.empty()) {
    out += ",\"note\":";
    AppendJsonString(out, value.note);
  }
  out.push_back('}');
}

void SerializeLabelBody(std::string& out, const LabelRecord& value) {
  out += ",\"targetId\":";
  AppendJsonString(out, value.target_id);
  if (value.label.has_value()) {
    out += ",\"label\":";
    AppendJsonString(out, *value.label);
  } else {
    out += ",\"label\":null";
  }
  out.push_back('}');
}

void SerializeSessionInfoBody(std::string& out,
                              const SessionInfoRecord& value) {
  if (value.name.has_value()) {
    out += ",\"name\":";
    AppendJsonString(out, SanitizeSessionName(*value.name));
  }
  out.push_back('}');
}

void SerializeCustomEntryBody(std::string& out,
                              const CustomEntryRecord& value) {
  out += ",\"customType\":";
  AppendJsonString(out, value.custom_type);
  if (!value.data_json.empty()) {
    out += ",\"data\":";
    AppendJsonRawOrNull(out, value.data_json);
  }
  out.push_back('}');
}

}  // namespace

void AppendJsonString(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      default:
        if (c < 0x20U) {
          out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
}

std::string SerializeHeaderLine(const SessionHeader& header) {
  std::string out;
  out.reserve(192);
  out += "{\"type\":\"session\",\"version\":";
  out += std::to_string(header.version > 0 ? header.version : 3);
  out += ",\"id\":";
  AppendJsonString(out, header.id);
  out += ",\"timestamp\":";
  AppendJsonString(out, header.timestamp);
  out += ",\"cwd\":";
  AppendJsonString(out, header.cwd);
  if (!header.parent_session.empty()) {
    out += ",\"parentSession\":";
    AppendJsonString(out, header.parent_session);
  }
  out.push_back('}');
  return out;
}

std::string SerializeEntryLine(std::string_view id, std::string_view parent_id,
                               std::string_view timestamp,
                               const ConversationRecord& record) {
  const std::int64_t fallback_ms =
      ParseIsoTimestampMs(timestamp).value_or(NowMs());
  std::string out;
  out.reserve(256);

  std::visit(
      [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, SystemMessageRecord>) {
          AppendEntryEnvelope(out, "message", id, parent_id, timestamp);
          out += ",\"message\":";
          SystemMessageRecord copy = value;
          if (copy.timestamp_ms == 0) {
            copy.timestamp_ms = fallback_ms;
          }
          AppendSystemMessageObjectJson(out, copy);
          out.push_back('}');
        } else if constexpr (std::is_same_v<T, UserPromptRecord>) {
          AppendEntryEnvelope(out, "message", id, parent_id, timestamp);
          SerializeUserPromptBody(out, value, fallback_ms);
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          AppendEntryEnvelope(out, "message", id, parent_id, timestamp);
          SerializeAssistantTurnBody(out, value, fallback_ms);
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          AppendEntryEnvelope(out, "message", id, parent_id, timestamp);
          SerializeToolExecutionBody(out, value, fallback_ms);
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          AppendEntryEnvelope(out, "message", id, parent_id, timestamp);
          SerializeUserBashBody(out, value, fallback_ms);
        } else if constexpr (std::is_same_v<T, ModelChangeRecord>) {
          AppendEntryEnvelope(out, "model_change", id, parent_id, timestamp);
          out += ",\"provider\":";
          AppendJsonString(out, value.provider);
          out += ",\"modelId\":";
          AppendJsonString(out, value.model_id);
          out.push_back('}');
        } else if constexpr (std::is_same_v<T, ThinkingLevelChangeRecord>) {
          AppendEntryEnvelope(out, "thinking_level_change", id, parent_id,
                              timestamp);
          out += ",\"thinkingLevel\":";
          AppendJsonString(out, value.thinking_level);
          out.push_back('}');
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          AppendEntryEnvelope(out, "usage", id, parent_id, timestamp);
          SerializeUsageBody(out, value);
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          AppendEntryEnvelope(out, "branch_summary", id, parent_id, timestamp);
          SerializeBranchSummaryBody(out, value);
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          AppendEntryEnvelope(out, "compaction", id, parent_id, timestamp);
          SerializeCompactionBody(out, id, value, fallback_ms);
        } else if constexpr (std::is_same_v<T, ContextEditRecord>) {
          AppendEntryEnvelope(out, "context_edit", id, parent_id, timestamp);
          SerializeContextEditBody(out, value);
        } else if constexpr (std::is_same_v<T, LabelRecord>) {
          AppendEntryEnvelope(out, "label", id, parent_id, timestamp);
          SerializeLabelBody(out, value);
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          AppendEntryEnvelope(out, "session_info", id, parent_id, timestamp);
          SerializeSessionInfoBody(out, value);
        } else if constexpr (std::is_same_v<T, CustomEntryRecord>) {
          AppendEntryEnvelope(out, "custom", id, parent_id, timestamp);
          SerializeCustomEntryBody(out, value);
        } else if constexpr (std::is_same_v<T, CustomMessageRecord>) {
          AppendEntryEnvelope(out, "custom_message", id, parent_id, timestamp);
          SerializeCustomMessageBody(out, value);
        } else if constexpr (std::is_same_v<T, UnknownEntryRecord>) {
          SerializeUnknownEntry(out, id, parent_id, timestamp, value);
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return out;
}

}  // namespace pike::session::detail
