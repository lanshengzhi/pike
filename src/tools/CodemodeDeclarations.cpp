#include "CodemodeDeclarations.hpp"

#include "CodemodeProtocol.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools::codemode {
namespace {

constexpr std::string_view kIndent = "  ";

struct SchemaRenderContext {
  const pike::json::Value* root{nullptr};
  std::unordered_set<std::string> resolving{};
  std::size_t expansions{0};
  std::size_t max_ref_expansions{kMaxRefExpansions};
  std::size_t depth{0};
  bool include_tags{true};
  bool include_descriptions{true};
};

struct RefScopeGuard {
  std::unordered_set<std::string>& set;
  std::string key;
  RefScopeGuard(std::unordered_set<std::string>& s, std::string k)
      : set(s), key(std::move(k)) {}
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

std::optional<std::string> DecodeUriSegment(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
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
      out.push_back(static_cast<char>((hi << 4) | lo));
      i += 2U;
      continue;
    }
    out.push_back(raw[i]);
  }
  return out;
}

std::string UnescapeJsonPointer(std::string_view segment) {
  std::string key;
  key.reserve(segment.size());
  for (std::size_t i = 0U; i < segment.size(); ++i) {
    if (segment[i] == '~' && i + 1U < segment.size()) {
      if (segment[i + 1U] == '1') {
        key.push_back('/');
        ++i;
        continue;
      }
      if (segment[i + 1U] == '0') {
        key.push_back('~');
        ++i;
        continue;
      }
    }
    key.push_back(segment[i]);
  }
  return key;
}

const pike::json::Value* ResolveLocalRef(std::string_view ref,
                                         const pike::json::Value& root) {
  if (ref == "#") {
    return &root;
  }
  if (!ref.starts_with("#/")) {
    return nullptr;
  }
  const pike::json::Value* current = &root;
  std::size_t pos = 2U;
  while (pos <= ref.size()) {
    const std::size_t slash = ref.find('/', pos);
    const std::string_view raw_seg = slash == std::string_view::npos
                                         ? ref.substr(pos)
                                         : ref.substr(pos, slash - pos);
    if (!raw_seg.empty()) {
      const std::optional<std::string> decoded = DecodeUriSegment(raw_seg);
      if (!decoded.has_value()) {
        return nullptr;
      }
      const std::string key = UnescapeJsonPointer(*decoded);
      if (!current->IsObject()) {
        return nullptr;
      }
      current = current->Find(key);
      if (current == nullptr) {
        return nullptr;
      }
    }
    if (slash == std::string_view::npos) {
      break;
    }
    pos = slash + 1U;
  }
  if (current->IsBool() || current->IsObject()) {
    return current;
  }
  return nullptr;
}

bool IsJsIdentifier(std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  auto is_start = [](unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
           c == '$';
  };
  auto is_part = [&](unsigned char c) noexcept {
    return is_start(c) || (c >= '0' && c <= '9');
  };
  if (!is_start(static_cast<unsigned char>(name.front()))) {
    return false;
  }
  for (std::size_t i = 1U; i < name.size(); ++i) {
    if (!is_part(static_cast<unsigned char>(name[i]))) {
      return false;
    }
  }
  return true;
}

