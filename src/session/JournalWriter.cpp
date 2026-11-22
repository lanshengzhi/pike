#include "pike/session/JournalWriter.hpp"

#include "ContextWindow.hpp"
#include "GeneratedId.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/ConversationHistory.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
constexpr std::size_t kMaxHeaderScanBytes =
    std::size_t{1024} * std::size_t{1024};

// ---- Path & string utilities ---------------------------------------------

std::string CurrentWorkingDirectory() {
  std::error_code ec;
  const std::filesystem::path cwd = std::filesystem::current_path(ec);
  return ec ? std::string{} : cwd.string();
}

std::string ExpandTilde(std::string_view path) {
  if (path.empty() || path.front() != '~') {
    return std::string{path};
  }
  if (path.size() == 1 || path[1] == '/') {
    if (const char* home = std::getenv("HOME");
        home != nullptr && home[0] != '\0') {
      return std::string{home} + std::string{path.substr(1)};
    }
  }
  return std::string{path};
}

std::string NormalizePath(std::string_view raw,
                          std::string_view base_cwd = {}) {
  if (raw.empty()) {
    return {};
  }
  std::filesystem::path p{ExpandTilde(raw)};
  if (p.is_relative()) {
    if (!base_cwd.empty()) {
      p = std::filesystem::path{ExpandTilde(base_cwd)} / p;
    } else {
      std::error_code ec;
      const auto abs = std::filesystem::absolute(p, ec);
      if (!ec) {
        p = abs;
      }
    }
  }
  p = p.lexically_normal();
  std::string out = p.string();
  while (out.size() > 1 && out.back() == '/') {
    out.pop_back();
  }
  return out;
}

bool PathsEqual(std::string_view a, std::string_view b) {
  return NormalizePath(a) == NormalizePath(b);
}

std::string FileTimestamp(std::string_view iso_timestamp) {
  std::string out;
  out.reserve(iso_timestamp.size());
  for (const char c : iso_timestamp) {
    out.push_back((c == ':' || c == '.') ? '-' : c);
  }
  return out;
}

std::string TrimWhitespace(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' ||
                         text[begin] == '\r' || text[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return std::string{text.substr(begin, end - begin)};
}

std::string SanitizeSessionName(std::string_view name) {
  std::string out;
  out.reserve(name.size());
  bool prev_newline = false;
  for (const char c : name) {
    if (c == '\r' || c == '\n') {
      if (!prev_newline) {
        out.push_back(' ');
        prev_newline = true;
      }
    } else {
      out.push_back(c);
      prev_newline = false;
    }
  }
  return TrimWhitespace(out);
}

bool IsAsciiAlnum(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9');
}

// ---- Low-level JSON builders & glz::generic helpers ----------------------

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

// ---- Usage / ContentBlock / SystemMessage JSON codecs --------------------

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

// ---- Session Header & Entry JSONL v3 serialization -----------------------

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
      if (!first) out.push_back(',');
      out += "\"errorCode\":";
      AppendJsonString(out, value.error_code);
      first = false;
    }
    if (!value.error_message.empty()) {
      if (!first) out.push_back(',');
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
    out = DumpGeneric(parsed);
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

std::string SerializeEntryLine(std::string_view id, std::string_view parent_id,
                               std::string_view timestamp,
                               const ConversationRecord& record) {
  const std::int64_t fallback_ms =
      detail::ParseIsoTimestampMs(timestamp).value_or(detail::NowMs());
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

// ---- Low-level file I/O helpers ------------------------------------------

Status EnsureDirectory(const std::filesystem::path& dir) {
  if (dir.empty()) {
    return Ok();
  }
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    return Fail(ErrorCode::kIoError, "cannot create session directory '" +
                                         dir.string() + "': " + ec.message());
  }
  return Ok();
}

Status WriteAllFd(int fd, std::string_view data, std::string_view path) {
  std::size_t written = 0;
  while (written < data.size()) {
    const ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Fail(ErrorCode::kIoError, "failed writing session file '" +
                                           std::string{path} +
                                           "': " + std::strerror(errno));
    }
    written += static_cast<std::size_t>(n);
  }
  return Ok();
}

Status WriteNewFileExclusive(const std::string& path,
                             std::string_view content) {
  PIKE_TRY(EnsureDirectory(std::filesystem::path{path}.parent_path()));
  const int fd =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) {
    if (errno == EEXIST) {
      return Fail(ErrorCode::kAlreadyExists,
                  "session file already exists: " + path);
    }
    return Fail(ErrorCode::kIoError, "cannot create session file '" + path +
                                         "': " + std::strerror(errno));
  }
  const Status st = WriteAllFd(fd, content, path);
  ::close(fd);
  return st;
}

Status WriteFileTruncate(const std::string& path, std::string_view content) {
  PIKE_TRY(EnsureDirectory(std::filesystem::path{path}.parent_path()));
  const int fd =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Fail(ErrorCode::kIoError, "cannot write session file '" + path +
                                         "': " + std::strerror(errno));
  }
  const Status st = WriteAllFd(fd, content, path);
  ::close(fd);
  return st;
}

Status AppendLineToFile(const std::string& path, std::string_view line) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Fail(ErrorCode::kIoError, "cannot append to session file '" + path +
                                         "': " + std::strerror(errno));
  }
  std::string payload;
  payload.reserve(line.size() + 1);
  payload.append(line.data(), line.size());
  payload.push_back('\n');
  const Status st = WriteAllFd(fd, payload, path);
  ::close(fd);
  return st;
}

Result<std::string> ReadEntireFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) {
      return Fail(ErrorCode::kNotFound, "session file does not exist: " + path);
    }
    return Fail(ErrorCode::kIoError, "cannot open session file '" + path +
                                         "': " + std::strerror(errno));
  }
  std::string content;
  char buf[65536];
  while (true) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      content.append(buf, static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    const int err = errno;
    ::close(fd);
    return Fail(ErrorCode::kIoError, "cannot read session file '" + path +
                                         "': " + std::strerror(err));
  }
  ::close(fd);
  return content;
}

std::int64_t FileMtimeMs(const std::string& path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    return 0;
  }
  return static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000 +
         static_cast<std::int64_t>(st.st_mtim.tv_nsec) / 1'000'000;
}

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

