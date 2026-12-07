#include "ToolPipelineImpl.hpp"
#include "ToolSearchRanker.hpp"
#include "ToolWireSchemas.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/StringUtils.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::size_t kDefaultInputSchemaMaxChars = 16'000U;
constexpr std::size_t kCharsPerToken = 4U;
constexpr std::size_t kDefaultNamespaceDocsMaxChars = 32'000U;
constexpr std::size_t kMaxCodemodeHintFieldsChars = 240U;
constexpr std::size_t kMaxCodemodeHintTypeChars = 160U;
constexpr std::size_t kMaxHintRefHops = 16U;
constexpr std::size_t kMaxRefExpansions = 32U;
constexpr std::size_t kMaxSchemaRecursionDepth = 32U;
constexpr std::size_t kMaxTagChars = 80U;
constexpr std::string_view kIndent = "  ";
constexpr std::string_view kNestedBashReturnType =
    "{ output: string; exit_code: number; execution_stop: string; "
    "truncated: boolean; spill_path?: string; wall_time_ms: number; }";
constexpr std::string_view kNestedReadReturnType =
    "string | { path: string; kind: \"file\" | \"directory\"; "
    "total_lines?: number; total_entries?: number; lines?: string[]; "
    "start_line?: number; start_entry?: number; next_offset?: number; "
    "truncated: boolean; "
    "entries?: Array<{ name: string; is_dir: boolean; }>; }";
constexpr std::string_view kNestedReadDescription =
    "Read a file or directory (`structured: true` returns raw "
    "`lines`/`entries` "
    "& exact `total_lines`).";
constexpr std::string_view kNestedFindReturnType =
    "string | { root: string; files: Array<{ path: string; rel_path: string; "
    "is_dir: boolean; size_bytes: number; }>; total: number; "
    "truncated: boolean; }";
constexpr std::string_view kNestedFindDescription =
    "Find files by glob (respects .gitignore). Use `structured: true` for "
    "workspace-relative `path`s directly usable in read/edit.";
constexpr std::string_view kNestedGrepReturnType =
    "string | { matches: Array<{ path: string; line: number; text: string; "
    "is_context?: boolean; }>; files_matched: number; total_matches: number; "
    "truncated: boolean; }";
constexpr std::string_view kNestedGrepDescription =
    "Search file contents (respects .gitignore). Use `structured: true` for "
    "workspace-relative `{path, line, text}` matches.";
constexpr std::string_view kReadManyDescription =
    "Batch-read multiple files in one call; returns structured lines and exact "
    "`total_lines` per file.";
constexpr std::string_view kReadManySchema =
    R"({"type":"object","properties":{"paths":{"type":"array","items":{"type":"string"}},"limit":{"type":"integer","minimum":0}},"required":["paths"],"additionalProperties":false})";
constexpr std::string_view kReadManyReturnType =
    "{ files: Array<{ ok: boolean; path: string; kind?: string; "
    "lines?: string[]; total_lines?: number; truncated?: boolean; "
    "error?: string; }>; ok_count: number; error_count: number; }";
constexpr std::string_view kEditManyDescription =
    "Batch-edit multiple files in one call (`atomic: true` by default; "
    "validates all files before writing any).";
constexpr std::string_view kEditManySchema =
    R"({"type":"object","properties":{"files":{"type":"array","items":{"type":"object","properties":{"path":{"type":"string"},"edits":{"type":"array","items":{"type":"object","properties":{"old_text":{"type":"string"},"new_text":{"type":"string"}},"required":["old_text","new_text"],"additionalProperties":false}}},"required":["path","edits"],"additionalProperties":false}},"atomic":{"type":"boolean"}},"required":["files"],"additionalProperties":false})";
constexpr std::string_view kEditManyReturnType =
    "{ edited: Array<{ path: string; edits: number; }>; total_files: number; "
    "total_edits: number; errors?: Array<{ path: string; error: string; }>; }";

struct ToolMetadataView {
  std::string_view raw_name{};
  std::string_view namespace_name{};
  std::string_view namespace_description{};
  std::string_view namespace_instructions{};
  std::span<const std::string> namespace_aliases{};
  std::string_view description{};
  std::string_view input_schema_json{};
  std::optional<std::string_view> output_schema_json{};
  std::optional<std::string_view> return_type_override{};
  ToolExposure exposure{ToolExposure::kDirect};
  bool read_only{false};
  bool is_builtin{false};

  [[nodiscard]] bool IsDeferred() const noexcept {
    return exposure == ToolExposure::kDeferred;
  }
};

struct SearchToolHitWire {
  std::string name{};
  std::string js_name{};
  std::string namespace_name{};
  std::string description{};
  std::string exposure{"direct"};
  bool read_only{false};
  double score{0.0};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = SearchToolHitWire;
    return std::tuple{
        Field("name", &T::name),
        Field("js_name", &T::js_name),
        Field("namespace", &T::namespace_name),
        Field("description", &T::description),
        Field("exposure", &T::exposure),
        Field("read_only", &T::read_only),
        Field("score", &T::score),
    };
  }
};

struct NestedBashResultWire {
  std::string output{};
  int exit_code{0};
  std::string execution_stop{};
  bool truncated{false};
  std::optional<std::string> spill_path{};
  std::uint64_t wall_time_ms{0};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    using T = NestedBashResultWire;
    return std::tuple{
        Field("output", &T::output),
        Field("exit_code", &T::exit_code),
        Field("execution_stop", &T::execution_stop),
        Field("truncated", &T::truncated),
        Field("spill_path", &T::spill_path),
        Field("wall_time_ms", &T::wall_time_ms),
    };
  }
};

static_assert(pike::json::IsValidWireStruct<SearchToolHitWire>());
static_assert(pike::json::IsValidWireStruct<NestedBashResultWire>());

// ---- JSON Schema -> TypeScript declaration renderer ------------------------

struct SchemaRenderContext {
  pike::json::View root{};
  std::unordered_set<std::string_view> resolving{};
  std::size_t expansions{0};
  std::size_t max_ref_expansions{kMaxRefExpansions};
  std::size_t depth{0};
  bool include_tags{true};
  bool include_descriptions{true};
};

template <typename Range>
std::string JoinStrings(const Range& items, std::string_view sep) {
  std::string out;
  bool first = true;
  for (const auto& item : items) {
    if (!first) {
      out.append(sep);
    }
    first = false;
    out.append(item);
  }
  return out;
}

int HexDigitValue(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return 10 + (c - 'a');
  }
  if (c >= 'A' && c <= 'F') {
    return 10 + (c - 'A');
  }
  return -1;
}

std::optional<std::string> DecodeJsonPointerSegment(std::string_view raw) {
  std::string decoded;
  decoded.reserve(raw.size());
  for (std::size_t i = 0U; i < raw.size(); ++i) {
    if (raw[i] == '%') {
      if (i + 2U >= raw.size()) {
        return std::nullopt;
      }
      const int hi = HexDigitValue(raw[i + 1U]);
      const int lo = HexDigitValue(raw[i + 2U]);
      if (hi < 0 || lo < 0) {
        return std::nullopt;
      }
      decoded.push_back(static_cast<char>((hi << 4) | lo));
      i += 2U;
    } else {
      decoded.push_back(raw[i]);
    }
  }
  std::string out;
  out.reserve(decoded.size());
  for (std::size_t i = 0U; i < decoded.size(); ++i) {
    if (decoded[i] == '~' && i + 1U < decoded.size() &&
        (decoded[i + 1U] == '0' || decoded[i + 1U] == '1')) {
      out.push_back(decoded[i + 1U] == '1' ? '/' : '~');
      ++i;
    } else {
      out.push_back(decoded[i]);
    }
  }
  return out;
}

pike::json::View ResolveLocalRef(std::string_view ref, pike::json::View root) {
  if (ref == "#") {
    return root;
  }
  if (!ref.starts_with("#/")) {
    return {};
  }
  pike::json::View cur = root;
  for (std::size_t pos = 2U; pos <= ref.size();) {
    const std::size_t slash = ref.find('/', pos);
    const std::string_view seg = slash == std::string_view::npos
                                     ? ref.substr(pos)
                                     : ref.substr(pos, slash - pos);
    if (!seg.empty()) {
      if (!cur.IsObject()) {
        return {};
      }
      if (seg.find_first_of("%~") == std::string_view::npos) {
        cur = cur.Find(seg);
      } else {
        const auto key = DecodeJsonPointerSegment(seg);
        if (!key.has_value()) {
          return {};
        }
        cur = cur.Find(*key);
      }
      if (!cur) {
        return {};
      }
    }
    if (slash == std::string_view::npos) {
      break;
    }
    pos = slash + 1U;
  }
  return (cur.IsBool() || cur.IsObject()) ? cur : pike::json::View{};
}

bool IsJsIdentifier(std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  auto is_start = [](unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
           c == '$';
  };
  if (!is_start(static_cast<unsigned char>(name.front()))) {
    return false;
  }
  for (std::size_t i = 1U; i < name.size(); ++i) {
    const auto c = static_cast<unsigned char>(name[i]);
    if (!is_start(c) && !(c >= '0' && c <= '9')) {
      return false;
    }
  }
  return true;
}

