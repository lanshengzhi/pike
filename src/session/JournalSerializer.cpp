#include "JournalCodec.hpp"

#include "GeneratedId.hpp"
#include "JournalInternal.hpp"
#include "JournalWire.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session::detail {
namespace {

using namespace journal_wire;

// ---- Shared domain-to-wire builders --------------------------------------

template <typename TWire>
std::string WriteWireLine(const TWire& wire) {
  std::string out;
  if (glz::write<kWireWriteOpts>(wire, out)) {
    return "{}";
  }
  return out;
}

std::optional<std::string> NonEmptyOpt(const std::string& value) {
  if (value.empty()) {
    return std::nullopt;
  }
  return value;
}

TokenUsageWire ToTokenUsageWire(const pike::ai::TokenUsage& usage) {
  TokenUsageWire wire;
  wire.input = usage.input;
  wire.output = usage.output;
  wire.cacheRead = usage.cache_read;
  wire.cacheWrite = usage.cache_write;
  wire.cacheWrite1h = usage.cache_write_1h;
  wire.reasoning = usage.reasoning;
  wire.totalTokens = usage.total_tokens;
  TokenCostWire cost_wire;
  if (usage.cost.has_value()) {
    cost_wire.input = FiniteOrZero(usage.cost->input);
    cost_wire.output = FiniteOrZero(usage.cost->output);
    cost_wire.cacheRead = FiniteOrZero(usage.cost->cache_read);
    cost_wire.cacheWrite = FiniteOrZero(usage.cost->cache_write);
    cost_wire.total = FiniteOrZero(usage.cost->total);
    if (usage.cost->total_from_provider) {
      cost_wire.totalFromProvider = true;
    }
  }
  wire.cost = cost_wire;
  return wire;
}

std::vector<ContentBlockWire> ToContentBlockWires(
    const std::vector<pike::ai::ContentBlock>& blocks) {
  std::vector<ContentBlockWire> out;
  out.reserve(blocks.size());
  for (const pike::ai::ContentBlock& item : blocks) {
    std::visit(
        [&out](const auto& block) {
          using T = std::decay_t<decltype(block)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            ContentBlockWire wire;
            wire.type = "text";
            wire.text = block.text;
            wire.textSignature = NonEmptyOpt(block.signature);
            out.push_back(std::move(wire));
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            ContentBlockWire wire;
            wire.type = "image";
            wire.data = block.data;
            wire.mimeType = block.mime_type;
            out.push_back(std::move(wire));
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled content block");
          }
        },
        item);
  }
  return out;
}

SystemMessageWire ToSystemMessageWire(const SystemMessageRecord& sys,
                                      std::int64_t fallback_ms) {
  SystemMessageWire wire;
  wire.role = "system";
  wire.content = ContentValueWire{sys.content};
  if (!sys.sections.empty()) {
    SectionMap sections;
    for (const SystemSectionDelta& delta : sys.sections) {
      if (delta.value.has_value()) {
        sections.insert_or_assign(delta.name, NullableString{*delta.value});
      } else {
        sections.insert_or_assign(delta.name, NullableString{nullptr});
      }
    }
    wire.sections = std::move(sections);
  }
  if (!sys.tools_added.empty()) {
    std::vector<ToolSchemaWire> added;
    added.reserve(sys.tools_added.size());
    for (const pike::ai::ToolSchema& tool : sys.tools_added) {
      added.push_back(ToolSchemaWire{
          .name = tool.name,
          .description = tool.description,
          .parameters =
              glz::raw_json{SanitizeRawObjectOrEmpty(tool.parameters_json)},
      });
    }
    wire.toolsAdded = std::move(added);
  }
  if (!sys.tools_removed.empty()) {
    std::vector<ToolReferenceWire> removed;
    removed.reserve(sys.tools_removed.size());
    for (const std::string& name : sys.tools_removed) {
      removed.push_back(ToolReferenceWire{.name = name});
    }
    wire.toolsRemoved = std::move(removed);
  }
  wire.timestamp = sys.timestamp_ms != 0 ? sys.timestamp_ms : fallback_ms;
  return wire;
}

