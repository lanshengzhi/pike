#include "BuiltinToolCall.hpp"

#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace pike::json {

template <>
struct JsonStruct<pike::tui::ReadToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::ReadToolCall;
    return std::tuple{
        Field("path", &T::path),
        Field("offset", &T::offset),
        Field("limit", &T::limit),
    };
  }
};

template <>
struct JsonStruct<pike::tui::WriteToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::WriteToolCall;
    return std::tuple{
        Field("path", &T::path),
        Field("content", &T::content),
    };
  }
};

template <>
struct JsonStruct<pike::tui::EditToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::EditToolCall;
    return std::tuple{Field("path", &T::path)};
  }
};

template <>
struct JsonStruct<pike::tui::BashToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::BashToolCall;
    return std::tuple{
        Field("command", &T::command),
        Field("timeout", &T::timeout),
    };
  }
};

template <>
struct JsonStruct<pike::tui::BashStopToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::BashStopToolCall;
    return std::tuple{Field("id", &T::id)};
  }
};

template <>
struct JsonStruct<pike::tui::GrepToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::GrepToolCall;
    return std::tuple{
        Field("pattern", &T::pattern),
        Field("path", &T::path),
        Field("glob", &T::glob),
        Field("limit", &T::limit),
    };
  }
};

template <>
struct JsonStruct<pike::tui::FindToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::FindToolCall;
    return std::tuple{
        Field("pattern", &T::pattern),
        Field("path", &T::path),
        Field("limit", &T::limit),
    };
  }
};

template <>
struct JsonStruct<pike::tui::LsToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::LsToolCall;
    return std::tuple{
        Field("path", &T::path),
        Field("limit", &T::limit),
    };
  }
};

template <>
struct JsonStruct<pike::tui::ToolSearchToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::ToolSearchToolCall;
    return std::tuple{
        Field("query", &T::query),
        Field("limit", &T::limit),
    };
  }
};

template <>
struct JsonStruct<pike::tui::CodemodeToolCall> {
  static constexpr auto Fields() {
    using T = pike::tui::CodemodeToolCall;
    return std::tuple{
        Field("code", &T::code),
        Field("timeout_ms", &T::timeout_ms),
        Field("max_output_tokens", &T::max_output_tokens),
    };
  }
};

}  // namespace pike::json

namespace pike::tui {
namespace {

constexpr pike::json::DecodePolicy kTolerantDecodePolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
    .invalid_fields = pike::json::InvalidFieldPolicy::kWarnAndKeepDefault,
};

template <typename CallT>
CallT DecodeTolerant(pike::json::View root) {
  CallT call{};
  if (root.IsObject()) {
    (void)pike::json::FromJson(root, call, kTolerantDecodePolicy);
  }
  return call;
}

void ApplyLegacyPathFallback(pike::json::View root,
                             std::optional<std::string>& path) {
  if (!path.has_value() && root.IsObject()) {
    if (const auto legacy = root.GetString("file_path"); legacy.has_value()) {
      path.emplace(*legacy);
    }
  }
}

template <typename IntT>
void ApplyLegacyIntFallback(pike::json::View root, std::string_view key,
                            std::optional<IntT>& out) {
  if (out.has_value() || !root.IsObject()) {
    return;
  }
  const pike::json::View v = root.Find(key);
  if (!v) {
    return;
  }
  if (const auto d = v.AsDouble();
      d.has_value() && std::isfinite(*d) && std::trunc(*d) == *d) {
    if constexpr (std::is_signed_v<IntT>) {
      if (*d >= -0x1p63 && *d < 0x1p63) {
        out = static_cast<IntT>(*d);
        return;
      }
    } else {
      if (*d >= 0.0 && *d < 0x1p64) {
        out = static_cast<IntT>(*d);
        return;
      }
    }
  }
  if (const auto s = v.AsString(); s.has_value()) {
    const std::string_view trimmed = pike::TrimAscii(*s);
    IntT val{};
    const auto [ptr, ec] =
        std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), val);
    if (!trimmed.empty() && ec == std::errc{} &&
        ptr == trimmed.data() + trimmed.size()) {
      out = val;
    }
  }
}

}  // namespace

DecodedToolCall DecodeBuiltinToolCall(std::string_view tool_name,
                                      std::string_view arguments_json) {
  std::optional<pike::json::Doc> doc;
  if (!pike::TrimAscii(arguments_json).empty()) {
    if (auto parsed = pike::json::ParseDoc(arguments_json);
        parsed.has_value() && parsed->Root().IsObject()) {
      doc.emplace(std::move(*parsed));
    }
  }
  const pike::json::View root = doc ? doc->Root() : pike::json::View{};

  if (tool_name == "read") {
    auto call = DecodeTolerant<ReadToolCall>(root);
    ApplyLegacyPathFallback(root, call.path);
    ApplyLegacyIntFallback(root, "offset", call.offset);
    ApplyLegacyIntFallback(root, "limit", call.limit);
    return call;
  }
  if (tool_name == "write") {
    auto call = DecodeTolerant<WriteToolCall>(root);
    ApplyLegacyPathFallback(root, call.path);
    return call;
  }
  if (tool_name == "edit") {
    auto call = DecodeTolerant<EditToolCall>(root);
    ApplyLegacyPathFallback(root, call.path);
    return call;
  }
  if (tool_name == "bash") {
    return DecodeTolerant<BashToolCall>(root);
  }
  if (tool_name == "bash_stop") {
    return DecodeTolerant<BashStopToolCall>(root);
  }
  if (tool_name == "grep") {
    auto call = DecodeTolerant<GrepToolCall>(root);
    ApplyLegacyPathFallback(root, call.path);
    ApplyLegacyIntFallback(root, "limit", call.limit);
    return call;
  }
  if (tool_name == "find") {
    auto call = DecodeTolerant<FindToolCall>(root);
    ApplyLegacyPathFallback(root, call.path);
    ApplyLegacyIntFallback(root, "limit", call.limit);
    return call;
  }
  if (tool_name == "ls") {
    auto call = DecodeTolerant<LsToolCall>(root);
    ApplyLegacyPathFallback(root, call.path);
    ApplyLegacyIntFallback(root, "limit", call.limit);
    return call;
  }
  if (tool_name == "tool_search") {
    auto call = DecodeTolerant<ToolSearchToolCall>(root);
    ApplyLegacyIntFallback(root, "limit", call.limit);
    return call;
  }
  if (tool_name == "codemode") {
    auto call = DecodeTolerant<CodemodeToolCall>(root);
    ApplyLegacyIntFallback(root, "timeout_ms", call.timeout_ms);
    ApplyLegacyIntFallback(root, "max_output_tokens", call.max_output_tokens);
    return call;
  }
  return GenericToolCall{};
}

std::string FormatReadRange(const ReadToolCall& call) {
  const bool has_offset = call.offset.has_value() && *call.offset != 0;
  const bool has_limit = call.limit.has_value() && *call.limit > 0;
  if ((!has_offset && !has_limit) ||
      (call.limit.has_value() && *call.limit < 0)) {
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
    return end == start
               ? (":" + std::to_string(start))
               : (":" + std::to_string(start) + ".." + std::to_string(end));
  }
  std::string out = ":" + std::to_string(start);
  if (!has_limit ||
      *call.limit - 1 > std::numeric_limits<std::int64_t>::max() - start) {
    return out;
  }
  return out + "-" + std::to_string(start + (*call.limit - 1));
}

}  // namespace pike::tui