std::string WriteJsonLiteral(pike::json::View val) {
  std::string out = val.AsRawJson();
  return out.empty() ? std::string{"unknown"} : out;
}

std::string PropertyKey(std::string_view name) {
  if (IsJsIdentifier(name)) {
    return std::string{name};
  }
  std::string quoted = pike::json::QuoteString(name);
  return quoted.empty() ? ("\"" + std::string{name} + "\"") : quoted;
}

std::string SanitizeSingleLineComment(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (std::size_t i = 0U; i < raw.size(); ++i) {
    const auto c = static_cast<unsigned char>(raw[i]);
    if (c == '\r' || c == '\n') {
      out += "\\n";
    } else if (c == 0xE2U && i + 2U < raw.size() &&
               static_cast<unsigned char>(raw[i + 1U]) == 0x80U &&
               (static_cast<unsigned char>(raw[i + 2U]) == 0xA8U ||
                static_cast<unsigned char>(raw[i + 2U]) == 0xA9U)) {
      out += (static_cast<unsigned char>(raw[i + 2U]) == 0xA8U) ? "\\u2028"
                                                                : "\\u2029";
      i += 2U;
    } else {
      out.push_back(raw[i]);
    }
  }
  return out;
}

template <typename Fn>
void ForEachLine(std::string_view text, const Fn& fn) {
  for (std::size_t pos = 0U; pos <= text.size();) {
    const std::size_t nl = text.find('\n', pos);
    std::string_view line = nl == std::string_view::npos
                                ? text.substr(pos)
                                : text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
    fn(line);
    if (nl == std::string_view::npos) break;
    pos = nl + 1U;
  }
}

std::vector<std::string> SplitTrimmedLines(std::string_view text) {
  std::vector<std::string> lines;
  if (!text.empty()) {
    ForEachLine(text, [&](std::string_view line) {
      if (const std::string_view t = pike::TrimAscii(line); !t.empty()) {
        lines.push_back(SanitizeSingleLineComment(t));
      }
    });
  }
  return lines;
}

std::string FormatDocComment(std::string_view description,
                             std::string_view indent) {
  const std::string_view trimmed = pike::TrimAscii(description);
  if (trimmed.empty()) return {};
  std::string escaped;
  escaped.reserve(trimmed.size());
  for (std::size_t i = 0U; i < trimmed.size(); ++i) {
    if (trimmed[i] == '*' && i + 1U < trimmed.size() &&
        trimmed[i + 1U] == '/') {
      escaped += "*\\/";
      ++i;
    } else {
      escaped.push_back(trimmed[i]);
    }
  }
  std::vector<std::string_view> lines;
  ForEachLine(escaped, [&](std::string_view line) { lines.push_back(line); });
  if (lines.size() == 1U) {
    return std::string{indent} + "/** " + std::string{lines[0]} + " */\n";
  }
  std::string out = std::string{indent} + "/**\n";
  for (const std::string_view line : lines) {
    out.append(indent);
    out += line.empty() ? " *\n" : (" * " + std::string{line} + "\n");
  }
  return out + std::string{indent} + " */\n";
}

std::string UnionTypes(std::vector<std::string> types) {
  std::vector<std::string> unique;
  unique.reserve(types.size());
  std::unordered_set<std::string_view> seen;
  for (const std::string& t : types) {
    if (t == "unknown") {
      return "unknown";
    }
    if (seen.insert(t).second) {
      unique.push_back(t);
    }
  }
  return unique.empty() ? std::string{"never"} : JoinStrings(unique, " | ");
}

std::string FormatNumberCompact(double v) {
  if (!std::isfinite(v)) {
    return {};
  }
  if (v == 0.0) {
    return "0";
  }
  if (std::abs(v) <= 9007199254740992.0 && std::trunc(v) == v) {
    return std::to_string(static_cast<std::int64_t>(v));
  }
  std::array<char, 64> buf{};
  const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
  return ec == std::errc{} ? std::string{buf.data(), ptr} : std::string{};
}

std::vector<pike::json::View> CollectConstraintBranches(pike::json::View prop) {
  std::vector<pike::json::View> out{prop};
  pike::json::View variants = prop.Find("anyOf");
  if (!variants.IsArray()) {
    variants = prop.Find("oneOf");
  }
  if (!variants.IsArray()) {
    return out;
  }
  pike::json::View single_non_null{};
  std::size_t non_null_count = 0U;
  for (auto it = variants.ArrayIter(); it.Next();) {
    const pike::json::View v = it.Value();
    if (v.IsObject() &&
        v.GetString("type") == std::optional<std::string_view>{"null"}) {
      continue;
    }
    ++non_null_count;
    if (v.IsObject()) {
      single_non_null = v;
    }
  }
  if (non_null_count == 1U && single_non_null) {
    out.push_back(single_non_null);
  }
  return out;
}

bool HasIntegerType(pike::json::View obj) noexcept {
  const pike::json::View t = obj.Find("type");
  if (const auto s = t.AsString()) {
    return *s == "integer";
  }
  if (t.IsArray()) {
    for (auto it = t.ArrayIter(); it.Next();) {
      if (it.Value().AsString() == std::optional<std::string_view>{"integer"}) {
        return true;
      }
    }
  }
  return false;
}

std::string RenderConstraintTags(pike::json::View schema) {
  if (!schema.IsObject()) {
    return {};
  }
  struct BoundRule {
    std::string_view keyword;
    std::string_view draft4_bool;
    std::string_view draft4_num;
    bool take_max;
  };
  static constexpr std::array<BoundRule, 8> kBoundRules{{
      {"minimum", "exclusiveMinimum", {}, true},
      {"exclusiveMinimum", "exclusiveMinimum", "minimum", true},
      {"minLength", {}, {}, true},
      {"minItems", {}, {}, true},
      {"maximum", "exclusiveMaximum", {}, false},
      {"exclusiveMaximum", "exclusiveMaximum", "maximum", false},
      {"maxLength", {}, {}, false},
      {"maxItems", {}, {}, false},
  }};
  static constexpr std::array<std::string_view, 3> kScalarKeywords{
      "multipleOf", "pattern", "format"};

  const std::vector<pike::json::View> branches =
      CollectConstraintBranches(schema);
  std::vector<std::string> tags;
  if (std::ranges::any_of(branches, HasIntegerType)) {
    tags.emplace_back("@integer");
  }
  for (const BoundRule& rule : kBoundRules) {
    std::optional<double> best;
    for (const pike::json::View b : branches) {
      std::optional<double> val;
      if (!rule.draft4_bool.empty() &&
          b.GetBool(rule.draft4_bool).value_or(false)) {
        val = rule.draft4_num.empty() ? std::nullopt
                                      : b.GetDouble(rule.draft4_num);
      } else {
        val = b.GetDouble(rule.keyword);
      }
      if (val.has_value()) {
        best = !best.has_value() ? val
                                 : (rule.take_max ? std::max(*best, *val)
                                                  : std::min(*best, *val));
      }
    }
    if (best.has_value()) {
      if (const std::string num = FormatNumberCompact(*best); !num.empty()) {
        tags.push_back("@" + std::string{rule.keyword} + " " + num);
      }
    }
  }
  for (const std::string_view kw : kScalarKeywords) {
    std::unordered_set<std::string> seen;
    for (const pike::json::View b : branches) {
      const pike::json::View v = b.Find(kw);
      if (!v) {
        continue;
      }
      std::string formatted;
      if (const auto s = v.AsString()) {
        formatted.assign(*s);
      } else if (const auto d = v.AsDouble()) {
        formatted = FormatNumberCompact(*d);
      }
      if (!formatted.empty() && seen.insert(formatted).second) {
        tags.push_back("@" + std::string{kw} + " " + formatted);
      }
    }
  }
  if (std::ranges::any_of(branches, [](pike::json::View b) {
        return b.GetBool("uniqueItems").value_or(false);
      })) {
    tags.emplace_back("@uniqueItems");
  }
  if (const pike::json::View def = schema.Find("default");
      def && !def.IsNull()) {
    tags.push_back("@default " + WriteJsonLiteral(def));
  }
  if (schema.GetBool("deprecated").value_or(false)) {
    tags.emplace_back("@deprecated");
  }

  std::string out;
  for (const std::string& tag : tags) {
    if (tag.size() > kMaxTagChars) {
      continue;
    }
    if (!out.empty()) {
      out.push_back(' ');
    }
    out += SanitizeSingleLineComment(tag);
  }
  return out;
}

std::string RenderSchemaNode(pike::json::View schema, SchemaRenderContext& ctx);

std::string RenderArrayType(pike::json::View obj, SchemaRenderContext& ctx) {
  if (const pike::json::View items = obj.Find("items");
      items && !items.IsArray()) {
    return "Array<" + RenderSchemaNode(items, ctx) + ">";
  }
  pike::json::View tuple = obj.Find("prefixItems");
  if (!tuple.IsArray()) {
    const pike::json::View items = obj.Find("items");
    tuple = items.IsArray() ? items : pike::json::View{};
  }
  if (tuple.IsArray() && tuple.Size() > 0U) {
    std::vector<std::string> elems;
    elems.reserve(tuple.Size());
    for (auto it = tuple.ArrayIter(); it.Next();) {
      elems.push_back(RenderSchemaNode(it.Value(), ctx));
    }
    return "[" + JoinStrings(elems, ", ") + "]";
  }
  return "unknown[]";
}

