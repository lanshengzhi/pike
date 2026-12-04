#include "JsonlSessionCodec.hpp"

#include "GeneratedId.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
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
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session::detail::jsonl_codec {
namespace {

constexpr std::size_t kMaxHeaderScanBytes =
    std::size_t{1024} * std::size_t{1024};
constexpr std::size_t kHeaderReadChunkBytes = 4096U;
constexpr std::string_view kPikeDetailsKey = "_pike";
constexpr std::string_view kRawDetailsKey = "_raw_details";

constexpr pike::json::DecodePolicy kLenientPolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
    .invalid_fields = pike::json::InvalidFieldPolicy::kWarnAndKeepDefault,
};

constexpr pike::json::DecodePolicy kMetaDecodePolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
    .invalid_fields = pike::json::InvalidFieldPolicy::kFail,
};

std::optional<std::int64_t> TryViewInt64(pike::json::View view) noexcept {
  if (!view) {
    return std::nullopt;
  }
  if (view.IsInt()) {
    return view.AsInt64();
  }
  if (view.IsUint()) {
    if (const auto u = view.AsUint64();
        u.has_value() && *u <= static_cast<std::uint64_t>(
                                   std::numeric_limits<std::int64_t>::max())) {
      return static_cast<std::int64_t>(*u);
    }
    return std::nullopt;
  }
  if (view.IsNumber()) {
    if (const auto d = view.AsDouble(); d.has_value()) {
      constexpr double kBound = 9223372036854775808.0;
      if (std::isfinite(*d) && *d >= -kBound && *d < kBound) {
        return static_cast<std::int64_t>(*d);
      }
    }
  }
  return std::nullopt;
}

std::int64_t ViewInt64(pike::json::View view,
                       std::int64_t fallback = 0) noexcept {
  return TryViewInt64(view).value_or(fallback);
}

// Pike-specific metadata embedded inside standard JSONL `details._pike`
// objects without polluting top-level entry fields.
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

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::make_tuple(
        Field("arguments_json", &PikeToolResultMetaWire::arguments_json),
        Field("error_code", &PikeToolResultMetaWire::error_code),
        Field("error_message", &PikeToolResultMetaWire::error_message),
        Field("spilled_output_path",
              &PikeToolResultMetaWire::spilled_output_path),
        Field("raw_byte_size", &PikeToolResultMetaWire::raw_byte_size));
  }
};

struct PikeCompactionMetaWire {
  std::size_t compacted_record_count{0};
  std::size_t kept_record_count{0};

  [[nodiscard]] bool Empty() const noexcept {
    return compacted_record_count == 0 && kept_record_count == 0;
  }

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::make_tuple(
        Field("compacted_record_count",
              &PikeCompactionMetaWire::compacted_record_count),
        Field("kept_record_count", &PikeCompactionMetaWire::kept_record_count));
  }
};

struct PikeBranchSummaryMetaWire {
  std::string source_branch_id{};

  [[nodiscard]] bool Empty() const noexcept { return source_branch_id.empty(); }

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::make_tuple(Field("source_branch_id",
                                 &PikeBranchSummaryMetaWire::source_branch_id));
  }
};

}  // namespace
}  // namespace pike::session::detail::jsonl_codec

