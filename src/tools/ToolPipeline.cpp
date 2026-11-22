#include "pike/tools/ToolPipeline.hpp"

#include "BuiltinSearchTools.hpp"
#include "ToolImageUtils.hpp"
#include "ToolSearchRanker.hpp"
#include "pike/config/Settings.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/tools/CodemodeSandbox.hpp"

#include <glaze/glaze.hpp>

#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools {

// ---- Argument wire structs --------------------------------------------------
// Named (not anonymous): glaze's reflection instantiates cross-TU templates
// over these types, which requires linkage.
namespace tool_wire {

struct ReadWire {
  std::optional<std::string> path{};
  std::optional<std::uint64_t> offset{};
  std::optional<std::uint64_t> limit{};
};

struct WriteWire {
  std::optional<std::string> path{};
  std::optional<std::string> content{};
};

struct EditPairWire {
  std::optional<std::string> oldText{};
  std::optional<std::string> newText{};
};

struct EditWire {
  std::optional<std::string> path{};
  std::optional<std::vector<EditPairWire>> edits{};
  std::optional<std::string> oldText{};
  std::optional<std::string> newText{};
  std::optional<std::string> old_text{};
  std::optional<std::string> new_text{};
};

// pi parity: `timeout` is in seconds (no legacy `timeout_ms` alias).
struct BashWire {
  std::optional<std::string> command{};
  std::optional<double> timeout{};
};

struct GrepWire {
  std::optional<std::string> pattern{};
  std::optional<std::string> path{};
  std::optional<std::string> glob{};
  std::optional<bool> ignoreCase{};
  std::optional<bool> literal{};
  std::optional<std::uint64_t> context{};
  std::optional<std::uint64_t> limit{};
};

struct FindWire {
  std::optional<std::string> pattern{};
  std::optional<std::string> path{};
  std::optional<std::uint64_t> limit{};
};

struct LsWire {
  std::optional<std::string> path{};
  std::optional<std::uint64_t> limit{};
};

struct ToolSearchWire {
  std::optional<std::string> query{};
  std::optional<std::uint64_t> limit{};
};

// pi parity: raw JavaScript source (`code`), optional leading `// @options:`.
// Legacy `{ script, timeout_ms }` schema is retired outright.
struct CodemodeWire {
  std::optional<std::string> code{};
};

}  // namespace tool_wire

using namespace tool_wire;

namespace {

constexpr std::uint64_t kMaxTimeoutMs = 2'147'483'647ULL;
constexpr std::size_t kDefaultCodemodeMaxOutputTokens = 10'000;
constexpr std::size_t kCharsPerToken = 4;

enum class ToolKind : std::uint8_t {
  kRead = 0,
  kWrite,
  kEdit,
  kBash,
  kGrep,
  kFind,
  kLs,
  kCodemode,
  kToolSearch,
};

struct ToolSpec {
  std::string_view name;
  ToolKind kind;
  bool read_only;
  ToolExposure exposure;
  std::string_view description;
  std::string_view parameters_schema;
  std::string_view output_summary;
  bool has_output_schema;
};

// ---- Built-in tool schema derivation ---------------------------------------

struct FieldMeta {
  std::string_view key{};
  std::string_view description{};
  bool required{false};
  bool published{true};
  std::uint64_t minimum{0};
  bool has_minimum{false};
  std::uint64_t min_items{0};
};

constexpr std::array<FieldMeta, 3> kReadFields{{
    {.key = "path",
     .description = "Path to the file to read (relative or absolute)",
     .required = true},
    {.key = "offset",
     .description = "Line number to start reading from (1-indexed)",
     .minimum = 1,
     .has_minimum = true},
    {.key = "limit",
     .description = "Maximum number of lines to read",
     .minimum = 1,
     .has_minimum = true},
}};

constexpr std::array<FieldMeta, 2> kWriteFields{{
    {.key = "path",
     .description = "Path to the file to write (relative or absolute)",
     .required = true},
    {.key = "content",
     .description =
         "Content to write to the file; missing parent directories are "
         "created",
     .required = true},
}};

constexpr std::array<FieldMeta, 6> kEditFields{{
    {.key = "path",
     .description = "Path to the file to edit (relative or absolute)",
     .required = true},
    {.key = "edits",
     .description =
         "One or more targeted replacements, each matched against the "
         "original file. Every oldText must be unique and must not overlap "
         "another edit; merge nearby changes into one edit.",
     .required = true,
     .min_items = 1},
    {.key = "oldText", .published = false},
    {.key = "newText", .published = false},
    {.key = "old_text", .published = false},
    {.key = "new_text", .published = false},
}};

constexpr std::array<FieldMeta, 2> kEditPairFields{{
    {.key = "oldText",
     .description =
         "Exact text for one targeted replacement. Must occur exactly once "
         "in the original file and must not overlap another edits[].oldText.",
     .required = true},
    {.key = "newText",
     .description = "Replacement text for this targeted edit.",
     .required = true},
}};

constexpr std::array<FieldMeta, 2> kBashFields{{
    {.key = "command",
     .description = "Shell command to execute",
     .required = true},
    {.key = "timeout",
     .description = "Timeout in seconds (optional, no default timeout)"},
}};

constexpr std::array<FieldMeta, 7> kGrepFields{{
    {.key = "pattern",
     .description = "Search pattern (regex or literal string)",
     .required = true},
    {.key = "path",
     .description = "Directory or file to search (default: current directory)"},
    {.key = "glob",
     .description =
         "Filter files by glob pattern relative to path, e.g. 'src/**/*.ts'. "
         "Without '/', e.g. '*.ts', it matches file names at any depth"},
    {.key = "ignoreCase",
     .description = "Case-insensitive search (default: false)"},
    {.key = "literal",
     .description =
         "Treat pattern as literal string instead of regex (default: false)"},
    {.key = "context",
     .description =
         "Number of lines to show before and after each match (default: 0)",
     .minimum = 0,
     .has_minimum = true},
    {.key = "limit",
     .description = "Maximum number of matches to return (default: 100)",
     .minimum = 1,
     .has_minimum = true},
}};

constexpr std::array<FieldMeta, 3> kFindFields{{
    {.key = "pattern",
     .description =
         "Glob pattern relative to the search directory, e.g. 'src/**/*.ts'. "
         "Without '/', e.g. '*.ts', it matches file names at any depth",
     .required = true},
    {.key = "path",
     .description = "Directory to search in (default: current directory)"},
    {.key = "limit",
     .description = "Maximum number of results (default: 1000)",
     .minimum = 1,
     .has_minimum = true},
}};

constexpr std::array<FieldMeta, 2> kLsFields{{
    {.key = "path",
     .description = "Directory to list (default: current directory)"},
    {.key = "limit",
     .description = "Maximum number of entries to return (default: 500)",
     .minimum = 1,
     .has_minimum = true},
}};

constexpr std::array<FieldMeta, 2> kToolSearchFields{{
    {.key = "query",
     .description = "Search query for deferred tools.",
     .required = true},
    {.key = "limit",
     .description = "Maximum number of tools to return. Defaults to 8.",
     .minimum = 1,
     .has_minimum = true},
}};

constexpr std::array<FieldMeta, 1> kCodemodeFields{{
    {.key = "code", .description = "Raw JavaScript source.", .required = true},
}};

template <typename W>
constexpr auto FieldTableFor() {
  if constexpr (std::same_as<W, ReadWire>) {
    return kReadFields;
  } else if constexpr (std::same_as<W, WriteWire>) {
    return kWriteFields;
  } else if constexpr (std::same_as<W, EditWire>) {
    return kEditFields;
  } else if constexpr (std::same_as<W, EditPairWire>) {
    return kEditPairFields;
  } else if constexpr (std::same_as<W, BashWire>) {
    return kBashFields;
  } else if constexpr (std::same_as<W, GrepWire>) {
    return kGrepFields;
  } else if constexpr (std::same_as<W, FindWire>) {
    return kFindFields;
  } else if constexpr (std::same_as<W, LsWire>) {
    return kLsFields;
  } else if constexpr (std::same_as<W, ToolSearchWire>) {
    return kToolSearchFields;
  } else if constexpr (std::same_as<W, CodemodeWire>) {
    return kCodemodeFields;
  } else {
    static_assert(sizeof(W) == 0, "no schema field table for this wire struct");
  }
}

template <typename W, std::size_t I>
using WireField =
    std::remove_reference_t<typename glz::reflect<W>::template type<I>>;

template <typename T>
struct IsWireStringField : std::false_type {};
template <>
struct IsWireStringField<std::optional<std::string>> : std::true_type {};

template <typename T>
struct IsWireBoolField : std::false_type {};
template <>
struct IsWireBoolField<std::optional<bool>> : std::true_type {};

template <typename T>
struct IsWireNumberField : std::false_type {};
template <>
struct IsWireNumberField<std::optional<double>> : std::true_type {};

template <typename T>
struct IsWireIntegerField : std::false_type {};
template <typename V>
  requires(std::integral<V> && !std::same_as<V, bool>)
struct IsWireIntegerField<std::optional<V>> : std::true_type {};

template <typename T>
struct IsWireStructArrayField : std::false_type {};
template <typename E>
struct IsWireStructArrayField<std::optional<std::vector<E>>> : std::true_type {
  using Element = E;
};

struct SchemaLengthCounter {
  std::size_t length{0};
  constexpr void Append(std::string_view text) { length += text.size(); }
};

template <std::size_t N>
struct SchemaTextBuffer {
  std::array<char, N> chars{};
  std::size_t length{0};
  constexpr void Append(std::string_view text) {
    for (const char c : text) {
      chars[length++] = c;
    }
  }
};

constexpr char HexDigit(unsigned value) {
  return static_cast<char>(value < 10 ? '0' + value : 'a' + (value - 10));
}

constexpr void AppendJsonString(auto& out, std::string_view text) {
  out.Append("\"");
  for (const char c : text) {
    switch (c) {
      case '"':
        out.Append(R"(\")");
        break;
      case '\\':
        out.Append(R"(\\)");
        break;
      case '\b':
        out.Append(R"(\b)");
        break;
      case '\f':
        out.Append(R"(\f)");
        break;
      case '\n':
        out.Append(R"(\n)");
        break;
      case '\r':
        out.Append(R"(\r)");
        break;
      case '\t':
        out.Append(R"(\t)");
        break;
      default: {
        const unsigned char code = static_cast<unsigned char>(c);
        if (code >= 0x20) {
          out.Append(std::string_view{&c, 1});
        } else {
          const char escape[6] = {
              '\\', 'u', '0', '0', HexDigit(code >> 4), HexDigit(code & 0xF)};
          out.Append(std::string_view{escape, 6});
        }
      }
    }
  }
  out.Append("\"");
}

constexpr void AppendUnsigned(auto& out, std::uint64_t value) {
  char reversed[20];
  std::size_t count = 0;
  do {
    const unsigned digit = static_cast<unsigned>(value % 10);
    reversed[count++] = static_cast<char>('0' + digit);
    value /= 10;
  } while (value != 0);
  for (std::size_t i = count; i > 0; --i) {
    out.Append(std::string_view{&reversed[i - 1], 1});
  }
}

template <typename W>
constexpr void EmitObjectSchema(auto& out);

template <typename W, std::size_t I>
constexpr void EmitFieldSchema(auto& out) {
  using Field = WireField<W, I>;
  const FieldMeta field = FieldTableFor<W>()[I];
  if constexpr (IsWireStringField<Field>::value) {
    out.Append(R"({"type":"string","description":)");
    AppendJsonString(out, field.description);
    out.Append("}");
  } else if constexpr (IsWireBoolField<Field>::value) {
    out.Append(R"({"type":"boolean","description":)");
    AppendJsonString(out, field.description);
    out.Append("}");
  } else if constexpr (IsWireNumberField<Field>::value) {
    out.Append(R"({"type":"number","description":)");
    AppendJsonString(out, field.description);
    out.Append("}");
  } else if constexpr (IsWireIntegerField<Field>::value) {
    out.Append(R"({"type":"integer")");
    if (field.has_minimum) {
      out.Append(R"(,"minimum":)");
      AppendUnsigned(out, field.minimum);
    }
    out.Append(R"(,"description":)");
    AppendJsonString(out, field.description);
    out.Append("}");
  } else if constexpr (IsWireStructArrayField<Field>::value) {
    out.Append(R"({"type":"array","minItems":)");
    AppendUnsigned(out, field.min_items);
    out.Append(R"(,"description":)");
    AppendJsonString(out, field.description);
    out.Append(R"(,"items":)");
    EmitObjectSchema<typename IsWireStructArrayField<Field>::Element>(out);
    out.Append("}");
  } else {
    static_assert(sizeof(W) == 0, "wire field type has no JSON Schema mapping");
  }
}

template <typename W, std::size_t I>
constexpr void EmitPublishedProperty(auto& out, bool& first) {
  const FieldMeta field = FieldTableFor<W>()[I];
  if (!field.published) {
    return;
  }
  if (!first) {
    out.Append(",");
  }
  first = false;
  AppendJsonString(out, field.key);
  out.Append(":");
  EmitFieldSchema<W, I>(out);
}

template <typename W, std::size_t... I>
constexpr void EmitProperties(auto& out, bool& first,
                              std::index_sequence<I...>) {
  (EmitPublishedProperty<W, I>(out, first), ...);
}

template <typename W, std::size_t I>
constexpr void EmitRequiredKey(auto& out, bool& first) {
  const FieldMeta field = FieldTableFor<W>()[I];
  if (!field.published || !field.required) {
    return;
  }
  if (!first) {
    out.Append(",");
  }
  first = false;
  AppendJsonString(out, field.key);
}

template <typename W, std::size_t... I>
constexpr void EmitRequiredKeys(auto& out, bool& first,
                                std::index_sequence<I...>) {
  (EmitRequiredKey<W, I>(out, first), ...);
}

template <typename W>
constexpr void EmitObjectSchema(auto& out) {
  constexpr auto kFieldCount = glz::reflect<W>::size;
  out.Append(R"({"type":"object","properties":{)");
  bool first = true;
  EmitProperties<W>(out, first, std::make_index_sequence<kFieldCount>{});
  out.Append("},\"required\":[");
  first = true;
  EmitRequiredKeys<W>(out, first, std::make_index_sequence<kFieldCount>{});
  out.Append("],\"additionalProperties\":false}");
}

template <typename W, std::size_t I>
consteval bool FieldWellFormed() {
  const FieldMeta field = FieldTableFor<W>()[I];
  if (!field.published) {
    return !field.required;
  }
  if (field.description.empty()) {
    return false;
  }
  using Field = WireField<W, I>;
  if constexpr (IsWireStructArrayField<Field>::value) {
    return field.min_items > 0;
  } else {
    return true;
  }
}

template <typename W, std::size_t... I>
consteval bool AllFieldsWellFormed(std::index_sequence<I...>) {
  return (FieldWellFormed<W, I>() && ...);
}

template <typename W>
consteval bool FieldTableLockedToStruct() {
  constexpr auto kKeys = glz::reflect<W>::keys;
  constexpr auto kTable = FieldTableFor<W>();
  if (kKeys.size() != kTable.size()) {
    return false;
  }
  for (std::size_t i = 0; i < kKeys.size(); ++i) {
    if (kKeys[i] != kTable[i].key) {
      return false;
    }
  }
  return AllFieldsWellFormed<W>(std::make_index_sequence<kKeys.size()>{});
}

static_assert(FieldTableLockedToStruct<ReadWire>());
static_assert(FieldTableLockedToStruct<WriteWire>());
static_assert(FieldTableLockedToStruct<EditWire>());
static_assert(FieldTableLockedToStruct<EditPairWire>());
static_assert(FieldTableLockedToStruct<BashWire>());
static_assert(FieldTableLockedToStruct<GrepWire>());
static_assert(FieldTableLockedToStruct<FindWire>());
static_assert(FieldTableLockedToStruct<LsWire>());
static_assert(FieldTableLockedToStruct<ToolSearchWire>());
static_assert(FieldTableLockedToStruct<CodemodeWire>());

template <typename W>
constexpr std::size_t SchemaLength() {
  SchemaLengthCounter counter{};
  EmitObjectSchema<W>(counter);
  return counter.length;
}

template <typename W>
struct SchemaTextFor {
  static constexpr auto kValue = [] {
    constexpr std::size_t kLength = SchemaLength<W>();
    SchemaTextBuffer<kLength> buffer{};
    EmitObjectSchema<W>(buffer);
    return buffer;
  }();
};

constexpr const auto& kReadSchemaText = SchemaTextFor<ReadWire>::kValue;
constexpr std::string_view kReadSchema{kReadSchemaText.chars.data(),
                                       kReadSchemaText.length};
constexpr const auto& kWriteSchemaText = SchemaTextFor<WriteWire>::kValue;
constexpr std::string_view kWriteSchema{kWriteSchemaText.chars.data(),
                                        kWriteSchemaText.length};
constexpr const auto& kEditSchemaText = SchemaTextFor<EditWire>::kValue;
constexpr std::string_view kEditSchema{kEditSchemaText.chars.data(),
                                       kEditSchemaText.length};
constexpr const auto& kBashSchemaText = SchemaTextFor<BashWire>::kValue;
constexpr std::string_view kBashSchema{kBashSchemaText.chars.data(),
                                       kBashSchemaText.length};
constexpr const auto& kGrepSchemaText = SchemaTextFor<GrepWire>::kValue;
constexpr std::string_view kGrepSchema{kGrepSchemaText.chars.data(),
                                       kGrepSchemaText.length};
constexpr const auto& kFindSchemaText = SchemaTextFor<FindWire>::kValue;
constexpr std::string_view kFindSchema{kFindSchemaText.chars.data(),
                                       kFindSchemaText.length};
constexpr const auto& kLsSchemaText = SchemaTextFor<LsWire>::kValue;
constexpr std::string_view kLsSchema{kLsSchemaText.chars.data(),
                                     kLsSchemaText.length};
constexpr const auto& kToolSearchSchemaText =
    SchemaTextFor<ToolSearchWire>::kValue;
constexpr std::string_view kToolSearchSchema{kToolSearchSchemaText.chars.data(),
                                             kToolSearchSchemaText.length};
constexpr const auto& kCodemodeSchemaText = SchemaTextFor<CodemodeWire>::kValue;
constexpr std::string_view kCodemodeSchema{kCodemodeSchemaText.chars.data(),
                                           kCodemodeSchemaText.length};

constexpr std::string_view kDefaultActiveTools[] = {"read", "bash", "edit",
                                                    "write"};
constexpr std::string_view kBuiltinToolNames[] = {
    "read", "bash", "edit", "write", "grep", "find", "ls"};

constexpr ToolSpec kToolSpecs[] = {
    ToolSpec{
        .name = "read",
        .kind = ToolKind::kRead,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .description =
            "Read the contents of a file. Supports text files and images "
            "(jpg, png, gif, webp, bmp). Images are sent as attachments. For "
            "text files, output is truncated to 2000 lines or 50KB (whichever "
            "is hit first). Use offset/limit for large files.",
        .parameters_schema = kReadSchema,
        .output_summary =
            "`string | { type: \"image\", data, mimeType, note }`",
        .has_output_schema = true,
    },
    ToolSpec{
        .name = "bash",
        .kind = ToolKind::kBash,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .description =
            "Execute a bash command in the current working directory. Returns "
            "stdout and stderr. Optionally provide a timeout in seconds.",
        .parameters_schema = kBashSchema,
        .output_summary = "`{ output, truncated, full_output_path?, exit_code, "
                          "wall_time_seconds }`",
        .has_output_schema = true,
    },
    ToolSpec{
        .name = "edit",
        .kind = ToolKind::kEdit,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .description =
            "Edit a file with one or more unique, non-overlapping exact-text "
            "replacements, all matched against the original content.",
        .parameters_schema = kEditSchema,
        .output_summary = "a string",
        .has_output_schema = false,
    },
    ToolSpec{
        .name = "write",
        .kind = ToolKind::kWrite,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .description =
            "Write content to a file, creating missing parent directories and "
            "overwriting an existing file.",
        .parameters_schema = kWriteSchema,
        .output_summary = "a string",
        .has_output_schema = false,
    },
    ToolSpec{
        .name = "grep",
        .kind = ToolKind::kGrep,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .description =
            "Search file contents for a pattern. Returns matching lines with "
            "file paths and line numbers. Respects .gitignore. Output is "
            "truncated to 100 matches or 50KB (whichever is hit first). Long "
            "lines are truncated to 500 chars.",
        .parameters_schema = kGrepSchema,
        .output_summary = "a string",
        .has_output_schema = false,
    },
    ToolSpec{
        .name = "find",
        .kind = ToolKind::kFind,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .description =
            "Search for files by glob pattern. Returns matching file paths "
            "relative to the search directory. Respects .gitignore. Output is "
            "truncated to 1000 results or 50KB (whichever is hit first).",
        .parameters_schema = kFindSchema,
        .output_summary = "a string",
        .has_output_schema = false,
    },
    ToolSpec{
        .name = "ls",
        .kind = ToolKind::kLs,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .description =
            "List directory contents. Returns entries sorted alphabetically, "
            "with '/' suffix for directories. Includes dotfiles. Output is "
            "truncated to 500 entries or 50KB (whichever is hit first).",
        .parameters_schema = kLsSchema,
        .output_summary = "a string",
        .has_output_schema = false,
    },
    ToolSpec{
        .name = "tool_search",
        .kind = ToolKind::kToolSearch,
        .read_only = false,
        .exposure = ToolExposure::kModelOnly,
        .description =
            "# Tool discovery\n\nSearches over deferred tool metadata with "
            "BM25 and exposes matching tools for the next model call.\n\nSome "
            "of the tools, such as tools of MCP servers, may not have been "
            "provided to you upfront, and you should use this tool "
            "(`tool_search`) to search for the required tools. For MCP tool "
            "discovery, always use `tool_search`.",
        .parameters_schema = kToolSearchSchema,
        .output_summary = "a string",
        .has_output_schema = false,
    },
    ToolSpec{
        .name = "codemode",
        .kind = ToolKind::kCodemode,
        .read_only = false,
        .exposure = ToolExposure::kModelOnly,
        .description =
            "Run JavaScript that calls other tools. The input is raw "
            "JavaScript (not JSON, no code fence), run as an async function "
            "body in a QuickJS sandbox: top-level `await` and `return` work.",
        .parameters_schema = kCodemodeSchema,
        .output_summary = "a string",
        .has_output_schema = false,
    },
};

const ToolSpec* FindTool(std::string_view name) {
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.name == name) {
      return &spec;
    }
  }
  return nullptr;
}

