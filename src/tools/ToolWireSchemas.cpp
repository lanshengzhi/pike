#include "ToolWireSchemas.hpp"

#include "BashKernelTypes.hpp"
#include "BashPrepare.hpp"
#include "ReadKernelTypes.hpp"

#include <glaze/glaze.hpp>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace pike::tools {

// ---- Argument wire structs --------------------------------------------------
// Named (not anonymous): glaze's reflection instantiates cross-TU templates
// over these types, which requires linkage.
namespace tool_wire {

// `ReadWire` is defined in `ReadKernelTypes.hpp` as the single SSOT shared by
// schema generation, argument parsing, and `next_read` serialization.

struct WriteWire {
  std::optional<std::string> path{};
  std::optional<std::string> content{};
};

struct EditPairWire {
  std::optional<std::string> old_text{};
  std::optional<std::string> new_text{};
};

struct EditWire {
  std::optional<std::string> path{};
  std::optional<std::vector<EditPairWire>> edits{};
};

// `BashWire` is defined in `BashKernelTypes.hpp` as the single SSOT shared by
// schema generation, argument parsing, and `BashPrepare`.

struct GrepWire {
  std::optional<std::string> pattern{};
  std::optional<std::string> path{};
  std::optional<std::string> glob{};
  std::optional<bool> ignore_case{};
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

}  // namespace tool_wire

namespace detail {

namespace {

using namespace tool_wire;

// ---- Built-in tool schema derivation ---------------------------------------

struct FieldMeta {
  std::string_view key{};
  std::string_view description{};
  bool required{false};
  std::uint64_t minimum{0};
  bool has_minimum{false};
  std::uint64_t maximum{0};
  bool has_maximum{false};
  std::uint64_t min_items{0};
};

constexpr std::array<FieldMeta, 3> kReadFields{{
    {.key = "path",
     .description = "Path to the file or directory to read (relative or "
                    "absolute)",
     .required = true},
    {.key = "offset",
     .description =
         "1-based line number or directory entry to start reading from "
         "(default: 1; negative counts backwards from EOF for files)"},
    {.key = "limit",
     .description =
         "Maximum number of lines or directory entries to read (default: 2000)",
     .minimum = 0,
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

constexpr std::array<FieldMeta, 2> kEditFields{{
    {.key = "path",
     .description = "Path to the file to edit (relative or absolute)",
     .required = true},
    {.key = "edits",
     .description =
         "One or more targeted replacements, each matched against the "
         "original file. Every old_text must be unique and must not overlap "
         "another edit; merge nearby changes into one edit.",
     .required = true,
     .min_items = 1},
}};

constexpr std::array<FieldMeta, 2> kEditPairFields{{
    {.key = "old_text",
     .description =
         "Exact text for one targeted replacement. Must occur exactly once "
         "in the original file and must not overlap another edits[].old_text.",
     .required = true},
    {.key = "new_text",
     .description = "Replacement text for this targeted edit.",
     .required = true},
}};

constexpr std::array<FieldMeta, 3> kBashFields{{
    {.key = "command",
     .description = "Shell command to execute",
     .required = true},
    {.key = "timeout",
     .description =
         "Optional positive timeout in seconds (foreground default: 120s, "
         "clamped to 1800s)"},
    {.key = "background",
     .description =
         "Optional boolean: run as a session background job after a short "
         "launch observation window"},
}};

constexpr std::array<FieldMeta, 1> kBashStopFields{{
    {.key = "id",
     .description = "Identifier of the running background job to stop (e.g. "
                    "'bg_1')",
     .required = true},
}};

constexpr std::array<FieldMeta, 7> kGrepFields{{
    {.key = "pattern",
     .description = "Search pattern (regex or literal string)",
     .required = true},
    {.key = "path",
     .description = "Directory or file to search (default: current directory)"},
    {.key = "glob",
     .description =
         "Filter files by glob pattern relative to path, e.g. 'src/**/*.cpp'. "
         "Without '/', e.g. '*.cpp', it matches file names at any depth"},
    {.key = "ignore_case",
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
         "Glob pattern relative to the search directory, e.g. 'src/**/*.cpp'. "
         "Without '/', e.g. '*.cpp', it matches file names at any depth",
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
  } else if constexpr (std::same_as<W, BashStopWire>) {
    return kBashStopFields;
  } else if constexpr (std::same_as<W, GrepWire>) {
    return kGrepFields;
  } else if constexpr (std::same_as<W, FindWire>) {
    return kFindFields;
  } else if constexpr (std::same_as<W, LsWire>) {
    return kLsFields;
  } else if constexpr (std::same_as<W, ToolSearchWire>) {
    return kToolSearchFields;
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
struct IsWireStringArrayField : std::false_type {};
template <>
struct IsWireStringArrayField<std::optional<std::vector<std::string>>>
    : std::true_type {};

template <typename T>
struct IsWireStructArrayField : std::false_type {};
template <typename E>
  requires(!std::same_as<E, std::string>)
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
          const std::array<char, 6> escape = {
              '\\', 'u', '0', '0', HexDigit(code >> 4), HexDigit(code & 0xF)};
          out.Append(std::string_view{escape.data(), escape.size()});
        }
      }
    }
  }
  out.Append("\"");
}

constexpr void AppendUnsigned(auto& out, std::uint64_t value) {
  std::array<char, 20> reversed{};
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

constexpr bool ExcludeBackgroundField(std::string_view key) noexcept {
  return key != "background";
}

template <typename W, bool (*IncludeField)(std::string_view) = nullptr>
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
    if (field.has_maximum) {
      out.Append(R"(,"maximum":)");
      AppendUnsigned(out, field.maximum);
    }
    out.Append(R"(,"description":)");
    AppendJsonString(out, field.description);
    out.Append("}");
  } else if constexpr (IsWireStringArrayField<Field>::value) {
    out.Append(R"({"type":"array","minItems":)");
    AppendUnsigned(out, field.min_items);
    out.Append(R"(,"description":)");
    AppendJsonString(out, field.description);
    out.Append(R"(,"items":{"type":"string"}})");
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

template <typename W, std::size_t I,
          bool (*IncludeField)(std::string_view) = nullptr>
constexpr void EmitPublishedProperty(auto& out, bool& first) {
  const FieldMeta field = FieldTableFor<W>()[I];
  if constexpr (IncludeField != nullptr) {
    if (!IncludeField(field.key)) {
      return;
    }
  }
  if (!first) {
    out.Append(",");
  }
  first = false;
  AppendJsonString(out, field.key);
  out.Append(":");
  EmitFieldSchema<W, I>(out);
}

template <typename W, bool (*IncludeField)(std::string_view) = nullptr,
          std::size_t... I>
constexpr void EmitProperties(auto& out, bool& first,
                              std::index_sequence<I...>) {
  (EmitPublishedProperty<W, I, IncludeField>(out, first), ...);
}

template <typename W, std::size_t I,
          bool (*IncludeField)(std::string_view) = nullptr>
constexpr void EmitRequiredKey(auto& out, bool& first) {
  const FieldMeta field = FieldTableFor<W>()[I];
  if constexpr (IncludeField != nullptr) {
    if (!IncludeField(field.key)) {
      return;
    }
  }
  if (!field.required) {
    return;
  }
  if (!first) {
    out.Append(",");
  }
  first = false;
  AppendJsonString(out, field.key);
}

template <typename W, bool (*IncludeField)(std::string_view) = nullptr,
          std::size_t... I>
constexpr void EmitRequiredKeys(auto& out, bool& first,
                                std::index_sequence<I...>) {
  (EmitRequiredKey<W, I, IncludeField>(out, first), ...);
}

template <typename W, bool (*IncludeField)(std::string_view)>
constexpr void EmitObjectSchema(auto& out) {
  constexpr auto kFieldCount = glz::reflect<W>::size;
  out.Append(R"({"type":"object","properties":{)");
  bool first = true;
  EmitProperties<W, IncludeField>(out, first,
                                  std::make_index_sequence<kFieldCount>{});
  out.Append("},\"required\":[");
  first = true;
  EmitRequiredKeys<W, IncludeField>(out, first,
                                    std::make_index_sequence<kFieldCount>{});
  out.Append("],\"additionalProperties\":false}");
}

template <typename W, std::size_t I>
consteval bool FieldWellFormed() {
  const FieldMeta field = FieldTableFor<W>()[I];
  if (field.description.empty()) {
    return false;
  }
  using Field = WireField<W, I>;
  if constexpr (IsWireStructArrayField<Field>::value ||
                IsWireStringArrayField<Field>::value) {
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
static_assert(FieldTableLockedToStruct<BashStopWire>());
static_assert(FieldTableLockedToStruct<GrepWire>());
static_assert(FieldTableLockedToStruct<FindWire>());
static_assert(FieldTableLockedToStruct<LsWire>());
static_assert(FieldTableLockedToStruct<ToolSearchWire>());

template <typename W, bool (*IncludeField)(std::string_view) = nullptr>
constexpr std::size_t SchemaLength() {
  SchemaLengthCounter counter{};
  EmitObjectSchema<W, IncludeField>(counter);
  return counter.length;
}

template <typename W, bool (*IncludeField)(std::string_view) = nullptr>
struct SchemaTextFor {
  static constexpr auto kValue = [] {
    constexpr std::size_t kLength = SchemaLength<W, IncludeField>();
    SchemaTextBuffer<kLength> buffer{};
    EmitObjectSchema<W, IncludeField>(buffer);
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
constexpr const auto& kBashSchemaForegroundOnlyText =
    SchemaTextFor<BashWire, ExcludeBackgroundField>::kValue;
constexpr std::string_view kBashSchemaForegroundOnly{
    kBashSchemaForegroundOnlyText.chars.data(),
    kBashSchemaForegroundOnlyText.length};
constexpr const auto& kBashSchemaWithBackgroundText =
    SchemaTextFor<BashWire>::kValue;
constexpr std::string_view kBashSchemaWithBackground{
    kBashSchemaWithBackgroundText.chars.data(),
    kBashSchemaWithBackgroundText.length};
constexpr std::string_view kBashSchema = kBashSchemaForegroundOnly;
constexpr const auto& kBashStopSchemaText = SchemaTextFor<BashStopWire>::kValue;
constexpr std::string_view kBashStopSchema{kBashStopSchemaText.chars.data(),
                                           kBashStopSchemaText.length};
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

constexpr auto kToolSpecs = std::to_array<ToolSpec>({
    ToolSpec{
        .name = "read",
        .kind = ToolKind::kRead,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .default_active = true,
        .prompt_snippet = "Read file or directory contents",
        .description =
            "Read the contents of a file or directory. Supports text files, "
            "directories, and images (jpg, png, gif, webp). Images are sent as "
            "attachments when the active model supports image input. For text "
            "files, each line is prefixed with its 1-based line number (N→); "
            "the prefix is for reference only and is not part of the file—omit "
            "it in edit. Use offset (1-based; negative counts backwards from "
            "EOF for files) and limit (default 2000) to read slices; output is "
            "bounded by line, character, and estimated-token budgets. Prefer "
            "parallel read calls for multiple files, call read directly for "
            "known paths, and do not re-read solely to verify a successful "
            "edit or write.",
        .parameters_schema = kReadSchema,
    },
    ToolSpec{
        .name = "bash",
        .kind = ToolKind::kBash,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .default_active = true,
        .requires_background_tasks = false,
        .prompt_snippet = "Execute bash commands",
        .description =
            "Execute a bash command in the current working directory. Returns "
            "stdout and stderr. Optionally provide a timeout in seconds.",
        .parameters_schema = kBashSchema,
    },
    ToolSpec{
        .name = "bash_stop",
        .kind = ToolKind::kBashStop,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .default_active = true,
        .requires_background_tasks = true,
        .prompt_snippet = "Stop a running background bash job",
        .description =
            "Gracefully stop a running background bash job (SIGTERM, then "
            "SIGKILL after grace) and return its final bounded output and "
            "status.",
        .parameters_schema = kBashStopSchema,
    },
    ToolSpec{
        .name = "edit",
        .kind = ToolKind::kEdit,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .default_active = true,
        .prompt_snippet =
            "Make surgical edits to files using exact old_text/new_text "
            "matches",
        .description =
            "Edit a file with one or more unique, non-overlapping exact-text "
            "replacements, all matched against the original content.",
        .parameters_schema = kEditSchema,
    },
    ToolSpec{
        .name = "write",
        .kind = ToolKind::kWrite,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .default_active = true,
        .prompt_snippet = "Create or overwrite files",
        .description =
            "Write content to a file, creating missing parent directories and "
            "overwriting an existing file.",
        .parameters_schema = kWriteSchema,
    },
    ToolSpec{
        .name = "grep",
        .kind = ToolKind::kGrep,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .default_active = false,
        .prompt_snippet = "Search file contents for patterns",
        .description =
            "Search file contents for a pattern. Returns matching lines with "
            "file paths and line numbers. Respects .gitignore. Output is "
            "truncated to 100 matches or 50KB (whichever is hit first). Long "
            "lines are truncated to 500 chars.",
        .parameters_schema = kGrepSchema,
    },
    ToolSpec{
        .name = "find",
        .kind = ToolKind::kFind,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .default_active = false,
        .prompt_snippet = "Find files by glob pattern",
        .description =
            "Search for files by glob pattern. Returns matching file paths "
            "relative to the search directory. Respects .gitignore. Output is "
            "truncated to 1000 results or 50KB (whichever is hit first).",
        .parameters_schema = kFindSchema,
    },
    ToolSpec{
        .name = "ls",
        .kind = ToolKind::kLs,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .default_active = false,
        .prompt_snippet = "List directory contents",
        .description =
            "List directory contents. Returns entries sorted alphabetically, "
            "with '/' suffix for directories. Includes dotfiles. Output is "
            "truncated to 500 entries or 50KB (whichever is hit first).",
        .parameters_schema = kLsSchema,
    },
    ToolSpec{
        .name = "tool_search",
        .kind = ToolKind::kToolSearch,
        .read_only = false,
        .exposure = ToolExposure::kModelOnly,
        .default_active = false,
        .prompt_snippet = "Search deferred tools and activate matching tools",
        .description =
            "# Tool discovery\n\nSearches over deferred tool metadata with "
            "BM25 and exposes matching tools for the next model call.\n\nSome "
            "of the tools, such as tools of MCP servers, may not have been "
            "provided to you upfront, and you should use this tool "
            "(`tool_search`) to search for the required tools. For MCP tool "
            "discovery, always use `tool_search`.",
        .parameters_schema = kToolSearchSchema,
    },
});

consteval bool AllToolSpecsWellFormed() noexcept {
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.name.empty() || spec.prompt_snippet.empty() ||
        spec.description.empty() || spec.parameters_schema.empty()) {
      return false;
    }
  }
  return true;
}
static_assert(AllToolSpecsWellFormed(),
              "every built-in ToolSpec must provide name, prompt_snippet, "
              "description, and parameters_schema");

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

pike::Result<std::vector<EditPair>> NormalizeEdits(EditWire& wire) {
  if (!wire.edits.has_value()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "edit: missing required array field 'edits'");
  }
  if (wire.edits->empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "edit: edits must contain at least one replacement");
  }

  std::vector<EditPair> edits;
  edits.reserve(wire.edits->size());
  for (std::size_t i = 0; i < wire.edits->size(); ++i) {
    EditPairWire& entry = (*wire.edits)[i];
    const std::string label = "edits[" + std::to_string(i) + "]";
    if (!entry.old_text.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "edit: " + label + ": missing required string field 'old_text'");
    }
    if (!entry.new_text.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "edit: " + label + ": missing required string field 'new_text'");
    }
    if (entry.old_text->empty()) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "edit: " + label + ".old_text must be a non-empty string");
    }
    edits.push_back(EditPair{.old_text = std::move(*entry.old_text),
                             .new_text = std::move(*entry.new_text)});
  }
  return edits;
}

bool IsAsciiWhitespace(char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' || ch == '\f' ||
         ch == '\r';
}

std::string TrimAsciiWhitespace(std::string_view text) {
  std::size_t begin = 0U;
  while (begin < text.size() && IsAsciiWhitespace(text[begin])) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin && IsAsciiWhitespace(text[end - 1U])) {
    --end;
  }
  return std::string{text.substr(begin, end - begin)};
}

