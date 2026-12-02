#include "BuiltinToolCall.hpp"

#include "pike/support/StringUtils.hpp"

#include <glaze/glaze.hpp>

#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tui {

// Named namespace (external linkage required by Glaze reflection). Each wire
// field stores `glz::raw_json` so one tolerant pass extracts all valid fields
// even when another field has a mismatched type (e.g. failed validation calls)
// or historical JSONL encoding (`file_path`, stringified `offset`/`limit`).
namespace detail::tool_call_wire {

struct ReadCallWire {
  std::optional<glz::raw_json> path{};
  std::optional<glz::raw_json> file_path{};
  std::optional<glz::raw_json> offset{};
  std::optional<glz::raw_json> limit{};
};

struct WriteCallWire {
  std::optional<glz::raw_json> path{};
  std::optional<glz::raw_json> file_path{};
  std::optional<glz::raw_json> content{};
};

struct EditCallWire {
  std::optional<glz::raw_json> path{};
  std::optional<glz::raw_json> file_path{};
};

struct BashCallWire {
  std::optional<glz::raw_json> command{};
  std::optional<glz::raw_json> timeout{};
};

struct BashStopCallWire {
  std::optional<glz::raw_json> id{};
};

struct GrepCallWire {
  std::optional<glz::raw_json> pattern{};
  std::optional<glz::raw_json> path{};
  std::optional<glz::raw_json> file_path{};
  std::optional<glz::raw_json> glob{};
  std::optional<glz::raw_json> limit{};
};

struct FindCallWire {
  std::optional<glz::raw_json> pattern{};
  std::optional<glz::raw_json> path{};
  std::optional<glz::raw_json> file_path{};
  std::optional<glz::raw_json> limit{};
};

struct LsCallWire {
  std::optional<glz::raw_json> path{};
  std::optional<glz::raw_json> file_path{};
  std::optional<glz::raw_json> limit{};
};

struct ToolSearchCallWire {
  std::optional<glz::raw_json> query{};
  std::optional<glz::raw_json> limit{};
};

struct CodemodeToolArgsWire {
  std::optional<glz::raw_json> code{};
  std::optional<glz::raw_json> timeout_ms{};
  std::optional<glz::raw_json> max_output_tokens{};
};

constexpr glz::opts kTolerantReadOpts{.error_on_unknown_keys = false};

}  // namespace detail::tool_call_wire

