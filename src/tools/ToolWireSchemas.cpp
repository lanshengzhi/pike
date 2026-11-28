#include "ToolWireSchemas.hpp"

#include "pike/code_intel/PatchApplier.hpp"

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
  std::optional<std::string> old_text{};
  std::optional<std::string> new_text{};
};

struct EditWire {
  std::optional<std::string> path{};
  std::optional<std::vector<EditPairWire>> edits{};
};

// `timeout` is in seconds.
struct BashWire {
  std::optional<std::string> command{};
  std::optional<double> timeout{};
};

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

struct SessionSearchWire {
  std::optional<std::string> query{};
  std::optional<bool> all_workspaces{};
  std::optional<std::uint64_t> limit{};
};

struct ToolSearchWire {
  std::optional<std::string> query{};
  std::optional<std::uint64_t> limit{};
};

struct ExecCommandWire {
  std::optional<std::string> cmd{};
  std::optional<std::string> workdir{};
  std::optional<std::uint64_t> yield_time_ms{};
  std::optional<bool> tty{};
  std::optional<bool> sandbox_allow_network{};
};

struct WriteStdinWire {
  std::optional<std::string> session_id{};
  std::optional<std::string> chars{};
  std::optional<std::uint64_t> yield_time_ms{};
};

struct ManageProcessWire {
  std::optional<std::string> action{};
  std::optional<std::string> session_id{};
  std::optional<std::uint64_t> cols{};
  std::optional<std::uint64_t> rows{};
};

struct ApplyPatchWire {
  std::optional<std::string> patch{};
};

struct RepoOutlineWire {
  std::optional<std::string> path{};
  std::optional<std::uint64_t> max_files{};
};

struct ReadSymbolWire {
  std::optional<std::string> path{};
  std::optional<std::string> symbol{};
};

struct DelegateAgentWire {
  std::optional<std::string> role{};
  std::optional<std::string> task{};
  std::optional<std::string> model{};
  std::optional<std::string> mode{};
};

struct WaitAgentsWire {
  std::optional<std::vector<std::string>> agent_ids{};
};

struct SubagentResultJsonWire {
  std::string agent_id{};
  std::string role{};
  std::string status{};
  bool success{true};
  std::string summary{};
  std::optional<std::string> worktree_path{};
  std::optional<std::string> git_status{};
  std::optional<std::string> git_diff_stat{};
};

struct SubagentAsyncStartedJsonWire {
  std::string agent_id{};
  std::string role{};
  std::string status{"running"};
};

struct SubagentWaitJsonWire {
  std::vector<SubagentResultJsonWire> results{};
};

}  // namespace tool_wire