pike::Result<ReadArgs> ValidateRead(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<ReadWire>(call.name, call.arguments)));
  if (!wire.path.has_value()) {
    return std::unexpected(MissingRequired(call.name, "path"));
  }
  std::string trimmed_path = TrimAsciiWhitespace(*wire.path);
  if (trimmed_path.empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "read: path must be a non-empty string");
  }
  // Zero-default normalization (`offset == 0 -> 1`, `limit == 0 -> default`)
  // lives in `read_kernel::NormalizeReadRequest` as a single policy point.
  return ReadArgs{.path = std::move(trimmed_path),
                  .offset = wire.offset,
                  .limit = wire.limit};
}

pike::Result<WriteArgs> ValidateWrite(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<WriteWire>(call.name, call.arguments)));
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

pike::Result<EditArgs> ValidateEdit(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<EditWire>(call.name, call.arguments)));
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

pike::Result<BashArgs> ValidateBash(const ToolCallRequest& call,
                                    const BuiltinValidationOptions& options) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<BashWire>(call.name, call.arguments)));
  if (!options.background_tasks_enabled && wire.background.has_value()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "bash: 'background' parameter is not enabled in this "
                      "session mode");
  }
  if (!wire.command.has_value()) {
    return std::unexpected(MissingRequired(call.name, "command"));
  }
  PIKE_TRY(bash_kernel::ValidateBashWireSemantics(wire));
  return BashArgs{.command = std::move(*wire.command),
                  .timeout_seconds = wire.timeout,
                  .background = wire.background};
}

