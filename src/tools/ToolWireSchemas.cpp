#include "ToolWireSchemas.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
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
struct JsonValueCodec<pike::tools::detail::JsonObjectArg> {
  static Status Decode(View view, pike::tools::detail::JsonObjectArg& out) {
    if (!view.IsObject()) {
      return Fail(ErrorCode::kInvalidArgument, "expected a JSON object");
    }
    out.raw_json = view.AsRawJson();
    return Ok();
  }
  static void Encode(Writer& writer,
                     const pike::tools::detail::JsonObjectArg& value) {
    writer.Elem(
        RawJson{value.raw_json.empty() ? std::string{"{}"} : value.raw_json});
  }
  static void WriteSchema(Writer& writer, const FieldOptions& opts) {
    writer.Field("type", "object");
    writer.Field("additionalProperties", true);
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
  }
};

template <>
struct JsonStruct<pike::tools::detail::ToolCallArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::ToolCallArgs;
    return std::tuple{
        Field("name", &T::name,
              {.description = "Exact qualified name of the deferred tool to "
                              "invoke (as returned by tool_search).",
               .required = true}),
        Field("arguments", &T::arguments,
              {.description = "JSON object of arguments matching the target "
                              "tool's inputSchema (defaults to {})."}),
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

template <>
struct JsonValueCodec<pike::tools::StructuredQuestionInitialAnswer> {
  static Status Decode(View view,
                       pike::tools::StructuredQuestionInitialAnswer& out) {
    if (const auto s = view.AsString(); s.has_value()) {
      out.value = std::string{*s};
      return Ok();
    }
    if (view.IsArray()) {
      std::vector<std::string> items;
      for (std::size_t i = 0; i < view.Size(); ++i) {
        const auto elem = view.At(i).AsString();
        if (!elem.has_value()) {
          return Fail(ErrorCode::kInvalidArgument,
                      "initial_answer array elements must be strings");
        }
        items.emplace_back(*elem);
      }
      out.value = std::move(items);
      return Ok();
    }
    return Fail(ErrorCode::kInvalidArgument,
                "initial_answer must be a string or array of strings");
  }
  static void Encode(
      Writer& writer,
      const pike::tools::StructuredQuestionInitialAnswer& value) {
    if (const auto* s = std::get_if<std::string>(&value.value)) {
      writer.Elem(*s);
    } else if (const auto* arr =
                   std::get_if<std::vector<std::string>>(&value.value)) {
      writer.BeginArray();
      for (const std::string& elem : *arr) {
        writer.Elem(elem);
      }
      writer.EndArray();
    }
  }
  static void WriteSchema(Writer& writer, const FieldOptions& opts) {
    writer.BeginArray("anyOf");
    writer.BeginObject();
    writer.Field("type", "string");
    writer.EndObject();
    writer.BeginObject();
    writer.Field("type", "array");
    writer.BeginObject("items");
    writer.Field("type", "string");
    writer.EndObject();
    writer.EndObject();
    writer.EndArray();
    if (!opts.description.empty()) {
      writer.Field("description", opts.description);
    }
  }
};

template <>
struct JsonStruct<pike::tools::StructuredQuestionOption> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::StructuredQuestionOption;
    return std::tuple{
        Field("label", &T::label,
              {.description = "Short human-readable label for this option.",
               .required = true}),
        Field("description", &T::description,
              {.description = "Explanation of what choosing this option means.",
               .required = true}),
        Field("value", &T::value,
              {.description =
                   "Optional canonical value returned when selected (defaults "
                   "to label)."}),
        Field(
            "preview", &T::preview,
            {.description =
                 "Optional concise preview or diff snippet for this option."}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::StructuredQuestionItem> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::StructuredQuestionItem;
    return std::tuple{
        Field("id", &T::id,
              {.description =
                   "Unique snake_case identifier for this question within the "
                   "call.",
               .required = true}),
        Field("header", &T::header,
              {.description = "Short title/header displayed for the question.",
               .required = true}),
        Field("question", &T::question,
              {.description = "Full question text presented to the operator.",
               .required = true}),
        Field("options", &T::options,
              {.description = "Optional structured choices for the operator."}),
        Field("multi_select", &T::multi_select,
              {.description =
                   "Allow selecting multiple options (default: false)."}),
        Field("min_selections", &T::min_selections,
              {.description =
                   "Optional minimum number of options the operator must "
                   "select.",
               .minimum = 0}),
        Field("allow_custom_answer", &T::allow_custom_answer,
              {.description =
                   "Whether the operator may supply freeform custom_text "
                   "(default: true)."}),
        Field("initial_answer", &T::initial_answer,
              {.description =
                   "Optional default answer (string or array of strings)."}),
        Field("required", &T::required,
              {.description = "Whether an answer is required for this question "
                              "(default: true)."}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::AskUserArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::AskUserArgs;
    return std::tuple{
        Field("questions", &T::questions,
              {.description =
                   "Ordered list of structured questions to present to the "
                   "operator.",
               .required = true,
               .min_items = 1}),
    };
  }
};

inline constexpr std::array<std::string_view, 3> kTodoItemStatuses = {
    "pending", "in_progress", "completed"};

template <>
struct JsonStruct<pike::tools::detail::TodoItemArg> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::TodoItemArg;
    return std::tuple{
        Field("id", &T::id,
              {.description = "Optional stable identifier for this task item"}),
        Field("text", &T::text,
              {.description = "Concise description of the task item",
               .required = true}),
        Field("status", &T::status,
              {.description =
                   "Task status: 'pending', 'in_progress', or 'completed'",
               .required = true,
               .allowed_values = kTodoItemStatuses}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::UpdateTodoArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::UpdateTodoArgs;
    return std::tuple{
        Field("explanation", &T::explanation,
              {.description = "Optional brief summary of what changed in the "
                              "task checklist"}),
        Field("items", &T::items,
              {.description =
                   "Complete ordered list of task checklist items replacing "
                   "the previous snapshot",
               .required = true}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::ProposePlanArgs> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::ProposePlanArgs;
    return std::tuple{
        Field("title", &T::title,
              {.description = "Optional short title for the proposed plan"}),
        Field("plan_markdown", &T::plan_markdown,
              {.description = "Full Markdown content of the proposed plan",
               .required = true}),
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
static_assert(
    pike::json::IsValidWireStruct<pike::tools::StructuredQuestionOption>());
static_assert(
    pike::json::IsValidWireStruct<pike::tools::StructuredQuestionItem>());
static_assert(pike::json::IsValidWireStruct<AskUserArgs>());
static_assert(pike::json::IsValidWireStruct<TodoItemArg>());
static_assert(pike::json::IsValidWireStruct<UpdateTodoArgs>());
static_assert(pike::json::IsValidWireStruct<ProposePlanArgs>());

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

constexpr std::array<std::string_view, 9> kDefaultActiveToolsForegroundOnly = {
    "read", "bash",     "edit",        "write",       "grep",
    "find", "ask_user", "update_todo", "propose_plan"};
constexpr std::array<std::string_view, 10> kDefaultActiveToolsWithBackground = {
    "read", "bash", "bash_stop", "edit",        "write",
    "grep", "find", "ask_user",  "update_todo", "propose_plan"};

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
  static const std::array<ToolSpec, 14> kSpecs{{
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
          .read_only = true,
          .exposure = ToolExposure::kModelOnly,
          .default_active = false,
          .prompt_snippet =
              "Search deferred tools and inspect their full input schemas",
          .description =
              "# Tool discovery\n\nSearches over deferred tool metadata with "
              "BM25 and returns matching tools with their full JSON "
              "`inputSchema` inline.\n\nSome tools, such as MCP server tools, "
              "are deferred rather than declared upfront. Use `tool_search` to "
              "discover them, then invoke any returned tool via "
              "`tool_call({ name, arguments })`.",
          .parameters_schema = CachedSchema<ToolSearchArgs>(),
      },
      {
          .name = "tool_call",
          .kind = ToolKind::kToolCall,
          .read_only = false,
          .exposure = ToolExposure::kModelOnly,
          .default_active = false,
          .prompt_snippet =
              "Invoke a deferred tool by exact qualified name with validated "
              "JSON arguments",
          .description =
              "Invoke a deferred tool discovered via `tool_search` by its "
              "exact qualified name (e.g. `mcp__server__tool`). Arguments are "
              "validated against the target tool's `inputSchema` before "
              "execution; on invalid parameters, the error includes the "
              "expected `inputSchema`.",
          .parameters_schema = CachedSchema<ToolCallArgs>(),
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
      {
          .name = "ask_user",
          .kind = ToolKind::kAskUser,
          .read_only = true,
          .exposure = ToolExposure::kModelOnly,
          .default_active = true,
          .prompt_snippet =
              "Ask the operator structured clarifying questions with choices "
              "or custom input",
          .description =
              "Present one or more structured questions to the operator and "
              "wait for their selected answers or custom text. Use this when "
              "a genuine requirement or design choice is ambiguous and "
              "cannot be resolved from the codebase.",
          .parameters_schema = CachedSchema<AskUserArgs>(),
      },
      {
          .name = "update_todo",
          .kind = ToolKind::kUpdateTodo,
          .read_only = true,
          .exposure = ToolExposure::kModelOnly,
          .default_active = true,
          .prompt_snippet = "Update the branch-scoped task checklist snapshot",
          .description =
              "Replace the active branch's ordered task checklist with the "
              "provided items (each having text and status: 'pending', "
              "'in_progress', or 'completed') and an optional explanation.",
          .parameters_schema = CachedSchema<UpdateTodoArgs>(),
      },
      {
          .name = "propose_plan",
          .kind = ToolKind::kProposePlan,
          .read_only = true,
          .exposure = ToolExposure::kModelOnly,
          .default_active = true,
          .prompt_snippet =
              "Propose a structured Markdown plan for operator review",
          .description =
              "Submit a structured Markdown plan for operator review. The plan "
              "streams live to the host UI and settles immediately without "
              "blocking. After calling propose_plan, stop and wait for "
              "operator feedback or next-turn implementation instructions.",
          .parameters_schema = CachedSchema<ProposePlanArgs>(),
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
  return spec != nullptr && spec->kind != ToolKind::kToolSearch &&
         spec->kind != ToolKind::kToolCall;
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
    case ToolKind::kToolCall: {
      PIKE_ASSIGN_OR_RETURN(auto args,
                            ParseArgs<ToolCallArgs>(call.name, call.arguments));
      PIKE_TRY(CheckNonEmpty(call.name, "name", args.name, /*trim=*/true));
      args.name = std::string{pike::TrimAscii(args.name)};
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
    case ToolKind::kAskUser: {
      PIKE_ASSIGN_OR_RETURN(auto args,
                            ParseArgs<AskUserArgs>(call.name, call.arguments));
      if (args.questions.empty()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "ask_user: questions must contain at least one item");
      }
      std::unordered_set<std::string> seen_ids;
      seen_ids.reserve(args.questions.size());
      for (std::size_t i = 0; i < args.questions.size(); ++i) {
        auto& q = args.questions[i];
        const std::string prefix = "questions[" + std::to_string(i) + "]";
        PIKE_TRY(CheckNonEmpty(call.name, prefix + ".id", q.id, /*trim=*/true));
        if (!seen_ids.insert(q.id).second) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "ask_user: duplicate question id '" + q.id + "'");
        }
        PIKE_TRY(CheckNonEmpty(call.name, prefix + ".header", q.header,
                               /*trim=*/true));
        PIKE_TRY(CheckNonEmpty(call.name, prefix + ".question", q.question,
                               /*trim=*/true));
        if (!q.allow_custom_answer && q.options.empty()) {
          return pike::Fail(
              pike::ErrorCode::kToolValidationFailed,
              "ask_user: question '" + q.id +
                  "' disables custom answers but defines no options");
        }
        std::unordered_set<std::string> seen_opt_values;
        for (std::size_t j = 0; j < q.options.size(); ++j) {
          auto& opt = q.options[j];
          const std::string oprefix =
              prefix + ".options[" + std::to_string(j) + "]";
          PIKE_TRY(CheckNonEmpty(call.name, oprefix + ".label", opt.label,
                                 /*trim=*/true));
          if (opt.value.has_value()) {
            PIKE_TRY(CheckNonEmpty(call.name, oprefix + ".value", *opt.value,
                                   /*trim=*/true));
          }
          const std::string eff{opt.EffectiveValue()};
          if (!seen_opt_values.insert(eff).second) {
            return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                              "ask_user: duplicate option value '" + eff +
                                  "' in question '" + q.id + "'");
          }
        }
        if (q.min_selections.has_value() && !q.options.empty() &&
            *q.min_selections > q.options.size()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "ask_user: question '" + q.id +
                                "' min_selections exceeds number of options");
        }
      }
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kUpdateTodo: {
      PIKE_ASSIGN_OR_RETURN(
          auto args, ParseArgs<UpdateTodoArgs>(call.name, call.arguments));
      for (std::size_t i = 0; i < args.items.size(); ++i) {
        if (!pike::HasNonWhitespace(args.items[i].text)) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "update_todo: items[" + std::to_string(i) +
                                "].text must be a non-empty string");
        }
        if (const auto& id = args.items[i].id;
            id.has_value() && !pike::HasNonWhitespace(*id)) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "update_todo: items[" + std::to_string(i) +
                                "].id must be a non-empty string when set");
        }
      }
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kProposePlan: {
      PIKE_ASSIGN_OR_RETURN(
          auto args, ParseArgs<ProposePlanArgs>(call.name, call.arguments));
      if (!pike::HasNonWhitespace(args.plan_markdown)) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "propose_plan: plan_markdown must be a non-empty "
                          "string");
      }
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

namespace {

constexpr std::size_t kMaxSchemaValidationDepth = 32U;

std::optional<pike::json::View> ResolveInternalRef(pike::json::View root,
                                                   std::string_view ref) {
  if (!ref.starts_with("#/")) {
    return std::nullopt;
  }
  pike::json::View cur = root;
  std::string_view rest = ref.substr(2U);
  while (!rest.empty()) {
    const std::size_t slash = rest.find('/');
    const std::string_view raw_seg =
        slash == std::string_view::npos ? rest : rest.substr(0U, slash);
    rest = slash == std::string_view::npos ? std::string_view{}
                                           : rest.substr(slash + 1U);
    std::string seg;
    seg.reserve(raw_seg.size());
    for (std::size_t i = 0U; i < raw_seg.size(); ++i) {
      if (raw_seg[i] == '~' && i + 1U < raw_seg.size()) {
        if (raw_seg[i + 1U] == '1') {
          seg.push_back('/');
          ++i;
          continue;
        }
        if (raw_seg[i + 1U] == '0') {
          seg.push_back('~');
          ++i;
          continue;
        }
      }
      seg.push_back(raw_seg[i]);
    }
    if (!cur.IsObject()) {
      return std::nullopt;
    }
    cur = cur.Find(seg);
    if (!cur) {
      return std::nullopt;
    }
  }
  return cur;
}

bool MatchesJsonType(pike::json::View val, std::string_view expected) noexcept {
  if (expected == "null") return val.IsNull();
  if (expected == "boolean") return val.IsBool();
  if (expected == "string") return val.IsString();
  if (expected == "array") return val.IsArray();
  if (expected == "object") return val.IsObject();
  if (expected == "number") return val.IsNumber();
  if (expected == "integer") {
    if (val.IsInt() || val.IsUint()) return true;
    if (const auto d = val.AsDouble();
        d.has_value() && std::isfinite(*d) && std::trunc(*d) == *d) {
      return true;
    }
    return false;
  }
  return true;
}

std::string_view ActualJsonTypeName(pike::json::View val) noexcept {
  if (val.IsNull()) return "null";
  if (val.IsBool()) return "boolean";
  if (val.IsInt() || val.IsUint()) return "integer";
  if (val.IsNumber()) return "number";
  if (val.IsString()) return "string";
  if (val.IsArray()) return "array";
  if (val.IsObject()) return "object";
  return "unknown";
}

bool JsonViewsEqual(pike::json::View a, pike::json::View b,
                    std::size_t depth = 0U) {
  if (depth > kMaxSchemaValidationDepth) return false;
  if (a.IsNull() && b.IsNull()) return true;
  if (a.IsBool() && b.IsBool()) return a.AsBool() == b.AsBool();
  if (a.IsNumber() && b.IsNumber()) {
    if (a.IsInt() && b.IsInt()) return a.AsInt64() == b.AsInt64();
    if (a.IsUint() && b.IsUint()) return a.AsUint64() == b.AsUint64();
    return a.AsDouble() == b.AsDouble();
  }
  if (a.IsString() && b.IsString()) return a.AsString() == b.AsString();
  if (a.IsArray() && b.IsArray()) {
    if (a.Size() != b.Size()) return false;
    for (std::size_t i = 0U; i < a.Size(); ++i) {
      if (!JsonViewsEqual(a.At(i), b.At(i), depth + 1U)) return false;
    }
    return true;
  }
  if (a.IsObject() && b.IsObject()) {
    if (a.Size() != b.Size()) return false;
    for (auto it = a.ObjectIter(); it.Next();) {
      const pike::json::View bv = b.Find(it.Key());
      if (!bv || !JsonViewsEqual(it.Value(), bv, depth + 1U)) return false;
    }
    return true;
  }
  return false;
}

pike::Status SchemaFail(std::string_view tool_name, std::string_view path,
                        const std::string& msg) {
  std::string loc = path.empty()
                        ? std::string{tool_name}
                        : (std::string{tool_name} + "." + std::string{path});
  return pike::Fail(pike::ErrorCode::kToolValidationFailed, loc + ": " + msg);
}

struct SchemaValidationCtx {
  std::string_view tool_name{};
  pike::json::View root_schema{};
  std::unordered_set<std::string_view> active_refs{};
};

pike::Status ValidateViewAgainstSchema(SchemaValidationCtx& ctx,
                                       pike::json::View schema,
                                       pike::json::View value,
                                       std::string_view path,
                                       std::size_t depth);

pike::Status ValidateTypeConstraint(const SchemaValidationCtx& ctx,
                                    pike::json::View schema,
                                    pike::json::View value,
                                    std::string_view path) {
  const pike::json::View type_v = schema.Find("type");
  if (!type_v) return pike::Ok();
  if (const auto expected = type_v.AsString()) {
    if (!MatchesJsonType(value, *expected)) {
      return SchemaFail(ctx.tool_name, path,
                        "expected type '" + std::string{*expected} +
                            "', got '" +
                            std::string{ActualJsonTypeName(value)} + "'");
    }
    return pike::Ok();
  }
  if (!type_v.IsArray()) return pike::Ok();
  bool matched = false;
  std::string allowed;
  for (auto it = type_v.ArrayIter(); it.Next();) {
    if (const auto s = it.Value().AsString()) {
      if (!allowed.empty()) allowed += "|";
      allowed += *s;
      if (MatchesJsonType(value, *s)) matched = true;
    }
  }
  if (!matched && !allowed.empty()) {
    return SchemaFail(ctx.tool_name, path,
                      "expected type '" + allowed + "', got '" +
                          std::string{ActualJsonTypeName(value)} + "'");
  }
  return pike::Ok();
}

pike::Status ValidateScalarConstraints(const SchemaValidationCtx& ctx,
                                       pike::json::View schema,
                                       pike::json::View value,
                                       std::string_view path) {
  if (const pike::json::View const_v = schema.Find("const");
      const_v && !JsonViewsEqual(value, const_v)) {
    return SchemaFail(ctx.tool_name, path,
                      "value does not match const " + const_v.AsRawJson());
  }
  if (const pike::json::View enum_v = schema.Find("enum");
      enum_v && enum_v.IsArray()) {
    bool found = false;
    for (auto it = enum_v.ArrayIter(); it.Next();) {
      if (JsonViewsEqual(value, it.Value())) {
        found = true;
        break;
      }
    }
    if (!found) {
      return SchemaFail(ctx.tool_name, path,
                        "value is not one of allowed enum values");
    }
  }
  if (value.IsNumber()) {
    const double num = value.AsDouble().value_or(0.0);
    if (const auto min_v = schema.GetDouble("minimum");
        min_v.has_value() && num < *min_v) {
      return SchemaFail(ctx.tool_name, path,
                        "value is below minimum " + std::to_string(*min_v));
    }
    if (const auto max_v = schema.GetDouble("maximum");
        max_v.has_value() && num > *max_v) {
      return SchemaFail(ctx.tool_name, path,
                        "value exceeds maximum " + std::to_string(*max_v));
    }
    if (const auto emin_v = schema.GetDouble("exclusiveMinimum");
        emin_v.has_value() && num <= *emin_v) {
      return SchemaFail(
          ctx.tool_name, path,
          "value must be greater than " + std::to_string(*emin_v));
    }
    if (const auto emax_v = schema.GetDouble("exclusiveMaximum");
        emax_v.has_value() && num >= *emax_v) {
      return SchemaFail(ctx.tool_name, path,
                        "value must be less than " + std::to_string(*emax_v));
    }
  }
  if (const auto str = value.AsString()) {
    if (const auto min_l = schema.GetUint64("minLength");
        min_l.has_value() && str->size() < *min_l) {
      return SchemaFail(
          ctx.tool_name, path,
          "string length is below minLength " + std::to_string(*min_l));
    }
    if (const auto max_l = schema.GetUint64("maxLength");
        max_l.has_value() && str->size() > *max_l) {
      return SchemaFail(
          ctx.tool_name, path,
          "string length exceeds maxLength " + std::to_string(*max_l));
    }
  }
  return pike::Ok();
}

pike::Status ValidateArrayConstraints(SchemaValidationCtx& ctx,
                                      pike::json::View schema,
                                      pike::json::View value,
                                      std::string_view path,
                                      std::size_t depth) {
  if (!value.IsArray()) return pike::Ok();
  if (const auto min_i = schema.GetUint64("minItems");
      min_i.has_value() && value.Size() < *min_i) {
    return SchemaFail(
        ctx.tool_name, path,
        "array has fewer than minItems " + std::to_string(*min_i));
  }
  if (const auto max_i = schema.GetUint64("maxItems");
      max_i.has_value() && value.Size() > *max_i) {
    return SchemaFail(ctx.tool_name, path,
                      "array has more than maxItems " + std::to_string(*max_i));
  }
  const pike::json::View items_schema = schema.Find("items");
  if (!items_schema || (!items_schema.IsObject() && !items_schema.IsBool())) {
    return pike::Ok();
  }
  std::size_t idx = 0U;
  for (auto it = value.ArrayIter(); it.Next(); ++idx) {
    const std::string item_path =
        std::string{path} + "[" + std::to_string(idx) + "]";
    PIKE_TRY(ValidateViewAgainstSchema(ctx, items_schema, it.Value(), item_path,
                                       depth + 1U));
  }
  return pike::Ok();
}

pike::Status ValidateObjectConstraints(SchemaValidationCtx& ctx,
                                       pike::json::View schema,
                                       pike::json::View value,
                                       std::string_view path,
                                       std::size_t depth) {
  if (!value.IsObject()) return pike::Ok();
  if (const pike::json::View req_v = schema.Find("required");
      req_v && req_v.IsArray()) {
    for (auto it = req_v.ArrayIter(); it.Next();) {
      if (const auto req_key = it.Value().AsString();
          req_key.has_value() && !value.Contains(*req_key)) {
        return SchemaFail(
            ctx.tool_name, path,
            "missing required property '" + std::string{*req_key} + "'");
      }
    }
  }
  const pike::json::View props = schema.Find("properties");
  const pike::json::View add_props = schema.Find("additionalProperties");
  const bool has_pattern_props = schema.Find("patternProperties").IsObject();
  for (auto it = value.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const std::string child_path =
        path.empty() ? std::string{key}
                     : (std::string{path} + "." + std::string{key});
    if (props && props.IsObject()) {
      if (const pike::json::View prop_schema = props.Find(key)) {
        PIKE_TRY(ValidateViewAgainstSchema(ctx, prop_schema, it.Value(),
                                           child_path, depth + 1U));
        continue;
      }
    }
    if (has_pattern_props || !add_props) continue;
    if (add_props.IsBool()) {
      if (!add_props.AsBool().value_or(true)) {
        return SchemaFail(ctx.tool_name, path,
                          "unexpected property '" + std::string{key} + "'");
      }
    } else if (add_props.IsObject()) {
      PIKE_TRY(ValidateViewAgainstSchema(ctx, add_props, it.Value(), child_path,
                                         depth + 1U));
    }
  }
  return pike::Ok();
}

pike::Status ValidateCombinators(SchemaValidationCtx& ctx,
                                 pike::json::View schema,
                                 pike::json::View value, std::string_view path,
                                 std::size_t depth) {
  if (const pike::json::View all_of = schema.Find("allOf");
      all_of && all_of.IsArray()) {
    for (auto it = all_of.ArrayIter(); it.Next();) {
      PIKE_TRY(
          ValidateViewAgainstSchema(ctx, it.Value(), value, path, depth + 1U));
    }
  }
  if (const pike::json::View any_of = schema.Find("anyOf");
      any_of && any_of.IsArray() && any_of.Size() > 0U) {
    bool any_ok = false;
    for (auto it = any_of.ArrayIter(); it.Next();) {
      if (ValidateViewAgainstSchema(ctx, it.Value(), value, path, depth + 1U)
              .has_value()) {
        any_ok = true;
        break;
      }
    }
    if (!any_ok) {
      return SchemaFail(ctx.tool_name, path,
                        "value did not match any allowed schema in anyOf");
    }
  }
  if (const pike::json::View one_of = schema.Find("oneOf");
      one_of && one_of.IsArray() && one_of.Size() > 0U) {
    std::size_t matched = 0U;
    for (auto it = one_of.ArrayIter(); it.Next();) {
      if (ValidateViewAgainstSchema(ctx, it.Value(), value, path, depth + 1U)
              .has_value()) {
        ++matched;
      }
    }
    if (matched != 1U) {
      return SchemaFail(ctx.tool_name, path,
                        matched == 0U
                            ? "value did not match any allowed schema in oneOf"
                            : "value matched multiple schemas in oneOf");
    }
  }
  return pike::Ok();
}

class RefCycleGuard {
 public:
  RefCycleGuard(std::unordered_set<std::string_view>& set,
                std::string_view key) noexcept
      : set_(set), key_(key) {}
  ~RefCycleGuard() { set_.erase(key_); }
  RefCycleGuard(const RefCycleGuard&) = delete;
  RefCycleGuard& operator=(const RefCycleGuard&) = delete;
  RefCycleGuard(RefCycleGuard&&) = delete;
  RefCycleGuard& operator=(RefCycleGuard&&) = delete;

 private:
  std::unordered_set<std::string_view>& set_;
  std::string_view key_;
};

pike::Status ValidateViewAgainstSchema(SchemaValidationCtx& ctx,
                                       pike::json::View schema,
                                       pike::json::View value,
                                       std::string_view path,
                                       std::size_t depth) {
  if (depth > kMaxSchemaValidationDepth) return pike::Ok();
  if (schema.IsBool()) {
    return schema.AsBool().value_or(true)
               ? pike::Ok()
               : SchemaFail(ctx.tool_name, path,
                            "value is disallowed by schema");
  }
  if (!schema.IsObject()) return pike::Ok();
  if (const auto ref = schema.GetString("$ref");
      ref.has_value() && !ref->empty() && ctx.active_refs.insert(*ref).second) {
    const RefCycleGuard guard{ctx.active_refs, *ref};
    if (const auto target = ResolveInternalRef(ctx.root_schema, *ref)) {
      PIKE_TRY(
          ValidateViewAgainstSchema(ctx, *target, value, path, depth + 1U));
    }
  }
  PIKE_TRY(ValidateTypeConstraint(ctx, schema, value, path));
  PIKE_TRY(ValidateScalarConstraints(ctx, schema, value, path));
  PIKE_TRY(ValidateArrayConstraints(ctx, schema, value, path, depth));
  PIKE_TRY(ValidateObjectConstraints(ctx, schema, value, path, depth));
  return ValidateCombinators(ctx, schema, value, path, depth);
}

}  // namespace

pike::Status ValidateDynamicArgumentsAgainstSchema(
    std::string_view tool_name, std::string_view raw_arguments,
    std::string_view schema_json) {
  const std::string_view args_text =
      raw_arguments.empty() ? std::string_view{"{}"} : raw_arguments;
  auto args_doc = pike::json::ParseDoc(args_text);
  if (!args_doc.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool_name} +
            ": arguments are not valid JSON: " + args_doc.error().message);
  }
  if (!args_doc->Root().IsObject()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool_name} + ": arguments must be a JSON object");
  }
  if (schema_json.empty()) {
    return pike::Ok();
  }
  auto schema_doc = pike::json::ParseDoc(schema_json);
  if (!schema_doc.has_value() || !schema_doc->Root().IsObject()) {
    return pike::Ok();
  }
  SchemaValidationCtx ctx{.tool_name = tool_name,
                          .root_schema = schema_doc->Root()};
  return ValidateViewAgainstSchema(ctx, schema_doc->Root(), args_doc->Root(),
                                   "", 0U);
}

pike::Status ValidateDynamicParametersSchema(std::string_view tool_name,
                                             std::string_view schema_json) {
  const std::string p = "dynamic tool '" + std::string{tool_name} + "'";
  return ValidateJsonObject(schema_json, pike::ErrorCode::kInvalidArgument,
                            p + " has an invalid parameters schema: ",
                            p + " parameters schema must be a JSON object");
}

}  // namespace pike::tools::detail
