#include "ToolWireSchemas.hpp"

#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StrFormat.hpp"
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
        Field(
            "content", &T::content,
            {.description = "Content to write to the file", .required = true}),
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
struct JsonStruct<pike::tools::detail::LineEdit> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::LineEdit;
    return std::tuple{
        Field("start_line", &T::start_line,
              {.description = "1-based first line from the anchored read",
               .required = true,
               .minimum = 1}),
        Field(
            "end_line", &T::end_line,
            {.description = "1-based inclusive last line (default: start_line)",
             .minimum = 1}),
        Field("new_text", &T::new_text,
              {.description = "Replacement text; empty deletes the range",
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
                   "One or more targeted replacements. Each edit is matched "
                   "against the original file, not incrementally. Do not "
                   "include overlapping or nested edits; if two changes touch "
                   "the same block or nearby lines, merge them into one edit "
                   "instead. Mutually exclusive with line_edits.",
               .min_items = 1}),
        Field("snapshot", &T::snapshot,
              {.description =
                   "Whole-file snapshot returned by read with anchored=true; "
                   "required with line_edits"}),
        Field("line_edits", &T::line_edits,
              {.description =
                   "Snapshot-checked line replacements/deletions for an "
                   "anchored read (mutually exclusive with edits)",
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
                   "Timeout in seconds (optional, no default timeout)"}),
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
               .minimum = 0,
               .maximum = 32}),
        Field("limit", &T::limit,
              {.description = "Maximum number of matches to return "
                              "(default: 100)",
               .minimum = 1,
               .maximum = 1000}),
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
               .minimum = 1,
               .maximum = 4096}),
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
               .minimum = 1,
               .maximum = 4096}),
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
                              "(default: 10000)",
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
        Field("offset", &T::offset,
              {.description =
                   "Optional 1-based line number to start reading from per "
                   "file (default: 1; negative counts backwards from EOF)"}),
        Field("limit", &T::limit,
              {.description =
                   "Optional maximum number of lines to return per file",
               .minimum = 0}),
        Field("pattern", &T::pattern,
              {.description =
                   "Optional literal substring filter applied in C++ before "
                   "returning matching lines"}),
    };
  }
};

template <>
struct JsonStruct<pike::tools::detail::EditManyFileEntry> {
  static constexpr auto Fields() noexcept {
    using T = pike::tools::detail::EditManyFileEntry;
    return std::tuple{
        Field("path", &T::path,
              {.description =
                   "Path to the file to edit or write (relative or absolute)",
               .required = true}),
        Field("edits", &T::edits,
              {.description = "One or more targeted replacements for this file "
                              "(mutually exclusive with content)"}),
        Field("content", &T::content,
              {.description =
                   "Full file content to create or overwrite this file "
                   "(mutually exclusive with edits)"}),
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
    };
  }
};

}  // namespace pike::json