std::string AllocateShortId(const std::unordered_set<std::string>& existing) {
  for (int attempt = 0; attempt < 100; ++attempt) {
    std::string candidate = detail::GenerateShortHexId();
    if (!existing.contains(candidate)) {
      return candidate;
    }
  }
  return detail::GenerateSessionId();
}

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
    if (detail::IsVisibleContent(records[ancestors[j]].record)) {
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
  summary.created_ms =
      detail::ParseIsoTimestampMs(header.timestamp).value_or(0);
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
    const std::int64_t created_ms = detail::ParseIsoTimestampMs(ts).value_or(0);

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

void SortSummaries(std::vector<SessionSummary>& summaries) {
  std::sort(summaries.begin(), summaries.end(),
            [](const SessionSummary& a, const SessionSummary& b) {
              if (a.updated_ms != b.updated_ms) {
                return a.updated_ms > b.updated_ms;
              }
              if (a.created_ms != b.created_ms) {
                return a.created_ms > b.created_ms;
              }
              return a.session_id < b.session_id;
            });
}

std::vector<SessionSummary> ScanSessionDirectory(
    const std::string& dir, std::string_view filter_cwd = {}) {
  std::vector<SessionSummary> summaries;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return summaries;
  }
  const std::string norm_filter =
      filter_cwd.empty() ? std::string{} : NormalizePath(filter_cwd);
  std::filesystem::directory_iterator it{
      dir, std::filesystem::directory_options::skip_permission_denied, ec};
  if (ec) {
    return summaries;
  }
  const std::filesystem::directory_iterator end{};
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    const std::filesystem::path p = it->path();
    if (p.extension() != ".jsonl") {
      continue;
    }
    if (auto summary = SummarizeSessionFile(p.string()); summary.has_value()) {
      if (!norm_filter.empty() && !summary->cwd.empty() &&
          !PathsEqual(summary->cwd, norm_filter)) {
        continue;
      }
      summaries.push_back(std::move(*summary));
    }
  }
  SortSummaries(summaries);
  return summaries;
}

// ---- HTML export helpers (self-contained, offline) -----------------------

std::string EscapeHtml(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&#39;";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::string Base64Encode(std::string_view input) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((input.size() + 2) / 3) * 4);
  std::size_t i = 0;
  while (i + 3 <= input.size()) {
    const std::uint32_t v =
        (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i]))
         << 16U) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 1]))
         << 8U) |
        static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 2]));
    out.push_back(kTable[(v >> 18U) & 0x3FU]);
    out.push_back(kTable[(v >> 12U) & 0x3FU]);
    out.push_back(kTable[(v >> 6U) & 0x3FU]);
    out.push_back(kTable[v & 0x3FU]);
    i += 3;
  }
  const std::size_t rem = input.size() - i;
  if (rem == 1) {
    const std::uint32_t v =
        static_cast<std::uint32_t>(static_cast<unsigned char>(input[i])) << 16U;
    out.push_back(kTable[(v >> 18U) & 0x3FU]);
    out.push_back(kTable[(v >> 12U) & 0x3FU]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    const std::uint32_t v =
        (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i]))
         << 16U) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(input[i + 1]))
         << 8U);
    out.push_back(kTable[(v >> 18U) & 0x3FU]);
    out.push_back(kTable[(v >> 12U) & 0x3FU]);
    out.push_back(kTable[(v >> 6U) & 0x3FU]);
    out.push_back('=');
  }
  return out;
}

void AppendAssistantHtml(std::string& html, const AssistantTurnRecord& rec) {
  html += "<div class=\"entry\"><div class=\"role role-assistant\">Assistant";
  if (!rec.model.empty()) {
    html += " (" + EscapeHtml(rec.model) + ")";
  }
  if (rec.stop_reason == "aborted" || rec.stop_reason == "error") {
    html += " [" + EscapeHtml(rec.stop_reason) + "]";
  }
  html += "</div>";
  if (!rec.reasoning.empty()) {
    html += "<details><summary>Thinking</summary><pre>";
    html += EscapeHtml(rec.reasoning);
    html += "</pre></details>";
  }
  if (!rec.text.empty()) {
    html += "<pre>" + EscapeHtml(rec.text) + "</pre>";
  }
  for (const ToolCallRecord& call : rec.tool_calls) {
    html += "<pre>toolCall: " + EscapeHtml(call.name) + "(" +
            EscapeHtml(call.arguments) + ")</pre>";
  }
  if (!rec.error_message.empty()) {
    html += "<pre>Error: " + EscapeHtml(rec.error_message) + "</pre>";
  }
  html += "</div>\n";
}

