#include "JsonlSessionCodec.hpp"

#include "GeneratedId.hpp"
#include "pike/support/UniqueFd.hpp"

#include <glaze/glaze.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session::detail {

// Single-source snake_case Wire Structs for Pike-specific metadata embedded
// inside standard JSONL `details._pike` objects without polluting top-level
// entry fields. Kept at namespace scope (external linkage) for Glaze
// reflection.
struct PikeToolResultMetaWire {
  std::string arguments_json{};
  std::string error_code{};
  std::string error_message{};
  std::string spilled_output_path{};
  std::size_t raw_byte_size{0};

  [[nodiscard]] bool Empty() const noexcept {
    return arguments_json.empty() && error_code.empty() &&
           error_message.empty() && spilled_output_path.empty() &&
           raw_byte_size == 0;
  }
};

struct PikeCompactionMetaWire {
  std::size_t compacted_record_count{0};
  std::size_t kept_record_count{0};

  [[nodiscard]] bool Empty() const noexcept {
    return compacted_record_count == 0 && kept_record_count == 0;
  }
};

struct PikeBranchSummaryMetaWire {
  std::string source_branch_id{};

  [[nodiscard]] bool Empty() const noexcept { return source_branch_id.empty(); }
};

namespace {

namespace fs = std::filesystem;

constexpr std::size_t kMaxHeaderScanBytes =
    std::size_t{1024} * std::size_t{1024};
constexpr std::size_t kHeaderReadChunkBytes = 4096U;
constexpr std::string_view kPikeDetailsKey = "_pike";
constexpr std::string_view kRawDetailsKey = "_raw_details";
constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
// Preserve exact 64-bit unsigned/signed integers (e.g., file_identity.mtime_ns,
// inode numbers, nanosecond timestamps) through JSONL encode/decode
// round-trips.
using JsonValue = glz::generic_u64;

std::string WriteGenericJson(const JsonValue& value) {
  std::string out;
  (void)glz::write_json(value, out);
  return out;
}

template <typename W>
JsonValue EncodeWireToGeneric(const W& wire) {
  std::string json;
  (void)glz::write_json(wire, json);
  JsonValue out{};
  if (const auto ec = glz::read_json(out, json); !ec) {
    return out;
  }
  return JsonValue::object_t{};
}

template <typename W>
std::optional<W> DecodeWireFromGeneric(const JsonValue& value) {
  const std::string json = WriteGenericJson(value);
  W wire{};
  if (const auto ec = glz::read<kReadOpts>(wire, json); ec) {
    return std::nullopt;
  }
  return wire;
}

JsonValue ParseJsonOrObject(std::string_view raw) {
  if (raw.empty()) {
    return JsonValue::object_t{};
  }
  JsonValue parsed{};
  if (const auto ec = glz::read_json(parsed, raw); !ec) {
    return parsed;
  }
  return JsonValue::object_t{};
}

std::optional<JsonValue> TryParseJson(std::string_view raw) {
  if (raw.empty()) {
    return std::nullopt;
  }
  JsonValue parsed{};
  if (const auto ec = glz::read_json(parsed, raw); !ec) {
    return parsed;
  }
  return std::nullopt;
}

const JsonValue* FindField(const JsonValue::object_t& obj,
                           std::string_view key) {
  const auto it = obj.find(std::string{key});
  if (it == obj.end()) {
    return nullptr;
  }
  return &it->second;
}

std::string GetStringField(const JsonValue::object_t& obj, std::string_view key,
                           std::string_view fallback = {}) {
  if (const JsonValue* v = FindField(obj, key);
      v != nullptr && v->is_string()) {
    return v->get_string();
  }
  return std::string{fallback};
}

std::optional<std::string> GetOptionalStringField(
    const JsonValue::object_t& obj, std::string_view key) {
  if (const JsonValue* v = FindField(obj, key);
      v != nullptr && v->is_string()) {
    return v->get_string();
  }
  return std::nullopt;
}

std::optional<std::int64_t> SafeDoubleToInt64(double value) noexcept {
  if (!std::isfinite(value)) {
    return std::nullopt;
  }
  // Exact IEEE-754 bounds for int64_t: [-2^63, 2^63).
  constexpr double kMinI64 = -9223372036854775808.0;
  constexpr double kMaxExclusiveI64 = 9223372036854775808.0;
  if (value < kMinI64 || value >= kMaxExclusiveI64) {
    return std::nullopt;
  }
  return static_cast<std::int64_t>(value);
}

std::optional<std::int64_t> SafeJsonToInt64(const JsonValue& v) noexcept {
  if (v.holds<std::int64_t>()) {
    return v.get<std::int64_t>();
  }
  if (v.holds<std::uint64_t>()) {
    const std::uint64_t raw = v.get<std::uint64_t>();
    if (raw <=
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      return static_cast<std::int64_t>(raw);
    }
    return std::nullopt;
  }
  if (v.holds<double>()) {
    return SafeDoubleToInt64(v.get<double>());
  }
  return std::nullopt;
}

std::int64_t GetInt64Field(const JsonValue::object_t& obj, std::string_view key,
                           std::int64_t fallback = 0) {
  if (const JsonValue* v = FindField(obj, key); v != nullptr) {
    return SafeJsonToInt64(*v).value_or(fallback);
  }
  return fallback;
}

std::optional<std::int64_t> GetOptionalInt64Field(
    const JsonValue::object_t& obj, std::string_view key) {
  if (const JsonValue* v = FindField(obj, key); v != nullptr) {
    return SafeJsonToInt64(*v);
  }
  return std::nullopt;
}

double GetDoubleField(const JsonValue::object_t& obj, std::string_view key,
                      double fallback = 0.0) {
  if (const JsonValue* v = FindField(obj, key);
      v != nullptr && v->is_number()) {
    const double num = v->as_number();
    if (std::isfinite(num)) {
      return num;
    }
  }
  return fallback;
}

bool GetBoolField(const JsonValue::object_t& obj, std::string_view key,
                  bool fallback = false) {
  if (const JsonValue* v = FindField(obj, key);
      v != nullptr && v->is_boolean()) {
    return v->get_boolean();
  }
  return fallback;
}

// Encodes `details_json` together with an optional Pike Wire Struct under
// `details._pike`, preserving `details_json` losslessly without adding
// non-standard top-level entry keys.
template <typename MetaWire>
void SetDetailsWithPikeMeta(JsonValue::object_t& parent,
                            std::string_view details_json,
                            const MetaWire& meta) {
  const bool has_meta = !meta.Empty();
  if (details_json.empty() && !has_meta) {
    return;
  }
  if (!has_meta) {
    if (auto parsed = TryParseJson(details_json); parsed.has_value()) {
      parent["details"] = std::move(*parsed);
    } else {
      parent["details"] = std::string{details_json};
    }
    return;
  }

  JsonValue::object_t det_obj;
  if (!details_json.empty()) {
    if (auto parsed = TryParseJson(details_json); parsed.has_value()) {
      if (parsed->is_object()) {
        det_obj = std::move(parsed->get_object());
      } else {
        det_obj[std::string{kRawDetailsKey}] = std::move(*parsed);
      }
    } else {
      det_obj[std::string{kRawDetailsKey}] = std::string{details_json};
    }
  }
  det_obj[std::string{kPikeDetailsKey}] = EncodeWireToGeneric(meta);
  parent["details"].data = std::move(det_obj);
}

// Decodes `details` into `out_details_json` and extracts optional
// `details._pike` metadata into `MetaWire`.
template <typename MetaWire>
MetaWire DecodeDetailsWithPikeMeta(const JsonValue::object_t& parent,
                                   std::string& out_details_json) {
  MetaWire meta{};
  const JsonValue* det = FindField(parent, "details");
  if (det == nullptr || det->is_null()) {
    return meta;
  }
  if (!det->is_object()) {
    out_details_json =
        det->is_string() ? det->get_string() : WriteGenericJson(*det);
    return meta;
  }
  JsonValue::object_t obj = det->get_object();
  if (const auto pike_it = obj.find(std::string{kPikeDetailsKey});
      pike_it != obj.end()) {
    if (auto parsed = DecodeWireFromGeneric<MetaWire>(pike_it->second);
        parsed.has_value()) {
      meta = std::move(*parsed);
    }
    obj.erase(pike_it);
  }
  if (const auto raw_it = obj.find(std::string{kRawDetailsKey});
      raw_it != obj.end() && obj.size() == 1) {
    out_details_json = raw_it->second.is_string()
                           ? raw_it->second.get_string()
                           : WriteGenericJson(raw_it->second);
    return meta;
  }
  if (!obj.empty()) {
    JsonValue wrapped;
    wrapped.data = std::move(obj);
    out_details_json = WriteGenericJson(wrapped);
  }
  return meta;
}

JsonValue EncodeUsage(const pike::ai::TokenUsage& u) {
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
  if (u.cost.has_value()) {
    JsonValue::object_t cost;
    cost["input"] = u.cost->input;
    cost["output"] = u.cost->output;
    cost["cacheRead"] = u.cost->cache_read;
    cost["cacheWrite"] = u.cost->cache_write;
    cost["total"] = u.cost->total;
    if (u.cost->total_from_provider) {
      cost["totalFromProvider"] = true;
    }
    obj["cost"].data = std::move(cost);
  }
  return obj;
}

std::optional<pike::ai::TokenUsage> DecodeUsage(const JsonValue* val) {
  if (val == nullptr || !val->is_object()) {
    return std::nullopt;
  }
  const auto& obj = val->get_object();
  pike::ai::TokenUsage u;
  u.input = GetInt64Field(obj, "input");
  u.output = GetInt64Field(obj, "output");
  u.cache_read = GetInt64Field(obj, "cacheRead");
  u.cache_write = GetInt64Field(obj, "cacheWrite");
  u.cache_write_1h = GetOptionalInt64Field(obj, "cacheWrite1h");
  u.reasoning = GetOptionalInt64Field(obj, "reasoning");
  u.total_tokens = GetInt64Field(obj, "totalTokens");
  if (const JsonValue* cost_val = FindField(obj, "cost");
      cost_val != nullptr && cost_val->is_object()) {
    const auto& cobj = cost_val->get_object();
    u.cost = pike::ai::TokenCost{
        .input = GetDoubleField(cobj, "input"),
        .output = GetDoubleField(cobj, "output"),
        .cache_read = GetDoubleField(cobj, "cacheRead"),
        .cache_write = GetDoubleField(cobj, "cacheWrite"),
        .total = GetDoubleField(cobj, "total"),
        .total_from_provider = GetBoolField(cobj, "totalFromProvider"),
    };
  }
  return u;
}

JsonValue EncodeToolSchema(const pike::ai::ToolSchema& schema) {
  JsonValue::object_t obj;
  obj["name"] = schema.name;
  obj["description"] = schema.description;
  obj["parameters"] = ParseJsonOrObject(schema.parameters_json);
  return obj;
}

JsonValue::array_t EncodeToolSchemas(
    std::span<const pike::ai::ToolSchema> schemas) {
  JsonValue::array_t tools;
  tools.reserve(schemas.size());
  for (const pike::ai::ToolSchema& t : schemas) {
    tools.emplace_back(EncodeToolSchema(t));
  }
  return tools;
}

std::optional<pike::ai::ToolSchema> DecodeToolSchema(const JsonValue& val) {
  if (!val.is_object()) {
    return std::nullopt;
  }
  const auto& obj = val.get_object();
  pike::ai::ToolSchema schema;
  schema.name = GetStringField(obj, "name");
  if (schema.name.empty()) {
    return std::nullopt;
  }
  schema.description = GetStringField(obj, "description");
  if (const JsonValue* params = FindField(obj, "parameters");
      params != nullptr) {
    schema.parameters_json = WriteGenericJson(*params);
  }
  return schema;
}

std::vector<pike::ai::ToolSchema> DecodeToolSchemasField(
    const JsonValue::object_t& obj, std::string_view key) {
  std::vector<pike::ai::ToolSchema> out;
  if (const JsonValue* val = FindField(obj, key);
      val != nullptr && val->is_array()) {
    for (const JsonValue& item : val->get_array()) {
      if (auto schema = DecodeToolSchema(item); schema.has_value()) {
        out.push_back(std::move(*schema));
      }
    }
  }
  return out;
}

JsonValue::array_t EncodeContentBlocks(
    std::span<const pike::ai::ContentBlock> blocks) {
  JsonValue::array_t arr;
  arr.reserve(blocks.size());
  for (const pike::ai::ContentBlock& blk : blocks) {
    std::visit(
        [&arr](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            JsonValue::object_t obj;
            obj["type"] = "text";
            obj["text"] = item.text;
            if (!item.signature.empty()) {
              obj["textSignature"] = item.signature;
            }
            arr.emplace_back(std::move(obj));
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            JsonValue::object_t obj;
            obj["type"] = "image";
            obj["data"] = item.data;
            obj["mimeType"] = item.mime_type;
            arr.emplace_back(std::move(obj));
          } else {
            static_assert(false, "unhandled content block");
          }
        },
        blk);
  }
  return arr;
}

