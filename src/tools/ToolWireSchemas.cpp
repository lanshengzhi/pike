#include "ToolWireSchemas.hpp"

#include "BashKernelTypes.hpp"
#include "BashPrepare.hpp"
#include "CodemodeProtocol.hpp"
#include "ReadKernel.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace pike::tools {

namespace tool_wire {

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

// `BashWire` and `BashStopWire` are defined in `BashKernelTypes.hpp`.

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

struct ToolWireFieldOpts {
  std::string_view description{};
  bool required{false};
  std::uint64_t minimum{0};
  bool has_minimum{false};
  std::uint64_t maximum{0};
  bool has_maximum{false};
  std::uint64_t min_items{0};
};

template <typename W, typename MemberT>
struct ToolWireFieldDesc {
  using MemberType = MemberT;
  std::string_view key{};
  MemberT W::* member{};
  std::string_view description{};
  bool required{false};
  std::uint64_t minimum{0};
  bool has_minimum{false};
  std::uint64_t maximum{0};
  bool has_maximum{false};
  std::uint64_t min_items{0};
};

template <typename W, typename MemberT>
constexpr ToolWireFieldDesc<W, MemberT> MakeToolWireField(
    std::string_view key, MemberT W::* member, ToolWireFieldOpts opts) {
  return ToolWireFieldDesc<W, MemberT>{
      .key = key,
      .member = member,
      .description = opts.description,
      .required = opts.required,
      .minimum = opts.minimum,
      .has_minimum = opts.has_minimum,
      .maximum = opts.maximum,
      .has_maximum = opts.has_maximum,
      .min_items = opts.min_items,
  };
}

constexpr auto kReadFields = std::tuple{
    MakeToolWireField(
        "path", &ReadWire::path,
        {.description =
             "Path to the file or directory to read (relative or absolute)",
         .required = true}),
    MakeToolWireField(
        "offset", &ReadWire::offset,
        {.description =
             "1-based line number or directory entry to start reading from "
             "(default: 1; negative counts backwards from EOF for files)"}),
    MakeToolWireField(
        "limit", &ReadWire::limit,
        {.description = "Maximum number of lines or directory entries to read "
                        "(default: 2000)",
         .minimum = 0,
         .has_minimum = true}),
};

constexpr auto kWriteFields = std::tuple{
    MakeToolWireField(
        "path", &WriteWire::path,
        {.description = "Path to the file to write (relative or absolute)",
         .required = true}),
    MakeToolWireField(
        "content", &WriteWire::content,
        {.description =
             "Content to write to the file; missing parent directories are "
             "created",
         .required = true}),
};

constexpr auto kEditFields = std::tuple{
    MakeToolWireField(
        "path", &EditWire::path,
        {.description = "Path to the file to edit (relative or absolute)",
         .required = true}),
    MakeToolWireField(
        "edits", &EditWire::edits,
        {.description =
             "One or more targeted replacements, each matched against the "
             "original file. Every old_text must be unique and must not "
             "overlap another edit; merge nearby changes into one edit.",
         .required = true,
         .min_items = 1}),
};

constexpr auto kEditPairFields = std::tuple{
    MakeToolWireField(
        "old_text", &EditPairWire::old_text,
        {.description =
             "Exact text for one targeted replacement. Must occur exactly once "
             "in the original file and must not overlap another "
             "edits[].old_text.",
         .required = true}),
    MakeToolWireField(
        "new_text", &EditPairWire::new_text,
        {.description = "Replacement text for this targeted edit.",
         .required = true}),
};

constexpr auto kBashFields = std::tuple{
    MakeToolWireField(
        "command", &BashWire::command,
        {.description = "Shell command to execute", .required = true}),
    MakeToolWireField(
        "timeout", &BashWire::timeout,
        {.description =
             "Optional positive timeout in seconds (foreground default: 120s, "
             "clamped to 1800s)"}),
    MakeToolWireField(
        "background", &BashWire::background,
        {.description =
             "Optional boolean: run as a session background job after a short "
             "launch observation window"}),
};

constexpr auto kBashStopFields = std::tuple{
    MakeToolWireField(
        "id", &BashStopWire::id,
        {.description = "Identifier of the running background job to stop "
                        "(e.g. 'bg_1')",
         .required = true}),
};

constexpr auto kGrepFields = std::tuple{
    MakeToolWireField(
        "pattern", &GrepWire::pattern,
        {.description = "Search pattern (regex or literal string)",
         .required = true}),
    MakeToolWireField(
        "path", &GrepWire::path,
        {.description =
             "Directory or file to search (default: current directory)"}),
    MakeToolWireField(
        "glob", &GrepWire::glob,
        {.description =
             "Filter files by glob pattern relative to path, e.g. "
             "'src/**/*.cpp'. Without '/', e.g. '*.cpp', it matches file names "
             "at any depth"}),
    MakeToolWireField(
        "ignore_case", &GrepWire::ignore_case,
        {.description = "Case-insensitive search (default: false)"}),
    MakeToolWireField(
        "literal", &GrepWire::literal,
        {.description = "Treat pattern as literal string instead of regex "
                        "(default: false)"}),
    MakeToolWireField(
        "context", &GrepWire::context,
        {.description =
             "Number of lines to show before and after each match (default: 0)",
         .minimum = 0,
         .has_minimum = true}),
    MakeToolWireField(
        "limit", &GrepWire::limit,
        {.description = "Maximum number of matches to return (default: 100)",
         .minimum = 1,
         .has_minimum = true}),
};

constexpr auto kFindFields = std::tuple{
    MakeToolWireField(
        "pattern", &FindWire::pattern,
        {.description =
             "Glob pattern relative to the search directory, e.g. "
             "'src/**/*.cpp'. Without '/', e.g. '*.cpp', it matches file names "
             "at any depth",
         .required = true}),
    MakeToolWireField(
        "path", &FindWire::path,
        {.description = "Directory to search in (default: current directory)"}),
    MakeToolWireField(
        "limit", &FindWire::limit,
        {.description = "Maximum number of results (default: 1000)",
         .minimum = 1,
         .has_minimum = true}),
};

constexpr auto kLsFields = std::tuple{
    MakeToolWireField(
        "path", &LsWire::path,
        {.description = "Directory to list (default: current directory)"}),
    MakeToolWireField(
        "limit", &LsWire::limit,
        {.description = "Maximum number of entries to return (default: 500)",
         .minimum = 1,
         .has_minimum = true}),
};

constexpr auto kToolSearchFields = std::tuple{
    MakeToolWireField(
        "query", &ToolSearchWire::query,
        {.description = "Search query for deferred tools.", .required = true}),
    MakeToolWireField(
        "limit", &ToolSearchWire::limit,
        {.description = "Maximum number of tools to return. Defaults to 8.",
         .minimum = 1,
         .has_minimum = true}),
};

constexpr auto kCodemodeFields = std::tuple{
    MakeToolWireField(
        "code", &CodemodeWire::code,
        {.description =
             "JavaScript source code to execute inside an async function body "
             "(top-level await and return supported)",
         .required = true}),
    MakeToolWireField(
        "timeout_ms", &CodemodeWire::timeout_ms,
        {.description =
             "Optional wall-clock timeout in milliseconds (default: 120000, "
             "clamped max: 600000)",
         .minimum = 1,
         .has_minimum = true,
         .maximum = codemode::kMaxTimeoutMs,
         .has_maximum = true}),
    MakeToolWireField(
        "max_output_tokens", &CodemodeWire::max_output_tokens,
        {.description =
             "Optional estimated output token budget override (default: 12500)",
         .minimum = 1,
         .has_minimum = true}),
};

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
  } else if constexpr (std::same_as<W, CodemodeWire>) {
    return kCodemodeFields;
  } else {
    static_assert(sizeof(W) == 0, "no schema field table for this wire struct");
  }
}