std::string IndentMultiline(std::string_view text, std::string_view indent) {
  std::string out;
  out.reserve(text.size() + 16U);
  for (const char c : text) {
    out.push_back(c);
    if (c == '\n') {
      out.append(indent);
    }
  }
  return out;
}

std::string RenderObjectType(pike::json::View obj, SchemaRenderContext& ctx) {
  std::unordered_set<std::string_view> required;
  if (const pike::json::View req_node = obj.Find("required");
      req_node.IsArray()) {
    for (auto it = req_node.ArrayIter(); it.Next();) {
      if (const auto s = it.Value().AsString()) {
        required.insert(*s);
      }
    }
  }

  std::vector<std::pair<std::string_view, pike::json::View>> props;
  if (const pike::json::View props_node = obj.Find("properties");
      props_node.IsObject()) {
    props.reserve(props_node.Size());
    for (auto it = props_node.ObjectIter(); it.Next();) {
      props.emplace_back(it.Key(), it.Value());
    }
    std::ranges::sort(
        props, [](const auto& a, const auto& b) { return a.first < b.first; });
  }

  std::vector<std::string> members;
  members.reserve(props.size() + 1U);
  std::vector<std::vector<std::string>> comments;
  comments.reserve(props.size());
  bool any_comment = false;
  for (const auto& [name, prop_schema] : props) {
    members.push_back(PropertyKey(name) +
                      (required.contains(name) ? ": " : "?: ") +
                      RenderSchemaNode(prop_schema, ctx) + ";");
    std::vector<std::string> prop_comments;
    if (ctx.include_descriptions && prop_schema.IsObject()) {
      if (const auto desc = prop_schema.GetString("description")) {
        prop_comments = SplitTrimmedLines(*desc);
      }
    }
    if (ctx.include_tags) {
      if (const std::string tags = RenderConstraintTags(prop_schema);
          !tags.empty()) {
        prop_comments.push_back(tags);
      }
    }
    any_comment = any_comment || !prop_comments.empty();
    comments.push_back(std::move(prop_comments));
  }

  const pike::json::View additional = obj.Find("additionalProperties");
  const std::optional<bool> additional_bool =
      additional ? additional.AsBool() : std::nullopt;
  if (additional && additional_bool != std::optional<bool>{false}) {
    members.push_back("[key: string]: " +
                      ((additional_bool == std::optional<bool>{true})
                           ? std::string{"unknown"}
                           : RenderSchemaNode(additional, ctx)) +
                      ";");
  } else if (!additional && props.empty()) {
    members.push_back("[key: string]: unknown;");
  }

  if (members.empty()) {
    return "{}";
  }
  if (!any_comment) {
    return "{ " + JoinStrings(members, " ") + " }";
  }

  std::string out = "{\n";
  for (std::size_t i = 0U; i < members.size(); ++i) {
    if (i < comments.size()) {
      for (const std::string& line : comments[i]) {
        out.append(kIndent);
        out += "// " + line + "\n";
      }
    }
    out.append(kIndent);
    out += IndentMultiline(members[i], kIndent);
    out.push_back('\n');
  }
  out.push_back('}');
  return out;
}

std::string RenderTypedObject(pike::json::View obj, std::string_view type_name,
                              SchemaRenderContext& ctx) {
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 5>
      kPrimitives{{{"string", "string"},
                   {"number", "number"},
                   {"integer", "number"},
                   {"boolean", "boolean"},
                   {"null", "null"}}};
  for (const auto& [json_t, ts_t] : kPrimitives) {
    if (type_name == json_t) {
      return std::string{ts_t};
    }
  }
  if (type_name == "array") {
    return RenderArrayType(obj, ctx);
  }
  if (type_name == "object") {
    return RenderObjectType(obj, ctx);
  }
  return "unknown";
}

std::string RenderSchemaNode(pike::json::View schema,
                             SchemaRenderContext& ctx) {
  if (ctx.depth >= kMaxSchemaRecursionDepth) {
    return "unknown";
  }
  struct DepthGuard {
    std::size_t& d;
    explicit DepthGuard(std::size_t& v) noexcept : d(v) { ++d; }
    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;
    DepthGuard(DepthGuard&&) = delete;
    DepthGuard& operator=(DepthGuard&&) = delete;
    ~DepthGuard() noexcept { --d; }
  } const depth_guard{ctx.depth};

  if (const std::optional<bool> b = schema.AsBool()) {
    return *b ? "unknown" : "never";
  }
  if (!schema.IsObject()) {
    return "unknown";
  }

  if (const auto ref = schema.GetString("$ref")) {
    if (!ctx.root || ctx.resolving.contains(*ref) ||
        ctx.expansions >= ctx.max_ref_expansions) {
      return "unknown";
    }
    const pike::json::View target = ResolveLocalRef(*ref, ctx.root);
    if (!target) {
      return "unknown";
    }
    ++ctx.expansions;
    ctx.resolving.insert(*ref);
    struct RefGuard {
      std::unordered_set<std::string_view>& s;
      std::string_view k;
      RefGuard(std::unordered_set<std::string_view>& set_ref,
               std::string_view key) noexcept
          : s(set_ref), k(key) {}
      RefGuard(const RefGuard&) = delete;
      RefGuard& operator=(const RefGuard&) = delete;
      RefGuard(RefGuard&&) = delete;
      RefGuard& operator=(RefGuard&&) = delete;
      ~RefGuard() { s.erase(k); }
    } const ref_guard{ctx.resolving, *ref};
    return RenderSchemaNode(target, ctx);
  }

  if (const pike::json::View c = schema.Find("const")) {
    return WriteJsonLiteral(c);
  }
  if (const pike::json::View en = schema.Find("enum"); en.IsArray()) {
    std::vector<std::string> literals;
    literals.reserve(en.Size());
    for (auto it = en.ArrayIter(); it.Next();) {
      literals.push_back(WriteJsonLiteral(it.Value()));
    }
    return UnionTypes(std::move(literals));
  }

  pike::json::View variants = schema.Find("anyOf");
  if (!variants.IsArray()) {
    variants = schema.Find("oneOf");
  }
  if (variants.IsArray()) {
    std::vector<std::string> parts;
    parts.reserve(variants.Size());
    for (auto it = variants.ArrayIter(); it.Next();) {
      parts.push_back(RenderSchemaNode(it.Value(), ctx));
    }
    return UnionTypes(std::move(parts));
  }

  if (const pike::json::View all_of = schema.Find("allOf"); all_of.IsArray()) {
    std::vector<std::string> parts;
    parts.reserve(all_of.Size());
    for (auto it = all_of.ArrayIter(); it.Next();) {
      std::string rendered = RenderSchemaNode(it.Value(), ctx);
      if (rendered == "unknown") {
        continue;
      }
      if (rendered.find(" | ") != std::string::npos) {
        rendered = "(" + rendered + ")";
      }
      parts.push_back(std::move(rendered));
    }
    return parts.empty() ? std::string{"unknown"} : JoinStrings(parts, " & ");
  }

  if (const pike::json::View type_node = schema.Find("type")) {
    if (type_node.IsArray()) {
      std::vector<std::string> parts;
      parts.reserve(type_node.Size());
      for (auto it = type_node.ArrayIter(); it.Next();) {
        const auto s = it.Value().AsString();
        parts.push_back(s ? RenderTypedObject(schema, *s, ctx)
                          : std::string{"unknown"});
      }
      return UnionTypes(std::move(parts));
    }
    if (const auto s = type_node.AsString()) {
      return RenderTypedObject(schema, *s, ctx);
    }
    return "unknown";
  }

  if (schema.Contains("properties") ||
      schema.Contains("additionalProperties") || schema.Contains("required")) {
    return RenderObjectType(schema, ctx);
  }
  if (schema.Contains("items") || schema.Contains("prefixItems")) {
    return RenderArrayType(schema, ctx);
  }
  return "unknown";
}

std::string RenderJsonSchemaAsTypeScript(
    std::string_view schema_json,
    std::size_t max_chars = kDefaultInputSchemaMaxChars, bool compact = false) {
  if (pike::TrimAscii(schema_json).empty()) {
    return "unknown";
  }
  const auto doc = pike::json::ParseDoc(schema_json);
  if (!doc.has_value()) {
    return "unknown";
  }
  if (compact) {
    SchemaRenderContext ctx{.root = doc->Root(),
                            .include_tags = false,
                            .include_descriptions = false};
    std::string rendered = RenderSchemaNode(doc->Root(), ctx);
    if (max_chars == 0U || rendered.size() <= max_chars) {
      return rendered;
    }
    return "unknown";
  }
  static constexpr std::array<std::pair<bool, bool>, 3> kPasses{
      {{true, true}, {false, true}, {false, false}}};
  for (const auto& [tags, descs] : kPasses) {
    SchemaRenderContext ctx{.root = doc->Root(),
                            .include_tags = tags,
                            .include_descriptions = descs};
    std::string rendered = RenderSchemaNode(doc->Root(), ctx);
    if (max_chars == 0U || rendered.size() <= max_chars) {
      return rendered;
    }
  }
  return "unknown";
}