UserMessageWire ToUserMessageWire(const UserPromptRecord& value,
                                  std::int64_t fallback_ms) {
  UserMessageWire wire;
  wire.role = "user";
  if (!value.content_blocks.empty()) {
    wire.content = ContentValueWire{ToContentBlockWires(value.content_blocks)};
  } else {
    wire.content = ContentValueWire{value.text};
  }
  wire.timestamp = value.timestamp_ms != 0 ? value.timestamp_ms : fallback_ms;
  return wire;
}

AssistantMessageWire ToAssistantMessageWire(const AssistantTurnRecord& value,
                                            std::int64_t fallback_ms) {
  AssistantMessageWire wire;
  wire.role = "assistant";
  std::vector<ContentBlockWire> blocks;
  if (!value.reasoning.empty() || !value.reasoning_signature.empty()) {
    ContentBlockWire thinking;
    thinking.type = "thinking";
    thinking.thinking = value.reasoning;
    thinking.thinkingSignature = NonEmptyOpt(value.reasoning_signature);
    blocks.push_back(std::move(thinking));
  }
  if (!value.text.empty() || !value.text_signature.empty()) {
    ContentBlockWire text;
    text.type = "text";
    text.text = value.text;
    text.textSignature = NonEmptyOpt(value.text_signature);
    blocks.push_back(std::move(text));
  }
  for (const ToolCallRecord& call : value.tool_calls) {
    ContentBlockWire tool_call;
    tool_call.type = "toolCall";
    tool_call.id = call.id;
    tool_call.name = call.name;
    tool_call.arguments =
        glz::raw_json{SanitizeRawObjectOrEmpty(call.arguments)};
    tool_call.thoughtSignature = NonEmptyOpt(call.thought_signature);
    tool_call.tool_namespace = NonEmptyOpt(call.tool_namespace);
    blocks.push_back(std::move(tool_call));
  }
  wire.content = ContentValueWire{std::move(blocks)};
  wire.api = value.api.empty() ? "openai-completions" : value.api;
  wire.provider = value.provider;
  wire.model = value.model;
  wire.thinkingLevel = NonEmptyOpt(value.thinking_level);
  wire.usage = ToTokenUsageWire(value.usage.value_or(pike::ai::TokenUsage{}));
  wire.stopReason = value.stop_reason.empty() ? "stop" : value.stop_reason;
  wire.errorMessage = NonEmptyOpt(value.error_message);
  wire.timestamp = value.timestamp_ms != 0 ? value.timestamp_ms : fallback_ms;
  return wire;
}

ToolResultMessageWire ToToolResultMessageWire(const ToolExecutionRecord& value,
                                              std::int64_t fallback_ms) {
  ToolResultMessageWire wire;
  wire.role = "toolResult";
  wire.toolCallId = value.tool_call_id;
  wire.toolName = value.tool_name;
  if (!value.content_blocks.empty()) {
    wire.content = ContentValueWire{ToContentBlockWires(value.content_blocks)};
  } else {
    ContentBlockWire text_block;
    text_block.type = "text";
    text_block.text = value.content;
    wire.content =
        ContentValueWire{std::vector<ContentBlockWire>{std::move(text_block)}};
  }
  if (!value.details_json.empty()) {
    wire.details =
        glz::raw_json{SanitizeRawJsonOrFallback(value.details_json, "null")};
  } else if (!value.arguments_json.empty() || !value.error_code.empty() ||
             !value.error_message.empty()) {
    PikeToolDetailsEnvelopeWire envelope{
        .pike = PikeToolDetailsMetaWire{
            .argumentsJson = NonEmptyOpt(value.arguments_json),
            .errorCode = NonEmptyOpt(value.error_code),
            .errorMessage = NonEmptyOpt(value.error_message),
        }};
    wire.details = glz::raw_json{WriteWireLine(envelope)};
  }
  wire.isError = !value.success;
  wire.timestamp = value.timestamp_ms != 0 ? value.timestamp_ms : fallback_ms;
  return wire;
}

