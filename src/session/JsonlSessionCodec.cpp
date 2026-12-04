#include "JsonlSessionCodec.hpp"

#include "GeneratedId.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/UniqueFd.hpp"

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
#include <filesystem>
#include <limits>
#include <map>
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
namespace {
namespace jsonl_codec {

namespace fs = std::filesystem;

constexpr std::size_t kMaxHeaderScanBytes =
    std::size_t{1024} * std::size_t{1024};
constexpr std::size_t kHeaderReadChunkBytes = 4096U;
constexpr std::string_view kPikeDetailsKey = "_pike";
constexpr std::string_view kRawDetailsKey = "_raw_details";

using JsonNumber = std::variant<std::int64_t, std::uint64_t, double>;

// Single-source snake_case Wire Structs for Pike-specific metadata embedded
// inside standard JSONL `details._pike` objects without polluting top-level
// entry fields.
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

void WriteMeta(pike::json::Writer& writer, const PikeToolResultMetaWire& meta) {
  writer.BeginObject();
  writer.Field("arguments_json", meta.arguments_json);
  writer.Field("error_code", meta.error_code);
  writer.Field("error_message", meta.error_message);
  writer.Field("spilled_output_path", meta.spilled_output_path);
  writer.Field("raw_byte_size", static_cast<std::uint64_t>(meta.raw_byte_size));
  writer.EndObject();
}

void WriteMeta(pike::json::Writer& writer, const PikeCompactionMetaWire& meta) {
  writer.BeginObject();
  writer.Field("compacted_record_count",
               static_cast<std::uint64_t>(meta.compacted_record_count));
  writer.Field("kept_record_count",
               static_cast<std::uint64_t>(meta.kept_record_count));
  writer.EndObject();
}

void WriteMeta(pike::json::Writer& writer,
               const PikeBranchSummaryMetaWire& meta) {
  writer.BeginObject();
  writer.Field("source_branch_id", meta.source_branch_id);
  writer.EndObject();
}

template <typename MetaWire>
std::string WriteMetaJson(const MetaWire& meta) {
  pike::json::Writer writer;
  WriteMeta(writer, meta);
  return writer.Finish();
}

bool ReadMeta(pike::json::View view, PikeToolResultMetaWire& out) {
  if (!view.IsObject()) {
    return false;
  }
  for (auto it = view.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const pike::json::View val = it.Value();
    if (key == "arguments_json") {
      const auto s = val.AsString();
      if (!s.has_value()) {
        return false;
      }
      out.arguments_json = std::string{*s};
    } else if (key == "error_code") {
      const auto s = val.AsString();
      if (!s.has_value()) {
        return false;
      }
      out.error_code = std::string{*s};
    } else if (key == "error_message") {
      const auto s = val.AsString();
      if (!s.has_value()) {
        return false;
      }
      out.error_message = std::string{*s};
    } else if (key == "spilled_output_path") {
      const auto s = val.AsString();
      if (!s.has_value()) {
        return false;
      }
      out.spilled_output_path = std::string{*s};
    } else if (key == "raw_byte_size") {
      const auto u = val.AsUint64();
      if (!u.has_value()) {
        return false;
      }
      out.raw_byte_size = static_cast<std::size_t>(*u);
    }
  }
  return true;
}

bool ReadMeta(pike::json::View view, PikeCompactionMetaWire& out) {
  if (!view.IsObject()) {
    return false;
  }
  for (auto it = view.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const pike::json::View val = it.Value();
    if (key == "compacted_record_count") {
      const auto u = val.AsUint64();
      if (!u.has_value()) {
        return false;
      }
      out.compacted_record_count = static_cast<std::size_t>(*u);
    } else if (key == "kept_record_count") {
      const auto u = val.AsUint64();
      if (!u.has_value()) {
        return false;
      }
      out.kept_record_count = static_cast<std::size_t>(*u);
    }
  }
  return true;
}

bool ReadMeta(pike::json::View view, PikeBranchSummaryMetaWire& out) {
  if (!view.IsObject()) {
    return false;
  }
  for (auto it = view.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const pike::json::View val = it.Value();
    if (key == "source_branch_id") {
      const auto s = val.AsString();
      if (!s.has_value()) {
        return false;
      }
      out.source_branch_id = std::string{*s};
    }
  }
  return true;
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

void WriteParentIdField(pike::json::Writer& writer,
                        std::string_view parent_id) {
  if (parent_id.empty()) {
    writer.NullField("parentId");
  } else {
    writer.Field("parentId", parent_id);
  }
}

void WriteEntryEnvelope(pike::json::Writer& writer, std::string_view type,
                        std::string_view id, std::string_view parent_id,
                        std::string_view timestamp) {
  writer.Field("type", type);
  writer.Field("id", id);
  WriteParentIdField(writer, parent_id);
  writer.Field("timestamp", timestamp);
}

std::string ResolveTimestamp(std::string_view timestamp) {
  return timestamp.empty() ? FormatIsoTimestampMs(NowMs())
                           : std::string{timestamp};
}

pike::json::RawJson RawJsonOrEmptyObject(std::string_view raw) {
  if (!raw.empty() && pike::json::ParseDoc(raw).has_value()) {
    return pike::json::RawJson{std::string{raw}};
  }
  return pike::json::RawJson{"{}"};
}

std::string UnwrapViewStringOrRaw(pike::json::View view) {
  if (const auto s = view.AsString(); s.has_value()) {
    return std::string{*s};
  }
  return view.AsRawJson();
}

std::optional<JsonNumber> ReadJsonNumber(pike::json::View view) noexcept {
  if (view.IsInt()) {
    if (const auto i = view.AsInt64(); i.has_value()) {
      return JsonNumber{*i};
    }
  }
  if (view.IsUint()) {
    if (const auto u = view.AsUint64(); u.has_value()) {
      return JsonNumber{*u};
    }
  }
  if (view.IsNumber()) {
    if (const auto d = view.AsDouble(); d.has_value()) {
      return JsonNumber{*d};
    }
  }
  return std::nullopt;
}

std::optional<std::int64_t> SafeNumberToInt64(const JsonNumber& v) noexcept {
  if (const auto* i = std::get_if<std::int64_t>(&v)) {
    return *i;
  }
  if (const auto* u = std::get_if<std::uint64_t>(&v)) {
    return *u <= static_cast<std::uint64_t>(
                     std::numeric_limits<std::int64_t>::max())
               ? std::optional<std::int64_t>{static_cast<std::int64_t>(*u)}
               : std::nullopt;
  }
  const double d = std::get<double>(v);
  constexpr double kBound = 9223372036854775808.0;
  if (!std::isfinite(d) || d < -kBound || d >= kBound) {
    return std::nullopt;
  }
  return static_cast<std::int64_t>(d);
}

std::int64_t ViewInt64(pike::json::View view,
                       std::int64_t fallback = 0) noexcept {
  const auto num = ReadJsonNumber(view);
  return num.has_value() ? SafeNumberToInt64(*num).value_or(fallback)
                         : fallback;
}

template <typename MetaWire>
std::optional<pike::json::RawJson> EncodeDetailsWithPikeMeta(
    std::string_view details_json, const MetaWire& meta) {
  const bool has_meta = !meta.Empty();
  if (details_json.empty() && !has_meta) {
    return std::nullopt;
  }
  if (!has_meta) {
    return pike::json::RawJson{pike::json::ParseDoc(details_json).has_value()
                                   ? std::string{details_json}
                                   : pike::json::QuoteString(details_json)};
  }

  pike::json::Object det_obj;
  if (!details_json.empty()) {
    auto doc = pike::json::ParseDoc(details_json);
    if (doc.has_value() && doc->Root().IsObject()) {
      for (auto it = doc->Root().ObjectIter(); it.Next();) {
        det_obj.insert_or_assign(
            std::string{it.Key()},
            pike::json::Value{pike::json::RawJson{it.Value().AsRawJson()}});
      }
    } else {
      det_obj.insert_or_assign(
          std::string{kRawDetailsKey},
          doc.has_value() ? pike::json::Value{pike::json::RawJson{
                                std::string{details_json}}}
                          : pike::json::Value{std::string{details_json}});
    }
  }
  det_obj.insert_or_assign(
      std::string{kPikeDetailsKey},
      pike::json::Value{pike::json::RawJson{WriteMetaJson(meta)}});
  return pike::json::RawJson{
      pike::json::Write(pike::json::Value{std::move(det_obj)})};
}

template <typename MetaWire>
MetaWire DecodeDetailsWithPikeMeta(pike::json::View details_view,
                                   std::string& out_details_json) {
  MetaWire meta{};
  if (!details_view || details_view.IsNull()) {
    return meta;
  }
  if (!details_view.IsObject()) {
    out_details_json = UnwrapViewStringOrRaw(details_view);
    return meta;
  }
  pike::json::Object remaining;
  pike::json::View pike_view{};
  pike::json::View raw_details_view{};
  for (auto it = details_view.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    if (key == kPikeDetailsKey) {
      pike_view = it.Value();
      continue;
    }
    if (key == kRawDetailsKey) {
      raw_details_view = it.Value();
    }
    remaining.insert_or_assign(
        std::string{key},
        pike::json::Value{pike::json::RawJson{it.Value().AsRawJson()}});
  }
  if (pike_view) {
    MetaWire parsed{};
    if (ReadMeta(pike_view, parsed)) {
      meta = std::move(parsed);
    }
  }
  if (remaining.size() == 1 && remaining.contains(kRawDetailsKey)) {
    out_details_json = UnwrapViewStringOrRaw(raw_details_view);
    return meta;
  }
  if (!remaining.empty()) {
    out_details_json =
        pike::json::Write(pike::json::Value{std::move(remaining)});
  }
  return meta;
}

void WriteUsageField(pike::json::Writer& writer, std::string_view key,
                     const pike::ai::TokenUsage& u) {
  writer.BeginObject(key);
  writer.Field("input", u.input);
  writer.Field("output", u.output);
  writer.Field("cacheRead", u.cache_read);
  writer.Field("cacheWrite", u.cache_write);
  if (u.cache_write_1h.has_value()) {
    writer.Field("cacheWrite1h", *u.cache_write_1h);
  }
  if (u.reasoning.has_value()) {
    writer.Field("reasoning", *u.reasoning);
  }
  writer.Field("totalTokens", u.total_tokens);
  if (u.cost.has_value()) {
    writer.BeginObject("cost");
    writer.Field("input", u.cost->input);
    writer.Field("output", u.cost->output);
    writer.Field("cacheRead", u.cost->cache_read);
    writer.Field("cacheWrite", u.cost->cache_write);
    writer.Field("total", u.cost->total);
    if (u.cost->total_from_provider) {
      writer.Field("totalFromProvider", true);
    }
    writer.EndObject();
  }
  writer.EndObject();
}

std::optional<pike::ai::TokenUsage> DecodeUsage(pike::json::View view) {
  if (!view.IsObject()) {
    return std::nullopt;
  }
  const auto cache_write_1h_num = ReadJsonNumber(view.Find("cacheWrite1h"));
  const auto reasoning_num = ReadJsonNumber(view.Find("reasoning"));
  pike::ai::TokenUsage u{
      .input = ViewInt64(view.Find("input"), 0),
      .output = ViewInt64(view.Find("output"), 0),
      .cache_read = ViewInt64(view.Find("cacheRead"), 0),
      .cache_write = ViewInt64(view.Find("cacheWrite"), 0),
      .cache_write_1h = cache_write_1h_num.has_value()
                            ? SafeNumberToInt64(*cache_write_1h_num)
                            : std::nullopt,
      .reasoning = reasoning_num.has_value() ? SafeNumberToInt64(*reasoning_num)
                                             : std::nullopt,
      .total_tokens = ViewInt64(view.Find("totalTokens"), 0),
  };
  if (const pike::json::View cost = view.Find("cost"); cost.IsObject()) {
    const auto finite_double = [&cost](std::string_view field) -> double {
      const double val = cost.GetDouble(field).value_or(0.0);
      return std::isfinite(val) ? val : 0.0;
    };
    u.cost = pike::ai::TokenCost{
        .input = finite_double("input"),
        .output = finite_double("output"),
        .cache_read = finite_double("cacheRead"),
        .cache_write = finite_double("cacheWrite"),
        .total = finite_double("total"),
        .total_from_provider =
            cost.GetBool("totalFromProvider").value_or(false),
    };
  }
  return u;
}

void WriteToolSchemasField(pike::json::Writer& writer, std::string_view key,
                           std::span<const pike::ai::ToolSchema> schemas) {
  writer.BeginArray(key);
  for (const pike::ai::ToolSchema& t : schemas) {
    writer.BeginObject();
    writer.Field("name", t.name);
    writer.Field("description", t.description);
    writer.Field("parameters", RawJsonOrEmptyObject(t.parameters_json));
    writer.EndObject();
  }
  writer.EndArray();
}

std::vector<pike::ai::ToolSchema> DecodeToolSchemas(pike::json::View view) {
  std::vector<pike::ai::ToolSchema> out;
  if (!view.IsArray()) {
    return out;
  }
  out.reserve(view.Size());
  for (auto it = view.ArrayIter(); it.Next();) {
    const pike::json::View item = it.Value();
    if (!item.IsObject()) {
      continue;
    }
    const std::string_view name = item.GetString("name").value_or("");
    if (name.empty()) {
      continue;
    }
    std::string params_json;
    if (const pike::json::View params = item.Find("parameters");
        params && !params.IsNull()) {
      params_json = params.AsRawJson();
    }
    out.push_back({
        .name = std::string{name},
        .description = std::string{item.GetString("description").value_or("")},
        .parameters_json = std::move(params_json),
    });
  }
  return out;
}

void WriteContentBlocksField(pike::json::Writer& writer, std::string_view key,
                             std::span<const pike::ai::ContentBlock> blocks) {
  writer.BeginArray(key);
  for (const pike::ai::ContentBlock& blk : blocks) {
    std::visit(
        [&writer](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            writer.BeginObject();
            writer.Field("type", "text");
            writer.Field("text", item.text);
            if (!item.signature.empty()) {
              writer.Field("textSignature", item.signature);
            }
            writer.EndObject();
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            writer.BeginObject();
            writer.Field("type", "image");
            writer.Field("data", item.data);
            writer.Field("mimeType", item.mime_type);
            writer.EndObject();
          } else {
            static_assert(false, "unhandled content block");
          }
        },
        blk);
  }
  writer.EndArray();
}

void DecodeContentBlocks(pike::json::View content, std::string& out_text,
                         std::vector<pike::ai::ContentBlock>& out_blocks) {
  if (!content || content.IsNull()) {
    return;
  }
  if (const auto s = content.AsString(); s.has_value()) {
    out_text = std::string{*s};
    return;
  }
  if (!content.IsArray()) {
    return;
  }
  std::vector<pike::ai::ContentBlock> parsed;
  parsed.reserve(content.Size());
  std::string combined;
  bool has_image = false;
  bool has_signature = false;
  for (auto it = content.ArrayIter(); it.Next();) {
    const pike::json::View item = it.Value();
    if (!item.IsObject()) {
      continue;
    }
    const std::string_view type = item.GetString("type").value_or("");
    if (type == "text") {
      const std::string text{item.GetString("text").value_or("")};
      const std::string sig{item.GetString("textSignature").value_or("")};
      has_signature |= !sig.empty();
      if (!combined.empty() && !text.empty()) {
        combined += '\n';
      }
      combined += text;
      parsed.emplace_back(pike::ai::TextBlock{.text = text, .signature = sig});
    } else if (type == "image") {
      has_image = true;
      parsed.emplace_back(pike::ai::ImageBlock{
          .data = std::string{item.GetString("data").value_or("")},
          .mime_type = std::string{item.GetString("mimeType").value_or("")},
      });
    }
  }
  out_text = std::move(combined);
  if (has_image || has_signature || parsed.size() > 1) {
    out_blocks = std::move(parsed);
  }
}

std::string EncodeStopReason(std::string_view r) {
  return r == "tool_calls" ? "toolUse" : (r.empty() ? "stop" : std::string{r});
}

std::string DecodeStopReason(std::string_view r) {
  return r == "toolUse" ? "tool_calls" : (r.empty() ? "stop" : std::string{r});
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
  return provider.empty() ? "pike" : std::string{provider};
}

void WriteToolCallBlock(pike::json::Writer& writer, const std::string& id,
                        const std::string& name, const std::string& arguments,
                        const ToolCallRecord* meta) {
  writer.BeginObject();
  writer.Field("type", "toolCall");
  writer.Field("id", id);
  writer.Field("name", name);
  writer.Field("arguments", RawJsonOrEmptyObject(arguments));
  if (meta != nullptr && !meta->thought_signature.empty()) {
    writer.Field("thoughtSignature", meta->thought_signature);
  }
  if (meta != nullptr && !meta->tool_namespace.empty()) {
    writer.Field("namespace", meta->tool_namespace);
  }
  writer.EndObject();
}

std::string EncodeGenesisJson(const SessionGenesisRecord& rec,
                              std::int64_t fallback_ts_ms) {
  pike::json::Writer writer;
  writer.BeginObject();
  writer.Field("role", "system");
  writer.Field("content", rec.frozen_system_prompt);
  if (!rec.frozen_tools.empty()) {
    WriteToolSchemasField(writer, "toolsAdded", rec.frozen_tools);
  }
  writer.Field("timestamp",
               rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  writer.EndObject();
  return writer.Finish();
}

std::string EncodeAssistantJson(const AssistantTurnRecord& rec,
                                std::int64_t fallback_ts_ms) {
  std::unordered_map<std::string_view, const ToolCallRecord*> meta_by_id;
  meta_by_id.reserve(rec.tool_calls.size());
  for (const ToolCallRecord& tc : rec.tool_calls) {
    meta_by_id.emplace(tc.id, &tc);
  }

  pike::json::Writer writer;
  writer.BeginObject();
  writer.Field("role", "assistant");
  writer.BeginArray("content");
  if (!rec.blocks.empty()) {
    for (const pike::ai::AssistantBlock& blk : rec.blocks) {
      std::visit(
          [&writer, &meta_by_id](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
              writer.BeginObject();
              writer.Field("type", "text");
              writer.Field("text", item.text);
              if (!item.signature.empty()) {
                writer.Field("textSignature", item.signature);
              }
              writer.EndObject();
            } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
              writer.BeginObject();
              writer.Field("type", "thinking");
              writer.Field("thinking", item.thinking);
              if (!item.signature.empty()) {
                writer.Field("thinkingSignature", item.signature);
              }
              writer.EndObject();
            } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
              const auto it = meta_by_id.find(item.id);
              WriteToolCallBlock(writer, item.id, item.name, item.input_json,
                                 it != meta_by_id.end() ? it->second : nullptr);
            } else {
              static_assert(false, "unhandled assistant block");
            }
          },
          blk);
    }
  } else {
    if (!rec.reasoning.empty() || !rec.reasoning_signature.empty()) {
      writer.BeginObject();
      writer.Field("type", "thinking");
      writer.Field("thinking", rec.reasoning);
      if (!rec.reasoning_signature.empty()) {
        writer.Field("thinkingSignature", rec.reasoning_signature);
      }
      writer.EndObject();
    }
    if (!rec.text.empty() || !rec.text_signature.empty()) {
      writer.BeginObject();
      writer.Field("type", "text");
      writer.Field("text", rec.text);
      if (!rec.text_signature.empty()) {
        writer.Field("textSignature", rec.text_signature);
      }
      writer.EndObject();
    }
    for (const ToolCallRecord& tc : rec.tool_calls) {
      WriteToolCallBlock(writer, tc.id, tc.name, tc.arguments, &tc);
    }
  }
  writer.EndArray();
  writer.Field("api", InferAssistantApi(rec.provider));
  writer.Field("provider", rec.provider);
  writer.Field("model", rec.model);
  if (!rec.thinking_level.empty()) {
    writer.Field("thinkingLevel", rec.thinking_level);
  }
  if (rec.usage.has_value()) {
    WriteUsageField(writer, "usage", *rec.usage);
  }
  writer.Field("stopReason", EncodeStopReason(rec.stop_reason));
  if (!rec.error_message.empty()) {
    writer.Field("errorMessage", rec.error_message);
  }
  writer.Field("timestamp",
               rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  writer.EndObject();
  return writer.Finish();
}

std::optional<std::string> TryEncodeMessageJson(
    const ConversationRecord& record, std::int64_t fallback_ts_ms) {
  return std::visit(
      [fallback_ts_ms](const auto& rec) -> std::optional<std::string> {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, SessionGenesisRecord>) {
          return EncodeGenesisJson(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
          pike::json::Writer writer;
          writer.BeginObject();
          writer.Field("role", "system");
          writer.Field("content", rec.content);
          if (!rec.kind.empty()) {
            writer.Field("deltaKind", rec.kind);
          }
          if (!rec.added_tools.empty()) {
            WriteToolSchemasField(writer, "toolsAdded", rec.added_tools);
          }
          if (!rec.removed_tools.empty()) {
            writer.BeginArray("toolsRemoved");
            for (const std::string& n : rec.removed_tools) {
              writer.BeginObject();
              writer.Field("name", n);
              writer.EndObject();
            }
            writer.EndArray();
          }
          if (!rec.details_json.empty()) {
            if (auto doc = pike::json::ParseDoc(rec.details_json);
                doc.has_value() && doc->Root().IsObject() &&
                doc->Root().Size() > 0) {
              writer.RawField("details",
                              pike::json::Write(doc->Root().ToValue()));
            }
          }
          writer.Field("timestamp", rec.timestamp_ms != 0 ? rec.timestamp_ms
                                                          : fallback_ts_ms);
          writer.EndObject();
          return writer.Finish();
        } else if constexpr (std::is_same_v<T, UserPromptRecord>) {
          pike::json::Writer writer;
          writer.BeginObject();
          writer.Field("role", "user");
          if (!rec.content_blocks.empty()) {
            WriteContentBlocksField(writer, "content", rec.content_blocks);
          } else {
            writer.Field("content", rec.text);
          }
          writer.Field("timestamp", rec.timestamp_ms != 0 ? rec.timestamp_ms
                                                          : fallback_ts_ms);
          writer.EndObject();
          return writer.Finish();
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          return EncodeAssistantJson(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          const PikeToolResultMetaWire meta{
              .arguments_json = rec.arguments_json,
              .error_code = rec.error_code,
              .error_message = rec.error_message,
              .spilled_output_path = rec.spilled_output_path,
              .raw_byte_size = rec.raw_byte_size,
          };
          pike::json::Writer writer;
          writer.BeginObject();
          writer.Field("role", "toolResult");
          writer.Field("toolCallId", rec.tool_call_id);
          writer.Field("toolName", rec.tool_name);
          if (!rec.content_blocks.empty()) {
            WriteContentBlocksField(writer, "content", rec.content_blocks);
          } else {
            writer.BeginArray("content");
            writer.BeginObject();
            writer.Field("type", "text");
            writer.Field("text", rec.content);
            writer.EndObject();
            writer.EndArray();
          }
          writer.OptField("details",
                          EncodeDetailsWithPikeMeta(rec.details_json, meta));
          writer.Field("isError", !rec.success);
          writer.Field("timestamp", rec.timestamp_ms != 0 ? rec.timestamp_ms
                                                          : fallback_ts_ms);
          writer.EndObject();
          return writer.Finish();
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          pike::json::Writer writer;
          writer.BeginObject();
          writer.Field("role", "bashExecution");
          writer.Field("command", rec.command);
          writer.Field("output", rec.output);
          writer.Field("exitCode", static_cast<std::int64_t>(rec.exit_code));
          writer.Field("cancelled", rec.cancelled);
          writer.Field("truncated", rec.truncated);
          if (!rec.full_output_path.empty()) {
            writer.Field("fullOutputPath", rec.full_output_path);
          }
          if (rec.exclude_from_context) {
            writer.Field("excludeFromContext", true);
          }
          writer.Field("timestamp", rec.timestamp_ms != 0 ? rec.timestamp_ms
                                                          : fallback_ts_ms);
          writer.EndObject();
          return writer.Finish();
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

std::string ExtractSystemSectionsText(pike::json::View msg) {
  std::string text;
  if (const pike::json::View content = msg.Find("content");
      content && !content.IsNull()) {
    if (const auto s = content.AsString(); s.has_value()) {
      text = std::string{*s};
    } else if (content.IsArray()) {
      for (auto it = content.ArrayIter(); it.Next();) {
        const pike::json::View item = it.Value();
        if (item.IsObject() && item.GetString("type").value_or("") == "text") {
          if (!text.empty()) {
            text += "\n\n";
          }
          text += item.GetString("text").value_or("");
        }
      }
    }
  }
  if (!text.empty()) {
    return text;
  }
  const pike::json::View sections = msg.Find("sections");
  if (!sections.IsObject()) {
    return text;
  }
  std::map<std::string_view, pike::json::View> sorted_sections;
  for (auto it = sections.ObjectIter(); it.Next();) {
    sorted_sections.insert_or_assign(it.Key(), it.Value());
  }
  for (const auto& [_, val] : sorted_sections) {
    if (const auto piece = val.AsString();
        piece.has_value() && !piece->empty()) {
      if (!text.empty()) {
        text += "\n\n";
      }
      text += *piece;
    }
  }
  return text;
}

SessionGenesisRecord DecodeSystemAsGenesis(pike::json::View msg,
                                           std::int64_t fallback_ts_ms) {
  return {.frozen_system_prompt = ExtractSystemSectionsText(msg),
          .frozen_tools = DecodeToolSchemas(msg.Find("toolsAdded")),
          .timestamp_ms = ViewInt64(msg.Find("timestamp"), fallback_ts_ms)};
}

AssistantTurnRecord DecodeAssistantMessage(pike::json::View msg,
                                           std::int64_t fallback_ts_ms) {
  AssistantTurnRecord rec{
      .provider = std::string{msg.GetString("provider").value_or("")},
      .model = std::string{msg.GetString("model").value_or("")},
      .thinking_level =
          std::string{msg.GetString("thinkingLevel").value_or("")},
      .usage = DecodeUsage(msg.Find("usage")),
      .stop_reason =
          DecodeStopReason(msg.GetString("stopReason").value_or("stop")),
      .error_message = std::string{msg.GetString("errorMessage").value_or("")},
      .timestamp_ms = ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
  };
  const pike::json::View content = msg.Find("content");
  if (!content || content.IsNull()) {
    return rec;
  }
  if (const auto s = content.AsString(); s.has_value()) {
    rec.text = std::string{*s};
    return rec;
  }
  if (!content.IsArray()) {
    return rec;
  }
  rec.blocks.reserve(content.Size());
  for (auto it = content.ArrayIter(); it.Next();) {
    const pike::json::View b = it.Value();
    if (!b.IsObject()) {
      continue;
    }
    const std::string_view type = b.GetString("type").value_or("");
    if (type == "text") {
      const std::string text{b.GetString("text").value_or("")};
      const std::string sig{b.GetString("textSignature").value_or("")};
      rec.text += text;
      if (!sig.empty() && rec.text_signature.empty()) {
        rec.text_signature = sig;
      }
      rec.blocks.emplace_back(
          pike::ai::TextBlock{.text = text, .signature = sig});
    } else if (type == "thinking") {
      const std::string thinking{b.GetString("thinking").value_or("")};
      const std::string sig{b.GetString("thinkingSignature").value_or("")};
      rec.reasoning += thinking;
      if (!sig.empty() && rec.reasoning_signature.empty()) {
        rec.reasoning_signature = sig;
      }
      rec.blocks.emplace_back(
          pike::ai::ThinkingBlock{.thinking = thinking, .signature = sig});
    } else if (type == "toolCall" || type == "tool_use") {
      const std::string tc_id{b.GetString("id").value_or("")};
      const std::string tc_name{b.GetString("name").value_or("")};
      std::string args_json;
      if (const pike::json::View args = b.Find("arguments");
          args && !args.IsNull()) {
        args_json = UnwrapViewStringOrRaw(args);
      } else if (const pike::json::View input = b.Find("input");
                 input && !input.IsNull()) {
        args_json = UnwrapViewStringOrRaw(input);
      }
      rec.tool_calls.push_back({
          .id = tc_id,
          .name = tc_name,
          .arguments = args_json,
          .thought_signature =
              std::string{b.GetString("thoughtSignature").value_or("")},
          .tool_namespace = std::string{b.GetString("namespace").value_or("")},
      });
      rec.blocks.emplace_back(pike::ai::ToolUseBlock{
          .id = tc_id, .name = tc_name, .input_json = std::move(args_json)});
    }
  }
  return rec;
}

std::optional<ConversationRecord> DecodeMessage(pike::json::View msg,
                                                std::int64_t fallback_ts_ms,
                                                bool& saw_genesis) {
  if (!msg.IsObject()) {
    return std::nullopt;
  }
  const std::string_view role = msg.GetString("role").value_or("");
  if (role == "system") {
    const pike::json::View tools_removed_view = msg.Find("toolsRemoved");
    const bool has_removed =
        tools_removed_view.IsArray() && tools_removed_view.Size() > 0;
    const auto delta_kind = msg.GetString("deltaKind");
    if (!delta_kind.has_value() && !has_removed && !saw_genesis) {
      saw_genesis = true;
      return ConversationRecord{DecodeSystemAsGenesis(msg, fallback_ts_ms)};
    }
    std::vector<std::string> removed_tools;
    if (has_removed) {
      for (auto it = tools_removed_view.ArrayIter(); it.Next();) {
        const pike::json::View item = it.Value();
        if (const auto s = item.AsString(); s.has_value() && !s->empty()) {
          removed_tools.emplace_back(*s);
        } else if (item.IsObject()) {
          if (const auto n = item.GetString("name");
              n.has_value() && !n->empty()) {
            removed_tools.emplace_back(*n);
          }
        }
      }
    }
    std::string details_json;
    if (const pike::json::View det = msg.Find("details"); det.IsObject()) {
      details_json = pike::json::Write(det.ToValue());
    }
    return ConversationRecord{RuntimeContextDeltaRecord{
        .kind = std::string{delta_kind.value_or("system_delta")},
        .content = ExtractSystemSectionsText(msg),
        .added_tools = DecodeToolSchemas(msg.Find("toolsAdded")),
        .timestamp_ms = ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
        .removed_tools = std::move(removed_tools),
        .details_json = std::move(details_json),
    }};
  }
  if (role == "user") {
    UserPromptRecord rec{.timestamp_ms =
                             ViewInt64(msg.Find("timestamp"), fallback_ts_ms)};
    DecodeContentBlocks(msg.Find("content"), rec.text, rec.content_blocks);
    return ConversationRecord{std::move(rec)};
  }
  if (role == "assistant") {
    return ConversationRecord{DecodeAssistantMessage(msg, fallback_ts_ms)};
  }
  if (role == "toolResult") {
    ToolExecutionRecord rec{
        .tool_call_id = std::string{msg.GetString("toolCallId").value_or("")},
        .tool_name = std::string{msg.GetString("toolName").value_or("")},
        .success = !msg.GetBool("isError").value_or(false),
        .timestamp_ms = ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
    };
    const auto meta = DecodeDetailsWithPikeMeta<PikeToolResultMetaWire>(
        msg.Find("details"), rec.details_json);
    rec.arguments_json = meta.arguments_json;
    rec.error_code = meta.error_code;
    rec.error_message = meta.error_message;
    rec.spilled_output_path = meta.spilled_output_path;
    rec.raw_byte_size = meta.raw_byte_size;
    DecodeContentBlocks(msg.Find("content"), rec.content, rec.content_blocks);
    return ConversationRecord{std::move(rec)};
  }
  if (role == "bashExecution") {
    const auto exit_code =
        static_cast<std::int32_t>(ViewInt64(msg.Find("exitCode"), 0));
    const bool cancelled = msg.GetBool("cancelled").value_or(false);
    return ConversationRecord{UserBashRecord{
        .command = std::string{msg.GetString("command").value_or("")},
        .output = std::string{msg.GetString("output").value_or("")},
        .exit_code = exit_code,
        .success = !cancelled && exit_code == 0,
        .cancelled = cancelled,
        .truncated = msg.GetBool("truncated").value_or(false),
        .full_output_path =
            std::string{msg.GetString("fullOutputPath").value_or("")},
        .exclude_from_context =
            msg.GetBool("excludeFromContext").value_or(false),
        .timestamp_ms = ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
    }};
  }
  return std::nullopt;
}

std::optional<ConversationRecord> DecodeEntry(pike::json::View e,
                                              std::int64_t fallback_ts_ms,
                                              bool& saw_genesis) {
  const std::string_view type = e.GetString("type").value_or("");
  if (type == "message") {
    const pike::json::View msg = e.Find("message");
    return msg.IsObject() ? DecodeMessage(msg, fallback_ts_ms, saw_genesis)
                          : std::nullopt;
  }
  if (type == "model_change") {
    return ConversationRecord{ModelChangeRecord{
        .provider = std::string{e.GetString("provider").value_or("")},
        .model_id = std::string{e.GetString("modelId").value_or("")},
    }};
  }
  if (type == "thinking_level_change") {
    return ConversationRecord{ThinkingLevelChangeRecord{
        .thinking_level =
            std::string{e.GetString("thinkingLevel").value_or("")},
    }};
  }
  if (type == "usage") {
    return ConversationRecord{UsageRecord{
        .kind = std::string{e.GetString("kind").value_or("")},
        .provider = std::string{e.GetString("provider").value_or("")},
        .model = std::string{e.GetString("model").value_or("")},
        .usage = DecodeUsage(e.Find("usage")).value_or(pike::ai::TokenUsage{}),
        .note = std::string{e.GetString("note").value_or("")},
    }};
  }
  if (type == "compaction") {
    CompactionBoundaryRecord rec{
        .summary = std::string{e.GetString("summary").value_or("")},
        .first_kept_record_id =
            std::string{e.GetString("firstKeptEntryId").value_or("")},
        .tokens_before = ViewInt64(e.Find("tokensBefore"), 0),
        .usage = DecodeUsage(e.Find("usage")),
    };
    if (const pike::json::View sys_msg = e.Find("systemMessage");
        sys_msg.IsObject()) {
      rec.system_checkpoint = DecodeSystemAsGenesis(sys_msg, fallback_ts_ms);
    }
    const auto meta = DecodeDetailsWithPikeMeta<PikeCompactionMetaWire>(
        e.Find("details"), rec.details_json);
    rec.compacted_record_count = meta.compacted_record_count;
    rec.kept_record_count = meta.kept_record_count;
    return ConversationRecord{std::move(rec)};
  }
  if (type == "branch_summary") {
    BranchSummaryRecord rec{
        .summary = std::string{e.GetString("summary").value_or("")},
        .source_record_id = std::string{e.GetString("fromId").value_or("")},
        .usage = DecodeUsage(e.Find("usage")),
    };
    const auto meta = DecodeDetailsWithPikeMeta<PikeBranchSummaryMetaWire>(
        e.Find("details"), rec.details_json);
    rec.source_branch_id = meta.source_branch_id;
    return ConversationRecord{std::move(rec)};
  }
  if (type == "label") {
    const auto lbl = e.GetString("label");
    return ConversationRecord{LabelRecord{
        .target_id = std::string{e.GetString("targetId").value_or("")},
        .label = (lbl.has_value() && !lbl->empty())
                     ? std::optional<std::string>{std::string{*lbl}}
                     : std::nullopt,
    }};
  }
  if (type == "session_info") {
    const auto name = e.GetString("name");
    return ConversationRecord{SessionInfoRecord{
        .name = name.has_value()
                    ? std::optional<std::string>{std::string{*name}}
                    : std::nullopt,
    }};
  }
  return std::nullopt;
}

std::optional<SessionHeader> ParseHeader(pike::json::View e,
                                         std::string_view fallback_cwd = {}) {
  const std::string_view type = e.GetString("type").value_or("");
  const std::string_view id = e.GetString("id").value_or("");
  if (type != "session" || id.empty()) {
    return std::nullopt;
  }
  const int version = static_cast<int>(std::clamp<std::int64_t>(
      ViewInt64(e.Find("version"), 1), 1, std::numeric_limits<int>::max()));
  const auto cwd = e.GetString("cwd");
  return SessionHeader{
      .version = version,
      .id = std::string{id},
      .timestamp = std::string{e.GetString("timestamp").value_or("")},
      .cwd = cwd.has_value() ? std::string{*cwd} : std::string{fallback_cwd},
      .parent_session = std::string{e.GetString("parentSession").value_or("")},
  };
}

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
    const auto mixed = static_cast<std::uint32_t>(Mix64(hash + attempt));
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

}  // namespace jsonl_codec
}  // namespace

std::string EncodeSessionHeaderLine(const SessionHeader& header) {
  pike::json::Writer writer;
  writer.BeginObject();
  writer.Field("type", "session");
  writer.Field("version",
               header.version > 0 ? header.version : kCurrentSessionVersion);
  writer.Field("id", header.id);
  writer.Field("timestamp", jsonl_codec::ResolveTimestamp(header.timestamp));
  writer.Field("cwd", header.cwd);
  if (!header.parent_session.empty()) {
    writer.Field("parentSession", header.parent_session);
  }
  writer.EndObject();
  return writer.Finish();
}

std::string EncodeSessionEntryLine(std::string_view id,
                                   std::string_view parent_id,
                                   std::string_view timestamp,
                                   const ConversationRecord& record) {
  const std::int64_t fallback_ts_ms =
      ParseIsoTimestampMs(timestamp).value_or(NowMs());
  const std::string ts = jsonl_codec::ResolveTimestamp(timestamp);

  if (auto msg = jsonl_codec::TryEncodeMessageJson(record, fallback_ts_ms);
      msg.has_value()) {
    pike::json::Writer writer;
    writer.BeginObject();
    jsonl_codec::WriteEntryEnvelope(writer, "message", id, parent_id, ts);
    writer.RawField("message", *msg);
    writer.EndObject();
    return writer.Finish();
  }

  return std::visit(
      [&](const auto& rec) -> std::string {
        using T = std::decay_t<decltype(rec)>;
        pike::json::Writer writer;
        writer.BeginObject();
        if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                      std::is_same_v<T, RuntimeContextDeltaRecord> ||
                      std::is_same_v<T, UserPromptRecord> ||
                      std::is_same_v<T, AssistantTurnRecord> ||
                      std::is_same_v<T, ToolExecutionRecord> ||
                      std::is_same_v<T, UserBashRecord>) {
          jsonl_codec::WriteEntryEnvelope(writer, "message", id, parent_id, ts);
        } else if constexpr (std::is_same_v<T, ModelChangeRecord>) {
          jsonl_codec::WriteEntryEnvelope(writer, "model_change", id, parent_id,
                                          ts);
          writer.Field("provider", rec.provider);
          writer.Field("modelId", rec.model_id);
        } else if constexpr (std::is_same_v<T, ThinkingLevelChangeRecord>) {
          jsonl_codec::WriteEntryEnvelope(writer, "thinking_level_change", id,
                                          parent_id, ts);
          writer.Field("thinkingLevel", rec.thinking_level);
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          jsonl_codec::WriteEntryEnvelope(writer, "usage", id, parent_id, ts);
          writer.Field("kind", rec.kind);
          writer.Field("provider", rec.provider);
          writer.Field("model", rec.model);
          jsonl_codec::WriteUsageField(writer, "usage", rec.usage);
          if (!rec.note.empty()) {
            writer.Field("note", rec.note);
          }
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          const jsonl_codec::PikeBranchSummaryMetaWire meta{
              .source_branch_id = rec.source_branch_id};
          jsonl_codec::WriteEntryEnvelope(writer, "branch_summary", id,
                                          parent_id, ts);
          writer.Field("fromId", rec.source_record_id);
          writer.Field("summary", rec.summary);
          if (rec.usage.has_value()) {
            jsonl_codec::WriteUsageField(writer, "usage", *rec.usage);
          }
          writer.OptField("details", jsonl_codec::EncodeDetailsWithPikeMeta(
                                         rec.details_json, meta));
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          const jsonl_codec::PikeCompactionMetaWire meta{
              .compacted_record_count = rec.compacted_record_count,
              .kept_record_count = rec.kept_record_count,
          };
          jsonl_codec::WriteEntryEnvelope(writer, "compaction", id, parent_id,
                                          ts);
          writer.Field("summary", rec.summary);
          writer.Field("firstKeptEntryId", rec.first_kept_record_id);
          writer.Field("tokensBefore", rec.tokens_before);
          if (rec.usage.has_value()) {
            jsonl_codec::WriteUsageField(writer, "usage", *rec.usage);
          }
          if (rec.system_checkpoint.has_value()) {
            writer.RawField("systemMessage",
                            jsonl_codec::EncodeGenesisJson(
                                *rec.system_checkpoint, fallback_ts_ms));
          }
          writer.OptField("details", jsonl_codec::EncodeDetailsWithPikeMeta(
                                         rec.details_json, meta));
        } else if constexpr (std::is_same_v<T, LabelRecord>) {
          jsonl_codec::WriteEntryEnvelope(writer, "label", id, parent_id, ts);
          writer.Field("targetId", rec.target_id);
          if (rec.label.has_value() && !rec.label->empty()) {
            writer.Field("label", *rec.label);
          }
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          jsonl_codec::WriteEntryEnvelope(writer, "session_info", id, parent_id,
                                          ts);
          writer.OptField("name", rec.name);
        } else {
          static_assert(false, "unhandled conversation record");
        }
        writer.EndObject();
        return writer.Finish();
      },
      record);
}

std::optional<std::string> EncodeMessageObjectJson(
    const ConversationRecord& record, std::int64_t fallback_ts_ms) {
  return jsonl_codec::TryEncodeMessageJson(
      record, fallback_ts_ms != 0 ? fallback_ts_ms : NowMs());
}

Result<SessionHeader> ReadSessionHeaderOnly(std::string_view file_path) {
  const std::string path{file_path};
  pike::UniqueFd fd{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    return Fail(errno == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                "Failed to open session file '" + path + "'");
  }

  std::string line_buf;
  std::array<char, jsonl_codec::kHeaderReadChunkBytes> chunk{};
  std::size_t scanned = 0;
  auto try_line =
      [&](std::string_view trimmed) -> std::optional<Result<SessionHeader>> {
    if (trimmed.empty()) {
      return std::nullopt;
    }
    if (trimmed.starts_with('{')) {
      if (auto doc = pike::json::ParseDoc(trimmed);
          doc.has_value() && doc->Root().IsObject()) {
        if (auto hdr = jsonl_codec::ParseHeader(doc->Root()); hdr.has_value()) {
          return std::move(*hdr);
        }
        return Fail(ErrorCode::kParseError,
                    "Session file '" + path +
                        "' does not begin with a valid session header");
      }
    }
    return std::nullopt;
  };

  while (scanned < jsonl_codec::kMaxHeaderScanBytes) {
    const ssize_t n = ::read(
        fd.Get(), chunk.data(),
        std::min(chunk.size(), jsonl_codec::kMaxHeaderScanBytes - scanned));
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
      if (auto res = try_line(jsonl_codec::TrimLine(line_buf));
          res.has_value()) {
        return std::move(*res);
      }
      line_buf.clear();
      piece.remove_prefix(nl + 1);
    }
  }

  if (auto res = try_line(jsonl_codec::TrimLine(line_buf)); res.has_value()) {
    return std::move(*res);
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
    for (std::size_t hops = 0; !parent.empty() && hops < 128; ++hops) {
      const auto it = skipped_parent_remap.find(parent);
      if (it == skipped_parent_remap.end()) {
        break;
      }
      parent = it->second;
    }
    return parent;
  };

  while (pos < content.size()) {
    const std::size_t nl = content.find('\n', pos);
    const std::string_view raw_line = nl == std::string_view::npos
                                          ? content.substr(pos)
                                          : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1;

    const std::string_view line = jsonl_codec::TrimLine(raw_line);
    if (line.empty() || !line.starts_with('{')) {
      continue;
    }

    auto doc = pike::json::ParseDoc(line);
    if (!doc.has_value() || !doc->Root().IsObject()) {
      continue;
    }
    const pike::json::View e = doc->Root();

    if (!saw_header) {
      auto hdr = jsonl_codec::ParseHeader(e, fallback_cwd);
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
    std::string id{e.GetString("id").value_or("")};
    std::string parent_id;
    if (snap.header.version < 2 && id.empty()) {
      id = jsonl_codec::GenerateDeterministicV1Id(snap.header.id,
                                                  raw_entry_index, used_ids);
      parent_id = prev_v1_id;
    } else {
      if (id.empty()) {
        id = jsonl_codec::GenerateDeterministicV1Id(snap.header.id,
                                                    raw_entry_index, used_ids);
      } else {
        used_ids.insert(id);
      }
      parent_id = std::string{e.GetString("parentId").value_or("")};
    }
    parent_id = resolve_parent(std::move(parent_id));
    prev_v1_id = id;

    const std::string ts{e.GetString("timestamp").value_or("")};
    const std::int64_t ms =
        ParseIsoTimestampMs(ts).value_or(snap.summary.updated_ms);
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);

    auto decoded = jsonl_codec::DecodeEntry(e, ms, saw_genesis);
    if (!decoded.has_value()) {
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
  const std::string target_path = output_path.empty()
                                      ? (jsonl_codec::fs::path{base_cwd} /
                                         ("pike-session-" + sid + ".jsonl"))
                                            .string()
                                      : NormalizePath(output_path, base_cwd);

  if (!source_session_path.empty() &&
      jsonl_codec::PathsAlias(target_path, source_session_path)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "export output path must not overwrite the active session file");
  }

  std::error_code ec;
  const jsonl_codec::fs::path parent =
      jsonl_codec::fs::path{target_path}.parent_path();
  if (!parent.empty()) {
    jsonl_codec::fs::create_directories(parent, ec);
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

  PIKE_TRY(pike::WriteFileAtomically(
      target_path, body,
      {.mode = 0600, .fsync = false, .label = "export file"}));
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
  return detail::EncodeSessionHeaderLine({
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
