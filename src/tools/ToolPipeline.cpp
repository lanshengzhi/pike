#include "pike/tools/ToolPipeline.hpp"

#include <glaze/glaze.hpp>

#include <pike/support/EventLoop.hpp>
#include <pike/support/ProcDriver.hpp>
#include <pike/tools/CodemodeSandbox.hpp>

#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits.h>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools {

// ---- Argument structs -------------------------------------------------------
// Wire structs keep required strings optional so a missing field is distinct
// from an explicitly empty value (write with no `content` must never
// truncate a file). Unknown keys are schema violations.
//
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
// One entry of the model-facing `edits` array. CamelCase member names are the
// wire keys; every other key inside an entry is a schema violation.
struct EditPairWire {
  std::optional<std::string> oldText{};
  std::optional<std::string> newText{};
};
// `edits` is the supported shape. The top-level legacy single-edit fields stay
// parseable for clients written against the original single-edit contract
// (`oldText` / `newText`) and pike's earlier snake_case spelling (`old_text` /
// `new_text`).
// Validation accepts a complete legacy pair only as a one-element edit list and
// rejects mixing it with `edits`, so the compatibility path cannot weaken the
// uniqueness, overlap, or no-partial-write checks.
struct EditWire {
  std::optional<std::string> path{};
  std::optional<std::vector<EditPairWire>> edits{};
  std::optional<std::string> oldText{};
  std::optional<std::string> newText{};
  std::optional<std::string> old_text{};
  std::optional<std::string> new_text{};
};
struct BashWire {
  std::optional<std::string> command{};
  std::optional<std::uint64_t> timeout_ms{};
};
struct CodemodeWire {
  std::optional<std::string> script{};
  std::optional<std::uint64_t> timeout_ms{};
};

}  // namespace tool_wire

using namespace tool_wire;

namespace {

using namespace tool_wire;

// ---- Built-in tool registry -------------------------------------------------

enum class ToolKind : std::uint8_t { kRead, kWrite, kEdit, kBash, kCodemode };

struct ToolSpec {
  std::string_view name;
  ToolKind kind;
  bool read_only;
  std::string_view description;
  // JSON Schema object for `arguments`, generated below from the same wire
  // struct that ParseArguments reads (see the schema-derivation section).
  std::string_view parameters_schema;
};

// ---- Built-in tool schema derivation ---------------------------------------
//
// One source of truth for what each built-in tool accepts: the wire struct.
// glaze parses the wire structs by reflection, so the member names are
// exactly the keys ParseArguments accepts. The generator below reflects the
// same structs again (glz::reflect) for names, declaration order, and C++
// field types, and adds only what reflection cannot know — descriptions,
// required flags, integer minimums, array minItems — from one constexpr
// table per struct. The tables are locked to their structs at compile time
// (same size, same key names, same order), so a wire field cannot be added,
// renamed, or reordered without the published schema following: what the
// runtime accepts and what the model is told can no longer drift silently.
// The migration doctest pins the generated text byte-for-byte to the frozen
// hand-written literals this section replaced.
//
// The one deliberate divergence is the edit legacy spellings: they stay
// parseable (see EditWire) but are marked unpublished, so the schema still
// declares only the supported `edits` shape.
//
// glz::write_json_schema (also vendored) is not used: it emits $defs/anyOf
// scaffolding and its own key order, so reproducing pike's frozen compact
// literals would need a hand-written post-pass — a third declaration to keep
// in sync, exactly the drift this generator removes.

// Per-field publication metadata for one wire struct, positional: entry i
// describes reflected field i. Well-formedness is compile-time checked
// (FieldTableLockedToStruct below).
struct FieldMeta {
  std::string_view key{};          // Wire key; must equal the reflected name.
  std::string_view description{};  // Published description; non-empty when
                                   // published.
  bool required{false};            // Listed in the schema's "required" array.
  bool published{true};            // Legacy-only fields parse but stay
                                   // undeclared.
  std::uint64_t minimum{0};        // Integer fields: "minimum"; must be > 0.
  std::uint64_t min_items{0};      // Array fields: "minItems"; must be > 0.
};

constexpr std::array<FieldMeta, 3> kReadFields{{
    {.key = "path",
     .description = "Path to the file to read (relative or absolute).",
     .required = true},
    {.key = "offset",
     .description = "Line number to start reading from (1-indexed).",
     .minimum = 1},
    {.key = "limit",
     .description = "Maximum number of lines to read.",
     .minimum = 1},
}};

constexpr std::array<FieldMeta, 2> kWriteFields{{
    {.key = "path",
     .description = "Path to the file to write (relative or absolute).",
     .required = true},
    {.key = "content",
     .description =
         "Content to write to the file; missing parent directories are "
         "created.",
     .required = true},
}};

constexpr std::array<FieldMeta, 6> kEditFields{{
    {.key = "path",
     .description = "Path to the file to edit (relative or absolute).",
     .required = true},
    {.key = "edits",
     .description =
         "One or more targeted replacements, each matched against the "
         "original file. Every oldText must be unique and must not overlap "
         "another edit; merge nearby changes into one edit.",
     .required = true,
     .min_items = 1},
    // Legacy single-edit spellings (see EditWire): parseable for old
    // clients, never declared to the model.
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
     .description =
         "Shell command executed with /bin/sh -c inside the workspace.",
     .required = true},
    {.key = "timeout_ms",
     .description = "Per-invocation timeout ceiling in milliseconds.",
     .minimum = 1},
}};