void AppendEntryHtml(std::string& html, const ConversationRecord& record) {
  std::visit(
      [&html](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          html += "<div class=\"entry\"><div class=\"role\">User</div><pre>";
          html += EscapeHtml(rec.text);
          html += "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          AppendAssistantHtml(html, rec);
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          html += "<div class=\"entry\"><div class=\"role role-tool\">Tool: " +
                  EscapeHtml(rec.tool_name) +
                  (rec.success ? " (ok)" : " (error)") + "</div><pre>" +
                  EscapeHtml(rec.content) + "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          html += "<div class=\"entry\"><div class=\"role role-bash\">Bash: " +
                  EscapeHtml(rec.command) + "</div><pre>" +
                  EscapeHtml(rec.output) + "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          html +=
              "<div class=\"entry\"><div class=\"role "
              "role-summary\">Compaction Summary</div><pre>" +
              EscapeHtml(rec.summary) + "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          html +=
              "<div class=\"entry\"><div class=\"role "
              "role-summary\">Branch Summary</div><pre>" +
              EscapeHtml(rec.summary) + "</pre></div>\n";
        } else if constexpr (std::is_same_v<T, CustomMessageRecord>) {
          if (rec.display) {
            html += "<div class=\"entry\"><div class=\"role\">" +
                    EscapeHtml(rec.custom_type) + "</div><pre>" +
                    EscapeHtml(rec.content_text) + "</pre></div>\n";
          }
        } else if constexpr (std::is_same_v<T, SystemMessageRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, ContextEditRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord> ||
                             std::is_same_v<T, CustomEntryRecord> ||
                             std::is_same_v<T, UnknownEntryRecord>) {
          // Metadata/state entries stay embedded in session-data payload.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

std::string RenderHtmlDocument(const SessionHeader& header,
                               const std::vector<HistoryEntry>& entries,
                               std::string_view leaf_id,
                               std::string_view system_prompt) {
  std::string session_data_json = "{\"header\":";
  session_data_json += SerializeHeaderLine(header);
  session_data_json += ",\"entries\":[";
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (i > 0) {
      session_data_json.push_back(',');
    }
    session_data_json +=
        SerializeEntryLine(entries[i].id, entries[i].parent_id,
                           entries[i].timestamp, entries[i].record);
  }
  session_data_json += "],\"leafId\":";
  if (leaf_id.empty()) {
    session_data_json += "null";
  } else {
    AppendJsonString(session_data_json, leaf_id);
  }
  if (!system_prompt.empty()) {
    session_data_json += ",\"systemPrompt\":";
    AppendJsonString(session_data_json, system_prompt);
  }
  session_data_json.push_back('}');

  std::string session_name;
  for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
    if (const auto* info = std::get_if<SessionInfoRecord>(&it->record)) {
      if (info->name.has_value()) {
        session_name = SanitizeSessionName(*info->name);
      }
      break;
    }
  }

  std::string html;
  html.reserve(4096 + entries.size() * 256);
  html +=
      "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n"
      "<meta charset=\"UTF-8\">\n"
      "<meta name=\"viewport\" content=\"width=device-width, "
      "initial-scale=1.0\">\n"
      "<title>Pike Session - ";
  html += EscapeHtml(session_name.empty() ? header.id : session_name);
  html +=
      "</title>\n"
      "<style>\n"
      "body{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;"
      "background:#18181e;color:#e6e6eb;margin:0;padding:24px;line-height:1.5;}"
      "\n"
      ".container{max-width:960px;margin:0 auto;}\n"
      ".header{border-bottom:1px solid #333;padding-bottom:12px;"
      "margin-bottom:20px;}\n"
      ".meta{color:#9a9aa6;font-size:0.9em;}\n"
      ".entry{background:#22222b;border:1px solid #323240;border-radius:6px;"
      "padding:12px 16px;margin-bottom:12px;}\n"
      ".role{font-weight:bold;color:#7cc7ff;margin-bottom:6px;}\n"
      ".role-assistant{color:#8be9a8;}\n"
      ".role-tool{color:#f2c97d;}\n"
      ".role-bash{color:#d5a6ff;}\n"
      ".role-summary{color:#ffb86c;}\n"
      "pre{white-space:pre-wrap;word-break:break-word;margin:6px 0 0 0;}\n"
      "</style>\n</head>\n<body>\n<div class=\"container\">\n<div "
      "class=\"header\">\n<h1>";
  html += EscapeHtml(session_name.empty() ? "Pike Session" : session_name);
  html += "</h1>\n<div class=\"meta\">ID: ";
  html += EscapeHtml(header.id);
  if (!header.cwd.empty()) {
    html += " &middot; CWD: ";
    html += EscapeHtml(header.cwd);
  }
  if (!header.timestamp.empty()) {
    html += " &middot; Created: ";
    html += EscapeHtml(header.timestamp);
  }
  if (!header.parent_session.empty()) {
    html += " &middot; Parent: ";
    html += EscapeHtml(header.parent_session);
  }
  html += "</div>\n</div>\n";

  for (const HistoryEntry& entry : entries) {
    AppendEntryHtml(html, entry.record);
  }

  html += "</div>\n<script id=\"session-data\" type=\"application/base64\">";
  html += Base64Encode(session_data_json);
  html += "</script>\n</body>\n</html>\n";
  return html;
}

}  // namespace

// ---- SessionDirectory public API -----------------------------------------

Result<std::string> DefaultAgentDir() {
  return pike::config::DefaultAgentDir();
}

std::string EncodeSessionCwd(std::string_view cwd) {
  std::string normalized;
  std::string_view stripped = cwd;
  if (cwd.find('\\') == std::string_view::npos &&
      cwd.find(':') == std::string_view::npos) {
    normalized = NormalizePath(cwd);
    stripped = normalized;
  }
  while (!stripped.empty() &&
         (stripped.front() == '/' || stripped.front() == '\\')) {
    stripped.remove_prefix(1);
  }
  while (!stripped.empty() &&
         (stripped.back() == '/' || stripped.back() == '\\')) {
    stripped.remove_suffix(1);
  }
  std::string encoded = "--";
  encoded.reserve(stripped.size() + 4);
  for (const char c : stripped) {
    encoded.push_back((c == '/' || c == '\\' || c == ':') ? '-' : c);
  }
  encoded += "--";
  return encoded;
}

Result<std::string> DefaultSessionsRootDir(std::string_view agent_dir) {
  std::string base;
  if (!agent_dir.empty()) {
    base = NormalizePath(agent_dir);
  } else {
    PIKE_ASSIGN_OR_RETURN(base, DefaultAgentDir());
  }
  return (std::filesystem::path{base} / "sessions").string();
}

Result<std::string> DefaultSessionDirForCwd(std::string_view cwd,
                                            std::string_view agent_dir) {
  const std::string resolved_cwd =
      cwd.empty() ? CurrentWorkingDirectory() : NormalizePath(cwd);
  if (resolved_cwd.empty()) {
    return Fail(ErrorCode::kIoError,
                "cannot resolve current working directory");
  }
  PIKE_ASSIGN_OR_RETURN(std::string sessions_root,
                        DefaultSessionsRootDir(agent_dir));
  return (std::filesystem::path{sessions_root} / EncodeSessionCwd(resolved_cwd))
      .string();
}

Result<std::string> ResolveSessionDir(std::string_view explicit_session_dir,
                                      std::string_view cwd) {
  if (!explicit_session_dir.empty()) {
    return NormalizePath(pike::config::ExpandTilde(explicit_session_dir));
  }
  if (const char* env = std::getenv("PIKE_SESSION_DIR");
      env != nullptr && env[0] != '\0') {
    return NormalizePath(pike::config::ExpandTilde(env));
  }
  if (const auto agent_dir = pike::config::DefaultAgentDir();
      agent_dir.has_value()) {
    const std::string resolved_cwd =
        cwd.empty() ? CurrentWorkingDirectory() : NormalizePath(cwd);
    if (const auto pre_dir =
            pike::config::ReadPreTrustSessionDir(resolved_cwd, *agent_dir);
        pre_dir.has_value() && !pre_dir->empty()) {
      return NormalizePath(*pre_dir);
    }
  }
  return DefaultSessionDirForCwd(cwd);
}

bool IsValidSessionId(std::string_view id) noexcept {
  if (id.empty()) {
    return false;
  }
  if (!IsAsciiAlnum(id.front()) || !IsAsciiAlnum(id.back())) {
    return false;
  }
  for (const char c : id) {
    if (!IsAsciiAlnum(c) && c != '-' && c != '_' && c != '.') {
      return false;
    }
  }
  return true;
}

namespace {

std::string ResolveCwdFilter(std::string_view dir, std::string_view cwd) {
  if (cwd.empty()) {
    return {};
  }
  const auto default_dir = DefaultSessionDirForCwd(cwd);
  if (!default_dir.has_value() || !PathsEqual(dir, *default_dir)) {
    return NormalizePath(cwd);
  }
  return {};
}

}  // namespace