// Non-intrusive JsonCodec descriptors directly on authoritative session types
// (zero mirror DTO structs; ADR-0013).
namespace pike::json {

template <>
struct JsonValueCodec<pike::ai::TokenUsage> {
  static Status Decode(View view, pike::ai::TokenUsage& out) {
    using pike::session::detail::jsonl_codec::TryViewInt64;
    using pike::session::detail::jsonl_codec::ViewInt64;
    if (!view.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument, "usage must be an object");
    }
    out = pike::ai::TokenUsage{
        .input = ViewInt64(view.Find("input"), 0),
        .output = ViewInt64(view.Find("output"), 0),
        .cache_read = ViewInt64(view.Find("cacheRead"), 0),
        .cache_write = ViewInt64(view.Find("cacheWrite"), 0),
        .cache_write_1h = TryViewInt64(view.Find("cacheWrite1h")),
        .reasoning = TryViewInt64(view.Find("reasoning")),
        .total_tokens = ViewInt64(view.Find("totalTokens"), 0),
    };
    if (const View cost = view.Find("cost"); cost.IsObject()) {
      auto finite_double = [&cost](std::string_view k) -> double {
        const double v = cost.GetDouble(k).value_or(0.0);
        return std::isfinite(v) ? v : 0.0;
      };
      out.cost = pike::ai::TokenCost{
          .input = finite_double("input"),
          .output = finite_double("output"),
          .cache_read = finite_double("cacheRead"),
          .cache_write = finite_double("cacheWrite"),
          .total = finite_double("total"),
          .total_from_provider =
              cost.GetBool("totalFromProvider").value_or(false),
      };
    }
    return Ok();
  }

  static void Encode(Writer& writer, const pike::ai::TokenUsage& val) {
    pike::session::WriteTokenUsageJson(writer, val, false);
  }
};

template <>
struct JsonStruct<pike::session::SessionHeader> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::SessionHeader;
    return std::make_tuple(
        Field("version", &T::version), Field("id", &T::id),
        Field("timestamp", &T::timestamp), Field("cwd", &T::cwd),
        Field("parentSession", &T::parent_session, {.omit_empty = true}));
  }
};

template <>
struct JsonStruct<pike::session::ModelChangeRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ModelChangeRecord;
    return std::make_tuple(Field("provider", &T::provider),
                           Field("modelId", &T::model_id));
  }
};

template <>
struct JsonStruct<pike::session::ThinkingLevelChangeRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ThinkingLevelChangeRecord;
    return std::make_tuple(Field("thinkingLevel", &T::thinking_level));
  }
};

template <>
struct JsonStruct<pike::session::UsageRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::UsageRecord;
    return std::make_tuple(Field("kind", &T::kind),
                           Field("provider", &T::provider),
                           Field("model", &T::model), Field("usage", &T::usage),
                           Field("note", &T::note, {.omit_empty = true}));
  }
};

template <>
struct JsonStruct<pike::session::BranchSummaryRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::BranchSummaryRecord;
    return std::make_tuple(Field("fromId", &T::source_record_id),
                           Field("summary", &T::summary),
                           Field("usage", &T::usage));
  }
};

template <>
struct JsonStruct<pike::session::CompactionBoundaryRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::CompactionBoundaryRecord;
    return std::make_tuple(Field("summary", &T::summary),
                           Field("firstKeptEntryId", &T::first_kept_record_id),
                           Field("tokensBefore", &T::tokens_before),
                           Field("usage", &T::usage));
  }
};

template <>
struct JsonStruct<pike::session::LabelRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::LabelRecord;
    return std::make_tuple(Field("targetId", &T::target_id),
                           Field("label", &T::label, {.omit_empty = true}));
  }
};

template <>
struct JsonStruct<pike::session::SessionInfoRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::SessionInfoRecord;
    return std::make_tuple(Field("name", &T::name));
  }
};

template <>
struct JsonStruct<pike::session::UserBashRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::UserBashRecord;
    return std::make_tuple(
        Field("command", &T::command), Field("output", &T::output),
        Field("exitCode", &T::exit_code), Field("cancelled", &T::cancelled),
        Field("truncated", &T::truncated),
        Field("fullOutputPath", &T::full_output_path, {.omit_empty = true}));
  }
};

}  // namespace pike::json

