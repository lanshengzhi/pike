#include "SessionInternal.hpp"

#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/UniqueFd.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <limits>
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

namespace pike::session::detail::codec_detail {

constexpr std::size_t kMaxHeaderScanBytes = std::size_t{1024} * 1024U;
constexpr std::size_t kHeaderReadChunkBytes = 4096U;
constexpr std::size_t kStreamReadChunkBytes = std::size_t{256} * 1024U;
constexpr std::size_t kMinLazyPreCompactionBytes =
    std::size_t{1} * 1024U * 1024U;
constexpr std::size_t kMinLazySkippedEntries = 64U;

constexpr pike::json::DecodePolicy kLenientPolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
    .invalid_fields = pike::json::InvalidFieldPolicy::kWarnAndKeepDefault,
};

std::uint64_t NextEntropy64() noexcept {
  static std::atomic<std::uint64_t> counter{0};
  const std::uint64_t seq =
      counter.fetch_add(1, std::memory_order_relaxed) * 0x9e3779b97f4a7c15ULL;
  std::uint64_t value = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  value ^= static_cast<std::uint64_t>(::getpid()) << 32U;
  return Mix64(value ^ seq);
}

}  // namespace pike::session::detail::codec_detail

// Strictly snake_case Wire Struct descriptors for JSONL v4 Session Store types.
namespace pike::json {

template <>
struct JsonValueCodec<pike::ai::TokenCost> {
  static Status Decode(View view, pike::ai::TokenCost& out) {
    if (!view.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument, "cost must be an object");
    }
    auto finite = [&view](std::string_view key) -> double {
      const double v = view.GetDouble(key).value_or(0.0);
      return std::isfinite(v) ? v : 0.0;
    };
    bool from_provider = false;
    if (const auto src = view.GetString("source")) {
      from_provider = (*src == "provider");
    } else if (const auto flag = view.GetBool("total_from_provider")) {
      from_provider = *flag;
    }
    out = {
        .input = finite("input"),
        .output = finite("output"),
        .cache_read = finite("cache_read"),
        .cache_write = finite("cache_write"),
        .total = finite("total"),
        .total_from_provider = from_provider,
    };
    if (const auto lt = view.GetDouble("list_total");
        lt && std::isfinite(*lt) && *lt >= 0.0) {
      out.list_total = lt;
    }
    return Ok();
  }

  static void Encode(Writer& writer, const pike::ai::TokenCost& val) {
    writer.BeginObject();
    writer.Field("input", val.input);
    writer.Field("output", val.output);
    writer.Field("cache_read", val.cache_read);
    writer.Field("cache_write", val.cache_write);
    writer.Field("total", val.total);
    writer.Field("source", pike::ai::CostSourceName(val.Source()));
    writer.OptField("list_total", val.list_total);
    writer.EndObject();
  }
};

template <>
struct JsonStruct<pike::ai::TokenUsage> {
  static constexpr auto Fields() noexcept {
    using T = pike::ai::TokenUsage;
    return std::make_tuple(
        Field("input", &T::input), Field("output", &T::output),
        Field("cache_read", &T::cache_read),
        Field("cache_write", &T::cache_write),
        Field("cache_write_1h", &T::cache_write_1h),
        Field("reasoning", &T::reasoning),
        Field("total_tokens", &T::total_tokens), Field("cost", &T::cost));
  }
};

template <>
struct JsonStruct<pike::ai::ToolSchema> {
  static constexpr auto Fields() noexcept {
    using T = pike::ai::ToolSchema;
    return std::make_tuple(
        Field("name", &T::name), Field("description", &T::description),
        Field("parameters_json", &T::parameters_json, {.omit_empty = true}),
        Field("openai_lark_grammar", &T::openai_lark_grammar,
              {.omit_empty = true}));
  }
};

template <>
struct JsonValueCodec<pike::ai::ContentBlock> {
  static Status Decode(View view, pike::ai::ContentBlock& out) {
    if (!view.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "content block must be an object");
    }
    const std::string_view type = view.GetString("type").value_or("");
    if (type == "text") {
      out = pike::ai::TextBlock{
          .text = std::string{view.GetString("text").value_or("")},
          .signature = std::string{view.GetString("signature").value_or("")},
      };
      return Ok();
    }
    if (type == "image") {
      out = pike::ai::ImageBlock{
          .data = std::string{view.GetString("data").value_or("")},
          .mime_type = std::string{view.GetString("mime_type").value_or("")},
      };
      return Ok();
    }
    if (type == "document") {
      pike::ai::DocumentBlock doc{
          .media_type = std::string{view.GetString("media_type").value_or("")},
          .data_base64 =
              std::string{view.GetString("data_base64").value_or("")},
          .filename = std::string{view.GetString("filename").value_or("")},
      };
      if (const auto pc = view.GetUint64("page_count"); pc.has_value()) {
        doc.page_count = static_cast<std::uint32_t>(*pc);
      }
      out = std::move(doc);
      return Ok();
    }
    return Fail(ErrorCode::kInvalidArgument, "unknown content block type");
  }

  static void Encode(Writer& writer, const pike::ai::ContentBlock& val) {
    std::visit(pike::Overloaded{
                   [&](const pike::ai::TextBlock& item) {
                     writer.BeginObject();
                     writer.Field("type", "text");
                     writer.Field("text", item.text);
                     if (!item.signature.empty()) {
                       writer.Field("signature", item.signature);
                     }
                     writer.EndObject();
                   },
                   [&](const pike::ai::ImageBlock& item) {
                     writer.BeginObject();
                     writer.Field("type", "image");
                     writer.Field("data", item.data);
                     writer.Field("mime_type", item.mime_type);
                     writer.EndObject();
                   },
                   [&](const pike::ai::DocumentBlock& item) {
                     writer.BeginObject();
                     writer.Field("type", "document");
                     writer.Field("media_type", item.media_type);
                     writer.Field("data_base64", item.data_base64);
                     if (!item.filename.empty()) {
                       writer.Field("filename", item.filename);
                     }
                     if (item.page_count.has_value()) {
                       writer.Field("page_count", *item.page_count);
                     }
                     writer.EndObject();
                   },
               },
               val);
  }
};

template <>
struct JsonValueCodec<pike::ai::AssistantBlock> {
  static Status Decode(View view, pike::ai::AssistantBlock& out) {
    if (!view.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "assistant block must be an object");
    }
    const std::string_view type = view.GetString("type").value_or("");
    if (type == "text") {
      out = pike::ai::TextBlock{
          .text = std::string{view.GetString("text").value_or("")},
          .signature = std::string{view.GetString("signature").value_or("")},
      };
      return Ok();
    }
    if (type == "thinking") {
      out = pike::ai::ThinkingBlock{
          .thinking = std::string{view.GetString("thinking").value_or("")},
          .signature = std::string{view.GetString("signature").value_or("")},
      };
      return Ok();
    }
    if (type == "tool_use") {
      out = pike::ai::ToolUseBlock{
          .id = std::string{view.GetString("id").value_or("")},
          .name = std::string{view.GetString("name").value_or("")},
          .input_json = std::string{view.GetString("input_json").value_or("")},
          .item_id = std::string{view.GetString("item_id").value_or("")},
      };
      return Ok();
    }
    return Fail(ErrorCode::kInvalidArgument, "unknown assistant block type");
  }

  static void Encode(Writer& writer, const pike::ai::AssistantBlock& val) {
    std::visit(pike::Overloaded{
                   [&](const pike::ai::TextBlock& item) {
                     writer.BeginObject();
                     writer.Field("type", "text");
                     writer.Field("text", item.text);
                     if (!item.signature.empty()) {
                       writer.Field("signature", item.signature);
                     }
                     writer.EndObject();
                   },
                   [&](const pike::ai::ThinkingBlock& item) {
                     writer.BeginObject();
                     writer.Field("type", "thinking");
                     writer.Field("thinking", item.thinking);
                     if (!item.signature.empty()) {
                       writer.Field("signature", item.signature);
                     }
                     writer.EndObject();
                   },
                   [&](const pike::ai::ToolUseBlock& item) {
                     writer.BeginObject();
                     writer.Field("type", "tool_use");
                     writer.Field("id", item.id);
                     writer.Field("name", item.name);
                     if (!item.input_json.empty()) {
                       writer.Field("input_json", item.input_json);
                     }
                     if (!item.item_id.empty()) {
                       writer.Field("item_id", item.item_id);
                     }
                     writer.EndObject();
                   },
               },
               val);
  }
};

template <>
struct JsonStruct<pike::session::ToolCallRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ToolCallRecord;
    return std::make_tuple(
        Field("id", &T::id), Field("name", &T::name),
        Field("arguments", &T::arguments, {.omit_empty = true}),
        Field("thought_signature", &T::thought_signature, {.omit_empty = true}),
        Field("tool_namespace", &T::tool_namespace, {.omit_empty = true}),
        Field("item_id", &T::item_id, {.omit_empty = true}));
  }
};

template <>
struct JsonStruct<pike::session::SessionHeader> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::SessionHeader;
    return std::make_tuple(
        Field("version", &T::version), Field("id", &T::id),
        Field("timestamp", &T::timestamp), Field("cwd", &T::cwd),
        Field("parent_session", &T::parent_session, {.omit_empty = true}));
  }
};

template <>
struct JsonStruct<pike::config::SystemPromptSection> {
  static constexpr auto Fields() noexcept {
    using T = pike::config::SystemPromptSection;
    return std::make_tuple(Field("name", &T::name), Field("text", &T::text));
  }
};