Result<std::vector<SessionSummary>> ListPersistedSessions(
    std::string_view session_dir, std::string_view cwd) {
  PIKE_ASSIGN_OR_RETURN(std::string dir, ResolveSessionDir(session_dir, cwd));
  return ScanSessionDirectory(dir, ResolveCwdFilter(dir, cwd));
}

Result<std::vector<SessionSummary>> ListAllPersistedSessions(
    std::string_view session_dir) {
  if (!session_dir.empty()) {
    return ScanSessionDirectory(NormalizePath(session_dir));
  }
  if (const char* env = std::getenv("PIKE_SESSION_DIR");
      env != nullptr && env[0] != '\0') {
    return ScanSessionDirectory(NormalizePath(env));
  }
  PIKE_ASSIGN_OR_RETURN(std::string root, DefaultSessionsRootDir());
  std::vector<SessionSummary> all;
  std::error_code ec;
  if (!std::filesystem::is_directory(root, ec) || ec) {
    return all;
  }
  std::filesystem::directory_iterator it{
      root, std::filesystem::directory_options::skip_permission_denied, ec};
  if (ec) {
    return all;
  }
  const std::filesystem::directory_iterator end{};
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    std::error_code type_ec;
    if (it->is_directory(type_ec) || it->is_symlink(type_ec)) {
      auto sub = ScanSessionDirectory(it->path().string());
      all.insert(all.end(), std::make_move_iterator(sub.begin()),
                 std::make_move_iterator(sub.end()));
    }
  }
  SortSummaries(all);
  return all;
}

Result<std::optional<std::string>> FindSessionByExactId(
    std::string_view session_id, std::string_view cwd,
    std::string_view session_dir) {
  PIKE_ASSIGN_OR_RETURN(std::string dir, ResolveSessionDir(session_dir, cwd));
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return std::optional<std::string>{std::nullopt};
  }
  const std::string filter_cwd = ResolveCwdFilter(dir, cwd);
  std::filesystem::directory_iterator it{
      dir, std::filesystem::directory_options::skip_permission_denied, ec};
  if (ec) {
    return std::optional<std::string>{std::nullopt};
  }
  const std::filesystem::directory_iterator end{};
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    if (it->path().extension() != ".jsonl") {
      continue;
    }
    const std::string candidate = it->path().string();
    const auto header = ReadSessionHeaderFast(candidate);
    if (!header.has_value() || header->id != session_id) {
      continue;
    }
    if (!filter_cwd.empty() && !header->cwd.empty() &&
        !PathsEqual(header->cwd, filter_cwd)) {
      continue;
    }
    return std::optional<std::string>{candidate};
  }
  return std::optional<std::string>{std::nullopt};
}

Result<std::optional<std::string>> FindMostRecentSession(
    std::string_view cwd, std::string_view session_dir) {
  PIKE_ASSIGN_OR_RETURN(std::string dir, ResolveSessionDir(session_dir, cwd));
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec) || ec) {
    return std::optional<std::string>{std::nullopt};
  }
  const std::string filter_cwd = ResolveCwdFilter(dir, cwd);
  struct Candidate {
    std::string path;
    std::int64_t mtime_ms;
  };
  std::vector<Candidate> candidates;
  std::filesystem::directory_iterator it{
      dir, std::filesystem::directory_options::skip_permission_denied, ec};
  if (ec) {
    return std::optional<std::string>{std::nullopt};
  }
  const std::filesystem::directory_iterator end{};
  for (; it != end; it.increment(ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    if (it->path().extension() != ".jsonl") {
      continue;
    }
    const std::string p = it->path().string();
    candidates.push_back(Candidate{.path = p, .mtime_ms = FileMtimeMs(p)});
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) {
              if (a.mtime_ms != b.mtime_ms) {
                return a.mtime_ms > b.mtime_ms;
              }
              return a.path > b.path;
            });
  for (const Candidate& cand : candidates) {
    const auto header = ReadSessionHeaderFast(cand.path);
    if (!header.has_value()) {
      continue;
    }
    if (!filter_cwd.empty() && !header->cwd.empty() &&
        !PathsEqual(header->cwd, filter_cwd)) {
      continue;
    }
    return std::optional<std::string>{cand.path};
  }
  return std::optional<std::string>{std::nullopt};
}

Result<ResolvedSessionPath> ResolveSessionPath(std::string_view arg,
                                               std::string_view cwd,
                                               std::string_view session_dir) {
  if (arg.empty()) {
    return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
  }
  const std::string effective_cwd =
      cwd.empty() ? CurrentWorkingDirectory() : NormalizePath(cwd);

  if (arg.find('/') != std::string_view::npos ||
      arg.find('\\') != std::string_view::npos || arg.ends_with(".jsonl")) {
    return ResolvedSessionPath{
        .kind = ResolvedSessionPath::Kind::kPath,
        .path = NormalizePath(arg, effective_cwd),
    };
  }

  // Exact local match (header scan only).
  if (auto exact = FindSessionByExactId(arg, effective_cwd, session_dir);
      exact.has_value() && exact->has_value()) {
    return ResolvedSessionPath{
        .kind = ResolvedSessionPath::Kind::kLocal,
        .path = **exact,
        .cwd = effective_cwd,
    };
  }

  // Prefix match in local directory.
  if (auto local_sessions = ListPersistedSessions(session_dir, effective_cwd);
      local_sessions.has_value()) {
    for (const SessionSummary& s : *local_sessions) {
      if (s.session_id.starts_with(arg)) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kLocal,
            .path = s.path,
            .cwd = s.cwd,
        };
      }
    }
  }

  // Global search across all project session directories.
  if (auto all_sessions = ListAllPersistedSessions(session_dir);
      all_sessions.has_value()) {
    for (const SessionSummary& s : *all_sessions) {
      if (s.session_id == arg) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kGlobal,
            .path = s.path,
            .cwd = s.cwd,
        };
      }
    }
    for (const SessionSummary& s : *all_sessions) {
      if (s.session_id.starts_with(arg)) {
        return ResolvedSessionPath{
            .kind = ResolvedSessionPath::Kind::kGlobal,
            .path = s.path,
            .cwd = s.cwd,
        };
      }
    }
  }

  return ResolvedSessionPath{.kind = ResolvedSessionPath::Kind::kNotFound};
}

// ---- JournalWriter implementation ----------------------------------------

struct JournalWriter::Impl {
  struct TrackedSession {
    SessionHeader header{};
    std::string file_path{};
    bool flushed{false};
    std::unordered_set<std::string> entry_ids{};
    std::vector<StoredRecord> memory_records{};
  };

