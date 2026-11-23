#include "JournalCodec.hpp"

#include "ContextWindow.hpp"
#include "GeneratedId.hpp"
#include "JournalInternal.hpp"
#include "JournalWire.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session::detail {
namespace {

using namespace journal_wire;

constexpr std::size_t kMaxHeaderScanBytes =
    std::size_t{1024} * std::size_t{1024};

// ---- Typed wire-to-domain decoders ---------------------------------------

pike::ai::TokenUsage FromTokenUsageWire(const TokenUsageWire& wire) {
  pike::ai::TokenUsage usage;
  usage.input = wire.input;
  usage.output = wire.output;
  usage.cache_read = wire.cacheRead;
  usage.cache_write = wire.cacheWrite;
  usage.cache_write_1h = wire.cacheWrite1h;
  usage.reasoning = wire.reasoning;
  usage.total_tokens = wire.totalTokens.value_or(
      usage.input + usage.output + usage.cache_read + usage.cache_write);
  if (wire.cost.has_value()) {
    pike::ai::TokenCost tc;
    tc.input = FiniteOrZero(wire.cost->input);
    tc.output = FiniteOrZero(wire.cost->output);
    tc.cache_read = FiniteOrZero(wire.cost->cacheRead);
    tc.cache_write = FiniteOrZero(wire.cost->cacheWrite);
    tc.total = FiniteOrZero(wire.cost->total);
    tc.total_from_provider = wire.cost->totalFromProvider.value_or(false);
    usage.cost = tc;
  }
  return usage;
}

std::string DecodeToolCallArguments(const std::optional<glz::raw_json>& raw) {
  if (!raw.has_value()) {
    return {};
  }
  auto minified = MinifyValidJson(raw->str);
  if (!minified.has_value()) {
    return {};
  }
  if (!minified->empty() && minified->front() == '"') {
    std::string unquoted;
    if (!glz::read_json(unquoted, *minified)) {
      return unquoted;
    }
  }
  return std::move(*minified);
}

void DecodeContentValue(const std::optional<ContentValueWire>& wire_content,
                        std::string& out_text,
                        std::vector<pike::ai::ContentBlock>& out_blocks,
                        bool& out_is_array) {
  out_text.clear();
  out_blocks.clear();
  out_is_array = false;
  if (!wire_content.has_value()) {
    return;
  }
  if (const auto* text = std::get_if<std::string>(&*wire_content)) {
    out_text = *text;
    return;
  }
  const auto* blocks =
      std::get_if<std::vector<ContentBlockWire>>(&*wire_content);
  if (blocks == nullptr) {
    return;
  }
  out_is_array = true;
  bool first_text = true;
  for (const ContentBlockWire& item : *blocks) {
    if (item.type == "text") {
      pike::ai::TextBlock tb;
      tb.text = item.text.value_or("");
      tb.signature = item.textSignature.value_or("");
      if (!first_text) {
        out_text += '\n';
      }
      out_text += tb.text;
      first_text = false;
      out_blocks.push_back(std::move(tb));
    } else if (item.type == "image") {
      pike::ai::ImageBlock ib;
      ib.data = item.data.value_or("");
      ib.mime_type = item.mimeType.value_or("");
      out_blocks.push_back(std::move(ib));
    }
  }
}

std::string DecodeSystemContent(
    const std::optional<ContentValueWire>& wire_content) {
  if (!wire_content.has_value()) {
    return {};
  }
  if (const auto* text = std::get_if<std::string>(&*wire_content)) {
    return *text;
  }
  const auto* blocks =
      std::get_if<std::vector<ContentBlockWire>>(&*wire_content);
  if (blocks == nullptr) {
    return {};
  }
  std::string out;
  bool first = true;
  for (const ContentBlockWire& block : *blocks) {
    if (block.type == "text") {
      if (!first) {
        out += '\n';
      }
      out += block.text.value_or("");
      first = false;
    }
  }
  return out;
}

SystemMessageRecord FromSystemMessageWire(const SystemMessageWire& wire) {
  SystemMessageRecord sys;
  sys.content = DecodeSystemContent(wire.content);
  if (wire.sections.has_value()) {
    for (const auto& [name, val] : *wire.sections) {
      if (const auto* s = std::get_if<std::string>(&val)) {
        sys.sections.push_back(SystemSectionDelta{.name = name, .value = *s});
      } else {
        sys.sections.push_back(
            SystemSectionDelta{.name = name, .value = std::nullopt});
      }
    }
  }
  if (wire.toolsAdded.has_value()) {
    for (const ToolSchemaWire& item : *wire.toolsAdded) {
      if (item.name.empty()) {
        continue;
      }
      pike::ai::ToolSchema schema;
      schema.name = item.name;
      schema.description = item.description;
      if (item.parameters.has_value()) {
        if (auto minified = MinifyValidJson(item.parameters->str)) {
          schema.parameters_json = std::move(*minified);
        }
      }
      sys.tools_added.push_back(std::move(schema));
    }
  }
  if (wire.toolsRemoved.has_value()) {
    for (const ToolReferenceWire& item : *wire.toolsRemoved) {
      if (!item.name.empty()) {
        sys.tools_removed.push_back(item.name);
      }
    }
  }
  sys.timestamp_ms = wire.timestamp.value_or(0);
  return sys;
}

std::optional<SessionHeader> ParseHeaderLine(std::string_view line) {
  SessionHeaderWire wire;
  if (glz::read<kWireReadOpts>(wire, line)) {
    return std::nullopt;
  }
  if (wire.type != "session" || wire.version != 3 || wire.id.empty()) {
    return std::nullopt;
  }
  SessionHeader header;
  header.version = wire.version;
  header.id = std::move(wire.id);
  header.timestamp = std::move(wire.timestamp);
  header.cwd = std::move(wire.cwd);
  header.parent_session = wire.parentSession.value_or("");
  return header;
}

UserPromptRecord FromUserMessageWire(const UserMessageWire& wire,
                                     std::int64_t entry_created_ms) {
  UserPromptRecord rec;
  bool is_array = false;
  DecodeContentValue(wire.content, rec.text, rec.content_blocks, is_array);
  const bool has_structured =
      std::any_of(rec.content_blocks.begin(), rec.content_blocks.end(),
                  [](const pike::ai::ContentBlock& b) {
                    if (std::holds_alternative<pike::ai::ImageBlock>(b)) {
                      return true;
                    }
                    return !std::get<pike::ai::TextBlock>(b).signature.empty();
                  });
  if (!has_structured) {
    rec.content_blocks.clear();
  }
  rec.timestamp_ms = wire.timestamp.value_or(entry_created_ms);
  return rec;
}

AssistantTurnRecord FromAssistantMessageWire(const AssistantMessageWire& wire,
                                             std::int64_t entry_created_ms) {
  AssistantTurnRecord rec;
  if (wire.content.has_value()) {
    if (const auto* blocks =
            std::get_if<std::vector<ContentBlockWire>>(&*wire.content)) {
      for (const ContentBlockWire& block : *blocks) {
        if (block.type == "text") {
          rec.text += block.text.value_or("");
          if (block.textSignature.has_value() &&
              !block.textSignature->empty()) {
            rec.text_signature += *block.textSignature;
          }
        } else if (block.type == "thinking") {
          rec.reasoning += block.thinking.value_or("");
          if (block.thinkingSignature.has_value() &&
              !block.thinkingSignature->empty()) {
            rec.reasoning_signature += *block.thinkingSignature;
          }
        } else if (block.type == "toolCall") {
          ToolCallRecord call;
          call.id = block.id.value_or("");
          call.name = block.name.value_or("");
          call.arguments = DecodeToolCallArguments(block.arguments);
          call.thought_signature = block.thoughtSignature.value_or("");
          call.tool_namespace = block.tool_namespace.value_or("");
          rec.tool_calls.push_back(std::move(call));
        }
      }
    } else if (const auto* text = std::get_if<std::string>(&*wire.content)) {
      rec.text = *text;
    }
  }
  rec.api = wire.api;
  rec.provider = wire.provider;
  rec.model = wire.model;
  if (wire.usage.has_value()) {
    rec.usage = FromTokenUsageWire(*wire.usage);
  }
  rec.stop_reason = wire.stopReason.value_or("stop");
  rec.error_message = wire.errorMessage.value_or("");
  rec.timestamp_ms = wire.timestamp.value_or(entry_created_ms);
  return rec;
}

ToolExecutionRecord FromToolResultMessageWire(const ToolResultMessageWire& wire,
                                              std::int64_t entry_created_ms) {
  ToolExecutionRecord rec;
  rec.tool_call_id = wire.toolCallId;
  rec.tool_name = wire.toolName;
  bool is_array = false;
  DecodeContentValue(wire.content, rec.content, rec.content_blocks, is_array);
  const bool has_image =
      std::any_of(rec.content_blocks.begin(), rec.content_blocks.end(),
                  [](const pike::ai::ContentBlock& b) {
                    return std::holds_alternative<pike::ai::ImageBlock>(b);
                  });
  if (!has_image) {
    rec.content_blocks.clear();
  }
  rec.success = !wire.isError;
  rec.timestamp_ms = wire.timestamp.value_or(entry_created_ms);

  if (std::string details = ExtractRawNonNull(wire.details); !details.empty()) {
    bool pike_only_details = false;
    if (IsValidJsonObject(details)) {
      RawJsonObjectMap details_map;
      if (!glz::read<kWireReadOpts>(details_map, details)) {
        const auto pike_it = details_map.find("pike");
        if (pike_it != details_map.end() &&
            IsValidJsonObject(pike_it->second.str)) {
          PikeToolDetailsMetaWire meta;
          if (!glz::read<kWireReadOpts>(meta, pike_it->second.str)) {
            rec.arguments_json = meta.argumentsJson.value_or("");
            rec.error_code = meta.errorCode.value_or("");
            rec.error_message = meta.errorMessage.value_or("");
            if (details_map.size() == 1) {
              pike_only_details = true;
            }
          }
        }
      }
    }
    if (!pike_only_details) {
      rec.details_json = std::move(details);
    }
  }
  return rec;
}

UserBashRecord FromBashExecutionMessageWire(
    const BashExecutionMessageWire& wire, std::int64_t entry_created_ms) {
  UserBashRecord rec;
  rec.command = wire.command;
  rec.output = wire.output;
  rec.exit_code = wire.exitCode.value_or(-1);
  rec.cancelled = wire.cancelled;
  rec.truncated = wire.truncated;
  rec.full_output_path = wire.fullOutputPath.value_or("");
  rec.exclude_from_context = wire.excludeFromContext.value_or(false);
  rec.success = !rec.cancelled && rec.exit_code == 0;
  rec.timestamp_ms = wire.timestamp.value_or(entry_created_ms);
  return rec;
}

template <typename TWire>
CustomMessageRecord FromCustomMessageWire(const TWire& wire) {
  CustomMessageRecord rec;
  rec.custom_type = wire.customType;
  DecodeContentValue(wire.content, rec.content_text, rec.content_blocks,
                     rec.content_is_array);
  rec.display = wire.display.value_or(true);
  rec.details_json = ExtractRawNonNull(wire.details);
  return rec;
}

ConversationRecord ParseMessageEntry(std::string_view raw_line,
                                     std::int64_t entry_created_ms) {
  MessageEnvelopeWire env;
  if (glz::read<kWireReadOpts>(env, raw_line) || !env.message.has_value() ||
      !IsValidJsonObject(env.message->str)) {
    return UnknownEntryRecord{.entry_type = "message",
                              .raw_json = std::string{raw_line}};
  }
  const std::string_view msg_json = env.message->str;
  MessageRoleProbeWire probe;
  if (glz::read<kWireReadOpts>(probe, msg_json)) {
    return UnknownEntryRecord{.entry_type = "message",
                              .raw_json = std::string{raw_line}};
  }

  if (probe.role == "system") {
    SystemMessageWire wire;
    if (!glz::read<kWireReadOpts>(wire, msg_json)) {
      SystemMessageRecord sys = FromSystemMessageWire(wire);
      if (sys.timestamp_ms == 0) {
        sys.timestamp_ms = entry_created_ms;
      }
      return sys;
    }
  } else if (probe.role == "user") {
    UserMessageWire wire;
    if (!glz::read<kWireReadOpts>(wire, msg_json)) {
      return FromUserMessageWire(wire, entry_created_ms);
    }
  } else if (probe.role == "assistant") {
    AssistantMessageWire wire;
    if (!glz::read<kWireReadOpts>(wire, msg_json)) {
      return FromAssistantMessageWire(wire, entry_created_ms);
    }
  } else if (probe.role == "toolResult") {
    ToolResultMessageWire wire;
    if (!glz::read<kWireReadOpts>(wire, msg_json)) {
      return FromToolResultMessageWire(wire, entry_created_ms);
    }
  } else if (probe.role == "bashExecution") {
    BashExecutionMessageWire wire;
    if (!glz::read<kWireReadOpts>(wire, msg_json)) {
      return FromBashExecutionMessageWire(wire, entry_created_ms);
    }
  } else if (probe.role == "custom") {
    CustomRoleMessageWire wire;
    if (!glz::read<kWireReadOpts>(wire, msg_json)) {
      return FromCustomMessageWire(wire);
    }
  }
  return UnknownEntryRecord{.entry_type = "message:" + probe.role,
                            .raw_json = std::string{raw_line}};
}

ContextEditRecord FromContextEditWire(const ContextEditEntryWire& wire) {
  ContextEditRecord rec;
  rec.target_id = wire.targetId;
  const auto* repl = std::get_if<ContextEditReplacementWire>(&wire.replacement);
  if (repl == nullptr) {
    rec.omit = true;
    return rec;
  }
  rec.omit = false;
  if (!repl->content.has_value()) {
    return rec;
  }
  if (auto minified = MinifyValidJson(repl->content->str)) {
    rec.replacement_raw_json = std::move(*minified);
  }
  ContentValueWire parsed_content;
  if (glz::read<kWireReadOpts>(parsed_content, repl->content->str)) {
    return rec;
  }
  DecodeContentValue(parsed_content, rec.replacement_text,
                     rec.replacement_blocks, rec.replacement_is_array);
  const auto* blocks =
      std::get_if<std::vector<ContentBlockWire>>(&parsed_content);
  if (blocks == nullptr) {
    return rec;
  }
  bool has_assistant_specific = false;
  std::vector<pike::ai::AssistantBlock> ablocks;
  for (const ContentBlockWire& item : *blocks) {
    if (item.type == "text") {
      ablocks.push_back(pike::ai::TextBlock{
          .text = item.text.value_or(""),
          .signature = item.textSignature.value_or(""),
      });
    } else if (item.type == "thinking") {
      has_assistant_specific = true;
      ablocks.push_back(pike::ai::ThinkingBlock{
          .thinking = item.thinking.value_or(""),
          .signature = item.thinkingSignature.value_or(""),
      });
    } else if (item.type == "toolCall") {
      has_assistant_specific = true;
      ablocks.push_back(pike::ai::ToolUseBlock{
          .id = item.id.value_or(""),
          .name = item.name.value_or(""),
          .input_json = DecodeToolCallArguments(item.arguments),
      });
    }
  }
  if (has_assistant_specific) {
    rec.replacement_assistant_blocks = std::move(ablocks);
  }
  return rec;
}

ConversationRecord ParseTypedNonMessageEntry(std::string_view type,
                                             std::string_view raw_line) {
  if (type == "model_change") {
    ModelChangeEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      return ModelChangeRecord{
          .provider = std::move(wire.provider),
          .model_id = std::move(wire.modelId),
      };
    }
  } else if (type == "thinking_level_change") {
    ThinkingLevelChangeEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      return ThinkingLevelChangeRecord{
          .thinking_level = std::move(wire.thinkingLevel),
      };
    }
  } else if (type == "usage") {
    UsageEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      UsageRecord rec;
      rec.kind = std::move(wire.kind);
      rec.provider = std::move(wire.provider);
      rec.model = std::move(wire.model);
      rec.usage = wire.usage.has_value() ? FromTokenUsageWire(*wire.usage)
                                         : pike::ai::TokenUsage{};
      rec.note = wire.note.value_or("");
      return rec;
    }
  } else if (type == "compaction") {
    CompactionEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      CompactionBoundaryRecord rec;
      rec.summary = std::move(wire.summary);
      rec.first_kept_record_id = std::move(wire.firstKeptEntryId);
      rec.tokens_before = wire.tokensBefore;
      rec.from_hook = wire.fromHook.value_or(false);
      if (wire.usage.has_value()) {
        rec.usage = FromTokenUsageWire(*wire.usage);
      }
      rec.details_json = ExtractRawNonNull(wire.details);
      if (wire.systemMessage.has_value()) {
        rec.system_message = FromSystemMessageWire(*wire.systemMessage);
      }
      return rec;
    }
  } else if (type == "context_edit") {
    ContextEditEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      return FromContextEditWire(wire);
    }
  } else if (type == "branch_summary") {
    BranchSummaryEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      BranchSummaryRecord rec;
      rec.source_record_id = std::move(wire.fromId);
      rec.summary = std::move(wire.summary);
      rec.from_hook = wire.fromHook.value_or(false);
      if (wire.usage.has_value()) {
        rec.usage = FromTokenUsageWire(*wire.usage);
      }
      rec.details_json = ExtractRawNonNull(wire.details);
      return rec;
    }
  } else if (type == "label") {
    LabelEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      LabelRecord rec;
      rec.target_id = std::move(wire.targetId);
      if (const auto* lbl = std::get_if<std::string>(&wire.label)) {
        rec.label = *lbl;
      }
      return rec;
    }
  } else if (type == "session_info") {
    SessionInfoEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      return SessionInfoRecord{.name = std::move(wire.name)};
    }
  } else if (type == "custom") {
    CustomEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      CustomEntryRecord rec;
      rec.custom_type = std::move(wire.customType);
      rec.data_json = ExtractRawNonNull(wire.data);
      return rec;
    }
  } else if (type == "custom_message") {
    CustomMessageEntryWire wire;
    if (!glz::read<kWireReadOpts>(wire, raw_line)) {
      return FromCustomMessageWire(wire);
    }
  }

  return UnknownEntryRecord{.entry_type = std::string{type},
                            .raw_json = std::string{raw_line}};
}