template <typename T>
struct VectorElem {
  static constexpr bool kIsVec = false;
  using Type = void;
};
template <typename E>
struct VectorElem<std::optional<std::vector<E>>> {
  static constexpr bool kIsVec = true;
  using Type = E;
};

template <typename T>
struct IntOpt {
  static constexpr bool kIsInt = false;
};
template <typename V>
  requires(std::integral<V> && !std::same_as<V, bool>)
struct IntOpt<std::optional<V>> {
  static constexpr bool kIsInt = true;
};

template <typename W>
consteval bool FieldTableLockedToStruct() {
  constexpr auto kTable = FieldTableFor<W>();
  constexpr std::size_t kN = std::tuple_size_v<decltype(kTable)>;
  std::array<std::string_view, kN> keys{};
  std::size_t idx = 0;
  bool valid = true;
  std::apply(
      [&](const auto&... field) {
        (([&] {
           if (field.key.empty() || field.description.empty()) {
             valid = false;
           }
           using MemberT = typename std::decay_t<decltype(field)>::MemberType;
           if constexpr (VectorElem<MemberT>::kIsVec) {
             if (field.min_items == 0) {
               valid = false;
             }
           }
           keys[idx++] = field.key;
         }()),
         ...);
      },
      kTable);
  if (!valid) {
    return false;
  }
  for (std::size_t i = 0; i < kN; ++i) {
    for (std::size_t j = i + 1; j < kN; ++j) {
      if (keys[i] == keys[j]) {
        return false;
      }
    }
  }
  return true;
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
static_assert(FieldTableLockedToStruct<CodemodeWire>());

template <typename W, bool (*IncludeField)(std::string_view) = nullptr>
std::string BuildObjectSchema();

template <typename W, typename MemberT>
void WriteFieldSchema(pike::json::Writer& w,
                      const ToolWireFieldDesc<W, MemberT>& f) {
  w.BeginObject(f.key);
  if constexpr (std::same_as<MemberT, std::optional<std::string>>) {
    w.Field("type", "string");
    w.Field("description", f.description);
  } else if constexpr (std::same_as<MemberT, std::optional<bool>>) {
    w.Field("type", "boolean");
    w.Field("description", f.description);
  } else if constexpr (std::same_as<MemberT, std::optional<double>>) {
    w.Field("type", "number");
    w.Field("description", f.description);
  } else if constexpr (IntOpt<MemberT>::kIsInt) {
    w.Field("type", "integer");
    if (f.has_minimum) {
      w.Field("minimum", f.minimum);
    }
    if (f.has_maximum) {
      w.Field("maximum", f.maximum);
    }
    w.Field("description", f.description);
  } else if constexpr (VectorElem<MemberT>::kIsVec) {
    using Elem = typename VectorElem<MemberT>::Type;
    w.Field("type", "array");
    w.Field("minItems", f.min_items);
    w.Field("description", f.description);
    if constexpr (std::same_as<Elem, std::string>) {
      w.RawField("items", R"({"type":"string"})");
    } else {
      w.RawField("items", BuildObjectSchema<Elem>());
    }
  } else {
    static_assert(sizeof(W) == 0, "wire field type has no JSON Schema mapping");
  }
  w.EndObject();
}

constexpr bool ExcludeBackgroundField(std::string_view key) noexcept {
  return key != "background";
}

template <typename W, bool (*IncludeField)(std::string_view)>
std::string BuildObjectSchema() {
  constexpr auto kTable = FieldTableFor<W>();
  pike::json::Writer w;
  w.BeginObject();
  w.Field("type", "object");
  w.BeginObject("properties");
  std::vector<std::string_view> required;
  std::apply(
      [&](const auto&... field) {
        (([&] {
           if constexpr (IncludeField != nullptr) {
             if (!IncludeField(field.key)) {
               return;
             }
           }
           WriteFieldSchema(w, field);
           if (field.required) {
             required.push_back(field.key);
           }
         }()),
         ...);
      },
      kTable);
  w.EndObject();
  w.BeginArray("required");
  for (const std::string_view req : required) {
    w.Elem(req);
  }
  w.EndArray();
  w.Field("additionalProperties", false);
  w.EndObject();
  return w.Finish();
}

template <typename W, bool (*IncludeField)(std::string_view) = nullptr>
std::string_view CachedSchema() {
  static const std::string kSchema = BuildObjectSchema<W, IncludeField>();
  return kSchema;
}

constexpr std::array<std::string_view, 5> kDefaultActiveToolsForegroundOnly = {
    "read", "bash", "edit", "write", "codemode"};
constexpr std::array<std::string_view, 6> kDefaultActiveToolsWithBackground = {
    "read", "bash", "bash_stop", "edit", "write", "codemode"};

template <typename W>
pike::Status ParseToolWireObject(pike::json::View obj, W& out);

template <typename MemberT>
pike::Status ParseToolWireFieldValue(std::string_view key, pike::json::View val,
                                     MemberT& dest) {
  if constexpr (std::same_as<MemberT, std::optional<std::string>>) {
    const auto s = val.AsString();
    if (!s.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "field '" + std::string{key} + "' must be a string");
    }
    dest = std::string{*s};
    return pike::Ok();
  } else if constexpr (std::same_as<MemberT, std::optional<bool>>) {
    const auto b = val.AsBool();
    if (!b.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "field '" + std::string{key} + "' must be a boolean");
    }
    dest = b;
    return pike::Ok();
  } else if constexpr (std::same_as<MemberT, std::optional<double>>) {
    const auto d = val.AsDouble();
    if (!d.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "field '" + std::string{key} + "' must be a number");
    }
    dest = d;
    return pike::Ok();
  } else if constexpr (std::same_as<MemberT, std::optional<std::int64_t>>) {
    const auto n = val.AsInt64();
    if (!n.has_value()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "field '" + std::string{key} + "' must be an integer");
    }
    dest = n;
    return pike::Ok();
  } else if constexpr (std::same_as<MemberT, std::optional<std::uint64_t>>) {
    const auto n = val.AsUint64();
    if (!n.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kInvalidArgument,
          "field '" + std::string{key} + "' must be a non-negative integer");
    }
    dest = n;
    return pike::Ok();
  } else if constexpr (VectorElem<MemberT>::kIsVec) {
    using Elem = typename VectorElem<MemberT>::Type;
    if (!val.IsArray()) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "field '" + std::string{key} + "' must be an array");
    }
    std::vector<Elem> items;
    items.reserve(val.Size());
    for (auto it = val.ArrayIter(); it.Next();) {
      const pike::json::View elem = it.Value();
      if constexpr (std::same_as<Elem, std::string>) {
        const auto s = elem.AsString();
        if (!s.has_value()) {
          return pike::Fail(
              pike::ErrorCode::kInvalidArgument,
              "field '" + std::string{key} + "' items must be strings");
        }
        items.emplace_back(*s);
      } else {
        Elem item{};
        PIKE_TRY(ParseToolWireObject(elem, item));
        items.push_back(std::move(item));
      }
    }
    dest = std::move(items);
    return pike::Ok();
  } else {
    static_assert(sizeof(MemberT) == 0, "wire field type has no JSON parser");
  }
}