  std::string session_dir{};
  std::string cwd{};
  bool persisted{true};
  std::unordered_map<std::string, TrackedSession> sessions{};

  TrackedSession* FindTracked(std::string_view session_id) {
    const auto it = sessions.find(std::string{session_id});
    return it == sessions.end() ? nullptr : &it->second;
  }

  const TrackedSession* FindTracked(std::string_view session_id) const {
    const auto it = sessions.find(std::string{session_id});
    return it == sessions.end() ? nullptr : &it->second;
  }

  std::string MakeSessionFilePath(std::string_view session_id,
                                  std::string_view iso_timestamp) const {
    if (!persisted || session_dir.empty()) {
      return {};
    }
    return (std::filesystem::path{session_dir} /
            (FileTimestamp(iso_timestamp) + "_" + std::string{session_id} +
             ".jsonl"))
        .string();
  }
};

JournalWriter::JournalWriter(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

JournalWriter::JournalWriter(JournalWriter&&) noexcept = default;
JournalWriter& JournalWriter::operator=(JournalWriter&&) noexcept = default;
JournalWriter::~JournalWriter() = default;

Result<JournalWriter> JournalWriter::Open(std::string_view session_dir,
                                          std::string_view cwd) {
  if (session_dir.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "session directory path must not be empty");
  }
  auto impl = std::make_unique<Impl>();
  impl->session_dir = NormalizePath(session_dir);
  impl->cwd = cwd.empty() ? CurrentWorkingDirectory() : NormalizePath(cwd);
  impl->persisted = true;
  return JournalWriter{std::move(impl)};
}

JournalWriter JournalWriter::InMemory(std::string_view cwd) {
  auto impl = std::make_unique<Impl>();
  impl->cwd = cwd.empty() ? CurrentWorkingDirectory() : NormalizePath(cwd);
  impl->persisted = false;
  return JournalWriter{std::move(impl)};
}

Result<std::string> JournalWriter::CreateSession(
    std::string_view title, std::string_view session_id,
    std::string_view parent_session) {
  std::string id;
  if (!session_id.empty()) {
    if (!IsValidSessionId(session_id)) {
      return Fail(
          ErrorCode::kInvalidArgument,
          "Session id must be non-empty, contain only alphanumeric characters, "
          "'-', '_', and '.', and start and end with an alphanumeric "
          "character");
    }
    id = std::string{session_id};
  } else {
    id = detail::GenerateSessionId();
  }

  if (impl_->FindTracked(id) != nullptr) {
    return Fail(ErrorCode::kAlreadyExists,
                "session '" + id + "' already exists");
  }

  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  SessionHeader header{
      .version = 3,
      .id = id,
      .timestamp = ts,
      .cwd = impl_->cwd,
      .parent_session = std::string{parent_session},
  };

  Impl::TrackedSession tracked;
  tracked.header = header;
  tracked.file_path = impl_->MakeSessionFilePath(id, ts);
  tracked.flushed = false;

  const std::string sanitized_name = SanitizeSessionName(title);
  std::string initial_payload = SerializeHeaderLine(header) + "\n";

  if (!sanitized_name.empty()) {
    const std::string info_id = AllocateShortId(tracked.entry_ids);
    tracked.entry_ids.insert(info_id);
    const ConversationRecord info_rec{
        SessionInfoRecord{.name = sanitized_name}};
    initial_payload += SerializeEntryLine(info_id, "", ts, info_rec);
    initial_payload.push_back('\n');
    if (!impl_->persisted) {
      tracked.memory_records.push_back(StoredRecord{
          .id = info_id,
          .parent_id = {},
          .seq = 1,
          .created_ms = detail::ParseIsoTimestampMs(ts).value_or(0),
          .timestamp = ts,
          .record = info_rec,
      });
    }
  }

  if (impl_->persisted) {
    PIKE_TRY(WriteNewFileExclusive(tracked.file_path, initial_payload));
    tracked.flushed = true;
  }

  impl_->sessions.emplace(id, std::move(tracked));
  return id;
}

Result<std::string> JournalWriter::CreateSessionWithRecord(
    std::string_view session_id, std::string_view explicit_name,
    const ConversationRecord& record, std::string_view parent_session,
    std::string_view explicit_file_path) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  if (!IsValidSessionId(session_id)) {
    return Fail(ErrorCode::kInvalidArgument,
                "invalid session id '" + std::string{session_id} + "'");
  }

  Impl::TrackedSession* existing = impl_->FindTracked(session_id);
  if (existing != nullptr && existing->flushed) {
    return Fail(ErrorCode::kAlreadyExists,
                "session '" + std::string{session_id} + "' already exists");
  }

  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = detail::FormatIsoTimestampMs(now_ms);
  SessionHeader header{
      .version = 3,
      .id = std::string{session_id},
      .timestamp = ts,
      .cwd = impl_->cwd,
      .parent_session = std::string{parent_session},
  };

  Impl::TrackedSession tracked;
  tracked.header = header;
  if (impl_->persisted) {
    tracked.file_path = explicit_file_path.empty()
                            ? impl_->MakeSessionFilePath(session_id, ts)
                            : NormalizePath(explicit_file_path);
  }

  std::string payload = SerializeHeaderLine(header) + "\n";
  std::string parent_id;
  std::int64_t seq = 0;

  const std::string sanitized_name = SanitizeSessionName(explicit_name);
  if (!sanitized_name.empty()) {
    const std::string info_id = AllocateShortId(tracked.entry_ids);
    tracked.entry_ids.insert(info_id);
    const ConversationRecord info_rec{
        SessionInfoRecord{.name = sanitized_name}};
    payload += SerializeEntryLine(info_id, "", ts, info_rec);
    payload.push_back('\n');
    parent_id = info_id;
    ++seq;
    if (!impl_->persisted) {
      tracked.memory_records.push_back(StoredRecord{
          .id = info_id,
          .parent_id = {},
          .seq = seq,
          .created_ms = now_ms,
          .timestamp = ts,
          .record = info_rec,
      });
    }
  }

  const std::string record_id = AllocateShortId(tracked.entry_ids);
  tracked.entry_ids.insert(record_id);
  payload += SerializeEntryLine(record_id, parent_id, ts, record);
  payload.push_back('\n');
  ++seq;

  if (impl_->persisted) {
    // Explicit empty file path (e.g., --session /tmp/new.jsonl) may already
    // exist as 0 bytes; otherwise enforce O_EXCL.
    std::error_code ec;
    const bool empty_existing =
        !explicit_file_path.empty() &&
        std::filesystem::exists(tracked.file_path, ec) && !ec &&
        std::filesystem::file_size(tracked.file_path, ec) == 0 && !ec;
    if (empty_existing) {
      PIKE_TRY(WriteFileTruncate(tracked.file_path, payload));
    } else {
      PIKE_TRY(WriteNewFileExclusive(tracked.file_path, payload));
    }
    tracked.flushed = true;
  } else {
    tracked.memory_records.push_back(StoredRecord{
        .id = record_id,
        .parent_id = parent_id,
        .seq = seq,
        .created_ms = now_ms,
        .timestamp = ts,
        .record = record,
    });
  }

  impl_->sessions.insert_or_assign(std::string{session_id}, std::move(tracked));
  return record_id;
}