ConversationRecord ParseEntryLine(std::string_view type,
                                  std::string_view raw_line,
                                  std::int64_t entry_created_ms) {
  if (type == "message") {
    return ParseMessageEntry(raw_line, entry_created_ms);
  }
  return ParseTypedNonMessageEntry(type, raw_line);
}

// ---- Graph validation, compaction counts, summary ------------------------

// Validates parent links contain no cycle (3-color DFS).
Status ValidateNoParentCycle(std::string_view session_id,
                             const std::vector<StoredRecord>& records) {
  std::unordered_map<std::string_view, std::size_t> by_id;
  by_id.reserve(records.size());
  for (std::size_t i = 0; i < records.size(); ++i) {
    by_id.emplace(records[i].id, i);
  }
  // 0 = unvisited, 1 = visiting, 2 = visited.
  std::vector<std::uint8_t> color(records.size(), 0);
  for (std::size_t start = 0; start < records.size(); ++start) {
    if (color[start] != 0) {
      continue;
    }
    std::vector<std::size_t> stack;
    std::size_t cur = start;
    while (true) {
      if (color[cur] == 1) {
        return Fail(ErrorCode::kParseError,
                    "session '" + std::string{session_id} +
                        "' contains a parent cycle involving record '" +
                        records[cur].id + "'");
      }
      if (color[cur] == 2) {
        break;
      }
      color[cur] = 1;
      stack.push_back(cur);
      const std::string& parent = records[cur].parent_id;
      if (parent.empty()) {
        break;
      }
      const auto it = by_id.find(parent);
      if (it == by_id.end()) {
        break;
      }
      cur = it->second;
    }
    for (const std::size_t idx : stack) {
      color[idx] = 2;
    }
  }
  return Ok();
}