namespace {

template <typename Wire>
Wire ReadWireTolerant(std::string_view arguments_json) {
  Wire wire{};
  if (pike::TrimAscii(arguments_json).empty()) {
    return wire;
  }
  if (glz::read<detail::tool_call_wire::kTolerantReadOpts>(wire,
                                                           arguments_json)) {
    return Wire{};
  }
  return wire;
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

std::optional<std::string> DecodeStringField(
    const std::optional<glz::raw_json>& raw) {
  if (!raw.has_value()) {
    return std::nullopt;
  }
  std::string value;
  if (glz::read_json(value, raw->str)) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::string> DecodePathField(
    const std::optional<glz::raw_json>& path,
    const std::optional<glz::raw_json>& legacy_file_path) {
  if (auto p = DecodeStringField(path); p.has_value()) {
    return p;
  }
  return DecodeStringField(legacy_file_path);
}

std::optional<std::int64_t> DecodeInt64Field(
    const std::optional<glz::raw_json>& raw) {
  if (!raw.has_value()) {
    return std::nullopt;
  }
  std::int64_t int_val = 0;
  if (!glz::read_json(int_val, raw->str)) {
    return int_val;
  }
  double dbl_val = 0.0;
  if (!glz::read_json(dbl_val, raw->str) && std::isfinite(dbl_val) &&
      dbl_val >= -0x1p63 && dbl_val < 0x1p63 &&
      std::trunc(dbl_val) == dbl_val) {
    return static_cast<std::int64_t>(dbl_val);
  }
  std::string str_val;
  if (!glz::read_json(str_val, raw->str)) {
    return ParseInt64(pike::TrimAscii(str_val));
  }
  return std::nullopt;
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

std::optional<std::uint64_t> DecodeUint64Field(
    const std::optional<glz::raw_json>& raw) {
  if (!raw.has_value()) {
    return std::nullopt;
  }
  std::uint64_t uint_val = 0;
  if (!glz::read_json(uint_val, raw->str)) {
    return uint_val;
  }
  double dbl_val = 0.0;
  if (!glz::read_json(dbl_val, raw->str) && std::isfinite(dbl_val) &&
      dbl_val >= 0.0 && dbl_val < 0x1p64 && std::trunc(dbl_val) == dbl_val) {
    return static_cast<std::uint64_t>(dbl_val);
  }
  std::string str_val;
  if (!glz::read_json(str_val, raw->str)) {
    return ParseUint64(pike::TrimAscii(str_val));
  }
  return std::nullopt;
}

std::optional<double> DecodeFiniteDoubleField(
    const std::optional<glz::raw_json>& raw) {
  if (!raw.has_value()) {
    return std::nullopt;
  }
  double value = 0.0;
  if (glz::read_json(value, raw->str) || !std::isfinite(value)) {
    return std::nullopt;
  }
  return value;
}

}  // namespace

DecodedToolCall DecodeBuiltinToolCall(std::string_view tool_name,
                                      std::string_view arguments_json) {
  namespace w = detail::tool_call_wire;

  if (tool_name == "read") {
    const auto wire = ReadWireTolerant<w::ReadCallWire>(arguments_json);
    return ReadToolCall{
        .path = DecodePathField(wire.path, wire.file_path),
        .offset = DecodeInt64Field(wire.offset),
        .limit = DecodeInt64Field(wire.limit),
    };
  }
  if (tool_name == "write") {
    const auto wire = ReadWireTolerant<w::WriteCallWire>(arguments_json);
    return WriteToolCall{
        .path = DecodePathField(wire.path, wire.file_path),
        .content = DecodeStringField(wire.content),
    };
  }
  if (tool_name == "edit") {
    const auto wire = ReadWireTolerant<w::EditCallWire>(arguments_json);
    return EditToolCall{
        .path = DecodePathField(wire.path, wire.file_path),
    };
  }
  if (tool_name == "bash") {
    const auto wire = ReadWireTolerant<w::BashCallWire>(arguments_json);
    return BashToolCall{
        .command = DecodeStringField(wire.command),
        .timeout = DecodeFiniteDoubleField(wire.timeout),
    };
  }
  if (tool_name == "bash_stop") {
    const auto wire = ReadWireTolerant<w::BashStopCallWire>(arguments_json);
    return BashStopToolCall{
        .id = DecodeStringField(wire.id),
    };
  }
  if (tool_name == "grep") {
    const auto wire = ReadWireTolerant<w::GrepCallWire>(arguments_json);
    return GrepToolCall{
        .pattern = DecodeStringField(wire.pattern),
        .path = DecodePathField(wire.path, wire.file_path),
        .glob = DecodeStringField(wire.glob),
        .limit = DecodeInt64Field(wire.limit),
    };
  }
  if (tool_name == "find") {
    const auto wire = ReadWireTolerant<w::FindCallWire>(arguments_json);
    return FindToolCall{
        .pattern = DecodeStringField(wire.pattern),
        .path = DecodePathField(wire.path, wire.file_path),
        .limit = DecodeInt64Field(wire.limit),
    };
  }
  if (tool_name == "ls") {
    const auto wire = ReadWireTolerant<w::LsCallWire>(arguments_json);
    return LsToolCall{
        .path = DecodePathField(wire.path, wire.file_path),
        .limit = DecodeInt64Field(wire.limit),
    };
  }
  if (tool_name == "tool_search") {
    const auto wire = ReadWireTolerant<w::ToolSearchCallWire>(arguments_json);
    return ToolSearchToolCall{
        .query = DecodeStringField(wire.query),
        .limit = DecodeInt64Field(wire.limit),
    };
  }
  if (tool_name == "codemode") {
    const auto wire = ReadWireTolerant<w::CodemodeToolArgsWire>(arguments_json);
    return CodemodeToolCall{
        .code = DecodeStringField(wire.code),
        .timeout_ms = DecodeUint64Field(wire.timeout_ms),
        .max_output_tokens = DecodeUint64Field(wire.max_output_tokens),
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
