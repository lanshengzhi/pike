#include "SessionInternal.hpp"

#include "pike/support/FileUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/StringUtils.hpp"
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
#include <cstring>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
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

namespace pike::session::detail::codec_detail {

constexpr std::size_t kMaxHeaderScanBytes = std::size_t{1024} * 1024U;
constexpr std::size_t kHeaderReadChunkBytes = 4096U;
constexpr std::size_t kJsonlReadChunkBytes = std::size_t{64} * 1024U;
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

std::uint64_t NextEntropy64() noexcept {
  static std::atomic<std::uint64_t> counter{0};
  const std::uint64_t seq =
      counter.fetch_add(1, std::memory_order_relaxed) * 0x9e3779b97f4a7c15ULL;
  std::uint64_t value = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  value ^= static_cast<std::uint64_t>(::getpid()) << 32U;
  return Mix64(value ^ seq);
}

std::optional<std::int64_t> TryViewInt64(pike::json::View view) noexcept {
  if (!view) {
    return std::nullopt;
  }
  if (view.IsInt()) {
    return view.AsInt64();
  }
  if (view.IsUint()) {
    const auto u = view.AsUint64();
    if (u && *u <= static_cast<std::uint64_t>(
                       std::numeric_limits<std::int64_t>::max())) {
      return static_cast<std::int64_t>(*u);
    }
    return std::nullopt;
  }
  if (view.IsNumber()) {
    constexpr double kBound = 9223372036854775808.0;
    if (const auto d = view.AsDouble();
        d && std::isfinite(*d) && *d >= -kBound && *d < kBound) {
      return static_cast<std::int64_t>(*d);
    }
  }
  return std::nullopt;
}

std::int64_t ViewInt64(pike::json::View view,
                       std::int64_t fallback = 0) noexcept {
  return TryViewInt64(view).value_or(fallback);
}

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

}  // namespace pike::session::detail::codec_detail

// Non-intrusive JsonCodec descriptors directly on authoritative session types.
namespace pike::json {

template <>
struct JsonValueCodec<pike::ai::TokenUsage> {
  static Status Decode(View view, pike::ai::TokenUsage& out) {
    using pike::session::detail::codec_detail::TryViewInt64;
    using pike::session::detail::codec_detail::ViewInt64;
    if (!view.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument, "usage must be an object");
    }
    out = {
        .input = ViewInt64(view.Find("input")),
        .output = ViewInt64(view.Find("output")),
        .cache_read = ViewInt64(view.Find("cacheRead")),
        .cache_write = ViewInt64(view.Find("cacheWrite")),
        .cache_write_1h = TryViewInt64(view.Find("cacheWrite1h")),
        .reasoning = TryViewInt64(view.Find("reasoning")),
        .total_tokens = ViewInt64(view.Find("totalTokens")),
    };
    if (const View cost = view.Find("cost"); cost.IsObject()) {
      auto finite = [&cost](std::string_view k) -> double {
        const double v = cost.GetDouble(k).value_or(0.0);
        return std::isfinite(v) ? v : 0.0;
      };
      out.cost = {
          .input = finite("input"),
          .output = finite("output"),
          .cache_read = finite("cacheRead"),
          .cache_write = finite("cacheWrite"),
          .total = finite("total"),
          .total_from_provider =
              cost.GetBool("totalFromProvider").value_or(false),
      };
      if (const auto lt = cost.GetDouble("listTotal");
          lt && std::isfinite(*lt) && *lt >= 0.0) {
        out.cost->list_total = lt;
      }
    }
    return Ok();
  }
  static void Encode(Writer& writer, const pike::ai::TokenUsage& val) {
    pike::session::WriteTokenUsageJson(writer, val, false);
  }
};

template <>
struct JsonStruct<pike::session::SessionHeader> {
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen JSONL camelCase format.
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
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen JSONL camelCase format.
  static constexpr auto Fields() noexcept {
    using T = pike::session::ModelChangeRecord;
    return std::make_tuple(Field("provider", &T::provider),
                           Field("modelId", &T::model_id));
  }
};

