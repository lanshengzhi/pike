#pragma once

#include <glaze/containers/ordered_map.hpp>
#include <glaze/glaze.hpp>

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session::journal_wire {

// Declarative C++ Wire Structs for pi v1.6.0 JSONL v3 session persistence
// (ADR-0009, ADR-0013). Named (not anonymous) so glaze compile-time reflection
// instantiates cleanly across translation units.
//
// `glz::raw_json` / `glz::raw_json_view` is confined strictly to opaque
// passthrough payloads (tool arguments, tool parameters, tool/custom/compaction
// details, custom entry data, context-edit replacement content, and unknown
// future entry passthrough).

constexpr glz::opts kWireReadOpts{.error_on_unknown_keys = false};
constexpr glz::opts kWireWriteOpts{.skip_null_members = true};

// Always serializes as either JSON `null` or a JSON string even when
// `skip_null_members` is true (required for `parentId`, `label`, and
// `SystemMessage.sections` deletions).
using NullableString = std::variant<std::nullptr_t, std::string>;

// Preserves insertion order of named system-prompt sections (`null` removes).
using SectionMap = glz::ordered_map<std::string, NullableString>;

// Preserves key order and verbatim opaque JSON values for unknown entries and
// mixed `toolResult.details` objects.
using RawJsonObjectMap = glz::ordered_map<std::string, glz::raw_json>;

// ---- Shared wire building blocks -------------------------------------------

struct TokenCostWire {
  double input{0.0};
  double output{0.0};
  double cacheRead{0.0};
  double cacheWrite{0.0};
  double total{0.0};
  std::optional<bool> totalFromProvider{};
};

struct TokenUsageWire {
  std::int64_t input{0};
  std::int64_t output{0};
  std::int64_t cacheRead{0};
  std::int64_t cacheWrite{0};
  std::optional<std::int64_t> cacheWrite1h{};
  std::optional<std::int64_t> reasoning{};
  std::optional<std::int64_t> totalTokens{};
  std::optional<TokenCostWire> cost{};
};

// Unified content block covering `text`, `image`, `thinking`, and `toolCall`
// across `system`, `user`, `assistant`, `toolResult`, `custom_message`, and
// `context_edit` entries. Optional fields are omitted on write when unset and
// tolerated on read when an unknown block type appears.
struct ContentBlockWire {
  std::string type{};
  // type == "text"
  std::optional<std::string> text{};
  std::optional<std::string> textSignature{};
  // type == "image"
  std::optional<std::string> data{};
  std::optional<std::string> mimeType{};
  // type == "thinking"
  std::optional<std::string> thinking{};
  std::optional<std::string> thinkingSignature{};
  std::optional<bool> redacted{};
  // type == "toolCall"
  std::optional<std::string> id{};
  std::optional<std::string> name{};
  std::optional<glz::raw_json> arguments{};
  std::optional<std::string> thoughtSignature{};
  // Maps to JSON key `"namespace"` via glz::meta below.
  std::optional<std::string> tool_namespace{};
};

using ContentValueWire =
    std::variant<std::string, std::vector<ContentBlockWire>>;

struct ToolSchemaWire {
  std::string name{};
  std::string description{};
  std::optional<glz::raw_json> parameters{};
};

struct ToolReferenceWire {
  std::string name{};
};

// ---- Session header (line 1, `type: "session"`, `version: 3`) --------------

struct SessionHeaderWire {
  std::string type{"session"};
  int version{0};
  std::string id{};
  std::string timestamp{};
  std::string cwd{};
  std::optional<std::string> parentSession{};
};

// ---- Lightweight entry envelope & message role probe -----------------------

struct EntryEnvelopeWire {
  std::string type{};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
};

struct MessageEnvelopeWire {
  std::string type{"message"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::optional<glz::raw_json_view> message{};
};

struct MessageRoleProbeWire {
  std::string role{};
};

// ---- Message payload wire structs (`type: "message"`) ----------------------

struct SystemMessageWire {
  std::string role{"system"};
  std::optional<ContentValueWire> content{};
  std::optional<SectionMap> sections{};
  std::optional<std::vector<ToolSchemaWire>> toolsAdded{};
  std::optional<std::vector<ToolReferenceWire>> toolsRemoved{};
  std::optional<std::int64_t> timestamp{};
};

struct UserMessageWire {
  std::string role{"user"};
  std::optional<ContentValueWire> content{};
  std::optional<std::int64_t> timestamp{};
};

struct AssistantMessageWire {
  std::string role{"assistant"};
  std::optional<ContentValueWire> content{};
  std::string api{};
  std::string provider{};
  std::string model{};
  std::optional<std::string> thinkingLevel{};
  std::optional<TokenUsageWire> usage{};
  std::optional<std::string> stopReason{};
  std::optional<std::string> errorMessage{};
  std::optional<std::int64_t> timestamp{};
};

struct PikeToolDetailsMetaWire {
  std::optional<std::string> argumentsJson{};
  std::optional<std::string> errorCode{};
  std::optional<std::string> errorMessage{};
};

struct PikeToolDetailsEnvelopeWire {
  std::optional<PikeToolDetailsMetaWire> pike{};
};

struct ToolResultMessageWire {
  std::string role{"toolResult"};
  std::string toolCallId{};
  std::string toolName{};
  std::optional<ContentValueWire> content{};
  std::optional<glz::raw_json> details{};
  bool isError{false};
  std::optional<std::int64_t> timestamp{};
};

struct BashExecutionMessageWire {
  std::string role{"bashExecution"};
  std::string command{};
  std::string output{};
  std::optional<std::int32_t> exitCode{};
  bool cancelled{false};
  bool truncated{false};
  std::optional<std::string> fullOutputPath{};
  std::optional<std::int64_t> timestamp{};
  std::optional<bool> excludeFromContext{};
};

struct CustomRoleMessageWire {
  std::string role{"custom"};
  std::string customType{};
  std::optional<ContentValueWire> content{};
  std::optional<glz::raw_json> details{};
  std::optional<bool> display{};
  std::optional<std::int64_t> timestamp{};
};

template <typename TMessage>
struct MessageEntryWire {
  std::string type{"message"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  TMessage message{};
};

// ---- Typed v3 non-message entry wire structs -------------------------------

struct ModelChangeEntryWire {
  std::string type{"model_change"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::string provider{};
  std::string modelId{};
};

struct ThinkingLevelChangeEntryWire {
  std::string type{"thinking_level_change"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::string thinkingLevel{"off"};
};

struct UsageEntryWire {
  std::string type{"usage"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::string kind{};
  std::string provider{};
  std::string model{};
  std::optional<TokenUsageWire> usage{};
  std::optional<std::string> note{};
};

struct CompactionEntryWire {
  std::string type{"compaction"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::string summary{};
  std::string firstKeptEntryId{};
  std::int64_t tokensBefore{0};
  std::optional<glz::raw_json> details{};
  std::optional<TokenUsageWire> usage{};
  std::optional<bool> fromHook{};
  std::optional<SystemMessageWire> systemMessage{};
};

struct ContextEditReplacementWire {
  std::optional<glz::raw_json> content{};
};

using NullableReplacementWire =
    std::variant<std::nullptr_t, ContextEditReplacementWire>;

struct ContextEditEntryWire {
  std::string type{"context_edit"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::string targetId{};
  NullableReplacementWire replacement{nullptr};
};

struct BranchSummaryEntryWire {
  std::string type{"branch_summary"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::string fromId{};
  std::string summary{};
  std::optional<glz::raw_json> details{};
  std::optional<TokenUsageWire> usage{};
  std::optional<bool> fromHook{};
};

struct LabelEntryWire {
  std::string type{"label"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::string targetId{};
  NullableString label{nullptr};
};

struct SessionInfoEntryWire {
  std::string type{"session_info"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::optional<std::string> name{};
};

struct CustomEntryWire {
  std::string type{"custom"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::string customType{};
  std::optional<glz::raw_json> data{};
};

struct CustomMessageEntryWire {
  std::string type{"custom_message"};
  std::string id{};
  NullableString parentId{nullptr};
  std::string timestamp{};
  std::string customType{};
  std::optional<ContentValueWire> content{};
  std::optional<glz::raw_json> details{};
  std::optional<bool> display{};
};

// ---- Shared raw-JSON utility helpers ---------------------------------------

[[nodiscard]] inline std::string_view TrimAsciiView(
    std::string_view text) noexcept {
  std::size_t begin = 0;
  while (begin < text.size() &&
         std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return text.substr(begin, end - begin);
}

[[nodiscard]] inline bool IsValidJsonObject(std::string_view text) noexcept {
  const std::string_view trimmed = TrimAsciiView(text);
  if (trimmed.size() < 2 || trimmed.front() != '{' || trimmed.back() != '}') {
    return false;
  }
  return !static_cast<bool>(glz::validate_json(trimmed));
}

[[nodiscard]] inline std::optional<std::string> MinifyValidJson(
    std::string_view raw_json) {
  if (raw_json.empty()) {
    return std::nullopt;
  }
  if (glz::validate_json(raw_json)) {
    return std::nullopt;
  }
  std::string input{raw_json};
  std::string minified;
  if (glz::minify_json(input, minified)) {
    return std::nullopt;
  }
  return minified;
}

[[nodiscard]] inline std::string SanitizeRawJsonOrFallback(
    std::string_view raw_json, std::string_view fallback = "null") {
  if (auto minified = MinifyValidJson(raw_json);
      minified.has_value() && !minified->empty()) {
    return std::move(*minified);
  }
  return std::string{fallback};
}

[[nodiscard]] inline std::string SanitizeRawObjectOrEmpty(
    std::string_view raw_json) {
  if (auto minified = MinifyValidJson(raw_json);
      minified.has_value() && minified->size() >= 2 &&
      minified->front() == '{' && minified->back() == '}') {
    return std::move(*minified);
  }
  return "{}";
}

[[nodiscard]] inline std::string ExtractRawNonNull(
    const std::optional<glz::raw_json>& raw) {
  if (!raw.has_value()) {
    return {};
  }
  auto minified = MinifyValidJson(raw->str);
  if (!minified.has_value() || *minified == "null") {
    return {};
  }
  return std::move(*minified);
}

[[nodiscard]] inline glz::raw_json EncodeRawString(std::string_view text) {
  std::string encoded;
  if (!glz::write_json(text, encoded)) {
    return glz::raw_json{std::move(encoded)};
  }
  return glz::raw_json{"\"\""};
}

[[nodiscard]] inline double FiniteOrZero(double value) noexcept {
  return std::isfinite(value) ? value : 0.0;
}

[[nodiscard]] inline NullableString MakeNullableString(std::string_view value) {
  if (value.empty()) {
    return NullableString{nullptr};
  }
  return NullableString{std::string{value}};
}

}  // namespace pike::session::journal_wire

template <>
struct glz::meta<pike::session::journal_wire::ContentBlockWire> {
  using T = pike::session::journal_wire::ContentBlockWire;
  static constexpr auto value =  // NOLINT(readability-identifier-naming)
      glz::object("type", &T::type, "text", &T::text, "textSignature",
                  &T::textSignature, "data", &T::data, "mimeType", &T::mimeType,
                  "thinking", &T::thinking, "thinkingSignature",
                  &T::thinkingSignature, "redacted", &T::redacted, "id", &T::id,
                  "name", &T::name, "arguments", &T::arguments,
                  "thoughtSignature", &T::thoughtSignature, "namespace",
                  &T::tool_namespace);
};