namespace detail {

namespace {

using namespace tool_wire;

constexpr std::uint64_t kMaxTimeoutMs = 2'147'483'647ULL;

// ---- Built-in tool schema derivation ---------------------------------------

struct FieldMeta {
  std::string_view key{};
  std::string_view description{};
  bool required{false};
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

constexpr std::array<FieldMeta, 3> kSessionSearchFields{{
    {.key = "query",
     .description =
         "FTS5 search query over past session prompts, assistant replies, "
         "commands, and tool outputs.",
     .required = true},
    {.key = "all_workspaces",
     .description =
         "Search across all workspaces instead of only the current workspace "
         "(default: false)."},
    {.key = "limit",
     .description = "Maximum number of ranked hits to return (default: 10).",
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

constexpr std::array<FieldMeta, 5> kExecCommandFields{{
    {.key = "cmd",
     .description = "Shell command to execute in a PTY or pipe session.",
     .required = true},
    {.key = "workdir",
     .description =
         "Optional working directory (relative to workspace or absolute)."},
    {.key = "yield_time_ms",
     .description =
         "Maximum milliseconds to wait before backgrounding (default: 10000).",
     .minimum = 0,
     .has_minimum = true},
    {.key = "tty",
     .description = "Allocate an interactive PTY (default: true)."},
    {.key = "sandbox_allow_network",
     .description =
         "Request network access when Linux sandbox is enabled (optional)."},
}};

constexpr std::array<FieldMeta, 3> kWriteStdinFields{{
    {.key = "session_id",
     .description = "Running process session ID returned by exec_command.",
     .required = true},
    {.key = "chars",
     .description =
         "Characters to write to stdin (default: empty to poll output)."},
    {.key = "yield_time_ms",
     .description =
         "Maximum milliseconds to wait for output or exit (default: 5000).",
     .minimum = 0,
     .has_minimum = true},
}};

constexpr std::array<FieldMeta, 4> kManageProcessFields{{
    {.key = "action",
     .description = "Action to perform: 'list', 'kill', or 'resize'.",
     .required = true},
    {.key = "session_id",
     .description = "Target session ID (required for 'kill' and 'resize')."},
    {.key = "cols",
     .description = "PTY width in columns (required for 'resize').",
     .minimum = 1,
     .has_minimum = true},
    {.key = "rows",
     .description = "PTY height in rows (required for 'resize').",
     .minimum = 1,
     .has_minimum = true},
}};

constexpr std::array<FieldMeta, 1> kApplyPatchFields{{
    {.key = "patch",
     .description = "Multi-file patch text delimited by '*** Begin Patch' and "
                    "'*** End Patch'.",
     .required = true},
}};

constexpr std::array<FieldMeta, 2> kRepoOutlineFields{{
    {.key = "path",
     .description = "Directory or file to outline (default: workspace root)."},
    {.key = "max_files",
     .description = "Maximum source files to index (default: 100).",
     .minimum = 1,
     .has_minimum = true},
}};

constexpr std::array<FieldMeta, 2> kReadSymbolFields{{
    {.key = "path",
     .description = "Source file containing the symbol.",
     .required = true},
    {.key = "symbol",
     .description = "Symbol name or qualified name to read.",
     .required = true},
}};

constexpr std::array<FieldMeta, 4> kDelegateAgentFields{{
    {.key = "role",
     .description = "Subagent role: 'explore' (read-only codebase search), "
                    "'worker' (isolated git worktree coding), or 'reviewer' "
                    "(clean-context code/spec verification).",
     .required = true},
    {.key = "task",
     .description = "Self-contained task instructions for the child subagent.",
     .required = true},
    {.key = "model",
     .description = "Optional model identifier override for the subagent."},
    {.key = "mode",
     .description = "Execution mode: 'wait' (default, await completion) or "
                    "'async' (start in background and return agent_id)."},
}};

constexpr std::array<FieldMeta, 1> kWaitAgentsFields{{
    {.key = "agent_ids",
     .description =
         "List of running async subagent IDs returned by delegate_agent.",
     .required = true,
     .min_items = 1},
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
  } else if constexpr (std::same_as<W, SessionSearchWire>) {
    return kSessionSearchFields;
  } else if constexpr (std::same_as<W, ToolSearchWire>) {
    return kToolSearchFields;
  } else if constexpr (std::same_as<W, ExecCommandWire>) {
    return kExecCommandFields;
  } else if constexpr (std::same_as<W, WriteStdinWire>) {
    return kWriteStdinFields;
  } else if constexpr (std::same_as<W, ManageProcessWire>) {
    return kManageProcessFields;
  } else if constexpr (std::same_as<W, ApplyPatchWire>) {
    return kApplyPatchFields;
  } else if constexpr (std::same_as<W, RepoOutlineWire>) {
    return kRepoOutlineFields;
  } else if constexpr (std::same_as<W, ReadSymbolWire>) {
    return kReadSymbolFields;
  } else if constexpr (std::same_as<W, DelegateAgentWire>) {
    return kDelegateAgentFields;
  } else if constexpr (std::same_as<W, WaitAgentsWire>) {
    return kWaitAgentsFields;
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

template <typename W, std::size_t I>
constexpr void EmitPublishedProperty(auto& out, bool& first) {
  const FieldMeta field = FieldTableFor<W>()[I];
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
  if (!field.required) {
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
static_assert(FieldTableLockedToStruct<GrepWire>());
static_assert(FieldTableLockedToStruct<FindWire>());
static_assert(FieldTableLockedToStruct<LsWire>());
static_assert(FieldTableLockedToStruct<SessionSearchWire>());
static_assert(FieldTableLockedToStruct<ToolSearchWire>());
static_assert(FieldTableLockedToStruct<ExecCommandWire>());
static_assert(FieldTableLockedToStruct<WriteStdinWire>());
static_assert(FieldTableLockedToStruct<ManageProcessWire>());
static_assert(FieldTableLockedToStruct<ApplyPatchWire>());
static_assert(FieldTableLockedToStruct<RepoOutlineWire>());
static_assert(FieldTableLockedToStruct<ReadSymbolWire>());
static_assert(FieldTableLockedToStruct<DelegateAgentWire>());
static_assert(FieldTableLockedToStruct<WaitAgentsWire>());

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
constexpr const auto& kSessionSearchSchemaText =
    SchemaTextFor<SessionSearchWire>::kValue;
constexpr std::string_view kSessionSearchSchema{
    kSessionSearchSchemaText.chars.data(), kSessionSearchSchemaText.length};
constexpr const auto& kToolSearchSchemaText =
    SchemaTextFor<ToolSearchWire>::kValue;
constexpr std::string_view kToolSearchSchema{kToolSearchSchemaText.chars.data(),
                                             kToolSearchSchemaText.length};
constexpr const auto& kExecCommandSchemaText =
    SchemaTextFor<ExecCommandWire>::kValue;
constexpr std::string_view kExecCommandSchema{
    kExecCommandSchemaText.chars.data(), kExecCommandSchemaText.length};
constexpr const auto& kWriteStdinSchemaText =
    SchemaTextFor<WriteStdinWire>::kValue;
constexpr std::string_view kWriteStdinSchema{kWriteStdinSchemaText.chars.data(),
                                             kWriteStdinSchemaText.length};
constexpr const auto& kManageProcessSchemaText =
    SchemaTextFor<ManageProcessWire>::kValue;
constexpr std::string_view kManageProcessSchema{
    kManageProcessSchemaText.chars.data(), kManageProcessSchemaText.length};
constexpr const auto& kApplyPatchSchemaText =
    SchemaTextFor<ApplyPatchWire>::kValue;
constexpr std::string_view kApplyPatchSchema{kApplyPatchSchemaText.chars.data(),
                                             kApplyPatchSchemaText.length};
constexpr const auto& kRepoOutlineSchemaText =
    SchemaTextFor<RepoOutlineWire>::kValue;
constexpr std::string_view kRepoOutlineSchema{
    kRepoOutlineSchemaText.chars.data(), kRepoOutlineSchemaText.length};
constexpr const auto& kReadSymbolSchemaText =
    SchemaTextFor<ReadSymbolWire>::kValue;
constexpr std::string_view kReadSymbolSchema{kReadSymbolSchemaText.chars.data(),
                                             kReadSymbolSchemaText.length};
constexpr const auto& kDelegateAgentSchemaText =
    SchemaTextFor<DelegateAgentWire>::kValue;
constexpr std::string_view kDelegateAgentSchema{
    kDelegateAgentSchemaText.chars.data(), kDelegateAgentSchemaText.length};
constexpr const auto& kWaitAgentsSchemaText =
    SchemaTextFor<WaitAgentsWire>::kValue;
constexpr std::string_view kWaitAgentsSchema{kWaitAgentsSchemaText.chars.data(),
                                             kWaitAgentsSchemaText.length};

constexpr auto kToolSpecs = std::to_array<ToolSpec>({
    ToolSpec{
        .name = "read",
        .kind = ToolKind::kRead,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet = "Read file contents",
        .description =
            "Read the contents of a file. Supports text files and images "
            "(jpg, png, gif, webp, bmp). Images are sent as attachments. For "
            "text files, output is truncated to 2000 lines or 50KB (whichever "
            "is hit first). Use offset/limit for large files.",
        .parameters_schema = kReadSchema,
    },
    ToolSpec{
        .name = "bash",
        .kind = ToolKind::kBash,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet = "Execute bash commands",
        .description =
            "Execute a bash command in the current working directory. Returns "
            "stdout and stderr. Optionally provide a timeout in seconds.",
        .parameters_schema = kBashSchema,
    },
    ToolSpec{
        .name = "edit",
        .kind = ToolKind::kEdit,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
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
        .prompt_snippet = "List directory contents",
        .description =
            "List directory contents. Returns entries sorted alphabetically, "
            "with '/' suffix for directories. Includes dotfiles. Output is "
            "truncated to 500 entries or 50KB (whichever is hit first).",
        .parameters_schema = kLsSchema,
    },
    ToolSpec{
        .name = "session_search",
        .kind = ToolKind::kSessionSearch,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet =
            "Search past coding sessions via FTS5 full-text search",
        .description =
            "Search past coding sessions stored in Pike's SQLite FTS5 store. "
            "Returns ranked snippets with session_id, title, record kind, and "
            "timestamp.",
        .parameters_schema = kSessionSearchSchema,
    },
    ToolSpec{
        .name = "exec_command",
        .kind = ToolKind::kExecCommand,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet =
            "Run commands in an interactive PTY/sandbox session with "
            "background yield",
        .description =
            "Execute a shell command in an interactive PTY or pipe session "
            "under Linux Landlock sandbox policy. Waits up to yield_time_ms "
            "and either returns the exit result or backgrounds the live "
            "session.",
        .parameters_schema = kExecCommandSchema,
    },
    ToolSpec{
        .name = "write_stdin",
        .kind = ToolKind::kWriteStdin,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet =
            "Send input to or poll output from a running exec_command session",
        .description =
            "Send characters to a running exec_command PTY/pipe session (or "
            "pass empty chars to poll incremental output) and wait up to "
            "yield_time_ms.",
        .parameters_schema = kWriteStdinSchema,
    },
    ToolSpec{
        .name = "manage_process",
        .kind = ToolKind::kManageProcess,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet = "List, kill, or resize background process sessions",
        .description =
            "List, kill, or resize managed background PTY/pipe sessions.",
        .parameters_schema = kManageProcessSchema,
    },
    ToolSpec{
        .name = "apply_patch",
        .kind = ToolKind::kApplyPatch,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet =
            "Atomically apply multi-file '*** Begin Patch' changes",
        .description =
            "Atomically apply a multi-file '*** Begin Patch' ... "
            "'*** End Patch' specification (Add/Update/Move/Delete File).",
        .parameters_schema = kApplyPatchSchema,
    },
    ToolSpec{
        .name = "repo_outline",
        .kind = ToolKind::kRepoOutline,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet =
            "Extract structural symbol outlines across source files",
        .description =
            "Extract a compact structural symbol outline across files in a "
            "directory or single source file (C/C++ via tree-sitter AST; "
            "Python, Rust, Go, and TypeScript/JavaScript via lexical "
            "declaration scanners).",
        .parameters_schema = kRepoOutlineSchema,
    },
    ToolSpec{
        .name = "read_symbol",
        .kind = ToolKind::kReadSymbol,
        .read_only = true,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet =
            "Read the exact source lines of a named symbol definition",
        .description =
            "Read the exact numbered source lines of a named class, struct, "
            "trait, impl method, function, or arrow-function definition in "
            "C/C++, Python, Rust, Go, or TypeScript/JavaScript without "
            "loading the whole file.",
        .parameters_schema = kReadSymbolSchema,
    },
    ToolSpec{
        .name = "delegate_agent",
        .kind = ToolKind::kDelegateAgent,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet =
            "Spawn an explore, worker, or reviewer subagent session",
        .description =
            "Spawn a child subagent session ('explore' read-only researcher, "
            "'worker' isolated git-worktree implementer, or 'reviewer' "
            "clean-context verifier). Set mode='async' to run concurrently and "
            "collect via wait_agents.",
        .parameters_schema = kDelegateAgentSchema,
    },
    ToolSpec{
        .name = "wait_agents",
        .kind = ToolKind::kWaitAgents,
        .read_only = false,
        .exposure = ToolExposure::kDirect,
        .prompt_snippet =
            "Await completion of async subagents started by delegate_agent",
        .description =
            "Await completion of one or more async child subagents started via "
            "delegate_agent(mode='async') and return their results in order.",
        .parameters_schema = kWaitAgentsSchema,
    },
    ToolSpec{
        .name = "tool_search",
        .kind = ToolKind::kToolSearch,
        .read_only = false,
        .exposure = ToolExposure::kModelOnly,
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

pike::Result<ReadArgs> ValidateRead(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<ReadWire>(call.name, call.arguments)));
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

pike::Result<BashArgs> ValidateBash(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<BashWire>(call.name, call.arguments)));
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

pike::Result<SessionSearchArgs> ValidateSessionSearch(
    const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire, (ParseArguments<SessionSearchWire>(
                                       call.name, call.arguments)));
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
                      "session_search: query must not be empty");
  }
  if (wire.limit.has_value() && *wire.limit == 0) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "session_search: limit must be >= 1");
  }
  return SessionSearchArgs{
      .query = std::move(*wire.query),
      .all_workspaces = wire.all_workspaces.value_or(false),
      .limit = std::min<std::uint64_t>(wire.limit.value_or(10), 100),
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

pike::Result<ExecCommandArgs> ValidateExecCommand(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(
      auto wire, (ParseArguments<ExecCommandWire>(call.name, call.arguments)));
  if (!wire.cmd.has_value()) {
    return std::unexpected(MissingRequired(call.name, "cmd"));
  }
  if (wire.cmd->empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "exec_command: cmd must be a non-empty string");
  }
  return ExecCommandArgs{
      .cmd = std::move(*wire.cmd),
      .workdir = std::move(wire.workdir),
      .yield_time_ms = wire.yield_time_ms.value_or(10000),
      .tty = wire.tty.value_or(true),
      .sandbox_allow_network = wire.sandbox_allow_network,
  };
}

pike::Result<WriteStdinArgs> ValidateWriteStdin(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(
      auto wire, (ParseArguments<WriteStdinWire>(call.name, call.arguments)));
  if (!wire.session_id.has_value()) {
    return std::unexpected(MissingRequired(call.name, "session_id"));
  }
  if (wire.session_id->empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "write_stdin: session_id must be a non-empty string");
  }
  return WriteStdinArgs{
      .session_id = std::move(*wire.session_id),
      .chars = wire.chars.value_or(""),
      .yield_time_ms = wire.yield_time_ms.value_or(5000),
  };
}

pike::Result<ManageProcessArgs> ValidateManageProcess(
    const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire, (ParseArguments<ManageProcessWire>(
                                       call.name, call.arguments)));
  if (!wire.action.has_value()) {
    return std::unexpected(MissingRequired(call.name, "action"));
  }
  ManageProcessAction act = ManageProcessAction::kList;
  if (*wire.action == "list") {
    act = ManageProcessAction::kList;
  } else if (*wire.action == "kill") {
    act = ManageProcessAction::kKill;
  } else if (*wire.action == "resize") {
    act = ManageProcessAction::kResize;
  } else {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "manage_process: action must be 'list', 'kill', or 'resize'");
  }
  if ((act == ManageProcessAction::kKill ||
       act == ManageProcessAction::kResize) &&
      (!wire.session_id.has_value() || wire.session_id->empty())) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "manage_process: session_id is required for 'kill' and 'resize'");
  }
  if (act == ManageProcessAction::kResize) {
    if (!wire.cols.has_value() || !wire.rows.has_value() || *wire.cols == 0 ||
        *wire.rows == 0 || *wire.cols > 65535 || *wire.rows > 65535) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "manage_process: positive cols and rows (<= 65535) are required for "
          "'resize'");
    }
  }
  return ManageProcessArgs{
      .action = act,
      .session_id = std::move(wire.session_id),
      .cols = wire.cols.has_value()
                  ? std::optional<std::uint16_t>{static_cast<std::uint16_t>(
                        *wire.cols)}
                  : std::nullopt,
      .rows = wire.rows.has_value()
                  ? std::optional<std::uint16_t>{static_cast<std::uint16_t>(
                        *wire.rows)}
                  : std::nullopt,
  };
}