std::string RenderToolSignature(const ToolMetadataView& tool,
                                std::size_t input_max_chars,
                                bool compact = false) {
  const std::string ident =
      codemode::NormalizeCodemodeIdentifier(tool.raw_name);
  const std::string input =
      pike::TrimAscii(tool.input_schema_json).empty()
          ? std::string{"unknown"}
          : RenderJsonSchemaAsTypeScript(tool.input_schema_json,
                                         input_max_chars, compact);
  std::string ret = "string";
  if (tool.return_type_override.has_value() &&
      !tool.return_type_override->empty()) {
    ret.assign(*tool.return_type_override);
  } else if (tool.output_schema_json.has_value() &&
             !pike::TrimAscii(*tool.output_schema_json).empty()) {
    ret = RenderJsonSchemaAsTypeScript(*tool.output_schema_json,
                                       input_max_chars, compact);
  }
  return ident + "(args: " + input + "): Promise<" + ret + ">;";
}

std::string RenderMemberBlock(const ToolMetadataView& tool,
                              std::size_t input_max_chars) {
  std::string out = FormatDocComment(tool.description, kIndent);
  const std::string js_name =
      codemode::NormalizeCodemodeIdentifier(tool.raw_name);
  if (!tool.raw_name.empty() && tool.raw_name != js_name) {
    out.append(kIndent);
    out += "// raw name: tools[\"" + SanitizeSingleLineComment(tool.raw_name) +
           "\"]\n";
  }
  out.append(kIndent);
  out += IndentMultiline(RenderToolSignature(tool, input_max_chars), kIndent);
  out.push_back('\n');
  return out;
}

// ---- Pipeline <-> Codemode bridging helpers --------------------------------

std::string_view ResolveDynamicToolNamespace(const DynamicTool& dyn) noexcept {
  if (dyn.tool_namespace.has_value() && !dyn.tool_namespace->name.empty()) {
    return dyn.tool_namespace->name;
  }
  const std::string_view name = dyn.schema.name;
  if (name.starts_with("mcp__")) {
    const std::string_view rest = name.substr(5U);
    if (const std::size_t sep = rest.find("__");
        sep != std::string_view::npos && sep > 0U) {
      return rest.substr(0U, sep);
    }
  }
  return detail::IsMcpToolName(name) ? std::string_view{"mcp"}
                                     : std::string_view{"dynamic"};
}

bool ToolMatchesNamespace(const ToolMetadataView& tool,
                          std::string_view filter) noexcept {
  return pike::EqualsIgnoreCaseAscii(tool.namespace_name, filter) ||
         std::ranges::any_of(tool.namespace_aliases, [&](std::string_view a) {
           return pike::EqualsIgnoreCaseAscii(a, filter);
         });
}

template <typename ImplT>
std::optional<ToolMetadataView> ResolveToolView(const ImplT& impl,
                                                std::string_view raw_name) {
  if (raw_name == "read_many") {
    return ToolMetadataView{
        .raw_name = "read_many",
        .namespace_name = "builtin",
        .description = kReadManyDescription,
        .input_schema_json = kReadManySchema,
        .return_type_override = kReadManyReturnType,
        .exposure = ToolExposure::kDirect,
        .read_only = true,
        .is_builtin = true,
    };
  }
  if (raw_name == "edit_many") {
    return ToolMetadataView{
        .raw_name = "edit_many",
        .namespace_name = "builtin",
        .description = kEditManyDescription,
        .input_schema_json = kEditManySchema,
        .return_type_override = kEditManyReturnType,
        .exposure = ToolExposure::kDirect,
        .read_only = false,
        .is_builtin = true,
    };
  }
  if (const detail::ToolSpec* spec = impl.FindBuiltin(raw_name)) {
    const bool is_bash = spec->kind == detail::ToolKind::kBash;
    const bool is_read = spec->kind == detail::ToolKind::kRead;
    const bool is_find = spec->kind == detail::ToolKind::kFind;
    const bool is_grep = spec->kind == detail::ToolKind::kGrep;
    std::string_view desc = spec->description;
    std::string_view schema = impl.ParametersSchemaFor(*spec);
    std::optional<std::string_view> ret{"string"};
    if (is_bash) {
      schema = detail::BashParametersSchema(false);
      ret = kNestedBashReturnType;
    } else if (is_read) {
      desc = kNestedReadDescription;
      schema = detail::NestedReadParametersSchema();
      ret = kNestedReadReturnType;
    } else if (is_find) {
      desc = kNestedFindDescription;
      schema = detail::NestedFindParametersSchema();
      ret = kNestedFindReturnType;
    } else if (is_grep) {
      desc = kNestedGrepDescription;
      schema = detail::NestedGrepParametersSchema();
      ret = kNestedGrepReturnType;
    }
    return ToolMetadataView{
        .raw_name = spec->name,
        .namespace_name = "builtin",
        .description = desc,
        .input_schema_json = schema,
        .return_type_override = ret,
        .exposure = spec->exposure,
        .read_only = spec->read_only,
        .is_builtin = true,
    };
  }
  if (const DynamicTool* dyn = impl.FindDynamic(raw_name)) {
    ToolMetadataView view{
        .raw_name = dyn->schema.name,
        .namespace_name = ResolveDynamicToolNamespace(*dyn),
        .description = dyn->schema.description,
        .input_schema_json = dyn->schema.parameters_json,
        .output_schema_json =
            dyn->output_schema_json.has_value()
                ? std::optional<std::string_view>{*dyn->output_schema_json}
                : std::nullopt,
        .exposure = dyn->exposure,
        .read_only = dyn->read_only,
        .is_builtin = false,
    };
    if (dyn->tool_namespace.has_value()) {
      view.namespace_description = dyn->tool_namespace->description;
      view.namespace_instructions = dyn->tool_namespace->instructions;
      view.namespace_aliases = dyn->tool_namespace->aliases;
    }
    return view;
  }
  return std::nullopt;
}

template <typename ImplT>
pike::Status CheckNestedVisibility(const ImplT& impl, std::string_view name) {
  auto fail = [&](std::string_view msg) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "tool '" + std::string{name} + "' " + std::string{msg});
  };
  if (impl.selection.no_tools) {
    return fail("is disabled by tool selection");
  }
  if (impl.IsExcludedBySelection(name)) {
    return fail("is excluded by tool selection");
  }
  if (name == "read_many") {
    return CheckNestedVisibility(impl, "read");
  }
  if (name == "edit_many") {
    return CheckNestedVisibility(impl, "edit");
  }
  const auto view = ResolveToolView(impl, name);
  if (!view.has_value()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "unknown tool '" + std::string{name} + "'");
  }
  if (view->exposure == ToolExposure::kModelOnly) {
    return fail("is model-only and cannot be called from codemode");
  }
  if (view->exposure == ToolExposure::kHidden) {
    return fail("is hidden");
  }
  if (view->is_builtin && impl.selection.no_builtin_tools &&
      detail::IsCoreBuiltinToolName(
          view->raw_name, impl.config.bash.background_tasks_enabled)) {
    return fail("is disabled by tool selection");
  }
  if (impl.IsExcludedByCliTools(view->raw_name,
                                !view->is_builtin && view->IsDeferred())) {
    return fail("is excluded by tool selection");
  }
  if (view->exposure == ToolExposure::kDirect &&
      !impl.IsActiveTool(view->raw_name)) {
    return fail("is not active");
  }
  return pike::Ok();
}

template <typename ImplT>
std::vector<ToolMetadataView> CollectCallableToolViews(const ImplT& impl) {
  std::vector<ToolMetadataView> views;
  std::unordered_set<std::string_view> seen;
  auto try_add = [&](std::string_view name) {
    if (seen.contains(name) || !CheckNestedVisibility(impl, name).has_value()) {
      return;
    }
    if (const auto view = ResolveToolView(impl, name); view.has_value()) {
      seen.insert(view->raw_name);
      views.push_back(*view);
    }
  };
  for (const std::string& name : impl.active_tools) {
    try_add(name);
  }
  try_add("read_many");
  try_add("edit_many");
  for (const std::unique_ptr<DynamicTool>& dyn : impl.dynamic_tools) {
    if (dyn->exposure == ToolExposure::kDeferred) {
      try_add(dyn->schema.name);
    }
  }
  return views;
}