void DecodeContentBlocks(const JsonValue& content_val, std::string& out_text,
                         std::vector<pike::ai::ContentBlock>& out_blocks,
                         bool populate_blocks_for_single_plain_text) {
  if (content_val.is_string()) {
    out_text = content_val.get_string();
    return;
  }
  if (!content_val.is_array()) {
    return;
  }
  const auto& arr = content_val.get_array();
  std::vector<pike::ai::ContentBlock> parsed;
  parsed.reserve(arr.size());
  std::string combined;
  bool has_image = false;
  bool has_signature = false;
  for (const JsonValue& item : arr) {
    if (!item.is_object()) {
      continue;
    }
    const auto& obj = item.get_object();
    const std::string type = GetStringField(obj, "type");
    if (type == "text") {
      const std::string text = GetStringField(obj, "text");
      const std::string sig = GetStringField(obj, "textSignature");
      if (!sig.empty()) {
        has_signature = true;
      }
      if (!combined.empty() && !text.empty()) {
        combined += '\n';
      }
      combined += text;
      parsed.emplace_back(pike::ai::TextBlock{.text = text, .signature = sig});
    } else if (type == "image") {
      has_image = true;
      parsed.emplace_back(pike::ai::ImageBlock{
          .data = GetStringField(obj, "data"),
          .mime_type = GetStringField(obj, "mimeType"),
      });
    }
  }
  out_text = std::move(combined);
  if (populate_blocks_for_single_plain_text || has_image || has_signature ||
      parsed.size() > 1) {
    out_blocks = std::move(parsed);
  }
}

