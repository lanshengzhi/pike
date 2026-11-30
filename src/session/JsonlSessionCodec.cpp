#include "JsonlSessionCodec.hpp"

#include "GeneratedId.hpp"
#include "pike/support/FileUtils.hpp"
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

namespace wire {

using JsonNumber = std::variant<std::int64_t, std::uint64_t, double>;

struct TokenCostWire {
  double input{0.0};
  double output{0.0};
  double cacheRead{0.0};
  double cacheWrite{0.0};
  double total{0.0};
  std::optional<bool> totalFromProvider{};
};

struct TokenUsageWire {
  JsonNumber input{std::int64_t{0}};
  JsonNumber output{std::int64_t{0}};
  JsonNumber cacheRead{std::int64_t{0}};
  JsonNumber cacheWrite{std::int64_t{0}};
  std::optional<JsonNumber> cacheWrite1h{};
  std::optional<JsonNumber> reasoning{};
  JsonNumber totalTokens{std::int64_t{0}};
  std::optional<TokenCostWire> cost{};
};

struct ToolSchemaWire {
  std::string name{};
  std::string description{};
  std::optional<glz::raw_json> parameters{};
};

struct ToolRefWire {
  std::string name{};
};

struct ContentBlockWire {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<std::string> textSignature{};
  std::optional<std::string> thinking{};
  std::optional<std::string> thinkingSignature{};
  std::optional<std::string> data{};
  std::optional<std::string> mimeType{};
  std::optional<std::string> id{};
  std::optional<std::string> name{};
  std::optional<glz::raw_json> arguments{};
  std::optional<glz::raw_json> input{};
  std::optional<std::string> thoughtSignature{};
  std::optional<std::string> tool_namespace{};
};

// Unified message wire struct for decoding all 6 Pi message roles in one pass.
struct MessageWire {
  std::string role{};
  std::optional<glz::raw_json> content{};
  std::optional<std::string> deltaKind{};
  std::optional<std::vector<ToolSchemaWire>> toolsAdded{};
  std::optional<std::vector<glz::raw_json>> toolsRemoved{};
  std::optional<std::map<std::string, glz::raw_json>> sections{};
  std::string provider{};
  std::string model{};
  std::optional<std::string> thinkingLevel{};
  std::optional<TokenUsageWire> usage{};
  std::optional<std::string> stopReason{};
  std::optional<std::string> errorMessage{};
  std::string toolCallId{};
  std::string toolName{};
  std::optional<glz::raw_json> details{};
  bool isError{false};
  std::string command{};
  std::string output{};
  std::optional<JsonNumber> exitCode{};
  bool cancelled{false};
  bool truncated{false};
  std::optional<std::string> fullOutputPath{};
  std::optional<bool> excludeFromContext{};
  std::optional<JsonNumber> timestamp{};
};

// Unified JSONL entry wire struct for decoding headers + all 9 entry types in
// a single parse pass.
struct EntryWire {
  std::string type{};
  std::optional<JsonNumber> version{};
  std::string id{};
  std::optional<std::string> parentId{};
  std::string timestamp{};
  std::optional<std::string> cwd{};
  std::optional<std::string> parentSession{};
  std::optional<MessageWire> message{};
  std::string provider{};
  std::string modelId{};
  std::string thinkingLevel{};
  std::string kind{};
  std::string model{};
  std::optional<TokenUsageWire> usage{};
  std::optional<std::string> note{};
  std::string summary{};
  std::string firstKeptEntryId{};
  std::optional<JsonNumber> tokensBefore{};
  std::optional<MessageWire> systemMessage{};
  std::string fromId{};
  std::optional<glz::raw_json> details{};
  std::string targetId{};
  std::optional<std::string> label{};
  std::optional<std::string> name{};
};

}  // namespace wire
}  // namespace pike::session::detail

template <>
struct glz::meta<pike::session::detail::wire::ContentBlockWire> {
  using T = pike::session::detail::wire::ContentBlockWire;
  // NOLINTNEXTLINE(readability-identifier-naming)
  static constexpr auto value = glz::object(
      "type", &T::type, "text", &T::text, "textSignature", &T::textSignature,
      "thinking", &T::thinking, "thinkingSignature", &T::thinkingSignature,
      "data", &T::data, "mimeType", &T::mimeType, "id", &T::id, "name",
      &T::name, "arguments", &T::arguments, "input", &T::input,
      "thoughtSignature", &T::thoughtSignature, "namespace",
      &T::tool_namespace);
};

