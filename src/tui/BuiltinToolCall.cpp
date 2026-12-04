#include "BuiltinToolCall.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace pike::tui {
namespace {
namespace builtin_tc {

std::optional<pike::json::Doc> ParseArgsDoc(std::string_view arguments_json) {
  if (pike::TrimAscii(arguments_json).empty()) {
    return std::nullopt;
  }
  auto doc = pike::json::ParseDoc(arguments_json);
  if (!doc.has_value() || !doc->Root().IsObject()) {
    return std::nullopt;
  }
  return std::move(*doc);
}

std::optional<std::int64_t> ParseInt64(std::string_view text) noexcept {
  if (text.empty()) {
    return std::nullopt;
  }
  std::int64_t value = 0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::uint64_t> ParseUint64(std::string_view text) noexcept {
  if (text.empty()) {
    return std::nullopt;
  }
  std::uint64_t value = 0;
  const char* begin = text.data();
  const char* end = begin + text.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::string> DecodeStringField(pike::json::View obj,
                                             std::string_view key) {
  if (const auto s = obj.GetString(key); s.has_value()) {
    return std::string{*s};
  }
  return std::nullopt;
}

std::optional<std::string> DecodePathField(pike::json::View obj) {
  if (auto p = DecodeStringField(obj, "path"); p.has_value()) {
    return p;
  }
  return DecodeStringField(obj, "file_path");
}

std::optional<std::int64_t> DecodeInt64Field(pike::json::View obj,
                                             std::string_view key) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return std::nullopt;
  }
  if (const auto i = v.AsInt64(); i.has_value()) {
    return i;
  }
  if (const auto d = v.AsDouble(); d.has_value() && std::isfinite(*d) &&
                                   *d >= -0x1p63 && *d < 0x1p63 &&
                                   std::trunc(*d) == *d) {
    return static_cast<std::int64_t>(*d);
  }
  if (const auto s = v.AsString(); s.has_value()) {
    return ParseInt64(pike::TrimAscii(*s));
  }
  return std::nullopt;
}

std::optional<std::uint64_t> DecodeUint64Field(pike::json::View obj,
                                               std::string_view key) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return std::nullopt;
  }
  if (const auto u = v.AsUint64(); u.has_value()) {
    return u;
  }
  if (const auto d = v.AsDouble(); d.has_value() && std::isfinite(*d) &&
                                   *d >= 0.0 && *d < 0x1p64 &&
                                   std::trunc(*d) == *d) {
    return static_cast<std::uint64_t>(*d);
  }
  if (const auto s = v.AsString(); s.has_value()) {
    return ParseUint64(pike::TrimAscii(*s));
  }
  return std::nullopt;
}

std::optional<double> DecodeFiniteDoubleField(pike::json::View obj,
                                              std::string_view key) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return std::nullopt;
  }
  const auto d = v.AsDouble();
  if (!d.has_value() || !std::isfinite(*d)) {
    return std::nullopt;
  }
  return d;
}

}  // namespace builtin_tc
}  // namespace

DecodedToolCall DecodeBuiltinToolCall(std::string_view tool_name,
                                      std::string_view arguments_json) {
  if (tool_name == "read") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return ReadToolCall{
        .path = builtin_tc::DecodePathField(root),
        .offset = builtin_tc::DecodeInt64Field(root, "offset"),
        .limit = builtin_tc::DecodeInt64Field(root, "limit"),
    };
  }
  if (tool_name == "write") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return WriteToolCall{
        .path = builtin_tc::DecodePathField(root),
        .content = builtin_tc::DecodeStringField(root, "content"),
    };
  }
  if (tool_name == "edit") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return EditToolCall{
        .path = builtin_tc::DecodePathField(root),
    };
  }
  if (tool_name == "bash") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return BashToolCall{
        .command = builtin_tc::DecodeStringField(root, "command"),
        .timeout = builtin_tc::DecodeFiniteDoubleField(root, "timeout"),
    };
  }
  if (tool_name == "bash_stop") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return BashStopToolCall{
        .id = builtin_tc::DecodeStringField(root, "id"),
    };
  }
  if (tool_name == "grep") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return GrepToolCall{
        .pattern = builtin_tc::DecodeStringField(root, "pattern"),
        .path = builtin_tc::DecodePathField(root),
        .glob = builtin_tc::DecodeStringField(root, "glob"),
        .limit = builtin_tc::DecodeInt64Field(root, "limit"),
    };
  }
  if (tool_name == "find") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return FindToolCall{
        .pattern = builtin_tc::DecodeStringField(root, "pattern"),
        .path = builtin_tc::DecodePathField(root),
        .limit = builtin_tc::DecodeInt64Field(root, "limit"),
    };
  }
  if (tool_name == "ls") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return LsToolCall{
        .path = builtin_tc::DecodePathField(root),
        .limit = builtin_tc::DecodeInt64Field(root, "limit"),
    };
  }
  if (tool_name == "tool_search") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return ToolSearchToolCall{
        .query = builtin_tc::DecodeStringField(root, "query"),
        .limit = builtin_tc::DecodeInt64Field(root, "limit"),
    };
  }
  if (tool_name == "codemode") {
    const auto doc = builtin_tc::ParseArgsDoc(arguments_json);
    const pike::json::View root = doc ? doc->Root() : pike::json::View{};
    return CodemodeToolCall{
        .code = builtin_tc::DecodeStringField(root, "code"),
        .timeout_ms = builtin_tc::DecodeUint64Field(root, "timeout_ms"),
        .max_output_tokens =
            builtin_tc::DecodeUint64Field(root, "max_output_tokens"),
    };
  }
  return GenericToolCall{};
}

std::string FormatReadRange(const ReadToolCall& call) {
  const bool has_offset = call.offset.has_value() && *call.offset != 0;
  const bool has_limit = call.limit.has_value() && *call.limit > 0;
  if (!has_offset && !has_limit) {
    return {};
  }
  if (call.limit.has_value() && *call.limit < 0) {
    return {};
  }
  const std::int64_t start = has_offset ? *call.offset : 1;
  if (start < 0) {
    if (!has_limit || *call.limit == 1) {
      return ":" + std::to_string(start);
    }
    const std::uint64_t mag =
        std::uint64_t{0} - static_cast<std::uint64_t>(start);
    const auto lim = static_cast<std::uint64_t>(*call.limit);
    const std::int64_t end =
        (lim >= mag) ? -1 : (start + static_cast<std::int64_t>(lim - 1U));
    if (end == start) {
      return ":" + std::to_string(start);
    }
    return ":" + std::to_string(start) + ".." + std::to_string(end);
  }
  std::string out = ":" + std::to_string(start);
  if (!has_limit) {
    return out;
  }
  if (*call.limit - 1 > std::numeric_limits<std::int64_t>::max() - start) {
    return out;
  }
  const std::int64_t end = start + (*call.limit - 1);
  return out + "-" + std::to_string(end);
}

}  // namespace pike::tui
