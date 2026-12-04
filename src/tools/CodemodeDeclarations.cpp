#include "CodemodeDeclarations.hpp"

#include "CodemodeProtocol.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools::codemode {
namespace {

constexpr std::string_view kIndent = "  ";

struct SchemaRenderContext {
  pike::json::View root{};
  std::unordered_set<std::string_view> resolving{};
  std::size_t expansions{0};
  std::size_t max_ref_expansions{kMaxRefExpansions};
  std::size_t depth{0};
  bool include_tags{true};
  bool include_descriptions{true};
};

struct RefScopeGuard {
  std::unordered_set<std::string_view>& set;
  std::string_view key;
  RefScopeGuard(std::unordered_set<std::string_view>& s,
                std::string_view k) noexcept
      : set(s), key(k) {}
  ~RefScopeGuard() { set.erase(key); }
  RefScopeGuard(const RefScopeGuard&) = delete;
  RefScopeGuard& operator=(const RefScopeGuard&) = delete;
  RefScopeGuard(RefScopeGuard&&) = delete;
  RefScopeGuard& operator=(RefScopeGuard&&) = delete;
};

struct DepthScopeGuard {
  std::size_t& depth;
  explicit DepthScopeGuard(std::size_t& d) noexcept : depth(d) { ++depth; }
  ~DepthScopeGuard() noexcept { --depth; }
  DepthScopeGuard(const DepthScopeGuard&) = delete;
  DepthScopeGuard& operator=(const DepthScopeGuard&) = delete;
  DepthScopeGuard(DepthScopeGuard&&) = delete;
  DepthScopeGuard& operator=(DepthScopeGuard&&) = delete;
};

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
      continue;
    }
    decoded.push_back(raw[i]);
  }
  std::string out;
  out.reserve(decoded.size());
  for (std::size_t i = 0U; i < decoded.size(); ++i) {
    if (decoded[i] == '~' && i + 1U < decoded.size()) {
      if (decoded[i + 1U] == '1') {
        out.push_back('/');
        ++i;
        continue;
      }
      if (decoded[i + 1U] == '0') {
        out.push_back('~');
        ++i;
        continue;
      }
    }
    out.push_back(decoded[i]);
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
  pike::json::View current = root;
  std::size_t pos = 2U;
  while (pos <= ref.size()) {
    const std::size_t slash = ref.find('/', pos);
    const std::string_view raw_seg = slash == std::string_view::npos
                                         ? ref.substr(pos)
                                         : ref.substr(pos, slash - pos);
    if (!raw_seg.empty()) {
      if (!current.IsObject()) {
        return {};
      }
      if (raw_seg.find_first_of("%~") == std::string_view::npos) {
        current = current.Find(raw_seg);
      } else {
        const std::optional<std::string> key =
            DecodeJsonPointerSegment(raw_seg);
        if (!key.has_value()) {
          return {};
        }
        current = current.Find(*key);
      }
      if (!current) {
        return {};
      }
    }
    if (slash == std::string_view::npos) {
      break;
    }
    pos = slash + 1U;
  }
  return (current.IsBool() || current.IsObject()) ? current
                                                  : pike::json::View{};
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
      continue;
    }
    // Escape Unicode line/paragraph separators U+2028 (E2 80 A8) and U+2029.
    if (c == 0xE2U && i + 2U < raw.size() &&
        static_cast<unsigned char>(raw[i + 1U]) == 0x80U &&
        (static_cast<unsigned char>(raw[i + 2U]) == 0xA8U ||
         static_cast<unsigned char>(raw[i + 2U]) == 0xA9U)) {
      out += (static_cast<unsigned char>(raw[i + 2U]) == 0xA8U) ? "\\u2028"
                                                                : "\\u2029";
      i += 2U;
      continue;
    }
    out.push_back(raw[i]);
  }
  return out;
}