codemode::HostReply HandleDiscoverSearchTools(
    std::span<const ToolMetadataView> callable,
    const codemode::WorkerDiscoverWire& req) {
  constexpr std::size_t kMaxSearchLimit = 50U;
  const std::size_t limit =
      req.limit.has_value()
          ? std::min<std::size_t>(static_cast<std::size_t>(*req.limit),
                                  kMaxSearchLimit)
          : detail::kDefaultToolSearchLimit;
  if (limit == 0U || !pike::HasNonWhitespace(req.query)) {
    return {.ok = true, .is_json = true, .value = "[]"};
  }
  const std::string_view ns_filter =
      req.namespace_filter.has_value() ? pike::TrimAscii(*req.namespace_filter)
                                       : std::string_view{};
  std::vector<detail::ToolSearchDocument> docs;
  std::unordered_map<std::string_view, const ToolMetadataView*> by_name;
  docs.reserve(callable.size());
  by_name.reserve(callable.size());
  for (const ToolMetadataView& v : callable) {
    if (!ns_filter.empty() && !ToolMatchesNamespace(v, ns_filter)) continue;
    docs.push_back(detail::CreateToolSearchDocument(
        v.raw_name, v.description, v.input_schema_json, v.namespace_name,
        v.namespace_description, v.namespace_instructions));
    by_name.emplace(v.raw_name, &v);
  }
  std::vector<SearchToolHitWire> hits;
  for (const detail::ToolSearchMatch& m :
       detail::RankToolSearch(req.query, docs, limit)) {
    if (const auto it = by_name.find(m.name); it != by_name.end()) {
      const ToolMetadataView& v = *it->second;
      hits.push_back(SearchToolHitWire{
          .name = std::string{v.raw_name},
          .js_name = codemode::NormalizeCodemodeIdentifier(v.raw_name),
          .namespace_name = std::string{v.namespace_name},
          .description = detail::FirstLine(v.description),
          .exposure = v.IsDeferred() ? "deferred" : "direct",
          .read_only = v.read_only,
          .score = m.score,
      });
    }
  }
  std::string json = pike::json::ToJsonString(hits);
  return json.empty()
             ? codemode::HostReply{.ok = false,
                                   .value =
                                       "failed to serialize searchTools "
                                       "results"}
             : codemode::HostReply{
                   .ok = true, .is_json = true, .value = std::move(json)};
}

codemode::HostReply HandleDiscoverDescribeTool(
    std::span<const ToolMetadataView> callable, const std::string& raw_name) {
  const std::string_view requested = pike::TrimAscii(raw_name);
  const ToolMetadataView* matched = nullptr;
  for (const ToolMetadataView& v : callable) {
    if (v.raw_name == requested) {
      matched = &v;
      break;
    }
    if (matched == nullptr &&
        codemode::NormalizeCodemodeIdentifier(v.raw_name) == requested) {
      matched = &v;
    }
  }
  if (matched == nullptr) {
    return {.ok = false,
            .value = "Tool '" + raw_name + "' is not available in codemode"};
  }
  std::string out;
  if (!matched->namespace_name.empty()) {
    out += "// namespace: " + std::string{matched->namespace_name} + " (" +
           (matched->IsDeferred() ? "deferred" : "direct") +
           (matched->read_only ? ", read_only" : "") + ")\n";
  }
  out += "declare const tools: {\n" +
         RenderMemberBlock(*matched, kDefaultInputSchemaMaxChars) + "};";
  return {.ok = true, .is_json = false, .value = std::move(out)};
}

codemode::HostReply HandleDiscoverDescribeNamespace(
    std::span<const ToolMetadataView> callable, const std::string& raw_name) {
  const std::string_view requested = pike::TrimAscii(raw_name);
  std::vector<ToolMetadataView> matched_tools;
  std::string_view ns_name, ns_desc, ns_inst;
  std::vector<std::string_view> available;
  std::unordered_set<std::string_view> seen_ns;
  for (const ToolMetadataView& v : callable) {
    if (!v.namespace_name.empty() && seen_ns.insert(v.namespace_name).second) {
      available.push_back(v.namespace_name);
    }
    if (!ToolMatchesNamespace(v, requested)) continue;
    if (ns_name.empty()) {
      ns_name = v.namespace_name;
      ns_desc = v.is_builtin ? std::string_view{"Built-in Pike workspace tools"}
                             : v.namespace_description;
      ns_inst = v.namespace_instructions;
    }
    matched_tools.push_back(v);
  }
  if (matched_tools.empty()) {
    std::string msg = "Unknown or empty namespace '" + raw_name + "'.";
    if (!available.empty()) {
      msg += " Available namespaces: " + JoinStrings(available, ", ");
    }
    return {.ok = false, .value = std::move(msg)};
  }
  std::string out = "// namespace: " + std::string{ns_name} + " (" +
                    std::to_string(matched_tools.size()) +
                    (matched_tools.size() == 1U ? " tool)\n" : " tools)\n");
  for (const std::string& line : SplitTrimmedLines(ns_desc)) {
    out += "// " + line + "\n";
  }
  if (const auto inst_lines = SplitTrimmedLines(ns_inst); !inst_lines.empty()) {
    out += "// instructions:\n";
    for (const std::string& line : inst_lines) out += "//   " + line + "\n";
  }
  out += "declare const tools: {\n";
  std::size_t omitted = 0U;
  const std::size_t per_tool_budget = std::min<std::size_t>(
      kDefaultInputSchemaMaxChars, kDefaultNamespaceDocsMaxChars / 2U);
  for (std::size_t i = 0U; i < matched_tools.size(); ++i) {
    std::string block = RenderMemberBlock(matched_tools[i], per_tool_budget);
    if (i > 0U &&
        out.size() + block.size() + 96U > kDefaultNamespaceDocsMaxChars) {
      omitted = matched_tools.size() - i;
      break;
    }
    out += block;
  }
  if (omitted > 0U) {
    out.append(kIndent);
    out += "// ... " + std::to_string(omitted) +
           " more tool(s) omitted; use describeTool(name) to inspect.\n";
  }
  out += "};";
  return {.ok = true, .is_json = false, .value = std::move(out)};
}

template <typename ImplT>
codemode::HostReply HandleDiscover(const ImplT& impl,
                                   const codemode::WorkerDiscoverWire& req) {
  if (req.action == "search_tools") {
    return HandleDiscoverSearchTools(CollectCallableToolViews(impl), req);
  }
  if (req.action == "describe_tool") {
    return HandleDiscoverDescribeTool(CollectCallableToolViews(impl), req.name);
  }
  if (req.action == "describe_namespace") {
    return HandleDiscoverDescribeNamespace(CollectCallableToolViews(impl),
                                           req.name);
  }
  return {.ok = false,
          .value = "unsupported discovery action '" + req.action + "'"};
}

codemode::HostReply MapBashOutcomeForScript(
    pike::Result<bash_kernel::BashOutcome> res) {
  if (!res.has_value()) {
    return {.ok = false, .value = res.error().message};
  }
  const bash_kernel::BashOutcome& outcome = *res;
  auto serialize_resolved = [&](int exit_code, std::string_view stop_name) {
    const NestedBashResultWire wire{
        .output = outcome.output.body,
        .exit_code = exit_code,
        .execution_stop = std::string{stop_name},
        .truncated = outcome.output.truncated,
        .spill_path = (outcome.output.spill_path.has_value() &&
                       !outcome.output.spill_path->empty())
                          ? outcome.output.spill_path
                          : std::nullopt,
        .wall_time_ms = outcome.wall_time_ms,
    };
    std::string json = pike::json::ToJsonString(wire);
    return json.empty()
               ? codemode::HostReply{.ok = false,
                                     .value =
                                         "bash: failed to serialize script "
                                         "result"}
               : codemode::HostReply{
                     .ok = true, .is_json = true, .value = std::move(json)};
  };

  return std::visit(
      [&](const auto& s) -> codemode::HostReply {
        using T = std::decay_t<decltype(s)>;
        if constexpr (std::same_as<T, bash_kernel::Exited>) {
          return serialize_resolved(s.exit_code, "exited");
        } else if constexpr (std::same_as<T, bash_kernel::OrphanedPipe>) {
          return serialize_resolved(s.shell_exit_code, "orphaned_pipe");
        } else if constexpr (std::same_as<T, bash_kernel::TimedOut>) {
          const std::uint64_t ms =
              s.timeout_ms > 0U ? s.timeout_ms
                                : outcome.foreground_timeout_ms.value_or(0U);
          std::string msg = "Command timed out after " +
                            bash_kernel::FormatDurationSeconds(ms);
          if (!outcome.output.body.empty()) {
            msg += "\n" + outcome.output.body;
          }
          return {.ok = false, .value = std::move(msg)};
        } else if constexpr (std::same_as<T, bash_kernel::Aborted>) {
          return {.ok = false, .value = "Command aborted"};
        } else if constexpr (std::same_as<T, bash_kernel::SpawnFailed>) {
          return {.ok = false,
                  .value = s.detail.empty()
                               ? std::string{"bash: failed to spawn subprocess"}
                               : s.detail};
        } else if constexpr (std::same_as<T, bash_kernel::Signaled>) {
          const std::string sig_name = !s.signal_name.empty()
                                           ? s.signal_name
                                           : bash_kernel::SignalName(s.signal);
          return {.ok = false,
                  .value = "Command terminated by signal " + sig_name + " (" +
                           std::to_string(128 + s.signal) + ")"};
        } else if constexpr (std::same_as<T, bash_kernel::Detached>) {
          return {.ok = false,
                  .value = "nested bash cannot detach into background jobs"};
        } else {
          static_assert(false, "unhandled ExecutionStop alternative");
        }
      },
      outcome.stop);
}

