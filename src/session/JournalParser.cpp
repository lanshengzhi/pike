#include "JournalCodec.hpp"

#include "ContextWindow.hpp"
#include "GeneratedId.hpp"
#include "JournalInternal.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cerrno>
#include <cmath>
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

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
constexpr std::size_t kMaxHeaderScanBytes =
    std::size_t{1024} * std::size_t{1024};

// ---- Low-level glz::generic helpers --------------------------------------

const glz::generic* FindField(const glz::generic& obj, std::string_view key) {
  if (!obj.is_object()) {
    return nullptr;
  }
  const auto& map = obj.get_object();
  const auto it = map.find(key);
  return it == map.end() ? nullptr : &it->second;
}

std::optional<std::string> GetString(const glz::generic& obj,
                                     std::string_view key) {
  const auto* field = FindField(obj, key);
  if (field == nullptr || !field->is_string()) {
    return std::nullopt;
  }
  return field->get<std::string>();
}

std::optional<bool> GetBool(const glz::generic& obj, std::string_view key) {
  const auto* field = FindField(obj, key);
  if (field == nullptr || !field->is_boolean()) {
    return std::nullopt;
  }
  return field->get<bool>();
}

std::optional<std::int64_t> GetInt64(const glz::generic& obj,
                                     std::string_view key) {
  const auto* field = FindField(obj, key);
  if (field == nullptr || !field->is_number()) {
    return std::nullopt;
  }
  const double v = field->get<double>();
  if (!std::isfinite(v)) {
    return std::nullopt;
  }
  return static_cast<std::int64_t>(v);
}

std::optional<double> GetDouble(const glz::generic& obj, std::string_view key) {
  const auto* field = FindField(obj, key);
  if (field == nullptr || !field->is_number()) {
    return std::nullopt;
  }
  const double v = field->get<double>();
  if (!std::isfinite(v)) {
    return std::nullopt;
  }
  return v;
}

std::string DumpGeneric(const glz::generic& node) {
  auto dumped = node.dump();
  return dumped ? std::move(*dumped) : std::string{};
}

// ---- Usage / ContentBlock / SystemMessage JSON decoders ------------------

std::optional<pike::ai::TokenUsage> ParseUsageJson(const glz::generic* node) {
  if (node == nullptr || !node->is_object()) {
    return std::nullopt;
  }
  pike::ai::TokenUsage usage;
  usage.input = GetInt64(*node, "input").value_or(0);
  usage.output = GetInt64(*node, "output").value_or(0);
  usage.cache_read = GetInt64(*node, "cacheRead").value_or(0);
  usage.cache_write = GetInt64(*node, "cacheWrite").value_or(0);
  usage.cache_write_1h = GetInt64(*node, "cacheWrite1h");
  usage.reasoning = GetInt64(*node, "reasoning");
  usage.total_tokens = GetInt64(*node, "totalTokens")
                           .value_or(usage.input + usage.output +
                                     usage.cache_read + usage.cache_write);
  if (const auto* cost = FindField(*node, "cost");
      cost != nullptr && cost->is_object()) {
    pike::ai::TokenCost tc;
    tc.input = GetDouble(*cost, "input").value_or(0.0);
    tc.output = GetDouble(*cost, "output").value_or(0.0);
    tc.cache_read = GetDouble(*cost, "cacheRead").value_or(0.0);
    tc.cache_write = GetDouble(*cost, "cacheWrite").value_or(0.0);
    tc.total = GetDouble(*cost, "total").value_or(0.0);
    tc.total_from_provider =
        GetBool(*cost, "totalFromProvider").value_or(false);
    usage.cost = tc;
  }
  return usage;
}

void ParseContentField(const glz::generic* content_node, std::string& out_text,
                       std::vector<pike::ai::ContentBlock>& out_blocks,
                       bool& out_is_array) {
  out_text.clear();
  out_blocks.clear();
  out_is_array = false;
  if (content_node == nullptr || content_node->is_null()) {
    return;
  }
  if (content_node->is_string()) {
    out_text = content_node->get<std::string>();
    return;
  }
  if (!content_node->is_array()) {
    return;
  }
  out_is_array = true;
  bool first_text = true;
  for (const glz::generic& item : content_node->get_array()) {
    if (!item.is_object()) {
      continue;
    }
    const std::string type = GetString(item, "type").value_or("");
    if (type == "text") {
      pike::ai::TextBlock tb;
      tb.text = GetString(item, "text").value_or("");
      tb.signature = GetString(item, "textSignature").value_or("");
      if (!first_text) {
        out_text += '\n';
      }
      out_text += tb.text;
      first_text = false;
      out_blocks.push_back(std::move(tb));
    } else if (type == "image") {
      pike::ai::ImageBlock ib;
      ib.data = GetString(item, "data").value_or("");
      ib.mime_type = GetString(item, "mimeType").value_or("");
      out_blocks.push_back(std::move(ib));
    }
  }
}