namespace pike::session::detail {
namespace {
namespace codec = jsonl_codec;
namespace fs = std::filesystem;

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

std::string ResolveTimestamp(std::string_view timestamp) {
  return timestamp.empty() ? FormatIsoTimestampMs(NowMs())
                           : std::string{timestamp};
}

void WriteEntryEnvelope(pike::json::Writer& writer, std::string_view type,
                        std::string_view id, std::string_view parent_id,
                        std::string_view timestamp) {
  writer.Field("type", type);
  writer.Field("id", id);
  if (parent_id.empty()) {
    writer.NullField("parentId");
  } else {
    writer.Field("parentId", parent_id);
  }
  writer.Field("timestamp", timestamp);
}

void WriteRawJsonOrEmptyObjectField(pike::json::Writer& writer,
                                    std::string_view key,
                                    std::string_view raw) {
  if (!raw.empty() && pike::json::ParseDoc(raw).has_value()) {
    writer.RawField(key, raw);
  } else {
    writer.RawField(key, "{}");
  }
}

std::string UnwrapViewStringOrRaw(pike::json::View view) {
  if (const auto s = view.AsString(); s.has_value()) {
    return std::string{*s};
  }
  return view.AsRawJson();
}

template <typename MetaWire>
void WriteDetailsField(pike::json::Writer& writer, std::string_view key,
                       std::string_view details_json, const MetaWire& meta) {
  const bool has_meta = !meta.Empty();
  if (details_json.empty() && !has_meta) {
    return;
  }
  if (!has_meta) {
    if (pike::json::ParseDoc(details_json).has_value()) {
      writer.RawField(key, details_json);
    } else {
      writer.Field(key, details_json);
    }
    return;
  }
  writer.BeginObject(key);
  if (!details_json.empty()) {
    if (auto doc = pike::json::ParseDoc(details_json);
        doc.has_value() && doc->Root().IsObject()) {
      for (auto it = doc->Root().ObjectIter(); it.Next();) {
        if (it.Key() != codec::kPikeDetailsKey) {
          writer.RawField(it.Key(), it.Value().AsRawJson());
        }
      }
    } else if (doc.has_value()) {
      writer.RawField(codec::kRawDetailsKey, details_json);
    } else {
      writer.Field(codec::kRawDetailsKey, details_json);
    }
  }
  pike::json::ToJsonField(writer, codec::kPikeDetailsKey, meta);
  writer.EndObject();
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
  pike::json::View pike_view{};
  pike::json::View raw_details_view{};
  std::size_t remaining_count = 0;
  pike::json::Writer rem_writer;
  rem_writer.BeginObject();
  for (auto it = details_view.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    if (key == codec::kPikeDetailsKey) {
      pike_view = it.Value();
      continue;
    }
    if (key == codec::kRawDetailsKey) {
      raw_details_view = it.Value();
    }
    ++remaining_count;
    rem_writer.RawField(key, it.Value().AsRawJson());
  }
  rem_writer.EndObject();
  if (pike_view) {
    MetaWire parsed{};
    if (pike::json::FromJson(pike_view, parsed, codec::kMetaDecodePolicy)
            .has_value()) {
      meta = std::move(parsed);
    }
  }
  if (remaining_count == 1 && raw_details_view) {
    out_details_json = UnwrapViewStringOrRaw(raw_details_view);
    return meta;
  }
  if (remaining_count > 0) {
    out_details_json = rem_writer.Finish();
  }
  return meta;
}

void WriteToolSchemasField(pike::json::Writer& writer, std::string_view key,
                           std::span<const pike::ai::ToolSchema> schemas) {
  writer.BeginArray(key);
  for (const pike::ai::ToolSchema& t : schemas) {
    writer.BeginObject();
    writer.Field("name", t.name);
    writer.Field("description", t.description);
    WriteRawJsonOrEmptyObjectField(writer, "parameters", t.parameters_json);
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

std::string_view EncodeStopReason(std::string_view r) noexcept {
  return r == "tool_calls" ? "toolUse" : (r.empty() ? "stop" : r);
}

std::string DecodeStopReason(std::string_view r) {
  return r == "toolUse" ? "tool_calls" : (r.empty() ? "stop" : std::string{r});
}

std::string_view InferAssistantApi(std::string_view provider) noexcept {
  if (provider == "anthropic") {
    return "anthropic-messages";
  }
  if (provider == "google" || provider == "gemini") {
    return "google-generative-ai";
  }
  if (provider == "openai") {
    return "openai-responses";
  }
  return provider.empty() ? "pike" : provider;
}

void WriteGenesisObject(pike::json::Writer& writer,
                        const SessionGenesisRecord& rec,
                        std::int64_t fallback_ts_ms) {
  writer.BeginObject();
  writer.Field("role", "system");
  writer.Field("content", rec.frozen_system_prompt);
  if (!rec.frozen_tools.empty()) {
    WriteToolSchemasField(writer, "toolsAdded", rec.frozen_tools);
  }
  writer.Field("timestamp",
               rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  writer.EndObject();
}

const ToolCallRecord* FindToolCallMeta(
    std::span<const ToolCallRecord> tool_calls, std::string_view id) noexcept {
  for (const ToolCallRecord& tc : tool_calls) {
    if (tc.id == id) {
      return &tc;
    }
  }
  return nullptr;
}

void WriteAssistantObject(pike::json::Writer& writer,
                          const AssistantTurnRecord& rec,
                          std::int64_t fallback_ts_ms) {
  writer.BeginObject();
  writer.Field("role", "assistant");
  writer.BeginArray("content");
  if (!rec.blocks.empty()) {
    for (const pike::ai::AssistantBlock& blk : rec.blocks) {
      std::visit(
          [&writer, &rec](const auto& item) {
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
              const ToolCallRecord* meta =
                  FindToolCallMeta(rec.tool_calls, item.id);
              WriteToolCallBlockJson(
                  writer, item.id, item.name, item.input_json,
                  meta != nullptr ? std::string_view{meta->thought_signature}
                                  : std::string_view{},
                  meta != nullptr ? std::string_view{meta->tool_namespace}
                                  : std::string_view{});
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
      WriteToolCallBlockJson(writer, tc.id, tc.name, tc.arguments,
                             tc.thought_signature, tc.tool_namespace);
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
    writer.Key("usage");
    WriteTokenUsageJson(writer, *rec.usage, false);
  }
  writer.Field("stopReason", EncodeStopReason(rec.stop_reason));
  if (!rec.error_message.empty()) {
    writer.Field("errorMessage", rec.error_message);
  }
  writer.Field("timestamp",
               rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  writer.EndObject();
}

bool IsMessageBearingRecord(const ConversationRecord& record) noexcept {
  return std::holds_alternative<SessionGenesisRecord>(record) ||
         std::holds_alternative<RuntimeContextDeltaRecord>(record) ||
         std::holds_alternative<UserPromptRecord>(record) ||
         std::holds_alternative<AssistantTurnRecord>(record) ||
         std::holds_alternative<ToolExecutionRecord>(record) ||
         std::holds_alternative<UserBashRecord>(record);
}

bool WriteMessageObject(pike::json::Writer& writer,
                        const ConversationRecord& record,
                        std::int64_t fallback_ts_ms) {
  return std::visit(
      [&writer, fallback_ts_ms](const auto& rec) -> bool {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, SessionGenesisRecord>) {
          WriteGenesisObject(writer, rec, fallback_ts_ms);
          return true;
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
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
              writer.RawField("details", doc->Root().AsRawJson());
            }
          }
          writer.Field("timestamp", rec.timestamp_ms != 0 ? rec.timestamp_ms
                                                          : fallback_ts_ms);
          writer.EndObject();
          return true;
        } else if constexpr (std::is_same_v<T, UserPromptRecord>) {
          writer.BeginObject();
          writer.Field("role", "user");
          if (!rec.content_blocks.empty()) {
            writer.Key("content");
            WriteContentBlocksJson(writer, rec.content_blocks, true);
          } else {
            writer.Field("content", rec.text);
          }
          writer.Field("timestamp", rec.timestamp_ms != 0 ? rec.timestamp_ms
                                                          : fallback_ts_ms);
          writer.EndObject();
          return true;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          WriteAssistantObject(writer, rec, fallback_ts_ms);
          return true;
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          const codec::PikeToolResultMetaWire meta{
              .arguments_json = rec.arguments_json,
              .error_code = rec.error_code,
              .error_message = rec.error_message,
              .spilled_output_path = rec.spilled_output_path,
              .raw_byte_size = rec.raw_byte_size,
          };
          writer.BeginObject();
          writer.Field("role", "toolResult");
          writer.Field("toolCallId", rec.tool_call_id);
          writer.Field("toolName", rec.tool_name);
          if (!rec.content_blocks.empty()) {
            writer.Key("content");
            WriteContentBlocksJson(writer, rec.content_blocks, true);
          } else {
            writer.BeginArray("content");
            writer.BeginObject();
            writer.Field("type", "text");
            writer.Field("text", rec.content);
            writer.EndObject();
            writer.EndArray();
          }
          WriteDetailsField(writer, "details", rec.details_json, meta);
          writer.Field("isError", !rec.success);
          writer.Field("timestamp", rec.timestamp_ms != 0 ? rec.timestamp_ms
                                                          : fallback_ts_ms);
          writer.EndObject();
          return true;
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          writer.BeginObject();
          writer.Field("role", "bashExecution");
          pike::json::ToJsonFields(writer, rec);
          if (rec.exclude_from_context) {
            writer.Field("excludeFromContext", true);
          }
          writer.Field("timestamp", rec.timestamp_ms != 0 ? rec.timestamp_ms
                                                          : fallback_ts_ms);
          writer.EndObject();
          return true;
        } else if constexpr (std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, BranchSummaryRecord> ||
                             std::is_same_v<T, CompactionBoundaryRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord>) {
          return false;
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
  return {
      .frozen_system_prompt = ExtractSystemSectionsText(msg),
      .frozen_tools = DecodeToolSchemas(msg.Find("toolsAdded")),
      .timestamp_ms = codec::ViewInt64(msg.Find("timestamp"), fallback_ts_ms)};
}

std::optional<pike::ai::TokenUsage> DecodeOptionalUsage(pike::json::View view) {
  pike::ai::TokenUsage u{};
  if (view && pike::json::FromJson(view, u).has_value()) {
    return u;
  }
  return std::nullopt;
}

AssistantTurnRecord DecodeAssistantMessage(pike::json::View msg,
                                           std::int64_t fallback_ts_ms) {
  AssistantTurnRecord rec{
      .provider = std::string{msg.GetString("provider").value_or("")},
      .model = std::string{msg.GetString("model").value_or("")},
      .thinking_level =
          std::string{msg.GetString("thinkingLevel").value_or("")},
      .usage = DecodeOptionalUsage(msg.Find("usage")),
      .stop_reason =
          DecodeStopReason(msg.GetString("stopReason").value_or("stop")),
      .error_message = std::string{msg.GetString("errorMessage").value_or("")},
      .timestamp_ms = codec::ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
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
      details_json = det.AsRawJson();
    }
    return ConversationRecord{RuntimeContextDeltaRecord{
        .kind = std::string{delta_kind.value_or("system_delta")},
        .content = ExtractSystemSectionsText(msg),
        .added_tools = DecodeToolSchemas(msg.Find("toolsAdded")),
        .timestamp_ms = codec::ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
        .removed_tools = std::move(removed_tools),
        .details_json = std::move(details_json),
    }};
  }
  if (role == "user") {
    UserPromptRecord rec{
        .timestamp_ms = codec::ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
    };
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
        .timestamp_ms = codec::ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
    };
    const auto meta = DecodeDetailsWithPikeMeta<codec::PikeToolResultMetaWire>(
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
    UserBashRecord rec{};
    (void)pike::json::FromJson(msg, rec, codec::kLenientPolicy);
    rec.exit_code =
        static_cast<std::int32_t>(codec::ViewInt64(msg.Find("exitCode"), 0));
    rec.success = !rec.cancelled && rec.exit_code == 0;
    rec.exclude_from_context =
        msg.GetBool("excludeFromContext").value_or(false);
    rec.timestamp_ms = codec::ViewInt64(msg.Find("timestamp"), fallback_ts_ms);
    return ConversationRecord{std::move(rec)};
  }
  return std::nullopt;
}

template <typename RecordT>
ConversationRecord DecodeWireRecord(pike::json::View e) {
  RecordT rec{};
  (void)pike::json::FromJson(e, rec, codec::kLenientPolicy);
  return ConversationRecord{std::move(rec)};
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
  if (type == ModelChangeRecord::kKind) {
    return DecodeWireRecord<ModelChangeRecord>(e);
  }
  if (type == ThinkingLevelChangeRecord::kKind) {
    return DecodeWireRecord<ThinkingLevelChangeRecord>(e);
  }
  if (type == UsageRecord::kKind) {
    return DecodeWireRecord<UsageRecord>(e);
  }
  if (type == SessionInfoRecord::kKind) {
    return DecodeWireRecord<SessionInfoRecord>(e);
  }
  if (type == LabelRecord::kKind) {
    LabelRecord rec{};
    (void)pike::json::FromJson(e, rec, codec::kLenientPolicy);
    if (rec.label.has_value() && rec.label->empty()) {
      rec.label.reset();
    }
    return ConversationRecord{std::move(rec)};
  }
  if (type == CompactionBoundaryRecord::kKind) {
    CompactionBoundaryRecord rec{};
    (void)pike::json::FromJson(e, rec, codec::kLenientPolicy);
    rec.tokens_before = codec::ViewInt64(e.Find("tokensBefore"), 0);
    if (const pike::json::View sys_msg = e.Find("systemMessage");
        sys_msg.IsObject()) {
      rec.system_checkpoint = DecodeSystemAsGenesis(sys_msg, fallback_ts_ms);
    }
    const auto meta = DecodeDetailsWithPikeMeta<codec::PikeCompactionMetaWire>(
        e.Find("details"), rec.details_json);
    rec.compacted_record_count = meta.compacted_record_count;
    rec.kept_record_count = meta.kept_record_count;
    return ConversationRecord{std::move(rec)};
  }
  if (type == BranchSummaryRecord::kKind) {
    BranchSummaryRecord rec{};
    (void)pike::json::FromJson(e, rec, codec::kLenientPolicy);
    const auto meta =
        DecodeDetailsWithPikeMeta<codec::PikeBranchSummaryMetaWire>(
            e.Find("details"), rec.details_json);
    rec.source_branch_id = meta.source_branch_id;
    return ConversationRecord{std::move(rec)};
  }
  return std::nullopt;
}

std::optional<SessionHeader> ParseHeader(pike::json::View e,
                                         std::string_view fallback_cwd = {}) {
  if (e.GetString("type").value_or("") != "session") {
    return std::nullopt;
  }
  SessionHeader hdr{.version = 1, .cwd = std::string{fallback_cwd}};
  (void)pike::json::FromJson(e, hdr, codec::kLenientPolicy);
  if (hdr.id.empty()) {
    return std::nullopt;
  }
  hdr.version = static_cast<int>(
      std::clamp<std::int64_t>(codec::ViewInt64(e.Find("version"), 1), 1,
                               std::numeric_limits<int>::max()));
  return hdr;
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

}  // namespace

std::string EncodeSessionHeaderLine(const SessionHeader& header) {
  SessionHeader out = header;
  if (out.version <= 0) {
    out.version = kCurrentSessionVersion;
  }
  out.timestamp = ResolveTimestamp(out.timestamp);
  pike::json::Writer writer;
  writer.BeginObject();
  writer.Field("type", "session");
  pike::json::ToJsonFields(writer, out);
  writer.EndObject();
  return writer.Finish();
}

std::string EncodeSessionEntryLine(std::string_view id,
                                   std::string_view parent_id,
                                   std::string_view timestamp,
                                   const ConversationRecord& record) {
  pike::json::Writer writer;
  WriteSessionEntryJson(writer, id, parent_id, timestamp, record);
  return writer.Finish();
}

Result<SessionHeader> ReadSessionHeaderOnly(std::string_view file_path) {
  const std::string path{file_path};
  pike::UniqueFd fd{::open(path.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    return Fail(errno == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                "Failed to open session file '" + path + "'");
  }

  std::string line_buf;
  std::array<char, codec::kHeaderReadChunkBytes> chunk{};
  std::size_t scanned = 0;
  auto try_line =
      [&](std::string_view trimmed) -> std::optional<Result<SessionHeader>> {
    if (trimmed.empty()) {
      return std::nullopt;
    }
    if (trimmed.starts_with('{')) {
      if (auto doc = pike::json::ParseDoc(trimmed);
          doc.has_value() && doc->Root().IsObject()) {
        if (auto hdr = ParseHeader(doc->Root()); hdr.has_value()) {
          return std::move(*hdr);
        }
        return Fail(ErrorCode::kParseError,
                    "Session file '" + path +
                        "' does not begin with a valid session header");
      }
    }
    return std::nullopt;
  };

  while (scanned < codec::kMaxHeaderScanBytes) {
    const ssize_t n =
        ::read(fd.Get(), chunk.data(),
               std::min(chunk.size(), codec::kMaxHeaderScanBytes - scanned));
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
      if (auto res = try_line(TrimLine(line_buf)); res.has_value()) {
        return std::move(*res);
      }
      line_buf.clear();
      piece.remove_prefix(nl + 1);
    }
  }

  if (auto res = try_line(TrimLine(line_buf)); res.has_value()) {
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

    const std::string_view line = TrimLine(raw_line);
    if (line.empty() || !line.starts_with('{')) {
      continue;
    }

    auto doc = pike::json::ParseDoc(line);
    if (!doc.has_value() || !doc->Root().IsObject()) {
      continue;
    }
    const pike::json::View e = doc->Root();

    if (!saw_header) {
      auto hdr = ParseHeader(e, fallback_cwd);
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
      id = GenerateDeterministicV1Id(snap.header.id, raw_entry_index, used_ids);
      parent_id = prev_v1_id;
    } else {
      if (id.empty()) {
        id = GenerateDeterministicV1Id(snap.header.id, raw_entry_index,
                                       used_ids);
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

    auto decoded = DecodeEntry(e, ms, saw_genesis);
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

void WriteTokenUsageJson(pike::json::Writer& writer,
                         const pike::ai::TokenUsage& usage,
                         bool always_include_cost) {
  writer.BeginObject();
  writer.Field("input", usage.input);
  writer.Field("output", usage.output);
  writer.Field("cacheRead", usage.cache_read);
  writer.Field("cacheWrite", usage.cache_write);
  writer.OptField("cacheWrite1h", usage.cache_write_1h);
  writer.OptField("reasoning", usage.reasoning);
  writer.Field("totalTokens", usage.total_tokens);
  if (usage.cost.has_value() || always_include_cost) {
    const pike::ai::TokenCost cost = usage.cost.value_or(pike::ai::TokenCost{});
    writer.BeginObject("cost");
    writer.Field("input", cost.input);
    writer.Field("output", cost.output);
    writer.Field("cacheRead", cost.cache_read);
    writer.Field("cacheWrite", cost.cache_write);
    writer.Field("total", cost.total);
    if (cost.total_from_provider) {
      writer.Field("totalFromProvider", true);
    }
    writer.EndObject();
  }
  writer.EndObject();
}

void WriteContentBlocksJson(pike::json::Writer& writer,
                            std::span<const pike::ai::ContentBlock> blocks,
                            bool include_text_signature) {
  writer.BeginArray();
  for (const pike::ai::ContentBlock& blk : blocks) {
    std::visit(
        [&writer, include_text_signature](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          writer.BeginObject();
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            writer.Field("type", "text");
            writer.Field("text", item.text);
            if (include_text_signature && !item.signature.empty()) {
              writer.Field("textSignature", item.signature);
            }
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            writer.Field("type", "image");
            writer.Field("data", item.data);
            writer.Field("mimeType", item.mime_type);
          } else {
            static_assert(false, "unhandled content block");
          }
          writer.EndObject();
        },
        blk);
  }
  writer.EndArray();
}

void WriteToolCallBlockJson(pike::json::Writer& writer, std::string_view id,
                            std::string_view name,
                            std::string_view arguments_json,
                            std::string_view thought_signature,
                            std::string_view tool_namespace) {
  writer.BeginObject();
  writer.Field("type", "toolCall");
  writer.Field("id", id);
  writer.Field("name", name);
  detail::WriteRawJsonOrEmptyObjectField(writer, "arguments", arguments_json);
  if (!thought_signature.empty()) {
    writer.Field("thoughtSignature", thought_signature);
  }
  if (!tool_namespace.empty()) {
    writer.Field("namespace", tool_namespace);
  }
  writer.EndObject();
}

void WriteSessionEntryJson(pike::json::Writer& writer, std::string_view id,
                           std::string_view parent_id,
                           std::string_view timestamp,
                           const ConversationRecord& record) {
  const std::int64_t fallback_ts_ms =
      detail::ParseIsoTimestampMs(timestamp).value_or(detail::NowMs());
  const std::string ts = detail::ResolveTimestamp(timestamp);

  writer.BeginObject();
  if (detail::IsMessageBearingRecord(record)) {
    detail::WriteEntryEnvelope(writer, "message", id, parent_id, ts);
    writer.Key("message");
    (void)detail::WriteMessageObject(writer, record, fallback_ts_ms);
    writer.EndObject();
    return;
  }

  std::visit(
      [&](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                      std::is_same_v<T, RuntimeContextDeltaRecord> ||
                      std::is_same_v<T, UserPromptRecord> ||
                      std::is_same_v<T, AssistantTurnRecord> ||
                      std::is_same_v<T, ToolExecutionRecord> ||
                      std::is_same_v<T, UserBashRecord>) {
          detail::WriteEntryEnvelope(writer, "message", id, parent_id, ts);
        } else if constexpr (std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord>) {
          detail::WriteEntryEnvelope(writer, T::kKind, id, parent_id, ts);
          pike::json::ToJsonFields(writer, rec);
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          detail::WriteEntryEnvelope(writer, T::kKind, id, parent_id, ts);
          pike::json::ToJsonFields(writer, rec);
          detail::WriteDetailsField(
              writer, "details", rec.details_json,
              detail::jsonl_codec::PikeBranchSummaryMetaWire{
                  .source_branch_id = rec.source_branch_id});
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          detail::WriteEntryEnvelope(writer, T::kKind, id, parent_id, ts);
          pike::json::ToJsonFields(writer, rec);
          if (rec.system_checkpoint.has_value()) {
            writer.Key("systemMessage");
            detail::WriteGenesisObject(writer, *rec.system_checkpoint,
                                       fallback_ts_ms);
          }
          detail::WriteDetailsField(
              writer, "details", rec.details_json,
              detail::jsonl_codec::PikeCompactionMetaWire{
                  .compacted_record_count = rec.compacted_record_count,
                  .kept_record_count = rec.kept_record_count,
              });
        } else {
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
  writer.EndObject();
}

bool WriteSessionMessageJson(pike::json::Writer& writer,
                             const ConversationRecord& record,
                             std::int64_t fallback_ts_ms) {
  return detail::WriteMessageObject(
      writer, record, fallback_ts_ms != 0 ? fallback_ts_ms : detail::NowMs());
}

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
  if (!detail::IsMessageBearingRecord(record)) {
    return std::nullopt;
  }
  pike::json::Writer writer;
  if (!WriteSessionMessageJson(writer, record, fallback_ts_ms)) {
    return std::nullopt;
  }
  return writer.Finish();
}

}  // namespace pike::session