pike::Result<detail::ReadManyArgs> ParseReadManyArgs(
    std::string_view arguments) {
  PIKE_ASSIGN_OR_RETURN(auto doc, pike::json::ParseDoc(arguments));
  const pike::json::View root = doc.Root();
  if (!root.IsObject()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "read_many: arguments must be a JSON object");
  }
  detail::ReadManyArgs out{};
  for (auto it = root.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const pike::json::View val = it.Value();
    if (key == "paths") {
      if (!val.IsArray()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "read_many: paths must be an array of strings");
      }
      for (auto ait = val.ArrayIter(); ait.Next();) {
        const auto s = ait.Value().AsString();
        if (!s.has_value() || !pike::HasNonWhitespace(*s)) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "read_many: each path must be a non-empty string");
        }
        out.paths.emplace_back(*s);
      }
    } else if (key == "limit") {
      const auto n = val.AsUint64();
      if (!n.has_value()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "read_many: limit must be a non-negative integer");
      }
      out.limit = n;
    } else {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "read_many: unknown argument '" + std::string{key} + "'");
    }
  }
  if (out.paths.empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "read_many: paths must not be empty");
  }
  return out;
}

pike::Result<detail::EditManyFileEntry> ParseEditManyFileEntry(
    pike::json::View fv) {
  if (!fv.IsObject()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "edit_many: each file entry must be an object");
  }
  detail::EditManyFileEntry fe{};
  for (auto fkit = fv.ObjectIter(); fkit.Next();) {
    const std::string_view fkey = fkit.Key();
    const pike::json::View fval = fkit.Value();
    if (fkey == "path") {
      const auto p = fval.AsString();
      if (!p.has_value() || p->empty()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "edit_many: file path must be a non-empty string");
      }
      fe.path = std::string{*p};
    } else if (fkey == "edits") {
      if (!fval.IsArray()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "edit_many: edits must be an array");
      }
      for (auto eit = fval.ArrayIter(); eit.Next();) {
        const pike::json::View ev = eit.Value();
        if (!ev.IsObject()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "edit_many: each edit must be an object");
        }
        const auto ot = ev.GetString("old_text");
        const auto nt = ev.GetString("new_text");
        if (!ot.has_value() || ot->empty() || !nt.has_value()) {
          return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                            "edit_many: each edit requires non-empty old_text "
                            "and new_text strings");
        }
        fe.edits.push_back(detail::EditPair{
            .old_text = std::string{*ot},
            .new_text = std::string{*nt},
        });
      }
    } else {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "edit_many: unknown file field '" + std::string{fkey} + "'");
    }
  }
  if (fe.path.empty() || fe.edits.empty()) {
    return pike::Fail(
        pike::ErrorCode::kToolValidationFailed,
        "edit_many: each file entry requires path and non-empty edits");
  }
  return fe;
}

pike::Result<detail::EditManyArgs> ParseEditManyArgs(
    std::string_view arguments) {
  PIKE_ASSIGN_OR_RETURN(auto doc, pike::json::ParseDoc(arguments));
  const pike::json::View root = doc.Root();
  if (!root.IsObject()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "edit_many: arguments must be a JSON object");
  }
  detail::EditManyArgs out{};
  for (auto it = root.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const pike::json::View val = it.Value();
    if (key == "atomic") {
      const auto b = val.AsBool();
      if (!b.has_value()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "edit_many: atomic must be a boolean");
      }
      out.atomic = *b;
    } else if (key == "files") {
      if (!val.IsArray()) {
        return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                          "edit_many: files must be an array");
      }
      for (auto fit = val.ArrayIter(); fit.Next();) {
        PIKE_ASSIGN_OR_RETURN(auto fe, ParseEditManyFileEntry(fit.Value()));
        out.files.push_back(std::move(fe));
      }
    } else {
      return pike::Fail(
          pike::ErrorCode::kToolValidationFailed,
          "edit_many: unknown argument '" + std::string{key} + "'");
    }
  }
  if (out.files.empty()) {
    return pike::Fail(pike::ErrorCode::kToolValidationFailed,
                      "edit_many: files must not be empty");
  }
  return out;
}

codemode::WorkspaceEnvWire BuildWorkspaceEnv(
    const std::string& workspace_root) {
  codemode::WorkspaceEnvWire env{};
  env.cwd = workspace_root;
  if (workspace_root.empty()) {
    return env;
  }
  std::string cur = workspace_root;
  for (int depth = 0; depth < 32 && !cur.empty(); ++depth) {
    struct stat st{};
    const std::string git_path = cur == "/" ? "/.git" : (cur + "/.git");
    if (::stat(git_path.c_str(), &st) == 0) {
      env.is_git_repo = true;
      break;
    }
    if (cur == "/") break;
    const std::size_t slash = cur.rfind('/');
    if (slash == std::string::npos) break;
    cur = slash == 0U ? std::string{"/"} : cur.substr(0, slash);
  }
  DIR* dir = ::opendir(workspace_root.c_str());
  if (dir != nullptr) {
    constexpr std::size_t kMaxTopEntries = 40U;
    std::vector<std::string> entries;
    while (struct dirent* ent = ::readdir(dir)) {
      const std::string_view name{ent->d_name};
      if (name == "." || name == "..") continue;
      bool is_dir = (ent->d_type == DT_DIR);
      if (ent->d_type == DT_UNKNOWN) {
        struct stat st{};
        const std::string full =
            workspace_root == "/" ? ("/" + std::string{name})
                                  : (workspace_root + "/" + std::string{name});
        if (::stat(full.c_str(), &st) == 0) {
          is_dir = S_ISDIR(st.st_mode);
        }
      }
      entries.push_back(is_dir ? (std::string{name} + "/") : std::string{name});
    }
    ::closedir(dir);
    std::sort(entries.begin(), entries.end());
    if (entries.size() > kMaxTopEntries) {
      entries.resize(kMaxTopEntries);
    }
    env.top_entries = std::move(entries);
  }
  return env;
}

template <typename WorkFn>
pike::Task<ToolOutcome> RunOffloadOrSync(pike::OffloadPool* pool,
                                         ToolCallRequest req, WorkFn work,
                                         pike::CancelToken token) {
  if (pool != nullptr) {
    auto off = co_await pool->Run(std::move(work), token);
    co_return off.has_value()
        ? std::move(*off)
        : detail::FailOutcome(req, std::move(off.error()));
  }
  auto sync = work();
  co_return sync.has_value()
      ? std::move(*sync)
      : detail::FailOutcome(req, std::move(sync.error()));
}

pike::Task<codemode::HostReply> ExecuteBatchFileToolCoroutine(
    ToolCallRequest req, std::string ws_root, std::size_t max_read,
    pike::OffloadPool* pool, pike::CancelToken token) {
  ToolOutcome outcome{};
  if (req.name == "read_many") {
    auto parsed = ParseReadManyArgs(req.arguments);
    if (!parsed.has_value()) {
      co_return codemode::HostReply{.ok = false,
                                    .value = parsed.error().message};
    }
    outcome = co_await RunOffloadOrSync(
        pool, req,
        [req, args = std::move(*parsed), ws_root = std::move(ws_root),
         stop = token]() -> pike::Result<ToolOutcome> {
          return detail::ExecuteReadMany(req, args, ws_root, stop);
        },
        token);
  } else {
    auto parsed = ParseEditManyArgs(req.arguments);
    if (!parsed.has_value()) {
      co_return codemode::HostReply{.ok = false,
                                    .value = parsed.error().message};
    }
    outcome = co_await RunOffloadOrSync(
        pool, req,
        [req, args = std::move(*parsed), ws_root = std::move(ws_root),
         max_read]() -> pike::Result<ToolOutcome> {
          return detail::ExecuteEditMany(req, args, ws_root, max_read);
        },
        token);
  }
  if (outcome.success) {
    co_return codemode::HostReply{
        .ok = true, .is_json = true, .value = std::move(outcome.content)};
  }
  co_return codemode::HostReply{
      .ok = false,
      .value = !outcome.error.message.empty()
                   ? std::move(outcome.error.message)
                   : ("tool '" + req.name + "' failed")};
}