template <>
struct JsonStruct<pike::config::SystemPromptSectionDelta> {
  static constexpr auto Fields() noexcept {
    using T = pike::config::SystemPromptSectionDelta;
    return std::make_tuple(
        Field("name", &T::name),
        Field("value", &T::value, {.nullable = true, .emit_null = true}));
  }
};

template <>
struct JsonStruct<pike::config::SkillEntry> {
  static constexpr auto Fields() noexcept {
    using T = pike::config::SkillEntry;
    return std::make_tuple(Field("name", &T::name),
                           Field("description", &T::description),
                           Field("location", &T::location));
  }
};

template <>
struct JsonStruct<pike::session::SessionGenesisRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::SessionGenesisRecord;
    return std::make_tuple(
        Field("sections", &T::sections, {.omit_empty = true}),
        Field("content", &T::content, {.omit_empty = true}),
        Field("frozen_tools", &T::frozen_tools, {.omit_empty = true}),
        Field("active_tools", &T::active_tools, {.omit_empty = true}),
        Field("promoted_tools", &T::promoted_tools, {.omit_empty = true}),
        Field("disabled_skills", &T::disabled_skills, {.omit_empty = true}),
        Field("listed_skills", &T::listed_skills, {.omit_empty = true}),
        Field("timestamp_ms", &T::timestamp_ms));
  }
};

template <>
struct JsonStruct<pike::session::ToolSelectionDelta> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ToolSelectionDelta;
    return std::make_tuple(
        Field("added", &T::added, {.omit_empty = true}),
        Field("removed", &T::removed, {.omit_empty = true}),
        Field("active", &T::active),
        Field("promoted", &T::promoted, {.omit_empty = true}));
  }
};

template <>
struct JsonStruct<pike::session::RuntimeContextDeltaRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::RuntimeContextDeltaRecord;
    return std::make_tuple(
        Field("tool_selection", &T::tool_selection, {.omit_empty = true}),
        Field("sections", &T::sections, {.omit_empty = true}),
        Field("disabled_skills", &T::disabled_skills),
        Field("listed_skills", &T::listed_skills, {.omit_empty = true}),
        Field("introduced_skills", &T::introduced_skills, {.omit_empty = true}),
        Field("kind", &T::kind),
        Field("content", &T::content, {.omit_empty = true}),
        Field("details_json", &T::details_json, {.omit_empty = true}),
        Field("timestamp_ms", &T::timestamp_ms));
  }
};

template <>
struct JsonStruct<pike::session::UserPromptRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::UserPromptRecord;
    return std::make_tuple(
        Field("text", &T::text),
        Field("expanded_text", &T::expanded_text, {.omit_empty = true}),
        Field("invoked_skills", &T::invoked_skills, {.omit_empty = true}),
        Field("template_name", &T::template_name),
        Field("attachments", &T::attachments, {.omit_empty = true}),
        Field("content_blocks", &T::content_blocks, {.omit_empty = true}),
        Field("timestamp_ms", &T::timestamp_ms));
  }
};

template <>
struct JsonStruct<pike::session::AssistantTurnRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::AssistantTurnRecord;
    return std::make_tuple(
        Field("text", &T::text, {.omit_empty = true}),
        Field("text_signature", &T::text_signature, {.omit_empty = true}),
        Field("reasoning", &T::reasoning, {.omit_empty = true}),
        Field("reasoning_signature", &T::reasoning_signature,
              {.omit_empty = true}),
        Field("tool_calls", &T::tool_calls, {.omit_empty = true}),
        Field("provider", &T::provider, {.omit_empty = true}),
        Field("model", &T::model, {.omit_empty = true}),
        Field("thinking_level", &T::thinking_level, {.omit_empty = true}),
        Field("usage", &T::usage), Field("stop_reason", &T::stop_reason),
        Field("error_message", &T::error_message, {.omit_empty = true}),
        Field("timestamp_ms", &T::timestamp_ms),
        Field("blocks", &T::blocks, {.omit_empty = true}));
  }
};

template <>
struct JsonStruct<pike::session::ToolExecutionRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ToolExecutionRecord;
    return std::make_tuple(
        Field("tool_call_id", &T::tool_call_id),
        Field("tool_name", &T::tool_name),
        Field("arguments_json", &T::arguments_json, {.omit_empty = true}),
        Field("success", &T::success),
        Field("content", &T::content, {.omit_empty = true}),
        Field("content_blocks", &T::content_blocks, {.omit_empty = true}),
        Field("error_code", &T::error_code, {.omit_empty = true}),
        Field("error_message", &T::error_message, {.omit_empty = true}),
        Field("details_json", &T::details_json, {.omit_empty = true}),
        Field("spilled_output_path", &T::spilled_output_path,
              {.omit_empty = true}),
        Field("raw_byte_size", &T::raw_byte_size),
        Field("timestamp_ms", &T::timestamp_ms));
  }
};

template <>
struct JsonStruct<pike::session::UserBashRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::UserBashRecord;
    return std::make_tuple(
        Field("command", &T::command), Field("output", &T::output),
        Field("exit_code", &T::exit_code), Field("success", &T::success),
        Field("cancelled", &T::cancelled), Field("truncated", &T::truncated),
        Field("full_output_path", &T::full_output_path, {.omit_empty = true}),
        Field("exclude_from_context", &T::exclude_from_context),
        Field("timestamp_ms", &T::timestamp_ms));
  }
};

template <>
struct JsonStruct<pike::session::CustomMessageRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::CustomMessageRecord;
    return std::make_tuple(
        Field("custom_type", &T::custom_type), Field("text", &T::text),
        Field("content_blocks", &T::content_blocks, {.omit_empty = true}),
        Field("display", &T::display),
        Field("details_json", &T::details_json, {.omit_empty = true}),
        Field("timestamp_ms", &T::timestamp_ms));
  }
};

template <>
struct JsonStruct<pike::session::ModelChangeRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ModelChangeRecord;
    return std::make_tuple(Field("provider", &T::provider),
                           Field("model_id", &T::model_id));
  }
};

template <>
struct JsonStruct<pike::session::ThinkingLevelChangeRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ThinkingLevelChangeRecord;
    return std::make_tuple(
        Field("thinking_level", &T::thinking_level),
        Field("requested_level", &T::requested_level, {.omit_empty = true}));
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
    return std::make_tuple(
        Field("summary", &T::summary),
        Field("source_branch_id", &T::source_branch_id, {.omit_empty = true}),
        Field("source_record_id", &T::source_record_id, {.omit_empty = true}),
        Field("details_json", &T::details_json, {.omit_empty = true}),
        Field("provider", &T::provider, {.omit_empty = true}),
        Field("model", &T::model, {.omit_empty = true}),
        Field("usage", &T::usage));
  }
};

template <>
struct JsonStruct<pike::session::BranchHeadRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::BranchHeadRecord;
    return std::make_tuple(Field("target_id", &T::target_id,
                                 {.nullable = true, .emit_null = true}));
  }
};

template <>
struct JsonStruct<pike::session::CompactionBoundaryRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::CompactionBoundaryRecord;
    return std::make_tuple(
        Field("summary", &T::summary),
        Field("compacted_record_count", &T::compacted_record_count),
        Field("first_kept_record_id", &T::first_kept_record_id),
        Field("kept_record_count", &T::kept_record_count),
        Field("tokens_before", &T::tokens_before),
        Field("provider", &T::provider, {.omit_empty = true}),
        Field("model", &T::model, {.omit_empty = true}),
        Field("usage", &T::usage),
        Field("details_json", &T::details_json, {.omit_empty = true}));
  }
};

template <>
struct JsonStruct<pike::session::LabelRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::LabelRecord;
    return std::make_tuple(Field("target_id", &T::target_id),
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
struct JsonStruct<pike::session::CodemodeStoreRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::CodemodeStoreRecord;
    return std::make_tuple(Field("writes", &T::writes));
  }
};

template <>
struct JsonStruct<pike::session::ContextHandoffMessage> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ContextHandoffMessage;
    return std::make_tuple(Field("role", &T::role), Field("text", &T::text));
  }
};

template <>
struct JsonStruct<pike::session::ContextHandoffRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ContextHandoffRecord;
    return std::make_tuple(
        Field("handoff_id", &T::handoff_id, {.omit_empty = true}),
        Field("context", &T::context),
        Field("messages", &T::messages, {.omit_empty = true}),
        Field("timestamp_ms", &T::timestamp_ms));
  }
};

static_assert(IsValidWireStruct<pike::ai::TokenUsage>());
static_assert(IsValidWireStruct<pike::ai::ToolSchema>());
static_assert(IsValidWireStruct<pike::session::ToolCallRecord>());
static_assert(IsValidWireStruct<pike::session::SessionHeader>());
static_assert(IsValidWireStruct<pike::config::SystemPromptSection>());
static_assert(IsValidWireStruct<pike::config::SystemPromptSectionDelta>());
static_assert(IsValidWireStruct<pike::config::SkillEntry>());
static_assert(IsValidWireStruct<pike::session::SessionGenesisRecord>());
static_assert(IsValidWireStruct<pike::session::RuntimeContextDeltaRecord>());
static_assert(IsValidWireStruct<pike::session::UserPromptRecord>());
static_assert(IsValidWireStruct<pike::session::AssistantTurnRecord>());
static_assert(IsValidWireStruct<pike::session::ToolExecutionRecord>());
static_assert(IsValidWireStruct<pike::session::UserBashRecord>());
static_assert(IsValidWireStruct<pike::session::CustomMessageRecord>());
static_assert(IsValidWireStruct<pike::session::ModelChangeRecord>());
static_assert(IsValidWireStruct<pike::session::ThinkingLevelChangeRecord>());
static_assert(IsValidWireStruct<pike::session::UsageRecord>());
static_assert(IsValidWireStruct<pike::session::BranchSummaryRecord>());
static_assert(IsValidWireStruct<pike::session::BranchHeadRecord>());
static_assert(IsValidWireStruct<pike::session::CompactionBoundaryRecord>());
static_assert(IsValidWireStruct<pike::session::LabelRecord>());
static_assert(IsValidWireStruct<pike::session::SessionInfoRecord>());
static_assert(IsValidWireStruct<pike::session::CodemodeStoreRecord>());
static_assert(IsValidWireStruct<pike::session::ContextHandoffMessage>());
static_assert(IsValidWireStruct<pike::session::ContextHandoffRecord>());

}  // namespace pike::json