std::string ParseSystemContent(const glz::generic* content) {
  if (content == nullptr) {
    return {};
  }
  if (content->is_string()) {
    return content->get<std::string>();
  }
  if (!content->is_array()) {
    return {};
  }
  std::string out;
  bool first = true;
  for (const glz::generic& block : content->get_array()) {
    if (block.is_object() && GetString(block, "type") == "text") {
      if (!first) {
        out += '\n';
      }
      out += GetString(block, "text").value_or("");
      first = false;
    }
  }
  return out;
}

void ParseSystemSections(const glz::generic* sections,
                         std::vector<SystemSectionDelta>& out) {
  if (sections == nullptr || !sections->is_object()) {
    return;
  }
  for (const auto& [name, val] : sections->get_object()) {
    if (val.is_null()) {
      out.push_back(SystemSectionDelta{.name = name, .value = std::nullopt});
    } else if (val.is_string()) {
      out.push_back(
          SystemSectionDelta{.name = name, .value = val.get<std::string>()});
    }
  }
}

void ParseSystemToolsAdded(const glz::generic* added,
                           std::vector<pike::ai::ToolSchema>& out) {
  if (added == nullptr || !added->is_array()) {
    return;
  }
  for (const glz::generic& item : added->get_array()) {
    if (!item.is_object()) {
      continue;
    }
    pike::ai::ToolSchema schema;
    schema.name = GetString(item, "name").value_or("");
    schema.description = GetString(item, "description").value_or("");
    if (const auto* params = FindField(item, "parameters")) {
      schema.parameters_json = DumpGeneric(*params);
    }
    if (!schema.name.empty()) {
      out.push_back(std::move(schema));
    }
  }
}

void ParseSystemToolsRemoved(const glz::generic* removed,
                             std::vector<std::string>& out) {
  if (removed == nullptr || !removed->is_array()) {
    return;
  }
  for (const glz::generic& item : removed->get_array()) {
    if (item.is_object()) {
      if (auto name = GetString(item, "name");
          name.has_value() && !name->empty()) {
        out.push_back(std::move(*name));
      }
    } else if (item.is_string() && !item.get<std::string>().empty()) {
      out.push_back(item.get<std::string>());
    }
  }
}

SystemMessageRecord ParseSystemMessageObject(const glz::generic& msg) {
  SystemMessageRecord sys;
  sys.content = ParseSystemContent(FindField(msg, "content"));
  ParseSystemSections(FindField(msg, "sections"), sys.sections);
  ParseSystemToolsAdded(FindField(msg, "toolsAdded"), sys.tools_added);
  ParseSystemToolsRemoved(FindField(msg, "toolsRemoved"), sys.tools_removed);
  sys.timestamp_ms = GetInt64(msg, "timestamp").value_or(0);
  return sys;
}

// ---- JSONL v3 deserialization --------------------------------------------

std::optional<SessionHeader> ParseHeaderObject(const glz::generic& doc) {
  if (!doc.is_object()) {
    return std::nullopt;
  }
  if (GetString(doc, "type") != "session") {
    return std::nullopt;
  }
  auto id = GetString(doc, "id");
  if (!id.has_value() || id->empty()) {
    return std::nullopt;
  }
  SessionHeader header;
  header.version = static_cast<int>(GetInt64(doc, "version").value_or(1));
  header.id = std::move(*id);
  header.timestamp = GetString(doc, "timestamp").value_or("");
  header.cwd = GetString(doc, "cwd").value_or("");
  header.parent_session = GetString(doc, "parentSession").value_or("");
  return header;
}