Result<std::string> JournalWriter::Append(std::string_view session_id,
                                          std::string_view parent_record_id,
                                          const ConversationRecord& record,
                                          std::string_view explicit_id,
                                          std::string_view timestamp_override) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }

  Impl::TrackedSession* tracked = impl_->FindTracked(session_id);
  if (tracked == nullptr && impl_->persisted) {
    // Allow appending to an existing session on disk opened in another writer.
    auto found = FindSessionByExactId(session_id, {}, impl_->session_dir);
    if (found.has_value() && found->has_value()) {
      PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap, LoadSessionFile(**found));
      PIKE_TRY(RegisterLoadedSession(snap.header, **found, snap.records, true));
      tracked = impl_->FindTracked(session_id);
    }
  }
  if (tracked == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' does not exist");
  }

  if (!parent_record_id.empty() &&
      !tracked->entry_ids.contains(std::string{parent_record_id})) {
    return Fail(ErrorCode::kNotFound, "parent record '" +
                                          std::string{parent_record_id} +
                                          "' is not part of session '" +
                                          std::string{session_id} + "'");
  }

  const std::string id = explicit_id.empty()
                             ? AllocateShortId(tracked->entry_ids)
                             : std::string{explicit_id};
  const std::int64_t now_ms = detail::NowMs();
  const std::string ts = timestamp_override.empty()
                             ? detail::FormatIsoTimestampMs(now_ms)
                             : std::string{timestamp_override};
  const std::string line = SerializeEntryLine(id, parent_record_id, ts, record);

  if (impl_->persisted) {
    if (!tracked->flushed) {
      std::string initial = SerializeHeaderLine(tracked->header) + "\n";
      initial += line;
      initial.push_back('\n');
      PIKE_TRY(WriteNewFileExclusive(tracked->file_path, initial));
      tracked->flushed = true;
    } else {
      PIKE_TRY(AppendLineToFile(tracked->file_path, line));
    }
  } else {
    tracked->memory_records.push_back(StoredRecord{
        .id = id,
        .parent_id = std::string{parent_record_id},
        .seq = static_cast<std::int64_t>(tracked->memory_records.size() + 1),
        .created_ms = detail::ParseIsoTimestampMs(ts).value_or(now_ms),
        .timestamp = ts,
        .record = record,
    });
  }

  tracked->entry_ids.insert(id);
  return id;
}

Status JournalWriter::SetActiveCursor(std::string_view session_id,
                                      std::string_view record_id) {
  if (session_id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  Impl::TrackedSession* tracked = impl_->FindTracked(session_id);
  if (tracked == nullptr && impl_->persisted) {
    auto found = FindSessionByExactId(session_id, {}, impl_->session_dir);
    if (found.has_value() && found->has_value()) {
      PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap, LoadSessionFile(**found));
      PIKE_TRY(RegisterLoadedSession(snap.header, **found, snap.records, true));
      tracked = impl_->FindTracked(session_id);
    }
  }
  if (tracked == nullptr) {
    return Fail(ErrorCode::kNotFound,
                "session '" + std::string{session_id} + "' does not exist");
  }
  if (!record_id.empty() &&
      !tracked->entry_ids.contains(std::string{record_id})) {
    return Fail(ErrorCode::kNotFound, "record '" + std::string{record_id} +
                                          "' is not part of session '" +
                                          std::string{session_id} + "'");
  }
  return Ok();
}

Result<std::vector<SessionSummary>> JournalWriter::ListSessions() const {
  if (!impl_->persisted) {
    std::vector<SessionSummary> out;
    for (const auto& [id, tracked] : impl_->sessions) {
      SessionSummary s;
      s.session_id = id;
      s.cwd = tracked.header.cwd;
      s.parent_session_path = tracked.header.parent_session;
      s.created_ms =
          detail::ParseIsoTimestampMs(tracked.header.timestamp).value_or(0);
      s.updated_ms = s.created_ms;
      s.record_count = tracked.memory_records.size();
      if (!tracked.memory_records.empty()) {
        s.active_record_id = tracked.memory_records.back().id;
      }
      out.push_back(std::move(s));
    }
    SortSummaries(out);
    return out;
  }
  return ScanSessionDirectory(impl_->session_dir);
}

Result<SessionSnapshot> JournalWriter::LoadSessionFile(
    std::string_view file_path) const {
  const std::string resolved = NormalizePath(file_path, impl_->cwd);
  PIKE_ASSIGN_OR_RETURN(std::string content, ReadEntireFile(resolved));
  return ParseSessionFileContent(resolved, content);
}