template <typename ImplT>
pike::Task<codemode::HostReply> ExecuteNestedCallCoroutine(
    pike::WeakHandle<ImplT> owner, ToolCallRequest req, BashSessionEnv bash_env,
    pike::CancelToken token) {
  auto err_reply = [](std::string msg) {
    return codemode::HostReply{.ok = false, .value = std::move(msg)};
  };
  ImplT* impl = owner.Get();
  if (impl == nullptr || token.IsCancelled()) {
    co_return err_reply("Operation aborted");
  }
  if (impl->config_error.has_value()) {
    co_return err_reply(impl->config_error->message);
  }
  if (const pike::Status vis = CheckNestedVisibility(*impl, req.name);
      !vis.has_value()) {
    co_return err_reply(vis.error().message);
  }

  if (req.name == "read_many" || req.name == "edit_many") {
    co_return co_await ExecuteBatchFileToolCoroutine(
        std::move(req), impl->config.workspace_root,
        impl->config.max_read_bytes, impl->config.offload_pool,
        std::move(token));
  }

  detail::ValidatedCall validated{};
  bool has_output_schema = false;
  if (const detail::ToolSpec* spec = impl->FindBuiltin(req.name)) {
    auto checked =
        detail::ValidateBuiltinArguments(spec->kind, req,
                                         {.background_tasks_enabled = false,
                                          .allow_structured_read = true,
                                          .allow_structured_search = true});
    if (!checked.has_value()) {
      co_return err_reply(checked.error().message);
    }
    validated = {.request = req, .spec = spec, .args = std::move(*checked)};
  } else if (const DynamicTool* dyn = impl->FindDynamic(req.name)) {
    if (const pike::Status arg_ok =
            detail::ValidateDynamicArgumentsJson(req.name, req.arguments);
        !arg_ok.has_value()) {
      co_return err_reply(arg_ok.error().message);
    }
    has_output_schema = dyn->output_schema_json.has_value() &&
                        !pike::TrimAscii(*dyn->output_schema_json).empty();
    validated = {
        .request = req,
        .spec = nullptr,
        .dynamic = dyn,
        .args = detail::ReadArgs{},
    };
  } else {
    co_return err_reply("unknown tool '" + req.name + "'");
  }

  if (const pike::Status resolved = impl->ResolveCallTargets(validated);
      !resolved.has_value()) {
    co_return err_reply(resolved.error().message);
  }

  if (validated.spec != nullptr &&
      validated.spec->kind == detail::ToolKind::kBash) {
    const detail::BashArgs bash_args =
        std::get<detail::BashArgs>(validated.args);
    const bash_kernel::BashBudget nested_budget{
        .max_lines = codemode::kNestedBashMaxOutputBytes,
        .max_chars = codemode::kNestedBashMaxOutputBytes,
        .max_est_tokens = codemode::kNestedBashMaxOutputBytes,
        .per_line_cap = codemode::kNestedBashMaxOutputBytes,
    };
    auto bash_res =
        co_await pike::AwaitAsyncOp<pike::Result<bash_kernel::BashOutcome>>(
            [owner, req, bash_args, bash_env, nested_budget](
                detail::BashExecutor::RawBashCallback done) -> pike::AsyncOp {
              ImplT* cur = owner.Get();
              if (cur == nullptr) {
                if (done) {
                  done(bash_kernel::BashOutcome{
                      .stop = bash_kernel::Aborted{.still_stopping = false}});
                }
                return {};
              }
              return cur->bash_executor.StartBashForScript(
                  req, bash_args, bash_env, nested_budget, std::move(done));
            },
            []() -> pike::Result<bash_kernel::BashOutcome> {
              return bash_kernel::BashOutcome{
                  .stop = bash_kernel::Aborted{.still_stopping = false}};
            },
            std::move(token), pike::AsyncCancelMode::kGracefulSettle);
    co_return MapBashOutcomeForScript(std::move(bash_res));
  }

  const bool structured_read =
      validated.spec != nullptr &&
      validated.spec->kind == detail::ToolKind::kRead &&
      std::get<detail::ReadArgs>(validated.args).structured;
  const bool structured_search =
      validated.spec != nullptr &&
      ((validated.spec->kind == detail::ToolKind::kFind &&
        std::get<detail::FindParams>(validated.args).structured) ||
       (validated.spec->kind == detail::ToolKind::kGrep &&
        std::get<detail::GrepParams>(validated.args).structured));
  ToolOutcome outcome = co_await ImplT::RunToolBody(
      owner, validated, bash_env,
      {.supports_image_input = false, .structured_content = structured_read},
      std::move(token));

  if ((structured_read || structured_search) && outcome.success) {
    co_return codemode::HostReply{
        .ok = true, .is_json = true, .value = std::move(outcome.content)};
  }
  if (validated.spec == nullptr && has_output_schema) {
    if (std::optional<std::string> structured =
            std::move(outcome.structured_json);
        structured.has_value() && !pike::TrimAscii(*structured).empty()) {
      co_return codemode::HostReply{
          .ok = true, .is_json = true, .value = std::move(*structured)};
    }
  }
  if (outcome.success) {
    co_return codemode::HostReply{.ok = true,
                                  .value = std::move(outcome.content)};
  }
  if (outcome.error_presentation == ToolErrorPresentation::kToolRenderedBody &&
      !outcome.content.empty()) {
    co_return err_reply(std::move(outcome.content));
  }
  if (!outcome.error.message.empty()) {
    co_return err_reply(std::move(outcome.error.message));
  }
  co_return err_reply(!outcome.content.empty()
                          ? std::move(outcome.content)
                          : ("tool '" + outcome.name + "' failed"));
}

std::optional<std::string> DescribeOutputObjectFields(pike::json::View schema,
                                                      pike::json::View root,
                                                      std::size_t depth) {
  auto follow_ref = [&](pike::json::View cur) -> pike::json::View {
    std::unordered_set<std::string_view> seen;
    for (std::size_t hops = 0U; hops < kMaxHintRefHops && cur.IsObject();
         ++hops) {
      const auto ref = cur.GetString("$ref");
      if (!ref || !seen.insert(*ref).second) break;
      const pike::json::View target = ResolveLocalRef(*ref, root);
      if (!target) break;
      cur = target;
    }
    return cur;
  };
  const pike::json::View resolved = follow_ref(schema);
  if (!resolved.IsObject()) return std::nullopt;
  const auto type_str = resolved.GetString("type");
  const pike::json::View props = resolved.Find("properties");
  if ((type_str && *type_str != "object") || !props.IsObject()) {
    return std::nullopt;
  }
  std::unordered_set<std::string_view> required;
  if (const pike::json::View req = resolved.Find("required"); req.IsArray()) {
    for (auto it = req.ArrayIter(); it.Next();) {
      if (const auto s = it.Value().AsString()) required.insert(*s);
    }
  }
  std::vector<std::string> fields;
  for (auto it = props.ObjectIter(); it.Next();) {
    const std::string_view key = it.Key();
    const pike::json::View fval = follow_ref(it.Value());
    std::string entry{key};
    if (!required.contains(key)) entry.push_back('?');
    if (const pike::json::View c = fval.Find("const"); c) {
      entry += ": " + WriteJsonLiteral(c);
    } else if (depth > 0U) {
      if (auto nested = DescribeOutputObjectFields(fval, root, depth - 1U)) {
        entry += ": " + *nested;
      }
    }
    fields.push_back(std::move(entry));
  }
  return fields.empty() ? std::string{"{}"}
                        : ("{ " + JoinStrings(fields, ", ") + " }");
}

std::optional<std::string> DescribeOutputUnionFields(pike::json::View schema,
                                                     pike::json::View root) {
  if (!schema.IsObject()) return std::nullopt;
  pike::json::View variants = schema.Find("anyOf");
  if (!variants.IsArray()) variants = schema.Find("oneOf");
  if (!variants.IsArray() || variants.Size() == 0U) return std::nullopt;
  std::vector<std::string> parts;
  for (auto it = variants.ArrayIter(); it.Next();) {
    auto fields = DescribeOutputObjectFields(it.Value(), root, 0U);
    if (!fields) return std::nullopt;
    parts.push_back(std::move(*fields));
  }
  return JoinStrings(parts, " | ");
}

std::string FormatCodemodeReturnHint(const ToolMetadataView& tool) {
  if (tool.is_builtin) {
    if (tool.raw_name == "read") {
      return "a string (default) or `{ path, kind, lines?, entries?, "
             "total_lines?, total_entries?, next_offset?, truncated }` with "
             "`structured: true`";
    }
    if (tool.raw_name == "bash") {
      return "`{ output, exit_code, execution_stop, truncated, spill_path?, "
             "wall_time_ms }`";
    }
    if (tool.raw_name == "find") {
      return "a string (default) or `{ root, files: [{ path, rel_path, "
             "is_dir, size_bytes }], total, truncated }` with "
             "`structured: true`";
    }
    if (tool.raw_name == "grep") {
      return "a string (default) or `{ matches: [{ path, line, text }], "
             "files_matched, total_matches, truncated }` with "
             "`structured: true`";
    }
    return "a string";
  }
  if (!tool.output_schema_json.has_value() ||
      pike::TrimAscii(*tool.output_schema_json).empty()) {
    return "a string";
  }
  const auto doc = pike::json::ParseDoc(*tool.output_schema_json);
  if (doc.has_value()) {
    const pike::json::View root = doc->Root();
    if (auto obj = DescribeOutputObjectFields(root, root, 1U);
        obj && obj->size() <= kMaxCodemodeHintFieldsChars) {
      return "`" + *obj + "`";
    }
    if (auto uni = DescribeOutputUnionFields(root, root);
        uni && uni->size() <= kMaxCodemodeHintFieldsChars) {
      return "`" + *uni + "`";
    }
  }
  const std::string rendered = RenderJsonSchemaAsTypeScript(
      *tool.output_schema_json, kMaxCodemodeHintTypeChars);
  if (rendered == "string") return "a string";
  if (rendered.find('\n') == std::string::npos &&
      rendered.size() <= kMaxCodemodeHintTypeChars) {
    return "`" + rendered + "`";
  }
  std::string quoted = pike::json::QuoteString(tool.raw_name);
  if (quoted.empty()) quoted = "\"" + std::string{tool.raw_name} + "\"";
  return "a value; `await describeTool(" + quoted + ")` shows its type";
}

}  // namespace