std::vector<std::string> SplitTrimmedLines(std::string_view text) {
  std::vector<std::string> lines;
  std::size_t pos = 0U;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    std::string_view raw_line = nl == std::string_view::npos
                                    ? text.substr(pos)
                                    : text.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? text.size() : nl + 1U;
    if (!raw_line.empty() && raw_line.back() == '\r') {
      raw_line.remove_suffix(1U);
    }
    const std::string_view trimmed = pike::TrimAscii(raw_line);
    if (!trimmed.empty()) {
      lines.push_back(SanitizeSingleLineComment(trimmed));
    }
  }
  return lines;
}

std::string FormatDocComment(std::string_view description,
                             std::string_view indent) {
  const std::string_view trimmed = pike::TrimAscii(description);
  if (trimmed.empty()) {
    return {};
  }
  std::string escaped;
  escaped.reserve(trimmed.size());
  for (std::size_t i = 0U; i < trimmed.size(); ++i) {
    if (trimmed[i] == '*' && i + 1U < trimmed.size() &&
        trimmed[i + 1U] == '/') {
      escaped += "*\\/";
      ++i;
      continue;
    }
    escaped.push_back(trimmed[i]);
  }
  std::vector<std::string_view> lines;
  std::size_t pos = 0U;
  while (pos <= escaped.size()) {
    const std::size_t nl = escaped.find('\n', pos);
    std::string_view line =
        nl == std::string_view::npos
            ? std::string_view{escaped}.substr(pos)
            : std::string_view{escaped}.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1U);
    }
    lines.push_back(line);
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  if (lines.size() == 1U) {
    return std::string{indent} + "/** " + std::string{lines[0]} + " */\n";
  }
  std::string out;
  out.append(indent);
  out += "/**\n";
  for (const std::string_view line : lines) {
    out.append(indent);
    if (line.empty()) {
      out += " *\n";
    } else {
      out += " * ";
      out.append(line);
      out.push_back('\n');
    }
  }
  out.append(indent);
  out += " */\n";
  return out;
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
  if (unique.empty()) {
    return "never";
  }
  std::string out;
  for (std::size_t i = 0U; i < unique.size(); ++i) {
    if (i > 0U) {
      out += " | ";
    }
    out += unique[i];
  }
  return out;
}

std::string FormatNumberCompact(double v) {
  if (!std::isfinite(v)) {
    return {};
  }
  if (v == 0.0) {
    return "0";
  }
  constexpr double kMaxExactInt = 9007199254740992.0;  // 2^53
  if (std::abs(v) <= kMaxExactInt && std::trunc(v) == v) {
    return std::to_string(static_cast<std::int64_t>(v));
  }
  std::array<char, 64> buf{};
  const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), v);
  if (ec == std::errc{}) {
    return std::string{buf.data(), ptr};
  }
  return {};
}

// Optional fields such as Pydantic `int | None` keep constraints inside the
// single non-null branch of `anyOf`/`oneOf`.
struct ConstraintBranches {
  std::array<pike::json::View, 2> items{};
  std::size_t count{0};

  [[nodiscard]] std::span<const pike::json::View> Span() const noexcept {
    return {items.data(), count};
  }
};

ConstraintBranches CollectConstraintBranches(pike::json::View prop) noexcept {
  ConstraintBranches out{};
  out.items[out.count++] = prop;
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
    if (!v.IsObject()) {
      ++non_null_count;
      continue;
    }
    if (v.GetString("type") == std::optional<std::string_view>{"null"}) {
      continue;
    }
    ++non_null_count;
    single_non_null = v;
  }
  if (non_null_count == 1U && single_non_null) {
    out.items[out.count++] = single_non_null;
  }
  return out;
}

bool HasIntegerType(pike::json::View obj) noexcept {
  const pike::json::View t = obj.Find("type");
  if (!t) {
    return false;
  }
  if (const auto s = t.AsString()) {
    return *s == "integer";
  }
  if (!t.IsArray()) {
    return false;
  }
  for (auto it = t.ArrayIter(); it.Next();) {
    if (it.Value().AsString() == std::optional<std::string_view>{"integer"}) {
      return true;
    }
  }
  return false;
}