pike::Result<ApplyPatchArgs> ValidateApplyPatch(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(
      auto wire, (ParseArguments<ApplyPatchWire>(call.name, call.arguments)));
  if (!wire.patch.has_value()) {
    return std::unexpected(MissingRequired(call.name, "patch"));
  }
  if (wire.patch->empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "apply_patch: patch must be a non-empty string");
  }
  return ApplyPatchArgs{.patch = std::move(*wire.patch)};
}

pike::Result<RepoOutlineArgs> ValidateRepoOutline(const ToolCallRequest& call) {
  const std::string_view raw = call.arguments.empty()
                                   ? std::string_view{"{}"}
                                   : std::string_view{call.arguments};
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<RepoOutlineWire>(call.name, raw)));
  if (wire.max_files.has_value() && *wire.max_files == 0) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "repo_outline: max_files must be >= 1");
  }
  return RepoOutlineArgs{
      .path = std::move(wire.path),
      .max_files = std::min<std::uint64_t>(wire.max_files.value_or(100), 1000),
  };
}

pike::Result<ReadSymbolArgs> ValidateReadSymbol(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(
      auto wire, (ParseArguments<ReadSymbolWire>(call.name, call.arguments)));
  if (!wire.path.has_value()) {
    return std::unexpected(MissingRequired(call.name, "path"));
  }
  if (!wire.symbol.has_value()) {
    return std::unexpected(MissingRequired(call.name, "symbol"));
  }
  if (wire.path->empty() || wire.symbol->empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "read_symbol: path and symbol must be non-empty strings");
  }
  return ReadSymbolArgs{
      .path = std::move(*wire.path),
      .symbol = std::move(*wire.symbol),
  };
}

