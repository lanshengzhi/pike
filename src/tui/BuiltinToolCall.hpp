#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace pike::tui {

struct ReadToolCall {
  std::optional<std::string> path{};
  std::optional<std::int64_t> offset{};
  std::optional<std::int64_t> limit{};
};

struct WriteToolCall {
  std::optional<std::string> path{};
  std::optional<std::string> content{};
};

struct EditToolCall {
  std::optional<std::string> path{};
};

struct BashToolCall {
  std::optional<std::string> command{};
  std::optional<double> timeout{};
};

struct BashStopToolCall {
  std::optional<std::string> id{};
};

struct GrepToolCall {
  std::optional<std::string> pattern{};
  std::optional<std::string> path{};
  std::optional<std::string> glob{};
  std::optional<std::int64_t> limit{};
};

struct FindToolCall {
  std::optional<std::string> pattern{};
  std::optional<std::string> path{};
  std::optional<std::int64_t> limit{};
};

struct LsToolCall {
  std::optional<std::string> path{};
  std::optional<std::int64_t> limit{};
};

struct ToolSearchToolCall {
  std::optional<std::string> query{};
  std::optional<std::int64_t> limit{};
};

struct CodemodeToolCall {
  std::optional<std::string> code{};
  std::optional<std::uint64_t> timeout_ms{};
  std::optional<std::uint64_t> max_output_tokens{};
};

struct GenericToolCall {};

using DecodedToolCall =
    std::variant<ReadToolCall, WriteToolCall, EditToolCall, BashToolCall,
                 BashStopToolCall, GrepToolCall, FindToolCall, LsToolCall,
                 ToolSearchToolCall, CodemodeToolCall, GenericToolCall>;

// Decodes a tool invocation into a single typed built-in call variant (or
// `GenericToolCall` for MCP / dynamic / unknown tools) in one tolerant pass.
// Preserves read-only historical JSONL compatibility (`file_path` fallback for
// `path` and stringified/integral-double `offset`/`limit` decoding) in one
// place for both `ToolRenderers` and `TreeOverlay`.
[[nodiscard]] DecodedToolCall DecodeBuiltinToolCall(
    std::string_view tool_name, std::string_view arguments_json);

// Formats the compact `:line[-end|..end]` range suffix for a decoded `read`
// call (returns empty when no valid `offset`/`limit` range is specified).
[[nodiscard]] std::string FormatReadRange(const ReadToolCall& call);

}  // namespace pike::tui