constexpr std::array<FieldMeta, 2> kCodemodeFields{{
    {.key = "script",
     .description =
         "JavaScript program executed in an embedded QuickJS sandbox. It "
         "may use top-level await and return a value. The global tools "
         "object exposes read, write, edit, bash, and call(name, args); each "
         "returns a Promise. tools.edit accepts { path, edits: [{ oldText, "
         "newText }] }.",
     .required = true},
    {.key = "timeout_ms",
     .description = "Per-invocation wall-clock timeout ceiling in "
                    "milliseconds.",
     .minimum = 1},
}};

// The field table for one wire struct. An unknown struct fails the build, so
// an array-of-struct field cannot smuggle in an undeclared nested object.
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
  } else if constexpr (std::same_as<W, CodemodeWire>) {
    return kCodemodeFields;
  } else {
    static_assert(sizeof(W) == 0, "no schema field table for this wire struct");
  }
}

// The C++ type of wire struct W's reflected field at index I.
template <typename W, std::size_t I>
using WireField =
    std::remove_reference_t<typename glz::reflect<W>::template type<I>>;

// JSON classification of wire field types. The wire structs use exactly
// these three shapes; a field of any other shape fails the emitter's
// static_assert, forcing the parser-facing struct and the published schema
// to grow together.
template <typename T>
struct IsWireStringField : std::false_type {};
template <>
struct IsWireStringField<std::optional<std::string>> : std::true_type {};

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

// Emission sink for pass one: counts the exact output length.
struct SchemaLengthCounter {
  std::size_t length{0};
  constexpr void Append(std::string_view text) { length += text.size(); }
};

// Emission sink for pass two: fills a buffer of exactly the counted length.
// Both passes run the same emission code in constant evaluation, so a fill
// longer than its count is a compile-time array-bounds error, never a
// silent truncation.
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

// Appends `text` as a JSON string literal. The frozen keys and descriptions
// contain nothing that needs escaping, so they pass through byte-identical;
// the escape arms keep any future metadata from producing invalid JSON.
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