std::size_t FindAncestorIndex(const std::vector<StoredRecord>& records,
                              const std::vector<std::size_t>& ancestors,
                              std::size_t limit, std::string_view target_id,
                              std::size_t fallback) {
  if (target_id.empty()) {
    return fallback;
  }
  for (std::size_t j = 0; j < limit; ++j) {
    if (records[ancestors[j]].id == target_id) {
      return j;
    }
  }
  return fallback;
}

void PopulateCompactionEntry(
    std::vector<StoredRecord>& records, std::size_t idx,
    const std::unordered_map<std::string_view, std::size_t>& by_id) {
  auto* comp = std::get_if<CompactionBoundaryRecord>(&records[idx].record);
  if (comp == nullptr) {
    return;
  }
  std::vector<std::size_t> ancestors;
  std::string_view cur = records[idx].parent_id;
  while (!cur.empty() && ancestors.size() < records.size()) {
    const auto it = by_id.find(cur);
    if (it == by_id.end()) {
      break;
    }
    ancestors.push_back(it->second);
    cur = records[it->second].parent_id;
  }
  std::reverse(ancestors.begin(), ancestors.end());

  std::size_t span_start = 0;
  for (std::size_t a = ancestors.size(); a > 0; --a) {
    const auto* prev = std::get_if<CompactionBoundaryRecord>(
        &records[ancestors[a - 1]].record);
    if (prev == nullptr) {
      continue;
    }
    const std::size_t prev_idx = a - 1;
    span_start = prev->first_kept_record_id == records[ancestors[prev_idx]].id
                     ? prev_idx
                     : FindAncestorIndex(records, ancestors, prev_idx,
                                         prev->first_kept_record_id, prev_idx);
    break;
  }

  const std::size_t cut =
      comp->first_kept_record_id == records[idx].id
          ? ancestors.size()
          : FindAncestorIndex(records, ancestors, ancestors.size(),
                              comp->first_kept_record_id, ancestors.size());
  comp->kept_record_count = ancestors.size() - cut;
  std::size_t compacted = 0;
  for (std::size_t j = span_start; j < cut; ++j) {
    if (IsVisibleContent(records[ancestors[j]].record)) {
      ++compacted;
    }
  }
  comp->compacted_record_count = compacted;
}