BashExecutionMessageWire ToBashExecutionMessageWire(const UserBashRecord& value,
                                                    std::int64_t fallback_ms) {
  BashExecutionMessageWire wire;
  wire.role = "bashExecution";
  wire.command = value.command;
  wire.output = value.output;
  if (!value.cancelled && value.exit_code >= 0) {
    wire.exitCode = value.exit_code;
  }
  wire.cancelled = value.cancelled;
  wire.truncated = value.truncated;
  wire.fullOutputPath = NonEmptyOpt(value.full_output_path);
  wire.timestamp = value.timestamp_ms != 0 ? value.timestamp_ms : fallback_ms;
  if (value.exclude_from_context) {
    wire.excludeFromContext = true;
  }
  return wire;
}

ContextEditEntryWire ToContextEditEntryWire(std::string_view id,
                                            std::string_view parent_id,
                                            std::string_view timestamp,
                                            const ContextEditRecord& value) {
  ContextEditEntryWire wire;
  wire.id = std::string{id};
  wire.parentId = MakeNullableString(parent_id);
  wire.timestamp = std::string{timestamp};
  wire.targetId = value.target_id;
  if (value.omit) {
    wire.replacement = nullptr;
    return wire;
  }
  ContextEditReplacementWire repl;
  if (!value.replacement_raw_json.empty()) {
    repl.content = glz::raw_json{
        SanitizeRawJsonOrFallback(value.replacement_raw_json, "\"\"")};
  } else if (value.replacement_is_array || !value.replacement_blocks.empty()) {
    repl.content = glz::raw_json{
        WriteWireLine(ToContentBlockWires(value.replacement_blocks))};
  } else {
    repl.content = EncodeRawString(value.replacement_text);
  }
  wire.replacement = std::move(repl);
  return wire;
}

BranchSummaryEntryWire ToBranchSummaryEntryWire(
    std::string_view id, std::string_view parent_id, std::string_view timestamp,
    const BranchSummaryRecord& value) {
  BranchSummaryEntryWire wire{
      .id = std::string{id},
      .parentId = MakeNullableString(parent_id),
      .timestamp = std::string{timestamp},
      .fromId =
          value.source_record_id.empty() ? "root" : value.source_record_id,
      .summary = value.summary,
  };
  if (!value.details_json.empty()) {
    wire.details =
        glz::raw_json{SanitizeRawJsonOrFallback(value.details_json, "null")};
  }
  if (value.usage.has_value()) {
    wire.usage = ToTokenUsageWire(*value.usage);
  }
  if (value.from_hook) {
    wire.fromHook = true;
  }
  return wire;
}

CompactionEntryWire ToCompactionEntryWire(std::string_view id,
                                          std::string_view parent_id,
                                          std::string_view timestamp,
                                          const CompactionBoundaryRecord& value,
                                          std::int64_t fallback_ms) {
  CompactionEntryWire wire{
      .id = std::string{id},
      .parentId = MakeNullableString(parent_id),
      .timestamp = std::string{timestamp},
      .summary = value.summary,
      .firstKeptEntryId = value.first_kept_record_id.empty()
                              ? std::string{id}
                              : value.first_kept_record_id,
      .tokensBefore = value.tokens_before,
  };
  if (!value.details_json.empty()) {
    wire.details =
        glz::raw_json{SanitizeRawJsonOrFallback(value.details_json, "null")};
  }
  if (value.usage.has_value()) {
    wire.usage = ToTokenUsageWire(*value.usage);
  }
  if (value.from_hook) {
    wire.fromHook = true;
  }
  if (value.system_message.has_value()) {
    wire.systemMessage =
        ToSystemMessageWire(*value.system_message, fallback_ms);
  }
  return wire;
}