pike::Result<BashStopArgs> ValidateBashStop(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(
      auto wire, (ParseArguments<BashStopWire>(call.name, call.arguments)));
  if (!wire.id.has_value()) {
    return std::unexpected(MissingRequired(call.name, "id"));
  }
  std::string trimmed_id = TrimAsciiWhitespace(*wire.id);
  if (trimmed_id.empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "bash_stop: id must be a non-empty string");
  }
  return BashStopArgs{.id = std::move(trimmed_id)};
}

pike::Result<GrepParams> ValidateGrep(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<GrepWire>(call.name, call.arguments)));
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
  return GrepParams{
      .pattern = std::move(*wire.pattern),
      .path = std::move(wire.path),
      .glob = std::move(wire.glob),
      .ignore_case = wire.ignore_case.value_or(false),
      .literal = wire.literal.value_or(false),
      .context = wire.context.value_or(0),
      .limit = wire.limit.value_or(kDefaultGrepLimit),
  };
}

pike::Result<FindParams> ValidateFind(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<FindWire>(call.name, call.arguments)));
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
  return FindParams{
      .pattern = std::move(*wire.pattern),
      .path = std::move(wire.path),
      .limit = wire.limit.value_or(kDefaultFindLimit),
  };
}

pike::Result<LsParams> ValidateLs(const ToolCallRequest& call) {
  const std::string_view raw = call.arguments.empty()
                                   ? std::string_view{"{}"}
                                   : std::string_view{call.arguments};
  PIKE_ASSIGN_OR_RETURN(auto wire, (ParseArguments<LsWire>(call.name, raw)));
  if (wire.limit.has_value() && *wire.limit == 0) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "ls: limit must be >= 1");
  }
  return LsParams{
      .path = std::move(wire.path),
      .limit = wire.limit.value_or(kDefaultLsLimit),
  };
}

