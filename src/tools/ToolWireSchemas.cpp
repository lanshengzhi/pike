#include "ToolWireSchemas.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace pike::json {

template <>
struct JsonStruct<pike::tools::detail::WriteArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::WriteArgs;
    return std::tuple{
        Field(
            "path", &T::path,
            {.description = "Path to the file to write (relative or absolute)",
             .required = true}),
        Field("content", &T::content,
              {.description =
                   "Content to write to the file; missing parent directories "
                   "are created",
               .required = true}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::EditPair> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::EditPair;
    return std::tuple{
        Field("old_text", &T::old_text,
              {.description =
                   "Exact text for one targeted replacement. Must occur "
                   "exactly once in the original file and must not overlap "
                   "another edits[].old_text.",
               .required = true}),
        Field("new_text", &T::new_text,
              {.description = "Replacement text for this targeted edit.",
               .required = true}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::EditArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::EditArgs;
    return std::tuple{
        Field("path", &T::path,
              {.description = "Path to the file to edit (relative or absolute)",
               .required = true}),
        Field("edits", &T::edits,
              {.description =
                   "One or more targeted replacements, each matched against "
                   "the original file. Every old_text must be unique and must "
                   "not overlap another edit; merge nearby changes into one "
                   "edit.",
               .required = true,
               .min_items = 1}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::bash_kernel::BashArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::bash_kernel::BashArgs;
    return std::tuple{
        Field("command", &T::command,
              {.description = "Shell command to execute", .required = true}),
        Field("timeout", &T::timeout,
              {.description =
                   "Optional positive timeout in seconds (foreground default: "
                   "120s, clamped to 1800s)"}),
        Field("background", &T::background,
              {.description =
                   "Optional boolean: run as a session background job after a "
                   "short launch observation window"}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::bash_kernel::BashStopArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::bash_kernel::BashStopArgs;
    return std::tuple{
        Field("id", &T::id,
              {.description = "Identifier of the running background job to "
                              "stop (e.g. 'bg_1')",
               .required = true}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::GrepParams> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::GrepParams;
    return std::tuple{
        Field("pattern", &T::pattern,
              {.description = "Search pattern (regex or literal string)",
               .required = true}),
        Field("path", &T::path,
              {.description =
                   "Directory or file to search (default: current directory)"}),
        Field("glob", &T::glob,
              {.description =
                   "Filter files by glob pattern relative to path, e.g. "
                   "'src/**/*.cpp'. Without '/', e.g. '*.cpp', it matches file "
                   "names at any depth"}),
        Field("ignore_case", &T::ignore_case,
              {.description = "Case-insensitive search (default: false)"}),
        Field(
            "literal", &T::literal,
            {.description = "Treat pattern as literal string instead of regex "
                            "(default: false)"}),
        Field("context", &T::context,
              {.description =
                   "Number of lines to show before and after each match "
                   "(default: 0)",
               .minimum = 0}),
        Field("limit", &T::limit,
              {.description = "Maximum number of matches to return "
                              "(default: 100)",
               .minimum = 1}),
        Field("structured", &T::structured,
              {.description =
                   "Return structured JSON with workspace-relative paths and "
                   "line numbers instead of formatted text (default: false)"}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::FindParams> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::FindParams;
    return std::tuple{
        Field("pattern", &T::pattern,
              {.description =
                   "Glob pattern relative to the search directory, e.g. "
                   "'src/**/*.cpp'. Without '/', e.g. '*.cpp', it matches file "
                   "names at any depth",
               .required = true}),
        Field("path", &T::path,
              {.description =
                   "Directory to search in (default: current directory)"}),
        Field("limit", &T::limit,
              {.description = "Maximum number of results (default: 1000)",
               .minimum = 1}),
        Field("structured", &T::structured,
              {.description =
                   "Return structured JSON with workspace-relative paths "
                   "(directly usable in read/edit) and file sizes "
                   "(default: false)"}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::LsParams> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::LsParams;
    return std::tuple{
        Field(
            "path", &T::path,
            {.description = "Directory to list (default: current directory)"}),
        Field("limit", &T::limit,
              {.description = "Maximum number of entries to return "
                              "(default: 500)",
               .minimum = 1}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::ToolSearchArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::ToolSearchArgs;
    return std::tuple{
        Field("query", &T::query,
              {.description = "Search query for deferred tools.",
               .required = true}),
        Field("limit", &T::limit,
              {.description = "Maximum number of tools to return. "
                              "Defaults to 8.",
               .minimum = 1}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::CodemodeArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::CodemodeArgs;
    return std::tuple{
        Field("code", &T::code,
              {.description =
                   "JavaScript source code to execute inside an async function "
                   "body (top-level await and return supported)",
               .required = true}),
        Field("timeout_ms", &T::timeout_ms,
              {.description = "Optional wall-clock timeout in milliseconds "
                              "(default: none)",
               .minimum = 1}),
        Field("max_output_tokens", &T::max_output_tokens,
              {.description = "Optional estimated output token budget override "
                              "(default: 4000)",
               .minimum = 1}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::ReadManyArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::ReadManyArgs;
    return std::tuple{
        Field(
            "paths", &T::paths,
            {.description = "Non-empty list of file or directory paths to read",
             .required = true,
             .min_items = 1}),
        Field("limit", &T::limit,
              {.description =
                   "Optional maximum number of lines to return per file",
               .minimum = 0}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::EditManyFileEntry> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::EditManyFileEntry;
    return std::tuple{
        Field("path", &T::path,
              {.description = "Path to the file to edit (relative or absolute)",
               .required = true}),
        Field("edits", &T::edits,
              {.description = "One or more targeted replacements for this file",
               .required = true,
               .min_items = 1}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::EditManyArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::EditManyArgs;
    return std::tuple{
        Field("files", &T::files,
              {.description = "Non-empty list of per-file edit entries",
               .required = true,
               .min_items = 1}),
        Field("atomic", &T::atomic,
              {.description = "Abort and roll back all files if any edit fails "
                              "(default: true)"}),
    };
  }
};

}  // namespace pike::json

namespace pike::tools::detail {
namespace {

static_assert(pike::json::IsValidWireStruct<ReadArgs>());
static_assert(pike::json::IsValidWireStruct<WriteArgs>());
static_assert(pike::json::IsValidWireStruct<EditPair>());
static_assert(pike::json::IsValidWireStruct<EditArgs>());
static_assert(pike::json::IsValidWireStruct<BashArgs>());
static_assert(pike::json::IsValidWireStruct<BashStopArgs>());
static_assert(pike::json::IsValidWireStruct<GrepParams>());
static_assert(pike::json::IsValidWireStruct<FindParams>());
static_assert(pike::json::IsValidWireStruct<LsParams>());
static_assert(pike::json::IsValidWireStruct<ToolSearchArgs>());
static_assert(pike::json::IsValidWireStruct<CodemodeArgs>());
static_assert(pike::json::IsValidWireStruct<ReadManyArgs>());
static_assert(pike::json::IsValidWireStruct<EditManyFileEntry>());
static_assert(pike::json::IsValidWireStruct<EditManyArgs>());

constexpr bool ExcludeBackgroundField(std::string_view key) noexcept {
  return key != "background";
}

constexpr bool ExcludeStructuredField(std::string_view key) noexcept {
  return key != "structured";
}

template <typename T, bool (*IncludeField)(std::string_view) = nullptr>
std::string_view CachedSchema() {
  static const std::string kSchema =
      pike::json::BuildJsonSchema<T>({.include_root_field = IncludeField});
  return kSchema;
}

constexpr std::array<std::string_view, 6> kDefaultActiveToolsForegroundOnly = {
    "read", "bash", "edit", "write", "grep", "find"};
constexpr std::array<std::string_view, 7> kDefaultActiveToolsWithBackground = {
    "read", "bash", "bash_stop", "edit", "write", "grep", "find"};

template <typename T>
pike::Result<T> ParseArgs(std::string_view tool, std::string_view arguments,
                          const pike::json::DecodePolicy& policy = {}) {
  auto parsed = pike::json::FromJsonString<T>(arguments, policy);
  if (!parsed.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool} +
            ": arguments are not valid JSON for the tool schema: " +
            parsed.error().message);
  }
  return std::move(*parsed);
}

pike::Status CheckNonEmpty(std::string_view tool, std::string_view field,
                           std::string& value, bool trim = false) {
  if (trim) {
    value = std::string{pike::TrimAscii(value)};
  }
  if (value.empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      std::string{tool} + ": " + std::string{field} +
                          " must be a non-empty string");
  }
  return pike::Ok();
}

constexpr std::string_view kCodemodeOptionsPrefix = "// @options:";
constexpr std::uint64_t kMaxCodemodeOptionInt = 2'147'483'647U;

std::string_view TrimLeadingLineWhitespace(std::string_view sv) noexcept {
  while (!sv.empty() &&
         (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' ||
          sv.front() == '\v' || sv.front() == '\f')) {
    sv.remove_prefix(1U);
  }
  return sv;
}

pike::Status ParseAndApplyCodemodeOptions(CodemodeArgs& args) {
  if (!pike::HasNonWhitespace(args.code)) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "codemode: code must not be empty");
  }
  const std::string_view source{args.code};
  const std::size_t first_nl = source.find('\n');
  if (first_nl != std::string_view::npos) {
    std::size_t pos = first_nl + 1U;
    std::size_t line_no = 2U;
    while (pos <= source.size()) {
      const std::size_t nl = source.find('\n', pos);
      const std::string_view line = nl == std::string_view::npos
                                        ? source.substr(pos)
                                        : source.substr(pos, nl - pos);
      if (TrimLeadingLineWhitespace(line).starts_with(kCodemodeOptionsPrefix)) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "codemode: // @options: directive must be on the first line "
            "(found on line " +
                std::to_string(line_no) + ")");
      }
      if (nl == std::string_view::npos) {
        break;
      }
      pos = nl + 1U;
      ++line_no;
    }
  }

  std::string_view first_line =
      first_nl == std::string_view::npos ? source : source.substr(0U, first_nl);
  if (!first_line.empty() && first_line.back() == '\r') {
    first_line.remove_suffix(1U);
  }
  const std::string_view trimmed_first = TrimLeadingLineWhitespace(first_line);
  if (!trimmed_first.starts_with(kCodemodeOptionsPrefix)) {
    return pike::Ok();
  }

  const std::string_view remaining = first_nl == std::string_view::npos
                                         ? std::string_view{}
                                         : source.substr(first_nl);
  if (!pike::HasNonWhitespace(remaining)) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "codemode: // @options: directive must be followed by "
                      "JavaScript source on subsequent lines");
  }

  const std::string_view payload =
      pike::TrimAscii(trimmed_first.substr(kCodemodeOptionsPrefix.size()));
  if (payload.empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "codemode: // @options: must be a JSON object with "
                      "supported fields max_output_tokens and timeout_ms");
  }
  auto doc = pike::json::ParseDoc(payload);
  if (!doc.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "codemode: // @options: must be valid JSON: " + doc.error().message);
  }
  const pike::json::View root = doc->Root();
  if (!root.IsObject()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "codemode: // @options: must be a JSON object");
  }

  std::optional<std::uint64_t> directive_timeout_ms;
  std::optional<std::uint64_t> directive_max_output_tokens;
  for (auto it = root.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const pike::json::View val = it.Value();
    if (key != "timeout_ms" && key != "max_output_tokens") {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "codemode: // @options: only supports "
                        "max_output_tokens and timeout_ms; got '" +
                            std::string{key} + "'");
    }
    const auto n = val.AsUint64();
    if (!n.has_value() || *n < 1U || *n > kMaxCodemodeOptionInt) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "codemode: // @options: field '" + std::string{key} +
                            "' must be an integer between 1 and 2147483647");
    }
    if (key == "timeout_ms") {
      directive_timeout_ms = n;
    } else {
      directive_max_output_tokens = n;
    }
  }

  if (directive_timeout_ms.has_value()) {
    if (args.timeout_ms.has_value() &&
        *args.timeout_ms != *directive_timeout_ms) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "codemode: conflicting timeout_ms between JSON "
                        "arguments and // @options: directive");
    }
    args.timeout_ms = directive_timeout_ms;
  }
  if (directive_max_output_tokens.has_value()) {
    if (args.max_output_tokens.has_value() &&
        *args.max_output_tokens != *directive_max_output_tokens) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "codemode: conflicting max_output_tokens between JSON "
                        "arguments and // @options: directive");
    }
    args.max_output_tokens = directive_max_output_tokens;
  }

  // Keep the leading newline after line 1 so line numbers in codemode.js stack
  // traces align with the submitted source.
  args.code = std::string{remaining};
  return pike::Ok();
}

bool LooksLikeMalformedJsonObject(std::string_view raw) noexcept {
  const std::string_view trimmed = pike::TrimAscii(raw);
  if (!trimmed.starts_with('{')) {
    return false;
  }
  if (trimmed.starts_with("{\"")) {
    return true;
  }
  const std::string_view rest = pike::TrimAscii(trimmed.substr(1U));
  if (!rest.starts_with('"')) {
    return false;
  }
  bool escaped = false;
  for (std::size_t i = 1U; i < rest.size(); ++i) {
    const char c = rest[i];
    if (escaped) {
      escaped = false;
      continue;
    }
    if (c == '\\') {
      escaped = true;
    } else if (c == '"') {
      return pike::TrimAscii(rest.substr(i + 1U)).starts_with(':');
    }
  }
  return false;
}

}  // namespace

std::span<const ToolSpec> BuiltinToolSpecs() noexcept {
  static const std::array<ToolSpec, 10> kSpecs{{
      {
          .name = "read",
          .kind = ToolKind::kRead,
          .read_only = true,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet = "Read file or directory contents",
          .description =
              "Read the contents of a file or directory. Supports text files, "
              "directories, and images (jpg, png, gif, webp). Images are sent "
              "as attachments when the active model supports image input. For "
              "text files, each line is prefixed with its 1-based line number "
              "(N→); the prefix is for reference only and is not part of the "
              "file—omit it in edit. Use offset (1-based; negative counts "
              "backwards from EOF for files) and limit (default 2000) to read "
              "slices; output is bounded by line, character, and "
              "estimated-token budgets. Prefer parallel read calls for "
              "multiple files, call read directly for known paths, and do not "
              "re-read solely to verify a successful edit or write.",
          .parameters_schema = CachedSchema<ReadArgs, ExcludeStructuredField>(),
      },
      {
          .name = "bash",
          .kind = ToolKind::kBash,
          .read_only = false,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .requires_background_tasks = false,
          .prompt_snippet = "Execute bash commands",
          .description =
              "Execute a bash command in the current working directory. "
              "Returns stdout and stderr. Optionally provide a timeout in "
              "seconds.",
          .parameters_schema = CachedSchema<BashArgs, ExcludeBackgroundField>(),
      },
      {
          .name = "bash_stop",
          .kind = ToolKind::kBashStop,
          .read_only = false,
          .exposure = ToolExposure::kModelOnly,
          .default_active = true,
          .requires_background_tasks = true,
          .prompt_snippet = "Stop a running background bash job",
          .description =
              "Gracefully stop a running background bash job (SIGTERM, then "
              "SIGKILL after grace) and return its final bounded output and "
              "status.",
          .parameters_schema = CachedSchema<BashStopArgs>(),
      },
      {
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
          .parameters_schema = CachedSchema<EditArgs>(),
      },
      {
          .name = "write",
          .kind = ToolKind::kWrite,
          .read_only = false,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet = "Create or overwrite files",
          .description =
              "Write content to a file, creating missing parent directories "
              "and overwriting an existing file.",
          .parameters_schema = CachedSchema<WriteArgs>(),
      },
      {
          .name = "grep",
          .kind = ToolKind::kGrep,
          .read_only = true,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet = "Search file contents for patterns",
          .description =
              "Search file contents for a pattern. Returns matching lines with "
              "file paths and line numbers. Respects .gitignore. Output is "
              "truncated to 100 matches or 50KB (whichever is hit first). Long "
              "lines are truncated to 500 chars.",
          .parameters_schema =
              CachedSchema<GrepParams, ExcludeStructuredField>(),
      },
      {
          .name = "find",
          .kind = ToolKind::kFind,
          .read_only = true,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet = "Find files by glob pattern",
          .description =
              "Search for files by glob pattern. Returns matching file paths "
              "relative to the search directory. Respects .gitignore. Output "
              "is truncated to 1000 results or 50KB (whichever is hit first).",
          .parameters_schema =
              CachedSchema<FindParams, ExcludeStructuredField>(),
      },
      {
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
          .parameters_schema = CachedSchema<LsParams>(),
      },
      {
          .name = "tool_search",
          .kind = ToolKind::kToolSearch,
          .read_only = false,
          .exposure = ToolExposure::kModelOnly,
          .default_active = false,
          .prompt_snippet = "Search deferred tools and activate matching tools",
          .description =
              "# Tool discovery\n\nSearches over deferred tool metadata with "
              "BM25 and exposes matching tools for the next model "
              "call.\n\nSome "
              "of the tools, such as tools of MCP servers, may not have been "
              "provided to you upfront, and you should use this tool "
              "(`tool_search`) to search for the required tools. For MCP tool "
              "discovery, always use `tool_search`.",
          .parameters_schema = CachedSchema<ToolSearchArgs>(),
      },
      {
          .name = "codemode",
          .kind = ToolKind::kCodemode,
          .read_only = false,
          .exposure = ToolExposure::kModelOnly,
          .default_active = false,
          .prompt_snippet =
              "Run JavaScript in a sandboxed process for multi-step "
              "computation and tool orchestration",
          .description =
              "Execute JavaScript inside a stateless, process-isolated "
              "QuickJS sandbox with top-level await and return. Emit results "
              "via text(value), console.{log,info,warn,error,debug}, or "
              "top-level return, and terminate early with exit(). No direct "
              "filesystem, network, timer, or module-import access is "
              "available inside the sandbox. Each call runs in a fresh worker "
              "with a frozen globalThis; use local variables (const/let) "
              "rather than assigning properties on globalThis.",
          .parameters_schema = CachedSchema<CodemodeArgs>(),
      },
  }};
  return kSpecs;
}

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
  for (const ToolSpec& spec : BuiltinToolSpecs()) {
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
  return background_tasks_enabled
             ? CachedSchema<BashArgs>()
             : CachedSchema<BashArgs, ExcludeBackgroundField>();
}

std::string_view NestedReadParametersSchema() noexcept {
  return CachedSchema<ReadArgs>();
}

std::string_view NestedGrepParametersSchema() noexcept {
  return CachedSchema<GrepParams>();
}

std::string_view NestedFindParametersSchema() noexcept {
  return CachedSchema<FindParams>();
}

std::string_view NestedReadManyParametersSchema() noexcept {
  return CachedSchema<ReadManyArgs>();
}

std::string_view NestedEditManyParametersSchema() noexcept {
  return CachedSchema<EditManyArgs>();
}

std::string_view CodemodeFreeformLarkGrammar() noexcept {
  static constexpr std::string_view kGrammar =
      "start: options_source | plain_source\n"
      "options_source: options_line NEWLINE plain_source\n"
      "plain_source: (HWS? NEWLINE)* HWS? CODE_LINE (NEWLINE HWS? "
      "CODE_LINE?)*\n"
      "\n"
      "options_line: HWS? OPTIONS_PREFIX HWS? options_json HWS?\n"
      "options_json: \"{\" HWS? (option_entry (HWS? \",\" HWS? option_entry)* "
      "HWS?)? \"}\"\n"
      "option_entry: OPTION_KEY HWS? \":\" HWS? POS_INT\n"
      "\n"
      "OPTIONS_PREFIX: \"// @options:\"\n"
      "OPTION_KEY: /\"(timeout_ms|max_output_tokens)\"/\n"
      "POS_INT: /[1-9][0-9]{0,9}/\n"
      "HWS: /[ \\t]+/\n"
      "NEWLINE: /\\r?\\n/\n"
      "CODE_LINE: /([^ \\t\\r\\n\\/]|\\/[^\\/\\r\\n]|\\/\\/[^ \\r\\n]|"
      "\\/\\/ [^@\\r\\n]|\\/\\/ @[^o\\r\\n]|\\/\\/ @o[^p\\r\\n]|"
      "\\/\\/ @op[^t\\r\\n]|\\/\\/ @opt[^i\\r\\n]|\\/\\/ @opti[^o\\r\\n]|"
      "\\/\\/ @optio[^n\\r\\n]|\\/\\/ @option[^s\\r\\n]|"
      "\\/\\/ @options[^:\\r\\n])[^\\r\\n]*|\\/|\\/\\/|\\/\\/ |\\/\\/ @|"
      "\\/\\/ @o|\\/\\/ @op|\\/\\/ @opt|\\/\\/ @opti|\\/\\/ @optio|"
      "\\/\\/ @option|\\/\\/ @options/\n";
  return kGrammar;
}

bool IsCoreBuiltinToolName(std::string_view name,
                           bool background_tasks_enabled) noexcept {
  const ToolSpec* spec = FindTool(name, background_tasks_enabled);
  return spec != nullptr && spec->kind != ToolKind::kToolSearch;
}

bool IsMcpToolName(std::string_view name) noexcept {
  return name.starts_with("mcp__") || name == "list_mcp_resources" ||
         name == "list_mcp_resource_templates" || name == "read_mcp_resource";
}

ToolOutcome OkOutcome(const ToolCallRequest& request, std::string content) {
  return {.tool_call_id = request.id,
          .name = request.name,
          .success = true,
          .content = std::move(content),
          .error = {}};
}

ToolOutcome FailOutcome(const ToolCallRequest& request, pike::Error error,
                        std::string detail) {
  return {.tool_call_id = request.id,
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
      const pike::json::DecodePolicy policy{
          .include_root_field =
              options.allow_structured_read ? nullptr : ExcludeStructuredField};
      PIKE_ASSIGN_OR_RETURN(
          auto args, ParseArgs<ReadArgs>(call.name, call.arguments, policy));
      PIKE_TRY(CheckNonEmpty(call.name, "path", args.path, /*trim=*/true));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kWrite: {
      PIKE_ASSIGN_OR_RETURN(auto args,
                            ParseArgs<WriteArgs>(call.name, call.arguments));
      PIKE_TRY(CheckNonEmpty(call.name, "path", args.path));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kEdit: {
      PIKE_ASSIGN_OR_RETURN(auto args,
                            ParseArgs<EditArgs>(call.name, call.arguments));
      PIKE_TRY(CheckNonEmpty(call.name, "path", args.path));
      for (std::size_t i = 0; i < args.edits.size(); ++i) {
        if (args.edits[i].old_text.empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "edit: edits[" + std::to_string(i) +
                                "].old_text must be a non-empty string");
        }
      }
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kBash: {
      pike::json::DecodePolicy policy{};
      if (!options.background_tasks_enabled) {
        policy.include_root_field = ExcludeBackgroundField;
      }
      PIKE_ASSIGN_OR_RETURN(
          auto args, ParseArgs<BashArgs>(call.name, call.arguments, policy));
      PIKE_TRY(bash_kernel::ValidateBashSemantics(args));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kBashStop: {
      PIKE_ASSIGN_OR_RETURN(auto args,
                            ParseArgs<BashStopArgs>(call.name, call.arguments));
      PIKE_TRY(CheckNonEmpty(call.name, "id", args.id, /*trim=*/true));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kGrep: {
      const pike::json::DecodePolicy policy{.include_root_field =
                                                options.allow_structured_search
                                                    ? nullptr
                                                    : ExcludeStructuredField};
      PIKE_ASSIGN_OR_RETURN(
          auto args, ParseArgs<GrepParams>(call.name, call.arguments, policy));
      PIKE_TRY(CheckNonEmpty(call.name, "pattern", args.pattern));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kFind: {
      const pike::json::DecodePolicy policy{.include_root_field =
                                                options.allow_structured_search
                                                    ? nullptr
                                                    : ExcludeStructuredField};
      PIKE_ASSIGN_OR_RETURN(
          auto args, ParseArgs<FindParams>(call.name, call.arguments, policy));
      PIKE_TRY(CheckNonEmpty(call.name, "pattern", args.pattern));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kLs: {
      const std::string_view raw = call.arguments.empty()
                                       ? std::string_view{"{}"}
                                       : std::string_view{call.arguments};
      PIKE_ASSIGN_OR_RETURN(auto args, ParseArgs<LsParams>(call.name, raw));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kToolSearch: {
      PIKE_ASSIGN_OR_RETURN(
          auto args, ParseArgs<ToolSearchArgs>(call.name, call.arguments));
      if (!pike::HasNonWhitespace(args.query)) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "tool_search: query must not be empty");
      }
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kCodemode: {
      if (!pike::HasNonWhitespace(call.arguments)) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "codemode: code must not be empty");
      }
      CodemodeArgs args{};
      if (auto doc = pike::json::ParseDoc(call.arguments); doc.has_value()) {
        if (!doc->Root().IsObject()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "codemode: arguments must be a JSON object");
        }
        PIKE_ASSIGN_OR_RETURN(
            args, ParseArgs<CodemodeArgs>(call.name, call.arguments));
      } else if (LooksLikeMalformedJsonObject(call.arguments)) {
        return pike::Fail(
            pike::ErrorCode::kToolValidationFailed,
            "codemode: arguments are not valid JSON for the tool schema: " +
                doc.error().message);
      } else {
        args.code = call.arguments;
      }
      PIKE_TRY(ParseAndApplyCodemodeOptions(args));
      return ValidatedArgs{std::move(args)};
    }
  }
  return pike::Fail(pike::ErrorCode::kInternal, "unreachable tool kind");
}

pike::Result<ReadManyArgs> ValidateReadManyArguments(
    std::string_view arguments) {
  PIKE_ASSIGN_OR_RETURN(auto args,
                        ParseArgs<ReadManyArgs>("read_many", arguments));
  for (std::size_t i = 0U; i < args.paths.size(); ++i) {
    if (!pike::HasNonWhitespace(args.paths[i])) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "read_many: paths[" + std::to_string(i) +
                            "] must be a non-empty string");
    }
  }
  return args;
}

pike::Result<EditManyArgs> ValidateEditManyArguments(
    std::string_view arguments) {
  PIKE_ASSIGN_OR_RETURN(auto args,
                        ParseArgs<EditManyArgs>("edit_many", arguments));
  for (std::size_t i = 0U; i < args.files.size(); ++i) {
    if (args.files[i].path.empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "edit_many: files[" + std::to_string(i) +
                            "].path must be a non-empty string");
    }
    for (std::size_t j = 0U; j < args.files[i].edits.size(); ++j) {
      if (args.files[i].edits[j].old_text.empty()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "edit_many: files[" + std::to_string(i) + "].edits[" +
                              std::to_string(j) +
                              "].old_text must be a non-empty string");
      }
    }
  }
  return args;
}

pike::Status ValidateJsonObject(std::string_view raw_json, pike::ErrorCode code,
                                const std::string& parse_prefix,
                                const std::string& non_obj_msg) {
  auto doc = pike::json::ParseDoc(raw_json);
  if (!doc.has_value()) {
    return pike::Fail(code, parse_prefix + doc.error().message);
  }
  if (!doc->Root().IsObject()) return pike::Fail(code, non_obj_msg);
  return pike::Ok();
}

pike::Status ValidateDynamicArgumentsJson(std::string_view tool_name,
                                          std::string_view raw_arguments) {
  return ValidateJsonObject(
      raw_arguments.empty() ? std::string_view{"{}"} : raw_arguments,
      pike::ErrorCode::kToolValidationFailed,
      std::string{tool_name} + ": arguments are not valid JSON: ",
      std::string{tool_name} + ": arguments must be a JSON object");
}

pike::Status ValidateDynamicParametersSchema(std::string_view tool_name,
                                             std::string_view schema_json) {
  const std::string p = "dynamic tool '" + std::string{tool_name} + "'";
  return ValidateJsonObject(schema_json, pike::ErrorCode::kInvalidArgument,
                            p + " has an invalid parameters schema: ",
                            p + " parameters schema must be a JSON object");
}

}  // namespace pike::tools::detail