std::string EncodeStopReason(std::string_view stop_reason) {
  if (stop_reason == "tool_calls") {
    return "toolUse";
  }
  return stop_reason.empty() ? std::string{"stop"} : std::string{stop_reason};
}

std::string DecodeStopReason(std::string_view stop_reason) {
  if (stop_reason == "toolUse") {
    return "tool_calls";
  }
  return stop_reason.empty() ? std::string{"stop"} : std::string{stop_reason};
}

std::string InferAssistantApi(std::string_view provider) {
  if (provider == "anthropic") {
    return "anthropic-messages";
  }
  if (provider == "google" || provider == "gemini") {
    return "google-generative-ai";
  }
  if (provider == "openai") {
    return "openai-responses";
  }
  return provider.empty() ? std::string{"pike"} : std::string{provider};
}

JsonValue::object_t MakeEntryBase(std::string_view type, std::string_view id,
                                  std::string_view parent_id,
                                  std::string_view timestamp) {
  JsonValue::object_t obj;
  obj["type"] = std::string{type};
  obj["id"] = std::string{id};
  if (parent_id.empty()) {
    obj["parentId"] = nullptr;
  } else {
    obj["parentId"] = std::string{parent_id};
  }
  obj["timestamp"] = timestamp.empty() ? FormatIsoTimestampMs(NowMs())
                                       : std::string{timestamp};
  return obj;
}

JsonValue::object_t EncodeToolCallBlock(const std::string& id,
                                        const std::string& name,
                                        const std::string& arguments,
                                        const ToolCallRecord* meta) {
  JsonValue::object_t obj;
  obj["type"] = "toolCall";
  obj["id"] = id;
  obj["name"] = name;
  obj["arguments"] = ParseJsonOrObject(arguments);
  if (meta != nullptr) {
    if (!meta->thought_signature.empty()) {
      obj["thoughtSignature"] = meta->thought_signature;
    }
    if (!meta->tool_namespace.empty()) {
      obj["namespace"] = meta->tool_namespace;
    }
  }
  return obj;
}