pike::Result<ToolSearchArgs> ValidateToolSearch(const ToolCallRequest& call) {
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
      .limit = wire.limit.value_or(kDefaultToolSearchLimit),
  };
}

template <bool IncludeBackgroundTools>
consteval std::size_t CountDefaultActiveBuiltinTools() noexcept {
  std::size_t count = 0;
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.default_active &&
        (IncludeBackgroundTools || !spec.requires_background_tasks)) {
      ++count;
    }
  }
  return count;
}

template <bool IncludeBackgroundTools>
consteval auto MakeDefaultActiveTools() noexcept {
  std::array<std::string_view,
             CountDefaultActiveBuiltinTools<IncludeBackgroundTools>()>
      names{};
  std::size_t idx = 0;
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.default_active &&
        (IncludeBackgroundTools || !spec.requires_background_tasks)) {
      names[idx++] = spec.name;
    }
  }
  return names;
}

constexpr auto kDefaultActiveToolsForegroundOnly =
    MakeDefaultActiveTools<false>();
constexpr auto kDefaultActiveToolsWithBackground =
    MakeDefaultActiveTools<true>();

}  // namespace

std::span<const ToolSpec> BuiltinToolSpecs() noexcept { return kToolSpecs; }

std::span<const std::string_view> DefaultActiveToolNames(
    bool background_tasks_enabled) noexcept {
  return background_tasks_enabled
             ? std::span<
                   const std::string_view>{kDefaultActiveToolsWithBackground}
             : std::span<const std::string_view>{
                   kDefaultActiveToolsForegroundOnly};
}

