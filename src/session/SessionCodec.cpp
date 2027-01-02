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
#include <initializer_list>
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

constexpr pike::json::DecodePolicy kSessionPolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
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
    for (const auto* key : {"input", "output", "cache_read", "cache_write",
                            "total", "list_total"}) {
      if (view.Contains(key) && !view.Find(key).IsNumber()) {
        return Fail(ErrorCode::kInvalidArgument, "invalid cost amount");
      }
    }
    if ((view.Contains("source") && !view.Find("source").IsString()) ||
        (view.Contains("total_from_provider") &&
         !view.Find("total_from_provider").IsBool())) {
      return Fail(ErrorCode::kInvalidArgument, "invalid cost source");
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

bool ValidBlockFields(View view,
                      std::initializer_list<std::string_view> required,
                      std::initializer_list<std::string_view> optional) {
  for (const auto key : required) {
    if (!view.Find(key).IsString()) return false;
  }
  for (const auto key : optional) {
    if (view.Contains(key) && !view.Find(key).IsString()) return false;
  }
  return true;
}

template <>
struct JsonValueCodec<pike::ai::ContentBlock> {
  static Status Decode(View view, pike::ai::ContentBlock& out) {
    if (!view.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "content block must be an object");
    }
    const std::string_view type = view.GetString("type").value_or("");
    if (type == "text") {
      if (!ValidBlockFields(view, {"text"}, {"signature"})) {
        return Fail(ErrorCode::kInvalidArgument, "invalid text block");
      }
      out = pike::ai::TextBlock{
          .text = std::string{view.GetString("text").value_or("")},
          .signature = std::string{view.GetString("signature").value_or("")},
      };
      return Ok();
    }
    if (type == "image") {
      if (!ValidBlockFields(view, {"data", "mime_type"}, {})) {
        return Fail(ErrorCode::kInvalidArgument, "invalid image block");
      }
      out = pike::ai::ImageBlock{
          .data = std::string{view.GetString("data").value_or("")},
          .mime_type = std::string{view.GetString("mime_type").value_or("")},
      };
      return Ok();
    }
    if (type == "document") {
      if (!ValidBlockFields(view, {"media_type", "data_base64"},
                            {"filename"})) {
        return Fail(ErrorCode::kInvalidArgument, "invalid document block");
      }
      pike::ai::DocumentBlock doc{
          .media_type = std::string{view.GetString("media_type").value_or("")},
          .data_base64 =
              std::string{view.GetString("data_base64").value_or("")},
          .filename = std::string{view.GetString("filename").value_or("")},
      };
      if (view.Contains("page_count") &&
          (!view.GetUint64("page_count") ||
           view.GetUint64("page_count").value_or(0) >
               std::numeric_limits<std::uint32_t>::max())) {
        return Fail(ErrorCode::kInvalidArgument, "invalid document page count");
      }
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
      if (!ValidBlockFields(view, {"text"}, {"signature"})) {
        return Fail(ErrorCode::kInvalidArgument, "invalid text block");
      }
      out = pike::ai::TextBlock{
          .text = std::string{view.GetString("text").value_or("")},
          .signature = std::string{view.GetString("signature").value_or("")},
      };
      return Ok();
    }
    if (type == "thinking") {
      if (!ValidBlockFields(view, {"thinking"}, {"signature"})) {
        return Fail(ErrorCode::kInvalidArgument, "invalid thinking block");
      }
      out = pike::ai::ThinkingBlock{
          .thinking = std::string{view.GetString("thinking").value_or("")},
          .signature = std::string{view.GetString("signature").value_or("")},
      };
      return Ok();
    }
    if (type == "tool_use") {
      if (!ValidBlockFields(view, {"id", "name"}, {"input_json", "item_id"})) {
        return Fail(ErrorCode::kInvalidArgument, "invalid tool_use block");
      }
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
    return std::make_tuple(Field("name", &T::name),
                           Field("text", &T::text, {.required = true}));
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
        Field("text", &T::text, {.required = true}),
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
        Field("usage", &T::usage),
        Field("stop_reason", &T::stop_reason, {.required = true}),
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
        Field("tool_call_id", &T::tool_call_id, {.required = true}),
        Field("tool_name", &T::tool_name, {.required = true}),
        Field("arguments_json", &T::arguments_json, {.omit_empty = true}),
        Field("success", &T::success), Field("effect", &T::effect),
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
        Field("command", &T::command, {.required = true}),
        Field("output", &T::output), Field("exit_code", &T::exit_code),
        Field("signal", &T::signal),
        Field("execution_stop", &T::execution_stop),
        Field("incomplete_output", &T::incomplete_output),
        Field("success", &T::success), Field("cancelled", &T::cancelled),
        Field("truncated", &T::truncated),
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
        Field("custom_type", &T::custom_type, {.required = true}),
        Field("text", &T::text, {.required = true}),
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
                           Field("model_id", &T::model_id, {.required = true}));
  }
};