bool IsCoreBuiltinToolName(std::string_view name) {
  for (const std::string_view b : kBuiltinToolNames) {
    if (b == name) {
      return true;
    }
  }
  return false;
}

bool IsMcpToolName(std::string_view name) {
  return name.starts_with("mcp__") || name == "list_mcp_resources" ||
         name == "list_mcp_resource_templates" || name == "read_mcp_resource";
}

struct ReadArgs {
  std::string path{};
  std::optional<std::uint64_t> offset{};
  std::optional<std::uint64_t> limit{};
};
struct WriteArgs {
  std::string path{};
  std::string content{};
};
struct EditPair {
  std::string old_text{};
  std::string new_text{};
};
struct EditArgs {
  std::string path{};
  std::vector<EditPair> edits{};
};
struct BashArgs {
  std::string command{};
  std::optional<double> timeout_seconds{};
};
struct ToolSearchArgs {
  std::string query{};
  std::uint64_t limit{detail::kDefaultToolSearchLimit};
};
struct CodemodeArgs {
  std::string code{};
  CodemodeSourceOptions options{};
};

using ValidatedArgs =
    std::variant<ReadArgs, WriteArgs, EditArgs, BashArgs, detail::GrepParams,
                 detail::FindParams, detail::LsParams, ToolSearchArgs,
                 CodemodeArgs>;

template <typename T>
pike::Result<T> ParseArguments(std::string_view tool,
                               std::string_view arguments) {
  T parsed{};
  const auto ec =
      glz::read<glz::opts{.error_on_unknown_keys = true}>(parsed, arguments);
  if (ec) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool} +
            ": arguments are not valid JSON for the tool schema: " +
            glz::format_error(ec, arguments));
  }
  return parsed;
}

pike::Error MissingRequired(std::string_view tool, std::string_view field) {
  return pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                         std::string{tool} +
                             ": missing required string field '" +
                             std::string{field} + "'");
}

void AppendJsonEscaped(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
}

pike::Result<std::vector<EditPair>> NormalizeEdits(EditWire& wire) {
  const bool has_legacy_camel =
      wire.oldText.has_value() || wire.newText.has_value();
  const bool has_legacy_snake =
      wire.old_text.has_value() || wire.new_text.has_value();
  if (wire.edits.has_value() && (has_legacy_camel || has_legacy_snake)) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "edit: 'edits' cannot be combined with legacy top-level "
                      "oldText/newText fields");
  }

  std::vector<EditPair> edits;
  if (wire.edits.has_value()) {
    edits.reserve(wire.edits->size());
    for (std::size_t i = 0; i < wire.edits->size(); ++i) {
      EditPairWire& entry = (*wire.edits)[i];
      const std::string label = "edits[" + std::to_string(i) + "]";
      if (!entry.oldText.has_value()) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "edit: " + label + ": missing required string field 'oldText'");
      }
      if (!entry.newText.has_value()) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "edit: " + label + ": missing required string field 'newText'");
      }
      if (entry.oldText->empty()) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "edit: " + label + ".oldText must be a non-empty string");
      }
      edits.push_back(EditPair{.old_text = std::move(*entry.oldText),
                               .new_text = std::move(*entry.newText)});
    }
  } else if (has_legacy_camel && has_legacy_snake) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "edit: legacy single-edit fields are ambiguous; use either "
        "oldText/newText or old_text/new_text");
  } else if (has_legacy_camel) {
    if (!wire.oldText.has_value()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "edit: missing required string field 'oldText'");
    }
    if (!wire.newText.has_value()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "edit: missing required string field 'newText'");
    }
    if (wire.oldText->empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "edit: oldText must be a non-empty string");
    }
    edits.push_back(EditPair{.old_text = std::move(*wire.oldText),
                             .new_text = std::move(*wire.newText)});
  } else if (has_legacy_snake) {
    if (!wire.old_text.has_value()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "edit: missing required string field 'old_text'");
    }
    if (!wire.new_text.has_value()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "edit: missing required string field 'new_text'");
    }
    if (wire.old_text->empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "edit: old_text must be a non-empty string");
    }
    edits.push_back(EditPair{.old_text = std::move(*wire.old_text),
                             .new_text = std::move(*wire.new_text)});
  } else {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "edit: missing required array field 'edits' (or a complete legacy "
        "oldText/newText pair)");
  }

  if (edits.empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "edit: edits must contain at least one replacement");
  }
  return edits;
}

// ---- Filesystem helpers -----------------------------------------------------

struct FileIdentity {
  dev_t device{};
  ino_t inode{};
  bool operator==(const FileIdentity&) const = default;
};

FileIdentity IdentityOf(const struct stat& st) noexcept {
  return FileIdentity{.device = st.st_dev, .inode = st.st_ino};
}

bool MatchesIdentity(const struct stat& st,
                     const FileIdentity& identity) noexcept {
  return st.st_dev == identity.device && st.st_ino == identity.inode;
}

pike::Error TargetChanged(std::string_view action, std::string_view path) {
  return pike::MakeError(
      pike::ErrorCode::kInvalidArgument,
      "cannot " + std::string{action} + " '" + std::string{path} +
          "': target changed after authorization (possible symlink swap)");
}

pike::Result<std::optional<FileIdentity>> AuthorizeFileTarget(
    const std::string& resolved, std::string_view display_path) {
  struct stat st{};
  if (::lstat(resolved.c_str(), &st) != 0) {
    if (errno == ENOENT) {
      return std::optional<FileIdentity>{};
    }
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  if (!S_ISREG(st.st_mode)) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot access '" + std::string{display_path} +
                          "': not a regular file");
  }
  return std::optional<FileIdentity>{IdentityOf(st)};
}

pike::Result<int> OpenRegularFile(
    const std::string& path, std::string_view display_path,
    std::optional<FileIdentity> expected_identity = std::nullopt,
    FileIdentity* opened_identity = nullptr) {
  struct stat st{};
  if (::lstat(path.c_str(), &st) != 0) {
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  if (!S_ISREG(st.st_mode)) {
    if (expected_identity.has_value()) {
      return std::unexpected(TargetChanged("open", display_path));
    }
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot open '" + std::string{display_path} + "': not a regular file");
  }
  if (expected_identity.has_value() &&
      !MatchesIdentity(st, *expected_identity)) {
    return std::unexpected(TargetChanged("open", display_path));
  }
  const int fd =
      ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
  if (fd < 0) {
    if (errno == ELOOP) {
      return std::unexpected(TargetChanged("open", display_path));
    }
    return pike::Fail(pike::ErrorCode::kNotFound,
                      "cannot open '" + std::string{display_path} +
                          "': " + std::strerror(errno));
  }
  struct stat opened{};
  if (::fstat(fd, &opened) != 0) {
    const int saved = errno;
    ::close(fd);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + std::string{display_path} +
                          "': " + std::strerror(saved));
  }
  if (!S_ISREG(opened.st_mode)) {
    ::close(fd);
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "cannot open '" + std::string{display_path} + "': not a regular file");
  }
  if (!MatchesIdentity(opened, IdentityOf(st))) {
    ::close(fd);
    return std::unexpected(TargetChanged("open", display_path));
  }
  if (expected_identity.has_value() &&
      !MatchesIdentity(opened, *expected_identity)) {
    ::close(fd);
    return std::unexpected(TargetChanged("open", display_path));
  }
  if (opened_identity != nullptr) {
    *opened_identity = IdentityOf(opened);
  }
  return fd;
}

struct FileSnapshot {
  std::string data{};
  FileIdentity identity{};
};

pike::Result<FileSnapshot> ReadWholeFile(
    const std::string& path, std::size_t max_bytes,
    std::optional<FileIdentity> expected_identity = std::nullopt) {
  FileIdentity opened_identity{};
  PIKE_ASSIGN_OR_RETURN(
      const int fd,
      OpenRegularFile(path, path, expected_identity, &opened_identity));
  std::string data;
  char buffer[16384];
  bool truncated = false;
  for (;;) {
    const ssize_t n = ::read(fd, buffer, sizeof(buffer));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int saved = errno;
      ::close(fd);
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot read '" + path + "': " + std::strerror(saved));
    }
    if (n == 0) {
      break;
    }
    const std::size_t room = max_bytes - std::min(max_bytes, data.size());
    const std::size_t take = std::min(room, static_cast<std::size_t>(n));
    data.append(buffer, take);
    if (take < static_cast<std::size_t>(n)) {
      truncated = true;
      break;
    }
  }
  ::close(fd);
  if (truncated) {
    return pike::Fail(pike::ErrorCode::kToolExecutionFailed,
                      "file '" + path + "' exceeds the readable size limit");
  }
  return FileSnapshot{.data = std::move(data), .identity = opened_identity};
}

pike::Status WriteWholeFile(const std::string& path, std::string_view content,
                            mode_t mode,
                            std::optional<FileIdentity> expected_identity) {
  struct stat before{};
  bool found_regular = false;
  FileIdentity before_identity{};
  if (::lstat(path.c_str(), &before) == 0) {
    if (!S_ISREG(before.st_mode)) {
      if (expected_identity.has_value()) {
        return std::unexpected(TargetChanged("write", path));
      }
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot write '" + path + "': not a regular file");
    }
    found_regular = true;
    before_identity = IdentityOf(before);
    if (expected_identity.has_value() &&
        !(before_identity == *expected_identity)) {
      return std::unexpected(TargetChanged("write", path));
    }
  } else if (errno != ENOENT) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(errno));
  }
  if (expected_identity.has_value() && !found_regular) {
    return std::unexpected(TargetChanged("write", path));
  }

  const int fd =
      ::open(path.c_str(),
             O_WRONLY | O_CREAT | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW, mode);
  if (fd < 0) {
    if (errno == ELOOP) {
      return std::unexpected(TargetChanged("write", path));
    }
    if (errno == ENXIO || errno == EISDIR) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "cannot write '" + path + "': not a regular file");
    }
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "cannot open '" + path + "' for writing: " + std::strerror(errno));
  }
  struct stat opened{};
  if (::fstat(fd, &opened) != 0) {
    const int saved = errno;
    ::close(fd);
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot stat '" + path + "': " + std::strerror(saved));
  }
  if (!S_ISREG(opened.st_mode)) {
    ::close(fd);
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "cannot write '" + path + "': not a regular file");
  }
  const FileIdentity opened_identity = IdentityOf(opened);
  if ((expected_identity.has_value() &&
       !(opened_identity == *expected_identity)) ||
      (found_regular && !(opened_identity == before_identity))) {
    ::close(fd);
    return std::unexpected(TargetChanged("write", path));
  }

  const int flags = ::fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
    (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  }
  if (::ftruncate(fd, 0) != 0) {
    const int saved = errno;
    ::close(fd);
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "cannot truncate '" + path + "': " + std::strerror(saved));
  }
  std::size_t written = 0;
  while (written < content.size()) {
    const ssize_t n =
        ::write(fd, content.data() + written, content.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int saved = errno;
      ::close(fd);
      return pike::Fail(pike::ErrorCode::kIoError,
                        "cannot write '" + path + "': " + std::strerror(saved));
    }
    written += static_cast<std::size_t>(n);
  }
  if (::close(fd) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "cannot close '" + path + "': " + std::strerror(errno));
  }
  return pike::Ok();
}