AssistantTurnRecord ParseAssistantMessage(const glz::generic& msg,
                                          std::int64_t entry_created_ms) {
  AssistantTurnRecord rec;
  if (const auto* content = FindField(msg, "content");
      content != nullptr && content->is_array()) {
    for (const glz::generic& block : content->get_array()) {
      if (!block.is_object()) {
        continue;
      }
      const std::string btype = GetString(block, "type").value_or("");
      if (btype == "text") {
        rec.text += GetString(block, "text").value_or("");
        if (auto sig = GetString(block, "textSignature");
            sig.has_value() && !sig->empty()) {
          rec.text_signature += *sig;
        }
      } else if (btype == "thinking") {
        rec.reasoning += GetString(block, "thinking").value_or("");
        if (auto sig = GetString(block, "thinkingSignature");
            sig.has_value() && !sig->empty()) {
          rec.reasoning_signature += *sig;
        }
      } else if (btype == "toolCall") {
        ToolCallRecord call;
        call.id = GetString(block, "id").value_or("");
        call.name = GetString(block, "name").value_or("");
        if (const auto* args = FindField(block, "arguments")) {
          call.arguments =
              args->is_string() ? args->get<std::string>() : DumpGeneric(*args);
        }
        call.thought_signature =
            GetString(block, "thoughtSignature").value_or("");
        call.tool_namespace = GetString(block, "namespace").value_or("");
        rec.tool_calls.push_back(std::move(call));
      }
    }
  } else if (content != nullptr && content->is_string()) {
    rec.text = content->get<std::string>();
  }
  rec.api = GetString(msg, "api").value_or("");
  rec.provider = GetString(msg, "provider").value_or("");
  rec.model = GetString(msg, "model").value_or("");
  rec.usage = ParseUsageJson(FindField(msg, "usage"));
  rec.stop_reason = GetString(msg, "stopReason").value_or("stop");
  rec.error_message = GetString(msg, "errorMessage").value_or("");
  rec.timestamp_ms = GetInt64(msg, "timestamp").value_or(entry_created_ms);
  return rec;
}

ToolExecutionRecord ParseToolResultMessage(const glz::generic& msg,
                                           std::int64_t entry_created_ms) {
  ToolExecutionRecord rec;
  rec.tool_call_id = GetString(msg, "toolCallId").value_or("");
  rec.tool_name = GetString(msg, "toolName").value_or("");
  bool is_array = false;
  ParseContentField(FindField(msg, "content"), rec.content, rec.content_blocks,
                    is_array);
  const bool has_image =
      std::any_of(rec.content_blocks.begin(), rec.content_blocks.end(),
                  [](const pike::ai::ContentBlock& b) {
                    return std::holds_alternative<pike::ai::ImageBlock>(b);
                  });
  if (!has_image) {
    rec.content_blocks.clear();
  }
  rec.success = !GetBool(msg, "isError").value_or(false);
  rec.timestamp_ms = GetInt64(msg, "timestamp").value_or(entry_created_ms);
  if (const auto* details = FindField(msg, "details");
      details != nullptr && !details->is_null()) {
    bool pike_only_details = false;
    if (details->is_object()) {
      if (const auto* pike_meta = FindField(*details, "pike");
          pike_meta != nullptr && pike_meta->is_object()) {
        rec.arguments_json =
            GetString(*pike_meta, "argumentsJson").value_or("");
        rec.error_code = GetString(*pike_meta, "errorCode").value_or("");
        rec.error_message = GetString(*pike_meta, "errorMessage").value_or("");
        if (details->get_object().size() == 1) {
          pike_only_details = true;
        }
      }
    }
    if (!pike_only_details) {
      rec.details_json = DumpGeneric(*details);
    }
  }
  return rec;
}

UserBashRecord ParseBashExecutionMessage(const glz::generic& msg,
                                         std::int64_t entry_created_ms) {
  UserBashRecord rec;
  rec.command = GetString(msg, "command").value_or("");
  rec.output = GetString(msg, "output").value_or("");
  if (const auto code = GetInt64(msg, "exitCode"); code.has_value()) {
    rec.exit_code = static_cast<std::int32_t>(*code);
  } else {
    rec.exit_code = -1;
  }
  rec.cancelled = GetBool(msg, "cancelled").value_or(false);
  rec.truncated = GetBool(msg, "truncated").value_or(false);
  rec.full_output_path = GetString(msg, "fullOutputPath").value_or("");
  rec.exclude_from_context = GetBool(msg, "excludeFromContext").value_or(false);
  rec.success = !rec.cancelled && rec.exit_code == 0;
  rec.timestamp_ms = GetInt64(msg, "timestamp").value_or(entry_created_ms);
  return rec;
}