void PopulateCompactionCounts(std::vector<StoredRecord>& records) {
  std::unordered_map<std::string_view, std::size_t> by_id;
  by_id.reserve(records.size());
  for (std::size_t i = 0; i < records.size(); ++i) {
    by_id.emplace(records[i].id, i);
  }
  for (std::size_t idx = 0; idx < records.size(); ++idx) {
    PopulateCompactionEntry(records, idx, by_id);
  }
}

SessionSummary BuildSessionSummary(const SessionHeader& header,
                                   const std::string& file_path,
                                   const std::vector<StoredRecord>& records) {
  SessionSummary summary;
  summary.session_id = header.id;
  summary.path = file_path;
  summary.cwd = header.cwd;
  summary.parent_session_path = header.parent_session;
  summary.created_ms = ParseIsoTimestampMs(header.timestamp).value_or(0);
  summary.record_count = records.size();
  if (!records.empty()) {
    summary.active_record_id = records.back().id;
  }

  std::int64_t last_activity_ms = 0;
  for (const StoredRecord& stored : records) {
    if (const auto* info = std::get_if<SessionInfoRecord>(&stored.record)) {
      if (info->name.has_value()) {
        summary.name = SanitizeSessionName(*info->name);
      } else {
        summary.name.clear();
      }
    }
    const bool is_message =
        std::holds_alternative<SystemMessageRecord>(stored.record) ||
        std::holds_alternative<UserPromptRecord>(stored.record) ||
        std::holds_alternative<AssistantTurnRecord>(stored.record) ||
        std::holds_alternative<ToolExecutionRecord>(stored.record) ||
        std::holds_alternative<UserBashRecord>(stored.record);
    if (is_message) {
      ++summary.message_count;
    }
    if (const auto* user = std::get_if<UserPromptRecord>(&stored.record)) {
      const std::int64_t t =
          user->timestamp_ms > 0 ? user->timestamp_ms : stored.created_ms;
      last_activity_ms = std::max(last_activity_ms, t);
      if (summary.first_message.empty() && !user->text.empty()) {
        summary.first_message = user->text;
      }
    } else if (const auto* asst =
                   std::get_if<AssistantTurnRecord>(&stored.record)) {
      const std::int64_t t =
          asst->timestamp_ms > 0 ? asst->timestamp_ms : stored.created_ms;
      last_activity_ms = std::max(last_activity_ms, t);
    } else if (stored.created_ms > 0) {
      last_activity_ms = std::max(last_activity_ms, stored.created_ms);
    }
  }
  summary.updated_ms = last_activity_ms > 0
                           ? last_activity_ms
                           : (summary.created_ms > 0 ? summary.created_ms
                                                     : FileMtimeMs(file_path));
  summary.title = !summary.name.empty() ? summary.name : summary.first_message;
  return summary;
}

}  // namespace