pike::Status CreateParentDirs(const std::string& path) {
  const std::size_t last_slash = path.find_last_of('/');
  if (last_slash == std::string::npos || last_slash == 0) {
    return pike::Ok();
  }
  std::string prefix = path.substr(0, last_slash);
  for (std::size_t i = 1; i < prefix.size(); ++i) {
    if (prefix[i] != '/') {
      continue;
    }
    const std::string partial = prefix.substr(0, i);
    if (::mkdir(partial.c_str(), 0755) != 0 && errno != EEXIST) {
      return pike::Fail(
          pike::ErrorCode::kIoError,
          "cannot create directory '" + partial + "': " + std::strerror(errno));
    }
  }
  if (::mkdir(prefix.c_str(), 0755) != 0 && errno != EEXIST) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        "cannot create directory '" + prefix + "': " + std::strerror(errno));
  }
  return pike::Ok();
}

struct DynamicEntry {
  pike::ai::ToolSchema schema{};
  ToolExposure exposure{ToolExposure::kDirect};
  std::optional<ToolNamespace> tool_namespace{};
  bool read_only{false};
  std::optional<std::string> output_schema_json{};
  std::function<AsyncToolOp(const ToolCallRequest&,
                            DynamicTool::CompletionCallback)>
      start{};
  std::function<AsyncToolOp(const ToolCallRequest&,
                            DynamicTool::RichCompletionCallback)>
      start_rich{};
};

struct ValidatedCall {
  ToolCallRequest request;
  const ToolSpec* spec{nullptr};
  const DynamicEntry* dynamic{nullptr};
  ValidatedArgs args{ReadArgs{}};
  std::string resolved_path{};
  std::optional<FileIdentity> authorized_identity{};
};

ToolOutcome OkOutcome(const ToolCallRequest& request, std::string content) {
  return ToolOutcome{.tool_call_id = request.id,
                     .name = request.name,
                     .success = true,
                     .content = std::move(content),
                     .error = {}};
}

ToolOutcome FailOutcome(const ToolCallRequest& request, pike::Error error,
                        std::string detail = {}) {
  return ToolOutcome{.tool_call_id = request.id,
                     .name = request.name,
                     .success = false,
                     .content = std::move(detail),
                     .error = std::move(error)};
}

std::string SelectReadLines(const std::string& data, const ReadArgs& args) {
  std::vector<std::size_t> starts;
  starts.push_back(0);
  for (std::size_t i = 0; i < data.size(); ++i) {
    if (data[i] == '\n' && i + 1 < data.size()) {
      starts.push_back(i + 1);
    }
  }

  const std::size_t first = args.offset.value_or(1);
  std::string selected;
  if (first <= starts.size()) {
    std::size_t count = starts.size() - first + 1;
    if (args.limit.has_value()) {
      count = std::min(count, static_cast<std::size_t>(*args.limit));
    }
    const std::size_t begin = starts[first - 1];
    const std::size_t last_line = first - 1 + (count - 1);
    const std::size_t newline = data.find('\n', starts[last_line]);
    const std::size_t end =
        newline == std::string::npos ? data.size() : newline + 1;
    selected = data.substr(begin, end - begin);
  }
  return selected;
}

ToolOutcome FormatReadOutcome(const ToolCallRequest& request,
                              const ReadArgs& args, const std::string& data) {
  const auto bytes = std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(data.data()), data.size()};
  if (const auto mime = detail::DetectSupportedImageMimeType(bytes);
      mime.has_value()) {
    const auto dims = detail::ParseImageDimensions(bytes, *mime);
    const std::string b64 = detail::Base64Encode(bytes);
    const std::string note =
        detail::FormatImageReadNote(*mime, dims, data.size(), true);

    ToolOutcome outcome = OkOutcome(request, note);
    outcome.content_blocks.push_back(pike::ai::TextBlock{.text = note});
    outcome.content_blocks.push_back(
        pike::ai::ImageBlock{.data = b64, .mime_type = *mime});

    std::string structured = "{\"type\":\"image\",\"data\":";
    AppendJsonEscaped(structured, b64);
    structured += ",\"mimeType\":";
    AppendJsonEscaped(structured, *mime);
    structured += ",\"note\":";
    AppendJsonEscaped(structured, note);
    structured.push_back('}');
    outcome.structured_json = std::move(structured);
    return outcome;
  }

  std::string selected = SelectReadLines(data, args);
  std::string structured;
  AppendJsonEscaped(structured, selected);
  ToolOutcome outcome = OkOutcome(request, std::move(selected));
  outcome.structured_json = std::move(structured);
  return outcome;
}

ToolOutcome ExecuteRead(const ToolCallRequest& request, const ReadArgs& args,
                        const std::string& resolved, std::size_t max_read_bytes,
                        std::optional<FileIdentity> authorized_identity) {
  auto snapshot = ReadWholeFile(resolved, max_read_bytes, authorized_identity);
  if (!snapshot.has_value()) {
    return FailOutcome(request, std::move(snapshot.error()));
  }
  return FormatReadOutcome(request, args, snapshot->data);
}

struct ReadTask {
  const ValidatedCall* call{nullptr};
  std::size_t outcome_index{0};
  int fd{-1};
  std::string data{};
  bool truncated{false};
  std::optional<pike::Error> error{};
  pike::OpId timer{0};
  bool done{false};
};

struct ReadGroupState : std::enable_shared_from_this<ReadGroupState> {
  static constexpr std::size_t kReadChunkBytes = std::size_t{16} * 1024;

  pike::EventLoop& loop;
  pike::ProcDriver& procs;
  const ToolPipeline::Config& config;
  std::vector<ToolOutcome>& outcomes;
  std::function<void()> on_done{};
  std::vector<std::shared_ptr<ReadTask>> tasks{};
  std::vector<std::function<void()>> search_cancels{};
  std::size_t remaining{0};
  bool finished{false};

  ReadGroupState(pike::EventLoop& loop_ref, pike::ProcDriver& procs_ref,
                 const ToolPipeline::Config& cfg,
                 std::vector<ToolOutcome>& outcomes_ref,
                 std::function<void()> done_cb)
      : loop(loop_ref),
        procs(procs_ref),
        config(cfg),
        outcomes(outcomes_ref),
        on_done(std::move(done_cb)) {}

  void Notify(const ToolCallRequest& request,
              ToolPipeline::ExecutionPhase phase) const {
    if (config.observer) {
      config.observer(request, phase);
    }
  }

  void ScheduleNext(const std::shared_ptr<ReadTask>& task) {
    auto self = shared_from_this();
    task->timer =
        loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{0}, [self, task] {
          task->timer = 0;
          self->Advance(task);
        });
  }

  void MaybeFinishGroup() {
    if (finished || remaining != 0) {
      return;
    }
    finished = true;
    auto cb = std::move(on_done);
    if (cb) {
      cb();
    }
  }

  void CompleteOne() {
    if (remaining > 0) {
      --remaining;
    }
    MaybeFinishGroup();
  }

  void Finish(const std::shared_ptr<ReadTask>& task) {
    if (task->done) {
      return;
    }
    task->done = true;
    if (task->timer != 0) {
      (void)loop.CancelTimer(task->timer);
      task->timer = 0;
    }
    if (task->fd >= 0) {
      ::close(task->fd);
      task->fd = -1;
    }
    const ValidatedCall& call = *task->call;
    const ReadArgs& args = std::get<ReadArgs>(call.args);
    if (task->error.has_value()) {
      outcomes[task->outcome_index] = FailOutcome(call.request, *task->error);
    } else if (task->truncated) {
      outcomes[task->outcome_index] =
          FailOutcome(call.request,
                      pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                      "file '" + args.path +
                                          "' exceeds the readable size limit"));
    } else {
      outcomes[task->outcome_index] =
          FormatReadOutcome(call.request, args, task->data);
    }
    Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    CompleteOne();
  }

  void CancelAll() {
    if (finished) {
      return;
    }
    finished = true;
    for (auto& cancel_fn : search_cancels) {
      if (cancel_fn) {
        auto fn = std::move(cancel_fn);
        fn();
      }
    }
    search_cancels.clear();
    for (const auto& task : tasks) {
      if (task->done) {
        continue;
      }
      task->done = true;
      if (task->timer != 0) {
        (void)loop.CancelTimer(task->timer);
        task->timer = 0;
      }
      if (task->fd >= 0) {
        ::close(task->fd);
        task->fd = -1;
      }
      outcomes[task->outcome_index] = FailOutcome(
          task->call->request,
          pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"));
      Notify(task->call->request, ToolPipeline::ExecutionPhase::kFinished);
    }
    remaining = 0;
    auto cb = std::move(on_done);
    if (cb) {
      cb();
    }
  }

  void Advance(const std::shared_ptr<ReadTask>& task) {
    if (task->done || finished) {
      return;
    }
    const ValidatedCall& call = *task->call;
    const ReadArgs& args = std::get<ReadArgs>(call.args);
    const std::size_t cap = config.max_read_bytes;
    if (task->data.size() > cap) {
      task->truncated = true;
      Finish(task);
      return;
    }
    const std::size_t room =
        std::min<std::size_t>(kReadChunkBytes, cap + 1 - task->data.size());
    char buffer[kReadChunkBytes];
    const ssize_t n = ::read(task->fd, buffer, room);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        ScheduleNext(task);
        return;
      }
      task->error = pike::MakeError(
          pike::ErrorCode::kIoError,
          "cannot read '" + args.path + "': " + std::strerror(errno));
      Finish(task);
      return;
    }
    if (n == 0) {
      if (task->data.size() > cap) {
        task->truncated = true;
      }
      Finish(task);
      return;
    }
    task->data.append(buffer, static_cast<std::size_t>(n));
    if (config.output_observer) {
      config.output_observer(ToolOutputChunk{
          .tool_call_id = call.request.id,
          .tool_name = call.request.name,
          .stream = ToolOutputStream::kStdout,
          .text = std::string{buffer, static_cast<std::size_t>(n)},
      });
    }
    if (task->data.size() > cap) {
      task->truncated = true;
      Finish(task);
      return;
    }
    ScheduleNext(task);
  }
};

std::function<void()> StartReadGroup(
    pike::EventLoop& loop, pike::ProcDriver& procs,
    const ToolPipeline::Config& config,
    const std::vector<std::optional<ValidatedCall>>& validated,
    std::span<const std::size_t> indices, std::vector<ToolOutcome>& outcomes,
    std::function<void()> on_done) {
  if (indices.empty()) {
    if (on_done) {
      on_done();
    }
    return {};
  }

  auto state = std::make_shared<ReadGroupState>(loop, procs, config, outcomes,
                                                std::move(on_done));
  for (const std::size_t index : indices) {
    if (validated[index].has_value()) {
      ++state->remaining;
    }
  }
  if (state->remaining == 0) {
    state->MaybeFinishGroup();
    return {};
  }

  for (const std::size_t index : indices) {
    const std::optional<ValidatedCall>& slot = validated[index];
    if (!slot.has_value()) {
      continue;
    }
    const ValidatedCall& call = *slot;
    if (call.spec->kind == ToolKind::kRead) {
      auto task = std::make_shared<ReadTask>();
      task->call = &call;
      task->outcome_index = index;
      state->tasks.push_back(task);
      const ReadArgs& args = std::get<ReadArgs>(call.args);
      state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
      const pike::Result<int> opened = OpenRegularFile(
          call.resolved_path, args.path, call.authorized_identity);
      if (!opened.has_value()) {
        task->error = opened.error();
        state->Finish(task);
        continue;
      }
      task->fd = *opened;
      state->ScheduleNext(task);
    } else if (call.spec->kind == ToolKind::kLs) {
      state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
      const auto& args = std::get<detail::LsParams>(call.args);
      auto res = detail::ExecuteLs(call.resolved_path, args.limit);
      outcomes[index] = res.has_value()
                            ? OkOutcome(call.request, std::move(*res))
                            : FailOutcome(call.request, std::move(res.error()));
      state->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
      state->CompleteOne();
    } else if (call.spec->kind == ToolKind::kGrep) {
      state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
      const auto& args = std::get<detail::GrepParams>(call.args);
      auto done_flag = std::make_shared<bool>(false);
      detail::SearchOpHandle op = detail::StartGrep(
          loop, procs, args, call.resolved_path,
          [state, index, req = call.request,
           done_flag](pike::Result<std::string> res) {
            if (*done_flag || state->finished) {
              return;
            }
            *done_flag = true;
            state->outcomes[index] =
                res.has_value() ? OkOutcome(req, std::move(*res))
                                : FailOutcome(req, std::move(res.error()));
            state->Notify(req, ToolPipeline::ExecutionPhase::kFinished);
            state->CompleteOne();
          });
      if (!*done_flag) {
        state->search_cancels.push_back(
            [state, index, req = call.request, done_flag,
             cancel = std::move(op.cancel)]() mutable {
              if (*done_flag) return;
              *done_flag = true;
              if (cancel) cancel();
              state->outcomes[index] =
                  FailOutcome(req, pike::MakeError(pike::ErrorCode::kCancelled,
                                                   "Operation aborted"));
              state->Notify(req, ToolPipeline::ExecutionPhase::kFinished);
            });
      }
    } else if (call.spec->kind == ToolKind::kFind) {
      state->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
      const auto& args = std::get<detail::FindParams>(call.args);
      auto done_flag = std::make_shared<bool>(false);
      detail::SearchOpHandle op = detail::StartFind(
          loop, procs, args, call.resolved_path,
          [state, index, req = call.request,
           done_flag](pike::Result<std::string> res) {
            if (*done_flag || state->finished) {
              return;
            }
            *done_flag = true;
            state->outcomes[index] =
                res.has_value() ? OkOutcome(req, std::move(*res))
                                : FailOutcome(req, std::move(res.error()));
            state->Notify(req, ToolPipeline::ExecutionPhase::kFinished);
            state->CompleteOne();
          });
      if (!*done_flag) {
        state->search_cancels.push_back(
            [state, index, req = call.request, done_flag,
             cancel = std::move(op.cancel)]() mutable {
              if (*done_flag) return;
              *done_flag = true;
              if (cancel) cancel();
              state->outcomes[index] =
                  FailOutcome(req, pike::MakeError(pike::ErrorCode::kCancelled,
                                                   "Operation aborted"));
              state->Notify(req, ToolPipeline::ExecutionPhase::kFinished);
            });
      }
    }
  }

  return [state]() { state->CancelAll(); };
}

ToolOutcome ExecuteWrite(const ToolCallRequest& request, const WriteArgs& args,
                         const std::string& resolved,
                         std::optional<FileIdentity> authorized_identity) {
  if (const pike::Status st = CreateParentDirs(resolved); !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  if (const pike::Status st =
          WriteWholeFile(resolved, args.content, 0644, authorized_identity);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  return OkOutcome(request, "wrote " + std::to_string(args.content.size()) +
                                " bytes to " + args.path);
}

ToolOutcome ExecuteEdit(const ToolCallRequest& request, const EditArgs& args,
                        const std::string& resolved, std::size_t max_read_bytes,
                        std::optional<FileIdentity> authorized_identity) {
  auto snapshot = ReadWholeFile(resolved, max_read_bytes, authorized_identity);
  if (!snapshot.has_value()) {
    return FailOutcome(request, std::move(snapshot.error()));
  }
  const std::string& data = snapshot->data;

  struct Match {
    std::size_t index{0};
    std::size_t length{0};
    std::size_t edit_index{0};
    const EditPair* edit{nullptr};
  };
  std::vector<Match> matches;
  matches.reserve(args.edits.size());
  for (std::size_t i = 0; i < args.edits.size(); ++i) {
    const EditPair& edit = args.edits[i];
    std::size_t occurrences = 0;
    std::size_t first = std::string::npos;
    std::size_t position = 0;
    while ((position = data.find(edit.old_text, position)) !=
           std::string::npos) {
      if (occurrences == 0) {
        first = position;
      }
      ++occurrences;
      position += edit.old_text.size();
    }
    const std::string label = "edits[" + std::to_string(i) + "].oldText";
    if (occurrences == 0) {
      return FailOutcome(
          request,
          pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                          "edit: " + label + " matched 0 locations in '" +
                              args.path + "' (must match exactly 1)"),
          label + " must match exactly one location, matched 0");
    }
    if (occurrences > 1) {
      return FailOutcome(
          request,
          pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                          "edit: " + label + " matched " +
                              std::to_string(occurrences) + " locations in '" +
                              args.path + "' (must match exactly 1)"),
          label + " must match exactly one location");
    }
    matches.push_back(Match{.index = first,
                            .length = edit.old_text.size(),
                            .edit_index = i,
                            .edit = &edit});
  }

  std::sort(
      matches.begin(), matches.end(),
      [](const Match& lhs, const Match& rhs) { return lhs.index < rhs.index; });
  for (std::size_t i = 1; i < matches.size(); ++i) {
    const Match& previous = matches[i - 1];
    const Match& current = matches[i];
    if (previous.index + previous.length > current.index) {
      return FailOutcome(
          request,
          pike::MakeError(
              pike::ErrorCode::kToolExecutionFailed,
              "edit: edits[" + std::to_string(previous.edit_index) +
                  "] and edits[" + std::to_string(current.edit_index) +
                  "] overlap in '" + args.path +
                  "'; merge them into one edit or target disjoint regions"));
    }
  }

  std::string updated = data;
  for (auto it = matches.rbegin(); it != matches.rend(); ++it) {
    updated.replace(it->index, it->length, it->edit->new_text);
  }
  if (const pike::Status st =
          WriteWholeFile(resolved, updated, 0644, snapshot->identity);
      !st.has_value()) {
    return FailOutcome(request, st.error());
  }
  if (matches.size() == 1) {
    return OkOutcome(request, "edited " + args.path);
  }
  return OkOutcome(request, "edited " + args.path + " (" +
                                std::to_string(matches.size()) + " edits)");
}