CustomMessageRecord ParseCustomMessageFields(const glz::generic& obj) {
  CustomMessageRecord rec;
  rec.custom_type = GetString(obj, "customType").value_or("");
  ParseContentField(FindField(obj, "content"), rec.content_text,
                    rec.content_blocks, rec.content_is_array);
  rec.display = GetBool(obj, "display").value_or(true);
  if (const auto* details = FindField(obj, "details");
      details != nullptr && !details->is_null()) {
    rec.details_json = DumpGeneric(*details);
  }
  return rec;
}

ConversationRecord ParseMessageEntry(const glz::generic& doc,
                                     std::string_view raw_line,
                                     std::int64_t entry_created_ms) {
  const auto* msg = FindField(doc, "message");
  if (msg == nullptr || !msg->is_object()) {
    return UnknownEntryRecord{.entry_type = "message",
                              .raw_json = std::string{raw_line}};
  }
  std::string role = GetString(*msg, "role").value_or("");
  if (role == "hookMessage") {
    role = "custom";  // v2 -> v3 migration
  }
  if (role == "system") {
    SystemMessageRecord sys = ParseSystemMessageObject(*msg);
    if (sys.timestamp_ms == 0) {
      sys.timestamp_ms = entry_created_ms;
    }
    return sys;
  }
  if (role == "user") {
    UserPromptRecord rec;
    bool is_array = false;
    ParseContentField(FindField(*msg, "content"), rec.text, rec.content_blocks,
                      is_array);
    const bool has_structured = std::any_of(
        rec.content_blocks.begin(), rec.content_blocks.end(),
        [](const pike::ai::ContentBlock& b) {
          if (std::holds_alternative<pike::ai::ImageBlock>(b)) {
            return true;
          }
          return !std::get<pike::ai::TextBlock>(b).signature.empty();
        });
    if (!has_structured) {
      rec.content_blocks.clear();
    }
    rec.timestamp_ms = GetInt64(*msg, "timestamp").value_or(entry_created_ms);
    return rec;
  }
  if (role == "assistant") {
    return ParseAssistantMessage(*msg, entry_created_ms);
  }
  if (role == "toolResult") {
    return ParseToolResultMessage(*msg, entry_created_ms);
  }
  if (role == "bashExecution") {
    return ParseBashExecutionMessage(*msg, entry_created_ms);
  }
  if (role == "custom") {
    return ParseCustomMessageFields(*msg);
  }
  return UnknownEntryRecord{.entry_type = "message:" + role,
                            .raw_json = std::string{raw_line}};
}

ContextEditRecord ParseContextEditEntry(const glz::generic& doc) {
  ContextEditRecord rec;
  rec.target_id = GetString(doc, "targetId").value_or("");
  const auto* repl = FindField(doc, "replacement");
  if (repl == nullptr || repl->is_null()) {
    rec.omit = true;
    return rec;
  }
  if (!repl->is_object()) {
    return rec;
  }
  rec.omit = false;
  const auto* content = FindField(*repl, "content");
  if (content == nullptr) {
    return rec;
  }
  ParseContentField(content, rec.replacement_text, rec.replacement_blocks,
                    rec.replacement_is_array);
  rec.replacement_raw_json = DumpGeneric(*content);
  if (!content->is_array()) {
    return rec;
  }
  bool has_assistant_specific = false;
  std::vector<pike::ai::AssistantBlock> ablocks;
  for (const glz::generic& item : content->get_array()) {
    if (!item.is_object()) {
      continue;
    }
    const std::string btype = GetString(item, "type").value_or("");
    if (btype == "text") {
      ablocks.push_back(pike::ai::TextBlock{
          .text = GetString(item, "text").value_or(""),
          .signature = GetString(item, "textSignature").value_or(""),
      });
    } else if (btype == "thinking") {
      has_assistant_specific = true;
      ablocks.push_back(pike::ai::ThinkingBlock{
          .thinking = GetString(item, "thinking").value_or(""),
          .signature = GetString(item, "thinkingSignature").value_or(""),
      });
    } else if (btype == "toolCall") {
      has_assistant_specific = true;
      ToolCallRecord call;
      call.id = GetString(item, "id").value_or("");
      call.name = GetString(item, "name").value_or("");
      if (const auto* args = FindField(item, "arguments")) {
        call.arguments =
            args->is_string() ? args->get<std::string>() : DumpGeneric(*args);
      }
      call.thought_signature = GetString(item, "thoughtSignature").value_or("");
      call.tool_namespace = GetString(item, "namespace").value_or("");
      ablocks.push_back(pike::ai::ToolUseBlock{
          .id = call.id,
          .name = call.name,
          .input_json = call.arguments,
      });
      rec.replacement_tool_calls.push_back(std::move(call));
    }
  }
  if (has_assistant_specific) {
    rec.replacement_assistant_blocks = std::move(ablocks);
  }
  return rec;
}