namespace pike::session::detail {

std::uint64_t Mix64(std::uint64_t value) noexcept {
  value += 0x9e3779b97f4a7c15ULL;
  value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
  return value ^ (value >> 31U);
}

std::int64_t NowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string FormatIsoTimestampMs(std::int64_t epoch_ms) {
  std::int64_t seconds = epoch_ms / 1000;
  std::int64_t millis = epoch_ms % 1000;
  if (millis < 0) {
    millis += 1000;
    --seconds;
  }
  const auto sec_time = static_cast<std::time_t>(seconds);
  std::tm utc{};
  if (::gmtime_r(&sec_time, &utc) == nullptr) {
    return "1970-01-01T00:00:00.000Z";
  }
  std::array<char, 80> buf{};
  std::snprintf(buf.data(), buf.size(), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                utc.tm_min, utc.tm_sec, static_cast<int>(millis));
  return std::string{buf.data()};
}

std::optional<std::int64_t> ParseIsoTimestampMs(std::string_view iso) {
  if (iso.size() < 20) {
    return std::nullopt;
  }
  auto parse_digits = [&](std::size_t pos, std::size_t len, int& out) -> bool {
    if (pos + len > iso.size()) {
      return false;
    }
    int v = 0;
    for (std::size_t i = 0; i < len; ++i) {
      const char c = iso[pos + i];
      if (c < '0' || c > '9') {
        return false;
      }
      v = v * 10 + (c - '0');
    }
    out = v;
    return true;
  };
  int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0;
  if (!parse_digits(0, 4, year) || iso[4] != '-' || !parse_digits(5, 2, mon) ||
      iso[7] != '-' || !parse_digits(8, 2, day) ||
      (iso[10] != 'T' && iso[10] != 't' && iso[10] != ' ') ||
      !parse_digits(11, 2, hour) || iso[13] != ':' ||
      !parse_digits(14, 2, min) || iso[16] != ':' ||
      !parse_digits(17, 2, sec)) {
    return std::nullopt;
  }
  int millis = 0;
  std::size_t idx = 19;
  if (idx < iso.size() && iso[idx] == '.') {
    ++idx;
    for (int scale = 100;
         idx < iso.size() && iso[idx] >= '0' && iso[idx] <= '9'; ++idx) {
      if (scale > 0) {
        millis += (iso[idx] - '0') * scale;
        scale /= 10;
      }
    }
  }
  int tz_offset_sec = 0;
  if (idx < iso.size() && (iso[idx] == '+' || iso[idx] == '-')) {
    const int sign = iso[idx] == '+' ? 1 : -1;
    int tz_h = 0, tz_m = 0;
    if (parse_digits(idx + 1, 2, tz_h) && idx + 5 <= iso.size()) {
      const std::size_t m_pos =
          (idx + 3 < iso.size() && iso[idx + 3] == ':') ? idx + 4 : idx + 3;
      if (parse_digits(m_pos, 2, tz_m)) {
        tz_offset_sec = sign * (tz_h * 3600 + tz_m * 60);
      }
    }
  }
  std::tm utc{};
  utc.tm_year = year - 1900;
  utc.tm_mon = mon - 1;
  utc.tm_mday = day;
  utc.tm_hour = hour;
  utc.tm_min = min;
  utc.tm_sec = sec;
  const std::time_t epoch_sec = ::timegm(&utc);
  if (epoch_sec == static_cast<std::time_t>(-1) && year != 1969) {
    return std::nullopt;
  }
  return (static_cast<std::int64_t>(epoch_sec) - tz_offset_sec) * 1000 + millis;
}

std::string GenerateSessionId() {
  const auto ms = static_cast<std::uint64_t>(NowMs());
  const std::uint64_t r1 = codec_detail::NextEntropy64();
  const std::uint64_t r2 = codec_detail::NextEntropy64();
  std::array<char, 64> buf{};
  std::snprintf(buf.data(), buf.size(), "%08x-%04x-%04x-%04x-%012llx",
                static_cast<std::uint32_t>((ms >> 16U) & 0xFFFFFFFFULL),
                static_cast<std::uint16_t>(ms & 0xFFFFULL),
                static_cast<std::uint16_t>(0x7000U | (r1 & 0x0FFFU)),
                static_cast<std::uint16_t>(0x8000U | ((r1 >> 16U) & 0x3FFFU)),
                static_cast<unsigned long long>(r2 & 0xFFFFFFFFFFFFULL));
  return std::string{buf.data()};
}

std::string GenerateShortHexId() {
  std::array<char, 9> hex{};
  std::snprintf(hex.data(), hex.size(), "%08x",
                static_cast<std::uint32_t>(codec_detail::NextEntropy64()));
  return std::string{hex.data()};
}

namespace codec_detail {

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
                        std::string_view timestamp, std::string_view turn_id) {
  writer.Field("type", type);
  writer.Field("id", id);
  if (parent_id.empty()) {
    writer.NullField("parent_id");
  } else {
    writer.Field("parent_id", parent_id);
  }
  writer.Field("timestamp", timestamp);
  if (!turn_id.empty()) {
    writer.Field("turn_id", turn_id);
  }
}

std::optional<std::string> ExtractOptionalTurnId(pike::json::View e) {
  if (const auto tid = e.GetString("turn_id"); tid && !tid->empty()) {
    return std::string{*tid};
  }
  return std::nullopt;
}

template <typename RecordT>
ConversationRecord DecodeWireRecord(pike::json::View e,
                                    std::int64_t fallback_ts_ms) {
  RecordT rec{};
  (void)pike::json::FromJson(e, rec, kLenientPolicy);
  if constexpr (requires { rec.timestamp_ms; }) {
    if (rec.timestamp_ms == 0) {
      rec.timestamp_ms = fallback_ts_ms;
    }
  }
  if constexpr (std::is_same_v<RecordT, LabelRecord>) {
    if (rec.label && rec.label->empty()) {
      rec.label.reset();
    }
  } else if constexpr (std::is_same_v<RecordT, BranchHeadRecord>) {
    if (rec.target_id && rec.target_id->empty()) {
      rec.target_id.reset();
    }
  }
  return ConversationRecord{std::move(rec)};
}

template <typename Variant, std::size_t... Is>
std::optional<ConversationRecord> DecodeEntryDispatch(
    std::string_view type, pike::json::View e, std::int64_t fallback_ts_ms,
    std::index_sequence<Is...>) {
  std::optional<ConversationRecord> out;
  const bool matched =
      ((type == std::variant_alternative_t<Is, Variant>::kKind
            ? (out = DecodeWireRecord<std::variant_alternative_t<Is, Variant>>(
                   e, fallback_ts_ms),
               true)
            : false) ||
       ...);
  (void)matched;
  return out;
}

std::optional<ConversationRecord> DecodeEntry(pike::json::View e,
                                              std::int64_t fallback_ts_ms) {
  const std::string_view type = e.GetString("type").value_or("");
  if (type.empty()) {
    return std::nullopt;
  }
  return DecodeEntryDispatch<ConversationRecord>(
      type, e, fallback_ts_ms,
      std::make_index_sequence<std::variant_size_v<ConversationRecord>>{});
}

std::optional<SessionHeader> ParseHeader(pike::json::View e,
                                         std::string_view fallback_cwd = {}) {
  if (e.GetString("type").value_or("") != "session") {
    return std::nullopt;
  }
  const auto ver = e.GetInt64("version");
  if (!ver || *ver != kCurrentSessionVersion) {
    return std::nullopt;
  }
  SessionHeader hdr{.version = kCurrentSessionVersion,
                    .cwd = std::string{fallback_cwd}};
  (void)pike::json::FromJson(e, hdr, kLenientPolicy);
  if (hdr.id.empty() || hdr.version != kCurrentSessionVersion) {
    return std::nullopt;
  }
  return hdr;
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

[[nodiscard]] bool IsSupportedEntryType(std::string_view type) noexcept {
  if (type == "session") {
    return true;
  }
  for (const std::string_view kind : kConversationRecordKinds) {
    if (type == kind) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] std::string_view PeekLeadingJsonType(
    std::string_view line) noexcept {
  std::size_t i = 0;
  auto skip_ws = [&]() noexcept {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
  };
  skip_ws();
  if (i >= line.size() || line[i] != '{') return {};
  ++i;
  skip_ws();
  if (!line.substr(i).starts_with("\"type\"")) return {};
  i += 6U;
  skip_ws();
  if (i >= line.size() || line[i] != ':') return {};
  ++i;
  skip_ws();
  if (i >= line.size() || line[i] != '"') return {};
  ++i;
  const std::size_t start = i;
  while (i < line.size() && line[i] != '"' && line[i] != '\\') ++i;
  if (i >= line.size() || line[i] != '"') return {};
  return line.substr(start, i - start);
}

[[nodiscard]] std::optional<std::string_view> ExtractUnescapedQuotedField(
    std::string_view prefix, std::string_view key) noexcept {
  const std::size_t kp = prefix.find(key);
  if (kp == std::string_view::npos) return std::nullopt;
  const std::size_t vs = kp + key.size();
  const std::size_t ve = prefix.find('"', vs);
  if (ve == std::string_view::npos) return std::nullopt;
  const std::string_view val = prefix.substr(vs, ve - vs);
  if (val.find('\\') != std::string_view::npos) return std::nullopt;
  return val;
}

[[nodiscard]] std::optional<std::string_view> ExtractFastParentId(
    std::string_view prefix) noexcept {
  const std::size_t kp = prefix.find("\"parent_id\":");
  if (kp == std::string_view::npos) return std::nullopt;
  std::size_t p = kp + 12U;
  while (p < prefix.size() && (prefix[p] == ' ' || prefix[p] == '\t')) ++p;
  if (p >= prefix.size()) return std::nullopt;
  if (prefix.substr(p).starts_with("null")) return std::string_view{};
  if (prefix[p] != '"') return std::nullopt;
  const std::size_t vs = p + 1U;
  const std::size_t ve = prefix.find('"', vs);
  if (ve == std::string_view::npos) return std::nullopt;
  const std::string_view val = prefix.substr(vs, ve - vs);
  if (val.find('\\') != std::string_view::npos) return std::nullopt;
  return val;
}

struct FastUnsupportedMeta {
  std::string id{};
  std::string parent_id{};
  std::string timestamp{};
};

[[nodiscard]] std::optional<FastUnsupportedMeta> TryFastSkipUnsupportedLine(
    std::string_view line) {
  if (line.size() < 256U || !line.ends_with('}')) return std::nullopt;
  const std::string_view type = PeekLeadingJsonType(line);
  if (type.empty() || IsSupportedEntryType(type)) return std::nullopt;
  const std::string_view prefix =
      line.substr(0, std::min<std::size_t>(line.size(), 320U));
  const auto id = ExtractUnescapedQuotedField(prefix, "\"id\":\"");
  if (!id || id->empty()) return std::nullopt;
  const auto parent = ExtractFastParentId(prefix);
  if (!parent) return std::nullopt;
  const auto ts = ExtractUnescapedQuotedField(prefix, "\"timestamp\":\"");
  return FastUnsupportedMeta{
      .id = std::string{*id},
      .parent_id = std::string{*parent},
      .timestamp = ts ? std::string{*ts} : std::string{},
  };
}

void ResolveSkippedParent(
    std::string& parent_id,
    const std::unordered_map<std::string, std::string>& remap) {
  for (std::size_t hops = 0; !parent_id.empty() && hops < 128; ++hops) {
    const auto it = remap.find(parent_id);
    if (it == remap.end()) break;
    parent_id = it->second;
  }
}

void ApplyActiveCursorUpdate(std::string& active_record_id,
                             std::string_view entry_id,
                             const ConversationRecord& record) {
  if (const auto* bh = std::get_if<BranchHeadRecord>(&record)) {
    active_record_id = bh->target_id.value_or("");
  } else {
    active_record_id = std::string{entry_id};
  }
}

struct SummaryScanState {
  SessionSummary summary{};
  SessionHeader header{};
  std::string resolved{};
  std::string_view fallback_cwd{};
  bool saw_header{false};
};

bool TryFastCountSummaryLine(SummaryScanState& st, std::string_view line) {
  if (!st.saw_header || line.size() < 48U || !line.ends_with('}')) {
    return false;
  }
  const std::string_view type = PeekLeadingJsonType(line);
  if (type.empty()) return false;
  if (!IsSupportedEntryType(type)) {
    auto skipped = TryFastSkipUnsupportedLine(line);
    if (!skipped) return false;
    const std::int64_t ms =
        ParseIsoTimestampMs(skipped->timestamp).value_or(st.summary.updated_ms);
    st.summary.updated_ms = std::max(st.summary.updated_ms, ms);
    return true;
  }
  if (type == SessionInfoRecord::kKind || type == BranchHeadRecord::kKind ||
      (type == UserPromptRecord::kKind && st.summary.first_message.empty())) {
    return false;
  }
  const std::string_view prefix =
      line.substr(0, std::min<std::size_t>(line.size(), 320U));
  const auto id = ExtractUnescapedQuotedField(prefix, "\"id\":\"");
  if (!id || id->empty()) return false;
  if (const auto ts = ExtractUnescapedQuotedField(prefix, "\"timestamp\":\"");
      ts && !ts->empty()) {
    const std::int64_t ms =
        ParseIsoTimestampMs(*ts).value_or(st.summary.updated_ms);
    st.summary.updated_ms = std::max(st.summary.updated_ms, ms);
  }
  ++st.summary.record_count;
  if (type == UserPromptRecord::kKind || type == AssistantTurnRecord::kKind ||
      type == ToolExecutionRecord::kKind || type == UserBashRecord::kKind) {
    ++st.summary.message_count;
  }
  st.summary.active_record_id = std::string{*id};
  return true;
}

Status ProcessSummaryLine(SummaryScanState& st, std::string_view raw_line) {
  const std::string_view line = TrimLine(raw_line);
  if (line.empty() || !line.starts_with('{')) return Ok();
  if (TryFastCountSummaryLine(st, line)) return Ok();

  auto doc = pike::json::ParseDoc(line);
  if (!doc || !doc->Root().IsObject()) return Ok();
  const pike::json::View e = doc->Root();
  if (!st.saw_header) {
    auto hdr = ParseHeader(e, st.fallback_cwd);
    if (!hdr) {
      return Fail(ErrorCode::kParseError,
                  "Invalid session header in '" + st.resolved + "'");
    }
    st.saw_header = true;
    st.header = std::move(*hdr);
    st.summary.session_id = st.header.id;
    st.summary.path = st.resolved;
    st.summary.cwd = st.header.cwd;
    st.summary.parent_session_path = st.header.parent_session;
    st.summary.created_ms =
        ParseIsoTimestampMs(st.header.timestamp).value_or(NowMs());
    st.summary.updated_ms = st.summary.created_ms;
    return Ok();
  }
  const std::string_view id = e.GetString("id").value_or("");
  if (id.empty()) return Ok();
  const std::string_view ts = e.GetString("timestamp").value_or("");
  const std::int64_t ms =
      ParseIsoTimestampMs(ts).value_or(st.summary.updated_ms);
  st.summary.updated_ms = std::max(st.summary.updated_ms, ms);
  auto decoded = DecodeEntry(e, ms);
  if (!decoded) return Ok();
  if (st.summary.first_message.empty()) {
    if (const auto* u = std::get_if<UserPromptRecord>(&*decoded)) {
      st.summary.first_message = SanitizeSessionName(u->text);
    }
  }
  if (const auto* info = std::get_if<SessionInfoRecord>(&*decoded)) {
    st.summary.name = SanitizeSessionName(info->name.value_or(""));
  }
  if (IsCountedMessageRecord(*decoded)) ++st.summary.message_count;
  ++st.summary.record_count;
  ApplyActiveCursorUpdate(st.summary.active_record_id, id, *decoded);
  return Ok();
}

enum class LazyEntryKind : std::uint8_t {
  kOther = 0,
  kUnsupported = 1,
  kCompaction = 2,
  kModelChange = 3,
  kThinkingLevelChange = 4,
  kSessionInfo = 5,
  kLabel = 6,
  kSessionGenesis = 7,
  kRuntimeDelta = 8,
  kUser = 9,
  kToolResult = 10,
  kAssistant = 11,
  kCodemodeStore = 12,
  kBranchHead = 13,
};

struct LazyLineEntry {
  std::uint64_t offset{0};
  std::uint32_t length{0};
  LazyEntryKind kind{LazyEntryKind::kOther};
  std::string id{};
  std::string parent_id{};
};

struct LazyCompactionInfo {
  std::string first_kept_id{};
  std::size_t kept_record_count{0};
};

struct LazyIndexScan {
  SessionHeader header{};
  std::int64_t created_ms{0};
  std::int64_t updated_ms{0};
  std::vector<LazyLineEntry> entries{};
  std::unordered_map<std::size_t, LazyCompactionInfo> compactions{};
  std::unordered_map<std::string, std::string> skipped_parent_remap{};
  std::size_t unsupported_count{0};
  std::size_t first_user_entry_idx{std::numeric_limits<std::size_t>::max()};
  std::string active_leaf_id{};
  bool saw_header{false};
};

[[nodiscard]] LazyEntryKind ClassifyEntryType(std::string_view type) noexcept {
  if (type == SessionGenesisRecord::kKind)
    return LazyEntryKind::kSessionGenesis;
  if (type == RuntimeContextDeltaRecord::kKind) {
    return LazyEntryKind::kRuntimeDelta;
  }
  if (type == UserPromptRecord::kKind) return LazyEntryKind::kUser;
  if (type == AssistantTurnRecord::kKind) return LazyEntryKind::kAssistant;
  if (type == ToolExecutionRecord::kKind) return LazyEntryKind::kToolResult;
  if (type == CompactionBoundaryRecord::kKind) {
    return LazyEntryKind::kCompaction;
  }
  if (type == ModelChangeRecord::kKind) return LazyEntryKind::kModelChange;
  if (type == ThinkingLevelChangeRecord::kKind) {
    return LazyEntryKind::kThinkingLevelChange;
  }
  if (type == SessionInfoRecord::kKind) return LazyEntryKind::kSessionInfo;
  if (type == LabelRecord::kKind) return LazyEntryKind::kLabel;
  if (type == CodemodeStoreRecord::kKind) return LazyEntryKind::kCodemodeStore;
  if (type == BranchHeadRecord::kKind) return LazyEntryKind::kBranchHead;
  if (type == UserBashRecord::kKind || type == CustomMessageRecord::kKind ||
      type == BranchSummaryRecord::kKind || type == UsageRecord::kKind ||
      type == ContextHandoffRecord::kKind) {
    return LazyEntryKind::kOther;
  }
  return LazyEntryKind::kUnsupported;
}

bool TryFastIndexLine(std::string_view line, std::uint64_t offset,
                      std::uint32_t length, LazyIndexScan& scan) {
  const std::string_view type = PeekLeadingJsonType(line);
  if (type.empty()) return false;
  if (!IsSupportedEntryType(type)) {
    auto skipped = TryFastSkipUnsupportedLine(line);
    if (!skipped) return false;
    ResolveSkippedParent(skipped->parent_id, scan.skipped_parent_remap);
    const std::int64_t ms =
        ParseIsoTimestampMs(skipped->timestamp).value_or(scan.updated_ms);
    scan.updated_ms = std::max(scan.updated_ms, ms);
    ++scan.unsupported_count;
    scan.skipped_parent_remap.emplace(std::move(skipped->id),
                                      std::move(skipped->parent_id));
    return true;
  }
  if (type == CompactionBoundaryRecord::kKind ||
      type == BranchHeadRecord::kKind) {
    return false;
  }
  const LazyEntryKind kind = ClassifyEntryType(type);
  if (kind == LazyEntryKind::kUnsupported) return false;

  const std::string_view prefix =
      line.substr(0, std::min<std::size_t>(line.size(), 320U));
  const auto id = ExtractUnescapedQuotedField(prefix, "\"id\":\"");
  if (!id || id->empty()) return false;
  const auto parent = ExtractFastParentId(prefix);
  if (!parent) return false;
  if (const auto ts = ExtractUnescapedQuotedField(prefix, "\"timestamp\":\"");
      ts && !ts->empty()) {
    const std::int64_t ms = ParseIsoTimestampMs(*ts).value_or(scan.updated_ms);
    scan.updated_ms = std::max(scan.updated_ms, ms);
  }

  std::string resolved_parent{*parent};
  ResolveSkippedParent(resolved_parent, scan.skipped_parent_remap);
  if (kind == LazyEntryKind::kUser &&
      scan.first_user_entry_idx == std::numeric_limits<std::size_t>::max()) {
    scan.first_user_entry_idx = scan.entries.size();
  }
  scan.active_leaf_id = std::string{*id};
  scan.entries.push_back({
      .offset = offset,
      .length = length,
      .kind = kind,
      .id = std::string{*id},
      .parent_id = std::move(resolved_parent),
  });
  return true;
}

bool IndexLineDomFallback(std::string_view line, std::uint64_t offset,
                          std::uint32_t length, std::string_view fallback_cwd,
                          LazyIndexScan& scan) {
  auto doc = pike::json::ParseDoc(line);
  if (!doc || !doc->Root().IsObject()) return true;
  const pike::json::View e = doc->Root();

  if (!scan.saw_header) {
    auto hdr = ParseHeader(e, fallback_cwd);
    if (!hdr) return false;
    scan.saw_header = true;
    scan.header = std::move(*hdr);
    scan.created_ms =
        ParseIsoTimestampMs(scan.header.timestamp).value_or(NowMs());
    scan.updated_ms = scan.created_ms;
    return true;
  }

  const auto id = e.GetString("id");
  if (!id || id->empty()) return false;
  std::string parent_id{e.GetString("parent_id").value_or("")};
  ResolveSkippedParent(parent_id, scan.skipped_parent_remap);
  const std::int64_t ms =
      ParseIsoTimestampMs(e.GetString("timestamp").value_or(""))
          .value_or(scan.updated_ms);
  scan.updated_ms = std::max(scan.updated_ms, ms);

  const std::string_view type = e.GetString("type").value_or("");
  const LazyEntryKind kind = ClassifyEntryType(type);
  if (kind == LazyEntryKind::kUnsupported) {
    ++scan.unsupported_count;
    scan.skipped_parent_remap.emplace(std::string{*id}, std::move(parent_id));
    return true;
  }
  const std::size_t entry_idx = scan.entries.size();
  if (kind == LazyEntryKind::kCompaction) {
    LazyCompactionInfo cinfo;
    cinfo.first_kept_id =
        std::string{e.GetString("first_kept_record_id").value_or("")};
    cinfo.kept_record_count =
        static_cast<std::size_t>(e.GetUint64("kept_record_count").value_or(0U));
    scan.compactions.emplace(entry_idx, std::move(cinfo));
    scan.active_leaf_id = std::string{*id};
  } else if (kind == LazyEntryKind::kBranchHead) {
    if (const auto target = e.GetString("target_id");
        target && !target->empty()) {
      scan.active_leaf_id = std::string{*target};
    } else {
      scan.active_leaf_id.clear();
    }
  } else {
    if (kind == LazyEntryKind::kUser &&
        scan.first_user_entry_idx == std::numeric_limits<std::size_t>::max()) {
      scan.first_user_entry_idx = entry_idx;
    }
    scan.active_leaf_id = std::string{*id};
  }
  scan.entries.push_back({
      .offset = offset,
      .length = length,
      .kind = kind,
      .id = std::string{*id},
      .parent_id = std::move(parent_id),
  });
  return true;
}

Result<bool> ScanLazyIndexFromFd(int fd, std::string_view resolved,
                                 std::string_view fallback_cwd,
                                 std::size_t reserve_hint,
                                 LazyIndexScan& scan) {
  if (reserve_hint > 0) {
    scan.entries.reserve(reserve_hint);
  }
  std::vector<char> chunk(kStreamReadChunkBytes);
  std::string line_buf;
  std::uint64_t file_pos = 0;
  std::uint64_t line_start = 0;
  bool in_line_buf = false;

  auto handle_line = [&](std::string_view raw, std::uint64_t off) -> bool {
    const std::string_view line = TrimLine(raw);
    if (line.empty() || !line.starts_with('{')) return true;
    const auto len = static_cast<std::uint32_t>(raw.size());
    if (scan.saw_header && TryFastIndexLine(line, off, len, scan)) {
      return true;
    }
    return IndexLineDomFallback(line, off, len, fallback_cwd, scan);
  };

  while (true) {
    const ssize_t n = ::read(fd, chunk.data(), chunk.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      return Fail(ErrorCode::kIoError, "Failed to read session file '" +
                                           std::string{resolved} +
                                           "': " + std::strerror(errno));
    }
    if (n == 0) {
      if (in_line_buf && !line_buf.empty()) {
        if (!handle_line(line_buf, line_start)) return false;
      }
      break;
    }
    std::string_view view{chunk.data(), static_cast<std::size_t>(n)};
    std::size_t cursor = 0;
    while (cursor < view.size()) {
      const void* nl_ptr =
          std::memchr(view.data() + cursor, '\n', view.size() - cursor);
      if (nl_ptr == nullptr) {
        if (!in_line_buf) {
          line_start = file_pos + cursor;
          in_line_buf = true;
        }
        line_buf.append(view.data() + cursor, view.size() - cursor);
        break;
      }
      const auto nl = static_cast<std::size_t>(
          static_cast<const char*>(nl_ptr) - view.data());
      if (!in_line_buf) {
        const std::uint64_t off = file_pos + cursor;
        if (!handle_line(view.substr(cursor, nl - cursor), off)) return false;
      } else {
        line_buf.append(view.data() + cursor, nl - cursor);
        const bool ok = handle_line(line_buf, line_start);
        line_buf.clear();
        in_line_buf = false;
        if (!ok) return false;
      }
      cursor = nl + 1U;
    }
    file_pos += static_cast<std::uint64_t>(n);
  }
  return scan.saw_header;
}

struct LazySelectionPlan {
  std::vector<std::size_t> selected_indices{};
  std::vector<std::size_t> pre_window_context_indices{};
  std::vector<std::uint8_t> is_active_lineage{};
  std::string active_leaf_id{};
  std::uint64_t deferred_compaction_count{0};
  bool is_lazy{false};
};

std::size_t ResolveLazyCompactionSpanStart(
    const LazyIndexScan& scan, const std::vector<std::size_t>& lineage,
    std::size_t last_compaction_pos, std::size_t& out_min_start) {
  std::size_t kept_start = last_compaction_pos;
  bool resolved = false;
  if (const auto cit = scan.compactions.find(lineage[last_compaction_pos]);
      cit != scan.compactions.end()) {
    const LazyCompactionInfo& cinfo = cit->second;
    if (!cinfo.first_kept_id.empty()) {
      if (cinfo.first_kept_id ==
          scan.entries[lineage[last_compaction_pos]].id) {
        resolved = true;
      } else {
        for (std::size_t i = 0; i < last_compaction_pos; ++i) {
          if (scan.entries[lineage[i]].id == cinfo.first_kept_id) {
            kept_start = i;
            resolved = true;
            break;
          }
        }
      }
    }
    if (!resolved && cinfo.kept_record_count > 0 &&
        cinfo.kept_record_count <= last_compaction_pos) {
      kept_start = last_compaction_pos - cinfo.kept_record_count;
    }
  }

  out_min_start = 0;
  for (std::size_t i = last_compaction_pos; i > 0; --i) {
    if (scan.entries[lineage[i - 1U]].kind == LazyEntryKind::kCompaction) {
      out_min_start = i;
      kept_start = std::max(kept_start, out_min_start);
      break;
    }
  }
  while (kept_start > out_min_start && kept_start < last_compaction_pos &&
         scan.entries[lineage[kept_start]].kind == LazyEntryKind::kToolResult) {
    --kept_start;
  }
  return kept_start;
}

void PopulateLazyCompactionPlan(const LazyIndexScan& scan,
                                const std::vector<std::size_t>& lineage,
                                std::size_t kept_start, std::size_t min_start,
                                LazySelectionPlan& plan) {
  plan.is_lazy = true;
  std::size_t last_info = lineage.size();
  std::vector<std::size_t> pre_window_positions;
  for (std::size_t i = 0; i < kept_start; ++i) {
    const LazyLineEntry& entry = scan.entries[lineage[i]];
    const LazyEntryKind k = entry.kind;
    if (k == LazyEntryKind::kSessionGenesis ||
        k == LazyEntryKind::kRuntimeDelta ||
        k == LazyEntryKind::kCodemodeStore) {
      pre_window_positions.push_back(i);
    } else if (k == LazyEntryKind::kModelChange ||
               k == LazyEntryKind::kThinkingLevelChange ||
               k == LazyEntryKind::kAssistant) {
      plan.pre_window_context_indices.push_back(lineage[i]);
    } else if (k == LazyEntryKind::kSessionInfo) {
      last_info = i;
    }
  }
  if (last_info < kept_start) pre_window_positions.push_back(last_info);
  if (min_start > 0 && kept_start == min_start) {
    pre_window_positions.push_back(min_start - 1U);
  }
  std::sort(pre_window_positions.begin(), pre_window_positions.end());
  pre_window_positions.erase(
      std::unique(pre_window_positions.begin(), pre_window_positions.end()),
      pre_window_positions.end());

  plan.deferred_compaction_count = 0;
  for (std::size_t i = 0; i < kept_start; ++i) {
    if (scan.entries[lineage[i]].kind == LazyEntryKind::kCompaction &&
        !std::binary_search(pre_window_positions.begin(),
                            pre_window_positions.end(), i)) {
      ++plan.deferred_compaction_count;
    }
  }

  plan.is_active_lineage.assign(scan.entries.size(), 0U);
  std::vector<std::uint8_t> selected_mask(scan.entries.size(), 0U);
  for (const std::size_t pos : pre_window_positions) {
    const std::size_t idx = lineage[pos];
    plan.is_active_lineage[idx] = 1U;
    selected_mask[idx] = 1U;
  }
  for (std::size_t pos = kept_start; pos < lineage.size(); ++pos) {
    const std::size_t idx = lineage[pos];
    plan.is_active_lineage[idx] = 1U;
    selected_mask[idx] = 1U;
  }
  // Preserve every LabelRecord, BranchHeadRecord, and the latest
  // SessionInfoRecord across the file so labels, branch heads, and session
  // name match a full load.
  std::size_t last_global_info = scan.entries.size();
  for (std::size_t i = 0; i < scan.entries.size(); ++i) {
    const LazyEntryKind k = scan.entries[i].kind;
    if (k == LazyEntryKind::kLabel || k == LazyEntryKind::kBranchHead) {
      selected_mask[i] = 1U;
    } else if (k == LazyEntryKind::kSessionInfo) {
      last_global_info = i;
    }
  }
  if (last_global_info < scan.entries.size()) {
    selected_mask[last_global_info] = 1U;
  }
  plan.selected_indices.reserve(pre_window_positions.size() +
                                (lineage.size() - kept_start) + 8U);
  for (std::size_t i = 0; i < scan.entries.size(); ++i) {
    if (selected_mask[i] != 0U) {
      plan.selected_indices.push_back(i);
    }
  }
}

LazySelectionPlan PlanLazySelection(const LazyIndexScan& scan) {
  LazySelectionPlan plan;
  plan.active_leaf_id = scan.active_leaf_id;
  if (scan.entries.empty()) return plan;

  std::unordered_map<std::string_view, std::size_t> id_to_idx;
  id_to_idx.reserve(scan.entries.size());
  for (std::size_t i = 0; i < scan.entries.size(); ++i) {
    id_to_idx.emplace(scan.entries[i].id, i);
  }

  if (!scan.active_leaf_id.empty()) {
    if (const auto leaf_it = id_to_idx.find(scan.active_leaf_id);
        leaf_it != id_to_idx.end()) {
      std::vector<std::size_t> lineage;
      std::vector<std::uint8_t> visited(scan.entries.size(), 0U);
      std::size_t cur = leaf_it->second;
      while (visited[cur] == 0U) {
        visited[cur] = 1U;
        lineage.push_back(cur);
        const std::string& pid = scan.entries[cur].parent_id;
        if (pid.empty()) break;
        const auto it = id_to_idx.find(pid);
        if (it == id_to_idx.end()) break;
        cur = it->second;
      }
      std::reverse(lineage.begin(), lineage.end());

      std::size_t last_compaction_pos = lineage.size();
      for (std::size_t i = lineage.size(); i > 0; --i) {
        if (scan.entries[lineage[i - 1U]].kind == LazyEntryKind::kCompaction) {
          last_compaction_pos = i - 1U;
          break;
        }
      }

      if (last_compaction_pos < lineage.size()) {
        std::size_t min_start = 0;
        const std::size_t kept_start = ResolveLazyCompactionSpanStart(
            scan, lineage, last_compaction_pos, min_start);
        if (kept_start >= kMinLazySkippedEntries) {
          PopulateLazyCompactionPlan(scan, lineage, kept_start, min_start,
                                     plan);
          return plan;
        }
      }
    }
  }

  plan.selected_indices.reserve(scan.entries.size());
  for (std::size_t i = 0; i < scan.entries.size(); ++i) {
    plan.selected_indices.push_back(i);
  }
  return plan;
}

Status PreadExactLine(int fd, std::uint64_t offset, std::uint32_t length,
                      std::string& out, std::string_view resolved) {
  out.resize(length);
  std::size_t got = 0;
  while (got < length) {
    const ssize_t n = ::pread(fd, out.data() + got, length - got,
                              static_cast<off_t>(offset + got));
    if (n < 0) {
      if (errno == EINTR) continue;
      return Fail(ErrorCode::kIoError, "Failed to read session file '" +
                                           std::string{resolved} +
                                           "': " + std::strerror(errno));
    }
    if (n == 0) {
      out.resize(got);
      break;
    }
    got += static_cast<std::size_t>(n);
  }
  return Ok();
}

Result<BranchSettings> ResolveDeferredSettings(
    int fd, const LazyIndexScan& scan,
    std::span<const std::size_t> context_indices, std::string_view resolved,
    std::string& line_buf) {
  BranchSettingsScan settings;
  for (auto it = context_indices.rbegin(); it != context_indices.rend(); ++it) {
    if (settings.Done()) break;
    const LazyLineEntry& meta = scan.entries[*it];
    if (settings.NeedsOnlyThinkingChange() &&
        meta.kind != LazyEntryKind::kThinkingLevelChange) {
      continue;
    }
    PIKE_TRY(PreadExactLine(fd, meta.offset, meta.length, line_buf, resolved));
    auto doc = pike::json::ParseDoc(TrimLine(line_buf));
    if (!doc || !doc->Root().IsObject()) continue;
    if (const auto decoded = DecodeEntry(doc->Root(), 0)) {
      settings.Visit(*decoded);
    }
  }
  return settings.Finish();
}

Result<std::optional<SessionSnapshot>> TryParseLazyPreCompactionFromFd(
    int fd, std::string_view resolved, std::string_view fallback_cwd,
    std::size_t reserve_hint) {
  LazyIndexScan scan;
  PIKE_ASSIGN_OR_RETURN(
      bool index_ok,
      ScanLazyIndexFromFd(fd, resolved, fallback_cwd, reserve_hint, scan));
  if (!index_ok) {
    return std::optional<SessionSnapshot>{std::nullopt};
  }

  const LazySelectionPlan plan = PlanLazySelection(scan);
  SessionSnapshot snap;
  snap.header = std::move(scan.header);
  snap.summary.session_id = snap.header.id;
  snap.summary.path = std::string{resolved};
  snap.summary.cwd = snap.header.cwd;
  snap.summary.parent_session_path = snap.header.parent_session;
  snap.summary.created_ms = scan.created_ms;
  snap.summary.updated_ms = scan.updated_ms;
  snap.unsupported_record_count = scan.unsupported_count;
  snap.records.reserve(plan.selected_indices.size());

  std::string line_buf;
  std::int64_t next_seq = 1;
  std::string prev_lineage_id;

  if (plan.is_lazy && scan.first_user_entry_idx < scan.entries.size()) {
    const LazyLineEntry& fu = scan.entries[scan.first_user_entry_idx];
    PIKE_TRY(PreadExactLine(fd, fu.offset, fu.length, line_buf, resolved));
    if (auto doc = pike::json::ParseDoc(TrimLine(line_buf));
        doc && doc->Root().IsObject()) {
      if (auto dec = DecodeEntry(doc->Root(), scan.created_ms)) {
        if (const auto* u = std::get_if<UserPromptRecord>(&*dec)) {
          snap.summary.first_message = SanitizeSessionName(u->text);
        }
      }
    }
  }

  for (const std::size_t idx : plan.selected_indices) {
    const LazyLineEntry& meta = scan.entries[idx];
    PIKE_TRY(PreadExactLine(fd, meta.offset, meta.length, line_buf, resolved));
    const std::string_view line = TrimLine(line_buf);
    auto doc = pike::json::ParseDoc(line);
    if (!doc || !doc->Root().IsObject()) {
      if (!plan.is_lazy) return std::optional<SessionSnapshot>{std::nullopt};
      continue;
    }
    const pike::json::View e = doc->Root();
    const std::string ts{e.GetString("timestamp").value_or("")};
    const std::int64_t ms =
        ParseIsoTimestampMs(ts).value_or(snap.summary.updated_ms);
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);

    auto decoded = DecodeEntry(e, ms);
    if (!decoded) {
      if (!plan.is_lazy) return std::optional<SessionSnapshot>{std::nullopt};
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
    std::string parent_id = meta.parent_id;
    if (plan.is_lazy && idx < plan.is_active_lineage.size() &&
        plan.is_active_lineage[idx] != 0U) {
      parent_id = prev_lineage_id;
      prev_lineage_id = meta.id;
    }
    snap.records.push_back({
        .id = meta.id,
        .parent_id = std::move(parent_id),
        .seq = next_seq++,
        .timestamp = ts,
        .created_at_ms = ms,
        .turn_id = ExtractOptionalTurnId(e),
        .record = std::move(*decoded),
    });
  }

  snap.has_deferred_prefix = plan.is_lazy;
  if (plan.is_lazy) {
    PIKE_ASSIGN_OR_RETURN(
        BranchSettings deferred_ctx,
        ResolveDeferredSettings(fd, scan, plan.pre_window_context_indices,
                                resolved, line_buf));
    snap.deferred_context_settings = std::move(deferred_ctx);
    snap.deferred_compaction_count = plan.deferred_compaction_count;
    snap.deferred_index.entries.reserve(scan.entries.size());
    for (LazyLineEntry& entry : scan.entries) {
      snap.deferred_index.entries.push_back({
          .offset = entry.offset,
          .length = entry.length,
          .id = std::move(entry.id),
          .parent_id = std::move(entry.parent_id),
      });
    }
  }
  snap.summary.record_count = snap.records.size();
  snap.summary.title = !snap.summary.name.empty() ? snap.summary.name
                                                  : snap.summary.first_message;
  snap.summary.active_record_id = plan.active_leaf_id;
  return std::optional<SessionSnapshot>{std::move(snap)};
}

void ApplyStatMtimeFallback(SessionSnapshot& snap, bool have_stat,
                            const struct stat& st) noexcept {
  if (snap.summary.created_ms == 0 && have_stat) {
    const std::int64_t mtime_ms =
        static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000 +
        static_cast<std::int64_t>(st.st_mtim.tv_nsec) / 1'000'000;
    snap.summary.created_ms = mtime_ms;
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, mtime_ms);
  }
}

template <typename NextLine>
Result<SessionSnapshot> ParseJsonlLines(NextLine next_line,
                                        std::string_view file_path,
                                        std::string_view fallback_cwd,
                                        std::size_t reserve_hint = 0) {
  SessionSnapshot snap;
  if (reserve_hint > 0) {
    snap.records.reserve(reserve_hint);
  }
  bool saw_header = false;
  std::int64_t next_seq = 1;
  std::unordered_map<std::string, std::string> skipped_parent_remap;

  while (true) {
    auto next = next_line();
    if (!next) {
      return std::unexpected(next.error());
    }
    // Bind a local: clang-tidy-19's bugprone-unchecked-optional-access cannot
    // track nested optional<unique_ptr<T>> indirection through **.
    auto& next_value = *next;
    if (!next_value) {
      break;
    }
    const std::string_view line = TrimLine(*next_value);
    if (line.empty() || !line.starts_with('{')) {
      continue;
    }

    if (saw_header) {
      if (auto skipped = TryFastSkipUnsupportedLine(line)) {
        ResolveSkippedParent(skipped->parent_id, skipped_parent_remap);
        const std::int64_t ms = ParseIsoTimestampMs(skipped->timestamp)
                                    .value_or(snap.summary.updated_ms);
        snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);
        ++snap.unsupported_record_count;
        skipped_parent_remap.emplace(std::move(skipped->id),
                                     std::move(skipped->parent_id));
        continue;
      }
    }

    auto doc = pike::json::ParseDoc(line);
    if (!doc || !doc->Root().IsObject()) {
      continue;
    }
    const pike::json::View e = doc->Root();

    if (!saw_header) {
      auto hdr = ParseHeader(e, fallback_cwd);
      if (!hdr) {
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

    std::string id{e.GetString("id").value_or("")};
    if (id.empty()) {
      continue;
    }
    std::string parent_id{e.GetString("parent_id").value_or("")};
    ResolveSkippedParent(parent_id, skipped_parent_remap);

    const std::string ts{e.GetString("timestamp").value_or("")};
    const std::int64_t ms =
        ParseIsoTimestampMs(ts).value_or(snap.summary.updated_ms);
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);

    auto decoded = DecodeEntry(e, ms);
    if (!decoded) {
      ++snap.unsupported_record_count;
      skipped_parent_remap.emplace(std::move(id), std::move(parent_id));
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
    ApplyActiveCursorUpdate(snap.summary.active_record_id, id, *decoded);
    snap.records.push_back({
        .id = std::move(id),
        .parent_id = std::move(parent_id),
        .seq = next_seq++,
        .timestamp = ts,
        .created_at_ms = ms,
        .turn_id = ExtractOptionalTurnId(e),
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
  return snap;
}

}  // namespace codec_detail

std::string EncodeSessionHeaderLine(const SessionHeader& header) {
  SessionHeader out = header;
  out.version = kCurrentSessionVersion;
  out.timestamp = codec_detail::ResolveTimestamp(out.timestamp);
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
                                   const ConversationRecord& record,
                                   std::string_view turn_id) {
  pike::json::Writer writer;
  WriteSessionEntryJson(writer, id, parent_id, timestamp, record, turn_id);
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
  std::array<char, codec_detail::kHeaderReadChunkBytes> chunk{};
  std::size_t scanned = 0;
  auto try_line =
      [&](std::string_view trimmed) -> std::optional<Result<SessionHeader>> {
    if (trimmed.empty() || !trimmed.starts_with('{')) {
      return std::nullopt;
    }
    if (auto doc = pike::json::ParseDoc(trimmed);
        doc && doc->Root().IsObject()) {
      if (auto hdr = codec_detail::ParseHeader(doc->Root())) {
        return std::move(*hdr);
      }
      return Fail(ErrorCode::kParseError,
                  "Session file '" + path +
                      "' does not begin with a valid v4 session header");
    }
    return std::nullopt;
  };
  while (scanned < codec_detail::kMaxHeaderScanBytes) {
    const ssize_t n = ::read(
        fd.Get(), chunk.data(),
        std::min(chunk.size(), codec_detail::kMaxHeaderScanBytes - scanned));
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
      if (auto res = try_line(codec_detail::TrimLine(line_buf))) {
        return std::move(*res);
      }
      line_buf.clear();
      piece.remove_prefix(nl + 1);
    }
  }
  if (auto res = try_line(codec_detail::TrimLine(line_buf))) {
    return std::move(*res);
  }
  return Fail(ErrorCode::kParseError,
              "No valid v4 session header found in '" + path + "'");
}

Result<SessionSnapshot> ParseJsonlContent(std::string_view content,
                                          std::string_view file_path,
                                          std::string_view fallback_cwd) {
  std::size_t pos = 0;
  auto next_line = [&]() -> Result<std::optional<std::string_view>> {
    if (pos >= content.size()) {
      return std::optional<std::string_view>{};
    }
    const std::size_t nl = content.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? content.substr(pos)
                                      : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1;
    return std::optional<std::string_view>{line};
  };
  return codec_detail::ParseJsonlLines(next_line, file_path, fallback_cwd);
}

Result<std::vector<HistoryEntry>> HydrateDeferredEntriesFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd,
    const DeferredPrefixIndex& index, std::int64_t fallback_ts_ms,
    std::span<const HistoryEntry> existing_entries) {
  const std::string resolved = NormalizePath(input_path, fallback_cwd);
  pike::UniqueFd fd{::open(resolved.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    const int err = errno;
    return Fail(err == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                "Failed to open session file '" + resolved +
                    "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }

  std::unordered_map<std::string_view, const HistoryEntry*> existing_by_id;
  existing_by_id.reserve(existing_entries.size());
  for (const HistoryEntry& e : existing_entries) {
    existing_by_id.emplace(e.id, &e);
  }

  std::unordered_set<std::string_view> indexed_ids;
  indexed_ids.reserve(index.entries.size());
  std::vector<HistoryEntry> out;
  out.reserve(index.entries.size() + existing_entries.size());
  std::string line_buf;

  for (const DeferredLineRef& ref : index.entries) {
    indexed_ids.insert(ref.id);
    if (const auto it = existing_by_id.find(ref.id);
        it != existing_by_id.end() && it->second->record) {
      out.push_back({
          .id = ref.id,
          .parent_id = ref.parent_id,
          .timestamp = it->second->timestamp,
          .turn_id = it->second->turn_id,
          .record = it->second->record,
      });
      continue;
    }
    PIKE_TRY(codec_detail::PreadExactLine(fd.Get(), ref.offset, ref.length,
                                          line_buf, resolved));
    if (line_buf.size() != ref.length) {
      return Fail(ErrorCode::kIoError,
                  "Session file truncated before deferred offset");
    }
    const std::string_view line = codec_detail::TrimLine(line_buf);
    auto doc = pike::json::ParseDoc(line);
    if (!doc || !doc->Root().IsObject()) {
      return Fail(ErrorCode::kIoError,
                  "Deferred JSONL line no longer matches stored offset");
    }
    const pike::json::View e = doc->Root();
    if (e.GetString("id").value_or("") != ref.id) {
      return Fail(ErrorCode::kIoError,
                  "Deferred JSONL entry id mismatch at stored offset");
    }
    const std::string ts{e.GetString("timestamp").value_or("")};
    const std::int64_t ms = ParseIsoTimestampMs(ts).value_or(fallback_ts_ms);
    auto decoded = codec_detail::DecodeEntry(e, ms);
    if (!decoded) {
      return Fail(ErrorCode::kIoError, "Failed to decode deferred JSONL entry");
    }
    out.push_back({
        .id = ref.id,
        .parent_id = ref.parent_id,
        .timestamp = ts,
        .turn_id = codec_detail::ExtractOptionalTurnId(e),
        .record =
            std::make_shared<const ConversationRecord>(std::move(*decoded)),
    });
  }

  for (const HistoryEntry& e : existing_entries) {
    if (!indexed_ids.contains(e.id)) {
      out.push_back(e);
    }
  }
  return out;
}

Result<SessionSnapshot> ParseSnapshotFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd,
    bool lazy_pre_compaction) {
  const std::string resolved = NormalizePath(input_path, fallback_cwd);
  pike::UniqueFd fd{::open(resolved.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    const int err = errno;
    return Fail(err == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                "Failed to open session file '" + resolved +
                    "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  struct stat st{};
  const bool have_stat = (::fstat(fd.Get(), &st) == 0);
  const std::size_t file_size =
      (have_stat && S_ISREG(st.st_mode) && st.st_size > 0)
          ? static_cast<std::size_t>(st.st_size)
          : 0U;
  const std::size_t reserve_hint =
      file_size > 0 ? std::min<std::size_t>(file_size / 2048U, 16384U) : 0U;

  if (lazy_pre_compaction && have_stat && S_ISREG(st.st_mode) &&
      file_size >= codec_detail::kMinLazyPreCompactionBytes) {
    PIKE_ASSIGN_OR_RETURN(std::optional<SessionSnapshot> lazy_snap,
                          codec_detail::TryParseLazyPreCompactionFromFd(
                              fd.Get(), resolved, fallback_cwd, reserve_hint));
    if (lazy_snap.has_value()) {
      codec_detail::ApplyStatMtimeFallback(*lazy_snap, have_stat, st);
      return std::move(*lazy_snap);
    }
    if (::lseek(fd.Get(), 0, SEEK_SET) < 0) {
      return Fail(ErrorCode::kIoError, "Failed to rewind session file '" +
                                           resolved +
                                           "': " + std::strerror(errno));
    }
  }

  std::vector<char> chunk(codec_detail::kStreamReadChunkBytes);
  std::string line_buf;
  std::string_view pending;
  bool eof = false;
  bool final_line_emitted = false;
  auto next_line = [&]() -> Result<std::optional<std::string_view>> {
    if (!pending.empty()) {
      if (const void* nl_ptr =
              std::memchr(pending.data(), '\n', pending.size());
          nl_ptr != nullptr) {
        const auto nl = static_cast<std::size_t>(
            static_cast<const char*>(nl_ptr) - pending.data());
        const std::string_view line = pending.substr(0, nl);
        pending.remove_prefix(nl + 1);
        return std::optional<std::string_view>{line};
      }
    }
    line_buf.clear();
    while (true) {
      if (!pending.empty()) {
        if (const void* nl_ptr =
                std::memchr(pending.data(), '\n', pending.size());
            nl_ptr != nullptr) {
          const auto nl = static_cast<std::size_t>(
              static_cast<const char*>(nl_ptr) - pending.data());
          if (line_buf.empty()) {
            const std::string_view line = pending.substr(0, nl);
            pending.remove_prefix(nl + 1);
            return std::optional<std::string_view>{line};
          }
          line_buf.append(pending.substr(0, nl));
          pending.remove_prefix(nl + 1);
          return std::optional<std::string_view>{line_buf};
        }
        line_buf.append(pending);
        pending = {};
      }
      if (eof) {
        if (line_buf.empty() || final_line_emitted) {
          return std::optional<std::string_view>{};
        }
        final_line_emitted = true;
        return std::optional<std::string_view>{line_buf};
      }
      const ssize_t n = ::read(fd.Get(), chunk.data(), chunk.size());
      if (n < 0) {
        if (errno == EINTR) continue;
        return Fail(ErrorCode::kIoError, "Failed to read session file '" +
                                             resolved +
                                             "': " + std::strerror(errno));
      }
      if (n == 0) {
        eof = true;
        continue;
      }
      pending = std::string_view{chunk.data(), static_cast<std::size_t>(n)};
    }
  };
  PIKE_ASSIGN_OR_RETURN(SessionSnapshot snap,
                        codec_detail::ParseJsonlLines(
                            next_line, resolved, fallback_cwd, reserve_hint));
  codec_detail::ApplyStatMtimeFallback(snap, have_stat, st);
  return snap;
}

Result<SessionSummary> ReadSessionSummaryFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd) {
  const std::string resolved = NormalizePath(input_path, fallback_cwd);
  pike::UniqueFd fd{::open(resolved.c_str(), O_RDONLY | O_CLOEXEC)};
  if (!fd) {
    const int err = errno;
    return Fail(err == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                "Failed to open session file '" + resolved +
                    "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  struct stat st{};
  const bool have_stat = (::fstat(fd.Get(), &st) == 0);

  codec_detail::SummaryScanState scan{.resolved = resolved,
                                      .fallback_cwd = fallback_cwd};
  std::vector<char> chunk(codec_detail::kStreamReadChunkBytes);
  std::string line_buf;
  std::string_view pending;
  bool eof = false;

  while (true) {
    if (!pending.empty()) {
      if (const void* nl_ptr =
              std::memchr(pending.data(), '\n', pending.size());
          nl_ptr != nullptr) {
        const auto nl = static_cast<std::size_t>(
            static_cast<const char*>(nl_ptr) - pending.data());
        if (line_buf.empty()) {
          PIKE_TRY(
              codec_detail::ProcessSummaryLine(scan, pending.substr(0, nl)));
        } else {
          line_buf.append(pending.substr(0, nl));
          PIKE_TRY(codec_detail::ProcessSummaryLine(scan, line_buf));
          line_buf.clear();
        }
        pending.remove_prefix(nl + 1);
        continue;
      }
      line_buf.append(pending);
      pending = {};
    }
    if (eof) {
      if (!line_buf.empty()) {
        PIKE_TRY(codec_detail::ProcessSummaryLine(scan, line_buf));
      }
      break;
    }
    const ssize_t n = ::read(fd.Get(), chunk.data(), chunk.size());
    if (n < 0) {
      if (errno == EINTR) continue;
      return Fail(ErrorCode::kIoError, "Failed to read session file '" +
                                           resolved +
                                           "': " + std::strerror(errno));
    }
    if (n == 0) {
      eof = true;
      continue;
    }
    pending = std::string_view{chunk.data(), static_cast<std::size_t>(n)};
  }

  if (!scan.saw_header) {
    return Fail(ErrorCode::kParseError,
                "Session file '" + resolved + "' has no valid session header");
  }
  if (scan.summary.created_ms == 0 && have_stat) {
    const std::int64_t mtime_ms =
        static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000 +
        static_cast<std::int64_t>(st.st_mtim.tv_nsec) / 1'000'000;
    scan.summary.created_ms = mtime_ms;
    scan.summary.updated_ms = std::max(scan.summary.updated_ms, mtime_ms);
  }
  scan.summary.title = !scan.summary.name.empty() ? scan.summary.name
                                                  : scan.summary.first_message;
  return std::move(scan.summary);
}

Result<std::string> ExportSnapshotToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view default_cwd, std::string_view output_path,
    std::string_view source_session_path) {
  namespace fs = std::filesystem;
  const std::string base_cwd = default_cwd.empty() ? CurrentWorkingDirectory()
                                                   : NormalizePath(default_cwd);
  const std::string sid = header.id.empty() ? "session" : header.id;
  const std::string target_path =
      output_path.empty()
          ? (fs::path{base_cwd} / ("pike-session-" + sid + ".jsonl")).string()
          : NormalizePath(output_path, base_cwd);
  if (!source_session_path.empty() &&
      codec_detail::PathsAlias(target_path, source_session_path)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "export output path must not overwrite the active session file");
  }
  std::error_code ec;
  if (const fs::path parent = fs::path{target_path}.parent_path();
      !parent.empty()) {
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
    body += EncodeSessionEntryLine(
        rec.id, rec.parent_id, ts, rec.record,
        rec.turn_id ? std::string_view{*rec.turn_id} : std::string_view{});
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

std::string_view ConversationRecordKind(
    const ConversationRecord& record) noexcept {
  return kConversationRecordKinds[record.index()];
}

void WriteSessionEntryJson(pike::json::Writer& writer, std::string_view id,
                           std::string_view parent_id,
                           std::string_view timestamp,
                           const ConversationRecord& record,
                           std::string_view turn_id) {
  const std::string ts = detail::codec_detail::ResolveTimestamp(timestamp);
  writer.BeginObject();
  std::visit(
      [&](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        detail::codec_detail::WriteEntryEnvelope(writer, T::kKind, id,
                                                 parent_id, ts, turn_id);
        pike::json::ToJsonFields(writer, rec);
      },
      record);
  writer.EndObject();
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
                                   const ConversationRecord& record,
                                   std::string_view turn_id) {
  return detail::EncodeSessionEntryLine(id, parent_id, timestamp, record,
                                        turn_id);
}

}  // namespace pike::session