void ApplyBashSessionEnv(pike::ProcDriver::SpawnConfig& spawn,
                         const BashSessionEnv& env) {
  spawn.env_unset = {
      "PIKE_SESSION_ID",      "PIKE_SESSION_FILE", "PIKE_MODEL",
      "PIKE_REASONING_LEVEL", "PIKE_PROVIDER",
  };
  if (!env.session_id.empty()) {
    spawn.env_set.emplace_back("PIKE_SESSION_ID", env.session_id);
  }
  if (!env.session_file.empty()) {
    spawn.env_set.emplace_back("PIKE_SESSION_FILE", env.session_file);
  }
  if (!env.model.empty()) {
    spawn.env_set.emplace_back("PIKE_MODEL", env.model);
  }
  if (!env.reasoning_level.empty()) {
    spawn.env_set.emplace_back("PIKE_REASONING_LEVEL", env.reasoning_level);
  }
  if (!env.provider.empty()) {
    spawn.env_set.emplace_back("PIKE_PROVIDER", env.provider);
  }
}

ToolOutcome BashOutcome(const ToolCallRequest& request,
                        const pike::ProcDriver::Outcome& final,
                        pike::EventLoop::Milliseconds timeout,
                        double wall_time_seconds) {
  std::string combined = final.stdout_data;
  if (!final.stderr_data.empty()) {
    if (!combined.empty() && combined.back() != '\n') {
      combined += '\n';
    }
    combined += final.stderr_data;
  }

  std::string content = "exit_code=" + std::to_string(final.exit_code) + "\n";
  content += final.stdout_data;
  if (!final.stderr_data.empty()) {
    if (final.stdout_data.empty() || final.stdout_data.back() != '\n') {
      content += '\n';
    }
    content += "[stderr]\n";
    content += final.stderr_data;
  }
  const bool truncated = final.stdout_truncated || final.stderr_truncated;
  if (truncated) {
    content += "\n[output truncated]\n";
  }

  auto build_structured = [&](int code) -> std::string {
    std::string j = "{\"output\":";
    AppendJsonEscaped(j, combined);
    j += ",\"truncated\":";
    j += truncated ? "true" : "false";
    j += ",\"exit_code\":";
    j += std::to_string(code);
    j += ",\"wall_time_seconds\":";
    j += std::format("{:.1f}", wall_time_seconds);
    j.push_back('}');
    return j;
  };

  switch (final.reason) {
    case pike::ProcDriver::ExitReason::kExited: {
      if (final.exit_code == 0) {
        ToolOutcome ok = OkOutcome(request, std::move(content));
        ok.structured_json = build_structured(0);
        return ok;
      }
      ToolOutcome fail =
          FailOutcome(request,
                      pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                                      "bash: command exited with exit_code=" +
                                          std::to_string(final.exit_code)),
                      std::move(content));
      fail.structured_json = build_structured(final.exit_code);
      return fail;
    }
    case pike::ProcDriver::ExitReason::kSignaled:
      return FailOutcome(request,
                         pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                                         "bash: command terminated by signal " +
                                             std::to_string(final.term_signal)),
                         std::move(content));
    case pike::ProcDriver::ExitReason::kTimeout:
      return FailOutcome(
          request,
          pike::MakeError(
              pike::ErrorCode::kTimeout,
              std::format("bash: command timed out after {:.3g} seconds",
                          static_cast<double>(timeout.count()) / 1000.0)),
          std::move(content));
    case pike::ProcDriver::ExitReason::kCancelled:
      return FailOutcome(
          request,
          pike::MakeError(pike::ErrorCode::kCancelled, "Operation aborted"),
          std::move(content));
  }
  return FailOutcome(request, pike::MakeError(pike::ErrorCode::kInternal,
                                              "bash: unreachable exit reason"));
}

pike::EventLoop::Milliseconds BashTimeout(const BashArgs& args,
                                          const ToolPipeline::Config& config) {
  if (args.timeout_seconds.has_value()) {
    const auto ms =
        static_cast<std::int64_t>(std::llround(*args.timeout_seconds * 1000.0));
    return pike::EventLoop::Milliseconds{std::max<std::int64_t>(1, ms)};
  }
  return config.bash_default_timeout;
}

std::string ImageExtensionForMime(std::string_view mime) {
  if (mime == "image/png") return ".png";
  if (mime == "image/jpeg") return ".jpg";
  if (mime == "image/gif") return ".gif";
  if (mime == "image/webp") return ".webp";
  return ".bin";
}

std::string SerializeStoreDeltaJson(const CodemodeStoreWrites& writes) {
  std::string out = "{\"set\":{";
  for (std::size_t i = 0; i < writes.set_json.size(); ++i) {
    if (i > 0) out.push_back(',');
    AppendJsonEscaped(out, writes.set_json[i].first);
    out.push_back(':');
    out += writes.set_json[i].second;
  }
  out += "},\"delete\":[";
  for (std::size_t i = 0; i < writes.deleted_keys.size(); ++i) {
    if (i > 0) out.push_back(',');
    AppendJsonEscaped(out, writes.deleted_keys[i]);
  }
  out += "]}";
  return out;
}

ToolOutcome FormatCodemodeSuccess(const ToolCallRequest& request,
                                  const CodemodeArgs& args,
                                  const ToolPipeline::Config& config,
                                  CodemodeResult&& res, double wall_seconds) {
  std::vector<CodemodeOutputItem> items = std::move(res.output);
  if (res.has_value) {
    items.push_back(CodemodeOutputItem{
        .kind = CodemodeOutputItem::Kind::kText,
        .text = std::move(res.value),
    });
  }

  std::size_t total_text_items = 0;
  for (const CodemodeOutputItem& it : items) {
    if (it.kind == CodemodeOutputItem::Kind::kText) {
      ++total_text_items;
    }
  }

  std::vector<std::string> text_parts;
  std::vector<std::string> console_lines;
  std::vector<pike::ai::ImageBlock> images;
  std::size_t text_idx = 0;
  for (const CodemodeOutputItem& it : items) {
    if (it.kind == CodemodeOutputItem::Kind::kImage) {
      images.push_back(pike::ai::ImageBlock{
          .data = it.image_data,
          .mime_type = it.image_mime_type,
      });
    } else if (it.kind == CodemodeOutputItem::Kind::kConsole) {
      console_lines.push_back(it.text);
    } else {
      ++text_idx;
      if (total_text_items > 1) {
        text_parts.push_back("==> text " + std::to_string(text_idx) + "/" +
                             std::to_string(total_text_items) + " <==\n" +
                             it.text);
      } else {
        text_parts.push_back(it.text);
      }
    }
  }
  if (!console_lines.empty()) {
    std::string block = "<console_output>\n";
    for (std::size_t i = 0; i < console_lines.size(); ++i) {
      if (i > 0) block.push_back('\n');
      block += console_lines[i];
    }
    block += "\n</console_output>";
    text_parts.push_back(std::move(block));
  }

  std::string combined_text;
  for (std::size_t i = 0; i < text_parts.size(); ++i) {
    if (i > 0 && !combined_text.empty() && combined_text.back() != '\n') {
      combined_text.push_back('\n');
    }
    combined_text += text_parts[i];
  }

  // Apply max_output_tokens budget (pi default 10,000 tokens -> 40,000 chars)
  // AND config.codemode_max_output_bytes ceiling.
  const std::size_t max_tokens =
      args.options.max_output_tokens.value_or(kDefaultCodemodeMaxOutputTokens);
  const std::size_t token_budget_chars =
      max_tokens <= (std::numeric_limits<std::size_t>::max() / kCharsPerToken)
          ? max_tokens * kCharsPerToken
          : std::numeric_limits<std::size_t>::max();
  const std::size_t char_budget =
      std::min(token_budget_chars, config.codemode_max_output_bytes);

  if (!combined_text.empty() && combined_text.size() > char_budget) {
    const std::size_t orig_tokens =
        (combined_text.size() + kCharsPerToken - 1) / kCharsPerToken;
    const std::size_t line_count =
        static_cast<std::size_t>(
            std::count(combined_text.begin(), combined_text.end(), '\n')) +
        1;
    const std::size_t head_chars = char_budget / 2;
    const std::size_t tail_chars = char_budget - head_chars;
    const std::size_t removed_chars =
        combined_text.size() - head_chars - tail_chars;
    const std::size_t removed_tokens =
        (removed_chars + kCharsPerToken - 1) / kCharsPerToken;
    const std::string head = combined_text.substr(0, head_chars);
    const std::string tail =
        tail_chars > 0 ? combined_text.substr(combined_text.size() - tail_chars)
                       : std::string{};
    const auto spilled =
        detail::WriteTempOutputFile("pike-codemode", ".txt", combined_text);
    std::string truncated =
        "Warning: truncated output (original token count: " +
        std::to_string(orig_tokens) +
        ")\nTotal output lines: " + std::to_string(line_count) + "\n\n" + head +
        "..." + std::to_string(removed_tokens) + " tokens truncated..." + tail;
    if (spilled.has_value()) {
      truncated += "\n\n[Full output: " + *spilled +
                   " (read with offset/limit)]\n[output truncated]\n";
    } else {
      truncated += "\n\n[output truncated]\n";
    }
    combined_text = std::move(truncated);
  }

  const std::string header = std::format(
      "Script completed\nWall time {:.1f} seconds\nOutput:\n", wall_seconds);
  std::string full_text = header + combined_text;

  ToolOutcome outcome = OkOutcome(request, {});
  if (!images.empty()) {
    outcome.content_blocks.push_back(pike::ai::TextBlock{.text = full_text});
    for (const pike::ai::ImageBlock& img : images) {
      std::string label;
      const auto decoded = detail::Base64Decode(img.data);
      if (decoded.has_value()) {
        const std::string ext = ImageExtensionForMime(img.mime_type);
        const auto saved =
            detail::WriteTempOutputFile("pike-codemode", ext, *decoded);
        const std::string kind =
            img.mime_type + ", " + detail::FormatSize(decoded->size());
        if (saved.has_value()) {
          label = "[Image saved to " + *saved + " (" + kind + ")]";
        } else {
          label = "[Image (" + kind +
                  ") could not be saved: " + saved.error().message + "]";
        }
      } else {
        label = "[Image (" + img.mime_type + ")]";
      }
      if (!full_text.empty() && full_text.back() != '\n') {
        full_text.push_back('\n');
      }
      full_text += label;
      outcome.content_blocks.push_back(pike::ai::TextBlock{.text = label});
      outcome.content_blocks.push_back(img);
    }
  }
  outcome.content = std::move(full_text);
  if (!res.store_writes.Empty()) {
    outcome.codemode_store_delta_json =
        SerializeStoreDeltaJson(res.store_writes);
  }
  return outcome;
}

CodemodeHostOutcome ToHostOutcome(ToolOutcome outcome, bool prefer_structured) {
  const bool use_structured =
      prefer_structured && outcome.structured_json.has_value();
  return CodemodeHostOutcome{
      .success = outcome.success,
      .content = std::move(outcome.content),
      .structured_json =
          use_structured ? std::move(*outcome.structured_json) : std::string{},
      .has_structured_json = use_structured,
      .error = std::move(outcome.error),
  };
}

// Renders a compact tool declaration for Codemode description / ALL_TOOLS /
// describeTool().
std::string RenderToolDeclaration(std::string_view name,
                                  std::string_view description,
                                  std::string_view parameters_json,
                                  std::string_view output_summary) {
  const std::string id = detail::ToCodemodeIdentifier(name);
  std::string out = "tools." + id + "(args) -> Promise<" +
                    std::string{output_summary} + ">\n";
  if (!description.empty()) {
    out.append(description.data(), description.size());
    out.push_back('\n');
  }
  if (!parameters_json.empty()) {
    out += "Parameters: ";
    out.append(parameters_json.data(), parameters_json.size());
  }
  return out;
}

std::string FirstLine(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r' || text.front() == '\n')) {
    text.remove_prefix(1);
  }
  const std::size_t nl = text.find('\n');
  std::string_view line =
      nl == std::string_view::npos ? text : text.substr(0, nl);
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  return std::string{line};
}

}  // namespace

struct ToolPipeline::Impl {
  Impl(pike::EventLoop& loop_ref, Config cfg)
      : loop(loop_ref),
        config(std::move(cfg)),
        procs(loop_ref),
        selection(config.selection),
        bash_session_env(config.bash_session_env) {
    if (config.workspace_root.empty()) {
      config_error = pike::MakeError(pike::ErrorCode::kInvalidArgument,
                                     "tool pipeline requires a workspace_root");
    } else {
      char resolved[PATH_MAX];
      if (::realpath(config.workspace_root.c_str(), resolved) == nullptr) {
        config_error = pike::MakeError(
            pike::ErrorCode::kInvalidArgument,
            "workspace_root '" + config.workspace_root +
                "' is not an existing directory: " + std::strerror(errno));
      } else {
        config.workspace_root = resolved;
      }
    }

    if (!config.initial_active_tools.empty()) {
      SetActiveTools(config.initial_active_tools);
    } else {
      RecomputeActiveTools();
    }

    CodemodeSandboxConfig sandbox_config;
    sandbox_config.memory_limit_bytes = config.codemode_memory_limit_bytes;
    sandbox_config.wall_clock_timeout = config.codemode_default_timeout;
    sandbox_config.host_invoker = [this](const CodemodeHostCall& call,
                                         CodemodeHostCallback complete) {
      return StartHostCall(call, std::move(complete));
    };
    sandbox =
        std::make_unique<CodemodeSandbox>(loop, std::move(sandbox_config));
  }

  ~Impl() {
    *alive = false;
    const auto jobs = host_jobs;
    for (const auto& job : jobs) {
      CancelHostJob(job);
    }
  }

  const DynamicEntry* FindDynamic(std::string_view name) const {
    for (const std::unique_ptr<DynamicEntry>& entry : dynamic_tools) {
      if (entry->schema.name == name) {
        return entry.get();
      }
    }
    return nullptr;
  }

  DynamicEntry* FindDynamicMutable(std::string_view name) {
    for (const std::unique_ptr<DynamicEntry>& entry : dynamic_tools) {
      if (entry->schema.name == name) {
        return entry.get();
      }
    }
    return nullptr;
  }

  bool IsExcludedBySelection(std::string_view name) const {
    for (const std::string& pattern : selection.exclude_tools) {
      if (detail::MatchesToolPattern(pattern, name)) {
        return true;
      }
    }
    return false;
  }

  bool HasRegisteredTool(std::string_view name) const {
    return FindTool(name) != nullptr || FindDynamic(name) != nullptr;
  }

  void SetActiveTools(std::vector<std::string> names) {
    active_tools.clear();
    promoted_tools.clear();
    std::unordered_set<std::string> seen;
    for (std::string& name : names) {
      if (!HasRegisteredTool(name)) {
        continue;
      }
      if (const DynamicEntry* dyn = FindDynamic(name);
          dyn != nullptr && dyn->exposure == ToolExposure::kHidden) {
        continue;
      }
      if (seen.insert(name).second) {
        active_tools.push_back(std::move(name));
      }
    }
  }

  void SyncPromotedTools(std::span<const std::string> names) {
    std::unordered_set<std::string> desired(names.begin(), names.end());
    active_tools.erase(std::remove_if(active_tools.begin(), active_tools.end(),
                                      [&](const std::string& name) {
                                        return promoted_tools.contains(name) &&
                                               !desired.contains(name);
                                      }),
                       active_tools.end());
    std::unordered_set<std::string> next_promoted;
    for (const std::string& name : promoted_tools) {
      if (desired.contains(name)) {
        next_promoted.insert(name);
      }
    }
    std::unordered_set<std::string> existing(active_tools.begin(),
                                             active_tools.end());
    for (const std::string& name : names) {
      if (existing.contains(name)) {
        continue;
      }
      if (FindTool(name) != nullptr) {
        active_tools.push_back(name);
        existing.insert(name);
        next_promoted.insert(name);
      } else if (const DynamicEntry* dyn = FindDynamic(name);
                 dyn != nullptr && dyn->exposure != ToolExposure::kHidden) {
        active_tools.push_back(name);
        existing.insert(name);
        next_promoted.insert(name);
      }
    }
    promoted_tools = std::move(next_promoted);
  }