std::string WriteJsonLiteral(const pike::json::Value& val) {
  std::string out = pike::json::Write(val);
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
    const unsigned char c = static_cast<unsigned char>(raw[i]);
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
  std::vector<std::string> lines;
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
    lines.emplace_back(line);
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1U;
  }
  if (lines.size() == 1U) {
    return std::string{indent} + "/** " + lines[0] + " */\n";
  }
  std::string out;
  out.append(indent);
  out += "/**\n";
  for (const std::string& line : lines) {
    out.append(indent);
    if (line.empty()) {
      out += " *\n";
    } else {
      out += " * ";
      out += line;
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

const pike::json::Value* FindField(const pike::json::Object& obj,
                                   std::string_view key) noexcept {
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &it->second;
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
  return pike::json::Write(pike::json::Value{v});
}

std::vector<const pike::json::Object*> CollectConstraintBranches(
    const pike::json::Object& prop) {
  // Optional fields such as Pydantic `int | None` keep constraints inside the
  // single non-null branch of `anyOf`/`oneOf`.
  std::vector<const pike::json::Object*> branches{&prop};
  const pike::json::Value* variants = FindField(prop, "anyOf");
  if (variants == nullptr || !variants->IsArray()) {
    variants = FindField(prop, "oneOf");
  }
  if (variants == nullptr || !variants->IsArray()) {
    return branches;
  }
  const pike::json::Object* single_non_null = nullptr;
  std::size_t non_null_count = 0U;
  for (const pike::json::Value& v : *variants->AsArray()) {
    const pike::json::Object* vobj = v.AsObject();
    if (vobj == nullptr) {
      ++non_null_count;
      continue;
    }
    const pike::json::Value* vtype = FindField(*vobj, "type");
    if (vtype != nullptr) {
      if (const std::string* s = vtype->AsString();
          s != nullptr && *s == "null") {
        continue;
      }
    }
    ++non_null_count;
    single_non_null = vobj;
  }
  if (non_null_count == 1U && single_non_null != nullptr) {
    branches.push_back(single_non_null);
  }
  return branches;
}

bool HasIntegerType(const pike::json::Object& obj) {
  const pike::json::Value* t = FindField(obj, "type");
  if (t == nullptr) {
    return false;
  }
  if (const std::string* s = t->AsString()) {
    return *s == "integer";
  }
  const pike::json::Array* arr = t->AsArray();
  if (arr == nullptr) {
    return false;
  }
  for (const pike::json::Value& item : *arr) {
    if (const std::string* s = item.AsString();
        s != nullptr && *s == "integer") {
      return true;
    }
  }
  return false;
}

std::optional<double> ReadNumericBound(const pike::json::Object& obj,
                                       std::string_view keyword) {
  auto is_true_bool = [&](std::string_view key) {
    const pike::json::Value* f = FindField(obj, key);
    return f != nullptr && f->AsBool().value_or(false);
  };
  auto read_num = [&](std::string_view key) -> std::optional<double> {
    const pike::json::Value* v = FindField(obj, key);
    return v != nullptr ? v->AsDouble() : std::nullopt;
  };
  // Handle Draft-04 boolean exclusiveMinimum/exclusiveMaximum paired with
  // numeric minimum/maximum.
  if (keyword == "minimum" && is_true_bool("exclusiveMinimum")) {
    return std::nullopt;
  }
  if (keyword == "exclusiveMinimum" && is_true_bool("exclusiveMinimum")) {
    return read_num("minimum");
  }
  if (keyword == "maximum" && is_true_bool("exclusiveMaximum")) {
    return std::nullopt;
  }
  if (keyword == "exclusiveMaximum" && is_true_bool("exclusiveMaximum")) {
    return read_num("maximum");
  }
  return read_num(keyword);
}

void AppendBoundTags(std::span<const pike::json::Object* const> branches,
                     std::span<const std::string_view> keywords, bool take_max,
                     std::vector<std::string>& tags) {
  for (const std::string_view kw : keywords) {
    std::optional<double> best;
    for (const auto* b : branches) {
      const auto val = ReadNumericBound(*b, kw);
      if (!val.has_value()) {
        continue;
      }
      if (!best.has_value()) {
        best = val;
      } else {
        best = take_max ? std::max(*best, *val) : std::min(*best, *val);
      }
    }
    if (best.has_value()) {
      const std::string num = FormatNumberCompact(*best);
      if (!num.empty()) {
        tags.push_back("@" + std::string{kw} + " " + num);
      }
    }
  }
}

void AppendScalarConstraintTags(
    std::span<const pike::json::Object* const> branches,
    std::vector<std::string>& tags) {
  constexpr auto kOtherKeywords =
      std::to_array<std::string_view>({"multipleOf", "pattern", "format"});
  for (const std::string_view kw : kOtherKeywords) {
    std::unordered_set<std::string> seen;
    for (const auto* b : branches) {
      const pike::json::Value* v = FindField(*b, kw);
      if (v == nullptr) {
        continue;
      }
      std::string formatted;
      if (const std::string* s = v->AsString()) {
        formatted = *s;
      } else if (const std::optional<double> d = v->AsDouble()) {
        formatted = FormatNumberCompact(*d);
      }
      if (!formatted.empty() && seen.insert(formatted).second) {
        tags.push_back("@" + std::string{kw} + " " + formatted);
      }
    }
  }
}

std::string RenderConstraintTags(const pike::json::Value& schema) {
  const pike::json::Object* prop = schema.AsObject();
  if (prop == nullptr) {
    return {};
  }
  const std::vector<const pike::json::Object*> branches =
      CollectConstraintBranches(*prop);

  std::vector<std::string> tags;
  if (std::any_of(branches.begin(), branches.end(),
                  [](const auto* b) { return HasIntegerType(*b); })) {
    tags.emplace_back("@integer");
  }

  constexpr auto kLowerBounds = std::to_array<std::string_view>(
      {"minimum", "exclusiveMinimum", "minLength", "minItems"});
  constexpr auto kUpperBounds = std::to_array<std::string_view>(
      {"maximum", "exclusiveMaximum", "maxLength", "maxItems"});
  AppendBoundTags(branches, kLowerBounds, /*take_max=*/true, tags);
  AppendBoundTags(branches, kUpperBounds, /*take_max=*/false, tags);
  AppendScalarConstraintTags(branches, tags);

  for (const auto* b : branches) {
    if (const pike::json::Value* u = FindField(*b, "uniqueItems");
        u != nullptr && u->AsBool().value_or(false)) {
      tags.emplace_back("@uniqueItems");
      break;
    }
  }
  if (const pike::json::Value* def = FindField(*prop, "default");
      def != nullptr && !def->IsNull()) {
    tags.push_back("@default " + WriteJsonLiteral(*def));
  }
  if (const pike::json::Value* dep = FindField(*prop, "deprecated");
      dep != nullptr && dep->AsBool().value_or(false)) {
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

std::string RenderSchemaNode(const pike::json::Value& schema,
                             SchemaRenderContext& ctx);

std::string RenderArrayType(const pike::json::Object& obj,
                            SchemaRenderContext& ctx) {
  if (const pike::json::Value* items = FindField(obj, "items");
      items != nullptr && !items->IsArray()) {
    return "Array<" + RenderSchemaNode(*items, ctx) + ">";
  }
  const pike::json::Value* tuple = FindField(obj, "prefixItems");
  if (tuple == nullptr || !tuple->IsArray()) {
    const pike::json::Value* items = FindField(obj, "items");
    if (items != nullptr && items->IsArray()) {
      tuple = items;
    } else {
      tuple = nullptr;
    }
  }
  if (tuple != nullptr) {
    if (const pike::json::Array* arr = tuple->AsArray();
        arr != nullptr && !arr->empty()) {
      std::string out = "[";
      for (std::size_t i = 0U; i < arr->size(); ++i) {
        if (i > 0U) {
          out += ", ";
        }
        out += RenderSchemaNode((*arr)[i], ctx);
      }
      out.push_back(']');
      return out;
    }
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

std::string RenderObjectType(const pike::json::Object& obj,
                             SchemaRenderContext& ctx) {
  const pike::json::Value* props_node = FindField(obj, "properties");
  const pike::json::Object* props =
      props_node != nullptr ? props_node->AsObject() : nullptr;

  std::unordered_set<std::string> required;
  if (const pike::json::Value* req_node = FindField(obj, "required");
      req_node != nullptr) {
    if (const pike::json::Array* req_arr = req_node->AsArray()) {
      for (const pike::json::Value& r : *req_arr) {
        if (const std::string* s = r.AsString()) {
          required.insert(*s);
        }
      }
    }
  }

  std::vector<std::string> prop_names;
  if (props != nullptr) {
    prop_names.reserve(props->size());
    for (const auto& [key, _val] : *props) {
      prop_names.push_back(key);
    }
    std::sort(prop_names.begin(), prop_names.end());
  }

  std::vector<std::string> members;
  members.reserve(prop_names.size() + 1U);
  std::vector<std::vector<std::string>> comments;
  comments.reserve(prop_names.size());
  bool any_comment = false;

  for (const std::string& name : prop_names) {
    const pike::json::Value& prop_schema = props->find(name)->second;
    const std::string_view opt = required.contains(name) ? "" : "?";
    members.push_back(PropertyKey(name) + std::string{opt} + ": " +
                      RenderSchemaNode(prop_schema, ctx) + ";");

    std::vector<std::string> prop_comments;
    if (ctx.include_descriptions) {
      if (const pike::json::Object* prop_obj = prop_schema.AsObject()) {
        if (const pike::json::Value* desc = FindField(*prop_obj, "description");
            desc != nullptr) {
          if (const std::string* s = desc->AsString()) {
            prop_comments = SplitTrimmedLines(*s);
          }
        }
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

  const pike::json::Value* additional = FindField(obj, "additionalProperties");
  const std::optional<bool> additional_bool =
      additional != nullptr ? additional->AsBool() : std::nullopt;
  if (additional != nullptr && additional_bool != std::optional<bool>{false}) {
    const std::string val_type = (additional_bool == std::optional<bool>{true})
                                     ? std::string{"unknown"}
                                     : RenderSchemaNode(*additional, ctx);
    members.push_back("[key: string]: " + val_type + ";");
  } else if (additional == nullptr && prop_names.empty()) {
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
  for (std::size_t i = 0U; i < prop_names.size(); ++i) {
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
  for (std::size_t i = prop_names.size(); i < members.size(); ++i) {
    out.append(kIndent);
    out += IndentMultiline(members[i], kIndent);
    out.push_back('\n');
  }
  out.push_back('}');
  return out;
}

std::string RenderTypedObject(const pike::json::Object& obj,
                              std::string_view type_name,
                              SchemaRenderContext& ctx) {
  if (type_name == "string") {
    return "string";
  }
  if (type_name == "number" || type_name == "integer") {
    return "number";
  }
  if (type_name == "boolean") {
    return "boolean";
  }
  if (type_name == "null") {
    return "null";
  }
  if (type_name == "array") {
    return RenderArrayType(obj, ctx);
  }
  if (type_name == "object") {
    return RenderObjectType(obj, ctx);
  }
  return "unknown";
}

std::string RenderAllOfSchema(const pike::json::Array& all_arr,
                              SchemaRenderContext& ctx) {
  std::vector<std::string> parts;
  for (const pike::json::Value& part : all_arr) {
    std::string rendered = RenderSchemaNode(part, ctx);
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

std::string RenderTypeNode(const pike::json::Object& obj,
                           const pike::json::Value& type_node,
                           SchemaRenderContext& ctx) {
  if (const pike::json::Array* type_arr = type_node.AsArray()) {
    std::vector<std::string> parts;
    for (const pike::json::Value& entry : *type_arr) {
      if (const std::string* s = entry.AsString()) {
        parts.push_back(RenderTypedObject(obj, *s, ctx));
      } else {
        parts.emplace_back("unknown");
      }
    }
    return UnionTypes(std::move(parts));
  }
  if (const std::string* s = type_node.AsString()) {
    return RenderTypedObject(obj, *s, ctx);
  }
  return "unknown";
}

std::string RenderSchemaNode(const pike::json::Value& schema,
                             SchemaRenderContext& ctx) {
  if (ctx.depth >= kMaxSchemaRecursionDepth) {
    return "unknown";
  }
  const DepthScopeGuard depth_guard{ctx.depth};

  if (const std::optional<bool> b = schema.AsBool()) {
    return *b ? "unknown" : "never";
  }
  const pike::json::Object* obj_ptr = schema.AsObject();
  if (obj_ptr == nullptr) {
    return "unknown";
  }

  const pike::json::Object& obj = *obj_ptr;

  if (const pike::json::Value* ref_node = FindField(obj, "$ref");
      ref_node != nullptr) {
    if (const std::string* ref = ref_node->AsString()) {
      if (ctx.root == nullptr || ctx.resolving.contains(*ref) ||
          ctx.expansions >= ctx.max_ref_expansions) {
        return "unknown";
      }
      const pike::json::Value* target = ResolveLocalRef(*ref, *ctx.root);
      if (target == nullptr) {
        return "unknown";
      }
      ++ctx.expansions;
      ctx.resolving.insert(*ref);
      const RefScopeGuard ref_guard{ctx.resolving, *ref};
      return RenderSchemaNode(*target, ctx);
    }
  }

  if (const pike::json::Value* c = FindField(obj, "const"); c != nullptr) {
    return WriteJsonLiteral(*c);
  }
  if (const pike::json::Value* en = FindField(obj, "enum"); en != nullptr) {
    if (const pike::json::Array* en_arr = en->AsArray()) {
      std::vector<std::string> literals;
      literals.reserve(en_arr->size());
      for (const pike::json::Value& item : *en_arr) {
        literals.push_back(WriteJsonLiteral(item));
      }
      return UnionTypes(std::move(literals));
    }
  }

  const pike::json::Value* variants = FindField(obj, "anyOf");
  if (variants == nullptr || !variants->IsArray()) {
    variants = FindField(obj, "oneOf");
  }
  if (variants != nullptr) {
    if (const pike::json::Array* var_arr = variants->AsArray()) {
      std::vector<std::string> parts;
      parts.reserve(var_arr->size());
      for (const pike::json::Value& v : *var_arr) {
        parts.push_back(RenderSchemaNode(v, ctx));
      }
      return UnionTypes(std::move(parts));
    }
  }

  if (const pike::json::Value* all_of = FindField(obj, "allOf");
      all_of != nullptr) {
    if (const pike::json::Array* all_arr = all_of->AsArray()) {
      return RenderAllOfSchema(*all_arr, ctx);
    }
  }

  if (const pike::json::Value* type_node = FindField(obj, "type");
      type_node != nullptr) {
    return RenderTypeNode(obj, *type_node, ctx);
  }

  if (FindField(obj, "properties") != nullptr ||
      FindField(obj, "additionalProperties") != nullptr ||
      FindField(obj, "required") != nullptr) {
    return RenderObjectType(obj, ctx);
  }
  if (FindField(obj, "items") != nullptr ||
      FindField(obj, "prefixItems") != nullptr) {
    return RenderArrayType(obj, ctx);
  }
  return "unknown";
}

std::string RenderReturnType(const ToolDeclarationInput& tool,
                             std::size_t max_chars) {
  if (tool.return_type_override.has_value() &&
      !tool.return_type_override->empty()) {
    return *tool.return_type_override;
  }
  if (tool.output_schema_json.has_value() &&
      !pike::TrimAscii(*tool.output_schema_json).empty()) {
    return RenderJsonSchemaAsTypeScript(*tool.output_schema_json, max_chars);
  }
  return "string";
}

std::string RenderMemberBlock(const ToolDeclarationInput& tool,
                              std::size_t input_max_chars) {
  std::string out = FormatDocComment(tool.description, kIndent);
  if (!tool.raw_name.empty() && !tool.js_name.empty() &&
      tool.raw_name != tool.js_name) {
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
  const auto parsed = pike::json::Parse(schema_json);
  if (!parsed.has_value()) {
    return "unknown";
  }
  const pike::json::Value& root = *parsed;

  auto attempt = [&](bool include_tags, bool include_descriptions) {
    SchemaRenderContext ctx{
        .root = &root,
        .max_ref_expansions = max_ref_expansions,
        .include_tags = include_tags,
        .include_descriptions = include_descriptions,
    };
    return RenderSchemaNode(root, ctx);
  };

  std::string full = attempt(/*include_tags=*/true,
                             /*include_descriptions=*/true);
  if (max_chars == 0U || full.size() <= max_chars) {
    return full;
  }
  std::string untagged = attempt(/*include_tags=*/false,
                                 /*include_descriptions=*/true);
  if (untagged.size() <= max_chars) {
    return untagged;
  }
  std::string bare = attempt(/*include_tags=*/false,
                             /*include_descriptions=*/false);
  if (bare.size() <= max_chars) {
    return bare;
  }
  return "unknown";
}

std::string RenderToolSignature(const ToolDeclarationInput& tool,
                                std::size_t input_max_chars) {
  const std::string ident = !tool.js_name.empty()
                                ? tool.js_name
                                : NormalizeCodemodeIdentifier(tool.raw_name);
  const std::string input = pike::TrimAscii(tool.input_schema_json).empty()
                                ? std::string{"unknown"}
                                : RenderJsonSchemaAsTypeScript(
                                      tool.input_schema_json, input_max_chars);
  const std::string ret = RenderReturnType(tool, input_max_chars);
  return ident + "(args: " + input + "): Promise<" + ret + ">;";
}

std::string RenderToolDescription(const ToolDeclarationInput& tool,
                                  std::size_t input_max_chars) {
  std::string out;
  if (!tool.namespace_name.empty()) {
    out += "// namespace: " + tool.namespace_name + " (" +
           (tool.is_deferred ? "deferred" : "direct") +
           (tool.read_only ? ", read_only" : "") + ")\n";
  }
  out += "declare const tools: {\n";
  out += RenderMemberBlock(tool, input_max_chars);
  out += "};";
  return out;
}

std::string RenderNamespaceDescription(
    const NamespaceDeclarationInfo& ns,
    std::span<const ToolDeclarationInput> tools, std::size_t max_chars) {
  std::string header = "// namespace: " + ns.name + " (" +
                       std::to_string(tools.size()) +
                       (tools.size() == 1U ? " tool)\n" : " tools)\n");
  if (!pike::TrimAscii(ns.description).empty()) {
    for (const std::string& line : SplitTrimmedLines(ns.description)) {
      header += "// " + line + "\n";
    }
  }
  if (!pike::TrimAscii(ns.instructions).empty()) {
    header += "// instructions:\n";
    for (const std::string& line : SplitTrimmedLines(ns.instructions)) {
      header += "//   " + line + "\n";
    }
  }

  std::string out = header;
  out += "declare const tools: {\n";
  std::size_t omitted = 0U;
  for (std::size_t i = 0U; i < tools.size(); ++i) {
    const std::size_t per_tool_budget =
        max_chars > 0U
            ? std::min<std::size_t>(kDefaultInputSchemaMaxChars, max_chars / 2U)
            : kDefaultInputSchemaMaxChars;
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
    std::span<const ToolDeclarationInput> direct_tools,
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
    if (direct_tools[i].is_deferred) {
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
        if (!direct_tools[j].is_deferred) {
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