pike::Result<SubagentDelegateRequest> ValidateDelegateAgent(
    const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire, (ParseArguments<DelegateAgentWire>(
                                       call.name, call.arguments)));
  if (!wire.role.has_value()) {
    return std::unexpected(MissingRequired(call.name, "role"));
  }
  if (!wire.task.has_value()) {
    return std::unexpected(MissingRequired(call.name, "task"));
  }
  SubagentRole role = SubagentRole::kExplore;
  if (*wire.role == "explore") {
    role = SubagentRole::kExplore;
  } else if (*wire.role == "worker") {
    role = SubagentRole::kWorker;
  } else if (*wire.role == "reviewer") {
    role = SubagentRole::kReviewer;
  } else {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "delegate_agent: role must be 'explore', 'worker', or 'reviewer'");
  }
  if (wire.task->empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "delegate_agent: task must be a non-empty string");
  }
  SubagentRunMode mode = SubagentRunMode::kWait;
  if (wire.mode.has_value() && !wire.mode->empty()) {
    if (*wire.mode == "wait") {
      mode = SubagentRunMode::kWait;
    } else if (*wire.mode == "async") {
      mode = SubagentRunMode::kAsync;
    } else {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "delegate_agent: mode must be 'wait' or 'async'");
    }
  }
  if (wire.model.has_value() && wire.model->empty()) {
    wire.model.reset();
  }
  return SubagentDelegateRequest{
      .role = role,
      .task = std::move(*wire.task),
      .model = std::move(wire.model),
      .mode = mode,
  };
}