// Decimal text for a schema bound (a small positive number today).
constexpr void AppendUnsigned(auto& out, std::uint64_t value) {
  char reversed[20];  // std::uint64_t never needs more than 20 digits.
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

// Emits one field's JSON Schema; the reflected C++ type alone decides the
// JSON type.
template <typename W, std::size_t I>
constexpr void EmitFieldSchema(auto& out) {
  using Field = WireField<W, I>;
  const FieldMeta field = FieldTableFor<W>()[I];
  if constexpr (IsWireStringField<Field>::value) {
    out.Append(R"({"type":"string","description":)");
    AppendJsonString(out, field.description);
    out.Append("}");
  } else if constexpr (IsWireIntegerField<Field>::value) {
    out.Append(R"({"type":"integer","minimum":)");
    AppendUnsigned(out, field.minimum);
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

// Emits `"key":<field schema>` for field I when published, comma-separated.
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

// Emits a key of the "required" array for published required fields, in
// field order.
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

// Emits the JSON Schema object for wire struct W:
//   {"type":"object","properties":{...},"required":[...],
//    "additionalProperties":false}
// Properties and required keys appear in field-declaration order, skipping
// unpublished legacy fields, which reproduces the frozen literals exactly.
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

// Well-formedness of one table entry against its reflected field type.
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
  if constexpr (IsWireIntegerField<Field>::value) {
    return field.minimum > 0;
  } else if constexpr (IsWireStructArrayField<Field>::value) {
    return field.min_items > 0;
  } else {
    return true;
  }
}

template <typename W, std::size_t... I>
consteval bool AllFieldsWellFormed(std::index_sequence<I...>) {
  return (FieldWellFormed<W, I>() && ...);
}

// Compile-time lockstep between a wire struct and its field table: same
// size, same key names, same order, well-formed entries. A wire field added,
// renamed, or reordered without a matching table entry (or vice versa) fails
// here, so what glaze parses and what the schema declares cannot drift apart
// silently.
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

static_assert(FieldTableLockedToStruct<ReadWire>(),
              "kReadFields must match ReadWire's fields");
static_assert(FieldTableLockedToStruct<WriteWire>(),
              "kWriteFields must match WriteWire's fields");
static_assert(FieldTableLockedToStruct<EditWire>(),
              "kEditFields must match EditWire's fields");
static_assert(FieldTableLockedToStruct<EditPairWire>(),
              "kEditPairFields must match EditPairWire's fields");
static_assert(FieldTableLockedToStruct<BashWire>(),
              "kBashFields must match BashWire's fields");
static_assert(FieldTableLockedToStruct<CodemodeWire>(),
              "kCodemodeFields must match CodemodeWire's fields");

// Exact-length schema text for wire struct W, generated in two constexpr
// passes (count, then fill) so the buffer cannot overflow and both passes
// are verified as constant expressions.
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

// Published built-in schemas: string views over compile-time buffers, the
// same shape the old hand-written literals held.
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
constexpr const auto& kCodemodeSchemaText = SchemaTextFor<CodemodeWire>::kValue;
constexpr std::string_view kCodemodeSchema{kCodemodeSchemaText.chars.data(),
                                           kCodemodeSchemaText.length};

constexpr ToolSpec kToolSpecs[] = {
    ToolSpec{.name = "read",
             .kind = ToolKind::kRead,
             .read_only = true,
             .description =
                 "Read a workspace file, optionally by line offset and limit.",
             .parameters_schema = kReadSchema},
    ToolSpec{.name = "write",
             .kind = ToolKind::kWrite,
             .read_only = false,
             .description =
                 "Write content to a workspace file, creating missing parent "
                 "directories and overwriting an existing file.",
             .parameters_schema = kWriteSchema},
    ToolSpec{
        .name = "edit",
        .kind = ToolKind::kEdit,
        .read_only = false,
        .description =
            "Edit a workspace file with one or more unique, non-overlapping "
            "exact-text replacements, all matched against the original "
            "content.",
        .parameters_schema = kEditSchema},
    ToolSpec{.name = "bash",
             .kind = ToolKind::kBash,
             .read_only = false,
             .description =
                 "Execute a shell command asynchronously inside the workspace.",
             .parameters_schema = kBashSchema},
    ToolSpec{.name = "codemode",
             .kind = ToolKind::kCodemode,
             .read_only = false,
             .description =
                 "Execute JavaScript in an embedded QuickJS sandbox that can "
                 "asynchronously call the workspace tools and return a "
                 "consolidated result.",
             .parameters_schema = kCodemodeSchema},
};

const ToolSpec* FindTool(std::string_view name) {
  for (const ToolSpec& spec : kToolSpecs) {
    if (spec.name == name) {
      return &spec;
    }
  }
  return nullptr;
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
  std::optional<std::uint64_t> timeout_ms{};
};
struct CodemodeArgs {
  std::string script{};
  std::optional<std::uint64_t> timeout_ms{};
};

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

// Normalizes the supported `edits` array or a complete legacy single-edit
// pair into one edit list. The legacy forms are accepted only on their own
// (never combined with `edits` or with each other) and each entry is still
// checked for required, non-empty oldText, so compatibility cannot bypass the
// uniqueness/overlap/no-partial-write contract enforced at execution time.
pike::Result<std::vector<EditPair>> NormalizeEdits(EditWire& wire) {
  const bool has_legacy_camel =
      wire.oldText.has_value() || wire.newText.has_value();
  const bool has_legacy_snake =
      wire.old_text.has_value() || wire.new_text.has_value();
  if (wire.edits.has_value() && (has_legacy_camel || has_legacy_snake)) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "edit: 'edits' cannot be combined with legacy top-level "
                      "oldText/newText "
                      "fields");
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

// ---- Filesystem helpers
// ------------------------------------------------------

std::string ParentPath(std::string_view absolute) {
  if (absolute.empty() || absolute == "/") {
    return "/";
  }
  const std::size_t slash = absolute.find_last_of('/');
  if (slash == std::string_view::npos || slash == 0) {
    return "/";
  }
  return std::string{absolute.substr(0, slash)};
}

std::string JoinPath(std::string_view parent, std::string_view child) {
  if (parent == "/") {
    return "/" + std::string{child};
  }
  return std::string{parent} + "/" + std::string{child};
}

bool IsWithinRoot(std::string_view path, std::string_view root) {
  if (root == "/") {
    return !path.empty() && path.front() == '/';
  }
  if (path == root) {
    return true;
  }
  return path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
         path[root.size()] == '/';
}

// Identity of the canonical target captured during authorization. Comparing it
// with the fstat() of an opened descriptor detects a path swapped for another
// file (for example a symlink planted after the workspace check).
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

// Authorize stage for file tools: stat the already-canonicalized target with
// lstat (a final symlink means it was swapped after realpath), reject existing
// non-regular targets, and remember a regular target's identity so Execute can
// prove it opened the same inode. A missing target is allowed for write.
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

// Open a file for reading without ever blocking the reactor on a special
// target. The pre-open lstat rejects non-regular files and symlinks; a known
// expected identity catches a swap before open. O_NONBLOCK/O_NOFOLLOW make the
// race safe: open cannot sleep on a FIFO and cannot follow a freshly planted
// final symlink; fstat revalidates the opened inode.
pike::Result<int> OpenRegularFile(
    const std::string& path, std::string_view display_path,
    std::optional<FileIdentity> expected_identity = std::nullopt,
    FileIdentity* opened_identity = nullptr) {
  // lstat() before open rejects FIFOs, sockets, devices, directories and
  // symlinks with a structured error instead of entering the reactor (where a
  // non-blocking read of, say, a FIFO with a live writer can spin 0ms timers
  // forever).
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
  // fstat() after open closes the stat/open race: the path could have been
  // swapped for a special file or another regular file between the two calls.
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

// Write a regular file without ever blocking the reactor on a special target.
// The pre-open lstat rejects existing non-regular files; O_NONBLOCK/O_NOFOLLOW
// keep a race from sleeping in open() or following a planted symlink. The
// opened inode must be regular and must match both the pre-open stat and the
// identity authorized earlier. Truncation happens only after those checks, so
// a swapped target is never destroyed.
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
  // fstat() after open closes the stat/open race: a path swapped for a FIFO or
  // another regular file is rejected before truncation.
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

  // Regular-file writes do not need O_NONBLOCK; restore blocking so the write
  // loop retains ordinary descriptor semantics.
  const int flags = ::fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
    (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  }

  // Truncate only after the opened inode is proven to be the authorized file.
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

// mkdir -p for the parent of `path` (path components are already verified to
// live inside the workspace).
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

// A dynamically registered tool entry. Owned through a unique_ptr in Impl so
// the pointer stays valid across later registrations.
struct DynamicEntry {
  pike::ai::ToolSchema schema{};
  std::function<AsyncToolOp(const ToolCallRequest&,
                            DynamicTool::CompletionCallback)>
      start{};
};

struct ValidatedCall {
  ToolCallRequest request;
  const ToolSpec* spec;  // nullptr for a dynamic tool.
  const DynamicEntry* dynamic{nullptr};
  std::variant<ReadArgs, WriteArgs, EditArgs, BashArgs, CodemodeArgs> args;
  std::string resolved_path{};  // File tools: workspace-absolute target.
  // File tools: identity of the regular target observed during Authorize.
  // Executors compare it with the opened descriptor before reading/writing.
  std::optional<FileIdentity> authorized_identity{};
};

// ---- Executors (Execute stage) ----------------------------------------------

ToolOutcome OkOutcome(const ToolCallRequest& request, std::string content) {
  return ToolOutcome{.tool_call_id = request.id,
                     .name = request.name,
                     .success = true,
                     .content = std::move(content),
                     .error = {}};
}

ToolOutcome FailOutcome(const ToolCallRequest& request, pike::Error error,
                        std::string detail = {}) {
  ToolOutcome outcome{.tool_call_id = request.id,
                      .name = request.name,
                      .success = false,
                      .content = std::move(detail),
                      .error = std::move(error)};
  return outcome;
}

std::string SelectReadLines(const std::string& data, const ReadArgs& args) {
  // Locate line boundaries: line i starts at offsets[i]; a line's slice runs
  // up to and including its terminating newline when one exists.
  std::vector<std::size_t> starts;
  starts.push_back(0);
  for (std::size_t i = 0; i < data.size(); ++i) {
    if (data[i] == '\n' && i + 1 < data.size()) {
      starts.push_back(i + 1);
    }
  }

  const std::size_t first = args.offset.value_or(1);  // 1-based.
  std::string selected;
  if (first <= starts.size()) {
    std::size_t count = starts.size() - first + 1;
    if (args.limit.has_value()) {
      count = std::min(count, static_cast<std::size_t>(*args.limit));
    }
    const std::size_t begin = starts[first - 1];
    // End just past the last selected line's newline, or at EOF when the
    // file has no trailing newline.
    const std::size_t last_line = first - 1 + (count - 1);
    const std::size_t newline = data.find('\n', starts[last_line]);
    const std::size_t end =
        newline == std::string::npos ? data.size() : newline + 1;
    selected = data.substr(begin, end - begin);
  }
  return selected;
}

ToolOutcome ExecuteRead(const ToolCallRequest& request, const ReadArgs& args,
                        const std::string& resolved, std::size_t max_read_bytes,
                        std::optional<FileIdentity> authorized_identity) {
  auto snapshot = ReadWholeFile(resolved, max_read_bytes, authorized_identity);
  if (!snapshot.has_value()) {
    return FailOutcome(request, std::move(snapshot.error()));
  }
  return OkOutcome(request, SelectReadLines(snapshot->data, args));
}

// Stage 4 for one read-only group: every read is opened and advanced through
// reactor-scheduled chunk reads before the group completes, so operations
// overlap on the single reactor thread without blocking it. The large read in
// tests deliberately finishes after a tiny read requested later, proving the
// group is genuinely in flight together rather than a sequential loop.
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
  const ToolPipeline::Config& config;
  std::vector<ToolOutcome>& outcomes;
  std::function<void()> on_done{};
  std::vector<std::shared_ptr<ReadTask>> tasks{};
  std::size_t remaining{0};
  bool finished{false};

  ReadGroupState(pike::EventLoop& loop_ref, const ToolPipeline::Config& cfg,
                 std::vector<ToolOutcome>& outcomes_ref,
                 std::function<void()> done_cb)
      : loop(loop_ref),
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
          OkOutcome(call.request, SelectReadLines(task->data, args));
    }
    Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
    if (remaining > 0) {
      --remaining;
    }
    MaybeFinishGroup();
  }

  void CancelAll() {
    if (finished) {
      return;
    }
    finished = true;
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
    pike::EventLoop& loop, const ToolPipeline::Config& config,
    const std::vector<std::optional<ValidatedCall>>& validated,
    std::span<const std::size_t> indices, std::vector<ToolOutcome>& outcomes,
    std::function<void()> on_done) {
  if (indices.empty()) {
    if (on_done) {
      on_done();
    }
    return {};
  }

  auto state = std::make_shared<ReadGroupState>(loop, config, outcomes,
                                                std::move(on_done));
  state->tasks.reserve(indices.size());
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
    auto task = std::make_shared<ReadTask>();
    task->call = &*slot;
    task->outcome_index = index;
    state->tasks.push_back(task);
    const ReadArgs& args = std::get<ReadArgs>(task->call->args);
    state->Notify(task->call->request, ToolPipeline::ExecutionPhase::kStarted);
    const pike::Result<int> opened = OpenRegularFile(
        task->call->resolved_path, args.path, task->call->authorized_identity);
    if (!opened.has_value()) {
      task->error = opened.error();
      state->Finish(task);
      continue;
    }
    task->fd = *opened;
    state->ScheduleNext(task);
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

  // Match every edit against the original content, never against the result of
  // an earlier edit. Each oldText must match exactly one unique location.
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

  // Reject overlapping or nested ranges before any write. Sorting by start
  // makes adjacent range comparisons sufficient.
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

  // Apply from the end so offsets stay valid against the original content.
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

ToolOutcome BashOutcome(const ToolCallRequest& request,
                        const pike::ProcDriver::Outcome& final,
                        pike::EventLoop::Milliseconds timeout) {
  std::string content = "exit_code=" + std::to_string(final.exit_code) + "\n";
  content += final.stdout_data;
  if (!final.stderr_data.empty()) {
    if (final.stdout_data.empty() || final.stdout_data.back() != '\n') {
      content += '\n';
    }
    content += "[stderr]\n";
    content += final.stderr_data;
  }
  if (final.stdout_truncated || final.stderr_truncated) {
    content += "\n[output truncated]\n";
  }

  switch (final.reason) {
    case pike::ProcDriver::ExitReason::kExited:
      if (final.exit_code == 0) {
        return OkOutcome(request, std::move(content));
      }
      return FailOutcome(
          request,
          pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                          "bash: command exited with exit_code=" +
                              std::to_string(final.exit_code)),
          std::move(content));
    case pike::ProcDriver::ExitReason::kSignaled:
      return FailOutcome(request,
                         pike::MakeError(pike::ErrorCode::kSubprocessFailed,
                                         "bash: command terminated by signal " +
                                             std::to_string(final.term_signal)),
                         std::move(content));
    case pike::ProcDriver::ExitReason::kTimeout:
      return FailOutcome(
          request,
          pike::MakeError(pike::ErrorCode::kTimeout,
                          "bash: command timed out after " +
                              std::to_string(timeout.count()) + "ms"),
          std::move(content));
    case pike::ProcDriver::ExitReason::kCancelled:
      // Interrupted in flight: the call records an aborted result with pi's
      // "Operation aborted" (pi agent-loop.ts:626) and keeps the partial
      // output in the content, so no call is left without a result and the
      // record persists like any other tool outcome (ADR-0007).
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
  return args.timeout_ms.has_value()
             ? pike::EventLoop::Milliseconds{static_cast<int64_t>(
                   *args.timeout_ms)}
             : config.bash_default_timeout;
}

ToolOutcome ExecuteCodemode(const ToolCallRequest& request,
                            const CodemodeArgs& args,
                            const ToolPipeline::Config& config,
                            CodemodeSandbox& sandbox) {
  const std::chrono::milliseconds timeout =
      args.timeout_ms.has_value()
          ? std::chrono::milliseconds{static_cast<int64_t>(*args.timeout_ms)}
          : std::chrono::milliseconds{0};
  auto result = sandbox.Run(args.script, timeout);
  if (!result.has_value()) {
    return FailOutcome(request, std::move(result.error()));
  }
  // Cap the guest-returned value exactly like bash caps captured output:
  // keep the head and append a deterministic truncation marker, so the guest
  // can never hand the provider an unbounded tool result.
  std::string value = std::move(result->value);
  if (value.size() > config.codemode_max_output_bytes) {
    value.resize(config.codemode_max_output_bytes);
    value += "\n[output truncated]\n";
  }
  return OkOutcome(request, std::move(value));
}

CodemodeHostOutcome ToHostOutcome(ToolOutcome outcome) {
  return CodemodeHostOutcome{.success = outcome.success,
                             .content = std::move(outcome.content),
                             .error = std::move(outcome.error)};
}

}  // namespace

struct ToolPipeline::Impl {
  Impl(pike::EventLoop& loop_ref, Config cfg)
      : loop(loop_ref), config(std::move(cfg)), procs(loop_ref) {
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

  // Resolve a tool-supplied path against the workspace with POSIX symlink
  // semantics: existing components are canonicalized through realpath while
  // '..' still applies to the resolved parent, and a missing tail is appended
  // lexically. The final canonical path must stay inside the workspace.
  // Authorize stage.
  pike::Result<std::string> ResolveInWorkspace(const std::string& path) const {
    const std::string& root = config.workspace_root;
    std::string current = path.starts_with('/') ? "/" : root;
    std::string_view rest = path;
    if (path.starts_with('/')) {
      const std::size_t first = path.find_first_not_of('/');
      rest = first == std::string::npos ? std::string_view{}
                                        : std::string_view{path}.substr(first);
    }

    std::vector<std::string> pending;
    bool missing = false;
    std::size_t pos = 0;
    while (pos <= rest.size()) {
      const std::size_t slash = rest.find('/', pos);
      const std::size_t end =
          slash == std::string_view::npos ? rest.size() : slash;
      const std::string_view component = rest.substr(pos, end - pos);
      pos = slash == std::string_view::npos ? rest.size() + 1 : slash + 1;
      if (component.empty() || component == ".") {
        continue;
      }
      if (component == "..") {
        if (missing) {
          if (!pending.empty()) {
            pending.pop_back();
          } else {
            current = ParentPath(current);
          }
        } else {
          current = ParentPath(current);
        }
        continue;
      }
      if (missing) {
        pending.emplace_back(component);
        continue;
      }

      const std::string next = JoinPath(current, component);
      struct stat st{};
      if (::lstat(next.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
          char resolved[PATH_MAX];
          if (::realpath(next.c_str(), resolved) == nullptr) {
            return pike::Fail(
                pike::ErrorCode::kInvalidArgument,
                "path '" + path +
                    "' contains a dangling or unresolvable symlink");
          }
          current = resolved;
        } else {
          current = next;
        }
      } else if (errno == ENOENT) {
        missing = true;
        pending.emplace_back(component);
      } else {
        return pike::Fail(
            pike::ErrorCode::kInvalidArgument,
            "cannot resolve path '" + path + "': " + std::strerror(errno));
      }
    }

    for (const std::string& component : pending) {
      current = JoinPath(current, component);
    }
    if (!IsWithinRoot(current, root)) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "path '" + path + "' escapes the workspace root");
    }
    return current;
  }

  // Validate one call: parse arguments and check schema constraints. A
  // missing required field is reported distinctly from an explicit empty
  // value; write content may be empty but must be present.
  const DynamicEntry* FindDynamic(std::string_view name) const {
    for (const std::unique_ptr<DynamicEntry>& entry : dynamic_tools) {
      if (entry->schema.name == name) {
        return entry.get();
      }
    }
    return nullptr;
  }

  static pike::Result<ValidatedCall> ValidateDynamic(
      const ToolCallRequest& call, const DynamicEntry* dynamic) {
    // Stage 1 for dynamic tools: arguments must be a JSON object. The
    // per-tool schema is the remote server's business (MCP tools/call
    // validates it), but a non-object payload is already invalid here.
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
    if (wire.timeout_ms.has_value() && *wire.timeout_ms == 0) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "bash: timeout_ms must be >= 1");
    }
    return BashArgs{.command = std::move(*wire.command),
                    .timeout_ms = wire.timeout_ms};
  }

  static pike::Result<CodemodeArgs> ValidateCodemode(
      const ToolCallRequest& call) {
    PIKE_ASSIGN_OR_RETURN(
        auto wire, (ParseArguments<CodemodeWire>(call.name, call.arguments)));
    if (!wire.script.has_value()) {
      return std::unexpected(MissingRequired(call.name, "script"));
    }
    if (wire.script->empty()) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "codemode: script must be a non-empty string");
    }
    if (wire.timeout_ms.has_value() && *wire.timeout_ms == 0) {
      return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                        "codemode: timeout_ms must be >= 1");
    }
    return CodemodeArgs{.script = std::move(*wire.script),
                        .timeout_ms = wire.timeout_ms};
  }

  pike::Result<ValidatedCall> Validate(const ToolCallRequest& call) const {
    const ToolSpec* spec = FindTool(call.name);
    if (spec == nullptr) {
      const DynamicEntry* dynamic = FindDynamic(call.name);
      if (dynamic == nullptr) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "unknown tool '" + call.name + "'");
      }
      return ValidateDynamic(call, dynamic);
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
      case ToolKind::kCodemode: {
        PIKE_ASSIGN_OR_RETURN(validated.args, ValidateCodemode(call));
        break;
      }
    }
    return validated;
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
      case ToolKind::kBash:
      case ToolKind::kCodemode:
        return FailOutcome(
            call.request,
            pike::MakeError(pike::ErrorCode::kInternal,
                            "non-local tool dispatched synchronously"));
    }
    return FailOutcome(call.request, pike::MakeError(pike::ErrorCode::kInternal,
                                                     "unreachable tool kind"));
  }

  // ---- Codemode host-call scheduling ----
  //
  // The Schedule stage keeps mutating and shell tools in one serial lane. A
  // guest script requests the same tools from inside one Promise.allSettled,
  // so the bridge reproduces that contract for the calls of a single pump:
  // host tools start in guest request order, a local file tool waits for every
  // host call the guest requested before it, and consecutive async calls
  // (shell and dynamic/MCP tools) overlap under the sandbox's shared budget
  // and cancel handle.
  struct HostJob {
    ValidatedCall call;
    CodemodeHostCallback complete{};
    CodemodeHostOperation operation{};
    bool concurrent{false};  // bash and dynamic (MCP) tools overlap.
    bool started{false};
    bool cancelled{false};
  };

  void Notify(const ToolCallRequest& request,
              ToolPipeline::ExecutionPhase phase) {
    if (config.observer) {
      config.observer(request, phase);
    }
  }

  // Starts queued jobs in request order. A job that completes synchronously
  // inside StartHostJob re-enters here; the outer loop picks the work up.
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
        return;  // Nothing queued, or a local tool holds the lane.
      }
      if (!next->concurrent && concurrent_in_flight) {
        return;  // A local tool waits for async calls requested before it.
      }
      StartHostJob(next);
      if (!next->concurrent) {
        return;  // Local file tools run one at a time, in request order.
      }
    }
  }

  void StartHostJob(const std::shared_ptr<HostJob>& job) {
    job->started = true;
    if (job->call.spec == nullptr) {
      StartDynamicHostJob(job);
    } else if (job->call.spec->kind == ToolKind::kBash) {
      StartShellJob(job);
    } else {
      StartLocalJob(job);
    }
  }

  // Local file tools run through a 0 ms timer so their completion lands during
  // the nested pump instead of on the guest's C call stack.
  void StartLocalJob(const std::shared_ptr<HostJob>& job) {
    const pike::OpId timer = loop.ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{0}, [this, job]() {
          Notify(job->call.request, ToolPipeline::ExecutionPhase::kStarted);
          ToolOutcome outcome = ExecuteLocalSync(job->call);
          Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
          FinishHostJob(job, ToHostOutcome(std::move(outcome)));
        });
    job->operation = CodemodeHostOperation{
        .op = timer,
        .cancel = [this, timer] { (void)loop.CancelTimer(timer); },
    };
  }

  void StartDynamicHostJob(const std::shared_ptr<HostJob>& job) {
    if (job->call.dynamic == nullptr || !job->call.dynamic->start) {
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
    Notify(job->call.request, ToolPipeline::ExecutionPhase::kStarted);
    AsyncToolOp op = job->call.dynamic->start(
        job->call.request, [this, job](pike::Result<std::string> result) {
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
    Notify(job->call.request, ToolPipeline::ExecutionPhase::kStarted);
    auto spawned = procs.Spawn(
        {"/bin/sh", "-c", args.command},
        pike::ProcDriver::SpawnConfig{
            .max_output_bytes = config.max_output_bytes,
            .deadline = pike::EventLoop::Now() + timeout,
            .working_directory = config.workspace_root,
        },
        [this, job](pike::ProcDriver::Stream stream, std::string_view data) {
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
        [this, job, timeout](pike::OpId,
                             const pike::ProcDriver::Outcome& outcome) {
          ToolOutcome tool = BashOutcome(job->call.request, outcome, timeout);
          Notify(job->call.request, ToolPipeline::ExecutionPhase::kFinished);
          FinishHostJob(job, ToHostOutcome(std::move(tool)));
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
        .cancel = [this, op = *spawned] { (void)procs.Cancel(op); },
    };
  }

  // Reports one finished host job exactly once and advances the queue.
  void FinishHostJob(const std::shared_ptr<HostJob>& job,
                     CodemodeHostOutcome outcome) {
    const auto it = std::find(host_jobs.begin(), host_jobs.end(), job);
    if (it == host_jobs.end() || job->cancelled) {
      return;  // Cancelled by a run that already gave up on the result.
    }
    host_jobs.erase(it);
    CodemodeHostCallback complete = std::move(job->complete);
    complete(std::move(outcome));
    DrainHostJobs();
  }

  // Drops a queued or in-flight host job when the sandbox run is abandoned
  // (deadline, memory limit, or script error). Teardown deliberately does not
  // start the next queued job: the whole run is unwinding.
  void CancelHostJob(const std::shared_ptr<HostJob>& job) {
    const auto it = std::find(host_jobs.begin(), host_jobs.end(), job);
    if (it == host_jobs.end()) {
      return;  // Already reported.
    }
    job->cancelled = true;
    host_jobs.erase(it);
    if (job->started && job->operation.cancel) {
      auto cancel = std::move(job->operation.cancel);
      cancel();
    }
  }

  // Async host bridge used by the Codemode sandbox. Calls are validated and
  // authorized eagerly, queued in guest request order, and started by
  // DrainHostJobs on the reactor; each reports exactly once, possibly after the
  // sandbox run has already been abandoned. Recursive codemode calls and
  // dynamically registered tools are rejected: a dynamic handler may pump the
  // reactor on its own deadline, which the sandbox budget cannot bound.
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
    auto checked = Validate(request);
    if (!checked.has_value()) {
      return reject(std::move(checked.error()));
    }
    if (checked->spec != nullptr &&
        checked->spec->kind == ToolKind::kCodemode) {
      return reject(pike::MakeError(
          pike::ErrorCode::kToolValidationFailed,
          "codemode: host tools cannot invoke codemode recursively"));
    }

    if (checked->spec != nullptr && checked->spec->kind != ToolKind::kBash) {
      std::string path;
      switch (checked->spec->kind) {
        case ToolKind::kRead:
          path = std::get<ReadArgs>(checked->args).path;
          break;
        case ToolKind::kWrite:
          path = std::get<WriteArgs>(checked->args).path;
          break;
        case ToolKind::kEdit:
          path = std::get<EditArgs>(checked->args).path;
          break;
        case ToolKind::kBash:
        case ToolKind::kCodemode:
          break;
      }
      auto resolved = ResolveInWorkspace(path);
      if (!resolved.has_value()) {
        return reject(std::move(resolved.error()));
      }
      checked->resolved_path = std::move(*resolved);
      auto identity = AuthorizeFileTarget(checked->resolved_path, path);
      if (!identity.has_value()) {
        return reject(std::move(identity.error()));
      }
      checked->authorized_identity = std::move(*identity);
    }

    auto job = std::make_shared<HostJob>();
    job->concurrent =
        checked->spec == nullptr || checked->spec->kind == ToolKind::kBash;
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
    std::size_t begin;  // kReadGroup: [begin, end) indexes; kSerial: index.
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
          active_cancel = StartReadGroup(impl->loop, impl->config, validated,
                                         group, outcomes, [self, &sync_done]() {
                                           self->active_cancel = {};
                                           if (self->advancing) {
                                             sync_done = true;
                                             return;
                                           }
                                           self->Advance();
                                         });
          if (!sync_done) {
            return;  // Async read group in flight on reactor.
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
          // Dynamic (e.g. MCP) tool: start asynchronously.
          if (call.dynamic == nullptr || !call.dynamic->start) {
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
          AsyncToolOp dyn_op = call.dynamic->start(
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
                        c.request, pike::MakeError(pike::ErrorCode::kCancelled,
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
          impl->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
          auto self = shared_from_this();
          auto step_done = std::make_shared<bool>(false);
          auto spawned = impl->procs.Spawn(
              {"/bin/sh", "-c", args.command},
              pike::ProcDriver::SpawnConfig{
                  .max_output_bytes = impl->config.max_output_bytes,
                  .deadline = pike::EventLoop::Now() + timeout,
                  .working_directory = impl->config.workspace_root,
              },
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
              [self, idx, timeout, step_done](
                  pike::OpId, const pike::ProcDriver::Outcome& outcome) {
                if (*step_done) {
                  return;
                }
                *step_done = true;
                self->active_cancel = {};
                const ToolCallRequest& req = self->validated[idx]->request;
                self->outcomes[idx] = BashOutcome(req, outcome, timeout);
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
          // Run QuickJS on a 0 ms reactor timer so StartBatch returns
          // immediately and CancelActive() can abort before or during script
          // execution.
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
                self->outcomes[idx] =
                    ExecuteCodemode(c.request, std::get<CodemodeArgs>(c.args),
                                    self->impl->config, *self->impl->sandbox);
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

        // Synchronous local file tool (write / edit / single read).
        impl->Notify(call.request, ToolPipeline::ExecutionPhase::kStarted);
        outcomes[idx] = impl->ExecuteLocalSync(call);
        impl->Notify(call.request, ToolPipeline::ExecutionPhase::kFinished);
      }

      Finish();
    }
  };

  ~Impl() { *alive = false; }

  pike::EventLoop& loop;
  Config config;
  pike::ProcDriver procs;
  std::unique_ptr<CodemodeSandbox> sandbox;
  std::optional<pike::Error> config_error;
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
  std::vector<pike::ai::ToolSchema> schemas;
  schemas.reserve(std::size(kToolSpecs) + impl_->dynamic_tools.size());
  for (const ToolSpec& spec : kToolSpecs) {
    schemas.push_back(pike::ai::ToolSchema{
        .name = std::string{spec.name},
        .description = std::string{spec.description},
        .parameters_json = std::string{spec.parameters_schema},
    });
  }
  for (const std::unique_ptr<DynamicEntry>& entry : impl_->dynamic_tools) {
    schemas.push_back(entry->schema);
  }
  return schemas;
}

Status ToolPipeline::RegisterTool(DynamicTool tool) {
  if (tool.schema.name.empty()) {
    return Fail(ErrorCode::kInvalidArgument,
                "ToolPipeline::RegisterTool requires a non-empty tool name");
  }
  if (!tool.start) {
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
  auto entry = std::make_unique<DynamicEntry>();
  entry->schema = std::move(tool.schema);
  entry->start = std::move(tool.start);
  impl_->dynamic_tools.push_back(std::move(entry));
  return Ok();
}

bool ToolPipeline::UnregisterTool(std::string_view name) {
  for (auto it = impl_->dynamic_tools.begin(); it != impl_->dynamic_tools.end();
       ++it) {
    if ((*it)->schema.name == name) {
      impl_->dynamic_tools.erase(it);
      return true;
    }
  }
  return false;
}

bool ToolPipeline::HasTool(std::string_view name) const {
  return FindTool(name) != nullptr || impl_->FindDynamic(name) != nullptr;
}

namespace {

std::string PathForFileTool(const ValidatedCall& call) {
  switch (call.spec->kind) {
    case ToolKind::kRead:
      return std::get<ReadArgs>(call.args).path;
    case ToolKind::kWrite:
      return std::get<WriteArgs>(call.args).path;
    case ToolKind::kEdit:
      return std::get<EditArgs>(call.args).path;
    case ToolKind::kBash:
    case ToolKind::kCodemode:
      return {};
  }
  return {};
}

}  // namespace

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

  // Stage 1 (Validate) and Stage 2 (Authorize). Failures become outcomes but
  // never abort the batch.
  batch->validated.resize(calls.size());
  for (std::size_t i = 0; i < calls.size(); ++i) {
    auto checked = impl_->Validate(calls[i]);
    if (!checked.has_value()) {
      batch->outcomes[i] = FailOutcome(calls[i], std::move(checked.error()));
      continue;
    }
    if (checked->spec != nullptr && checked->spec->kind != ToolKind::kBash &&
        checked->spec->kind != ToolKind::kCodemode) {
      const std::string path = PathForFileTool(*checked);
      auto resolved = impl_->ResolveInWorkspace(path);
      if (!resolved.has_value()) {
        batch->outcomes[i] = FailOutcome(calls[i], std::move(resolved.error()));
        continue;
      }
      checked->resolved_path = std::move(*resolved);
      auto identity = AuthorizeFileTarget(checked->resolved_path, path);
      if (!identity.has_value()) {
        batch->outcomes[i] = FailOutcome(calls[i], std::move(identity.error()));
        continue;
      }
      checked->authorized_identity = std::move(*identity);
    }
    batch->validated[i] = std::move(*checked);
  }

  // Stage 3 (Schedule): maximal read-only groups run concurrently at their
  // stream position; write/shell/dynamic/codemode tools keep strict order.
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