LabelEntryWire ToLabelEntryWire(std::string_view id, std::string_view parent_id,
                                std::string_view timestamp,
                                const LabelRecord& value) {
  return LabelEntryWire{
      .id = std::string{id},
      .parentId = MakeNullableString(parent_id),
      .timestamp = std::string{timestamp},
      .targetId = value.target_id,
      .label = value.label.has_value() ? NullableString{*value.label}
                                       : NullableString{nullptr},
  };
}

SessionInfoEntryWire ToSessionInfoEntryWire(std::string_view id,
                                            std::string_view parent_id,
                                            std::string_view timestamp,
                                            const SessionInfoRecord& value) {
  SessionInfoEntryWire wire{
      .id = std::string{id},
      .parentId = MakeNullableString(parent_id),
      .timestamp = std::string{timestamp},
  };
  if (value.name.has_value()) {
    wire.name = SanitizeSessionName(*value.name);
  }
  return wire;
}

CustomEntryWire ToCustomEntryWire(std::string_view id,
                                  std::string_view parent_id,
                                  std::string_view timestamp,
                                  const CustomEntryRecord& value) {
  CustomEntryWire wire{
      .id = std::string{id},
      .parentId = MakeNullableString(parent_id),
      .timestamp = std::string{timestamp},
      .customType = value.custom_type,
  };
  if (!value.data_json.empty()) {
    wire.data =
        glz::raw_json{SanitizeRawJsonOrFallback(value.data_json, "null")};
  }
  return wire;
}

CustomMessageEntryWire ToCustomMessageEntryWire(
    std::string_view id, std::string_view parent_id, std::string_view timestamp,
    const CustomMessageRecord& value) {
  CustomMessageEntryWire wire{
      .id = std::string{id},
      .parentId = MakeNullableString(parent_id),
      .timestamp = std::string{timestamp},
      .customType = value.custom_type,
      .display = value.display,
  };
  if (value.content_is_array || !value.content_blocks.empty()) {
    wire.content = ContentValueWire{ToContentBlockWires(value.content_blocks)};
  } else {
    wire.content = ContentValueWire{value.content_text};
  }
  if (!value.details_json.empty()) {
    wire.details =
        glz::raw_json{SanitizeRawJsonOrFallback(value.details_json, "null")};
  }
  return wire;
}

std::string SerializeUnknownEntry(std::string_view id,
                                  std::string_view parent_id,
                                  std::string_view timestamp,
                                  const UnknownEntryRecord& value) {
  if (auto minified = MinifyValidJson(value.raw_json);
      minified.has_value() && IsValidJsonObject(*minified)) {
    RawJsonObjectMap obj;
    if (!glz::read<kWireReadOpts>(obj, *minified)) {
      obj.insert_or_assign("id", EncodeRawString(id));
      obj.insert_or_assign("parentId", parent_id.empty()
                                           ? glz::raw_json{"null"}
                                           : EncodeRawString(parent_id));
      if (!timestamp.empty()) {
        obj.insert_or_assign("timestamp", EncodeRawString(timestamp));
      }
      return WriteWireLine(obj);
    }
  }
  EntryEnvelopeWire fallback{
      .type = value.entry_type.empty() ? "unknown" : value.entry_type,
      .id = std::string{id},
      .parentId = MakeNullableString(parent_id),
      .timestamp = std::string{timestamp},
  };
  return WriteWireLine(fallback);
}

}  // namespace

void AppendJsonString(std::string& out, std::string_view text) {
  std::string encoded;
  if (!glz::write_json(text, encoded)) {
    out += encoded;
  } else {
    out += "\"\"";
  }
}

std::string SerializeHeaderLine(const SessionHeader& header) {
  SessionHeaderWire wire;
  wire.type = "session";
  wire.version = 3;
  wire.id = header.id;
  wire.timestamp = header.timestamp;
  wire.cwd = header.cwd;
  wire.parentSession = NonEmptyOpt(header.parent_session);
  return WriteWireLine(wire);
}