pike::Result<WaitAgentsArgs> ValidateWaitAgents(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(
      auto wire, (ParseArguments<WaitAgentsWire>(call.name, call.arguments)));
  if (!wire.agent_ids.has_value()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "wait_agents: missing required array field 'agent_ids'");
  }
  if (wire.agent_ids->empty()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "wait_agents: agent_ids must contain at least one agent id");
  }
  for (const std::string& id : *wire.agent_ids) {
    if (id.empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "wait_agents: agent_ids entries must be non-empty");
    }
  }
  return WaitAgentsArgs{.agent_ids = std::move(*wire.agent_ids)};
}

SubagentResultJsonWire ToSubagentJsonWire(const SubagentRunResult& res) {
  return SubagentResultJsonWire{
      .agent_id = res.agent_id,
      .role = std::string{SubagentRoleName(res.role)},
      .status = res.status,
      .success = res.success,
      .summary = res.summary,
      .worktree_path = res.worktree_path.empty()
                           ? std::nullopt
                           : std::optional<std::string>{res.worktree_path},
      .git_status = res.git_status.empty()
                        ? std::nullopt
                        : std::optional<std::string>{res.git_status},
      .git_diff_stat = res.git_diff_stat.empty()
                           ? std::nullopt
                           : std::optional<std::string>{res.git_diff_stat},
  };
}