const ToolSpec* FindTool(std::string_view name,
                         bool background_tasks_enabled) noexcept {
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.name == name) {
      if (spec.requires_background_tasks && !background_tasks_enabled) {
        return nullptr;
      }
      return &spec;
    }
  }
  return nullptr;
}

std::string_view BashParametersSchema(bool background_tasks_enabled) noexcept {
  return background_tasks_enabled ? kBashSchemaWithBackground
                                  : kBashSchemaForegroundOnly;
}

bool IsCoreBuiltinToolName(std::string_view name,
                           bool background_tasks_enabled) noexcept {
  const ToolSpec* spec = FindTool(name, background_tasks_enabled);
  return spec != nullptr && spec->exposure == ToolExposure::kDirect;
}

bool IsMcpToolName(std::string_view name) noexcept {
  return name.starts_with("mcp__") || name == "list_mcp_resources" ||
         name == "list_mcp_resource_templates" || name == "read_mcp_resource";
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

ToolOutcome OkOutcome(const ToolCallRequest& request, std::string content) {
  return ToolOutcome{.tool_call_id = request.id,
                     .name = request.name,
                     .success = true,
                     .content = std::move(content),
                     .error = {}};
}

ToolOutcome FailOutcome(const ToolCallRequest& request, pike::Error error,
                        std::string detail) {
  return ToolOutcome{.tool_call_id = request.id,
                     .name = request.name,
                     .success = false,
                     .content = std::move(detail),
                     .error = std::move(error)};
}

pike::Result<ValidatedArgs> ValidateBuiltinArguments(
    ToolKind kind, const ToolCallRequest& call,
    const BuiltinValidationOptions& options) {
  switch (kind) {
    case ToolKind::kRead: {
      PIKE_ASSIGN_OR_RETURN(ReadArgs args, ValidateRead(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kWrite: {
      PIKE_ASSIGN_OR_RETURN(WriteArgs args, ValidateWrite(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kEdit: {
      PIKE_ASSIGN_OR_RETURN(EditArgs args, ValidateEdit(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kBash: {
      PIKE_ASSIGN_OR_RETURN(BashArgs args, ValidateBash(call, options));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kBashStop: {
      PIKE_ASSIGN_OR_RETURN(BashStopArgs args, ValidateBashStop(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kGrep: {
      PIKE_ASSIGN_OR_RETURN(GrepParams args, ValidateGrep(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kFind: {
      PIKE_ASSIGN_OR_RETURN(FindParams args, ValidateFind(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kLs: {
      PIKE_ASSIGN_OR_RETURN(LsParams args, ValidateLs(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kToolSearch: {
      PIKE_ASSIGN_OR_RETURN(ToolSearchArgs args, ValidateToolSearch(call));
      return ValidatedArgs{std::move(args)};
    }
  }
  return pike::Fail(pike::ErrorCode::kInternal, "unreachable tool kind");
}

pike::Status ValidateDynamicArgumentsJson(std::string_view tool_name,
                                          std::string_view raw_arguments) {
  const std::string_view arguments =
      raw_arguments.empty() ? std::string_view{"{}"} : raw_arguments;
  glz::generic document{};
  if (const auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(
          document, arguments);
      ec) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      std::string{tool_name} +
                          ": arguments are not valid JSON: " +
                          glz::format_error(ec, arguments));
  }
  if (!document.is_object()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool_name} + ": arguments must be a JSON object");
  }
  return pike::Ok();
}

pike::Status ValidateDynamicParametersSchema(std::string_view tool_name,
                                             std::string_view schema_json) {
  glz::generic schema{};
  if (const auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(
          schema, schema_json);
      ec) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "dynamic tool '" + std::string{tool_name} +
                          "' has an invalid parameters schema: " +
                          glz::format_error(ec, schema_json));
  }
  if (!schema.is_object()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "dynamic tool '" + std::string{tool_name} +
                          "' parameters schema must be a JSON object");
  }
  return pike::Ok();
}

}  // namespace detail

}  // namespace pike::tools