template <>
struct JsonStruct<pike::session::ThinkingLevelChangeRecord> {
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen JSONL camelCase format.
  static constexpr auto Fields() noexcept {
    return std::make_tuple(
        Field("thinkingLevel",
              &pike::session::ThinkingLevelChangeRecord::thinking_level));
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
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen JSONL camelCase format.
  static constexpr auto Fields() noexcept {
    using T = pike::session::BranchSummaryRecord;
    return std::make_tuple(Field("fromId", &T::source_record_id),
                           Field("summary", &T::summary),
                           Field("usage", &T::usage));
  }
};

template <>
struct JsonStruct<pike::session::CompactionBoundaryRecord> {
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen JSONL camelCase format.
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
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen JSONL camelCase format.
  static constexpr auto Fields() noexcept {
    using T = pike::session::LabelRecord;
    return std::make_tuple(Field("targetId", &T::target_id),
                           Field("label", &T::label, {.omit_empty = true}));
  }
};

template <>
struct JsonStruct<pike::session::SessionInfoRecord> {
  static constexpr auto Fields() noexcept {
    return std::make_tuple(
        Field("name", &pike::session::SessionInfoRecord::name));
  }
};

template <>
struct JsonStruct<pike::session::UserBashRecord> {
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen JSONL camelCase format.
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
  writer.RawField(key, (!raw.empty() && pike::json::ParseDoc(raw).has_value())
                           ? raw
                           : "{}");
}

std::string UnwrapViewStringOrRaw(pike::json::View view) {
  if (const auto s = view.AsString()) {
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
        doc && doc->Root().IsObject()) {
      for (auto it = doc->Root().ObjectIter(); it.Next();) {
        if (it.Key() != kPikeDetailsKey) {
          writer.RawField(it.Key(), it.Value().AsRawJson());
        }
      }
    } else if (doc) {
      writer.RawField(kRawDetailsKey, details_json);
    } else {
      writer.Field(kRawDetailsKey, details_json);
    }
  }
  pike::json::ToJsonField(writer, kPikeDetailsKey, meta);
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
  const pike::json::View pike_probe = details_view.Find(kPikeDetailsKey);
  if (!pike_probe) {
    if (details_view.Size() == 1) {
      if (const pike::json::View raw_v = details_view.Find(kRawDetailsKey)) {
        out_details_json = UnwrapViewStringOrRaw(raw_v);
        return meta;
      }
    }
    if (details_view.Size() > 0) {
      out_details_json = details_view.AsRawJson();
    }
    return meta;
  }
  pike::json::View pike_view{};
  pike::json::View raw_details_view{};
  std::size_t remaining_count = 0;
  pike::json::Writer rem_writer;
  rem_writer.BeginObject();
  for (auto it = details_view.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    if (key == kPikeDetailsKey) {
      pike_view = it.Value();
      continue;
    }
    if (key == kRawDetailsKey) {
      raw_details_view = it.Value();
    }
    ++remaining_count;
    rem_writer.RawField(key, it.Value().AsRawJson());
  }
  rem_writer.EndObject();
  if (pike_view) {
    MetaWire parsed{};
    if (pike::json::FromJson(pike_view, parsed, kMetaDecodePolicy)
            .has_value()) {
      meta = std::move(parsed);
    }
  }
  if (remaining_count == 1 && raw_details_view) {
    out_details_json = UnwrapViewStringOrRaw(raw_details_view);
  } else if (remaining_count > 0) {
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
    const std::string_view name =
        item.IsObject() ? item.GetString("name").value_or("") : "";
    if (name.empty()) {
      continue;
    }
    std::string params_json;
    if (const pike::json::View p = item.Find("parameters"); p && !p.IsNull()) {
      params_json = p.AsRawJson();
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
  if (const auto s = content.AsString()) {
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

void WriteTextOrThinkingBlock(pike::json::Writer& w, std::string_view type,
                              std::string_view val_key, std::string_view val,
                              std::string_view sig_key, std::string_view sig) {
  w.BeginObject();
  w.Field("type", type);
  w.Field(val_key, val);
  if (!sig.empty()) {
    w.Field(sig_key, sig);
  }
  w.EndObject();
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

void WriteAssistantObject(pike::json::Writer& writer,
                          const AssistantTurnRecord& rec,
                          std::int64_t fallback_ts_ms) {
  writer.BeginObject();
  writer.Field("role", "assistant");
  writer.BeginArray("content");
  if (!rec.blocks.empty()) {
    for (const pike::ai::AssistantBlock& blk : rec.blocks) {
      std::visit(
          pike::Overloaded{
              [&](const pike::ai::TextBlock& item) {
                WriteTextOrThinkingBlock(writer, "text", "text", item.text,
                                         "textSignature", item.signature);
              },
              [&](const pike::ai::ThinkingBlock& item) {
                WriteTextOrThinkingBlock(writer, "thinking", "thinking",
                                         item.thinking, "thinkingSignature",
                                         item.signature);
              },
              [&](const pike::ai::ToolUseBlock& item) {
                const ToolCallRecord* meta = nullptr;
                for (const ToolCallRecord& tc : rec.tool_calls) {
                  if (tc.id == item.id) {
                    meta = &tc;
                    break;
                  }
                }
                WriteToolCallBlockJson(
                    writer, item.id, item.name, item.input_json,
                    meta ? std::string_view{meta->thought_signature} : "",
                    meta ? std::string_view{meta->tool_namespace} : "");
              },
          },
          blk);
    }
  } else {
    if (!rec.reasoning.empty() || !rec.reasoning_signature.empty()) {
      WriteTextOrThinkingBlock(writer, "thinking", "thinking", rec.reasoning,
                               "thinkingSignature", rec.reasoning_signature);
    }
    if (!rec.text.empty() || !rec.text_signature.empty()) {
      WriteTextOrThinkingBlock(writer, "text", "text", rec.text,
                               "textSignature", rec.text_signature);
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
  writer.Field("stopReason", rec.stop_reason == "tool_calls"
                                 ? "toolUse"
                                 : (rec.stop_reason.empty()
                                        ? "stop"
                                        : std::string_view{rec.stop_reason}));
  if (!rec.error_message.empty()) {
    writer.Field("errorMessage", rec.error_message);
  }
  writer.Field("timestamp",
               rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  writer.EndObject();
}

void WriteCustomMessageFields(pike::json::Writer& writer,
                              const CustomMessageRecord& rec,
                              std::int64_t fallback_ts_ms, bool include_role) {
  if (include_role) {
    writer.Field("role", "custom");
  }
  writer.Field("customType", rec.custom_type);
  if (!rec.content_blocks.empty()) {
    writer.Key("content");
    WriteContentBlocksJson(writer, rec.content_blocks, true);
  } else {
    writer.Field("content", rec.text);
  }
  writer.Field("display", rec.display);
  if (!rec.details_json.empty()) {
    writer.RawField("details", rec.details_json);
  }
  if (include_role) {
    writer.Field("timestamp",
                 rec.timestamp_ms != 0 ? rec.timestamp_ms : fallback_ts_ms);
  }
}

void WriteCustomMessageObject(pike::json::Writer& writer,
                              const CustomMessageRecord& rec,
                              std::int64_t fallback_ts_ms, bool include_role) {
  writer.BeginObject();
  WriteCustomMessageFields(writer, rec, fallback_ts_ms, include_role);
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

bool IsContextMessageRecord(const ConversationRecord& record) noexcept {
  return IsMessageBearingRecord(record) ||
         std::holds_alternative<CustomMessageRecord>(record) ||
         std::holds_alternative<BranchSummaryRecord>(record) ||
         std::holds_alternative<CompactionBoundaryRecord>(record);
}

bool WriteMessageObject(pike::json::Writer& writer,
                        const ConversationRecord& record,
                        std::int64_t fallback_ts_ms) {
  auto ts_for = [fallback_ts_ms](std::int64_t ts) {
    return ts != 0 ? ts : fallback_ts_ms;
  };
  return std::visit(
      pike::Overloaded{
          [&](const SessionGenesisRecord& rec) {
            WriteGenesisObject(writer, rec, fallback_ts_ms);
            return true;
          },
          [&](const RuntimeContextDeltaRecord& rec) {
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
                  doc && doc->Root().IsObject() && doc->Root().Size() > 0) {
                writer.RawField("details", doc->Root().AsRawJson());
              }
            }
            writer.Field("timestamp", ts_for(rec.timestamp_ms));
            writer.EndObject();
            return true;
          },
          [&](const UserPromptRecord& rec) {
            writer.BeginObject();
            writer.Field("role", "user");
            if (!rec.content_blocks.empty()) {
              writer.Key("content");
              WriteContentBlocksJson(writer, rec.content_blocks, true);
            } else {
              writer.Field("content", rec.text);
            }
            writer.Field("timestamp", ts_for(rec.timestamp_ms));
            writer.EndObject();
            return true;
          },
          [&](const AssistantTurnRecord& rec) {
            WriteAssistantObject(writer, rec, fallback_ts_ms);
            return true;
          },
          [&](const ToolExecutionRecord& rec) {
            const PikeToolResultMetaWire meta{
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
              WriteTextOrThinkingBlock(writer, "text", "text", rec.content, "",
                                       "");
              writer.EndArray();
            }
            WriteDetailsField(writer, "details", rec.details_json, meta);
            writer.Field("isError", !rec.success);
            writer.Field("timestamp", ts_for(rec.timestamp_ms));
            writer.EndObject();
            return true;
          },
          [&](const UserBashRecord& rec) {
            writer.BeginObject();
            writer.Field("role", "bashExecution");
            pike::json::ToJsonFields(writer, rec);
            if (rec.exclude_from_context) {
              writer.Field("excludeFromContext", true);
            }
            writer.Field("timestamp", ts_for(rec.timestamp_ms));
            writer.EndObject();
            return true;
          },
          [&](const CustomMessageRecord& rec) {
            WriteCustomMessageObject(writer, rec, fallback_ts_ms, true);
            return true;
          },
          [&](const BranchSummaryRecord& rec) {
            writer.BeginObject();
            writer.Field("role", "branchSummary");
            writer.Field("summary", rec.summary);
            writer.Field("fromId", rec.source_record_id);
            writer.Field("timestamp", fallback_ts_ms);
            writer.EndObject();
            return true;
          },
          [&](const CompactionBoundaryRecord& rec) {
            writer.BeginObject();
            writer.Field("role", "compactionSummary");
            writer.Field("summary", rec.summary);
            writer.Field("tokensBefore", rec.tokens_before);
            writer.Field("timestamp", fallback_ts_ms);
            writer.EndObject();
            return true;
          },
          [](const ModelChangeRecord&) { return false; },
          [](const ThinkingLevelChangeRecord&) { return false; },
          [](const UsageRecord&) { return false; },
          [](const LabelRecord&) { return false; },
          [](const SessionInfoRecord&) { return false; },
      },
      record);
}

std::string ExtractSystemSectionsText(pike::json::View msg) {
  std::string text;
  if (const pike::json::View content = msg.Find("content");
      content && !content.IsNull()) {
    if (const auto s = content.AsString()) {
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
  std::map<std::string_view, pike::json::View> sorted;
  for (auto it = sections.ObjectIter(); it.Next();) {
    sorted.insert_or_assign(it.Key(), it.Value());
  }
  for (const auto& [_, val] : sorted) {
    if (const auto piece = val.AsString(); piece && !piece->empty()) {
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
      .timestamp_ms = ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
  };
}

AssistantTurnRecord DecodeAssistantMessage(pike::json::View msg,
                                           std::int64_t fallback_ts_ms) {
  std::optional<pike::ai::TokenUsage> usage;
  if (pike::ai::TokenUsage u{};
      msg.Find("usage") &&
      pike::json::FromJson(msg.Find("usage"), u).has_value()) {
    usage = std::move(u);
  }
  const std::string_view raw_stop =
      msg.GetString("stopReason").value_or("stop");
  AssistantTurnRecord rec{
      .provider = std::string{msg.GetString("provider").value_or("")},
      .model = std::string{msg.GetString("model").value_or("")},
      .thinking_level =
          std::string{msg.GetString("thinkingLevel").value_or("")},
      .usage = std::move(usage),
      .stop_reason = raw_stop == "toolUse"
                         ? "tool_calls"
                         : (raw_stop.empty() ? "stop" : std::string{raw_stop}),
      .error_message = std::string{msg.GetString("errorMessage").value_or("")},
      .timestamp_ms = ViewInt64(msg.Find("timestamp"), fallback_ts_ms),
  };
  const pike::json::View content = msg.Find("content");
  if (!content || content.IsNull()) {
    return rec;
  }
  if (const auto s = content.AsString()) {
    rec.text = std::string{*s};
    return rec;
  }
  if (!content.IsArray()) {
    return rec;
  }
  std::vector<pike::ai::AssistantBlock> parsed_blocks;
  parsed_blocks.reserve(content.Size());
  int stage = 0;  // 0: thinking, 1: text, 2: toolCall
  bool is_canonical = true;
  bool has_signature = false;
  for (auto it = content.ArrayIter(); it.Next();) {
    const pike::json::View b = it.Value();
    if (!b.IsObject()) {
      continue;
    }
    const std::string_view type = b.GetString("type").value_or("");
    if (type == "text") {
      const std::string text{b.GetString("text").value_or("")};
      const std::string sig{b.GetString("textSignature").value_or("")};
      if (stage > 1 || (!rec.text.empty() || !rec.text_signature.empty()) ||
          text.empty() || !sig.empty()) {
        is_canonical = false;
      }
      stage = 1;
      has_signature |= !sig.empty();
      rec.text += text;
      if (!sig.empty() && rec.text_signature.empty()) {
        rec.text_signature = sig;
      }
      parsed_blocks.emplace_back(
          pike::ai::TextBlock{.text = text, .signature = sig});
    } else if (type == "thinking") {
      const std::string thinking{b.GetString("thinking").value_or("")};
      const std::string sig{b.GetString("thinkingSignature").value_or("")};
      if (stage > 0 ||
          (!rec.reasoning.empty() || !rec.reasoning_signature.empty()) ||
          thinking.empty() || !sig.empty()) {
        is_canonical = false;
      }
      has_signature |= !sig.empty();
      rec.reasoning += thinking;
      if (!sig.empty() && rec.reasoning_signature.empty()) {
        rec.reasoning_signature = sig;
      }
      parsed_blocks.emplace_back(
          pike::ai::ThinkingBlock{.thinking = thinking, .signature = sig});
    } else if (type == "toolCall" || type == "tool_use") {
      stage = 2;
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
      const std::string thought_sig{
          b.GetString("thoughtSignature").value_or("")};
      if (!thought_sig.empty()) {
        is_canonical = false;
      }
      rec.tool_calls.push_back({
          .id = tc_id,
          .name = tc_name,
          .arguments = args_json,
          .thought_signature = thought_sig,
          .tool_namespace = std::string{b.GetString("namespace").value_or("")},
      });
      parsed_blocks.emplace_back(pike::ai::ToolUseBlock{
          .id = tc_id, .name = tc_name, .input_json = std::move(args_json)});
    }
  }
  if (!is_canonical || has_signature) {
    rec.blocks = std::move(parsed_blocks);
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
    const pike::json::View removed_v = msg.Find("toolsRemoved");
    const bool has_removed = removed_v.IsArray() && removed_v.Size() > 0;
    const auto delta_kind = msg.GetString("deltaKind");
    if (!delta_kind && !has_removed && !saw_genesis) {
      saw_genesis = true;
      return ConversationRecord{DecodeSystemAsGenesis(msg, fallback_ts_ms)};
    }
    std::vector<std::string> removed_tools;
    if (has_removed) {
      for (auto it = removed_v.ArrayIter(); it.Next();) {
        const pike::json::View item = it.Value();
        if (const auto s = item.AsString(); s && !s->empty()) {
          removed_tools.emplace_back(*s);
        } else if (item.IsObject()) {
          if (const auto n = item.GetString("name"); n && !n->empty()) {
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
    UserBashRecord rec{};
    (void)pike::json::FromJson(msg, rec, kLenientPolicy);
    rec.exit_code =
        static_cast<std::int32_t>(ViewInt64(msg.Find("exitCode"), 0));
    rec.success = !rec.cancelled && rec.exit_code == 0;
    rec.exclude_from_context =
        msg.GetBool("excludeFromContext").value_or(false);
    rec.timestamp_ms = ViewInt64(msg.Find("timestamp"), fallback_ts_ms);
    return ConversationRecord{std::move(rec)};
  }
  return std::nullopt;
}

template <typename RecordT>
ConversationRecord DecodeWireRecord(pike::json::View e) {
  RecordT rec{};
  (void)pike::json::FromJson(e, rec, kLenientPolicy);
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
  if (type == CustomMessageRecord::kKind) {
    CustomMessageRecord rec{
        .custom_type = std::string{e.GetString("customType").value_or("")},
        .display = e.GetBool("display").value_or(false),
        .timestamp_ms = ViewInt64(e.Find("timestamp"), fallback_ts_ms),
    };
    DecodeContentBlocks(e.Find("content"), rec.text, rec.content_blocks);
    if (const pike::json::View details = e.Find("details");
        details && !details.IsNull()) {
      rec.details_json = details.AsRawJson();
    }
    return ConversationRecord{std::move(rec)};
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
    (void)pike::json::FromJson(e, rec, kLenientPolicy);
    if (rec.label && rec.label->empty()) {
      rec.label.reset();
    }
    return ConversationRecord{std::move(rec)};
  }
  if (type == CompactionBoundaryRecord::kKind) {
    CompactionBoundaryRecord rec{};
    (void)pike::json::FromJson(e, rec, kLenientPolicy);
    rec.tokens_before = ViewInt64(e.Find("tokensBefore"), 0);
    if (const pike::json::View sys = e.Find("systemMessage"); sys.IsObject()) {
      rec.system_checkpoint = DecodeSystemAsGenesis(sys, fallback_ts_ms);
    }
    const auto meta = DecodeDetailsWithPikeMeta<PikeCompactionMetaWire>(
        e.Find("details"), rec.details_json);
    rec.compacted_record_count = meta.compacted_record_count;
    rec.kept_record_count = meta.kept_record_count;
    return ConversationRecord{std::move(rec)};
  }
  if (type == BranchSummaryRecord::kKind) {
    BranchSummaryRecord rec{};
    (void)pike::json::FromJson(e, rec, kLenientPolicy);
    rec.source_branch_id = DecodeDetailsWithPikeMeta<PikeBranchSummaryMetaWire>(
                               e.Find("details"), rec.details_json)
                               .source_branch_id;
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
  (void)pike::json::FromJson(e, hdr, kLenientPolicy);
  if (hdr.id.empty()) {
    return std::nullopt;
  }
  hdr.version = static_cast<int>(std::clamp<std::int64_t>(
      ViewInt64(e.Find("version"), 1), 1, std::numeric_limits<int>::max()));
  return hdr;
}

std::string GenerateDeterministicV1Id(
    std::string_view session_id, std::uint64_t entry_index,
    std::unordered_set<std::string>& used_ids) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (const char ch : session_id) {
    hash = (hash ^ static_cast<unsigned char>(ch)) * 1099511628211ULL;
  }
  hash ^= entry_index;
  for (std::uint64_t attempt = 0; attempt < 1000; ++attempt) {
    std::array<char, 9> hex{};
    std::snprintf(hex.data(), hex.size(), "%08x",
                  static_cast<std::uint32_t>(Mix64(hash + attempt)));
    if (std::string candidate{hex.data()}; used_ids.insert(candidate).second) {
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

}  // namespace codec_detail

std::string EncodeSessionHeaderLine(const SessionHeader& header) {
  SessionHeader out = header;
  if (out.version <= 0) {
    out.version = kCurrentSessionVersion;
  }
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
                      "' does not begin with a valid session header");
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
              "No valid session header found in '" + path + "'");
}

namespace {

constexpr std::size_t kStreamReadChunkBytes = std::size_t{256} * 1024U;

[[nodiscard]] bool IsSupportedEntryType(std::string_view type) noexcept {
  return type == "session" || type == "message" ||
         type == CustomMessageRecord::kKind ||
         type == ModelChangeRecord::kKind ||
         type == ThinkingLevelChangeRecord::kKind ||
         type == UsageRecord::kKind ||
         type == CompactionBoundaryRecord::kKind ||
         type == BranchSummaryRecord::kKind ||
         type == SessionInfoRecord::kKind || type == LabelRecord::kKind;
}

// Extracts the value of the leading top-level `"type":"..."` field without
// parsing the entire JSON line. Returns empty view if not in canonical leading
// form or if escaped.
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
  if (line.substr(i).starts_with("\"type\"")) {
    i += 6;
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
  return {};
}

// Fast-path skip for large unsupported JSONL records (e.g. Pi `custom`
// extension payloads that can exceed 1 MB per line). Extracts `id`, `parentId`,
// and `timestamp` from either the trailing top-level fields or leading fields
// without running full DOM parse over the skipped payload.
struct FastUnsupportedMeta {
  std::string id{};
  std::string parent_id{};
  std::string timestamp{};
};

[[nodiscard]] std::optional<FastUnsupportedMeta> TryFastSkipUnsupportedLine(
    std::string_view line) {
  if (line.size() < 256 || !line.ends_with('}')) return std::nullopt;
  const std::string_view type = PeekLeadingJsonType(line);
  if (type.empty() || IsSupportedEntryType(type)) return std::nullopt;

  // Guard against a nested object being the final field (`...}}`).
  std::size_t end_before_brace = line.size() - 1;
  while (end_before_brace > 0 && (line[end_before_brace - 1] == ' ' ||
                                  line[end_before_brace - 1] == '\t')) {
    --end_before_brace;
  }
  if (end_before_brace == 0 || line[end_before_brace - 1] == '}') {
    return std::nullopt;
  }

  // Search the last 320 bytes for the outer trailing `,"id":"` key.
  const std::size_t tail_start = line.size() > 320 ? (line.size() - 320) : 0;
  const std::string_view tail = line.substr(tail_start);
  const std::size_t rel_id = tail.rfind(",\"id\":\"");
  if (rel_id == std::string_view::npos) return std::nullopt;

  // Build a tiny synthetic object `{ "id": ... }` from the trailing fields and
  // validate it with yyjson. Every value in the tail must be a simple scalar
  // (id/parentId/timestamp) — never nested objects/arrays.
  std::string synth;
  synth.reserve(tail.size() - rel_id);
  synth.push_back('{');
  synth.append(tail.substr(rel_id + 1));
  auto doc = pike::json::ParseDoc(synth);
  if (!doc || !doc->Root().IsObject()) return std::nullopt;
  const pike::json::View root = doc->Root();
  FastUnsupportedMeta out;
  bool saw_id = false;
  for (auto it = root.ObjectIter(); it.Next();) {
    const std::string_view k = it.Key();
    const pike::json::View v = it.Value();
    if (k == "id") {
      const auto s = v.AsString();
      if (!s || s->empty()) return std::nullopt;
      out.id = std::string{*s};
      saw_id = true;
    } else if (k == "parentId") {
      if (!v.IsNull()) {
        const auto s = v.AsString();
        if (!s) return std::nullopt;
        out.parent_id = std::string{*s};
      }
    } else if (k == "timestamp") {
      const auto s = v.AsString();
      if (!s) return std::nullopt;
      out.timestamp = std::string{*s};
    } else {
      return std::nullopt;
    }
  }
  if (!saw_id) return std::nullopt;
  return out;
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

bool TryApplyFastSkipUnsupported(
    std::string_view line, SessionSnapshot& snap,
    std::uint64_t& raw_entry_index, std::string& prev_v1_id,
    std::unordered_set<std::string>& used_ids,
    std::unordered_map<std::string, std::string>& skipped_parent_remap) {
  auto skipped = TryFastSkipUnsupportedLine(line);
  if (!skipped) return false;
  ++raw_entry_index;
  used_ids.insert(skipped->id);
  ResolveSkippedParent(skipped->parent_id, skipped_parent_remap);
  prev_v1_id = skipped->id;
  const std::int64_t ms =
      ParseIsoTimestampMs(skipped->timestamp).value_or(snap.summary.updated_ms);
  snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);
  ++snap.unsupported_record_count;
  skipped_parent_remap.emplace(std::move(skipped->id),
                               std::move(skipped->parent_id));
  return true;
}

struct SummaryScanState {
  SessionSummary summary{};
  SessionHeader header{};
  std::string resolved{};
  std::string_view fallback_cwd{};
  bool saw_header{false};
  bool saw_genesis{false};
};

[[nodiscard]] std::string_view ExtractQuotedFieldValue(
    std::string_view prefix, std::string_view key) noexcept {
  const std::size_t kp = prefix.find(key);
  if (kp == std::string_view::npos) return {};
  const std::size_t vs = kp + key.size();
  const std::size_t ve = prefix.find('"', vs);
  if (ve == std::string_view::npos) return {};
  return prefix.substr(vs, ve - vs);
}

bool TryFastCountSummaryLine(SummaryScanState& st, std::string_view line) {
  if (!st.saw_header || st.header.version < 2 || line.size() < 64 ||
      !line.ends_with('}')) {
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
  if (type != "message") return false;
  const std::size_t msg_pos = line.find("\"message\":{\"role\":\"");
  if (msg_pos > 256) return false;
  const std::size_t role_start = msg_pos + 19;
  const std::size_t role_end = line.find('"', role_start);
  if (role_end == std::string_view::npos || role_end - role_start > 24) {
    return false;
  }
  const std::string_view role = line.substr(role_start, role_end - role_start);
  if (role == "user" && st.summary.first_message.empty()) return false;
  if (role != "user" && role != "assistant" && role != "toolResult" &&
      role != "bashExecution" && role != "system") {
    return false;
  }
  const std::string_view prefix = line.substr(0, msg_pos);
  const std::string_view id = ExtractQuotedFieldValue(prefix, "\"id\":\"");
  if (id.empty()) return false;
  const std::string_view ts =
      ExtractQuotedFieldValue(prefix, "\"timestamp\":\"");
  if (!ts.empty()) {
    const std::int64_t ms =
        ParseIsoTimestampMs(ts).value_or(st.summary.updated_ms);
    st.summary.updated_ms = std::max(st.summary.updated_ms, ms);
  }
  if (role == "system") st.saw_genesis = true;
  ++st.summary.record_count;
  if (role != "system") ++st.summary.message_count;
  st.summary.active_record_id = std::string{id};
  return true;
}

Status ProcessSummaryLine(SummaryScanState& st, std::string_view raw_line) {
  const std::string_view line = codec_detail::TrimLine(raw_line);
  if (line.empty() || !line.starts_with('{')) return Ok();
  if (TryFastCountSummaryLine(st, line)) return Ok();

  auto doc = pike::json::ParseDoc(line);
  if (!doc || !doc->Root().IsObject()) return Ok();
  const pike::json::View e = doc->Root();
  if (!st.saw_header) {
    auto hdr = codec_detail::ParseHeader(e, st.fallback_cwd);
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
  const std::string_view ts = e.GetString("timestamp").value_or("");
  const std::int64_t ms =
      ParseIsoTimestampMs(ts).value_or(st.summary.updated_ms);
  st.summary.updated_ms = std::max(st.summary.updated_ms, ms);
  auto decoded = codec_detail::DecodeEntry(e, ms, st.saw_genesis);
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
  if (const auto id = e.GetString("id"); id && !id->empty()) {
    st.summary.active_record_id = std::string{*id};
  }
  return Ok();
}

}  // namespace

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
  bool saw_genesis = false;
  std::int64_t next_seq = 1;
  std::uint64_t raw_entry_index = 0;
  std::string prev_v1_id;
  std::unordered_set<std::string> used_ids;
  if (reserve_hint > 0) {
    used_ids.reserve(reserve_hint);
  }
  std::unordered_map<std::string, std::string> skipped_parent_remap;

  while (true) {
    auto next = next_line();
    if (!next) {
      return std::unexpected(next.error());
    }
    if (!*next) {
      break;
    }
    const std::string_view line = codec_detail::TrimLine(**next);
    if (line.empty() || !line.starts_with('{')) {
      continue;
    }

    if (saw_header && snap.header.version >= 2 &&
        TryApplyFastSkipUnsupported(line, snap, raw_entry_index, prev_v1_id,
                                    used_ids, skipped_parent_remap)) {
      continue;
    }

    auto doc = pike::json::ParseDoc(line);
    if (!doc || !doc->Root().IsObject()) {
      continue;
    }
    const pike::json::View e = doc->Root();

    if (!saw_header) {
      auto hdr = codec_detail::ParseHeader(e, fallback_cwd);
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

    ++raw_entry_index;
    std::string id{e.GetString("id").value_or("")};
    std::string parent_id;
    if (snap.header.version < 2 && id.empty()) {
      id = codec_detail::GenerateDeterministicV1Id(snap.header.id,
                                                   raw_entry_index, used_ids);
      parent_id = prev_v1_id;
    } else {
      if (id.empty()) {
        id = codec_detail::GenerateDeterministicV1Id(snap.header.id,
                                                     raw_entry_index, used_ids);
      } else {
        used_ids.insert(id);
      }
      parent_id = std::string{e.GetString("parentId").value_or("")};
    }
    ResolveSkippedParent(parent_id, skipped_parent_remap);
    prev_v1_id = id;

    const std::string ts{e.GetString("timestamp").value_or("")};
    const std::int64_t ms =
        ParseIsoTimestampMs(ts).value_or(snap.summary.updated_ms);
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);

    auto decoded = codec_detail::DecodeEntry(e, ms, saw_genesis);
    if (!decoded) {
      // Undecodable lines and modelled-but-unsupported types both land here.
      ++snap.unsupported_record_count;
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
    snap.records.push_back({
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
  return ParseJsonlLines(next_line, file_path, fallback_cwd);
}

Result<SessionSnapshot> ParseSnapshotFromJsonlFile(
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
  const std::size_t reserve_hint =
      (have_stat && S_ISREG(st.st_mode) && st.st_size > 0)
          ? std::min<std::size_t>(static_cast<std::size_t>(st.st_size) / 2048U,
                                  16384U)
          : 0U;

  // Stream via a 256 KiB read buffer (rather than mmap) so large JSONL files
  // never inflate peak PSS with file-backed page mappings, while returning
  // zero-copy views directly into the chunk whenever a full line fits.
  std::vector<char> chunk(kStreamReadChunkBytes);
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
  PIKE_ASSIGN_OR_RETURN(
      SessionSnapshot snap,
      ParseJsonlLines(next_line, resolved, fallback_cwd, reserve_hint));
  if (snap.summary.created_ms == 0 && have_stat) {
    const std::int64_t mtime_ms =
        static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000 +
        static_cast<std::int64_t>(st.st_mtim.tv_nsec) / 1'000'000;
    snap.summary.created_ms = mtime_ms;
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, mtime_ms);
  }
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

  SummaryScanState scan{.resolved = resolved, .fallback_cwd = fallback_cwd};
  std::vector<char> chunk(kStreamReadChunkBytes);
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
          PIKE_TRY(ProcessSummaryLine(scan, pending.substr(0, nl)));
        } else {
          line_buf.append(pending.substr(0, nl));
          PIKE_TRY(ProcessSummaryLine(scan, line_buf));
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
        PIKE_TRY(ProcessSummaryLine(scan, line_buf));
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

std::string_view ConversationRecordKind(
    const ConversationRecord& record) noexcept {
  return kConversationRecordKinds[record.index()];
}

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
    writer.Field("source", pike::ai::CostSourceName(
                               usage.cost ? cost.Source()
                                          : pike::ai::CostSource::kUnknown));
    if (cost.total_from_provider) {
      writer.Field("totalFromProvider", true);
    }
    writer.OptField("listTotal", cost.list_total);
    writer.EndObject();
  }
  writer.EndObject();
}

void WriteContentBlocksJson(pike::json::Writer& writer,
                            std::span<const pike::ai::ContentBlock> blocks,
                            bool include_text_signature) {
  writer.BeginArray();
  for (const pike::ai::ContentBlock& blk : blocks) {
    std::visit(pike::Overloaded{
                   [&](const pike::ai::TextBlock& item) {
                     detail::codec_detail::WriteTextOrThinkingBlock(
                         writer, "text", "text", item.text, "textSignature",
                         include_text_signature
                             ? std::string_view{item.signature}
                             : "");
                   },
                   [&](const pike::ai::ImageBlock& item) {
                     writer.BeginObject();
                     writer.Field("type", "image");
                     writer.Field("data", item.data);
                     writer.Field("mimeType", item.mime_type);
                     writer.EndObject();
                   },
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
  detail::codec_detail::WriteRawJsonOrEmptyObjectField(writer, "arguments",
                                                       arguments_json);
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
  using namespace detail::codec_detail;
  const std::int64_t fallback_ts_ms =
      detail::ParseIsoTimestampMs(timestamp).value_or(detail::NowMs());
  const std::string ts = ResolveTimestamp(timestamp);

  writer.BeginObject();
  if (IsMessageBearingRecord(record)) {
    WriteEntryEnvelope(writer, "message", id, parent_id, ts);
    writer.Key("message");
    (void)WriteMessageObject(writer, record, fallback_ts_ms);
    writer.EndObject();
    return;
  }
  std::visit(
      [&](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, CustomMessageRecord>) {
          WriteEntryEnvelope(writer, T::kKind, id, parent_id, ts);
          WriteCustomMessageFields(writer, rec, fallback_ts_ms, false);
        } else if constexpr (std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, UsageRecord> ||
                             std::is_same_v<T, LabelRecord> ||
                             std::is_same_v<T, SessionInfoRecord>) {
          WriteEntryEnvelope(writer, T::kKind, id, parent_id, ts);
          pike::json::ToJsonFields(writer, rec);
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          WriteEntryEnvelope(writer, T::kKind, id, parent_id, ts);
          pike::json::ToJsonFields(writer, rec);
          WriteDetailsField(writer, "details", rec.details_json,
                            PikeBranchSummaryMetaWire{
                                .source_branch_id = rec.source_branch_id});
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          WriteEntryEnvelope(writer, T::kKind, id, parent_id, ts);
          pike::json::ToJsonFields(writer, rec);
          if (rec.system_checkpoint.has_value()) {
            writer.Key("systemMessage");
            WriteGenesisObject(writer, *rec.system_checkpoint, fallback_ts_ms);
          }
          WriteDetailsField(
              writer, "details", rec.details_json,
              PikeCompactionMetaWire{
                  .compacted_record_count = rec.compacted_record_count,
                  .kept_record_count = rec.kept_record_count,
              });
        }
      },
      record);
  writer.EndObject();
}

bool WriteSessionMessageJson(pike::json::Writer& writer,
                             const ConversationRecord& record,
                             std::int64_t fallback_ts_ms) {
  return detail::codec_detail::WriteMessageObject(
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
  if (!detail::codec_detail::IsContextMessageRecord(record)) {
    return std::nullopt;
  }
  pike::json::Writer writer;
  if (!WriteSessionMessageJson(writer, record, fallback_ts_ms)) {
    return std::nullopt;
  }
  return writer.Finish();
}

}  // namespace pike::session