  std::vector<pike::ai::ToolSchema> ActivateTools(
      std::span<const std::string> names) {
    std::vector<pike::ai::ToolSchema> added;
    std::unordered_set<std::string> existing(active_tools.begin(),
                                             active_tools.end());
    for (const std::string& name : names) {
      if (existing.contains(name)) {
        continue;
      }
      if (const ToolSpec* spec = FindTool(name)) {
        active_tools.push_back(name);
        existing.insert(name);
        added.push_back(pike::ai::ToolSchema{
            .name = std::string{spec->name},
            .description = std::string{spec->description},
            .parameters_json = std::string{spec->parameters_schema},
        });
      } else if (const DynamicEntry* dyn = FindDynamic(name)) {
        if (dyn->exposure == ToolExposure::kHidden) {
          continue;
        }
        active_tools.push_back(name);
        existing.insert(name);
        added.push_back(dyn->schema);
      }
    }
    if (!added.empty() && config.tools_activated_observer) {
      config.tools_activated_observer(added);
    }
    return added;
  }

  void RecomputeActiveTools() {
    if (selection.no_tools) {
      active_tools.clear();
      return;
    }

    // 1. Base built-in defaults (`read`, `bash`, `edit`, `write`) or
    // `settings.json` `defaultTools`.
    std::vector<std::string> base;
    if (!selection.no_builtin_tools) {
      if (selection.settings_default_tools.has_value()) {
        base = pike::config::ResolveDefaultTools(
            *selection.settings_default_tools);
      } else {
        for (const std::string_view name : kDefaultActiveTools) {
          base.emplace_back(name);
        }
      }
    }

    // 2. Include direct dynamic (MCP) tools by default.
    std::vector<std::string> direct_dynamic;
    for (const std::unique_ptr<DynamicEntry>& entry : dynamic_tools) {
      if (entry->exposure == ToolExposure::kDirect) {
        direct_dynamic.push_back(entry->schema.name);
      }
    }

    std::vector<std::string> result;
    if (selection.cli_tools.has_value() && !selection.cli_tools->empty()) {
      const auto& cli = *selection.cli_tools;
      const bool all_modifiers = std::all_of(
          cli.begin(), cli.end(),
          [](const std::string& e) { return pike::config::IsToolModifier(e); });
      if (all_modifiers) {
        result = base;
        for (const std::string& d : direct_dynamic) {
          result.push_back(d);
        }
        result = pike::config::ApplyToolModifiers(result, cli);
      } else {
        // Allowlist with `*` glob support. Keeps direct MCP tools unless an
        // entry starts with `mcp__` (matching pi's --tools help contract).
        const bool mentions_mcp = std::any_of(
            cli.begin(), cli.end(),
            [](const std::string& e) { return e.starts_with("mcp__"); });
        auto matches_any = [&](std::string_view candidate) {
          for (const std::string& entry : cli) {
            if (!pike::config::IsToolModifier(entry) &&
                detail::MatchesToolPattern(entry, candidate)) {
              return true;
            }
          }
          return false;
        };
        for (const ToolSpec& spec : kToolSpecs) {
          if (selection.no_builtin_tools && IsCoreBuiltinToolName(spec.name)) {
            continue;
          }
          if (matches_any(spec.name)) {
            result.emplace_back(spec.name);
          }
        }
        for (const std::unique_ptr<DynamicEntry>& entry : dynamic_tools) {
          if (entry->exposure == ToolExposure::kHidden) {
            continue;
          }
          if (matches_any(entry->schema.name)) {
            result.push_back(entry->schema.name);
          } else if (!mentions_mcp &&
                     entry->exposure == ToolExposure::kDirect &&
                     IsMcpToolName(entry->schema.name)) {
            result.push_back(entry->schema.name);
          }
        }
        result = pike::config::ApplyToolModifiers(result, cli);
      }
    } else {
      result = std::move(base);
      for (const std::string& d : direct_dynamic) {
        result.push_back(d);
      }
    }

    // 3. Apply `--exclude-tools` denylist across all tools.
    result.erase(std::remove_if(result.begin(), result.end(),
                                [this](const std::string& name) {
                                  return IsExcludedBySelection(name);
                                }),
                 result.end());

    SetActiveTools(std::move(result));
  }

  void ApplyMcpAutoActivation(bool has_codemode_mcp, bool has_deferred_mcp,
                              bool auto_enable_codemode) {
    if (selection.no_tools) {
      return;
    }
    std::vector<std::string> to_activate;
    if (has_codemode_mcp && auto_enable_codemode &&
        !IsExcludedBySelection("codemode")) {
      to_activate.push_back("codemode");
    }
    if (has_deferred_mcp && !IsExcludedBySelection("tool_search")) {
      to_activate.push_back("tool_search");
    }
    if (!to_activate.empty()) {
      (void)ActivateTools(to_activate);
    }
  }

  bool IsActiveTool(std::string_view name) const {
    return std::any_of(active_tools.begin(), active_tools.end(),
                       [name](const std::string& n) { return n == name; });
  }

  std::vector<CodemodeToolDescriptor> BuildCodemodeCallableTools() const {
    std::vector<CodemodeToolDescriptor> out;
    for (const ToolSpec& spec : kToolSpecs) {
      if (spec.exposure == ToolExposure::kModelOnly ||
          spec.exposure == ToolExposure::kHidden) {
        continue;
      }
      // Core built-in tools are callable from codemode if active (or when
      // codemode itself runs directly in tests). Keep active built-ins plus
      // non-hidden dynamic tools callable; if no built-ins are active due to
      // --no-builtin-tools, omit them.
      if (selection.no_builtin_tools && IsCoreBuiltinToolName(spec.name)) {
        continue;
      }
      if (IsExcludedBySelection(spec.name)) {
        continue;
      }
      const std::string id = detail::ToCodemodeIdentifier(spec.name);
      out.push_back(CodemodeToolDescriptor{
          .name = std::string{spec.name},
          .js_name = id,
          .description = std::string{spec.description},
          .declaration = RenderToolDeclaration(spec.name, spec.description,
                                               spec.parameters_schema,
                                               spec.output_summary),
          .parameters_json = std::string{spec.parameters_schema},
          .has_output_schema = spec.has_output_schema,
      });
    }
    for (const std::unique_ptr<DynamicEntry>& entry : dynamic_tools) {
      if (entry->exposure == ToolExposure::kHidden ||
          entry->exposure == ToolExposure::kModelOnly) {
        continue;
      }
      if (IsExcludedBySelection(entry->schema.name)) {
        continue;
      }
      const std::string id = detail::ToCodemodeIdentifier(entry->schema.name);
      const std::string output_summary =
          entry->output_schema_json.has_value() ? "object" : "a string";
      CodemodeToolDescriptor desc{
          .name = entry->schema.name,
          .js_name = id,
          .description = entry->schema.description,
          .declaration = RenderToolDeclaration(
              entry->schema.name, entry->schema.description,
              entry->schema.parameters_json, output_summary),
          .parameters_json = entry->schema.parameters_json,
          .has_output_schema = entry->output_schema_json.has_value(),
      };
      if (entry->tool_namespace.has_value()) {
        desc.namespace_name = entry->tool_namespace->name;
        desc.namespace_description = entry->tool_namespace->description;
        desc.namespace_instructions = entry->tool_namespace->instructions;
        desc.namespace_aliases = entry->tool_namespace->aliases;
      }
      out.push_back(std::move(desc));
    }
    return out;
  }

  std::string BuildCodemodeDescription(
      const std::vector<CodemodeToolDescriptor>& callable,
      bool mode_only) const {
    std::string desc =
        "Run JavaScript that calls other tools. The input is raw JavaScript "
        "(not JSON, no code fence), run as an async function body in a QuickJS "
        "sandbox: top-level `await` and `return` work. No Node, file system, "
        "network, or timers.\n"
        "- `await tools.<name>({ ...args })` resolves to a string, or an "
        "object if the tool's declaration says so, and rejects with an Error "
        "on failure.\n"
        "- Optional first line: `// @options: {\"max_output_tokens\": 10000, "
        "\"timeout_ms\": 60000}`\n\n"
        "Globals:\n"
        "- `text(value)`, `image(dataUrlOrImageBlock)`, `console.log(...)`, "
        "and top-level `return` add output; `exit()` ends the script.\n"
        "- `store(key, value)` and `load(key)` keep JSON values across "
        "codemode calls.\n"
        "- `ALL_TOOLS`, `await searchTools(query, { limit?, namespace? })`, "
        "`await describeTool(name)`, `await describeNamespace(name)`: find "
        "unlisted tools, such as MCP tools.";
    if (codemode_model_bridge.has_value()) {
      desc += "\n- `models`: classifiers and image generation.";
    }

    struct CatalogEntry {
      std::string name{};
      std::string section{};
      std::size_t cost{0};
    };
    struct CatalogGroup {
      std::string ns_name{};
      std::string ns_desc{};
      std::vector<CatalogEntry> entries{};
    };

    std::map<std::string, CatalogGroup> groups;
    for (const CodemodeToolDescriptor& tool : callable) {
      // Determine exposure of this callable tool.
      ToolExposure exp = ToolExposure::kDirect;
      if (const ToolSpec* spec = FindTool(tool.name)) {
        exp = spec->exposure;
      } else if (const DynamicEntry* dyn = FindDynamic(tool.name)) {
        exp = dyn->exposure;
      }
      // In `on` mode, active direct tools are already declared at top level.
      if (!mode_only && exp == ToolExposure::kDirect &&
          IsActiveTool(tool.name)) {
        continue;
      }
      // `codemode` and `deferred` MCP tools stay out of the inline description
      // (found via searchTools()), keeping the description stable.
      if (exp == ToolExposure::kCodemode || exp == ToolExposure::kDeferred) {
        continue;
      }
      const std::string heading =
          tool.js_name == tool.name
              ? ("### `" + tool.js_name + "`")
              : ("### `" + tool.js_name + "` (`" + tool.name + "`)");
      std::string section = heading + "\n" + tool.declaration;
      const std::size_t cost =
          (section.size() + kCharsPerToken - 1) / kCharsPerToken;
      const std::string key = tool.namespace_name.empty()
                                  ? std::string{}
                                  : ("ns:" + tool.namespace_name);
      auto& grp = groups[key];
      grp.ns_name = tool.namespace_name;
      grp.ns_desc = tool.namespace_description;
      grp.entries.push_back(CatalogEntry{
          .name = tool.name, .section = std::move(section), .cost = cost});
    }

    if (groups.empty()) {
      return desc;
    }

    // Round-robin cheapest-first selection within inlineBudget (pi's
    // selectCatalog).
    std::vector<CatalogGroup*> ordered;
    ordered.reserve(groups.size());
    for (auto& [k, grp] : groups) {
      (void)k;
      ordered.push_back(&grp);
    }

    std::vector<std::deque<const CatalogEntry*>> queues;
    queues.reserve(ordered.size());
    for (const CatalogGroup* grp : ordered) {
      std::vector<const CatalogEntry*> sorted;
      for (const CatalogEntry& e : grp->entries) {
        sorted.push_back(&e);
      }
      std::sort(sorted.begin(), sorted.end(),
                [](const CatalogEntry* a, const CatalogEntry* b) {
                  return a->cost < b->cost;
                });
      queues.emplace_back(sorted.begin(), sorted.end());
    }

    std::unordered_set<std::string> shown;
    std::size_t remaining = selection.codemode_inline_budget;
    bool progress = true;
    while (progress) {
      progress = false;
      for (auto& q : queues) {
        if (q.empty()) continue;
        if (q.front()->cost > remaining) {
          q.clear();
          continue;
        }
        remaining -= q.front()->cost;
        shown.insert(q.front()->name);
        q.pop_front();
        progress = true;
      }
    }

    desc += "\n\nNested tools:";
    for (const CatalogGroup* grp : ordered) {
      std::size_t visible_count = 0;
      for (const CatalogEntry& e : grp->entries) {
        if (shown.contains(e.name)) ++visible_count;
      }
      if (!grp->ns_name.empty()) {
        std::string listing;
        if (visible_count == 0) {
          listing = " (tools not listed)";
        } else if (visible_count < grp->entries.size()) {
          listing = " (some tools not listed)";
        }
        desc += "\n\n## " + grp->ns_name + listing;
        if (!grp->ns_desc.empty()) {
          desc += "\n" + grp->ns_desc;
        }
      }
      for (const CatalogEntry& e : grp->entries) {
        if (shown.contains(e.name)) {
          desc += "\n\n" + e.section;
        }
      }
    }
    return desc;
  }

  std::vector<pike::ai::ToolSchema> ToolSchemas() const {
    const bool codemode_active = IsActiveTool("codemode");
    const bool mode_only = codemode_active && selection.codemode_mode == "only";
    std::vector<CodemodeToolDescriptor> callable;
    if (codemode_active) {
      callable = BuildCodemodeCallableTools();
    }

    std::vector<pike::ai::ToolSchema> schemas;
    schemas.reserve(active_tools.size());
    for (const std::string& name : active_tools) {
      if (const ToolSpec* spec = FindTool(name)) {
        if (spec->kind == ToolKind::kCodemode) {
          schemas.push_back(pike::ai::ToolSchema{
              .name = std::string{spec->name},
              .description = BuildCodemodeDescription(callable, mode_only),
              .parameters_json = std::string{spec->parameters_schema},
          });
          continue;
        }
        if (mode_only && spec->exposure == ToolExposure::kDirect) {
          continue;  // Hidden from top-level declarations in `only` mode.
        }
        std::string description{spec->description};
        if (codemode_active && spec->exposure == ToolExposure::kDirect) {
          description += "\n\nCodemode: `tools." +
                         detail::ToCodemodeIdentifier(spec->name) +
                         "(args)` resolves to " +
                         std::string{spec->output_summary} + ".";
        }
        schemas.push_back(pike::ai::ToolSchema{
            .name = std::string{spec->name},
            .description = std::move(description),
            .parameters_json = std::string{spec->parameters_schema},
        });
      } else if (const DynamicEntry* dyn = FindDynamic(name)) {
        if (dyn->exposure == ToolExposure::kHidden) {
          continue;
        }
        if (mode_only && dyn->exposure == ToolExposure::kDirect) {
          continue;
        }
        pike::ai::ToolSchema schema = dyn->schema;
        if (codemode_active && dyn->exposure == ToolExposure::kDirect) {
          schema.description +=
              "\n\nCodemode: `tools." +
              detail::ToCodemodeIdentifier(schema.name) +
              "(args)` resolves to " +
              (dyn->output_schema_json.has_value() ? std::string{"an object"}
                                                   : std::string{"a string"}) +
              ".";
        }
        schemas.push_back(std::move(schema));
      }
    }
    return schemas;
  }

  // ---- Stage 1: Validate ----