ConversationRecord ParseEntryObject(const glz::generic& doc,
                                    std::string_view raw_line,
                                    std::int64_t entry_created_ms) {
  const std::string type = GetString(doc, "type").value_or("");

  if (type == "message") {
    return ParseMessageEntry(doc, raw_line, entry_created_ms);
  }
  if (type == "model_change") {
    return ModelChangeRecord{
        .provider = GetString(doc, "provider").value_or(""),
        .model_id = GetString(doc, "modelId").value_or(""),
    };
  }
  if (type == "thinking_level_change") {
    return ThinkingLevelChangeRecord{
        .thinking_level = GetString(doc, "thinkingLevel").value_or("off"),
    };
  }
  if (type == "usage") {
    UsageRecord rec;
    rec.kind = GetString(doc, "kind").value_or("");
    rec.provider = GetString(doc, "provider").value_or("");
    rec.model = GetString(doc, "model").value_or("");
    rec.usage = ParseUsageJson(FindField(doc, "usage"))
                    .value_or(pike::ai::TokenUsage{});
    rec.note = GetString(doc, "note").value_or("");
    return rec;
  }
  if (type == "compaction") {
    CompactionBoundaryRecord rec;
    rec.summary = GetString(doc, "summary").value_or("");
    rec.first_kept_record_id = GetString(doc, "firstKeptEntryId").value_or("");
    rec.tokens_before = GetInt64(doc, "tokensBefore").value_or(0);
    rec.from_hook = GetBool(doc, "fromHook").value_or(false);
    rec.usage = ParseUsageJson(FindField(doc, "usage"));
    if (const auto* details = FindField(doc, "details");
        details != nullptr && !details->is_null()) {
      rec.details_json = DumpGeneric(*details);
    }
    if (const auto* sys = FindField(doc, "systemMessage");
        sys != nullptr && sys->is_object()) {
      rec.system_message = ParseSystemMessageObject(*sys);
    }
    return rec;
  }
  if (type == "context_edit") {
    return ParseContextEditEntry(doc);
  }
  if (type == "branch_summary") {
    BranchSummaryRecord rec;
    rec.source_record_id = GetString(doc, "fromId").value_or("");
    rec.summary = GetString(doc, "summary").value_or("");
    rec.from_hook = GetBool(doc, "fromHook").value_or(false);
    rec.usage = ParseUsageJson(FindField(doc, "usage"));
    if (const auto* details = FindField(doc, "details");
        details != nullptr && !details->is_null()) {
      rec.details_json = DumpGeneric(*details);
    }
    return rec;
  }
  if (type == "label") {
    LabelRecord rec;
    rec.target_id = GetString(doc, "targetId").value_or("");
    if (const auto* lbl = FindField(doc, "label");
        lbl != nullptr && lbl->is_string()) {
      rec.label = lbl->get<std::string>();
    }
    return rec;
  }
  if (type == "session_info") {
    SessionInfoRecord rec;
    if (const auto* name = FindField(doc, "name");
        name != nullptr && name->is_string()) {
      rec.name = name->get<std::string>();
    }
    return rec;
  }
  if (type == "custom") {
    CustomEntryRecord rec;
    rec.custom_type = GetString(doc, "customType").value_or("");
    if (const auto* data = FindField(doc, "data");
        data != nullptr && !data->is_null()) {
      rec.data_json = DumpGeneric(*data);
    }
    return rec;
  }
  if (type == "custom_message") {
    return ParseCustomMessageFields(doc);
  }

  return UnknownEntryRecord{.entry_type = type,
                            .raw_json = std::string{raw_line}};
}