template <typename W>
pike::Status ParseToolWireObject(pike::json::View obj, W& out) {
  constexpr auto kTable = FieldTableFor<W>();
  constexpr auto kAllowed = [](const auto& table) {
    std::array<std::string_view,
               std::tuple_size_v<std::decay_t<decltype(table)>>>
        keys{};
    std::size_t idx = 0;
    std::apply([&](const auto&... field) { ((keys[idx++] = field.key), ...); },
               table);
    return keys;
  }(kTable);
  PIKE_TRY(obj.RejectUnknownKeys(kAllowed));

  pike::Status status = pike::Ok();
  std::apply(
      [&](const auto&... field) {
        (([&] {
           if (!status.has_value()) {
             return;
           }
           const pike::json::View val = obj.Find(field.key);
           if (!val || val.IsNull()) {
             return;
           }
           status =
               ParseToolWireFieldValue(field.key, val, out.*(field.member));
         }()),
         ...);
      },
      kTable);
  return status;
}

template <typename T>
pike::Result<T> ParseArguments(std::string_view tool,
                               std::string_view arguments) {
  auto doc = pike::json::ParseDoc(arguments);
  if (!doc.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool} +
            ": arguments are not valid JSON for the tool schema: " +
            doc.error().message);
  }
  T parsed{};
  if (const pike::Status st = ParseToolWireObject(doc->Root(), parsed);
      !st.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool} +
            ": arguments are not valid JSON for the tool schema: " +
            st.error().message);
  }
  return parsed;
}