  static pike::Result<ValidatedCall> ValidateDynamic(
      const ToolCallRequest& call, const DynamicEntry* dynamic) {
    if (dynamic->exposure == ToolExposure::kHidden) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool '" + call.name + "' is hidden");
    }
    const std::string empty_object = "{}";
    const std::string_view arguments = call.arguments.empty()
                                           ? std::string_view{empty_object}
                                           : std::string_view{call.arguments};
    glz::generic document{};
    if (const auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(
            document, arguments);
        ec) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        call.name + ": arguments are not valid JSON: " +
                            glz::format_error(ec, arguments));
    }
    if (!document.is_object()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        call.name + ": arguments must be a JSON object");
    }
    return ValidatedCall{.request = call,
                         .spec = nullptr,
                         .dynamic = dynamic,
                         .args = ReadArgs{}};
  }

  static pike::Result<ReadArgs> ValidateRead(const ToolCallRequest& call) {
    PIKE_ASSIGN_OR_RETURN(
        auto wire, (ParseArguments<ReadWire>(call.name, call.arguments)));
    if (!wire.path.has_value()) {
      return std::unexpected(MissingRequired(call.name, "path"));
    }
    if (wire.path->empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "read: path must be a non-empty string");
    }
    if (wire.offset.has_value() && *wire.offset == 0) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "read: offset must be >= 1");
    }
    if (wire.limit.has_value() && *wire.limit == 0) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "read: limit must be >= 1");
    }
    return ReadArgs{.path = std::move(*wire.path),
                    .offset = wire.offset,
                    .limit = wire.limit};
  }

  static pike::Result<WriteArgs> ValidateWrite(const ToolCallRequest& call) {
    PIKE_ASSIGN_OR_RETURN(
        auto wire, (ParseArguments<WriteWire>(call.name, call.arguments)));
    if (!wire.path.has_value()) {
      return std::unexpected(MissingRequired(call.name, "path"));
    }
    if (!wire.content.has_value()) {
      return std::unexpected(MissingRequired(call.name, "content"));
    }
    if (wire.path->empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "write: path must be a non-empty string");
    }
    return WriteArgs{.path = std::move(*wire.path),
                     .content = std::move(*wire.content)};
  }

  static pike::Result<EditArgs> ValidateEdit(const ToolCallRequest& call) {
    PIKE_ASSIGN_OR_RETURN(
        auto wire, (ParseArguments<EditWire>(call.name, call.arguments)));
    if (!wire.path.has_value()) {
      return std::unexpected(MissingRequired(call.name, "path"));
    }
    if (wire.path->empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "edit: path must be a non-empty string");
    }
    PIKE_ASSIGN_OR_RETURN(std::vector<EditPair> edits, NormalizeEdits(wire));
    return EditArgs{.path = std::move(*wire.path), .edits = std::move(edits)};
  }

  static pike::Result<BashArgs> ValidateBash(const ToolCallRequest& call) {
    PIKE_ASSIGN_OR_RETURN(
        auto wire, (ParseArguments<BashWire>(call.name, call.arguments)));
    if (!wire.command.has_value()) {
      return std::unexpected(MissingRequired(call.name, "command"));
    }
    if (wire.command->empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "bash: command must be a non-empty string");
    }
    if (wire.timeout.has_value()) {
      const double secs = *wire.timeout;
      if (!std::isfinite(secs) || secs <= 0.0) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "bash: timeout must be a finite positive number of seconds");
      }
      if (secs * 1000.0 > static_cast<double>(kMaxTimeoutMs)) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "bash: timeout exceeds maximum supported duration");
      }
    }
    return BashArgs{.command = std::move(*wire.command),
                    .timeout_seconds = wire.timeout};
  }

  static pike::Result<detail::GrepParams> ValidateGrep(
      const ToolCallRequest& call) {
    PIKE_ASSIGN_OR_RETURN(
        auto wire, (ParseArguments<GrepWire>(call.name, call.arguments)));
    if (!wire.pattern.has_value()) {
      return std::unexpected(MissingRequired(call.name, "pattern"));
    }
    if (wire.pattern->empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "grep: pattern must be a non-empty string");
    }
    if (wire.limit.has_value() && *wire.limit == 0) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "grep: limit must be >= 1");
    }
    return detail::GrepParams{
        .pattern = std::move(*wire.pattern),
        .path = std::move(wire.path),
        .glob = std::move(wire.glob),
        .ignore_case = wire.ignoreCase.value_or(false),
        .literal = wire.literal.value_or(false),
        .context = wire.context.value_or(0),
        .limit = wire.limit.value_or(detail::kDefaultGrepLimit),
    };
  }

  static pike::Result<detail::FindParams> ValidateFind(
      const ToolCallRequest& call) {
    PIKE_ASSIGN_OR_RETURN(
        auto wire, (ParseArguments<FindWire>(call.name, call.arguments)));
    if (!wire.pattern.has_value()) {
      return std::unexpected(MissingRequired(call.name, "pattern"));
    }
    if (wire.pattern->empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "find: pattern must be a non-empty string");
    }
    if (wire.limit.has_value() && *wire.limit == 0) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "find: limit must be >= 1");
    }
    return detail::FindParams{
        .pattern = std::move(*wire.pattern),
        .path = std::move(wire.path),
        .limit = wire.limit.value_or(detail::kDefaultFindLimit),
    };
  }

  static pike::Result<detail::LsParams> ValidateLs(
      const ToolCallRequest& call) {
    const std::string_view raw = call.arguments.empty()
                                     ? std::string_view{"{}"}
                                     : std::string_view{call.arguments};
    PIKE_ASSIGN_OR_RETURN(auto wire, (ParseArguments<LsWire>(call.name, raw)));
    if (wire.limit.has_value() && *wire.limit == 0) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "ls: limit must be >= 1");
    }
    return detail::LsParams{
        .path = std::move(wire.path),
        .limit = wire.limit.value_or(detail::kDefaultLsLimit),
    };
  }

  static pike::Result<ToolSearchArgs> ValidateToolSearch(
      const ToolCallRequest& call) {
    PIKE_ASSIGN_OR_RETURN(
        auto wire, (ParseArguments<ToolSearchWire>(call.name, call.arguments)));
    if (!wire.query.has_value()) {
      return std::unexpected(MissingRequired(call.name, "query"));
    }
    bool has_non_space = false;
    for (const char c : *wire.query) {
      if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
        has_non_space = true;
        break;
      }
    }
    if (!has_non_space) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool_search: query must not be empty");
    }
    if (wire.limit.has_value() && *wire.limit == 0) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "tool_search: limit must be a positive integer");
    }
    return ToolSearchArgs{
        .query = std::move(*wire.query),
        .limit = wire.limit.value_or(detail::kDefaultToolSearchLimit),
    };
  }

  static pike::Result<CodemodeArgs> ValidateCodemode(
      const ToolCallRequest& call) {
    // Accept either `{"code": "..."}` JSON object OR raw JavaScript source
    // directly (matching pi's raw JS + grammar-constrained codemode input).
    // Legacy `{"script": ..., "timeout_ms": ...}` is strictly rejected.
    std::string_view trimmed = call.arguments;
    while (!trimmed.empty() &&
           (trimmed.front() == ' ' || trimmed.front() == '\t' ||
            trimmed.front() == '\r' || trimmed.front() == '\n')) {
      trimmed.remove_prefix(1);
    }

    std::string raw_code;
    if (trimmed.starts_with('{')) {
      // Try parsing as JSON object first. If it is valid JSON, enforce strict
      // CodemodeWire schema (`code` only; rejects legacy
      // `script`/`timeout_ms`).
      glz::generic probe{};
      if (!glz::read<glz::opts{.error_on_unknown_keys = false}>(
              probe, call.arguments) &&
          probe.is_object()) {
        PIKE_ASSIGN_OR_RETURN(auto wire, (ParseArguments<CodemodeWire>(
                                             call.name, call.arguments)));
        if (!wire.code.has_value()) {
          return std::unexpected(MissingRequired(call.name, "code"));
        }
        raw_code = std::move(*wire.code);
      } else {
        // Not a valid JSON object — treat as raw JS block `{ ... }`.
        raw_code = call.arguments;
      }
    } else {
      raw_code = call.arguments;
    }

    PIKE_ASSIGN_OR_RETURN(ParsedCodemodeSource parsed,
                          ParseCodemodeSource(raw_code));
    return CodemodeArgs{.code = std::move(parsed.code),
                        .options = parsed.options};
  }

  pike::Result<ValidatedCall> Validate(const ToolCallRequest& call,
                                       bool from_codemode = false) const {
    const ToolSpec* spec = FindTool(call.name);
    if (spec == nullptr) {
      const DynamicEntry* dynamic = FindDynamic(call.name);
      if (dynamic == nullptr) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "unknown tool '" + call.name + "'");
      }
      return ValidateDynamic(call, dynamic);
    }
    if (from_codemode && spec->exposure == ToolExposure::kModelOnly) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "codemode: host tools cannot invoke '" + call.name + "'");
    }
    ValidatedCall validated{.request = call, .spec = spec, .args = ReadArgs{}};
    switch (spec->kind) {
      case ToolKind::kRead: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateRead(call));
        break;
      }
      case ToolKind::kWrite: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateWrite(call));
        break;
      }
      case ToolKind::kEdit: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateEdit(call));
        break;
      }
      case ToolKind::kBash: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateBash(call));
        break;
      }
      case ToolKind::kGrep: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateGrep(call));
        break;
      }
      case ToolKind::kFind: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateFind(call));
        break;
      }
      case ToolKind::kLs: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateLs(call));
        break;
      }
      case ToolKind::kToolSearch: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateToolSearch(call));
        break;
      }
      case ToolKind::kCodemode: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateCodemode(call));
        break;
      }
    }
    return validated;
  }

  // Stage 2: Authorize (unconfined path resolution against cwd + `~`
  // expansion; regular-file & inode-identity checks for read/write/edit).
  pike::Status AuthorizeCall(ValidatedCall& call) const {
    if (call.spec == nullptr) {
      return pike::Ok();
    }
    switch (call.spec->kind) {
      case ToolKind::kRead:
      case ToolKind::kWrite:
      case ToolKind::kEdit: {
        const std::string& raw_path =
            call.spec->kind == ToolKind::kRead
                ? std::get<ReadArgs>(call.args).path
                : (call.spec->kind == ToolKind::kWrite
                       ? std::get<WriteArgs>(call.args).path
                       : std::get<EditArgs>(call.args).path);
        PIKE_ASSIGN_OR_RETURN(
            call.resolved_path,
            detail::ResolveToolPath(raw_path, config.workspace_root));
        PIKE_ASSIGN_OR_RETURN(
            call.authorized_identity,
            AuthorizeFileTarget(call.resolved_path, raw_path));
        return pike::Ok();
      }
      case ToolKind::kGrep: {
        const auto& g = std::get<detail::GrepParams>(call.args);
        const std::string_view p = (g.path.has_value() && !g.path->empty())
                                       ? std::string_view{*g.path}
                                       : std::string_view{"."};
        PIKE_ASSIGN_OR_RETURN(
            call.resolved_path,
            detail::ResolveToolPath(p, config.workspace_root));
        return pike::Ok();
      }
      case ToolKind::kFind: {
        const auto& f = std::get<detail::FindParams>(call.args);
        const std::string_view p = (f.path.has_value() && !f.path->empty())
                                       ? std::string_view{*f.path}
                                       : std::string_view{"."};
        PIKE_ASSIGN_OR_RETURN(
            call.resolved_path,
            detail::ResolveToolPath(p, config.workspace_root));
        return pike::Ok();
      }
      case ToolKind::kLs: {
        const auto& l = std::get<detail::LsParams>(call.args);
        const std::string_view p = (l.path.has_value() && !l.path->empty())
                                       ? std::string_view{*l.path}
                                       : std::string_view{"."};
        PIKE_ASSIGN_OR_RETURN(
            call.resolved_path,
            detail::ResolveToolPath(p, config.workspace_root));
        return pike::Ok();
      }
      case ToolKind::kBash:
      case ToolKind::kCodemode:
      case ToolKind::kToolSearch:
        return pike::Ok();
    }
    return pike::Ok();
  }

  ToolOutcome ExecuteToolSearch(const ToolCallRequest& request,
                                const ToolSearchArgs& args) {
    std::unordered_set<std::string> active_set(active_tools.begin(),
                                               active_tools.end());
    std::vector<detail::ToolSearchDocument> docs;
    std::unordered_map<std::string, std::string> descriptions;

    for (const std::unique_ptr<DynamicEntry>& entry : dynamic_tools) {
      if ((entry->exposure != ToolExposure::kCodemode &&
           entry->exposure != ToolExposure::kDeferred) ||
          active_set.contains(entry->schema.name)) {
        continue;
      }
      if (IsExcludedBySelection(entry->schema.name)) {
        continue;
      }
      std::string_view ns_name;
      std::string_view ns_desc;
      std::string_view ns_instr;
      if (entry->tool_namespace.has_value()) {
        ns_name = entry->tool_namespace->name;
        ns_desc = entry->tool_namespace->description;
        ns_instr = entry->tool_namespace->instructions;
      }
      docs.push_back(detail::CreateToolSearchDocument(
          entry->schema.name, entry->schema.description,
          entry->schema.parameters_json, ns_name, ns_desc, ns_instr));
      descriptions.emplace(entry->schema.name, entry->schema.description);
    }

    const std::vector<detail::ToolSearchMatch> matches = detail::RankToolSearch(
        args.query, docs, static_cast<std::size_t>(args.limit));
    if (matches.empty()) {
      return OkOutcome(request, "No matching tools found.");
    }

    std::vector<std::string> matched_names;
    matched_names.reserve(matches.size());
    for (const auto& m : matches) {
      matched_names.push_back(m.name);
    }
    const std::vector<pike::ai::ToolSchema> activated =
        ActivateTools(matched_names);
    for (const pike::ai::ToolSchema& schema : activated) {
      promoted_tools.insert(schema.name);
    }

    std::string out = "Loaded " + std::to_string(matches.size()) + " tool" +
                      (matches.size() == 1 ? "" : "s") +
                      ". They are available from your next call:";
    for (const auto& m : matches) {
      out += "\n- " + m.name + ": " + FirstLine(descriptions[m.name]);
    }
    return OkOutcome(request, std::move(out));
  }

  ToolOutcome ExecuteLocalSync(const ValidatedCall& call) {
    if (call.spec == nullptr) {
      return FailOutcome(call.request,
                         pike::MakeError(pike::ErrorCode::kInternal,
                                         "dynamic tool is not synchronous"));
    }
    switch (call.spec->kind) {
      case ToolKind::kRead:
        return ExecuteRead(call.request, std::get<ReadArgs>(call.args),
                           call.resolved_path, config.max_read_bytes,
                           call.authorized_identity);
      case ToolKind::kWrite:
        return ExecuteWrite(call.request, std::get<WriteArgs>(call.args),
                            call.resolved_path, call.authorized_identity);
      case ToolKind::kEdit:
        return ExecuteEdit(call.request, std::get<EditArgs>(call.args),
                           call.resolved_path, config.max_read_bytes,
                           call.authorized_identity);
      case ToolKind::kLs: {
        auto res = detail::ExecuteLs(
            call.resolved_path, std::get<detail::LsParams>(call.args).limit);
        return res.has_value()
                   ? OkOutcome(call.request, std::move(*res))
                   : FailOutcome(call.request, std::move(res.error()));
      }
      case ToolKind::kToolSearch:
        return ExecuteToolSearch(call.request,
                                 std::get<ToolSearchArgs>(call.args));
      case ToolKind::kBash:
      case ToolKind::kGrep:
      case ToolKind::kFind:
      case ToolKind::kCodemode:
        return FailOutcome(
            call.request,
            pike::MakeError(pike::ErrorCode::kInternal,
                            "non-local tool dispatched synchronously"));
    }
    return FailOutcome(call.request, pike::MakeError(pike::ErrorCode::kInternal,
                                                     "unreachable tool kind"));
  }

  ToolOutcome ExecuteCodemode(const ToolCallRequest& request,
                              const CodemodeArgs& args) {
    const auto started_at = pike::EventLoop::Now();
    const std::chrono::milliseconds timeout =
        args.options.timeout_ms.has_value()
            ? std::chrono::milliseconds{static_cast<std::int64_t>(
                  *args.options.timeout_ms)}
            : std::chrono::milliseconds{0};

    CodemodeRunInput run_input{
        .script = args.code,
        .timeout = timeout,
        .tools = BuildCodemodeCallableTools(),
        .initial_store_json = codemode_store_json,
        .models = codemode_model_bridge,
    };
    auto result = sandbox->Run(run_input);
    const double wall_seconds =
        std::chrono::duration<double>(pike::EventLoop::Now() - started_at)
            .count();
    if (!result.has_value()) {
      return FailOutcome(request, std::move(result.error()));
    }
    return FormatCodemodeSuccess(request, args, config, std::move(*result),
                                 wall_seconds);
  }

  // ---- Codemode host-call scheduling ----
  struct HostJob {
    ValidatedCall call;
    CodemodeHostCallback complete{};
    CodemodeHostOperation operation{};
    bool concurrent{
        false};  // bash, grep, find, and dynamic (MCP) tools overlap.
    bool started{false};
    bool cancelled{false};
  };

  void Notify(const ToolCallRequest& request,
              ToolPipeline::ExecutionPhase phase) {
    if (config.observer) {
      config.observer(request, phase);
    }
  }

  void DrainHostJobs() {
    if (host_draining) {
      return;
    }
    host_draining = true;
    struct ResetFlag {
      bool& flag;
      ~ResetFlag() { flag = false; }
    } reset_flag{host_draining};

    for (;;) {
      std::shared_ptr<HostJob> next{};
      bool concurrent_in_flight = false;
      bool local_in_flight = false;
      for (const std::shared_ptr<HostJob>& job : host_jobs) {
        if (!job->started) {
          next = job;
          break;
        }
        if (job->concurrent) {
          concurrent_in_flight = true;
        } else {
          local_in_flight = true;
        }
      }
      if (next == nullptr || local_in_flight) {
        return;
      }
      if (!next->concurrent && concurrent_in_flight) {
        return;
      }
      StartHostJob(next);
      if (!next->concurrent) {
        return;
      }
    }
  }

  void StartHostJob(const std::shared_ptr<HostJob>& job) {
    job->started = true;
    if (job->call.spec == nullptr) {
      StartDynamicHostJob(job);
    } else if (job->call.spec->kind == ToolKind::kBash) {
      StartShellJob(job);
    } else if (job->call.spec->kind == ToolKind::kGrep) {
      StartGrepHostJob(job);
    } else if (job->call.spec->kind == ToolKind::kFind) {
      StartFindHostJob(job);
    } else {
      StartLocalJob(job);
    }
  }

  void StartLocalJob(const std::shared_ptr<HostJob>& job) {
    const bool prefer_structured =
        job->call.spec != nullptr && job->call.spec->has_output_schema;
    const std::shared_ptr<bool> is_alive = alive;
    const pike::OpId timer = loop.ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{0},
        [this, is_alive, job, prefer_structured]() {
          if (!*is_alive) {
            return;
          }
          Notify(job->call.request, ToolPipeline::ExecutionPhase::kStarted);
          ToolOutcome outcome = ExecuteLocalSync(job->call);
          Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
          FinishHostJob(job,
                        ToHostOutcome(std::move(outcome), prefer_structured));
        });
    job->operation = CodemodeHostOperation{
        .op = timer,
        .cancel =
            [this, is_alive, timer] {
              if (*is_alive) {
                (void)loop.CancelTimer(timer);
              }
            },
    };
  }

  void StartGrepHostJob(const std::shared_ptr<HostJob>& job) {
    Notify(job->call.request, ToolPipeline::ExecutionPhase::kStarted);
    const auto& args = std::get<detail::GrepParams>(job->call.args);
    const std::shared_ptr<bool> is_alive = alive;
    detail::SearchOpHandle op = detail::StartGrep(
        loop, procs, args, job->call.resolved_path,
        [this, is_alive, job](pike::Result<std::string> res) {
          if (!*is_alive) {
            return;
          }
          Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
          if (!res.has_value()) {
            FinishHostJob(job,
                          CodemodeHostOutcome{.success = false,
                                              .error = std::move(res.error())});
            return;
          }
          FinishHostJob(job, CodemodeHostOutcome{.success = true,
                                                 .content = std::move(*res)});
        });
    job->operation = CodemodeHostOperation{
        .op = op.op,
        .cancel = std::move(op.cancel),
    };
  }

  void StartFindHostJob(const std::shared_ptr<HostJob>& job) {
    Notify(job->call.request, ToolPipeline::ExecutionPhase::kStarted);
    const auto& args = std::get<detail::FindParams>(job->call.args);
    const std::shared_ptr<bool> is_alive = alive;
    detail::SearchOpHandle op = detail::StartFind(
        loop, procs, args, job->call.resolved_path,
        [this, is_alive, job](pike::Result<std::string> res) {
          if (!*is_alive) {
            return;
          }
          Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
          if (!res.has_value()) {
            FinishHostJob(job,
                          CodemodeHostOutcome{.success = false,
                                              .error = std::move(res.error())});
            return;
          }
          FinishHostJob(job, CodemodeHostOutcome{.success = true,
                                                 .content = std::move(*res)});
        });
    job->operation = CodemodeHostOperation{
        .op = op.op,
        .cancel = std::move(op.cancel),
    };
  }

  void StartDynamicHostJob(const std::shared_ptr<HostJob>& job) {
    const DynamicEntry* dyn = job->call.dynamic;
    if (dyn == nullptr || (!dyn->start && !dyn->start_rich)) {
      FinishHostJob(job, CodemodeHostOutcome{
                             .success = false,
                             .content = {},
                             .error = pike::MakeError(
                                 pike::ErrorCode::kInternal,
                                 "dynamic tool '" + job->call.request.name +
                                     "' has no registry entry"),
                         });
      return;
    }
    const bool prefer_structured = dyn->output_schema_json.has_value();
    const std::shared_ptr<bool> is_alive = alive;
    Notify(job->call.request, ToolPipeline::ExecutionPhase::kStarted);
    if (dyn->start_rich) {
      AsyncToolOp op = dyn->start_rich(
          job->call.request, [this, is_alive, job, prefer_structured](
                                 pike::Result<DynamicToolResult> res) {
            if (!*is_alive) {
              return;
            }
            Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
            if (!res.has_value()) {
              FinishHostJob(
                  job, CodemodeHostOutcome{.success = false,
                                           .error = std::move(res.error())});
              return;
            }
            const bool use_structured =
                prefer_structured && res->structured_json.has_value();
            CodemodeHostOutcome out{
                .success = !res->is_error,
                .content = std::move(res->content),
                .structured_json = use_structured
                                       ? std::move(*res->structured_json)
                                       : std::string{},
                .has_structured_json = use_structured,
            };
            if (res->is_error) {
              out.error = pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                          out.content);
            }
            FinishHostJob(job, std::move(out));
          });
      job->operation = CodemodeHostOperation{
          .op = op.op,
          .cancel = std::move(op.cancel),
      };
      return;
    }

    AsyncToolOp op = dyn->start(
        job->call.request,
        [this, is_alive, job](pike::Result<std::string> result) {
          if (!*is_alive) {
            return;
          }
          Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
          if (!result.has_value()) {
            FinishHostJob(
                job, CodemodeHostOutcome{.success = false,
                                         .content = {},
                                         .error = std::move(result.error())});
            return;
          }
          FinishHostJob(job, CodemodeHostOutcome{.success = true,
                                                 .content = std::move(*result),
                                                 .error = {}});
        });
    job->operation = CodemodeHostOperation{
        .op = op.op,
        .cancel = std::move(op.cancel),
    };
  }

  void StartShellJob(const std::shared_ptr<HostJob>& job) {
    const BashArgs& args = std::get<BashArgs>(job->call.args);
    const pike::EventLoop::Milliseconds timeout = BashTimeout(args, config);
    const auto started_at = pike::EventLoop::Now();
    pike::ProcDriver::SpawnConfig spawn_cfg{
        .max_output_bytes = config.max_output_bytes,
        .deadline = started_at + timeout,
        .working_directory = config.workspace_root,
    };
    ApplyBashSessionEnv(spawn_cfg, bash_session_env);
    const std::shared_ptr<bool> is_alive = alive;
    Notify(job->call.request, ToolPipeline::ExecutionPhase::kStarted);
    auto spawned = procs.Spawn(
        {"/bin/sh", "-c", args.command}, std::move(spawn_cfg),
        [this, is_alive, job](pike::ProcDriver::Stream stream,
                              std::string_view data) {
          if (!*is_alive) {
            return;
          }
          if (config.output_observer) {
            config.output_observer(ToolOutputChunk{
                .tool_call_id = job->call.request.id,
                .tool_name = job->call.request.name,
                .stream = stream == pike::ProcDriver::Stream::kStdout
                              ? ToolOutputStream::kStdout
                              : ToolOutputStream::kStderr,
                .text = std::string{data},
            });
          }
        },
        [this, is_alive, job, timeout, started_at](
            pike::OpId, const pike::ProcDriver::Outcome& outcome) {
          if (!*is_alive) {
            return;
          }
          const double wall =
              std::chrono::duration<double>(pike::EventLoop::Now() - started_at)
                  .count();
          ToolOutcome tool =
              BashOutcome(job->call.request, outcome, timeout, wall);
          Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
          FinishHostJob(job, ToHostOutcome(std::move(tool),
                                           /*prefer_structured=*/true));
        });
    if (!spawned.has_value()) {
      Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
      FinishHostJob(job,
                    CodemodeHostOutcome{.success = false,
                                        .content = {},
                                        .error = std::move(spawned.error())});
      return;
    }
    job->operation = CodemodeHostOperation{
        .op = *spawned,
        .cancel =
            [this, is_alive, op = *spawned] {
              if (*is_alive) {
                (void)procs.Cancel(op);
              }
            },
    };
  }

  void FinishHostJob(const std::shared_ptr<HostJob>& job,
                     CodemodeHostOutcome outcome) {
    const auto it = std::find(host_jobs.begin(), host_jobs.end(), job);
    if (it == host_jobs.end() || job->cancelled) {
      return;
    }
    host_jobs.erase(it);
    CodemodeHostCallback complete = std::move(job->complete);
    complete(std::move(outcome));
    DrainHostJobs();
  }

  void CancelHostJob(const std::shared_ptr<HostJob>& job) {
    const auto it = std::find(host_jobs.begin(), host_jobs.end(), job);
    if (it == host_jobs.end()) {
      return;
    }
    job->cancelled = true;
    host_jobs.erase(it);
    if (job->started && job->operation.cancel) {
      auto cancel = std::move(job->operation.cancel);
      cancel();
    }
  }

  CodemodeHostOperation StartHostCall(const CodemodeHostCall& call,
                                      CodemodeHostCallback complete) {
    const auto reject = [&complete](pike::Error error) {
      complete(CodemodeHostOutcome{
          .success = false, .content = {}, .error = std::move(error)});
      return CodemodeHostOperation{};
    };
    if (config_error.has_value()) {
      return reject(*config_error);
    }

    ToolCallRequest request{.id = "codemode:" + call.name,
                            .name = call.name,
                            .arguments = call.arguments};
    auto checked = Validate(request, /*from_codemode=*/true);
    if (!checked.has_value()) {
      return reject(std::move(checked.error()));
    }
    if (const pike::Status auth = AuthorizeCall(*checked); !auth.has_value()) {
      return reject(auth.error());
    }

    auto job = std::make_shared<HostJob>();
    job->concurrent = checked->spec == nullptr ||
                      checked->spec->kind == ToolKind::kBash ||
                      checked->spec->kind == ToolKind::kGrep ||
                      checked->spec->kind == ToolKind::kFind;
    job->call = std::move(*checked);
    job->complete = std::move(complete);
    host_jobs.push_back(job);
    DrainHostJobs();
    return CodemodeHostOperation{
        .op = job->operation.op,
        .cancel = [this, job] { CancelHostJob(job); },
    };
  }

  // ---- Non-blocking batch execution (ADR-0012) ----

  enum class ScheduleStepKind : std::uint8_t { kReadGroup, kSerial };

  struct ScheduleStep {
    ScheduleStepKind kind;
    std::size_t begin;
    std::size_t end;
  };

  struct BatchState : std::enable_shared_from_this<BatchState> {
    Impl* impl{nullptr};
    std::shared_ptr<bool> alive{};
    pike::OpId op{0};
    std::vector<std::optional<ValidatedCall>> validated{};
    std::vector<ScheduleStep> schedule{};
    std::vector<ToolOutcome> outcomes{};
    std::size_t step_index{0};
    BatchCallback on_complete{};
    std::function<void()> active_cancel{};
    bool cancelled{false};
    bool done{false};
    bool advancing{false};
    bool codemode_running{false};

    void Finish() {
      if (done) {
        return;
      }
      done = true;
      active_cancel = {};
      if (*alive) {
        impl->active_batches.erase(op);
      }
      BatchCallback cb = std::move(on_complete);
      std::vector<ToolOutcome> final_outcomes = std::move(outcomes);
      if (cb) {
        cb(std::move(final_outcomes));
      }
      if (*alive) {
        impl->loop.Complete(op);
      }
    }

    void Cancel() {
      if (done || cancelled) {
        return;
      }
      cancelled = true;
      auto cancel_fn = std::move(active_cancel);
      active_cancel = {};
      if (cancel_fn) {
        cancel_fn();
      }
      if (!done && !advancing && !codemode_running) {
        Advance();
      }
    }

    void Advance() {
      if (done || advancing) {
        return;
      }
      advancing = true;
      struct ResetAdvancing {
        bool& flag;
        ~ResetAdvancing() { flag = false; }
      } reset{advancing};

      while (!done && step_index < schedule.size()) {
        const ScheduleStep step = schedule[step_index++];

        if (cancelled) {
          for (std::size_t i = step.begin; i < step.end; ++i) {
            if (const std::optional<ValidatedCall>& call = validated[i];
                call.has_value()) {
              outcomes[i] = FailOutcome(
                  call->request, pike::MakeError(pike::ErrorCode::kCancelled,
                                                 "Operation aborted"));
            }
          }
          continue;
        }

        if (step.kind == ScheduleStepKind::kReadGroup) {
          std::vector<std::size_t> group;
          group.reserve(step.end - step.begin);
          for (std::size_t i = step.begin; i < step.end; ++i) {
            group.push_back(i);
          }
          auto self = shared_from_this();
          bool sync_done = false;
          active_cancel =
              StartReadGroup(impl->loop, impl->procs, impl->config, validated,
                             group, outcomes, [self, &sync_done]() {
                               self->active_cancel = {};
                               if (self->advancing) {
                                 sync_done = true;
                                 return;
                               }
                               self->Advance();
                             });
          if (!sync_done) {
            return;
          }
          continue;
        }

        const std::size_t idx = step.begin;
        const std::optional<ValidatedCall>& slot = validated[idx];
        if (!slot.has_value()) {
          continue;
        }
        const ValidatedCall& call = *slot;

        if (call.spec == nullptr) {
          if (call.dynamic == nullptr ||
              (!call.dynamic->start && !call.dynamic->start_rich)) {
            outcomes[idx] = FailOutcome(
                call.request,
                pike::MakeError(pike::ErrorCode::kInternal,
                                "dynamic tool '" + call.request.name +
                                    "' has no registry entry"));
            continue;
          }
          impl->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
          auto self = shared_from_this();
          auto step_done = std::make_shared<bool>(false);
          bool sync_done = false;
          AsyncToolOp dyn_op{};
          if (call.dynamic->start_rich) {
            dyn_op = call.dynamic->start_rich(
                call.request, [self, idx, step_done, &sync_done](
                                  pike::Result<DynamicToolResult> res) {
                  if (*step_done) {
                    return;
                  }
                  *step_done = true;
                  self->active_cancel = {};
                  const ValidatedCall& c = *self->validated[idx];
                  if (!res.has_value()) {
                    if (res.error().code == pike::ErrorCode::kCancelled) {
                      self->outcomes[idx] = FailOutcome(
                          c.request,
                          pike::MakeError(pike::ErrorCode::kCancelled,
                                          "Operation aborted"));
                    } else {
                      self->outcomes[idx] =
                          FailOutcome(c.request, std::move(res.error()));
                    }
                  } else if (res->is_error) {
                    ToolOutcome fail = FailOutcome(
                        c.request,
                        pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                        res->content),
                        res->content);
                    fail.content_blocks = std::move(res->content_blocks);
                    fail.structured_json = std::move(res->structured_json);
                    self->outcomes[idx] = std::move(fail);
                  } else {
                    ToolOutcome ok =
                        OkOutcome(c.request, std::move(res->content));
                    ok.content_blocks = std::move(res->content_blocks);
                    ok.structured_json = std::move(res->structured_json);
                    self->outcomes[idx] = std::move(ok);
                  }
                  if (*self->alive) {
                    self->impl->Notify(c.request,
                                       ToolPipeline::ExecutionPhase::kFinished);
                  }
                  if (self->advancing) {
                    sync_done = true;
                    return;
                  }
                  self->Advance();
                });
          } else {
            dyn_op = call.dynamic->start(
                call.request, [self, idx, step_done,
                               &sync_done](pike::Result<std::string> result) {
                  if (*step_done) {
                    return;
                  }
                  *step_done = true;
                  self->active_cancel = {};
                  const ValidatedCall& c = *self->validated[idx];
                  if (!result.has_value()) {
                    if (result.error().code == pike::ErrorCode::kCancelled) {
                      self->outcomes[idx] = FailOutcome(
                          c.request,
                          pike::MakeError(pike::ErrorCode::kCancelled,
                                          "Operation aborted"));
                    } else {
                      self->outcomes[idx] =
                          FailOutcome(c.request, std::move(result.error()));
                    }
                  } else {
                    self->outcomes[idx] =
                        OkOutcome(c.request, std::move(*result));
                  }
                  if (*self->alive) {
                    self->impl->Notify(c.request,
                                       ToolPipeline::ExecutionPhase::kFinished);
                  }
                  if (self->advancing) {
                    sync_done = true;
                    return;
                  }
                  self->Advance();
                });
          }
          if (!sync_done && !*step_done) {
            active_cancel = [self, idx, step_done,
                             inner_cancel =
                                 std::move(dyn_op.cancel)]() mutable {
              if (inner_cancel) {
                auto fn = std::move(inner_cancel);
                fn();
              }
              if (!*step_done) {
                *step_done = true;
                const ValidatedCall& c = *self->validated[idx];
                self->outcomes[idx] = FailOutcome(
                    c.request, pike::MakeError(pike::ErrorCode::kCancelled,
                                               "Operation aborted"));
                if (*self->alive) {
                  self->impl->Notify(c.request,
                                     ToolPipeline::ExecutionPhase::kFinished);
                }
              }
            };
            return;
          }
          continue;
        }

        if (call.spec->kind == ToolKind::kBash) {
          const BashArgs& args = std::get<BashArgs>(call.args);
          const pike::EventLoop::Milliseconds timeout =
              BashTimeout(args, impl->config);
          const auto started_at = pike::EventLoop::Now();
          pike::ProcDriver::SpawnConfig spawn_cfg{
              .max_output_bytes = impl->config.max_output_bytes,
              .deadline = started_at + timeout,
              .working_directory = impl->config.workspace_root,
          };
          ApplyBashSessionEnv(spawn_cfg, impl->bash_session_env);
          impl->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
          auto self = shared_from_this();
          auto step_done = std::make_shared<bool>(false);
          auto spawned = impl->procs.Spawn(
              {"/bin/sh", "-c", args.command}, std::move(spawn_cfg),
              [self, idx, step_done](pike::ProcDriver::Stream stream,
                                     std::string_view data) {
                if (*step_done || !*self->alive ||
                    !self->impl->config.output_observer) {
                  return;
                }
                const ToolCallRequest& req = self->validated[idx]->request;
                self->impl->config.output_observer(ToolOutputChunk{
                    .tool_call_id = req.id,
                    .tool_name = req.name,
                    .stream = stream == pike::ProcDriver::Stream::kStdout
                                  ? ToolOutputStream::kStdout
                                  : ToolOutputStream::kStderr,
                    .text = std::string{data},
                });
              },
              [self, idx, timeout, started_at, step_done](
                  pike::OpId, const pike::ProcDriver::Outcome& outcome) {
                if (*step_done) {
                  return;
                }
                *step_done = true;
                self->active_cancel = {};
                const double wall = std::chrono::duration<double>(
                                        pike::EventLoop::Now() - started_at)
                                        .count();
                const ToolCallRequest& req = self->validated[idx]->request;
                self->outcomes[idx] = BashOutcome(req, outcome, timeout, wall);
                if (*self->alive) {
                  self->impl->Notify(req,
                                     ToolPipeline::ExecutionPhase::kFinished);
                }
                self->Advance();
              });
          if (!spawned.has_value()) {
            *step_done = true;
            outcomes[idx] =
                FailOutcome(call.request, std::move(spawned.error()));
            impl->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
            continue;
          }
          const pike::OpId proc_op = *spawned;
          active_cancel = [self, idx, proc_op, step_done]() {
            if (*self->alive) {
              (void)self->impl->procs.Cancel(proc_op);
            }
            if (!*step_done) {
              *step_done = true;
              const ToolCallRequest& req = self->validated[idx]->request;
              self->outcomes[idx] =
                  FailOutcome(req, pike::MakeError(pike::ErrorCode::kCancelled,
                                                   "Operation aborted"));
              if (*self->alive) {
                self->impl->Notify(req,
                                   ToolPipeline::ExecutionPhase::kFinished);
              }
            }
          };
          return;
        }

        if (call.spec->kind == ToolKind::kCodemode) {
          auto self = shared_from_this();
          auto timer_fired = std::make_shared<bool>(false);
          const pike::OpId timer = impl->loop.ScheduleTimerAfter(
              pike::EventLoop::Milliseconds{0}, [self, idx, timer_fired]() {
                if (!*self->alive || self->done) {
                  return;
                }
                *timer_fired = true;
                const ValidatedCall& c = *self->validated[idx];
                if (self->cancelled) {
                  self->outcomes[idx] = FailOutcome(
                      c.request, pike::MakeError(pike::ErrorCode::kCancelled,
                                                 "Operation aborted"));
                  self->Advance();
                  return;
                }
                self->impl->Notify(c.request,
                                   ToolPipeline::ExecutionPhase::kStarted);
                self->active_cancel = [self]() {
                  if (*self->alive) {
                    (void)self->impl->sandbox->CancelActive();
                  }
                };
                self->codemode_running = true;
                self->outcomes[idx] = self->impl->ExecuteCodemode(
                    c.request, std::get<CodemodeArgs>(c.args));
                self->codemode_running = false;
                self->active_cancel = {};
                if (*self->alive) {
                  self->impl->Notify(c.request,
                                     ToolPipeline::ExecutionPhase::kFinished);
                }
                self->Advance();
              });
          active_cancel = [self, idx, timer, timer_fired]() {
            if (!*timer_fired && *self->alive) {
              (void)self->impl->loop.CancelTimer(timer);
              const ValidatedCall& c = *self->validated[idx];
              self->outcomes[idx] = FailOutcome(
                  c.request, pike::MakeError(pike::ErrorCode::kCancelled,
                                             "Operation aborted"));
            }
          };
          return;
        }

        impl->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
        outcomes[idx] = impl->ExecuteLocalSync(call);
        impl->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
      }

      Finish();
    }
  };

  pike::EventLoop& loop;
  Config config;
  pike::ProcDriver procs;
  std::unique_ptr<CodemodeSandbox> sandbox;
  std::optional<pike::Error> config_error;
  ToolSelectionOptions selection{};
  BashSessionEnv bash_session_env{};
  std::string codemode_store_json{"{}"};
  std::optional<CodemodeModelBridge> codemode_model_bridge{};
  std::vector<std::string> active_tools{};
  std::unordered_set<std::string> promoted_tools{};
  std::deque<std::shared_ptr<HostJob>> host_jobs;
  bool host_draining{false};
  std::vector<std::unique_ptr<DynamicEntry>> dynamic_tools;
  std::unordered_map<pike::OpId, std::shared_ptr<BatchState>> active_batches{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
};