Result<SessionSnapshot> JournalWriter::LoadSession(
    std::string_view session_id_or_path) const {
  if (session_id_or_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  // If it looks like a file path, load directly from disk (supported even in
  // read-only / InMemory mode so fixtures and imports load without writing).
  if (session_id_or_path.find('/') != std::string_view::npos ||
      session_id_or_path.find('\\') != std::string_view::npos ||
      session_id_or_path.ends_with(".jsonl")) {
    return LoadSessionFile(session_id_or_path);
  }

  if (!impl_->persisted) {
    const auto* tracked = impl_->FindTracked(session_id_or_path);
    if (tracked == nullptr) {
      return Fail(
          ErrorCode::kNotFound,
          "session '" + std::string{session_id_or_path} + "' does not exist");
    }
    SessionSnapshot snap;
    snap.header = tracked->header;
    snap.records = tracked->memory_records;
    snap.summary.session_id = tracked->header.id;
    snap.summary.cwd = tracked->header.cwd;
    snap.summary.record_count = snap.records.size();
    if (!snap.records.empty()) {
      snap.summary.active_record_id = snap.records.back().id;
    }
    return snap;
  }

  if (const auto* tracked = impl_->FindTracked(session_id_or_path);
      tracked != nullptr && !tracked->file_path.empty()) {
    return LoadSessionFile(tracked->file_path);
  }

  auto found = FindSessionByExactId(session_id_or_path, {}, impl_->session_dir);
  if (found.has_value() && found->has_value()) {
    return LoadSessionFile(**found);
  }

  // Prefix match fallback inside session_dir.
  for (const SessionSummary& s : ScanSessionDirectory(impl_->session_dir)) {
    if (s.session_id.starts_with(session_id_or_path)) {
      return LoadSessionFile(s.path);
    }
  }

  return Fail(
      ErrorCode::kNotFound,
      "session '" + std::string{session_id_or_path} + "' does not exist");
}

Result<std::string> JournalWriter::ForkSessionFile(
    std::string_view source_file, std::string_view target_cwd,
    std::string_view new_session_id) const {
  if (!impl_->persisted) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot fork a session file in --no-session mode");
  }
  const std::string resolved_source = NormalizePath(source_file, impl_->cwd);
  PIKE_ASSIGN_OR_RETURN(std::string raw, ReadEntireFile(resolved_source));
  // Validate source file cleanly first.
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot parsed,
                        ParseSessionFileContent(resolved_source, raw));

  std::string id;
  if (!new_session_id.empty()) {
    if (!IsValidSessionId(new_session_id)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid session id '" + std::string{new_session_id} + "'");
    }
    id = std::string{new_session_id};
  } else {
    id = detail::GenerateSessionId();
  }

  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  const std::string effective_cwd =
      target_cwd.empty() ? impl_->cwd : NormalizePath(target_cwd);
  SessionHeader new_header{
      .version = 3,
      .id = id,
      .timestamp = ts,
      .cwd = effective_cwd,
      .parent_session = resolved_source,
  };
  const std::string dest_path = impl_->MakeSessionFilePath(id, ts);

  std::string out = SerializeHeaderLine(new_header) + "\n";
  for (const StoredRecord& rec : parsed.records) {
    out += SerializeEntryLine(rec.id, rec.parent_id, rec.timestamp, rec.record);
    out.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(dest_path, out));
  return dest_path;
}

Result<std::string> JournalWriter::CreateBranchedSessionFile(
    const SessionHeader& source_header, std::string_view source_file,
    const std::vector<HistoryEntry>& branch_entries,
    const std::unordered_map<std::string, std::pair<std::string, std::string>>&
        resolved_labels,
    std::string_view new_session_id) const {
  std::string id;
  if (!new_session_id.empty()) {
    if (!IsValidSessionId(new_session_id)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid session id '" + std::string{new_session_id} + "'");
    }
    id = std::string{new_session_id};
  } else {
    id = detail::GenerateSessionId();
  }
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());

  // Strip inline LabelRecords from the path and re-chain parentIds (matching
  // pi's createBranchedSession).
  std::vector<HistoryEntry> re_chained;
  std::unordered_map<std::string, std::string> replacement_by_label_id;
  std::vector<std::string> pending_label_ids;
  std::string path_parent_id;
  std::unordered_set<std::string> path_ids;

  for (const HistoryEntry& entry : branch_entries) {
    if (std::holds_alternative<LabelRecord>(entry.record)) {
      pending_label_ids.push_back(entry.id);
      continue;
    }
    for (const std::string& label_id : pending_label_ids) {
      replacement_by_label_id.emplace(label_id, entry.id);
    }
    pending_label_ids.clear();

    HistoryEntry copy = entry;
    copy.parent_id = path_parent_id;
    if (auto* comp = std::get_if<CompactionBoundaryRecord>(&copy.record)) {
      if (comp->first_kept_record_id != copy.id) {
        if (const auto it =
                replacement_by_label_id.find(comp->first_kept_record_id);
            it != replacement_by_label_id.end()) {
          comp->first_kept_record_id = it->second;
        }
      }
    }
    path_parent_id = copy.id;
    path_ids.insert(copy.id);
    re_chained.push_back(std::move(copy));
  }

  // Re-emit resolved labels for retained entries at the end of the branch.
  std::string tail_parent =
      re_chained.empty() ? std::string{} : re_chained.back().id;
  for (const auto& [target_id, label_pair] : resolved_labels) {
    if (!path_ids.contains(target_id)) {
      continue;
    }
    const std::string label_id = AllocateShortId(path_ids);
    path_ids.insert(label_id);
    re_chained.push_back(HistoryEntry{
        .id = label_id,
        .parent_id = tail_parent,
        .timestamp = label_pair.second.empty() ? ts : label_pair.second,
        .record =
            LabelRecord{.target_id = target_id, .label = label_pair.first},
    });
    tail_parent = label_id;
  }

  SessionHeader new_header{
      .version = 3,
      .id = id,
      .timestamp = ts,
      .cwd = source_header.cwd.empty() ? impl_->cwd : source_header.cwd,
      .parent_session =
          impl_->persisted ? std::string{source_file} : std::string{},
  };

  if (!impl_->persisted) {
    return std::string{};
  }

  const std::string dest_path = impl_->MakeSessionFilePath(id, ts);
  std::string out = SerializeHeaderLine(new_header) + "\n";
  for (const HistoryEntry& entry : re_chained) {
    out += SerializeEntryLine(entry.id, entry.parent_id, entry.timestamp,
                              entry.record);
    out.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(dest_path, out));
  return dest_path;
}

Result<std::string> JournalWriter::CloneSessionFile(
    const SessionHeader& source_header, std::string_view source_file,
    const std::vector<HistoryEntry>& all_entries,
    std::string_view new_session_id) const {
  if (!impl_->persisted) {
    return std::string{};
  }
  std::string id;
  if (!new_session_id.empty()) {
    if (!IsValidSessionId(new_session_id)) {
      return Fail(ErrorCode::kInvalidArgument,
                  "invalid session id '" + std::string{new_session_id} + "'");
    }
    id = std::string{new_session_id};
  } else {
    id = detail::GenerateSessionId();
  }
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  SessionHeader new_header{
      .version = 3,
      .id = id,
      .timestamp = ts,
      .cwd = source_header.cwd.empty() ? impl_->cwd : source_header.cwd,
      .parent_session = std::string{source_file},
  };
  const std::string dest_path = impl_->MakeSessionFilePath(id, ts);
  std::string out = SerializeHeaderLine(new_header) + "\n";
  for (const HistoryEntry& entry : all_entries) {
    out += SerializeEntryLine(entry.id, entry.parent_id, entry.timestamp,
                              entry.record);
    out.push_back('\n');
  }
  PIKE_TRY(WriteNewFileExclusive(dest_path, out));
  return dest_path;
}