namespace pike::session::detail {
namespace {

namespace fs = std::filesystem;
namespace w = wire;

constexpr std::size_t kMaxHeaderScanBytes =
    std::size_t{1024} * std::size_t{1024};
constexpr std::size_t kHeaderReadChunkBytes = 4096U;
constexpr std::string_view kPikeDetailsKey = "_pike";
constexpr std::string_view kRawDetailsKey = "_raw_details";
constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
constexpr glz::opts kWriteOpts{.skip_null_members = true};

template <typename T>
std::string WriteJson(const T& value) {
  std::string out;
  (void)glz::write<kWriteOpts>(value, out);
  return out;
}

template <typename... Args>
std::string ObjJson(Args&&... args) {
  return WriteJson(glz::obj{std::forward<Args>(args)...});
}

std::optional<std::string> OptNonEmpty(std::string_view sv) {
  return sv.empty() ? std::nullopt : std::optional<std::string>{sv};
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

glz::raw_json EncodeParentId(std::string_view parent_id) {
  return parent_id.empty() ? glz::raw_json{"null"}
                           : glz::raw_json{WriteJson(parent_id)};
}

std::string ResolveTimestamp(std::string_view timestamp) {
  return timestamp.empty() ? FormatIsoTimestampMs(NowMs())
                           : std::string{timestamp};
}

glz::raw_json RawJsonOrEmptyObject(std::string_view raw) {
  if (!raw.empty()) {
    glz::generic_u64 probe{};
    if (!glz::read_json(probe, raw)) {
      return glz::raw_json{std::string{raw}};
    }
  }
  return glz::raw_json{"{}"};
}

std::string UnwrapJsonStringOrRaw(std::string_view raw) {
  const std::string_view trimmed = TrimLine(raw);
  if (trimmed.starts_with('"')) {
    std::string decoded;
    if (!glz::read_json(decoded, trimmed)) {
      return decoded;
    }
  }
  return std::string{trimmed};
}

std::optional<std::int64_t> SafeNumberToInt64(const w::JsonNumber& v) noexcept {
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

std::int64_t OptInt64(const std::optional<w::JsonNumber>& v,
                      std::int64_t fallback = 0) noexcept {
  return v.has_value() ? SafeNumberToInt64(*v).value_or(fallback) : fallback;
}

template <typename MetaWire>
std::optional<glz::raw_json> EncodeDetailsWithPikeMeta(
    std::string_view details_json, const MetaWire& meta) {
  const bool has_meta = !meta.Empty();
  if (details_json.empty() && !has_meta) {
    return std::nullopt;
  }
  if (!has_meta) {
    glz::generic_u64 probe{};
    return glz::raw_json{!glz::read_json(probe, details_json)
                             ? std::string{details_json}
                             : WriteJson(details_json)};
  }

  std::map<std::string, glz::raw_json> det_obj;
  if (!details_json.empty() && glz::read_json(det_obj, details_json)) {
    det_obj.clear();
    glz::generic_u64 probe{};
    det_obj[std::string{kRawDetailsKey}] = glz::raw_json{
        !glz::read_json(probe, details_json) ? std::string{details_json}
                                             : WriteJson(details_json)};
  }
  det_obj[std::string{kPikeDetailsKey}] = glz::raw_json{WriteJson(meta)};
  return glz::raw_json{WriteJson(det_obj)};
}

template <typename MetaWire>
MetaWire DecodeDetailsWithPikeMeta(
    const std::optional<glz::raw_json>& details_raw,
    std::string& out_details_json) {
  MetaWire meta{};
  if (!details_raw.has_value()) {
    return meta;
  }
  const std::string_view trimmed = TrimLine(details_raw->str);
  if (trimmed.empty() || trimmed == "null") {
    return meta;
  }
  if (!trimmed.starts_with('{')) {
    out_details_json = UnwrapJsonStringOrRaw(trimmed);
    return meta;
  }
  std::map<std::string, glz::raw_json> obj;
  if (glz::read_json(obj, trimmed)) {
    return meta;
  }
  if (const auto pike_it = obj.find(std::string{kPikeDetailsKey});
      pike_it != obj.end()) {
    MetaWire parsed{};
    if (!glz::read<kReadOpts>(parsed, pike_it->second.str)) {
      meta = std::move(parsed);
    }
    obj.erase(pike_it);
  }
  if (const auto raw_it = obj.find(std::string{kRawDetailsKey});
      raw_it != obj.end() && obj.size() == 1) {
    out_details_json = UnwrapJsonStringOrRaw(raw_it->second.str);
    return meta;
  }
  if (!obj.empty()) {
    out_details_json = WriteJson(obj);
  }
  return meta;
}

w::TokenUsageWire EncodeUsage(const pike::ai::TokenUsage& u) {
  w::TokenUsageWire out{
      .input = u.input,
      .output = u.output,
      .cacheRead = u.cache_read,
      .cacheWrite = u.cache_write,
      .totalTokens = u.total_tokens,
  };
  if (u.cache_write_1h.has_value()) {
    out.cacheWrite1h = *u.cache_write_1h;
  }
  if (u.reasoning.has_value()) {
    out.reasoning = *u.reasoning;
  }
  if (u.cost.has_value()) {
    out.cost = w::TokenCostWire{
        .input = u.cost->input,
        .output = u.cost->output,
        .cacheRead = u.cost->cache_read,
        .cacheWrite = u.cost->cache_write,
        .total = u.cost->total,
        .totalFromProvider = u.cost->total_from_provider
                                 ? std::optional<bool>{true}
                                 : std::nullopt,
    };
  }
  return out;
}

std::optional<pike::ai::TokenUsage> DecodeUsage(
    const std::optional<w::TokenUsageWire>& wire_usage) {
  if (!wire_usage.has_value()) {
    return std::nullopt;
  }
  pike::ai::TokenUsage u{
      .input = SafeNumberToInt64(wire_usage->input).value_or(0),
      .output = SafeNumberToInt64(wire_usage->output).value_or(0),
      .cache_read = SafeNumberToInt64(wire_usage->cacheRead).value_or(0),
      .cache_write = SafeNumberToInt64(wire_usage->cacheWrite).value_or(0),
      .cache_write_1h = wire_usage->cacheWrite1h.has_value()
                            ? SafeNumberToInt64(*wire_usage->cacheWrite1h)
                            : std::nullopt,
      .reasoning = wire_usage->reasoning.has_value()
                       ? SafeNumberToInt64(*wire_usage->reasoning)
                       : std::nullopt,
      .total_tokens = SafeNumberToInt64(wire_usage->totalTokens).value_or(0),
  };
  if (wire_usage->cost.has_value()) {
    const auto& c = *wire_usage->cost;
    u.cost = pike::ai::TokenCost{
        .input = std::isfinite(c.input) ? c.input : 0.0,
        .output = std::isfinite(c.output) ? c.output : 0.0,
        .cache_read = std::isfinite(c.cacheRead) ? c.cacheRead : 0.0,
        .cache_write = std::isfinite(c.cacheWrite) ? c.cacheWrite : 0.0,
        .total = std::isfinite(c.total) ? c.total : 0.0,
        .total_from_provider = c.totalFromProvider.value_or(false),
    };
  }
  return u;
}

std::vector<w::ToolSchemaWire> EncodeToolSchemas(
    std::span<const pike::ai::ToolSchema> schemas) {
  std::vector<w::ToolSchemaWire> out;
  out.reserve(schemas.size());
  for (const pike::ai::ToolSchema& t : schemas) {
    out.push_back({.name = t.name,
                   .description = t.description,
                   .parameters = RawJsonOrEmptyObject(t.parameters_json)});
  }
  return out;
}

std::vector<pike::ai::ToolSchema> DecodeToolSchemas(
    const std::optional<std::vector<w::ToolSchemaWire>>& raw) {
  std::vector<pike::ai::ToolSchema> out;
  if (!raw.has_value()) {
    return out;
  }
  out.reserve(raw->size());
  for (const w::ToolSchemaWire& item : *raw) {
    if (!item.name.empty()) {
      out.push_back({.name = item.name,
                     .description = item.description,
                     .parameters_json = item.parameters.has_value()
                                            ? item.parameters->str
                                            : std::string{}});
    }
  }
  return out;
}

std::vector<w::ContentBlockWire> EncodeContentBlocks(
    std::span<const pike::ai::ContentBlock> blocks) {
  std::vector<w::ContentBlockWire> out;
  out.reserve(blocks.size());
  for (const pike::ai::ContentBlock& blk : blocks) {
    std::visit(
        [&out](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            out.push_back({.type = "text",
                           .text = item.text,
                           .textSignature = OptNonEmpty(item.signature)});
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            out.push_back({.type = "image",
                           .data = item.data,
                           .mimeType = item.mime_type});
          } else {
            static_assert(false, "unhandled content block");
          }
        },
        blk);
  }
  return out;
}

void DecodeContentBlocks(const std::optional<glz::raw_json>& content_raw,
                         std::string& out_text,
                         std::vector<pike::ai::ContentBlock>& out_blocks) {
  if (!content_raw.has_value()) {
    return;
  }
  const std::string_view trimmed = TrimLine(content_raw->str);
  if (trimmed.starts_with('"')) {
    (void)glz::read_json(out_text, trimmed);
    return;
  }
  if (!trimmed.starts_with('[')) {
    return;
  }
  std::vector<w::ContentBlockWire> items;
  if (glz::read<kReadOpts>(items, trimmed)) {
    return;
  }
  std::vector<pike::ai::ContentBlock> parsed;
  parsed.reserve(items.size());
  std::string combined;
  bool has_image = false;
  bool has_signature = false;
  for (const w::ContentBlockWire& item : items) {
    if (item.type == "text") {
      const std::string text = item.text.value_or("");
      const std::string sig = item.textSignature.value_or("");
      has_signature |= !sig.empty();
      if (!combined.empty() && !text.empty()) {
        combined += '\n';
      }
      combined += text;
      parsed.emplace_back(pike::ai::TextBlock{.text = text, .signature = sig});
    } else if (item.type == "image") {
      has_image = true;
      parsed.emplace_back(pike::ai::ImageBlock{
          .data = item.data.value_or(""),
          .mime_type = item.mimeType.value_or(""),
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

w::ContentBlockWire EncodeToolCallBlock(const std::string& id,
                                        const std::string& name,
                                        const std::string& arguments,
                                        const ToolCallRecord* meta) {
  return {
      .type = "toolCall",
      .id = id,
      .name = name,
      .arguments = RawJsonOrEmptyObject(arguments),
      .thoughtSignature =
          meta != nullptr ? OptNonEmpty(meta->thought_signature) : std::nullopt,
      .tool_namespace =
          meta != nullptr ? OptNonEmpty(meta->tool_namespace) : std::nullopt,
  };
}

std::string EncodeGenesisJson(const SessionGenesisRecord& rec,
                              std::int64_t fallback_ts_ms) {
  const std::optional<std::vector<w::ToolSchemaWire>> tools =
      rec.frozen_tools.empty()
          ? std::nullopt
          : std::optional{EncodeToolSchemas(rec.frozen_tools)};
  return ObjJson("role", "system", "content", rec.frozen_system_prompt,
                 "toolsAdded", tools, "timestamp",
                 rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
}

std::string EncodeAssistantJson(const AssistantTurnRecord& rec,
                                std::int64_t fallback_ts_ms) {
  std::unordered_map<std::string_view, const ToolCallRecord*> meta_by_id;
  meta_by_id.reserve(rec.tool_calls.size());
  for (const ToolCallRecord& tc : rec.tool_calls) {
    meta_by_id.emplace(tc.id, &tc);
  }

  std::vector<w::ContentBlockWire> content;
  if (!rec.blocks.empty()) {
    content.reserve(rec.blocks.size());
    for (const pike::ai::AssistantBlock& blk : rec.blocks) {
      std::visit(
          [&content, &meta_by_id](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
              content.push_back({.type = "text",
                                 .text = item.text,
                                 .textSignature = OptNonEmpty(item.signature)});
            } else if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
              content.push_back(
                  {.type = "thinking",
                   .thinking = item.thinking,
                   .thinkingSignature = OptNonEmpty(item.signature)});
            } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
              const auto it = meta_by_id.find(item.id);
              content.push_back(EncodeToolCallBlock(
                  item.id, item.name, item.input_json,
                  it != meta_by_id.end() ? it->second : nullptr));
            } else {
              static_assert(false, "unhandled assistant block");
            }
          },
          blk);
    }
  } else {
    if (!rec.reasoning.empty() || !rec.reasoning_signature.empty()) {
      content.push_back(
          {.type = "thinking",
           .thinking = rec.reasoning,
           .thinkingSignature = OptNonEmpty(rec.reasoning_signature)});
    }
    if (!rec.text.empty() || !rec.text_signature.empty()) {
      content.push_back({.type = "text",
                         .text = rec.text,
                         .textSignature = OptNonEmpty(rec.text_signature)});
    }
    for (const ToolCallRecord& tc : rec.tool_calls) {
      content.push_back(EncodeToolCallBlock(tc.id, tc.name, tc.arguments, &tc));
    }
  }

  const auto usage = rec.usage.has_value()
                         ? std::optional{EncodeUsage(*rec.usage)}
                         : std::nullopt;
  return ObjJson("role", "assistant", "content", content, "api",
                 InferAssistantApi(rec.provider), "provider", rec.provider,
                 "model", rec.model, "thinkingLevel",
                 OptNonEmpty(rec.thinking_level), "usage", usage, "stopReason",
                 EncodeStopReason(rec.stop_reason), "errorMessage",
                 OptNonEmpty(rec.error_message), "timestamp",
                 rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
}

std::optional<std::string> TryEncodeMessageJson(
    const ConversationRecord& record, std::int64_t fallback_ts_ms) {
  return std::visit(
      [fallback_ts_ms](const auto& rec) -> std::optional<std::string> {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, SessionGenesisRecord>) {
          return EncodeGenesisJson(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
          std::optional<std::vector<w::ToolSchemaWire>> added;
          if (!rec.added_tools.empty()) {
            added = EncodeToolSchemas(rec.added_tools);
          }
          std::optional<std::vector<w::ToolRefWire>> removed;
          if (!rec.removed_tools.empty()) {
            removed.emplace();
            removed->reserve(rec.removed_tools.size());
            for (const std::string& n : rec.removed_tools) {
              removed->push_back({.name = n});
            }
          }
          std::optional<glz::raw_json> details;
          if (!rec.details_json.empty()) {
            glz::generic parsed{};
            if (!glz::read_json(parsed, rec.details_json) &&
                parsed.is_object() && !parsed.get_object().empty()) {
              details = glz::raw_json{WriteJson(parsed)};
            }
          }
          return ObjJson(
              "role", "system", "content", rec.content, "deltaKind",
              OptNonEmpty(rec.kind), "toolsAdded", added, "toolsRemoved",
              removed, "details", details, "timestamp",
              rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, UserPromptRecord>) {
          const glz::raw_json content{
              !rec.content_blocks.empty()
                  ? WriteJson(EncodeContentBlocks(rec.content_blocks))
                  : WriteJson(rec.text)};
          return ObjJson(
              "role", "user", "content", content, "timestamp",
              rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          return EncodeAssistantJson(rec, fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          const auto blocks = !rec.content_blocks.empty()
                                  ? EncodeContentBlocks(rec.content_blocks)
                                  : std::vector<w::ContentBlockWire>{
                                        {.type = "text", .text = rec.content}};
          const PikeToolResultMetaWire meta{
              .arguments_json = rec.arguments_json,
              .error_code = rec.error_code,
              .error_message = rec.error_message,
              .spilled_output_path = rec.spilled_output_path,
              .raw_byte_size = rec.raw_byte_size,
          };
          return ObjJson(
              "role", "toolResult", "toolCallId", rec.tool_call_id, "toolName",
              rec.tool_name, "content", blocks, "details",
              EncodeDetailsWithPikeMeta(rec.details_json, meta), "isError",
              !rec.success, "timestamp",
              rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          return ObjJson(
              "role", "bashExecution", "command", rec.command, "output",
              rec.output, "exitCode", static_cast<std::int64_t>(rec.exit_code),
              "cancelled", rec.cancelled, "truncated", rec.truncated,
              "fullOutputPath", OptNonEmpty(rec.full_output_path),
              "excludeFromContext",
              rec.exclude_from_context ? std::optional<bool>{true}
                                       : std::nullopt,
              "timestamp",
              rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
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

std::string ExtractSystemSectionsText(const w::MessageWire& msg) {
  std::string text;
  if (msg.content.has_value()) {
    const std::string_view trimmed = TrimLine(msg.content->str);
    if (trimmed.starts_with('"')) {
      (void)glz::read_json(text, trimmed);
    } else if (trimmed.starts_with('[')) {
      std::vector<w::ContentBlockWire> items;
      if (!glz::read<kReadOpts>(items, trimmed)) {
        for (const w::ContentBlockWire& item : items) {
          if (item.type == "text") {
            if (!text.empty()) {
              text += "\n\n";
            }
            text += item.text.value_or("");
          }
        }
      }
    }
  }
  if (!text.empty() || !msg.sections.has_value()) {
    return text;
  }
  for (const auto& [_, val] : *msg.sections) {
    const std::string_view trimmed = TrimLine(val.str);
    if (trimmed.starts_with('"')) {
      std::string piece;
      if (!glz::read_json(piece, trimmed) && !piece.empty()) {
        if (!text.empty()) {
          text += "\n\n";
        }
        text += piece;
      }
    }
  }
  return text;
}

SessionGenesisRecord DecodeSystemAsGenesis(const w::MessageWire& msg,
                                           std::int64_t fallback_ts_ms) {
  return {.frozen_system_prompt = ExtractSystemSectionsText(msg),
          .frozen_tools = DecodeToolSchemas(msg.toolsAdded),
          .timestamp_ms = OptInt64(msg.timestamp, fallback_ts_ms)};
}

AssistantTurnRecord DecodeAssistantMessage(const w::MessageWire& msg,
                                           std::int64_t fallback_ts_ms) {
  AssistantTurnRecord rec{
      .provider = msg.provider,
      .model = msg.model,
      .thinking_level = msg.thinkingLevel.value_or(""),
      .usage = DecodeUsage(msg.usage),
      .stop_reason = DecodeStopReason(msg.stopReason.value_or("stop")),
      .error_message = msg.errorMessage.value_or(""),
      .timestamp_ms = OptInt64(msg.timestamp, fallback_ts_ms),
  };
  if (!msg.content.has_value()) {
    return rec;
  }
  const std::string_view trimmed = TrimLine(msg.content->str);
  if (trimmed.starts_with('"')) {
    (void)glz::read_json(rec.text, trimmed);
    return rec;
  }
  if (!trimmed.starts_with('[')) {
    return rec;
  }
  std::vector<w::ContentBlockWire> items;
  if (glz::read<kReadOpts>(items, trimmed)) {
    return rec;
  }
  rec.blocks.reserve(items.size());
  for (const w::ContentBlockWire& b : items) {
    if (b.type == "text") {
      const std::string text = b.text.value_or("");
      const std::string sig = b.textSignature.value_or("");
      rec.text += text;
      if (!sig.empty() && rec.text_signature.empty()) {
        rec.text_signature = sig;
      }
      rec.blocks.emplace_back(
          pike::ai::TextBlock{.text = text, .signature = sig});
    } else if (b.type == "thinking") {
      const std::string thinking = b.thinking.value_or("");
      const std::string sig = b.thinkingSignature.value_or("");
      rec.reasoning += thinking;
      if (!sig.empty() && rec.reasoning_signature.empty()) {
        rec.reasoning_signature = sig;
      }
      rec.blocks.emplace_back(
          pike::ai::ThinkingBlock{.thinking = thinking, .signature = sig});
    } else if (b.type == "toolCall" || b.type == "tool_use") {
      const std::string tc_id = b.id.value_or("");
      const std::string tc_name = b.name.value_or("");
      std::string args_json;
      if (b.arguments.has_value()) {
        args_json = UnwrapJsonStringOrRaw(b.arguments->str);
      } else if (b.input.has_value()) {
        args_json = UnwrapJsonStringOrRaw(b.input->str);
      }
      rec.tool_calls.push_back({
          .id = tc_id,
          .name = tc_name,
          .arguments = args_json,
          .thought_signature = b.thoughtSignature.value_or(""),
          .tool_namespace = b.tool_namespace.value_or(""),
      });
      rec.blocks.emplace_back(pike::ai::ToolUseBlock{
          .id = tc_id, .name = tc_name, .input_json = std::move(args_json)});
    }
  }
  return rec;
}

std::optional<ConversationRecord> DecodeMessage(const w::MessageWire& msg,
                                                std::int64_t fallback_ts_ms,
                                                bool& saw_genesis) {
  if (msg.role == "system") {
    const bool has_removed =
        msg.toolsRemoved.has_value() && !msg.toolsRemoved->empty();
    if (!msg.deltaKind.has_value() && !has_removed && !saw_genesis) {
      saw_genesis = true;
      return ConversationRecord{DecodeSystemAsGenesis(msg, fallback_ts_ms)};
    }
    std::vector<std::string> removed_tools;
    if (has_removed) {
      for (const glz::raw_json& item : *msg.toolsRemoved) {
        const std::string_view t = TrimLine(item.str);
        if (t.starts_with('"')) {
          std::string name;
          if (!glz::read_json(name, t) && !name.empty()) {
            removed_tools.push_back(std::move(name));
          }
        } else if (t.starts_with('{')) {
          w::ToolRefWire ref{};
          if (!glz::read<kReadOpts>(ref, t) && !ref.name.empty()) {
            removed_tools.push_back(std::move(ref.name));
          }
        }
      }
    }
    std::string details_json;
    if (msg.details.has_value()) {
      glz::generic parsed{};
      if (!glz::read_json(parsed, msg.details->str) && parsed.is_object()) {
        (void)glz::write_json(parsed, details_json);
      }
    }
    return ConversationRecord{RuntimeContextDeltaRecord{
        .kind = msg.deltaKind.value_or("system_delta"),
        .content = ExtractSystemSectionsText(msg),
        .added_tools = DecodeToolSchemas(msg.toolsAdded),
        .timestamp_ms = OptInt64(msg.timestamp, fallback_ts_ms),
        .removed_tools = std::move(removed_tools),
        .details_json = std::move(details_json),
    }};
  }
  if (msg.role == "user") {
    UserPromptRecord rec{.timestamp_ms =
                             OptInt64(msg.timestamp, fallback_ts_ms)};
    DecodeContentBlocks(msg.content, rec.text, rec.content_blocks);
    return ConversationRecord{std::move(rec)};
  }
  if (msg.role == "assistant") {
    return ConversationRecord{DecodeAssistantMessage(msg, fallback_ts_ms)};
  }
  if (msg.role == "toolResult") {
    ToolExecutionRecord rec{
        .tool_call_id = msg.toolCallId,
        .tool_name = msg.toolName,
        .success = !msg.isError,
        .timestamp_ms = OptInt64(msg.timestamp, fallback_ts_ms),
    };
    const auto meta = DecodeDetailsWithPikeMeta<PikeToolResultMetaWire>(
        msg.details, rec.details_json);
    rec.arguments_json = meta.arguments_json;
    rec.error_code = meta.error_code;
    rec.error_message = meta.error_message;
    rec.spilled_output_path = meta.spilled_output_path;
    rec.raw_byte_size = meta.raw_byte_size;
    DecodeContentBlocks(msg.content, rec.content, rec.content_blocks);
    return ConversationRecord{std::move(rec)};
  }
  if (msg.role == "bashExecution") {
    const auto exit_code = static_cast<std::int32_t>(OptInt64(msg.exitCode, 0));
    return ConversationRecord{UserBashRecord{
        .command = msg.command,
        .output = msg.output,
        .exit_code = exit_code,
        .success = !msg.cancelled && exit_code == 0,
        .cancelled = msg.cancelled,
        .truncated = msg.truncated,
        .full_output_path = msg.fullOutputPath.value_or(""),
        .exclude_from_context = msg.excludeFromContext.value_or(false),
        .timestamp_ms = OptInt64(msg.timestamp, fallback_ts_ms),
    }};
  }
  return std::nullopt;
}

std::optional<ConversationRecord> DecodeEntry(const w::EntryWire& e,
                                              std::int64_t fallback_ts_ms,
                                              bool& saw_genesis) {
  if (e.type == "message") {
    return e.message.has_value()
               ? DecodeMessage(*e.message, fallback_ts_ms, saw_genesis)
               : std::nullopt;
  }
  if (e.type == "model_change") {
    return ConversationRecord{
        ModelChangeRecord{.provider = e.provider, .model_id = e.modelId}};
  }
  if (e.type == "thinking_level_change") {
    return ConversationRecord{
        ThinkingLevelChangeRecord{.thinking_level = e.thinkingLevel}};
  }
  if (e.type == "usage") {
    return ConversationRecord{UsageRecord{
        .kind = e.kind,
        .provider = e.provider,
        .model = e.model,
        .usage = DecodeUsage(e.usage).value_or(pike::ai::TokenUsage{}),
        .note = e.note.value_or(""),
    }};
  }
  if (e.type == "compaction") {
    CompactionBoundaryRecord rec{
        .summary = e.summary,
        .first_kept_record_id = e.firstKeptEntryId,
        .tokens_before = OptInt64(e.tokensBefore, 0),
        .usage = DecodeUsage(e.usage),
    };
    if (e.systemMessage.has_value()) {
      rec.system_checkpoint =
          DecodeSystemAsGenesis(*e.systemMessage, fallback_ts_ms);
    }
    const auto meta = DecodeDetailsWithPikeMeta<PikeCompactionMetaWire>(
        e.details, rec.details_json);
    rec.compacted_record_count = meta.compacted_record_count;
    rec.kept_record_count = meta.kept_record_count;
    return ConversationRecord{std::move(rec)};
  }
  if (e.type == "branch_summary") {
    BranchSummaryRecord rec{
        .summary = e.summary,
        .source_record_id = e.fromId,
        .usage = DecodeUsage(e.usage),
    };
    const auto meta = DecodeDetailsWithPikeMeta<PikeBranchSummaryMetaWire>(
        e.details, rec.details_json);
    rec.source_branch_id = meta.source_branch_id;
    return ConversationRecord{std::move(rec)};
  }
  if (e.type == "label") {
    return ConversationRecord{LabelRecord{
        .target_id = e.targetId,
        .label =
            (e.label.has_value() && !e.label->empty()) ? e.label : std::nullopt,
    }};
  }
  if (e.type == "session_info") {
    return ConversationRecord{SessionInfoRecord{.name = e.name}};
  }
  return std::nullopt;
}

std::optional<SessionHeader> ParseHeader(const w::EntryWire& e,
                                         std::string_view fallback_cwd = {}) {
  if (e.type != "session" || e.id.empty()) {
    return std::nullopt;
  }
  const int version = static_cast<int>(std::clamp<std::int64_t>(
      OptInt64(e.version, 1), 1, std::numeric_limits<int>::max()));
  return SessionHeader{
      .version = version,
      .id = e.id,
      .timestamp = e.timestamp,
      .cwd = e.cwd.value_or(std::string{fallback_cwd}),
      .parent_session = e.parentSession.value_or(""),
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

}  // namespace

std::string EncodeSessionHeaderLine(const SessionHeader& header) {
  return ObjJson("type", "session", "version",
                 header.version > 0 ? header.version : kCurrentSessionVersion,
                 "id", header.id, "timestamp",
                 ResolveTimestamp(header.timestamp), "cwd", header.cwd,
                 "parentSession", OptNonEmpty(header.parent_session));
}

std::string EncodeSessionEntryLine(std::string_view id,
                                   std::string_view parent_id,
                                   std::string_view timestamp,
                                   const ConversationRecord& record) {
  const std::int64_t fallback_ts_ms =
      ParseIsoTimestampMs(timestamp).value_or(NowMs());
  const std::string ts = ResolveTimestamp(timestamp);
  const glz::raw_json pid = EncodeParentId(parent_id);

  if (auto msg = TryEncodeMessageJson(record, fallback_ts_ms);
      msg.has_value()) {
    return ObjJson("type", "message", "id", id, "parentId", pid, "timestamp",
                   ts, "message", glz::raw_json{std::move(*msg)});
  }

  return std::visit(
      [&](const auto& rec) -> std::string {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                      std::is_same_v<T, RuntimeContextDeltaRecord> ||
                      std::is_same_v<T, UserPromptRecord> ||
                      std::is_same_v<T, AssistantTurnRecord> ||
                      std::is_same_v<T, ToolExecutionRecord> ||
                      std::is_same_v<T, UserBashRecord>) {
          return ObjJson("type", "message", "id", id, "parentId", pid,
                         "timestamp", ts);
        } else if constexpr (std::is_same_v<T, ModelChangeRecord>) {
          return ObjJson("type", "model_change", "id", id, "parentId", pid,
                         "timestamp", ts, "provider", rec.provider, "modelId",
                         rec.model_id);
        } else if constexpr (std::is_same_v<T, ThinkingLevelChangeRecord>) {
          return ObjJson("type", "thinking_level_change", "id", id, "parentId",
                         pid, "timestamp", ts, "thinkingLevel",
                         rec.thinking_level);
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          return ObjJson("type", "usage", "id", id, "parentId", pid,
                         "timestamp", ts, "kind", rec.kind, "provider",
                         rec.provider, "model", rec.model, "usage",
                         EncodeUsage(rec.usage), "note", OptNonEmpty(rec.note));
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          const PikeBranchSummaryMetaWire meta{.source_branch_id =
                                                   rec.source_branch_id};
          const auto usage = rec.usage.has_value()
                                 ? std::optional{EncodeUsage(*rec.usage)}
                                 : std::nullopt;
          return ObjJson("type", "branch_summary", "id", id, "parentId", pid,
                         "timestamp", ts, "fromId", rec.source_record_id,
                         "summary", rec.summary, "usage", usage, "details",
                         EncodeDetailsWithPikeMeta(rec.details_json, meta));
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          const PikeCompactionMetaWire meta{
              .compacted_record_count = rec.compacted_record_count,
              .kept_record_count = rec.kept_record_count,
          };
          const auto usage = rec.usage.has_value()
                                 ? std::optional{EncodeUsage(*rec.usage)}
                                 : std::nullopt;
          const auto sys_msg =
              rec.system_checkpoint.has_value()
                  ? std::optional<glz::raw_json>{EncodeGenesisJson(
                        *rec.system_checkpoint, fallback_ts_ms)}
                  : std::nullopt;
          return ObjJson("type", "compaction", "id", id, "parentId", pid,
                         "timestamp", ts, "summary", rec.summary,
                         "firstKeptEntryId", rec.first_kept_record_id,
                         "tokensBefore", rec.tokens_before, "usage", usage,
                         "systemMessage", sys_msg, "details",
                         EncodeDetailsWithPikeMeta(rec.details_json, meta));
        } else if constexpr (std::is_same_v<T, LabelRecord>) {
          const auto lbl = (rec.label.has_value() && !rec.label->empty())
                               ? rec.label
                               : std::nullopt;
          return ObjJson("type", "label", "id", id, "parentId", pid,
                         "timestamp", ts, "targetId", rec.target_id, "label",
                         lbl);
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          return ObjJson("type", "session_info", "id", id, "parentId", pid,
                         "timestamp", ts, "name", rec.name);
        } else {
          static_assert(false, "unhandled conversation record");
        }
      },
      record);
}

std::optional<std::string> EncodeMessageObjectJson(
    const ConversationRecord& record, std::int64_t fallback_ts_ms) {
  return TryEncodeMessageJson(record,
                              fallback_ts_ms != 0 ? fallback_ts_ms : NowMs());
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
  auto try_line =
      [&](std::string_view trimmed) -> std::optional<Result<SessionHeader>> {
    if (trimmed.empty()) {
      return std::nullopt;
    }
    w::EntryWire e{};
    if (trimmed.starts_with('{') && !glz::read<kReadOpts>(e, trimmed)) {
      if (auto hdr = ParseHeader(e); hdr.has_value()) {
        return std::move(*hdr);
      }
      return Fail(ErrorCode::kParseError,
                  "Session file '" + path +
                      "' does not begin with a valid session header");
    }
    return std::nullopt;
  };

  while (scanned < kMaxHeaderScanBytes) {
    const ssize_t n =
        ::read(fd.Get(), chunk.data(),
               std::min(chunk.size(), kMaxHeaderScanBytes - scanned));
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

    w::EntryWire e{};
    if (glz::read<kReadOpts>(e, line)) {
      continue;
    }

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
    std::string id = std::move(e.id);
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
      parent_id = e.parentId.value_or("");
    }
    parent_id = resolve_parent(std::move(parent_id));
    prev_v1_id = id;

    const std::string ts = std::move(e.timestamp);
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