std::string ToolPipeline::Impl::DecorateDescriptionForCodemode(
    std::string_view raw_name, std::string_view base_description) const {
  if (!IsCodemodeActive() || config.codemode.mode != CodemodeMode::kOn) {
    return std::string{base_description};
  }
  const auto view = ResolveToolView(*this, raw_name);
  if (!view.has_value() || view->exposure == ToolExposure::kModelOnly ||
      view->exposure == ToolExposure::kHidden) {
    return std::string{base_description};
  }
  const std::string js_name =
      codemode::NormalizeCodemodeIdentifier(view->raw_name);
  std::string hint = "Codemode: `tools." + js_name + "(args)` resolves to " +
                     FormatCodemodeReturnHint(*view) + ".";
  const std::string_view trimmed = pike::TrimAscii(base_description);
  if (trimmed.empty()) return hint;
  return std::string{trimmed} + "\n\n" + hint;
}

std::string ToolPipeline::Impl::BuildCodemodeToolDescription() const {
  std::string out =
      "Run JS in a stateless QuickJS sandbox (top-level await/return; frozen "
      "globalThis, use const/let; emit via return, text(v), console.*, exit(); "
      "optional line 1: `// @options: {\"max_output_tokens\": 4000, "
      "\"timeout_ms\": 60000}`).\n"
      "Call tools via `await tools.<jsName>(args)` / `tools[\"<raw>\"]` "
      "(direct + deferred MCP):\n"
      "- `find` (`pattern`: glob e.g. `*.hpp` at any depth or `src/**/*.cpp`) "
      "and `grep` with `structured: true` respect `.gitignore` even when "
      "`git_repo: false` and return workspace paths (no need to call "
      "`describeTool` on builtins or probe git/pwd/ls).\n"
      "- For multi-file reads or line counts, use `read_many` (`{paths}`) (1 "
      "call for N files) or `read` with `structured: true` for raw `lines` & "
      "exact `total_lines` (NEVER count lines on default `read` strings, "
      "which prepend a `File:` header + `N\xE2\x86\x92` prefixes).\n"
      "- Filter/aggregate in JS and return only compact results (never dump "
      "raw file lists); chain discover+read or edit_many+verify in 1 script; "
      "use `store(k, v)`/`load(k)` (branch-scoped JSON, 256 KiB/key, 1 MiB "
      "total, `undefined` deletes) across turns.\n"
      "```ts\n"
      "type ToolInfo = { readonly name: string; readonly js_name: string; "
      "readonly namespace: string; readonly description: string; readonly "
      "exposure: \"direct\" | \"deferred\"; readonly read_only: boolean; };\n"
      "declare const ENV: { readonly cwd: string; readonly is_git_repo: "
      "boolean; readonly top_entries: readonly string[]; };\n"
      "declare const ALL_TOOLS: readonly ToolInfo[];\n"
      "declare function searchTools(q: string, opts?: { limit?: number; "
      "namespace?: string; }): Promise<Array<ToolInfo & { score: number; }>>;\n"
      "declare function describeTool(name: string): Promise<string>;\n"
      "declare function describeNamespace(name: string): Promise<string>;\n"
      "declare function batch<T, R>(items: readonly T[], fn: (item: T, i: "
      "number) => Promise<R> | R, concurrency?: number): Promise<R[]>;\n"
      "declare function parallel<T>(tasks: ReadonlyArray<(() => Promise<T> | "
      "T) | Promise<T> | T>, concurrency?: number): Promise<T[]>;\n"
      "declare function store(key: string, value: unknown): void;\n"
      "declare function load(key: string): unknown;\n"
      "```";

  if (config.codemode.mode != CodemodeMode::kOnly) {
    return out;
  }

  std::vector<ToolMetadataView> direct_tools;
  auto push_inline = [&](std::string_view name) {
    if (!CheckNestedVisibility(*this, name).has_value()) {
      return;
    }
    if (const auto view = ResolveToolView(*this, name);
        view.has_value() && !view->IsDeferred()) {
      direct_tools.push_back(*view);
    }
  };
  bool added_read_many = false;
  bool added_edit_many = false;
  for (const std::string& name : active_tools) {
    push_inline(name);
    if (name == "read" && !added_read_many) {
      push_inline("read_many");
      added_read_many = true;
    } else if (name == "edit" && !added_edit_many) {
      push_inline("edit_many");
      added_edit_many = true;
    }
  }
  if (!added_read_many) push_inline("read_many");
  if (!added_edit_many) push_inline("edit_many");
  if (direct_tools.empty()) {
    return out;
  }
  if (config.codemode.inline_budget == 0U) {
    out +=
        "\n\nInline tool declarations are omitted (`inline_budget = 0`); "
        "use ALL_TOOLS, searchTools(), describeTool(name), or "
        "describeNamespace(name) to inspect callable tools.";
    return out;
  }

  std::string block =
      "\n\nTools on `tools`:\n```ts\n"
      "declare const tools: {\n";
  std::size_t used_tokens = 0U;
  std::size_t omitted = 0U;
  constexpr std::size_t kPerToolCap = 1'600U;
  for (std::size_t i = 0U; i < direct_tools.size(); ++i) {
    std::string member;
    if (!direct_tools[i].is_builtin) {
      if (const std::string summary =
              detail::FirstLine(direct_tools[i].description);
          !summary.empty()) {
        member.append(kIndent);
        member += "// " + SanitizeSingleLineComment(summary) + "\n";
      }
    }
    member.append(kIndent);
    member += IndentMultiline(
        RenderToolSignature(direct_tools[i], kPerToolCap,
                            /*compact=*/direct_tools[i].is_builtin),
        kIndent);
    member.push_back('\n');
    const std::size_t member_tokens =
        (member.size() + kCharsPerToken - 1U) / kCharsPerToken;
    if (used_tokens + member_tokens > config.codemode.inline_budget) {
      omitted = direct_tools.size() - i;
      break;
    }
    block += member;
    used_tokens += member_tokens;
  }
  if (omitted > 0U) {
    block.append(kIndent);
    block += "// ... " + std::to_string(omitted) +
             " more direct tool(s) omitted; use ALL_TOOLS, searchTools(), or "
             "describeTool(name).\n";
  }
  block += "};\n```";
  return out + block;
}

codemode::NestedCallHost ToolPipeline::Impl::BuildCodemodeHost(
    std::string parent_call_id, BashSessionEnv bash_env,
    std::map<std::string, std::string> initial_store) {
  const auto views = CollectCallableToolViews(*this);
  std::vector<codemode::CallableToolEntryWire> entries;
  entries.reserve(views.size());
  for (const ToolMetadataView& v : views) {
    entries.push_back(codemode::CallableToolEntryWire{
        .raw_name = std::string{v.raw_name},
        .js_name = codemode::NormalizeCodemodeIdentifier(v.raw_name),
        .namespace_name = std::string{v.namespace_name},
        .description = detail::FirstLine(v.description),
        .exposure = v.IsDeferred() ? "deferred" : "direct",
        .read_only = v.read_only,
    });
  }
  const auto weak = lifetime.Weak();
  return codemode::NestedCallHost{
      .callable_tools = std::move(entries),
      .initial_store = std::move(initial_store),
      .workspace_env = BuildWorkspaceEnv(config.workspace_root),
      .max_concurrent_nested_calls =
          config.codemode.max_concurrent_nested_calls,
      .max_tool_calls = config.codemode.max_tool_calls,
      .is_read_only = [weak](std::string_view tool_name) -> bool {
        const Impl* cur = weak.Get();
        if (cur == nullptr) {
          return true;
        }
        const auto view = ResolveToolView(*cur, tool_name);
        return !view.has_value() || view->read_only;
      },
      .start_call =
          [weak, parent_call_id = std::move(parent_call_id),
           bash_env = std::move(bash_env)](
              std::uint64_t call_id, std::string tool_name,
              std::string arguments_json, pike::CancelToken cancel_token,
              codemode::NestedCallHost::NestedCompletionCallback on_complete)
          -> pike::AsyncOp {
        Impl* cur = weak.Get();
        if (cur == nullptr) {
          if (on_complete) {
            on_complete({.ok = false, .value = "Operation aborted"});
          }
          return {};
        }
        return pike::StartTask(cur->loop,
                               ExecuteNestedCallCoroutine(
                                   weak,
                                   ToolCallRequest{
                                       .id = parent_call_id + "::nested_" +
                                             std::to_string(call_id),
                                       .name = std::move(tool_name),
                                       .arguments = std::move(arguments_json),
                                   },
                                   bash_env, std::move(cancel_token)),
                               std::move(on_complete));
      },
      .handle_discover = [weak](const codemode::WorkerDiscoverWire& req)
          -> codemode::HostReply {
        const Impl* cur = weak.Get();
        return cur == nullptr
                   ? codemode::HostReply{.ok = false,
                                         .value = "Operation aborted"}
                   : HandleDiscover(*cur, req);
      },
  };
}

}  // namespace pike::tools