Result<std::string> JournalWriter::ImportSessionFile(
    std::string_view input_path) const {
  const std::string resolved_input = NormalizePath(input_path, impl_->cwd);
  PIKE_ASSIGN_OR_RETURN(std::string content, ReadEntireFile(resolved_input));
  // Validate that the input file is a valid pi JSONL session before importing.
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot parsed,
                        ParseSessionFileContent(resolved_input, content));
  (void)parsed;

  if (!impl_->persisted) {
    return resolved_input;
  }

  PIKE_TRY(EnsureDirectory(impl_->session_dir));
  const std::filesystem::path src_p{resolved_input};
  std::filesystem::path dest =
      std::filesystem::path{impl_->session_dir} / src_p.filename();
  if (PathsEqual(dest.string(), resolved_input)) {
    return resolved_input;
  }

  const std::string stem = src_p.stem().string();
  const std::string ext = src_p.extension().string();
  std::error_code ec;
  int suffix = 1;
  while (std::filesystem::exists(dest, ec) && !ec) {
    dest = std::filesystem::path{impl_->session_dir} /
           (stem + "-" + std::to_string(suffix++) + ext);
  }
  PIKE_TRY(WriteNewFileExclusive(dest.string(), content));
  return dest.string();
}

Result<std::string> JournalWriter::ExportBranchToJsonl(
    const SessionHeader& header,
    const std::vector<HistoryEntry>& branch_entries,
    std::string_view output_path) const {
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  SessionHeader export_header = header;
  export_header.version = 3;
  if (export_header.timestamp.empty()) {
    export_header.timestamp = ts;
  }
  export_header.parent_session.clear();

  std::string out = SerializeHeaderLine(export_header) + "\n";
  std::string parent_id;
  for (const HistoryEntry& entry : branch_entries) {
    out += SerializeEntryLine(entry.id, parent_id,
                              entry.timestamp.empty() ? ts : entry.timestamp,
                              entry.record);
    out.push_back('\n');
    parent_id = entry.id;
  }

  std::string dest =
      output_path.empty()
          ? NormalizePath("session-" + FileTimestamp(ts) + ".jsonl", impl_->cwd)
          : NormalizePath(output_path, impl_->cwd);
  PIKE_TRY(WriteFileTruncate(dest, out));
  return dest;
}

Result<std::string> JournalWriter::ExportToHtml(
    const SessionHeader& header, const std::vector<HistoryEntry>& all_entries,
    std::string_view leaf_id, std::string_view system_prompt,
    std::string_view output_path) const {
  const std::string ts = detail::FormatIsoTimestampMs(detail::NowMs());
  const std::string html =
      RenderHtmlDocument(header, all_entries, leaf_id, system_prompt);
  std::string dest;
  if (!output_path.empty()) {
    dest = NormalizePath(output_path, impl_->cwd);
  } else {
    const std::string base = header.id.empty() ? FileTimestamp(ts) : header.id;
    dest = NormalizePath("pike-session-" + base + ".html", impl_->cwd);
  }
  PIKE_TRY(WriteFileTruncate(dest, html));
  return dest;
}

Status JournalWriter::RegisterLoadedSession(
    const SessionHeader& header, std::string_view file_path,
    const std::vector<StoredRecord>& records, bool flushed) {
  if (header.id.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "session id must not be empty");
  }
  Impl::TrackedSession tracked;
  tracked.header = header;
  tracked.file_path =
      file_path.empty() ? std::string{} : NormalizePath(file_path, impl_->cwd);
  tracked.flushed = flushed;
  for (const StoredRecord& rec : records) {
    tracked.entry_ids.insert(rec.id);
    if (!impl_->persisted) {
      tracked.memory_records.push_back(rec);
    }
  }
  impl_->sessions.insert_or_assign(header.id, std::move(tracked));
  return Ok();
}

std::string_view JournalWriter::session_dir() const noexcept {
  return impl_ ? std::string_view{impl_->session_dir} : std::string_view{};
}

std::string_view JournalWriter::path() const noexcept { return session_dir(); }

std::string_view JournalWriter::cwd() const noexcept {
  return impl_ ? std::string_view{impl_->cwd} : std::string_view{};
}

bool JournalWriter::is_persisted() const noexcept {
  return impl_ != nullptr && impl_->persisted;
}

std::string JournalWriter::SessionFileFor(std::string_view session_id) const {
  if (!impl_) {
    return {};
  }
  if (const auto* tracked = impl_->FindTracked(session_id);
      tracked != nullptr) {
    return tracked->file_path;
  }
  return {};
}

std::string JournalWriter::PlannedSessionFile(
    std::string_view session_id, std::string_view timestamp) const {
  if (!impl_) {
    return {};
  }
  return impl_->MakeSessionFilePath(session_id, timestamp);
}

Result<std::string> ExportSessionFileToHtml(std::string_view input_path,
                                            std::string_view output_path,
                                            std::string_view cwd) {
  if (input_path.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "export input session file path must not be empty");
  }
  const std::string resolved_cwd =
      cwd.empty() ? CurrentWorkingDirectory() : std::string{cwd};
  const std::string resolved_input = NormalizePath(input_path, resolved_cwd);
  JournalWriter writer = JournalWriter::InMemory(resolved_cwd);
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snapshot,
                        writer.LoadSessionFile(resolved_input));
  std::vector<HistoryEntry> entries;
  entries.reserve(snapshot.records.size());
  std::string leaf_id;
  for (StoredRecord& rec : snapshot.records) {
    leaf_id = rec.id;
    entries.push_back(HistoryEntry{
        .id = std::move(rec.id),
        .parent_id = std::move(rec.parent_id),
        .timestamp = std::move(rec.timestamp),
        .record = std::move(rec.record),
    });
  }
  return writer.ExportToHtml(snapshot.header, entries, leaf_id, {},
                             output_path);
}

Result<void> DeletePersistedSession(std::string_view session_path) {
  if (session_path.empty() || !session_path.ends_with(".jsonl")) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path must refer to a .jsonl session file");
  }
  std::error_code ec;
  const std::filesystem::path target{session_path};
  if (!std::filesystem::exists(target, ec) || ec) {
    return Fail(ErrorCode::kNotFound,
                "session file not found: " + std::string{session_path});
  }
  if (!std::filesystem::is_regular_file(target, ec) || ec) {
    return Fail(ErrorCode::kInvalidArgument,
                "session path is not a regular file");
  }
  if (!std::filesystem::remove(target, ec) || ec) {
    return Fail(ErrorCode::kIoError,
                "failed to delete session file: " + ec.message());
  }
  return Ok();
}

}  // namespace pike::session