// ---- Graph validation, compaction counts, v1 migration, summary ----------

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

void ApplyV1CompactionIndices(
    const std::vector<std::pair<std::size_t, std::int64_t>>& indices,
    std::vector<StoredRecord>& records) {
  for (const auto& [rec_idx, entry_idx] : indices) {
    // Entry index 0 is the header, so record index is entry_idx - 1.
    if (entry_idx > 0 &&
        static_cast<std::size_t>(entry_idx - 1) < records.size()) {
      if (auto* comp =
              std::get_if<CompactionBoundaryRecord>(&records[rec_idx].record)) {
        comp->first_kept_record_id =
            records[static_cast<std::size_t>(entry_idx - 1)].id;
      }
    }
  }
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
  std::optional<SessionHeader> result;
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
      if (line.empty()) {
        continue;
      }
      glz::generic doc{};
      if (glz::read<kReadOpts>(doc, line)) {
        continue;  // Skip malformed lines before header, matching pi.
      }
      result = ParseHeaderObject(doc);
      ::close(fd);
      return result;
    }
    pending.erase(0, start);
  }
  ::close(fd);
  const std::string line = TrimWhitespace(pending);
  if (!line.empty()) {
    glz::generic doc{};
    if (!glz::read<kReadOpts>(doc, line)) {
      return ParseHeaderObject(doc);
    }
  }
  return std::nullopt;
}

Result<SessionSnapshot> ParseSessionFileContent(const std::string& file_path,
                                                std::string_view content) {
  std::optional<SessionHeader> header;
  std::vector<StoredRecord> records;
  std::unordered_set<std::string> seen_ids;
  // Track v1 firstKeptEntryIndex fixups when migrating v1 -> v3 in memory.
  std::vector<std::pair<std::size_t, std::int64_t>> v1_compaction_indices;

  std::size_t pos = 0;
  std::int64_t seq = 0;
  std::string prev_v1_id;
  bool seen_any_json = false;

  while (pos <= content.size()) {
    const std::size_t nl = content.find('\n', pos);
    const std::string_view raw_slice = nl == std::string_view::npos
                                           ? content.substr(pos)
                                           : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() + 1 : nl + 1;

    const std::string trimmed = TrimWhitespace(raw_slice);
    if (trimmed.empty()) {
      continue;
    }
    glz::generic doc{};
    if (glz::read<kReadOpts>(doc, trimmed) || !doc.is_object()) {
      // Malformed lines are skipped unless the entire file has no header.
      continue;
    }
    seen_any_json = true;
    if (!header.has_value()) {
      header = ParseHeaderObject(doc);
      if (!header.has_value()) {
        return Fail(ErrorCode::kParseError,
                    "session file is not a valid pi session: " + file_path);
      }
      continue;
    }

    const std::string ts = GetString(doc, "timestamp").value_or("");
    const std::int64_t created_ms = ParseIsoTimestampMs(ts).value_or(0);

    std::string id = GetString(doc, "id").value_or("");
    if (id.empty()) {
      id = AllocateShortId(seen_ids);
    }
    std::string parent_id = GetString(doc, "parentId").value_or("");

    // In-memory v1 -> v2 migration when loading legacy pi v1 files.
    if (header->version < 2) {
      parent_id = prev_v1_id;
      prev_v1_id = id;
      if (GetString(doc, "type") == "compaction") {
        if (const auto idx = GetInt64(doc, "firstKeptEntryIndex");
            idx.has_value()) {
          v1_compaction_indices.emplace_back(records.size(), *idx);
        }
      }
    }
    seen_ids.insert(id);

    StoredRecord stored;
    stored.id = std::move(id);
    stored.parent_id = std::move(parent_id);
    stored.seq = ++seq;
    stored.created_ms = created_ms;
    stored.timestamp = ts;
    stored.record = ParseEntryObject(doc, trimmed, created_ms);
    records.push_back(std::move(stored));
  }

  if (!header.has_value()) {
    if (!seen_any_json &&
        content.find_first_not_of(" \t\r\n") == std::string_view::npos) {
      return Fail(ErrorCode::kParseError,
                  "session file is empty: " + file_path);
    }
    return Fail(ErrorCode::kParseError,
                "session file is not a valid pi session: " + file_path);
  }

  ApplyV1CompactionIndices(v1_compaction_indices, records);
  if (header->version < 3) {
    header->version = 3;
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