namespace pike::tools::detail {
namespace {

static_assert(pike::json::IsValidWireStruct<ReadArgs>());
static_assert(pike::json::IsValidWireStruct<WriteArgs>());
static_assert(pike::json::IsValidWireStruct<EditPair>());
static_assert(pike::json::IsValidWireStruct<LineEdit>());
static_assert(pike::json::IsValidWireStruct<EditArgs>());
static_assert(pike::json::IsValidWireStruct<BashArgs>());
static_assert(pike::json::IsValidWireStruct<GrepParams>());
static_assert(pike::json::IsValidWireStruct<FindParams>());
static_assert(pike::json::IsValidWireStruct<LsParams>());
static_assert(pike::json::IsValidWireStruct<ToolSearchArgs>());
static_assert(pike::json::IsValidWireStruct<CodemodeArgs>());
static_assert(pike::tools::CodemodeConfig::kDefaultMaxOutputTokens == 10'000U);
static_assert(pike::json::IsValidWireStruct<ReadManyArgs>());
static_assert(pike::json::IsValidWireStruct<EditManyFileEntry>());
static_assert(pike::json::IsValidWireStruct<EditManyArgs>());

constexpr bool ExcludeStructuredField(std::string_view key) noexcept {
  return key != "structured";
}

constexpr bool ExcludeCodemodeOptionFields(std::string_view key) noexcept {
  return key == "code";
}

template <typename T, bool (*IncludeField)(std::string_view) = nullptr>
std::string_view CachedSchema() {
  static const std::string kSchema =
      pike::json::BuildJsonSchema<T>({.include_root_field = IncludeField});
  return kSchema;
}

constexpr std::array<std::string_view, 7> kDefaultActiveTools = {
    "read", "bash", "edit", "write", "grep", "find", "codemode"};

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

bool CrossesLines(std::string_view pattern) {
  bool in_class = false;
  for (std::size_t i = 0; i < pattern.size(); ++i) {
    if (pattern[i] == '[') in_class = true;
    if (pattern[i] == ']') in_class = false;
    if (pattern[i] != '\\') continue;
    ++i;
    if (i == pattern.size() || in_class) continue;
    if (pattern[i] == 'n' || pattern[i] == 'r' || pattern[i] == 'R')
      return true;
    const auto tail = pattern.substr(i);
    if (tail.starts_with("x0a") || tail.starts_with("x0A") ||
        tail.starts_with("x{a}") || tail.starts_with("x{A}") ||
        tail.starts_with("x{0a}") || tail.starts_with("x{0A}") ||
        tail.starts_with("012") || tail.starts_with("cJ"))
      return true;
  }
  return false;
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

constexpr std::array<std::string_view, 3> kReadGuidelines = {
    "Use read to examine files instead of cat or sed.",
    "Do not re-read a file solely to verify a successful edit or write.",
    "For line-range edits, use read anchored=true and pass its snapshot and "
    "1-based line ranges to edit.line_edits; re-read if the snapshot is stale.",
};
constexpr std::array<std::string_view, 1> kBashGuidelines = {
    "You can inspect PIKE_* environment variables for current model and "
    "session details.",
};
constexpr std::array<std::string_view, 3> kEditGuidelines = {
    "Use edit for targeted changes. Batch changes to one file in a single "
    "call.",
    "Each edits[].old_text must exactly and uniquely match the original file. "
    "Keep matches short and non-overlapping; merge nearby changes without "
    "including large unchanged regions.",
    "Use line_edits with a snapshot from read anchored=true when replacing "
    "or deleting whole line ranges without reproducing old text.",
};
constexpr std::array<std::string_view, 1> kWriteGuidelines = {
    "Use write only for new files or complete rewrites.",
};
constexpr std::array<std::string_view, 1> kCodemodeGuidelines = {
    "Prefer codemode to batch-read or filter 4+ files in one shot (read_many), "
    "chain dependent discovery->read->filter steps without round-trips, or "
    "apply programmatic multi-file edits (edit_many) without retyping "
    "unchanged code; for 1-3 known files or simple localized edits, use "
    "parallel direct tool calls.",
};

bool IsSingleEditObject(pike::json::View v) noexcept {
  if (!v.IsObject()) return false;
  const pike::json::View o =
      v.Find("old_text") ? v.Find("old_text") : v.Find("oldText");
  const pike::json::View n =
      v.Find("new_text") ? v.Find("new_text") : v.Find("newText");
  return o.IsString() && n.IsString();
}

void WriteNormalizedEditObject(pike::json::Writer& w, pike::json::View v) {
  w.BeginObject();
  const bool has_old = v.Contains("old_text");
  const bool has_new = v.Contains("new_text");
  for (auto it = v.ObjectIter(); it.Next();) {
    std::string_view key = it.Key();
    if (key == "oldText" && !has_old) {
      key = "old_text";
    } else if (key == "newText" && !has_new) {
      key = "new_text";
    }
    w.RawField(key, it.Value().AsRawJson());
  }
  w.EndObject();
}

bool HasCamelCaseEditKeys(pike::json::View edits_v) noexcept {
  if (!edits_v.IsArray()) return false;
  for (auto it = edits_v.ArrayIter(); it.Next();) {
    if (it.Value().IsObject() &&
        (it.Value().Contains("oldText") || it.Value().Contains("newText"))) {
      return true;
    }
  }
  return false;
}

std::optional<std::string> NormalizeEditArgumentsJson(std::string_view raw) {
  auto doc = pike::json::ParseDoc(raw);
  if (!doc.has_value() || !doc->Root().IsObject()) return std::nullopt;
  const pike::json::View root = doc->Root();

  const pike::json::View edits_v = root.Find("edits");
  std::optional<pike::json::Doc> parsed_edits_doc;
  pike::json::View resolved_edits = edits_v;
  bool needs_rewrite = false;
  if (edits_v.IsString()) {
    if (const auto str = edits_v.AsString()) {
      if (auto sub = pike::json::ParseDoc(*str);
          sub.has_value() &&
          (sub->Root().IsArray() || IsSingleEditObject(sub->Root()))) {
        parsed_edits_doc = std::move(*sub);
        resolved_edits = parsed_edits_doc->Root();
        needs_rewrite = true;
      }
    }
  } else if (IsSingleEditObject(edits_v) || HasCamelCaseEditKeys(edits_v)) {
    needs_rewrite = true;
  }

  const pike::json::View top_old =
      root.Find("old_text") ? root.Find("old_text") : root.Find("oldText");
  const pike::json::View top_new =
      root.Find("new_text") ? root.Find("new_text") : root.Find("newText");
  const bool has_top_pair = top_old.IsString() && top_new.IsString();
  if (!needs_rewrite && !has_top_pair) return std::nullopt;

  pike::json::Writer w;
  w.BeginObject();
  for (auto it = root.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const bool skip_top =
        has_top_pair && (key == "old_text" || key == "new_text" ||
                         key == "oldText" || key == "newText");
    if (key == "edits" || skip_top) continue;
    w.RawField(key, it.Value().AsRawJson());
  }
  w.BeginArray("edits");
  if (resolved_edits.IsArray()) {
    for (auto it = resolved_edits.ArrayIter(); it.Next();) {
      if (it.Value().IsObject()) {
        WriteNormalizedEditObject(w, it.Value());
      } else {
        w.Elem(pike::json::RawJson{it.Value().AsRawJson()});
      }
    }
  } else if (IsSingleEditObject(resolved_edits)) {
    WriteNormalizedEditObject(w, resolved_edits);
  }
  if (has_top_pair) {
    w.BeginObject();
    w.RawField("old_text", top_old.AsRawJson());
    w.RawField("new_text", top_new.AsRawJson());
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  return w.Finish();
}

}  // namespace

std::string_view CodemodeBaseDescription() noexcept {
  static constexpr std::string_view kDescription =
      "Run JavaScript in a sandbox (raw async function body, top-level "
      "await/return, no code fences). Only return/text()/image()/console.* "
      "comes back (return val auto-serializes JSON)—filter and aggregate "
      "in-script.\n"
      "Core APIs: tools.read(path | {path, offset?, limit?}), "
      "tools.read_many(paths | {paths, offset?, limit?, pattern?}) -> "
      "{files: [{path, text, lines, matches?}]}, "
      "tools.grep(pattern | {pattern, path?, glob?, structured?}), "
      "tools.find(pattern | {pattern, path?, structured?}), "
      "tools.edit({path, edits: [{old_text, new_text}]}), "
      "tools.edit_many(files | {files: [{path, edits} | {path, content}]}), "
      "tools.write(path, content | {path, content}), "
      "tools.bash(cmd | {command, timeout?}), Promise.all, "
      "batch(items, fn, concurrency?), store(k, v)/load(k), ENV, "
      "// @options: {\"timeout_ms\": 60000, \"max_output_tokens\": 10000}.";
  return kDescription;
}

namespace {

constexpr std::size_t kScriptOnlyToolCount = 2U;

// Script-only tools come last.
std::span<const ToolSpec> AllToolSpecs() noexcept {
  static const std::array<ToolSpec, 10U + kScriptOnlyToolCount> kSpecs{{
      {
          .name = "read",
          .kind = ToolKind::kRead,
          .read_only = true,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet = "Read file or directory contents",
          .prompt_guidelines = kReadGuidelines,
          .description =
              "Read the contents of a file or directory. Supports text files, "
              "directories, images (jpg, png, gif, webp, bmp), and PDFs. "
              "Images and PDFs are sent as attachments. Files >24KB read "
              "without limit show the first 500 lines or 20KB plus a "
              "[Remaining symbols] jump-map; pass offset (1-based; negative "
              "counts backwards from EOF for files) and limit (up to 2000 "
              "lines / 50K chars) to read specific sections. column_offset "
              "resumes a long line; anchored=true returns numbered lines and "
              "a snapshot for edit.line_edits.",
          .parameters_schema = CachedSchema<ReadArgs, ExcludeStructuredField>(),
      },
      {
          .name = "bash",
          .kind = ToolKind::kBash,
          .read_only = false,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet = "Execute bash commands",
          .prompt_guidelines = kBashGuidelines,
          .description =
              "Execute a bash command in the current working directory. "
              "Returns combined stdout and stderr. Output is truncated to "
              "300 lines or 12KB inline (whichever is hit first), keeping the "
              "head, error clusters, and tail; when truncated, the full output "
              "is saved to a spill log whose path is included. Optionally "
              "provide a timeout in seconds (no default timeout).",
          .parameters_schema = CachedSchema<BashArgs>(),
      },
      {
          .name = "edit",
          .kind = ToolKind::kEdit,
          .read_only = false,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet =
              "Make precise file edits with exact text replacement, including "
              "multiple disjoint edits in one call",
          .prompt_guidelines = kEditGuidelines,
          .description =
              "Edit a single file using either exact text replacement or "
              "snapshot-checked line_edits. Exact edits[].old_text must match "
              "a unique, non-overlapping region of the original file. "
              "line_edits replaces or deletes inclusive 1-based line ranges "
              "from the same snapshot returned by read anchored=true; an "
              "empty new_text deletes the range. The two modes are mutually "
              "exclusive. Merge nearby exact edits instead of emitting "
              "overlapping edits.",
          .parameters_schema = CachedSchema<EditArgs>(),
      },
      {
          .name = "write",
          .kind = ToolKind::kWrite,
          .read_only = false,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet = "Create or overwrite files",
          .prompt_guidelines = kWriteGuidelines,
          .description =
              "Write content to a file. Creates the file if it doesn't exist, "
              "overwrites if it does. Automatically creates parent "
              "directories.",
          .parameters_schema = CachedSchema<WriteArgs>(),
      },
      {
          .name = "grep",
          .kind = ToolKind::kGrep,
          .read_only = true,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet =
              "Search file contents for patterns (respects .gitignore)",
          .description =
              "Search file contents for a single-line pattern. Returns one "
              "record per matching line, with path, line number and a "
              "match-centered excerpt of up to 500 code points. Respects "
              ".gitignore. Defaults to 100 matches. Reports incomplete "
              "searches and output clipped at 50 KiB.",
          .parameters_schema =
              CachedSchema<GrepParams, ExcludeStructuredField>(),
      },
      {
          .name = "find",
          .kind = ToolKind::kFind,
          .read_only = true,
          .exposure = ToolExposure::kDirect,
          .default_active = true,
          .prompt_snippet = "Find files by glob pattern (respects .gitignore)",
          .description =
              "Search for files by glob pattern. Returns matching file paths "
              "relative to the search directory. Respects .gitignore. Defaults "
              "to 1000 results. Reports incomplete searches and output clipped "
              "at 50 KiB.",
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
              "List directory contents in case-sensitive byte order with a "
              "'/' suffix for directories. Includes dotfiles. Defaults to 500 "
              "entries. Reports incomplete listings and output clipped at 50 "
              "KiB.",
          .parameters_schema = CachedSchema<LsParams>(),
      },
      {
          .name = "tool_search",
          .kind = ToolKind::kToolSearch,
          .read_only = true,
          .exposure = ToolExposure::kModelOnly,
          .default_active = false,
          .prompt_snippet = "Search deferred tools and activate matches",
          .description = "Search deferred tools by purpose. Matching tools and "
                         "their input "
                         "schemas become available on the next model turn.",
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
          .default_active = true,
          .prompt_snippet = "Run JavaScript that calls other tools",
          .prompt_guidelines = kCodemodeGuidelines,
          .description = CodemodeBaseDescription(),
          .parameters_schema =
              CachedSchema<CodemodeArgs, ExcludeCodemodeOptionFields>(),
      },
      {
          .name = "read_many",
          .kind = ToolKind::kReadMany,
          .read_only = true,
          .exposure = ToolExposure::kDirect,
          .prompt_snippet = {},
          .description =
              "Batch-read multiple files in one call (`offset`, `limit`, and "
              "optional C++-side literal `pattern` filter); returns structured "
              "lines or filtered `matches` and exact `total_lines` per file.",
          .parameters_schema = CachedSchema<ReadManyArgs>(),
          .script_only_parent = "read",
      },
      {
          .name = "edit_many",
          .kind = ToolKind::kEditMany,
          .read_only = false,
          .exposure = ToolExposure::kDirect,
          .prompt_snippet = {},
          .description =
              "Batch-edit or write multiple files in one call ({path, edits} | "
              "{path, content}); validates all files before writing any, and "
              "stops without rollback on a write failure.",
          .parameters_schema = CachedSchema<EditManyArgs>(),
          .script_only_parent = "edit",
      },
  }};
  return kSpecs;
}

const ToolSpec* FindSpec(std::span<const ToolSpec> specs,
                         std::string_view name) noexcept {
  const auto it = std::ranges::find(specs, name, &ToolSpec::name);
  return it == specs.end() ? nullptr : &*it;
}

}  // namespace

std::span<const ToolSpec> BuiltinToolSpecs() noexcept {
  const auto all = AllToolSpecs();
  return all.first(all.size() - kScriptOnlyToolCount);
}

std::span<const ToolSpec> ScriptOnlyToolSpecs() noexcept {
  return AllToolSpecs().last(kScriptOnlyToolCount);
}

std::span<const std::string_view> DefaultActiveToolNames() noexcept {
  return kDefaultActiveTools;
}

const ToolSpec* FindTool(std::string_view name) noexcept {
  return FindSpec(BuiltinToolSpecs(), name);
}

const ToolSpec* FindScriptTool(std::string_view name) noexcept {
  return FindSpec(AllToolSpecs(), name);
}

std::string_view BashParametersSchema() noexcept {
  return CachedSchema<BashArgs>();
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

bool IsCoreBuiltinToolName(std::string_view name) noexcept {
  const ToolSpec* spec = FindTool(name);
  return spec != nullptr && spec->kind != ToolKind::kToolSearch &&
         spec->kind != ToolKind::kToolCall;
}

bool IsMcpToolName(std::string_view name) noexcept {
  return name.starts_with("mcp__") || name == "list_mcp_resources" ||
         name == "list_mcp_resource_templates" || name == "read_mcp_resource";
}

ToolOutcome OkOutcome(const ToolCallRequest& request, std::string content,
                      pike::ai::ToolEffect effect) {
  return {.tool_call_id = request.id,
          .name = request.name,
          .success = true,
          .effect = effect,
          .content = std::move(content),
          .error = {}};
}

ToolOutcome FailOutcome(const ToolCallRequest& request, pike::Error error,
                        std::string detail, pike::ai::ToolEffect effect) {
  return {.tool_call_id = request.id,
          .name = request.name,
          .success = false,
          .effect = effect,
          .content = std::move(detail),
          .error = std::move(error)};
}

namespace {

pike::Result<void> ValidateReadCursor(std::string_view name,
                                      read_kernel::ReadCursor cursor) {
  if (!cursor.IsValid()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      pike::StrCat({name,
                                    ": offset must be nonzero and coordinates "
                                    "must be within ±2147483647"}));
  }
  return {};
}

pike::Result<ReadManyArgs> ValidateReadManyArguments(
    std::string_view arguments) {
  PIKE_ASSIGN_OR_RETURN(auto args,
                        ParseArgs<ReadManyArgs>("read_many", arguments));
  PIKE_TRY(ValidateReadCursor("read_many", {args.offset.value_or(1)}));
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
    const EditManyFileEntry& entry = args.files[i];
    if (entry.path.empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "edit_many: files[" + std::to_string(i) +
                            "].path must be a non-empty string");
    }
    const bool has_edits = !entry.edits.empty();
    const bool has_content = entry.content.has_value();
    if (has_edits == has_content) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          has_edits ? ("edit_many: files[" + std::to_string(i) +
                       "] must specify either 'edits' or 'content', not both")
                    : ("edit_many: files[" + std::to_string(i) +
                       "] must specify either non-empty 'edits' or 'content'"));
    }
    for (std::size_t j = 0U; j < entry.edits.size(); ++j) {
      if (entry.edits[j].old_text.empty()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "edit_many: files[" + std::to_string(i) + "].edits[" +
                              std::to_string(j) +
                              "].old_text must be a non-empty string");
      }
    }
  }
  return args;
}

}  // namespace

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
      PIKE_TRY(ValidateReadCursor(call.name, {args.offset.value_or(1),
                                              args.column_offset.value_or(0)}));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kWrite: {
      PIKE_ASSIGN_OR_RETURN(auto args,
                            ParseArgs<WriteArgs>(call.name, call.arguments));
      PIKE_TRY(CheckNonEmpty(call.name, "path", args.path));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kEdit: {
      const auto normalized = NormalizeEditArgumentsJson(call.arguments);
      const std::string_view effective_args =
          normalized ? std::string_view{*normalized}
                     : std::string_view{call.arguments};
      PIKE_ASSIGN_OR_RETURN(auto args,
                            ParseArgs<EditArgs>(call.name, effective_args));
      PIKE_TRY(CheckNonEmpty(call.name, "path", args.path));
      if (args.edits.empty() == args.line_edits.empty()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "edit: provide exactly one of edits or line_edits");
      }
      if ((args.line_edits.empty() && args.snapshot.has_value()) ||
          (!args.line_edits.empty() && !args.snapshot.has_value())) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "edit: snapshot is required with line_edits and is "
                          "invalid with edits");
      }
      for (std::size_t i = 0; i < args.edits.size(); ++i) {
        if (args.edits[i].old_text.empty()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "edit: edits[" + std::to_string(i) +
                                "].old_text must be a non-empty string");
        }
      }
      for (std::size_t i = 0; i < args.line_edits.size(); ++i) {
        const auto& line = args.line_edits[i];
        if (line.start_line == 0 ||
            (line.end_line.has_value() && *line.end_line == 0)) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "edit: line_edits line numbers are 1-based");
        }
      }
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kBash: {
      PIKE_ASSIGN_OR_RETURN(auto args,
                            ParseArgs<BashArgs>(call.name, call.arguments));
      PIKE_TRY(bash_kernel::ValidateBashSemantics(args));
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
      if (args.pattern.size() > 4096U ||
          (args.glob && args.glob->size() > 4096U)) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "grep: patterns and globs must fit in 4 KiB");
      }
      if (args.pattern.find_first_of("\r\n") != std::string::npos ||
          (!args.literal && CrossesLines(args.pattern))) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "grep: use bash for cross-line patterns");
      }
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
      if (args.pattern.size() > 4096U) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "find: glob must fit in 4 KiB");
      }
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
    case ToolKind::kReadMany:
      return ValidateReadManyArguments(call.arguments);
    case ToolKind::kEditMany:
      return ValidateEditManyArguments(call.arguments);
  }
  return pike::Fail(pike::ErrorCode::kInternal, "unreachable tool kind");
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