template <>
struct JsonStruct<pike::session::ThinkingLevelChangeRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ThinkingLevelChangeRecord;
    return std::make_tuple(
        Field("thinking_level", &T::thinking_level, {.required = true}),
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
        Field("summary", &T::summary, {.required = true}),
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
    return std::make_tuple(
        Field("target_id", &T::target_id,
              {.required = true, .nullable = true, .emit_null = true}));
  }
};

template <>
struct JsonStruct<pike::session::CompactionBoundaryRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::CompactionBoundaryRecord;
    return std::make_tuple(
        Field("summary", &T::summary, {.required = true}),
        Field("compacted_record_count", &T::compacted_record_count),
        Field("first_kept_record_id", &T::first_kept_record_id),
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
    return std::make_tuple(
        Field("target_id", &T::target_id, {.required = true}),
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
    return std::make_tuple(Field("writes", &T::writes, {.required = true}));
  }
};

template <>
struct JsonStruct<pike::session::ContextHandoffMessage> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ContextHandoffMessage;
    return std::make_tuple(Field("role", &T::role, {.required = true}),
                           Field("text", &T::text, {.required = true}));
  }
};

template <>
struct JsonStruct<pike::session::ContextHandoffRecord> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ContextHandoffRecord;
    return std::make_tuple(
        Field("handoff_id", &T::handoff_id, {.omit_empty = true}),
        Field("context", &T::context, {.required = true}),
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
std::optional<ConversationRecord> DecodeWireRecord(
    pike::json::View e, std::int64_t fallback_ts_ms) {
  RecordT rec{};
  auto policy = kSessionPolicy;
  if constexpr (std::is_same_v<RecordT, ToolExecutionRecord>) {
    // Older tool results can omit the effect or use an unrecognized value.
    // Preserve the conservative unknown outcome without defaulting other
    // fields.
    if (const auto effect = e.GetString("effect");
        effect && !pike::ai::ParseToolEffect(*effect)) {
      policy.include_root_field = [](std::string_view key) {
        return key != "effect";
      };
    }
  }
  if (!pike::json::FromJson(e, rec, policy)) return std::nullopt;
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
  if (!pike::json::FromJson(e, hdr, kSessionPolicy) ||
      !IsValidSessionId(hdr.id) || hdr.version != kCurrentSessionVersion ||
      !ParseIsoTimestampMs(hdr.timestamp)) {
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

enum class LazyEntryKind : std::uint8_t {
  kOther = 0,
  kCompaction = 2,
  kModelChange = 3,
  kThinkingLevelChange = 4,
  kSessionInfo = 5,
  kLabel = 6,
  kSessionGenesis = 7,
  kRuntimeDelta = 8,
  kUser = 9,
  kAssistant = 10,
  kCodemodeStore = 11,
  kBranchHead = 12,
};

struct LazyLineEntry {
  std::uint64_t offset{0};
  std::uint32_t length{0};
  LazyEntryKind kind{LazyEntryKind::kOther};
  std::string id{};
  std::string parent_id{};
  std::string turn_id{};
};

struct LazyIndexScan {
  std::vector<LazyLineEntry> entries{};
  // First-kept record id of each Compaction Boundary, by entry index.
  std::unordered_map<std::size_t, std::string> first_kept_ids{};
  std::string active_leaf_id{};
};

[[nodiscard]] LazyEntryKind ClassifyEntryType(std::string_view type) noexcept {
  if (type == SessionGenesisRecord::kKind)
    return LazyEntryKind::kSessionGenesis;
  if (type == RuntimeContextDeltaRecord::kKind) {
    return LazyEntryKind::kRuntimeDelta;
  }
  if (type == UserPromptRecord::kKind) return LazyEntryKind::kUser;
  if (type == AssistantTurnRecord::kKind) return LazyEntryKind::kAssistant;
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
  if (type == ToolExecutionRecord::kKind || type == UserBashRecord::kKind ||
      type == CustomMessageRecord::kKind ||
      type == BranchSummaryRecord::kKind || type == UsageRecord::kKind ||
      type == ContextHandoffRecord::kKind) {
    return LazyEntryKind::kOther;
  }
  return LazyEntryKind::kOther;
}

// All projections validate every committed record. Lazy replay retains offsets
// instead of bodies, and listing retains only the summary and reference set.
struct HistoryScan {
  SessionSnapshot snapshot{};
  LazyIndexScan* index{};
  bool summary_only{false};
  std::unordered_set<std::string> ids{};
  std::size_t line_number{0};

  Status Consume(std::string_view raw, std::uint64_t offset,
                 std::string_view fallback_cwd) {
    auto& summary = snapshot.summary;
    ++line_number;
    const auto damaged = [&](std::string_view reason) {
      return Fail(ErrorCode::kParseError,
                  "Damaged session '" + summary.path + "' at line " +
                      std::to_string(line_number) + ": " + std::string{reason});
    };
    auto doc = pike::json::ParseDoc(TrimLine(raw));
    if (!doc || !doc->Root().IsObject()) return damaged("invalid JSON record");
    const auto entry = doc->Root();
    if (line_number == 1) {
      auto header = ParseHeader(entry, fallback_cwd);
      if (!header) return damaged("invalid or unsupported session header");
      snapshot.header = std::move(*header);
      summary.session_id = snapshot.header.id;
      summary.cwd = snapshot.header.cwd;
      summary.parent_session_path = snapshot.header.parent_session;
      summary.created_ms =
          ParseIsoTimestampMs(snapshot.header.timestamp).value_or(NowMs());
      summary.updated_ms = summary.created_ms;
      return Ok();
    }
    const std::string id{entry.GetString("id").value_or("")};
    if (id.empty() || ids.contains(id))
      return damaged("missing or duplicate entry ID");
    const auto parent = entry.Find("parent_id");
    const std::string parent_id{entry.GetString("parent_id").value_or("")};
    if (!parent.IsNull() && (parent_id.empty() || !ids.contains(parent_id))) {
      return damaged("invalid parent ID");
    }
    const std::string ts{entry.GetString("timestamp").value_or("")};
    const auto ms = ParseIsoTimestampMs(ts);
    if (!ms ||
        (entry.Contains("turn_id") && !entry.Find("turn_id").IsString())) {
      return damaged("invalid record metadata");
    }
    auto record = DecodeEntry(entry, *ms);
    if (!record) return damaged("invalid or unsupported record");
    if (const auto* head = std::get_if<BranchHeadRecord>(&*record);
        head && head->target_id && !ids.contains(*head->target_id)) {
      return damaged("invalid branch head");
    }
    if (const auto* label = std::get_if<LabelRecord>(&*record);
        label && !ids.contains(label->target_id)) {
      return damaged("invalid label target");
    }
    ids.insert(id);
    StoredRecord stored{
        .id = id,
        .parent_id = parent_id,
        .seq = static_cast<std::int64_t>(summary.record_count + 1),
        .timestamp = ts,
        .created_at_ms = *ms,
        .turn_id = ExtractOptionalTurnId(entry),
        .record = std::move(*record)};
    UpdateSummaryForRecord(summary, stored);
    if (index) {
      if (raw.size() > std::numeric_limits<std::uint32_t>::max()) {
        return damaged("record too large to index");
      }
      if (const auto* boundary =
              std::get_if<CompactionBoundaryRecord>(&stored.record)) {
        index->first_kept_ids.emplace(index->entries.size(),
                                      boundary->first_kept_record_id);
      }
      index->entries.push_back(
          {.offset = offset,
           .length = static_cast<std::uint32_t>(raw.size()),
           .kind = ClassifyEntryType(entry.GetString("type").value_or("")),
           .id = id,
           .parent_id = parent_id,
           .turn_id = std::string{entry.GetString("turn_id").value_or("")}});
    } else if (!summary_only) {
      snapshot.records.push_back(std::move(stored));
    }
    return Ok();
  }
};

Result<SessionSnapshot> ScanHistory(int fd, std::string_view resolved,
                                    std::string_view fallback_cwd,
                                    std::uint64_t size, LazyIndexScan* index,
                                    bool summary_only) {
  HistoryScan scan{.index = index, .summary_only = summary_only};
  scan.snapshot.summary.path = std::string{resolved};
  std::vector<char> chunk(kStreamReadChunkBytes);
  std::string partial;
  std::uint64_t offset = 0;
  std::uint64_t start = 0;
  while (offset < size) {
    const auto count = std::min<std::uint64_t>(chunk.size(), size - offset);
    const ssize_t n = ::read(fd, chunk.data(), count);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      return Fail(ErrorCode::kIoError,
                  "Failed to read session file '" + std::string{resolved} +
                      "' at line " + std::to_string(scan.line_number + 1));
    }
    std::string_view pending{chunk.data(), static_cast<std::size_t>(n)};
    offset += pending.size();
    while (!pending.empty()) {
      const auto nl = pending.find('\n');
      if (nl == std::string_view::npos) {
        partial.append(pending);
        break;
      }
      auto line = pending.substr(0, nl);
      if (!partial.empty()) {
        partial.append(line);
        line = partial;
      }
      PIKE_TRY(scan.Consume(line, start, fallback_cwd));
      partial.clear();
      pending.remove_prefix(nl + 1);
      start = offset - pending.size();
    }
  }
  if (scan.line_number == 0) {
    return Fail(ErrorCode::kParseError,
                "Damaged session '" + std::string{resolved} +
                    "' at line 1: missing complete session header");
  }
  if (!partial.empty()) {
    scan.snapshot.incomplete_tail_offset = start;
    scan.snapshot.tail_diagnostic = "Incomplete final record in '" +
                                    std::string{resolved} + "' at line " +
                                    std::to_string(scan.line_number + 1);
  }
  auto& summary = scan.snapshot.summary;
  summary.title = summary.name.empty() ? summary.first_message : summary.name;
  if (index) {
    index->active_leaf_id = summary.active_record_id;
  }
  return std::move(scan.snapshot);
}

struct LazySelectionPlan {
  std::vector<std::size_t> selected_indices{};
  std::vector<std::size_t> pre_window_context_indices{};
  std::vector<std::uint8_t> is_active_lineage{};
  std::vector<std::string> deferred_turn_ids{};
  std::string active_leaf_id{};
  std::uint64_t deferred_compaction_count{0};
  bool is_lazy{false};
};

void PopulateLazyCompactionPlan(const LazyIndexScan& scan,
                                const std::vector<std::size_t>& lineage,
                                std::size_t kept_start,
                                LazySelectionPlan& plan) {
  plan.is_lazy = true;
  std::unordered_set<std::string_view> seen_turns;
  std::vector<std::size_t> pre_window_positions;
  for (std::size_t i = 0; i < kept_start; ++i) {
    const LazyLineEntry& entry = scan.entries[lineage[i]];
    if (!entry.turn_id.empty() && seen_turns.insert(entry.turn_id).second) {
      plan.deferred_turn_ids.push_back(entry.turn_id);
    }
    const LazyEntryKind k = entry.kind;
    if (k == LazyEntryKind::kSessionGenesis ||
        k == LazyEntryKind::kRuntimeDelta ||
        k == LazyEntryKind::kCodemodeStore) {
      pre_window_positions.push_back(i);
    } else if (k == LazyEntryKind::kModelChange ||
               k == LazyEntryKind::kThinkingLevelChange ||
               k == LazyEntryKind::kAssistant) {
      plan.pre_window_context_indices.push_back(lineage[i]);
    } else if (k == LazyEntryKind::kCompaction) {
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

      const ActiveWindowSpan span = LocateActiveWindow(
          lineage.size(),
          [&](std::size_t i) {
            return std::string_view{scan.entries[lineage[i]].id};
          },
          [&](std::size_t i) -> std::optional<std::string_view> {
            const auto it = scan.first_kept_ids.find(lineage[i]);
            if (it == scan.first_kept_ids.end()) return std::nullopt;
            return it->second;
          });
      if (span.boundary && span.start >= kMinLazySkippedEntries) {
        PopulateLazyCompactionPlan(scan, lineage, span.start, plan);
        return plan;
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

Result<SessionSnapshot> LoadIndexedHistory(int fd, SessionSnapshot snap,
                                           LazyIndexScan scan) {
  const std::string& resolved = snap.summary.path;
  LazySelectionPlan plan = PlanLazySelection(scan);
  snap.records.reserve(plan.selected_indices.size());
  std::string line_buf;
  std::int64_t next_seq = 1;
  std::string prev_lineage_id;

  for (const std::size_t idx : plan.selected_indices) {
    const LazyLineEntry& meta = scan.entries[idx];
    PIKE_TRY(PreadExactLine(fd, meta.offset, meta.length, line_buf, resolved));
    const std::string_view line = TrimLine(line_buf);
    auto doc = pike::json::ParseDoc(line);
    if (!doc || !doc->Root().IsObject()) {
      return Fail(ErrorCode::kIoError, "Session changed during indexed read");
    }
    const pike::json::View e = doc->Root();
    const std::string ts{e.GetString("timestamp").value_or("")};
    const std::int64_t ms =
        ParseIsoTimestampMs(ts).value_or(snap.summary.updated_ms);
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);

    auto decoded = DecodeEntry(e, ms);
    if (!decoded) {
      return Fail(ErrorCode::kIoError, "Session changed during indexed read");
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
    snap.deferred_index.turn_ids = std::move(plan.deferred_turn_ids);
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

void UpdateSummaryForRecord(SessionSummary& summary,
                            const StoredRecord& stored) {
  ++summary.record_count;
  summary.updated_ms = std::max(summary.updated_ms, stored.created_at_ms);
  if (const auto* head = std::get_if<BranchHeadRecord>(&stored.record)) {
    summary.active_record_id = head->target_id.value_or("");
  } else {
    summary.active_record_id = stored.id;
  }
  if (IsCountedMessageRecord(stored.record)) ++summary.message_count;
  if (summary.first_message.empty()) {
    if (const auto* user = std::get_if<UserPromptRecord>(&stored.record)) {
      summary.first_message = SanitizeSessionName(user->text);
    }
  }
  if (const auto* info = std::get_if<SessionInfoRecord>(&stored.record)) {
    summary.name = SanitizeSessionName(info->name.value_or(""));
  }
  summary.title = summary.name.empty() ? summary.first_message : summary.name;
}

namespace {
struct SessionReader {
  UniqueFd fd{};
  std::uint64_t size{};
};

Result<SessionReader> OpenSessionReader(const std::string& path) {
  pike::UniqueFd fd{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)};
  if (!fd) {
    const int err = errno;
    return Fail(err == ENOENT ? ErrorCode::kNotFound : ErrorCode::kIoError,
                "Failed to open session file '" + path +
                    "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  struct stat st{};
  if (::fstat(fd.Get(), &st) != 0) {
    const int err = errno;
    return Fail(ErrorCode::kIoError, "Cannot stat session file '" + path +
                                         "': " + std::strerror(err))
        .WithSysOrHttpCode(err);
  }
  if (!S_ISREG(st.st_mode) || st.st_size < 0) {
    return Fail(ErrorCode::kIoError,
                "Not a regular session file '" + path + "'");
  }
  return SessionReader{.fd = std::move(fd),
                       .size = static_cast<std::uint64_t>(st.st_size)};
}
}  // namespace

Result<std::string> ReadSessionBytes(std::string_view path) {
  PIKE_ASSIGN_OR_RETURN(auto reader, OpenSessionReader(std::string{path}));
  std::string bytes;
  std::vector<char> chunk(codec_detail::kStreamReadChunkBytes);
  while (bytes.size() < reader.size) {
    const auto count =
        std::min<std::uint64_t>(chunk.size(), reader.size - bytes.size());
    const ssize_t n = ::read(reader.fd.Get(), chunk.data(), count);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0)
      return Fail(ErrorCode::kIoError,
                  "Cannot read session file '" + std::string{path} + "'");
    bytes.append(chunk.data(), static_cast<std::size_t>(n));
  }
  return bytes;
}

Result<SessionHeader> ReadSessionHeaderOnly(std::string_view file_path) {
  const std::string path{file_path};
  PIKE_ASSIGN_OR_RETURN(auto reader, OpenSessionReader(path));
  std::string line_buf;
  std::array<char, codec_detail::kHeaderReadChunkBytes> chunk{};
  std::size_t scanned = 0;
  while (scanned < codec_detail::kMaxHeaderScanBytes) {
    const ssize_t n = ::read(
        reader.fd.Get(), chunk.data(),
        std::min(chunk.size(), codec_detail::kMaxHeaderScanBytes - scanned));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) {
      const int err = errno;
      return Fail(ErrorCode::kIoError, "Failed to read session header '" +
                                           path + "': " + std::strerror(err))
          .WithSysOrHttpCode(err);
    }
    if (n == 0) break;
    const std::string_view input{chunk.data(), static_cast<std::size_t>(n)};
    const auto nl = input.find('\n');
    line_buf.append(input.substr(0, nl));
    scanned += input.size();
    if (nl == std::string_view::npos) continue;
    auto doc = pike::json::ParseDoc(codec_detail::TrimLine(line_buf));
    if (doc) {
      if (auto hdr = codec_detail::ParseHeader(doc->Root()))
        return std::move(*hdr);
    }
    break;
  }
  return Fail(ErrorCode::kParseError,
              "Damaged session '" + path +
                  "' at line 1: invalid or incomplete session header");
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

namespace {
enum class HistoryProjection { kFull, kDeferred, kSummary };

Result<SessionSnapshot> ReadHistory(std::string_view input_path,
                                    std::string_view fallback_cwd,
                                    HistoryProjection projection) {
  const std::string resolved = NormalizePath(input_path, fallback_cwd);
  PIKE_ASSIGN_OR_RETURN(auto reader, OpenSessionReader(resolved));
  const auto size = reader.size;
  const auto& fd = reader.fd;
  codec_detail::LazyIndexScan index;
  const bool lazy = projection == HistoryProjection::kDeferred &&
                    size >= codec_detail::kMinLazyPreCompactionBytes;
  PIKE_ASSIGN_OR_RETURN(
      auto snap,
      codec_detail::ScanHistory(fd.Get(), resolved, fallback_cwd, size,
                                lazy ? &index : nullptr,
                                projection == HistoryProjection::kSummary));
  if (lazy)
    return codec_detail::LoadIndexedHistory(fd.Get(), std::move(snap),
                                            std::move(index));
  return snap;
}
}  // namespace

Result<SessionSnapshot> ParseSnapshotFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd,
    bool lazy_pre_compaction) {
  return ReadHistory(input_path, fallback_cwd,
                     lazy_pre_compaction ? HistoryProjection::kDeferred
                                         : HistoryProjection::kFull);
}

Result<SessionSummary> ReadSessionSummaryFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd,
    SessionDiagnostics* diagnostics) {
  PIKE_ASSIGN_OR_RETURN(auto snap, ReadHistory(input_path, fallback_cwd,
                                               HistoryProjection::kSummary));
  if (diagnostics && !snap.tail_diagnostic.empty()) {
    diagnostics->push_back(std::move(snap.tail_diagnostic));
  }
  return std::move(snap.summary);
}

std::string SessionExportPath(std::string_view cwd, std::string_view output,
                              std::string_view id) {
  if (!output.empty()) return NormalizePath(output, cwd);
  const std::string sid = id.empty() ? "session" : std::string{id};
  return (std::filesystem::path{cwd} / ("pike-session-" + sid + ".jsonl"))
      .string();
}

Result<std::string> ExportSnapshotToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view default_cwd, std::string_view output_path,
    std::string_view source_session_path) {
  namespace fs = std::filesystem;
  const std::string base_cwd = default_cwd.empty() ? CurrentWorkingDirectory()
                                                   : NormalizePath(default_cwd);
  const auto target_path = SessionExportPath(base_cwd, output_path, header.id);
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