struct BoundRule {
  std::string_view keyword;
  std::string_view draft4_bool_key;
  std::string_view draft4_num_key;
  bool take_max;
};

constexpr std::array<BoundRule, 8> kBoundRules{{
    {"minimum", "exclusiveMinimum", {}, true},
    {"exclusiveMinimum", "exclusiveMinimum", "minimum", true},
    {"minLength", {}, {}, true},
    {"minItems", {}, {}, true},
    {"maximum", "exclusiveMaximum", {}, false},
    {"exclusiveMaximum", "exclusiveMaximum", "maximum", false},
    {"maxLength", {}, {}, false},
    {"maxItems", {}, {}, false},
}};

constexpr std::array<std::string_view, 3> kScalarConstraintKeywords{
    "multipleOf", "pattern", "format"};

std::optional<double> ReadNumericBound(pike::json::View obj,
                                       const BoundRule& rule) noexcept {
  // Handle Draft-04 boolean exclusiveMinimum/exclusiveMaximum paired with
  // numeric minimum/maximum.
  if (!rule.draft4_bool_key.empty() &&
      obj.GetBool(rule.draft4_bool_key).value_or(false)) {
    return rule.draft4_num_key.empty() ? std::nullopt
                                       : obj.GetDouble(rule.draft4_num_key);
  }
  return obj.GetDouble(rule.keyword);
}