pike::Error MissingRequired(std::string_view tool, std::string_view field) {
  return pike::MakeError(pike::ErrorCode::kToolValidationFailed,
                         std::string{tool} +
                             ": missing required string field '" +
                             std::string{field} + "'");
}

pike::Result<std::string> RequireNonEmpty(std::string_view tool,
                                          std::string_view field,
                                          std::optional<std::string>& opt,
                                          bool trim = false) {
  if (!opt.has_value()) {
    return std::unexpected(MissingRequired(tool, field));
  }
  std::string val = trim ? std::string{pike::TrimAscii(*opt)} : std::move(*opt);
  if (val.empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      std::string{tool} + ": " + std::string{field} +
                          " must be a non-empty string");
  }
  return val;
}

pike::Result<std::uint64_t> CheckPositiveLimit(
    std::string_view tool, std::optional<std::uint64_t> limit,
    std::uint64_t fallback, std::string_view zero_msg = "limit must be >= 1") {
  if (limit.has_value() && *limit == 0) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      std::string{tool} + ": " + std::string{zero_msg});
  }
  return limit.value_or(fallback);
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
    EditPairWire& e = (*wire.edits)[i];
    const std::string label = "edits[" + std::to_string(i) + "]";
    if (!e.old_text.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "edit: " + label + ": missing required string field 'old_text'");
    }
    if (!e.new_text.has_value()) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "edit: " + label + ": missing required string field 'new_text'");
    }
    if (e.old_text->empty()) {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "edit: " + label + ".old_text must be a non-empty string");
    }
    edits.push_back({.old_text = std::move(*e.old_text),
                     .new_text = std::move(*e.new_text)});
  }
  return edits;
}