ToolPipeline::ToolPipeline(pike::EventLoop& loop, Config config)
    : impl_(std::make_unique<Impl>(loop, std::move(config))) {}

ToolPipeline::~ToolPipeline() = default;

void ToolPipeline::SetExecutionObserver(ExecutionObserver observer) {
  impl_->config.observer = std::move(observer);
}

void ToolPipeline::SetOutputObserver(OutputObserver observer) {
  impl_->config.output_observer = std::move(observer);
}

void ToolPipeline::SetToolsActivatedObserver(ToolsActivatedObserver observer) {
  impl_->config.tools_activated_observer = std::move(observer);
}

void ToolPipeline::SetBashSessionEnv(BashSessionEnv env) {
  impl_->bash_session_env = std::move(env);
}

void ToolPipeline::SetCodemodeStoreJson(std::string store_json) {
  impl_->codemode_store_json =
      store_json.empty() ? std::string{"{}"} : std::move(store_json);
}

void ToolPipeline::SetCodemodeModelBridge(
    std::optional<CodemodeModelBridge> bridge) {
  impl_->codemode_model_bridge = std::move(bridge);
}

void ToolPipeline::SetCodemodeConfig(std::string mode,
                                     std::size_t inline_budget) {
  const std::string normalized =
      mode == "only" ? std::string{"only"} : std::string{"on"};
  impl_->config.selection.codemode_mode = normalized;
  impl_->selection.codemode_mode = normalized;
  if (inline_budget > 0) {
    impl_->config.selection.codemode_inline_budget = inline_budget;
    impl_->selection.codemode_inline_budget = inline_budget;
  }
}