std::string RenderConstraintTags(pike::json::View schema) {
  if (!schema.IsObject()) {
    return {};
  }
  const ConstraintBranches branch_set = CollectConstraintBranches(schema);
  const std::span<const pike::json::View> branches = branch_set.Span();

  std::vector<std::string> tags;
  if (std::ranges::any_of(branches, HasIntegerType)) {
    tags.emplace_back("@integer");
  }

  for (const BoundRule& rule : kBoundRules) {
    std::optional<double> best;
    for (const pike::json::View b : branches) {
      const auto val = ReadNumericBound(b, rule);
      if (!val.has_value()) {
        continue;
      }
      best = !best.has_value() ? val
                               : (rule.take_max ? std::max(*best, *val)
                                                : std::min(*best, *val));
    }
    if (best.has_value()) {
      const std::string num = FormatNumberCompact(*best);
      if (!num.empty()) {
        tags.push_back("@" + std::string{rule.keyword} + " " + num);
      }
    }
  }

  for (const std::string_view kw : kScalarConstraintKeywords) {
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
    std::string out = "[";
    std::size_t idx = 0U;
    for (auto it = tuple.ArrayIter(); it.Next(); ++idx) {
      if (idx > 0U) {
        out += ", ";
      }
      out += RenderSchemaNode(it.Value(), ctx);
    }
    out.push_back(']');
    return out;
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
  const pike::json::View props_node = obj.Find("properties");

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
  if (props_node.IsObject()) {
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
    const std::string_view opt = required.contains(name) ? "" : "?";
    members.push_back(PropertyKey(name) + std::string{opt} + ": " +
                      RenderSchemaNode(prop_schema, ctx) + ";");

    std::vector<std::string> prop_comments;
    if (ctx.include_descriptions && prop_schema.IsObject()) {
      if (const auto desc = prop_schema.GetString("description")) {
        prop_comments = SplitTrimmedLines(*desc);
      }
    }
    if (ctx.include_tags) {
      const std::string tags = RenderConstraintTags(prop_schema);
      if (!tags.empty()) {
        prop_comments.push_back(tags);
      }
    }
    if (!prop_comments.empty()) {
      any_comment = true;
    }
    comments.push_back(std::move(prop_comments));
  }

  const pike::json::View additional = obj.Find("additionalProperties");
  const std::optional<bool> additional_bool =
      additional ? additional.AsBool() : std::nullopt;
  if (additional && additional_bool != std::optional<bool>{false}) {
    const std::string val_type = (additional_bool == std::optional<bool>{true})
                                     ? std::string{"unknown"}
                                     : RenderSchemaNode(additional, ctx);
    members.push_back("[key: string]: " + val_type + ";");
  } else if (!additional && props.empty()) {
    members.push_back("[key: string]: unknown;");
  }

  if (members.empty()) {
    return "{}";
  }

  if (!any_comment) {
    std::string out = "{ ";
    for (std::size_t i = 0U; i < members.size(); ++i) {
      if (i > 0U) {
        out.push_back(' ');
      }
      out += members[i];
    }
    out += " }";
    return out;
  }

  std::string out = "{\n";
  for (std::size_t i = 0U; i < props.size(); ++i) {
    for (const std::string& line : comments[i]) {
      out.append(kIndent);
      out += "// ";
      out += line;
      out.push_back('\n');
    }
    out.append(kIndent);
    out += IndentMultiline(members[i], kIndent);
    out.push_back('\n');
  }
  for (std::size_t i = props.size(); i < members.size(); ++i) {
    out.append(kIndent);
    out += IndentMultiline(members[i], kIndent);
    out.push_back('\n');
  }
  out.push_back('}');
  return out;
}

std::string RenderTypedObject(pike::json::View obj, std::string_view type_name,
                              SchemaRenderContext& ctx) {
  constexpr std::array<std::pair<std::string_view, std::string_view>, 5>
      kPrimitiveTypes{{
          {"string", "string"},
          {"number", "number"},
          {"integer", "number"},
          {"boolean", "boolean"},
          {"null", "null"},
      }};
  for (const auto& [json_type, ts_type] : kPrimitiveTypes) {
    if (type_name == json_type) {
      return std::string{ts_type};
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

std::string RenderAllOfSchema(pike::json::View all_arr,
                              SchemaRenderContext& ctx) {
  std::vector<std::string> parts;
  parts.reserve(all_arr.Size());
  for (auto it = all_arr.ArrayIter(); it.Next();) {
    std::string rendered = RenderSchemaNode(it.Value(), ctx);
    if (rendered == "unknown") {
      continue;
    }
    if (rendered.find(" | ") != std::string::npos) {
      rendered = "(" + rendered + ")";
    }
    parts.push_back(std::move(rendered));
  }
  if (parts.empty()) {
    return "unknown";
  }
  std::string out;
  for (std::size_t i = 0U; i < parts.size(); ++i) {
    if (i > 0U) {
      out += " & ";
    }
    out += parts[i];
  }
  return out;
}

std::string RenderTypeNode(pike::json::View obj, pike::json::View type_node,
                           SchemaRenderContext& ctx) {
  if (type_node.IsArray()) {
    std::vector<std::string> parts;
    parts.reserve(type_node.Size());
    for (auto it = type_node.ArrayIter(); it.Next();) {
      if (const auto s = it.Value().AsString()) {
        parts.push_back(RenderTypedObject(obj, *s, ctx));
      } else {
        parts.emplace_back("unknown");
      }
    }
    return UnionTypes(std::move(parts));
  }
  if (const auto s = type_node.AsString()) {
    return RenderTypedObject(obj, *s, ctx);
  }
  return "unknown";
}

std::string RenderSchemaNode(pike::json::View schema,
                             SchemaRenderContext& ctx) {
  if (ctx.depth >= kMaxSchemaRecursionDepth) {
    return "unknown";
  }
  const DepthScopeGuard depth_guard{ctx.depth};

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
    const RefScopeGuard ref_guard{ctx.resolving, *ref};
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
    return RenderAllOfSchema(all_of, ctx);
  }

  if (const pike::json::View type_node = schema.Find("type")) {
    return RenderTypeNode(schema, type_node, ctx);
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

std::string RenderReturnType(const ToolMetadataView& tool,
                             std::size_t max_chars) {
  if (tool.return_type_override.has_value() &&
      !tool.return_type_override->empty()) {
    return std::string{*tool.return_type_override};
  }
  if (tool.output_schema_json.has_value() &&
      !pike::TrimAscii(*tool.output_schema_json).empty()) {
    return RenderJsonSchemaAsTypeScript(*tool.output_schema_json, max_chars);
  }
  return "string";
}

std::string RenderMemberBlock(const ToolMetadataView& tool,
                              std::size_t input_max_chars) {
  std::string out = FormatDocComment(tool.description, kIndent);
  const std::string js_name = NormalizeCodemodeIdentifier(tool.raw_name);
  if (!tool.raw_name.empty() && tool.raw_name != js_name) {
    out.append(kIndent);
    out += "// raw name: tools[\"";
    out += SanitizeSingleLineComment(tool.raw_name);
    out += "\"]\n";
  }
  const std::string sig = RenderToolSignature(tool, input_max_chars);
  out.append(kIndent);
  out += IndentMultiline(sig, kIndent);
  out.push_back('\n');
  return out;
}

}  // namespace

std::string RenderJsonSchemaAsTypeScript(std::string_view schema_json,
                                         std::size_t max_chars,
                                         std::size_t max_ref_expansions) {
  if (pike::TrimAscii(schema_json).empty()) {
    return "unknown";
  }
  const auto doc = pike::json::ParseDoc(schema_json);
  if (!doc.has_value()) {
    return "unknown";
  }
  const pike::json::View root = doc->Root();

  constexpr std::array<std::pair<bool, bool>, 3> kDegradePasses{{
      {true, true},
      {false, true},
      {false, false},
  }};
  for (const auto& [include_tags, include_descriptions] : kDegradePasses) {
    SchemaRenderContext ctx{
        .root = root,
        .max_ref_expansions = max_ref_expansions,
        .include_tags = include_tags,
        .include_descriptions = include_descriptions,
    };
    std::string rendered = RenderSchemaNode(root, ctx);
    if (max_chars == 0U || rendered.size() <= max_chars) {
      return rendered;
    }
  }
  return "unknown";
}

std::string RenderToolSignature(const ToolMetadataView& tool,
                                std::size_t input_max_chars) {
  const std::string ident = NormalizeCodemodeIdentifier(tool.raw_name);
  const std::string input = pike::TrimAscii(tool.input_schema_json).empty()
                                ? std::string{"unknown"}
                                : RenderJsonSchemaAsTypeScript(
                                      tool.input_schema_json, input_max_chars);
  const std::string ret = RenderReturnType(tool, input_max_chars);
  return ident + "(args: " + input + "): Promise<" + ret + ">;";
}

std::string RenderToolDescription(const ToolMetadataView& tool,
                                  std::size_t input_max_chars) {
  std::string out;
  if (!tool.namespace_name.empty()) {
    out += "// namespace: " + std::string{tool.namespace_name} + " (" +
           (tool.IsDeferred() ? "deferred" : "direct") +
           (tool.read_only ? ", read_only" : "") + ")\n";
  }
  out += "declare const tools: {\n";
  out += RenderMemberBlock(tool, input_max_chars);
  out += "};";
  return out;
}

std::string RenderNamespaceDescription(const NamespaceDeclarationInfo& ns,
                                       std::span<const ToolMetadataView> tools,
                                       std::size_t max_chars) {
  std::string out = "// namespace: " + std::string{ns.name} + " (" +
                    std::to_string(tools.size()) +
                    (tools.size() == 1U ? " tool)\n" : " tools)\n");
  if (!pike::TrimAscii(ns.description).empty()) {
    for (const std::string& line : SplitTrimmedLines(ns.description)) {
      out += "// " + line + "\n";
    }
  }
  if (!pike::TrimAscii(ns.instructions).empty()) {
    out += "// instructions:\n";
    for (const std::string& line : SplitTrimmedLines(ns.instructions)) {
      out += "//   " + line + "\n";
    }
  }

  out += "declare const tools: {\n";
  std::size_t omitted = 0U;
  const std::size_t per_tool_budget =
      max_chars > 0U
          ? std::min<std::size_t>(kDefaultInputSchemaMaxChars, max_chars / 2U)
          : kDefaultInputSchemaMaxChars;
  for (std::size_t i = 0U; i < tools.size(); ++i) {
    std::string block = RenderMemberBlock(tools[i], per_tool_budget);
    if (max_chars > 0U && i > 0U &&
        out.size() + block.size() + 96U > max_chars) {
      omitted = tools.size() - i;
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
  return out;
}

std::string RenderCodemodeToolDescription(
    std::span<const ToolMetadataView> direct_tools,
    std::size_t inline_max_chars) {
  std::string out =
      "Execute JavaScript inside a stateless, process-isolated QuickJS "
      "sandbox with top-level await and return. Emit results via text(value), "
      "console.{log,info,warn,error,debug}, or top-level return, and terminate "
      "early with exit(). No direct filesystem, network, timer, or "
      "module-import access is available inside the sandbox. Each call runs "
      "in a fresh worker with a frozen globalThis; use local variables "
      "(const/let) rather than assigning properties on globalThis.\n\n"
      "Callable session tools (active direct and deferred MCP tools) are "
      "mounted on `tools` (`tools.<jsName>` and `tools[\"<raw>\"]`). "
      "Scripts can discover and call deferred tools directly without a prior "
      "top-level `tool_search`:\n"
      "```ts\n"
      "declare const ALL_TOOLS: ReadonlyArray<{\n"
      "  readonly name: string;\n"
      "  readonly js_name: string;\n"
      "  readonly namespace: string;\n"
      "  readonly description: string;\n"
      "  readonly exposure: \"direct\" | \"deferred\";\n"
      "  readonly read_only: boolean;\n"
      "}>;\n"
      "declare function searchTools(query: string, options?: { limit?: number; "
      "namespace?: string; }): Promise<Array<{ name: string; js_name: string; "
      "namespace: string; description: string; exposure: \"direct\" | "
      "\"deferred\"; read_only: boolean; score: number; }>>;\n"
      "declare function describeTool(name: string): Promise<string>;\n"
      "declare function describeNamespace(name: string): Promise<string>;\n"
      "```";

  if (direct_tools.empty()) {
    return out;
  }

  std::string block =
      "\n\nDirect tools available on `tools`:\n```ts\n"
      "declare const tools: {\n";
  std::size_t included = 0U;
  std::size_t omitted = 0U;
  const std::size_t per_tool_cap =
      inline_max_chars > 0U
          ? std::min<std::size_t>(2'000U, inline_max_chars / 2U)
          : 2'000U;
  for (std::size_t i = 0U; i < direct_tools.size(); ++i) {
    if (direct_tools[i].IsDeferred()) {
      continue;
    }
    const std::string sig = RenderToolSignature(direct_tools[i], per_tool_cap);
    std::string member;
    member.append(kIndent);
    member += IndentMultiline(sig, kIndent);
    member.push_back('\n');
    if (inline_max_chars > 0U && included > 0U &&
        block.size() + member.size() + 120U > inline_max_chars) {
      for (std::size_t j = i; j < direct_tools.size(); ++j) {
        if (!direct_tools[j].IsDeferred()) {
          ++omitted;
        }
      }
      break;
    }
    block += member;
    ++included;
  }
  if (included == 0U) {
    return out;
  }
  if (omitted > 0U) {
    block.append(kIndent);
    block += "// ... " + std::to_string(omitted) +
             " more direct tool(s) omitted; use ALL_TOOLS, searchTools(), or "
             "describeTool(name).\n";
  }
  block += "};\n```";
  out += block;
  return out;
}

}  // namespace pike::tools::codemode