pike::Result<ReadArgs> ValidateRead(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<ReadWire>(call.name, call.arguments)));
  PIKE_ASSIGN_OR_RETURN(
      std::string path,
      RequireNonEmpty(call.name, "path", wire.path, /*trim=*/true));
  return ReadArgs{
      .path = std::move(path), .offset = wire.offset, .limit = wire.limit};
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
  PIKE_ASSIGN_OR_RETURN(std::string path,
                        RequireNonEmpty(call.name, "path", wire.path));
  PIKE_ASSIGN_OR_RETURN(std::vector<EditPair> edits, NormalizeEdits(wire));
  return EditArgs{.path = std::move(path), .edits = std::move(edits)};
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
  PIKE_ASSIGN_OR_RETURN(
      std::string id, RequireNonEmpty(call.name, "id", wire.id, /*trim=*/true));
  return BashStopArgs{.id = std::move(id)};
}

pike::Result<GrepParams> ValidateGrep(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<GrepWire>(call.name, call.arguments)));
  PIKE_ASSIGN_OR_RETURN(std::string pattern,
                        RequireNonEmpty(call.name, "pattern", wire.pattern));
  PIKE_ASSIGN_OR_RETURN(
      std::uint64_t limit,
      CheckPositiveLimit(call.name, wire.limit, kDefaultGrepLimit));
  return GrepParams{
      .pattern = std::move(pattern),
      .path = std::move(wire.path),
      .glob = std::move(wire.glob),
      .ignore_case = wire.ignore_case.value_or(false),
      .literal = wire.literal.value_or(false),
      .context = wire.context.value_or(0),
      .limit = limit,
  };
}

pike::Result<FindParams> ValidateFind(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(auto wire,
                        (ParseArguments<FindWire>(call.name, call.arguments)));
  PIKE_ASSIGN_OR_RETURN(std::string pattern,
                        RequireNonEmpty(call.name, "pattern", wire.pattern));
  PIKE_ASSIGN_OR_RETURN(
      std::uint64_t limit,
      CheckPositiveLimit(call.name, wire.limit, kDefaultFindLimit));
  return FindParams{
      .pattern = std::move(pattern),
      .path = std::move(wire.path),
      .limit = limit,
  };
}

pike::Result<LsParams> ValidateLs(const ToolCallRequest& call) {
  const std::string_view raw = call.arguments.empty()
                                   ? std::string_view{"{}"}
                                   : std::string_view{call.arguments};
  PIKE_ASSIGN_OR_RETURN(auto wire, (ParseArguments<LsWire>(call.name, raw)));
  PIKE_ASSIGN_OR_RETURN(
      std::uint64_t limit,
      CheckPositiveLimit(call.name, wire.limit, kDefaultLsLimit));
  return LsParams{.path = std::move(wire.path), .limit = limit};
}

pike::Result<ToolSearchArgs> ValidateToolSearch(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(
      auto wire, (ParseArguments<ToolSearchWire>(call.name, call.arguments)));
  if (!wire.query.has_value()) {
    return std::unexpected(MissingRequired(call.name, "query"));
  }
  if (!pike::HasNonWhitespace(*wire.query)) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "tool_search: query must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(
      std::uint64_t limit,
      CheckPositiveLimit(call.name, wire.limit, kDefaultToolSearchLimit,
                         "limit must be a positive integer"));
  return ToolSearchArgs{.query = std::move(*wire.query), .limit = limit};
}