std::optional<SessionHeader> ReadSessionHeaderFast(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return std::nullopt;
  }
  std::string pending;
  char buf[4096];
  std::size_t scanned = 0;
  while (scanned < kMaxHeaderScanBytes) {
    const std::size_t to_read =
        std::min<std::size_t>(sizeof(buf), kMaxHeaderScanBytes - scanned);
    const ssize_t n = ::read(fd, buf, to_read);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (n == 0) {
      break;
    }
    scanned += static_cast<std::size_t>(n);
    pending.append(buf, static_cast<std::size_t>(n));

    std::size_t start = 0;
    while (true) {
      const std::size_t nl = pending.find('\n', start);
      if (nl == std::string::npos) {
        break;
      }
      const std::string line =
          TrimWhitespace(std::string_view{pending}.substr(start, nl - start));
      start = nl + 1;
      if (line.empty() || !IsValidJsonObject(line)) {
        continue;  // Skip blank/malformed lines before header, matching pi.
      }
      auto result = ParseHeaderLine(line);
      ::close(fd);
      return result;
    }
    pending.erase(0, start);
  }
  ::close(fd);
  const std::string line = TrimWhitespace(pending);
  if (!line.empty() && IsValidJsonObject(line)) {
    return ParseHeaderLine(line);
  }
  return std::nullopt;
}