JsonValue::object_t EncodeGenesisMessage(const SessionGenesisRecord& rec,
                                         std::int64_t fallback_ts_ms) {
  JsonValue::object_t msg;
  msg["role"] = "system";
  msg["content"] = rec.frozen_system_prompt;
  if (!rec.frozen_tools.empty()) {
    msg["toolsAdded"].data = EncodeToolSchemas(rec.frozen_tools);
  }
  msg["timestamp"] = static_cast<double>(
      rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  return msg;
}

JsonValue::object_t EncodeDeltaMessage(const RuntimeContextDeltaRecord& rec,
                                       std::int64_t fallback_ts_ms) {
  JsonValue::object_t msg;
  msg["role"] = "system";
  msg["content"] = rec.content;
  if (!rec.kind.empty()) {
    msg["deltaKind"] = rec.kind;
  }
  if (!rec.added_tools.empty()) {
    msg["toolsAdded"].data = EncodeToolSchemas(rec.added_tools);
  }
  if (!rec.removed_tools.empty()) {
    JsonValue::array_t removed;
    removed.reserve(rec.removed_tools.size());
    for (const std::string& name : rec.removed_tools) {
      JsonValue::object_t ref;
      ref["name"] = name;
      removed.emplace_back(std::move(ref));
    }
    msg["toolsRemoved"].data = std::move(removed);
  }
  if (!rec.details_json.empty()) {
    JsonValue parsed = ParseJsonOrObject(rec.details_json);
    if (parsed.is_object() && !parsed.get_object().empty()) {
      msg["details"] = std::move(parsed);
    }
  }
  msg["timestamp"] = static_cast<double>(
      rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  return msg;
}

JsonValue::object_t EncodeUserMessage(const UserPromptRecord& rec,
                                      std::int64_t fallback_ts_ms) {
  JsonValue::object_t msg;
  msg["role"] = "user";
  if (!rec.content_blocks.empty()) {
    msg["content"].data = EncodeContentBlocks(rec.content_blocks);
  } else {
    msg["content"] = rec.text;
  }
  msg["timestamp"] = static_cast<double>(
      rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  return msg;
}

JsonValue::object_t EncodeAssistantMessage(const AssistantTurnRecord& rec,
                                           std::int64_t fallback_ts_ms) {
  JsonValue::object_t msg;
  msg["role"] = "assistant";
  JsonValue::array_t content;

  // Map tool_calls by id so ToolUseBlock entries preserve thoughtSignature and
  // namespace metadata losslessly.
  std::unordered_map<std::string_view, const ToolCallRecord*> meta_by_id;
  meta_by_id.reserve(rec.tool_calls.size());
  for (const ToolCallRecord& tc : rec.tool_calls) {
    meta_by_id.emplace(tc.id, &tc);
  }

  if (!rec.blocks.empty()) {
    content.reserve(rec.blocks.size());
    for (const pike::ai::AssistantBlock& blk : rec.blocks) {
      std::visit(
          [&content, &meta_by_id](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
              JsonValue::object_t b;
              b["type"] = "text";
              b["text"] = item.text;
              if (!item.signature.empty()) {
                b["textSignature"] = item.signature;
              }
              content.emplace_back(std::move(b));
            } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
              JsonValue::object_t b;
              b["type"] = "thinking";
              b["thinking"] = item.thinking;
              if (!item.signature.empty()) {
                b["thinkingSignature"] = item.signature;
              }
              content.emplace_back(std::move(b));
            } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
              const auto it = meta_by_id.find(item.id);
              const ToolCallRecord* meta =
                  it != meta_by_id.end() ? it->second : nullptr;
              content.emplace_back(EncodeToolCallBlock(item.id, item.name,
                                                       item.input_json, meta));
            } else {
              static_assert(false, "unhandled assistant block");
            }
          },
          blk);
    }
  } else {
    if (!rec.reasoning.empty() || !rec.reasoning_signature.empty()) {
      JsonValue::object_t b;
      b["type"] = "thinking";
      b["thinking"] = rec.reasoning;
      if (!rec.reasoning_signature.empty()) {
        b["thinkingSignature"] = rec.reasoning_signature;
      }
      content.emplace_back(std::move(b));
    }
    if (!rec.text.empty() || !rec.text_signature.empty()) {
      JsonValue::object_t b;
      b["type"] = "text";
      b["text"] = rec.text;
      if (!rec.text_signature.empty()) {
        b["textSignature"] = rec.text_signature;
      }
      content.emplace_back(std::move(b));
    }
    for (const ToolCallRecord& tc : rec.tool_calls) {
      content.emplace_back(
          EncodeToolCallBlock(tc.id, tc.name, tc.arguments, &tc));
    }
  }

  msg["content"].data = std::move(content);
  msg["api"] = InferAssistantApi(rec.provider);
  msg["provider"] = rec.provider;
  msg["model"] = rec.model;
  if (!rec.thinking_level.empty()) {
    msg["thinkingLevel"] = rec.thinking_level;
  }
  if (rec.usage.has_value()) {
    msg["usage"] = EncodeUsage(*rec.usage);
  }
  msg["stopReason"] = EncodeStopReason(rec.stop_reason);
  if (!rec.error_message.empty()) {
    msg["errorMessage"] = rec.error_message;
  }
  msg["timestamp"] = static_cast<double>(
      rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  return msg;
}

JsonValue::object_t EncodeToolResultMessage(const ToolExecutionRecord& rec,
                                            std::int64_t fallback_ts_ms) {
  JsonValue::object_t msg;
  msg["role"] = "toolResult";
  msg["toolCallId"] = rec.tool_call_id;
  msg["toolName"] = rec.tool_name;
  if (!rec.content_blocks.empty()) {
    msg["content"].data = EncodeContentBlocks(rec.content_blocks);
  } else {
    JsonValue::array_t arr;
    JsonValue::object_t tb;
    tb["type"] = "text";
    tb["text"] = rec.content;
    arr.emplace_back(std::move(tb));
    msg["content"].data = std::move(arr);
  }
  const PikeToolResultMetaWire meta{
      .arguments_json = rec.arguments_json,
      .error_code = rec.error_code,
      .error_message = rec.error_message,
      .spilled_output_path = rec.spilled_output_path,
      .raw_byte_size = rec.raw_byte_size,
  };
  SetDetailsWithPikeMeta(msg, rec.details_json, meta);
  msg["isError"] = !rec.success;
  msg["timestamp"] = static_cast<double>(
      rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  return msg;
}

JsonValue::object_t EncodeUserBashMessage(const UserBashRecord& rec,
                                          std::int64_t fallback_ts_ms) {
  JsonValue::object_t msg;
  msg["role"] = "bashExecution";
  msg["command"] = rec.command;
  msg["output"] = rec.output;
  msg["exitCode"] = static_cast<double>(rec.exit_code);
  msg["cancelled"] = rec.cancelled;
  msg["truncated"] = rec.truncated;
  if (!rec.full_output_path.empty()) {
    msg["fullOutputPath"] = rec.full_output_path;
  }
  if (rec.exclude_from_context) {
    msg["excludeFromContext"] = true;
  }
  msg["timestamp"] = static_cast<double>(
      rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  return msg;
}

JsonValue::object_t EncodeBranchSummaryEntry(std::string_view id,
                                             std::string_view parent_id,
                                             std::string_view timestamp,
                                             const BranchSummaryRecord& rec) {
  auto entry = MakeEntryBase("branch_summary", id, parent_id, timestamp);
  entry["fromId"] = rec.source_record_id;
  entry["summary"] = rec.summary;
  if (rec.usage.has_value()) {
    entry["usage"] = EncodeUsage(*rec.usage);
  }
  const PikeBranchSummaryMetaWire meta{
      .source_branch_id = rec.source_branch_id,
  };
  SetDetailsWithPikeMeta(entry, rec.details_json, meta);
  return entry;
}

JsonValue::object_t EncodeCompactionEntry(std::string_view id,
                                          std::string_view parent_id,
                                          std::string_view timestamp,
                                          std::int64_t fallback_ts_ms,
                                          const CompactionBoundaryRecord& rec) {
  auto entry = MakeEntryBase("compaction", id, parent_id, timestamp);
  entry["summary"] = rec.summary;
  entry["firstKeptEntryId"] = rec.first_kept_record_id;
  entry["tokensBefore"] = static_cast<double>(rec.tokens_before);
  if (rec.usage.has_value()) {
    entry["usage"] = EncodeUsage(*rec.usage);
  }
  if (rec.system_checkpoint.has_value()) {
    entry["systemMessage"].data =
        EncodeGenesisMessage(*rec.system_checkpoint, fallback_ts_ms);
  }
  const PikeCompactionMetaWire meta{
      .compacted_record_count = rec.compacted_record_count,
      .kept_record_count = rec.kept_record_count,
  };
  SetDetailsWithPikeMeta(entry, rec.details_json, meta);
  return entry;
}

std::optional<JsonValue::object_t> TryEncodeMessageObject(
    const ConversationRecord& record, std::int64_t fallback_ts_ms) {
  return std::visit(
      [fallback_ts_ms](const auto& rec) -> std::optional<JsonValue::object_t> {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, SessionGenesisRecord>) {
          return EncodeGenesisMessage(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
          return EncodeDeltaMessage(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, UserPromptRecord>) {
          return EncodeUserMessage(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          return EncodeAssistantMessage(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          return EncodeToolResultMessage(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          return EncodeUserBashMessage(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, BranchSummaryRecord> ||
                             std::is_same_v<T, CompactionBoundaryRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord>) {
          return std::nullopt;
        } else {
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
}

JsonValue::object_t EncodeRecordEntry(std::string_view id,
                                      std::string_view parent_id,
                                      std::string_view timestamp,
                                      std::int64_t fallback_ts_ms,
                                      const ConversationRecord& record) {
  if (auto msg = TryEncodeMessageObject(record, fallback_ts_ms);
      msg.has_value()) {
    auto entry = MakeEntryBase("message", id, parent_id, timestamp);
    entry["message"].data = std::move(*msg);
    return entry;
  }
  return std::visit(
      [&](const auto& rec) -> JsonValue::object_t {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                      std::is_same_v<T, RuntimeContextDeltaRecord> ||
                      std::is_same_v<T, UserPromptRecord> ||
                      std::is_same_v<T, AssistantTurnRecord> ||
                      std::is_same_v<T, ToolExecutionRecord> ||
                      std::is_same_v<T, UserBashRecord>) {
          return MakeEntryBase("message", id, parent_id, timestamp);
        } else if constexpr (std::is_same_v<T, ModelChangeRecord>) {
          auto entry = MakeEntryBase("model_change", id, parent_id, timestamp);
          entry["provider"] = rec.provider;
          entry["modelId"] = rec.model_id;
          return entry;
        } else if constexpr (std::is_same_v<T, ThinkingLevelChangeRecord>) {
          auto entry =
              MakeEntryBase("thinking_level_change", id, parent_id, timestamp);
          entry["thinkingLevel"] = rec.thinking_level;
          return entry;
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          auto entry = MakeEntryBase("usage", id, parent_id, timestamp);
          entry["kind"] = rec.kind;
          entry["provider"] = rec.provider;
          entry["model"] = rec.model;
          entry["usage"] = EncodeUsage(rec.usage);
          if (!rec.note.empty()) {
            entry["note"] = rec.note;
          }
          return entry;
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          return EncodeBranchSummaryEntry(id, parent_id, timestamp, rec);
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          return EncodeCompactionEntry(id, parent_id, timestamp, fallback_ts_ms,
                                       rec);
        } else if constexpr (std::is_same_v<T, LabelRecord>) {
          auto entry = MakeEntryBase("label", id, parent_id, timestamp);
          entry["targetId"] = rec.target_id;
          if (rec.label.has_value() && !rec.label->empty()) {
            entry["label"] = *rec.label;
          }
          return entry;
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          auto entry = MakeEntryBase("session_info", id, parent_id, timestamp);
          if (rec.name.has_value()) {
            entry["name"] = *rec.name;
          }
          return entry;
        } else {
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
}

AssistantTurnRecord DecodeAssistantMessage(const JsonValue::object_t& msg,
                                           std::int64_t fallback_ts_ms) {
  AssistantTurnRecord rec;
  rec.provider = GetStringField(msg, "provider");
  rec.model = GetStringField(msg, "model");
  rec.thinking_level = GetStringField(msg, "thinkingLevel");
  rec.usage = DecodeUsage(FindField(msg, "usage"));
  rec.stop_reason = DecodeStopReason(GetStringField(msg, "stopReason", "stop"));
  rec.error_message = GetStringField(msg, "errorMessage");
  rec.timestamp_ms = GetInt64Field(msg, "timestamp", fallback_ts_ms);

  if (const JsonValue* content_val = FindField(msg, "content");
      content_val != nullptr) {
    if (content_val->is_string()) {
      rec.text = content_val->get_string();
    } else if (content_val->is_array()) {
      const auto& arr = content_val->get_array();
      rec.blocks.reserve(arr.size());
      for (const JsonValue& item : arr) {
        if (!item.is_object()) {
          continue;
        }
        const auto& bobj = item.get_object();
        const std::string type = GetStringField(bobj, "type");
        if (type == "text") {
          const std::string text = GetStringField(bobj, "text");
          const std::string sig = GetStringField(bobj, "textSignature");
          rec.text += text;
          if (!sig.empty() && rec.text_signature.empty()) {
            rec.text_signature = sig;
          }
          rec.blocks.emplace_back(
              pike::ai::TextBlock{.text = text, .signature = sig});
        } else if (type == "thinking") {
          const std::string thinking = GetStringField(bobj, "thinking");
          const std::string sig = GetStringField(bobj, "thinkingSignature");
          rec.reasoning += thinking;
          if (!sig.empty() && rec.reasoning_signature.empty()) {
            rec.reasoning_signature = sig;
          }
          rec.blocks.emplace_back(
              pike::ai::ThinkingBlock{.thinking = thinking, .signature = sig});
        } else if (type == "toolCall" || type == "tool_use") {
          const std::string tc_id = GetStringField(bobj, "id");
          const std::string tc_name = GetStringField(bobj, "name");
          std::string args_json;
          if (const JsonValue* args_val = FindField(bobj, "arguments");
              args_val != nullptr) {
            args_json = args_val->is_string() ? args_val->get_string()
                                              : WriteGenericJson(*args_val);
          } else if (const JsonValue* inp = FindField(bobj, "input");
                     inp != nullptr) {
            args_json =
                inp->is_string() ? inp->get_string() : WriteGenericJson(*inp);
          }
          rec.tool_calls.push_back(ToolCallRecord{
              .id = tc_id,
              .name = tc_name,
              .arguments = args_json,
              .thought_signature = GetStringField(bobj, "thoughtSignature"),
              .tool_namespace = GetStringField(bobj, "namespace"),
          });
          rec.blocks.emplace_back(pike::ai::ToolUseBlock{
              .id = tc_id,
              .name = tc_name,
              .input_json = std::move(args_json),
          });
        }
      }
    }
  }
  return rec;
}

std::string ExtractSystemSectionsText(const JsonValue::object_t& msg) {
  std::string text;
  if (const JsonValue* c = FindField(msg, "content"); c != nullptr) {
    if (c->is_string()) {
      text = c->get_string();
    } else if (c->is_array()) {
      for (const JsonValue& item : c->get_array()) {
        if (item.is_object() &&
            GetStringField(item.get_object(), "type") == "text") {
          if (!text.empty()) {
            text += "\n\n";
          }
          text += GetStringField(item.get_object(), "text");
        }
      }
    }
  }
  if (!text.empty()) {
    return text;
  }
  if (const JsonValue* sections = FindField(msg, "sections");
      sections != nullptr && sections->is_object()) {
    for (const auto& [_, val] : sections->get_object()) {
      if (val.is_string() && !val.get_string().empty()) {
        if (!text.empty()) {
          text += "\n\n";
        }
        text += val.get_string();
      }
    }
  }
  return text;
}

SessionGenesisRecord DecodeSystemMessageAsGenesis(
    const JsonValue::object_t& msg, std::int64_t fallback_ts_ms) {
  return SessionGenesisRecord{
      .frozen_system_prompt = ExtractSystemSectionsText(msg),
      .frozen_tools = DecodeToolSchemasField(msg, "toolsAdded"),
      .timestamp_ms = GetInt64Field(msg, "timestamp", fallback_ts_ms),
  };
}

std::optional<ConversationRecord> DecodeMessageEntry(
    const JsonValue::object_t& entry_obj, std::int64_t fallback_ts_ms,
    bool& saw_genesis) {
  const JsonValue* msg_val = FindField(entry_obj, "message");
  if (msg_val == nullptr || !msg_val->is_object()) {
    return std::nullopt;
  }
  const auto& msg = msg_val->get_object();
  const std::string role = GetStringField(msg, "role");

  if (role == "system") {
    const std::optional<std::string> delta_kind =
        GetOptionalStringField(msg, "deltaKind");
    const JsonValue* removed_val = FindField(msg, "toolsRemoved");
    const bool has_removed = removed_val != nullptr &&
                             removed_val->is_array() &&
                             !removed_val->get_array().empty();
    const bool is_delta = delta_kind.has_value() || has_removed || saw_genesis;

    if (!is_delta) {
      saw_genesis = true;
      return ConversationRecord{
          DecodeSystemMessageAsGenesis(msg, fallback_ts_ms)};
    }
    std::vector<std::string> removed_tools;
    if (has_removed) {
      for (const JsonValue& item : removed_val->get_array()) {
        if (item.is_string() && !item.get_string().empty()) {
          removed_tools.push_back(item.get_string());
        } else if (item.is_object()) {
          if (const std::string n = GetStringField(item.get_object(), "name");
              !n.empty()) {
            removed_tools.push_back(n);
          }
        }
      }
    }
    std::string details_json;
    if (const JsonValue* details = FindField(msg, "details");
        details != nullptr && details->is_object()) {
      (void)glz::write_json(*details, details_json);
    }
    return ConversationRecord{RuntimeContextDeltaRecord{
        .kind = delta_kind.value_or("system_delta"),
        .content = ExtractSystemSectionsText(msg),
        .added_tools = DecodeToolSchemasField(msg, "toolsAdded"),
        .timestamp_ms = GetInt64Field(msg, "timestamp", fallback_ts_ms),
        .removed_tools = std::move(removed_tools),
        .details_json = std::move(details_json),
    }};
  }

  if (role == "user") {
    UserPromptRecord rec;
    rec.timestamp_ms = GetInt64Field(msg, "timestamp", fallback_ts_ms);
    if (const JsonValue* c = FindField(msg, "content"); c != nullptr) {
      DecodeContentBlocks(*c, rec.text, rec.content_blocks,
                          /*populate_blocks_for_single_plain_text=*/false);
    }
    return ConversationRecord{std::move(rec)};
  }

  if (role == "assistant") {
    return ConversationRecord{DecodeAssistantMessage(msg, fallback_ts_ms)};
  }

  if (role == "toolResult") {
    ToolExecutionRecord rec;
    rec.tool_call_id = GetStringField(msg, "toolCallId");
    rec.tool_name = GetStringField(msg, "toolName");
    rec.success = !GetBoolField(msg, "isError", false);
    rec.timestamp_ms = GetInt64Field(msg, "timestamp", fallback_ts_ms);
    const PikeToolResultMetaWire meta =
        DecodeDetailsWithPikeMeta<PikeToolResultMetaWire>(msg,
                                                          rec.details_json);
    rec.arguments_json = meta.arguments_json;
    rec.error_code = meta.error_code;
    rec.error_message = meta.error_message;
    rec.spilled_output_path = meta.spilled_output_path;
    rec.raw_byte_size = meta.raw_byte_size;
    if (const JsonValue* c = FindField(msg, "content"); c != nullptr) {
      DecodeContentBlocks(*c, rec.content, rec.content_blocks,
                          /*populate_blocks_for_single_plain_text=*/false);
    }
    return ConversationRecord{std::move(rec)};
  }

  if (role == "bashExecution") {
    UserBashRecord rec;
    rec.command = GetStringField(msg, "command");
    rec.output = GetStringField(msg, "output");
    rec.exit_code =
        static_cast<std::int32_t>(GetInt64Field(msg, "exitCode", 0));
    rec.cancelled = GetBoolField(msg, "cancelled", false);
    rec.truncated = GetBoolField(msg, "truncated", false);
    rec.full_output_path = GetStringField(msg, "fullOutputPath");
    rec.exclude_from_context = GetBoolField(msg, "excludeFromContext", false);
    rec.success = !rec.cancelled && rec.exit_code == 0;
    rec.timestamp_ms = GetInt64Field(msg, "timestamp", fallback_ts_ms);
    return ConversationRecord{std::move(rec)};
  }

  return std::nullopt;
}

std::optional<ConversationRecord> DecodeEntryObject(
    const JsonValue::object_t& obj, std::int64_t fallback_ts_ms,
    bool& saw_genesis) {
  const std::string type = GetStringField(obj, "type");
  if (type == "message") {
    return DecodeMessageEntry(obj, fallback_ts_ms, saw_genesis);
  }
  if (type == "model_change") {
    return ConversationRecord{ModelChangeRecord{
        .provider = GetStringField(obj, "provider"),
        .model_id = GetStringField(obj, "modelId"),
    }};
  }
  if (type == "thinking_level_change") {
    return ConversationRecord{ThinkingLevelChangeRecord{
        .thinking_level = GetStringField(obj, "thinkingLevel"),
    }};
  }
  if (type == "usage") {
    UsageRecord rec;
    rec.kind = GetStringField(obj, "kind");
    rec.provider = GetStringField(obj, "provider");
    rec.model = GetStringField(obj, "model");
    if (auto u = DecodeUsage(FindField(obj, "usage")); u.has_value()) {
      rec.usage = std::move(*u);
    }
    rec.note = GetStringField(obj, "note");
    return ConversationRecord{std::move(rec)};
  }
  if (type == "compaction") {
    CompactionBoundaryRecord rec;
    rec.summary = GetStringField(obj, "summary");
    rec.first_kept_record_id = GetStringField(obj, "firstKeptEntryId");
    rec.tokens_before = GetInt64Field(obj, "tokensBefore", 0);
    rec.usage = DecodeUsage(FindField(obj, "usage"));
    if (const JsonValue* sys = FindField(obj, "systemMessage");
        sys != nullptr && sys->is_object()) {
      rec.system_checkpoint =
          DecodeSystemMessageAsGenesis(sys->get_object(), fallback_ts_ms);
    }
    const PikeCompactionMetaWire meta =
        DecodeDetailsWithPikeMeta<PikeCompactionMetaWire>(obj,
                                                          rec.details_json);
    rec.compacted_record_count = meta.compacted_record_count;
    rec.kept_record_count = meta.kept_record_count;
    return ConversationRecord{std::move(rec)};
  }
  if (type == "branch_summary") {
    BranchSummaryRecord rec;
    rec.summary = GetStringField(obj, "summary");
    rec.source_record_id = GetStringField(obj, "fromId");
    rec.usage = DecodeUsage(FindField(obj, "usage"));
    const PikeBranchSummaryMetaWire meta =
        DecodeDetailsWithPikeMeta<PikeBranchSummaryMetaWire>(obj,
                                                             rec.details_json);
    rec.source_branch_id = meta.source_branch_id;
    return ConversationRecord{std::move(rec)};
  }
  if (type == "label") {
    LabelRecord rec;
    rec.target_id = GetStringField(obj, "targetId");
    if (const JsonValue* lbl = FindField(obj, "label");
        lbl != nullptr && lbl->is_string() && !lbl->get_string().empty()) {
      rec.label = lbl->get_string();
    }
    return ConversationRecord{std::move(rec)};
  }
  if (type == "session_info") {
    SessionInfoRecord rec;
    if (const JsonValue* name = FindField(obj, "name");
        name != nullptr && name->is_string()) {
      rec.name = name->get_string();
    }
    return ConversationRecord{std::move(rec)};
  }
  return std::nullopt;
}

std::optional<SessionHeader> ParseHeaderFromObject(
    const JsonValue::object_t& obj, std::string_view fallback_cwd = {}) {
  if (GetStringField(obj, "type") != "session") {
    return std::nullopt;
  }
  const std::string id = GetStringField(obj, "id");
  if (id.empty()) {
    return std::nullopt;
  }
  const std::int64_t raw_version = GetInt64Field(obj, "version", 1);
  const int clamped_version = static_cast<int>(std::clamp<std::int64_t>(
      raw_version, 1, std::numeric_limits<int>::max()));
  return SessionHeader{
      .version = clamped_version,
      .id = id,
      .timestamp = GetStringField(obj, "timestamp"),
      .cwd = GetStringField(obj, "cwd", fallback_cwd),
      .parent_session = GetStringField(obj, "parentSession"),
  };
}

std::optional<SessionHeader> ParseHeaderLine(std::string_view line) {
  JsonValue doc{};
  if (const auto ec = glz::read_json(doc, line); ec || !doc.is_object()) {
    return std::nullopt;
  }
  return ParseHeaderFromObject(doc.get_object());
}

std::string_view TrimLine(std::string_view line) noexcept {
  while (!line.empty() && (line.front() == ' ' || line.front() == '\t' ||
                           line.front() == '\r')) {
    line.remove_prefix(1);
  }
  while (!line.empty() &&
         (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
    line.remove_suffix(1);
  }
  return line;
}

// Deterministic 8-hex entry ID for version-1 sessions lacking explicit IDs so
// repeated loads yield identical record identities.
std::string GenerateDeterministicV1Id(
    std::string_view session_id, std::uint64_t entry_index,
    std::unordered_set<std::string>& used_ids) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (const char ch : session_id) {
    hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(ch));
    hash *= 1099511628211ULL;
  }
  hash ^= entry_index;
  for (std::uint64_t attempt = 0; attempt < 1000; ++attempt) {
    const std::uint32_t mixed =
        static_cast<std::uint32_t>(Mix64(hash + attempt));
    std::array<char, 9> hex{};
    std::snprintf(hex.data(), hex.size(), "%08x", mixed);
    std::string candidate{hex.data()};
    if (used_ids.insert(candidate).second) {
      return candidate;
    }
  }
  std::string fallback = "v1-" + std::to_string(entry_index);
  used_ids.insert(fallback);
  return fallback;
}

bool PathsAlias(std::string_view a, std::string_view b) {
  if (a.empty() || b.empty()) {
    return false;
  }
  if (PathsEqual(a, b)) {
    return true;
  }
  std::error_code ec;
  return fs::equivalent(fs::path{a}, fs::path{b}, ec) && !ec;
}

Status WriteFileAtomically(const std::string& target_path,
                           std::string_view body) {
  const std::string tmp_path = target_path + ".tmp." +
                               std::to_string(::getpid()) + "." +
                               GenerateShortHexId();
  pike::UniqueFd fd{
      ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600)};
  if (!fd) {
    return Fail(ErrorCode::kIoError, "Failed to open temporary export file '" +
                                         tmp_path +
                                         "': " + std::strerror(errno))
        .WithSysOrHttpCode(errno);
  }

  std::size_t written = 0;
  while (written < body.size()) {
    const ssize_t n =
        ::write(fd.Get(), body.data() + written, body.size() - written);
    if (n > 0) {
      written += static_cast<std::size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    const int err = errno;
    (void)fd.Close();
    std::error_code rm_ec;
    fs::remove(fs::path{tmp_path}, rm_ec);
    return Fail(ErrorCode::kIoError, "Failed to write export file '" +
                                         target_path +
                                         "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  if (fd.Close() != 0) {
    std::error_code rm_ec;
    fs::remove(fs::path{tmp_path}, rm_ec);
    return Fail(ErrorCode::kIoError,
                "Failed to close export file '" + target_path + "'");
  }

  std::error_code ren_ec;
  fs::rename(fs::path{tmp_path}, fs::path{target_path}, ren_ec);
  if (ren_ec) {
    std::error_code rm_ec;
    fs::remove(fs::path{tmp_path}, rm_ec);
    return Fail(ErrorCode::kIoError, "Failed to finalize export file '" +
                                         target_path +
                                         "': " + ren_ec.message());
  }
  return Ok();
}

}  // namespace

std::string EncodeSessionHeaderLine(const SessionHeader& header) {
  JsonValue::object_t obj;
  obj["type"] = "session";
  obj["version"] = static_cast<double>(
      header.version > 0 ? header.version : kCurrentSessionVersion);
  obj["id"] = header.id;
  obj["timestamp"] = header.timestamp.empty() ? FormatIsoTimestampMs(NowMs())
                                              : header.timestamp;
  obj["cwd"] = header.cwd;
  if (!header.parent_session.empty()) {
    obj["parentSession"] = header.parent_session;
  }
  return WriteGenericJson(obj);
}

std::string EncodeSessionEntryLine(std::string_view id,
                                   std::string_view parent_id,
                                   std::string_view timestamp,
                                   const ConversationRecord& record) {
  const std::int64_t fallback_ts_ms =
      ParseIsoTimestampMs(timestamp).value_or(NowMs());
  return WriteGenericJson(
      EncodeRecordEntry(id, parent_id, timestamp, fallback_ts_ms, record));
}

std::optional<std::string> EncodeMessageObjectJson(
    const ConversationRecord& record, std::int64_t fallback_ts_ms) {
  const std::int64_t ts = fallback_ts_ms != 0 ? fallback_ts_ms : NowMs();
  if (auto msg = TryEncodeMessageObject(record, ts); msg.has_value()) {
    return WriteGenericJson(*msg);
  }
  return std::nullopt;
}

Result<SessionHeader> ReadSessionHeaderOnly(std::string_view file_path) {
  const std::string path{file_path};
  pike::UniqueFd fd{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    return Fail(errno == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                "Failed to open session file '" + path + "'");
  }

  std::string line_buf;
  std::array<char, kHeaderReadChunkBytes> chunk{};
  std::size_t scanned = 0;
  while (scanned < kMaxHeaderScanBytes) {
    const std::size_t to_read =
        std::min(chunk.size(), kMaxHeaderScanBytes - scanned);
    const ssize_t n = ::read(fd.Get(), chunk.data(), to_read);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return Fail(ErrorCode::kIoError,
                  "Failed to read session header from '" + path + "'");
    }
    if (n == 0) {
      break;
    }
    scanned += static_cast<std::size_t>(n);
    std::string_view piece(chunk.data(), static_cast<std::size_t>(n));
    while (!piece.empty()) {
      const std::size_t nl = piece.find('\n');
      if (nl == std::string_view::npos) {
        line_buf.append(piece);
        break;
      }
      line_buf.append(piece.substr(0, nl));
      const std::string_view trimmed = TrimLine(line_buf);
      if (!trimmed.empty()) {
        if (auto hdr = ParseHeaderLine(trimmed); hdr.has_value()) {
          return std::move(*hdr);
        }
        JsonValue probe{};
        if (!glz::read_json(probe, trimmed) && probe.is_object()) {
          return Fail(ErrorCode::kParseError,
                      "Session file '" + path +
                          "' does not begin with a valid session header");
        }
      }
      line_buf.clear();
      piece.remove_prefix(nl + 1);
    }
  }

  const std::string_view trimmed = TrimLine(line_buf);
  if (!trimmed.empty()) {
    if (auto hdr = ParseHeaderLine(trimmed); hdr.has_value()) {
      return std::move(*hdr);
    }
  }
  return Fail(ErrorCode::kParseError,
              "No valid session header found in '" + path + "'");
}

Result<SessionSnapshot> ParseJsonlContent(std::string_view content,
                                          std::string_view file_path,
                                          std::string_view fallback_cwd) {
  SessionSnapshot snap;
  bool saw_header = false;
  bool saw_genesis = false;
  std::size_t pos = 0;
  std::int64_t next_seq = 1;
  std::uint64_t raw_entry_index = 0;
  std::string prev_v1_id;
  std::unordered_set<std::string> used_ids;
  std::unordered_map<std::string, std::string> skipped_parent_remap;

  auto resolve_parent = [&](std::string parent) -> std::string {
    std::size_t hops = 0;
    while (!parent.empty() && hops < 128) {
      const auto it = skipped_parent_remap.find(parent);
      if (it == skipped_parent_remap.end()) {
        break;
      }
      parent = it->second;
      ++hops;
    }
    return parent;
  };

  while (pos < content.size()) {
    const std::size_t nl = content.find('\n', pos);
    const std::string_view raw_line = nl == std::string_view::npos
                                          ? content.substr(pos)
                                          : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1;

    const std::string_view line = TrimLine(raw_line);
    if (line.empty()) {
      continue;
    }

    JsonValue doc{};
    if (const auto ec = glz::read_json(doc, line); ec || !doc.is_object()) {
      // Skip crash-truncated or malformed lines cleanly.
      continue;
    }
    const auto& obj = doc.get_object();

    if (!saw_header) {
      auto hdr = ParseHeaderFromObject(obj, fallback_cwd);
      if (!hdr.has_value()) {
        return Fail(ErrorCode::kParseError, "Invalid session header in '" +
                                                std::string{file_path} + "'");
      }
      saw_header = true;
      snap.header = std::move(*hdr);
      snap.summary.session_id = snap.header.id;
      snap.summary.path = std::string{file_path};
      snap.summary.cwd = snap.header.cwd;
      snap.summary.parent_session_path = snap.header.parent_session;
      snap.summary.created_ms =
          ParseIsoTimestampMs(snap.header.timestamp).value_or(NowMs());
      snap.summary.updated_ms = snap.summary.created_ms;
      continue;
    }

    ++raw_entry_index;
    std::string id = GetStringField(obj, "id");
    std::string parent_id;
    if (snap.header.version < 2 && id.empty()) {
      id = GenerateDeterministicV1Id(snap.header.id, raw_entry_index, used_ids);
      parent_id = prev_v1_id;
    } else {
      if (id.empty()) {
        id = GenerateDeterministicV1Id(snap.header.id, raw_entry_index,
                                       used_ids);
      } else {
        used_ids.insert(id);
      }
      parent_id = GetStringField(obj, "parentId");
    }
    parent_id = resolve_parent(std::move(parent_id));
    prev_v1_id = id;

    const std::string ts = GetStringField(obj, "timestamp");
    const std::int64_t ms =
        ParseIsoTimestampMs(ts).value_or(snap.summary.updated_ms);
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);

    auto decoded = DecodeEntryObject(obj, ms, saw_genesis);
    if (!decoded.has_value()) {
      // Unknown entry type (e.g. custom, custom_message, context_edit): remap
      // children to its parent so the DAG remains connected.
      skipped_parent_remap.emplace(id, parent_id);
      continue;
    }

    if (snap.summary.first_message.empty()) {
      if (const auto* u = std::get_if<UserPromptRecord>(&*decoded)) {
        snap.summary.first_message = SanitizeSessionName(u->text);
      }
    }
    if (const auto* info = std::get_if<SessionInfoRecord>(&*decoded)) {
      snap.summary.name = SanitizeSessionName(info->name.value_or(""));
    }
    if (IsCountedMessageRecord(*decoded)) {
      ++snap.summary.message_count;
    }

    snap.records.push_back(StoredRecord{
        .id = std::move(id),
        .parent_id = std::move(parent_id),
        .seq = next_seq++,
        .timestamp = ts,
        .created_at_ms = ms,
        .record = std::move(*decoded),
    });
  }

  if (!saw_header) {
    return Fail(ErrorCode::kParseError, "Session file '" +
                                            std::string{file_path} +
                                            "' has no valid session header");
  }

  snap.summary.record_count = snap.records.size();
  snap.summary.title = !snap.summary.name.empty() ? snap.summary.name
                                                  : snap.summary.first_message;
  if (!snap.records.empty()) {
    snap.summary.active_record_id = snap.records.back().id;
  }
  return snap;
}

Result<SessionSnapshot> ParseSnapshotFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd) {
  const std::string resolved = NormalizePath(input_path, fallback_cwd);
  PIKE_ASSIGN_OR_RETURN(std::string content, pike::ReadFileToString(resolved));
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap,
                        ParseJsonlContent(content, resolved, fallback_cwd));

  if (snap.summary.created_ms == 0) {
    struct stat st{};
    if (::stat(resolved.c_str(), &st) == 0) {
      const std::int64_t mtime_ms =
          static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000 +
          static_cast<std::int64_t>(st.st_mtim.tv_nsec) / 1'000'000;
      snap.summary.created_ms = mtime_ms;
      snap.summary.updated_ms = std::max(snap.summary.updated_ms, mtime_ms);
    }
  }
  return snap;
}

Result<std::string> ExportSnapshotToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view default_cwd, std::string_view output_path,
    std::string_view source_session_path) {
  const std::string base_cwd = default_cwd.empty() ? CurrentWorkingDirectory()
                                                   : NormalizePath(default_cwd);
  const std::string sid = header.id.empty() ? "session" : header.id;
  const std::string target_path =
      output_path.empty()
          ? (fs::path{base_cwd} / ("pike-session-" + sid + ".jsonl")).string()
          : NormalizePath(output_path, base_cwd);

  if (!source_session_path.empty() &&
      PathsAlias(target_path, source_session_path)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "export output path must not overwrite the active session file");
  }

  std::error_code ec;
  const fs::path parent = fs::path{target_path}.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      return Fail(ErrorCode::kIoError, "Failed to create export directory '" +
                                           parent.string() +
                                           "': " + ec.message());
    }
  }

  SessionHeader out_hdr = header;
  out_hdr.version = kCurrentSessionVersion;
  if (out_hdr.cwd.empty()) {
    out_hdr.cwd = base_cwd;
  }
  if (out_hdr.timestamp.empty()) {
    out_hdr.timestamp = FormatIsoTimestampMs(NowMs());
  }

  std::string body = EncodeSessionHeaderLine(out_hdr);
  body.push_back('\n');
  for (const StoredRecord& rec : records) {
    const std::string ts = rec.timestamp.empty()
                               ? FormatIsoTimestampMs(rec.created_at_ms)
                               : rec.timestamp;
    body += EncodeSessionEntryLine(rec.id, rec.parent_id, ts, rec.record);
    body.push_back('\n');
  }

  PIKE_TRY(WriteFileAtomically(target_path, body));
  return target_path;
}

bool IsCountedMessageRecord(const ConversationRecord& record) noexcept {
  return std::holds_alternative<UserPromptRecord>(record) ||
         std::holds_alternative<AssistantTurnRecord>(record) ||
         std::holds_alternative<ToolExecutionRecord>(record) ||
         std::holds_alternative<UserBashRecord>(record);
}

}  // namespace pike::session::detail

namespace pike::session {

std::string EncodeSessionHeaderJson(std::string_view session_id,
                                    std::string_view timestamp,
                                    std::string_view cwd,
                                    std::string_view parent_session) {
  return detail::EncodeSessionHeaderLine(SessionHeader{
      .version = kCurrentSessionVersion,
      .id = std::string{session_id},
      .timestamp = std::string{timestamp},
      .cwd = std::string{cwd},
      .parent_session = std::string{parent_session},
  });
}

std::string EncodeSessionEntryJson(std::string_view id,
                                   std::string_view parent_id,
                                   std::string_view timestamp,
                                   const ConversationRecord& record) {
  return detail::EncodeSessionEntryLine(id, parent_id, timestamp, record);
}

std::optional<std::string> EncodeSessionMessageJson(
    const ConversationRecord& record, std::int64_t fallback_ts_ms) {
  return detail::EncodeMessageObjectJson(record, fallback_ts_ms);
}

}  // namespace pike::session