pike::Result<CodemodeArgs> ValidateCodemode(const ToolCallRequest& call) {
  PIKE_ASSIGN_OR_RETURN(
      auto wire, (ParseArguments<CodemodeWire>(call.name, call.arguments)));
  if (!wire.code.has_value()) {
    return std::unexpected(MissingRequired(call.name, "code"));
  }
  if (!pike::HasNonWhitespace(*wire.code)) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "codemode: code must not be empty");
  }
  if (wire.timeout_ms.has_value() && *wire.timeout_ms == 0U) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "codemode: timeout_ms must be >= 1");
  }
  if (wire.max_output_tokens.has_value() && *wire.max_output_tokens == 0U) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "codemode: max_output_tokens must be >= 1");
  }
  return CodemodeArgs{
      .code = std::move(*wire.code),
      .timeout_ms = wire.timeout_ms,
      .max_output_tokens = wire.max_output_tokens,
  };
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
          .parameters_schema = CachedSchema<ReadWire>(),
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
          .parameters_schema = CachedSchema<BashWire, ExcludeBackgroundField>(),
      },
      {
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
          .parameters_schema = CachedSchema<BashStopWire>(),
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
          .parameters_schema = CachedSchema<EditWire>(),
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
          .parameters_schema = CachedSchema<WriteWire>(),
      },
      {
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
          .parameters_schema = CachedSchema<GrepWire>(),
      },
      {
          .name = "find",
          .kind = ToolKind::kFind,
          .read_only = true,
          .exposure = ToolExposure::kDirect,
          .default_active = false,
          .prompt_snippet = "Find files by glob pattern",
          .description =
              "Search for files by glob pattern. Returns matching file paths "
              "relative to the search directory. Respects .gitignore. Output "
              "is truncated to 1000 results or 50KB (whichever is hit first).",
          .parameters_schema = CachedSchema<FindWire>(),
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
          .parameters_schema = CachedSchema<LsWire>(),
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
          .parameters_schema = CachedSchema<ToolSearchWire>(),
      },
      {
          .name = "codemode",
          .kind = ToolKind::kCodemode,
          .read_only = false,
          .exposure = ToolExposure::kModelOnly,
          .default_active = true,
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
          .parameters_schema = CachedSchema<CodemodeWire>(),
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
             ? CachedSchema<BashWire>()
             : CachedSchema<BashWire, ExcludeBackgroundField>();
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

void AppendJsonEscaped(std::string& out, std::string_view text) {
  static constexpr std::string_view kHex = "0123456789abcdef";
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
          out += "\\u00";
          out.push_back(kHex[c >> 4]);
          out.push_back(kHex[c & 0x0F]);
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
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
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateRead(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kWrite: {
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateWrite(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kEdit: {
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateEdit(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kBash: {
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateBash(call, options));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kBashStop: {
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateBashStop(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kGrep: {
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateGrep(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kFind: {
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateFind(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kLs: {
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateLs(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kToolSearch: {
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateToolSearch(call));
      return ValidatedArgs{std::move(args)};
    }
    case ToolKind::kCodemode: {
      PIKE_ASSIGN_OR_RETURN(auto args, ValidateCodemode(call));
      return ValidatedArgs{std::move(args)};
    }
  }
  return pike::Fail(pike::ErrorCode::kInternal, "unreachable tool kind");
}

pike::Status ValidateDynamicArgumentsJson(std::string_view tool_name,
                                          std::string_view raw_arguments) {
  const std::string_view arguments =
      raw_arguments.empty() ? std::string_view{"{}"} : raw_arguments;
  auto doc = pike::json::ParseDoc(arguments);
  if (!doc.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool_name} +
            ": arguments are not valid JSON: " + doc.error().message);
  }
  if (!doc->Root().IsObject()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        std::string{tool_name} + ": arguments must be a JSON object");
  }
  return pike::Ok();
}

pike::Status ValidateDynamicParametersSchema(std::string_view tool_name,
                                             std::string_view schema_json) {
  auto doc = pike::json::ParseDoc(schema_json);
  if (!doc.has_value()) {
    return pike::Fail(
        pike::ErrorCode::kInvalidArgument,
        "dynamic tool '" + std::string{tool_name} +
            "' has an invalid parameters schema: " + doc.error().message);
  }
  if (!doc->Root().IsObject()) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "dynamic tool '" + std::string{tool_name} +
                          "' parameters schema must be a JSON object");
  }
  return pike::Ok();
}

}  // namespace detail

}  // namespace pike::tools
