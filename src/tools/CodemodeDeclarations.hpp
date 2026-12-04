#pragma once

#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::codemode {

inline constexpr std::size_t kDefaultInputSchemaMaxChars = 16'000U;
inline constexpr std::size_t kDefaultInlineDocsMaxChars = 6'000U;
inline constexpr std::size_t kDefaultNamespaceDocsMaxChars = 32'000U;
inline constexpr std::size_t kMaxRefExpansions = 32U;
inline constexpr std::size_t kMaxSchemaRecursionDepth = 32U;
inline constexpr std::size_t kMaxTagChars = 80U;

// Pre-rendered TypeScript return type for nested `bash` calls (ADR-0012).
inline constexpr std::string_view kNestedBashReturnType =
    "{ output: string; exit_code: number; execution_stop: string; "
    "truncated: boolean; spill_path?: string; wall_time_ms: number; }";

// Zero-copy unified metadata view shared across built-in and dynamic tools for
// codemode visibility, discovery, and TypeScript declaration rendering.
struct ToolMetadataView {
  std::string_view raw_name{};
  std::string_view namespace_name{};
  std::string_view namespace_description{};
  std::string_view namespace_instructions{};
  std::span<const std::string> namespace_aliases{};
  std::string_view description{};
  std::string_view input_schema_json{};
  std::optional<std::string_view> output_schema_json{};
  // Optional pre-rendered TS return type override (e.g. `kNestedBashReturnType`
  // or `"string"` for plain-text tools without an MCP `outputSchema`).
  std::optional<std::string_view> return_type_override{};
  ToolExposure exposure{ToolExposure::kDirect};
  bool read_only{false};
  bool is_builtin{false};

  [[nodiscard]] bool IsDeferred() const noexcept {
    return exposure == ToolExposure::kDeferred;
  }
};

struct NamespaceDeclarationInfo {
  std::string_view name{};
  std::string_view description{};
  std::string_view instructions{};
};

// Converts a JSON Schema document to a compact TypeScript type expression,
// expanding bounded local `$defs`/`definitions` `$ref` pointers and degrading
// cleanly (dropping constraint tags -> bare types -> `unknown`) when oversized
// or recursive.
[[nodiscard]] std::string RenderJsonSchemaAsTypeScript(
    std::string_view schema_json,
    std::size_t max_chars = kDefaultInputSchemaMaxChars,
    std::size_t max_ref_expansions = kMaxRefExpansions);

// Renders a single tool method signature: `jsName(args: T): Promise<R>;`
[[nodiscard]] std::string RenderToolSignature(
    const ToolMetadataView& tool,
    std::size_t input_max_chars = kDefaultInputSchemaMaxChars);

// Renders a standalone `describeTool(name)` TypeScript declaration block.
[[nodiscard]] std::string RenderToolDescription(
    const ToolMetadataView& tool,
    std::size_t input_max_chars = kDefaultInputSchemaMaxChars);

// Renders a bounded `describeNamespace(name)` TypeScript declaration block for
// all callable tools belonging to a namespace.
[[nodiscard]] std::string RenderNamespaceDescription(
    const NamespaceDeclarationInfo& ns, std::span<const ToolMetadataView> tools,
    std::size_t max_chars = kDefaultNamespaceDocsMaxChars);

// Renders `codemode`'s model-facing `ToolSchema::description`, including
// sandbox discovery API documentation and bounded inline TypeScript signatures
// for active direct callable tools (never inlining `kDeferred` tools).
[[nodiscard]] std::string RenderCodemodeToolDescription(
    std::span<const ToolMetadataView> direct_tools,
    std::size_t inline_max_chars = kDefaultInlineDocsMaxChars);

}  // namespace pike::tools::codemode