std::string FormatSingleSubagentText(const SubagentRunResult& res) {
  std::string out = "agent_id: " + res.agent_id +
                    "\nrole: " + std::string{SubagentRoleName(res.role)} +
                    "\nstatus: " + res.status;
  if (!res.worktree_path.empty()) {
    out += "\nworktree_path: " + res.worktree_path;
  }
  if (!res.git_status.empty()) {
    out += "\ngit_status:\n" + res.git_status;
  }
  if (!res.git_diff_stat.empty()) {
    out += "\ngit_diff_stat:\n" + res.git_diff_stat;
  }
  if (!res.summary.empty()) {
    out += "\nsummary:\n" + res.summary;
  }
  return out;
}

consteval std::size_t CountDirectBuiltinTools() noexcept {
  std::size_t count = 0;
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.exposure == ToolExposure::kDirect) {
      ++count;
    }
  }
  return count;
}

constexpr auto kDefaultActiveTools = []() consteval {
  std::array<std::string_view, CountDirectBuiltinTools()> names{};
  std::size_t idx = 0;
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.exposure == ToolExposure::kDirect) {
      names[idx++] = spec.name;
    }
  }
  return names;
}();

}  // namespace

std::span<const ToolSpec> BuiltinToolSpecs() noexcept { return kToolSpecs; }

std::span<const std::string_view> DefaultActiveToolNames() noexcept {
  return kDefaultActiveTools;
}

const ToolSpec* FindTool(std::string_view name) noexcept {
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.name == name) {
      return &spec;
    }
  }
  return nullptr;
}