std::string SerializeEntryLine(std::string_view id, std::string_view parent_id,
                               std::string_view timestamp,
                               const ConversationRecord& record) {
  const std::int64_t fallback_ms =
      ParseIsoTimestampMs(timestamp).value_or(NowMs());
  std::string out;

  std::visit(
      [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, SystemMessageRecord>) {
          out = WriteWireLine(MessageEntryWire<SystemMessageWire>{
              .id = std::string{id},
              .parentId = MakeNullableString(parent_id),
              .timestamp = std::string{timestamp},
              .message = ToSystemMessageWire(value, fallback_ms),
          });
        } else if constexpr (std::is_same_v<T, UserPromptRecord>) {
          out = WriteWireLine(MessageEntryWire<UserMessageWire>{
              .id = std::string{id},
              .parentId = MakeNullableString(parent_id),
              .timestamp = std::string{timestamp},
              .message = ToUserMessageWire(value, fallback_ms),
          });
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          out = WriteWireLine(MessageEntryWire<AssistantMessageWire>{
              .id = std::string{id},
              .parentId = MakeNullableString(parent_id),
              .timestamp = std::string{timestamp},
              .message = ToAssistantMessageWire(value, fallback_ms),
          });
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          out = WriteWireLine(MessageEntryWire<ToolResultMessageWire>{
              .id = std::string{id},
              .parentId = MakeNullableString(parent_id),
              .timestamp = std::string{timestamp},
              .message = ToToolResultMessageWire(value, fallback_ms),
          });
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          out = WriteWireLine(MessageEntryWire<BashExecutionMessageWire>{
              .id = std::string{id},
              .parentId = MakeNullableString(parent_id),
              .timestamp = std::string{timestamp},
              .message = ToBashExecutionMessageWire(value, fallback_ms),
          });
        } else if constexpr (std::is_same_v<T, ModelChangeRecord>) {
          out = WriteWireLine(ModelChangeEntryWire{
              .id = std::string{id},
              .parentId = MakeNullableString(parent_id),
              .timestamp = std::string{timestamp},
              .provider = value.provider,
              .modelId = value.model_id,
          });
        } else if constexpr (std::is_same_v<T, ThinkingLevelChangeRecord>) {
          out = WriteWireLine(ThinkingLevelChangeEntryWire{
              .id = std::string{id},
              .parentId = MakeNullableString(parent_id),
              .timestamp = std::string{timestamp},
              .thinkingLevel = value.thinking_level,
          });
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          out = WriteWireLine(UsageEntryWire{
              .id = std::string{id},
              .parentId = MakeNullableString(parent_id),
              .timestamp = std::string{timestamp},
              .kind = value.kind,
              .provider = value.provider,
              .model = value.model,
              .usage = ToTokenUsageWire(value.usage),
              .note = NonEmptyOpt(value.note),
          });
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          out = WriteWireLine(
              ToBranchSummaryEntryWire(id, parent_id, timestamp, value));
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          out = WriteWireLine(ToCompactionEntryWire(id, parent_id, timestamp,
                                                    value, fallback_ms));
        } else if constexpr (std::is_same_v<T, ContextEditRecord>) {
          out = WriteWireLine(
              ToContextEditEntryWire(id, parent_id, timestamp, value));
        } else if constexpr (std::is_same_v<T, LabelRecord>) {
          out =
              WriteWireLine(ToLabelEntryWire(id, parent_id, timestamp, value));
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          out = WriteWireLine(
              ToSessionInfoEntryWire(id, parent_id, timestamp, value));
        } else if constexpr (std::is_same_v<T, CustomEntryRecord>) {
          out =
              WriteWireLine(ToCustomEntryWire(id, parent_id, timestamp, value));
        } else if constexpr (std::is_same_v<T, CustomMessageRecord>) {
          out = WriteWireLine(
              ToCustomMessageEntryWire(id, parent_id, timestamp, value));
        } else if constexpr (std::is_same_v<T, UnknownEntryRecord>) {
          out = SerializeUnknownEntry(id, parent_id, timestamp, value);
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return out;
}

}  // namespace pike::session::detail