bool ToolPipeline::Cancel(pike::OpId batch_op) {
  const auto it = impl_->active_batches.find(batch_op);
  if (it == impl_->active_batches.end()) {
    return false;
  }
  const std::shared_ptr<Impl::BatchState> batch = it->second;
  batch->Cancel();
  return true;
}

std::size_t ToolPipeline::CancelActive() {
  std::size_t cancelled = 0;
  if (impl_->sandbox->CancelActive()) {
    ++cancelled;
  }
  if (!impl_->host_jobs.empty()) {
    const auto jobs = impl_->host_jobs;
    for (const auto& job : jobs) {
      impl_->CancelHostJob(job);
      ++cancelled;
    }
  }
  if (!impl_->active_batches.empty()) {
    std::vector<std::shared_ptr<Impl::BatchState>> batches;
    batches.reserve(impl_->active_batches.size());
    for (const auto& [op, batch] : impl_->active_batches) {
      (void)op;
      batches.push_back(batch);
    }
    for (const auto& batch : batches) {
      if (!batch->cancelled) {
        batch->Cancel();
        ++cancelled;
      }
    }
  }
  cancelled += impl_->procs.CancelAll();
  return cancelled;
}

std::vector<pike::ai::ToolSchema> ToolPipeline::ToolSchemas() const {
  return impl_->ToolSchemas();
}

std::vector<std::string> ToolPipeline::ActiveToolNames() const {
  return impl_->active_tools;
}

std::vector<std::string> ToolPipeline::AllToolNames() const {
  std::vector<std::string> names;
  names.reserve(std::size(kToolSpecs) + impl_->dynamic_tools.size());
  for (const ToolSpec& spec : kToolSpecs) {
    names.emplace_back(spec.name);
  }
  for (const std::unique_ptr<DynamicEntry>& entry : impl_->dynamic_tools) {
    names.push_back(entry->schema.name);
  }
  return names;
}

void ToolPipeline::SetActiveTools(std::vector<std::string> names) {
  impl_->SetActiveTools(std::move(names));
}

std::vector<pike::ai::ToolSchema> ToolPipeline::ActivateTools(
    std::span<const std::string> names) {
  return impl_->ActivateTools(names);
}

void ToolPipeline::SyncPromotedTools(std::span<const std::string> names) {
  impl_->SyncPromotedTools(names);
}

void ToolPipeline::ConfigureToolSelection(const ToolSelectionOptions& options) {
  impl_->selection = options;
  impl_->RecomputeActiveTools();
}

void ToolPipeline::ApplyMcpAutoActivation(bool has_codemode_mcp,
                                          bool has_deferred_mcp,
                                          bool auto_enable_codemode) {
  impl_->ApplyMcpAutoActivation(has_codemode_mcp, has_deferred_mcp,
                                auto_enable_codemode);
}

Status ToolPipeline::RegisterTool(DynamicTool tool) {
  if (tool.schema.name.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolPipeline::RegisterTool requires a non-empty tool name");
  }
  if (!tool.start && !tool.start_rich) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolPipeline::RegisterTool requires a start callback for '" +
                    tool.schema.name + "'");
  }
  if (FindTool(tool.schema.name) != nullptr) {
    return Fail(ErrorCode::kAlreadyExists,
                "dynamic tool '" + tool.schema.name +
                    "' conflicts with a built-in tool");
  }
  if (impl_->FindDynamic(tool.schema.name) != nullptr) {
    return Fail(ErrorCode::kAlreadyExists, "dynamic tool '" + tool.schema.name +
                                               "' is already registered");
  }
  if (tool.schema.parameters_json.empty()) {
    tool.schema.parameters_json = R"({"type":"object"})";
  }
  glz::generic schema{};
  if (const auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(
          schema, tool.schema.parameters_json);
      ec) {
    return Fail(ErrorCode::kInvalidArgument,
                "dynamic tool '" + tool.schema.name +
                    "' has an invalid parameters schema: " +
                    glz::format_error(ec, tool.schema.parameters_json));
  }
  if (!schema.is_object()) {
    return Fail(ErrorCode::kInvalidArgument,
                "dynamic tool '" + tool.schema.name +
                    "' parameters schema must be a JSON object");
  }
  const std::string registered_name = tool.schema.name;
  const ToolExposure exposure = tool.exposure;
  auto entry = std::make_unique<DynamicEntry>();
  entry->schema = std::move(tool.schema);
  entry->exposure = exposure;
  entry->tool_namespace = std::move(tool.tool_namespace);
  entry->read_only = tool.read_only;
  entry->output_schema_json = std::move(tool.output_schema_json);
  entry->start = std::move(tool.start);
  entry->start_rich = std::move(tool.start_rich);
  impl_->dynamic_tools.push_back(std::move(entry));

  // Apply active-tool selection rules (direct default, `--tools` allowlist and
  // `+`/`-` deltas, `--exclude-tools`, `--no-tools`) for tools registered
  // after ConfigureToolSelection().
  if (exposure != ToolExposure::kHidden && !impl_->selection.no_tools &&
      !impl_->IsExcludedBySelection(registered_name)) {
    bool should_activate = (exposure == ToolExposure::kDirect);
    if (impl_->selection.cli_tools.has_value() &&
        !impl_->selection.cli_tools->empty()) {
      const auto& cli = *impl_->selection.cli_tools;
      const bool all_modifiers = std::all_of(
          cli.begin(), cli.end(),
          [](const std::string& e) { return pike::config::IsToolModifier(e); });
      if (!all_modifiers) {
        const bool mentions_mcp = std::any_of(
            cli.begin(), cli.end(),
            [](const std::string& e) { return e.starts_with("mcp__"); });
        const bool matches_allowlist =
            std::any_of(cli.begin(), cli.end(), [&](const std::string& pat) {
              return !pike::config::IsToolModifier(pat) &&
                     detail::MatchesToolPattern(pat, registered_name);
            });
        if (matches_allowlist) {
          should_activate = true;
        } else if (mentions_mcp || !IsMcpToolName(registered_name)) {
          should_activate = false;
        }
      }
      for (const std::string& entry_mod : cli) {
        if (!pike::config::IsToolModifier(entry_mod) || entry_mod.size() <= 1) {
          continue;
        }
        const std::string_view pat = std::string_view{entry_mod}.substr(1);
        if (detail::MatchesToolPattern(pat, registered_name)) {
          should_activate = (entry_mod[0] == '+');
        }
      }
    }
    if (should_activate && !impl_->IsActiveTool(registered_name)) {
      impl_->active_tools.push_back(registered_name);
    }
  }
  return Ok();
}

bool ToolPipeline::UnregisterTool(std::string_view name) {
  for (auto it = impl_->dynamic_tools.begin(); it != impl_->dynamic_tools.end();
       ++it) {
    if ((*it)->schema.name == name) {
      impl_->dynamic_tools.erase(it);
      impl_->active_tools.erase(std::remove(impl_->active_tools.begin(),
                                            impl_->active_tools.end(), name),
                                impl_->active_tools.end());
      impl_->promoted_tools.erase(std::string{name});
      return true;
    }
  }
  return false;
}

bool ToolPipeline::UpdateToolExposure(std::string_view name,
                                      ToolExposure exposure) {
  DynamicEntry* entry = impl_->FindDynamicMutable(name);
  if (entry == nullptr) {
    return false;
  }
  entry->exposure = exposure;
  if (exposure == ToolExposure::kDirect && !impl_->selection.no_tools &&
      !impl_->IsExcludedBySelection(name)) {
    if (!impl_->IsActiveTool(name)) {
      impl_->active_tools.emplace_back(name);
    }
  } else {
    impl_->active_tools.erase(std::remove(impl_->active_tools.begin(),
                                          impl_->active_tools.end(), name),
                              impl_->active_tools.end());
  }
  return true;
}

bool ToolPipeline::HasTool(std::string_view name) const {
  return FindTool(name) != nullptr || impl_->FindDynamic(name) != nullptr;
}

pike::OpId ToolPipeline::StartBatch(std::span<const ToolCallRequest> calls,
                                    BatchCallback on_complete) {
  const pike::OpId op = impl_->loop.CreateOp();
  auto batch = std::make_shared<Impl::BatchState>();
  batch->impl = impl_.get();
  batch->alive = impl_->alive;
  batch->op = op;
  batch->on_complete = std::move(on_complete);
  batch->outcomes.resize(calls.size());

  if (const std::optional<pike::Error>& config_error = impl_->config_error;
      config_error.has_value()) {
    for (std::size_t i = 0; i < calls.size(); ++i) {
      batch->outcomes[i] = FailOutcome(calls[i], *config_error);
    }
    batch->Finish();
    return op;
  }

  // Stage 1 (Validate) and Stage 2 (Authorize).
  batch->validated.resize(calls.size());
  for (std::size_t i = 0; i < calls.size(); ++i) {
    auto checked = impl_->Validate(calls[i], /*from_codemode=*/false);
    if (!checked.has_value()) {
      batch->outcomes[i] = FailOutcome(calls[i], std::move(checked.error()));
      continue;
    }
    if (const pike::Status auth = impl_->AuthorizeCall(*checked);
        !auth.has_value()) {
      batch->outcomes[i] = FailOutcome(calls[i], auth.error());
      continue;
    }
    batch->validated[i] = std::move(*checked);
  }

  // Stage 3 (Schedule): maximal read-only built-in groups run concurrently;
  // write/edit/bash/dynamic/codemode/tool_search keep strict serial order.
  for (std::size_t i = 0; i < batch->validated.size();) {
    const std::optional<ValidatedCall>& current = batch->validated[i];
    if (!current.has_value()) {
      ++i;
      continue;
    }
    if (current->spec != nullptr && current->spec->read_only) {
      const std::size_t begin = i;
      while (i < batch->validated.size()) {
        const std::optional<ValidatedCall>& next = batch->validated[i];
        if (!next.has_value() || next->spec == nullptr ||
            !next->spec->read_only) {
          break;
        }
        ++i;
      }
      batch->schedule.push_back(
          Impl::ScheduleStep{.kind = Impl::ScheduleStepKind::kReadGroup,
                             .begin = begin,
                             .end = i});
    } else {
      batch->schedule.push_back(Impl::ScheduleStep{
          .kind = Impl::ScheduleStepKind::kSerial, .begin = i, .end = i + 1});
      ++i;
    }
  }

  // Stage 4 (Execute) asynchronously on the reactor.
  impl_->active_batches.emplace(op, batch);
  batch->Advance();
  return op;
}

}  // namespace pike::tools