bool IsCoreBuiltinToolName(std::string_view name) noexcept {
  const ToolSpec* spec = FindTool(name);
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

ToolOutcome FormatSubagentDelegateOutcome(const ToolCallRequest& request,
                                          const SubagentRunResult& result) {
  if (result.status == "running") {
    const SubagentAsyncStartedJsonWire wire{
        .agent_id = result.agent_id,
        .role = std::string{SubagentRoleName(result.role)},
        .status = "running",
    };
    std::string json = glz::write_json(wire).value_or("{}");
    ToolOutcome ok = OkOutcome(request, json);
    ok.structured_json = std::move(json);
    return ok;
  }
  const SubagentResultJsonWire wire = ToSubagentJsonWire(result);
  std::string json = glz::write_json(wire).value_or("{}");
  std::string text = FormatSingleSubagentText(result);
  if (!result.success) {
    ToolOutcome fail =
        FailOutcome(request,
                    pike::MakeError(pike::ErrorCode::kToolExecutionFailed,
                                    result.summary.empty() ? "subagent failed"
                                                           : result.summary),
                    std::move(text));
    fail.structured_json = std::move(json);
    return fail;
  }
  ToolOutcome ok = OkOutcome(request, std::move(text));
  ok.structured_json = std::move(json);
  return ok;
}

ToolOutcome FormatSubagentWaitOutcome(
    const ToolCallRequest& request,
    std::span<const SubagentRunResult> results) {
  SubagentWaitJsonWire wire{};
  wire.results.reserve(results.size());
  std::string text;
  for (std::size_t i = 0; i < results.size(); ++i) {
    wire.results.push_back(ToSubagentJsonWire(results[i]));
    if (i > 0) {
      text += "\n---\n";
    }
    text += FormatSingleSubagentText(results[i]);
  }
  std::string json = glz::write_json(wire).value_or("{}");
  ToolOutcome ok = OkOutcome(request, std::move(text));
  ok.structured_json = std::move(json);
  return ok;
}

pike::Result<ValidatedArgs> ValidateBuiltinArguments(
    ToolKind kind, const ToolCallRequest& call) {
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
      PIKE_ASSIGN_OR_RETURN(BashArgs args, ValidateBash(call));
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
    case ToolKind::kSessionSearch: {
      PIKE_ASSIGN_OR_RETURN(SessionSearchArgs args,
                            ValidateSessionSearch(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kToolSearch: {
      PIKE_ASSIGN_OR_RETURN(ToolSearchArgs args, ValidateToolSearch(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kExecCommand: {
      PIKE_ASSIGN_OR_RETURN(ExecCommandArgs args, ValidateExecCommand(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kWriteStdin: {
      PIKE_ASSIGN_OR_RETURN(WriteStdinArgs args, ValidateWriteStdin(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kManageProcess: {
      PIKE_ASSIGN_OR_RETURN(ManageProcessArgs args,
                            ValidateManageProcess(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kApplyPatch: {
      PIKE_ASSIGN_OR_RETURN(ApplyPatchArgs args, ValidateApplyPatch(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kRepoOutline: {
      PIKE_ASSIGN_OR_RETURN(RepoOutlineArgs args, ValidateRepoOutline(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kReadSymbol: {
      PIKE_ASSIGN_OR_RETURN(ReadSymbolArgs args, ValidateReadSymbol(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kDelegateAgent: {
      PIKE_ASSIGN_OR_RETURN(SubagentDelegateRequest args,
                            ValidateDelegateAgent(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kWaitAgents: {
      PIKE_ASSIGN_OR_RETURN(WaitAgentsArgs args, ValidateWaitAgents(call));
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

namespace {

constexpr glz::opts kLenientInspectJson{.error_on_unknown_keys = false};

std::string_view TrimAsciiWhitespaceView(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' ||
                         sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' ||
                         sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return sv;
}

template <typename Wire>
pike::Result<Wire> ParseWireForInspection(std::string_view tool_name,
                                          std::string_view effective_json) {
  Wire wire{};
  if (const auto ec = glz::read<kLenientInspectJson>(wire, effective_json);
      ec) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      std::string{tool_name} + ": malformed arguments: " +
                          glz::format_error(ec, effective_json));
  }
  return wire;
}

template <typename Wire>
pike::Result<ToolCallTargets> InspectOptionalReadPathTool(
    std::string_view tool_name, std::string_view effective_json) {
  PIKE_ASSIGN_OR_RETURN(const auto wire, (ParseWireForInspection<Wire>(
                                             tool_name, effective_json)));
  ToolCallTargets targets{};
  targets.read_paths.emplace_back(
      (wire.path.has_value() && !wire.path->empty()) ? *wire.path : ".");
  return targets;
}

template <typename Wire>
pike::Result<ToolCallTargets> InspectRequiredPathTool(
    std::string_view tool_name, std::string_view effective_json,
    bool is_write) {
  PIKE_ASSIGN_OR_RETURN(const auto wire, (ParseWireForInspection<Wire>(
                                             tool_name, effective_json)));
  if (!wire.path.has_value() || wire.path->empty()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool_name} + " requires a non-empty string 'path'");
  }
  ToolCallTargets targets{};
  if (is_write) {
    targets.write_paths.push_back(*wire.path);
  } else {
    targets.read_paths.push_back(*wire.path);
  }
  return targets;
}

}  // namespace

pike::Result<ToolCallTargets> InspectToolCallTargets(
    std::string_view tool_name, std::string_view arguments_json) {
  const std::string_view trimmed = TrimAsciiWhitespaceView(arguments_json);
  const std::string_view effective_json =
      trimmed.empty() ? std::string_view{"{}"} : trimmed;
  PIKE_TRY(detail::ValidateDynamicArgumentsJson(tool_name, effective_json));

  const detail::ToolSpec* spec = detail::FindTool(tool_name);
  if (spec == nullptr) {
    return ToolCallTargets{};
  }

  switch (spec->kind) {
    case detail::ToolKind::kRead:
      return InspectRequiredPathTool<tool_wire::ReadWire>(
          tool_name, effective_json, /*is_write=*/false);
    case detail::ToolKind::kReadSymbol:
      return InspectRequiredPathTool<tool_wire::ReadSymbolWire>(
          tool_name, effective_json, /*is_write=*/false);
    case detail::ToolKind::kLs:
      return InspectOptionalReadPathTool<tool_wire::LsWire>(tool_name,
                                                            effective_json);
    case detail::ToolKind::kGrep:
      return InspectOptionalReadPathTool<tool_wire::GrepWire>(tool_name,
                                                              effective_json);
    case detail::ToolKind::kFind:
      return InspectOptionalReadPathTool<tool_wire::FindWire>(tool_name,
                                                              effective_json);
    case detail::ToolKind::kRepoOutline:
      return InspectOptionalReadPathTool<tool_wire::RepoOutlineWire>(
          tool_name, effective_json);
    case detail::ToolKind::kWrite:
      return InspectRequiredPathTool<tool_wire::WriteWire>(
          tool_name, effective_json, /*is_write=*/true);
    case detail::ToolKind::kEdit:
      return InspectRequiredPathTool<tool_wire::EditWire>(
          tool_name, effective_json, /*is_write=*/true);
    case detail::ToolKind::kApplyPatch: {
      PIKE_ASSIGN_OR_RETURN(const auto wire,
                            (ParseWireForInspection<tool_wire::ApplyPatchWire>(
                                tool_name, effective_json)));
      if (!wire.patch.has_value() || wire.patch->empty()) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "apply_patch requires a non-empty string 'patch' argument");
      }
      auto paths =
          pike::code_intel::PatchApplier::ExtractTargetPaths(*wire.patch);
      if (!paths.has_value()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "apply_patch parse error: " + paths.error().message);
      }
      if (paths->empty()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "apply_patch contains no file operations");
      }
      ToolCallTargets targets{};
      targets.write_paths = std::move(*paths);
      return targets;
    }
    case detail::ToolKind::kBash: {
      PIKE_ASSIGN_OR_RETURN(const auto wire,
                            (ParseWireForInspection<tool_wire::BashWire>(
                                tool_name, effective_json)));
      if (!wire.command.has_value() || wire.command->empty()) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "bash requires a non-empty string 'command' argument");
      }
      ToolCallTargets targets{};
      targets.shell_command = *wire.command;
      return targets;
    }
    case detail::ToolKind::kExecCommand: {
      PIKE_ASSIGN_OR_RETURN(const auto wire,
                            (ParseWireForInspection<tool_wire::ExecCommandWire>(
                                tool_name, effective_json)));
      if (!wire.cmd.has_value() || wire.cmd->empty()) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "exec_command requires a non-empty string 'cmd' argument");
      }
      ToolCallTargets targets{};
      targets.shell_command = *wire.cmd;
      targets.requests_network = wire.sandbox_allow_network.value_or(false);
      if (wire.workdir.has_value() && !wire.workdir->empty()) {
        targets.workdir = *wire.workdir;
      }
      return targets;
    }
    case detail::ToolKind::kWriteStdin: {
      PIKE_ASSIGN_OR_RETURN(const auto wire,
                            (ParseWireForInspection<tool_wire::WriteStdinWire>(
                                tool_name, effective_json)));
      if (!wire.session_id.has_value() || wire.session_id->empty()) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "write_stdin requires a non-empty string 'session_id' argument");
      }
      ToolCallTargets targets{};
      if (wire.chars.has_value() && !wire.chars->empty()) {
        targets.shell_command = *wire.chars;
      }
      return targets;
    }
    case detail::ToolKind::kSessionSearch:
    case detail::ToolKind::kToolSearch:
    case detail::ToolKind::kManageProcess:
    case detail::ToolKind::kDelegateAgent:
    case detail::ToolKind::kWaitAgents:
      return ToolCallTargets{};
  }
  return pike::Fail(pike::ErrorCode::kInternal, "unreachable tool kind");
}

}  // namespace pike::tools