Result<SessionSnapshot> ParseSessionFileContent(const std::string& file_path,
                                                std::string_view content) {
  std::optional<SessionHeader> header;
  std::vector<StoredRecord> records;
  std::unordered_set<std::string> seen_ids;

  std::size_t pos = 0;
  std::int64_t seq = 0;
  bool seen_any_json = false;

  while (pos <= content.size()) {
    const std::size_t nl = content.find('\n', pos);
    const std::string_view raw_slice = nl == std::string_view::npos
                                           ? content.substr(pos)
                                           : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() + 1 : nl + 1;

    const std::string trimmed = TrimWhitespace(raw_slice);
    if (trimmed.empty() || !IsValidJsonObject(trimmed)) {
      // Malformed lines are skipped unless the entire file has no header.
      continue;
    }
    seen_any_json = true;
    if (!header.has_value()) {
      header = ParseHeaderLine(trimmed);
      if (!header.has_value()) {
        return Fail(ErrorCode::kParseError,
                    "session file is not a valid pi v3 session: " + file_path);
      }
      continue;
    }

    EntryEnvelopeWire env;
    if (glz::read<kWireReadOpts>(env, trimmed)) {
      // Preserve unreadable envelopes losslessly as unknown entries.
      env = EntryEnvelopeWire{};
    }
    const std::int64_t created_ms =
        ParseIsoTimestampMs(env.timestamp).value_or(0);
    std::string id = std::move(env.id);
    if (id.empty()) {
      id = AllocateShortId(seen_ids);
    }
    std::string parent_id;
    if (const auto* pid = std::get_if<std::string>(&env.parentId)) {
      parent_id = *pid;
    }
    seen_ids.insert(id);

    StoredRecord stored;
    stored.id = std::move(id);
    stored.parent_id = std::move(parent_id);
    stored.seq = ++seq;
    stored.created_ms = created_ms;
    stored.timestamp = env.timestamp;
    stored.record = ParseEntryLine(env.type, trimmed, created_ms);
    records.push_back(std::move(stored));
  }

  if (!header.has_value()) {
    if (!seen_any_json &&
        content.find_first_not_of(" \t\r\n") == std::string_view::npos) {
      return Fail(ErrorCode::kParseError,
                  "session file is empty: " + file_path);
    }
    return Fail(ErrorCode::kParseError,
                "session file is not a valid pi v3 session: " + file_path);
  }

  PIKE_TRY(ValidateNoParentCycle(header->id, records));
  PopulateCompactionCounts(records);
  SessionSummary summary = BuildSessionSummary(*header, file_path, records);

  return SessionSnapshot{
      .header = std::move(*header),
      .summary = std::move(summary),
      .records = std::move(records),
  };
}

std::optional<SessionSummary> SummarizeSessionFile(const std::string& path) {
  auto content = ReadEntireFile(path);
  if (!content.has_value()) {
    return std::nullopt;
  }
  auto parsed = ParseSessionFileContent(path, *content);
  if (!parsed.has_value()) {
    return std::nullopt;
  }
  return std::move(parsed->summary);
}

}  // namespace pike::session::detail
