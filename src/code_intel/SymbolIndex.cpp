#include "pike/code_intel/SymbolIndex.hpp"

#include <tree_sitter/api.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

extern "C" const TSLanguage* tree_sitter_cpp();

namespace pike::code_intel {
namespace {

namespace fs = std::filesystem;

enum class LangFamily : std::uint8_t {
  kUnsupported = 0,
  kCpp,
  kPython,
  kRust,
  kGo,
  kTypeScriptJs,
};

LangFamily ClassifyLanguage(std::string_view file_path) noexcept {
  const auto slash = file_path.find_last_of('/');
  const std::string_view base =
      slash == std::string_view::npos ? file_path : file_path.substr(slash + 1);
  const auto dot = base.find_last_of('.');
  if (dot == std::string_view::npos) {
    return LangFamily::kUnsupported;
  }
  const std::string_view ext = base.substr(dot);
  if (ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" ||
      ext == ".h" || ext == ".hh" || ext == ".hpp" || ext == ".hxx" ||
      ext == ".ipp") {
    return LangFamily::kCpp;
  }
  if (ext == ".py") {
    return LangFamily::kPython;
  }
  if (ext == ".rs") {
    return LangFamily::kRust;
  }
  if (ext == ".go") {
    return LangFamily::kGo;
  }
  if (ext == ".ts" || ext == ".tsx" || ext == ".js" || ext == ".jsx" ||
      ext == ".mjs") {
    return LangFamily::kTypeScriptJs;
  }
  return LangFamily::kUnsupported;
}

Result<std::string> ReadFileBytes(const std::string& path) {
  std::FILE* fp = std::fopen(path.c_str(), "rb");
  if (fp == nullptr) {
    return Fail(ErrorCode::kNotFound, "Unable to open file '" + path + "'");
  }
  std::string out;
  char buf[8192];
  while (const std::size_t n = std::fread(buf, 1, sizeof(buf), fp)) {
    out.append(buf, n);
    if (n < sizeof(buf)) {
      break;
    }
  }
  const bool bad = std::ferror(fp) != 0;
  std::fclose(fp);
  if (bad) {
    return Fail(ErrorCode::kIoError, "Error reading file '" + path + "'");
  }
  return out;
}

std::string CollapseSignaturePreview(std::string_view raw) {
  std::string out;
  out.reserve(std::min<std::size_t>(raw.size(), 140));
  bool prev_space = true;
  for (const char ch : raw) {
    if (ch == '{' || ch == ';') {
      break;
    }
    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      if (!prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
    } else {
      out.push_back(ch);
      prev_space = false;
    }
    if (out.size() >= 120) {
      out.append("...");
      break;
    }
  }
  while (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
  return out;
}

std::string SliceNode(TSNode node, std::string_view source) {
  const std::uint32_t start = ts_node_start_byte(node);
  const std::uint32_t end = ts_node_end_byte(node);
  if (start >= source.size() || end <= start) {
    return {};
  }
  const std::size_t clamped_end = std::min<std::size_t>(end, source.size());
  return std::string{source.substr(start, clamped_end - start)};
}

std::string JoinScope(const std::vector<std::string>& scopes,
                      std::string_view sep, std::string_view leaf) {
  if (scopes.empty()) {
    return std::string{leaf};
  }
  std::string out;
  for (const std::string& s : scopes) {
    if (!out.empty()) {
      out.append(sep);
    }
    out.append(s);
  }
  out.append(sep);
  out.append(leaf);
  return out;
}

struct TsGuards {
  TSParser* parser{nullptr};
  TSTree* tree{nullptr};

  TsGuards() = default;
  ~TsGuards() {
    if (tree != nullptr) {
      ts_tree_delete(tree);
    }
    if (parser != nullptr) {
      ts_parser_delete(parser);
    }
  }
  TsGuards(const TsGuards&) = delete;
  TsGuards& operator=(const TsGuards&) = delete;
  TsGuards(TsGuards&&) = delete;
  TsGuards& operator=(TsGuards&&) = delete;
};

struct DeclaratorInfo {
  bool has_function_declarator{false};
  std::string raw_name{};
};

void InspectDeclarator(TSNode node, std::string_view source,
                       DeclaratorInfo& info) {
  if (ts_node_is_null(node)) {
    return;
  }
  const std::string_view type{ts_node_type(node)};
  if (type == "function_declarator") {
    info.has_function_declarator = true;
    TSNode inner = ts_node_child_by_field_name(node, "declarator", 10);
    InspectDeclarator(inner, source, info);
    return;
  }
  if (type == "identifier" || type == "field_identifier" ||
      type == "type_identifier" || type == "destructor_name" ||
      type == "operator_name") {
    info.raw_name = CollapseSignaturePreview(SliceNode(node, source));
    return;
  }
  if (type == "qualified_identifier" || type == "template_function") {
    info.raw_name = CollapseSignaturePreview(SliceNode(node, source));
    return;
  }
  TSNode inner = ts_node_child_by_field_name(node, "declarator", 10);
  if (!ts_node_is_null(inner)) {
    InspectDeclarator(inner, source, info);
    return;
  }
  const std::uint32_t count = ts_node_named_child_count(node);
  for (std::uint32_t i = 0; i < count; ++i) {
    InspectDeclarator(ts_node_named_child(node, i), source, info);
    if (!info.raw_name.empty()) {
      return;
    }
  }
}

std::string LeafCppName(std::string_view raw_name) {
  const auto angle = raw_name.find('<');
  const std::string_view head =
      angle == std::string_view::npos ? raw_name : raw_name.substr(0, angle);
  const auto colons = head.rfind("::");
  if (colons == std::string_view::npos) {
    return std::string{raw_name};
  }
  return std::string{raw_name.substr(colons + 2)};
}

struct CppScopeState {
  std::vector<std::string> scopes{};
  int class_depth{0};
};

void EmitCppSymbol(SymbolKind kind, std::string raw_name, TSNode span_node,
                   std::string_view source, const CppScopeState& state,
                   std::vector<SymbolEntry>& out) {
  if (raw_name.empty()) {
    return;
  }
  SymbolEntry entry{};
  entry.kind = kind;
  entry.name = LeafCppName(raw_name);
  if (raw_name.find("::") != std::string::npos) {
    entry.qualified_name = JoinScope(state.scopes, "::", raw_name);
  } else {
    entry.qualified_name = JoinScope(state.scopes, "::", entry.name);
  }
  entry.signature = CollapseSignaturePreview(SliceNode(span_node, source));
  entry.start_line = ts_node_start_point(span_node).row + 1U;
  entry.end_line =
      std::max(entry.start_line, ts_node_end_point(span_node).row + 1U);
  out.push_back(std::move(entry));
}

void WalkCppNode(TSNode node, TSNode outer_span, std::string_view source,
                 CppScopeState& state, std::vector<SymbolEntry>& out) {
  if (ts_node_is_null(node)) {
    return;
  }
  const std::string_view type{ts_node_type(node)};

  if (type == "template_declaration") {
    const std::uint32_t n = ts_node_named_child_count(node);
    for (std::uint32_t i = 0; i < n; ++i) {
      TSNode child = ts_node_named_child(node, i);
      const std::string_view ctype{ts_node_type(child)};
      if (ctype != "template_parameter_list") {
        WalkCppNode(child, node, source, state, out);
      }
    }
    return;
  }

  if (type == "namespace_definition") {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    const std::string ns_name =
        ts_node_is_null(name_node)
            ? std::string{}
            : CollapseSignaturePreview(SliceNode(name_node, source));
    if (!ns_name.empty()) {
      EmitCppSymbol(SymbolKind::kNamespace, ns_name, outer_span, source, state,
                    out);
      state.scopes.push_back(ns_name);
    }
    TSNode body = ts_node_child_by_field_name(node, "body", 4);
    if (!ts_node_is_null(body)) {
      const std::uint32_t n = ts_node_named_child_count(body);
      for (std::uint32_t i = 0; i < n; ++i) {
        TSNode child = ts_node_named_child(body, i);
        WalkCppNode(child, child, source, state, out);
      }
    }
    if (!ns_name.empty()) {
      state.scopes.pop_back();
    }
    return;
  }

  if (type == "class_specifier" || type == "struct_specifier") {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    TSNode body_node = ts_node_child_by_field_name(node, "body", 4);
    if (!ts_node_is_null(name_node) && !ts_node_is_null(body_node)) {
      const std::string cls_name =
          CollapseSignaturePreview(SliceNode(name_node, source));
      const SymbolKind kind =
          type == "class_specifier" ? SymbolKind::kClass : SymbolKind::kStruct;
      EmitCppSymbol(kind, cls_name, outer_span, source, state, out);
      state.scopes.push_back(LeafCppName(cls_name));
      ++state.class_depth;
      const std::uint32_t n = ts_node_named_child_count(body_node);
      for (std::uint32_t i = 0; i < n; ++i) {
        TSNode child = ts_node_named_child(body_node, i);
        WalkCppNode(child, child, source, state, out);
      }
      --state.class_depth;
      state.scopes.pop_back();
    }
    return;
  }

  if (type == "enum_specifier") {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(name_node)) {
      EmitCppSymbol(SymbolKind::kEnum,
                    CollapseSignaturePreview(SliceNode(name_node, source)),
                    outer_span, source, state, out);
    }
    return;
  }

  if (type == "alias_declaration") {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(name_node)) {
      EmitCppSymbol(SymbolKind::kTypeAlias,
                    CollapseSignaturePreview(SliceNode(name_node, source)),
                    outer_span, source, state, out);
    }
    return;
  }

  if (type == "function_definition" || type == "declaration" ||
      type == "field_declaration") {
    if (type != "function_definition" &&
        ts_node_start_point(node).row != ts_node_start_point(outer_span).row) {
      // Keep outer template span when present.
    }
    TSNode decl = ts_node_child_by_field_name(node, "declarator", 10);
    DeclaratorInfo info{};
    InspectDeclarator(decl, source, info);
    if (info.has_function_declarator && !info.raw_name.empty()) {
      const bool is_method = state.class_depth > 0 ||
                             info.raw_name.find("::") != std::string::npos;
      EmitCppSymbol(is_method ? SymbolKind::kMethod : SymbolKind::kFunction,
                    std::move(info.raw_name), outer_span, source, state, out);
    }
    return;
  }

  const std::uint32_t n = ts_node_named_child_count(node);
  for (std::uint32_t i = 0; i < n; ++i) {
    TSNode child = ts_node_named_child(node, i);
    WalkCppNode(child, child, source, state, out);
  }
}

Result<std::vector<SymbolEntry>> ExtractCppSymbols(std::string_view source) {
  TsGuards ts{};
  ts.parser = ts_parser_new();
  if (ts.parser == nullptr) {
    return Fail(ErrorCode::kInternal, "ts_parser_new failed");
  }
  if (!ts_parser_set_language(ts.parser, tree_sitter_cpp())) {
    return Fail(ErrorCode::kInternal,
                "ts_parser_set_language(tree_sitter_cpp) failed");
  }
  ts.tree = ts_parser_parse_string(ts.parser, nullptr, source.data(),
                                   static_cast<std::uint32_t>(source.size()));
  if (ts.tree == nullptr) {
    return Fail(ErrorCode::kParseError, "tree-sitter failed to parse C++ file");
  }

  std::vector<SymbolEntry> symbols;
  CppScopeState state{};
  TSNode root = ts_tree_root_node(ts.tree);
  WalkCppNode(root, root, source, state, symbols);
  return symbols;
}

std::vector<std::string_view> SplitLines(std::string_view source) {
  std::vector<std::string_view> lines;
  std::size_t pos = 0;
  while (pos <= source.size()) {
    const std::size_t nl = source.find('\n', pos);
    if (nl == std::string_view::npos) {
      if (pos < source.size() || lines.empty()) {
        lines.push_back(source.substr(pos));
      }
      break;
    }
    std::string_view line = source.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.push_back(line);
    pos = nl + 1;
    if (pos == source.size()) {
      break;
    }
  }
  return lines;
}

std::string ExtractIdentifierPrefix(std::string_view s) {
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  std::size_t len = 0;
  while (len < s.size()) {
    const unsigned char c = static_cast<unsigned char>(s[len]);
    if (std::isalnum(c) != 0 || c == '_') {
      ++len;
    } else {
      break;
    }
  }
  return std::string{s.substr(0, len)};
}

std::vector<SymbolEntry> ExtractPythonSymbols(std::string_view source) {
  const auto lines = SplitLines(source);
  struct OpenPySym {
    std::size_t index{0};
    std::size_t indent{0};
    bool is_class{false};
    std::string name{};
  };
  std::vector<SymbolEntry> out;
  std::vector<OpenPySym> stack;

  for (std::size_t i = 0; i < lines.size(); ++i) {
    const std::string_view raw = lines[i];
    std::size_t indent = 0;
    while (indent < raw.size() && (raw[indent] == ' ' || raw[indent] == '\t')) {
      ++indent;
    }
    const std::string_view trimmed = raw.substr(indent);
    if (trimmed.empty() || trimmed.starts_with('#')) {
      continue;
    }
    while (!stack.empty() && indent <= stack.back().indent) {
      out[stack.back().index].end_line = static_cast<std::uint32_t>(i);
      stack.pop_back();
    }

    bool is_class = false;
    std::string name;
    if (trimmed.starts_with("class ")) {
      is_class = true;
      name = ExtractIdentifierPrefix(trimmed.substr(6));
    } else if (trimmed.starts_with("def ")) {
      name = ExtractIdentifierPrefix(trimmed.substr(4));
    } else if (trimmed.starts_with("async def ")) {
      name = ExtractIdentifierPrefix(trimmed.substr(10));
    }
    if (name.empty()) {
      continue;
    }

    std::vector<std::string> class_scopes;
    for (const OpenPySym& s : stack) {
      if (s.is_class) {
        class_scopes.push_back(s.name);
      }
    }
    SymbolEntry entry{};
    entry.kind = is_class ? SymbolKind::kClass
                          : (!class_scopes.empty() ? SymbolKind::kMethod
                                                   : SymbolKind::kFunction);
    entry.name = name;
    entry.qualified_name = JoinScope(class_scopes, ".", name);
    entry.signature = CollapseSignaturePreview(trimmed);
    entry.start_line = static_cast<std::uint32_t>(i + 1U);
    entry.end_line = static_cast<std::uint32_t>(lines.size());
    const std::size_t idx = out.size();
    out.push_back(std::move(entry));
    stack.push_back(OpenPySym{
        .index = idx, .indent = indent, .is_class = is_class, .name = name});
  }
  return out;
}

std::uint32_t FindBraceBlockEndLine(const std::vector<std::string_view>& lines,
                                    std::size_t start_idx) {
  int depth = 0;
  bool seen_open = false;
  for (std::size_t i = start_idx; i < lines.size(); ++i) {
    for (const char ch : lines[i]) {
      if (ch == '{') {
        ++depth;
        seen_open = true;
      } else if (ch == '}') {
        --depth;
        if (seen_open && depth <= 0) {
          return static_cast<std::uint32_t>(i + 1U);
        }
      }
    }
    if (!seen_open && lines[i].find(';') != std::string_view::npos) {
      return static_cast<std::uint32_t>(i + 1U);
    }
  }
  return static_cast<std::uint32_t>(start_idx + 1U);
}

std::string_view StripModifiers(std::string_view s) {
  constexpr std::string_view kPrefixes[] = {
      "pub(crate) ", "pub(super) ", "pub ",   "export ", "default ",
      "async ",      "unsafe ",     "const ", "static ", "abstract ",
  };
  bool changed = true;
  while (changed) {
    changed = false;
    while (!s.empty() &&
           std::isspace(static_cast<unsigned char>(s.front())) != 0) {
      s.remove_prefix(1);
    }
    for (const std::string_view p : kPrefixes) {
      if (s.starts_with(p)) {
        s.remove_prefix(p.size());
        changed = true;
      }
    }
  }
  return s;
}

std::vector<SymbolEntry> ExtractBraceLanguageSymbols(std::string_view source,
                                                     LangFamily family) {
  const auto lines = SplitLines(source);
  std::vector<SymbolEntry> out;

  for (std::size_t i = 0; i < lines.size(); ++i) {
    std::string_view trimmed = lines[i];
    while (!trimmed.empty() &&
           std::isspace(static_cast<unsigned char>(trimmed.front())) != 0) {
      trimmed.remove_prefix(1);
    }
    if (trimmed.empty() || trimmed.starts_with("//") ||
        trimmed.starts_with("/*") || trimmed.starts_with('*')) {
      continue;
    }
    const std::string_view core = StripModifiers(trimmed);
    SymbolKind kind = SymbolKind::kFunction;
    std::string name;
    std::string qualified;

    if (family == LangFamily::kRust) {
      if (core.starts_with("fn ")) {
        kind = SymbolKind::kFunction;
        name = ExtractIdentifierPrefix(core.substr(3));
      } else if (core.starts_with("struct ")) {
        kind = SymbolKind::kStruct;
        name = ExtractIdentifierPrefix(core.substr(7));
      } else if (core.starts_with("enum ")) {
        kind = SymbolKind::kEnum;
        name = ExtractIdentifierPrefix(core.substr(5));
      } else if (core.starts_with("trait ")) {
        kind = SymbolKind::kInterface;
        name = ExtractIdentifierPrefix(core.substr(6));
      }
    } else if (family == LangFamily::kGo) {
      if (core.starts_with("func ")) {
        std::string_view rest = core.substr(5);
        if (rest.starts_with('(')) {
          const auto close = rest.find(')');
          if (close != std::string_view::npos) {
            kind = SymbolKind::kMethod;
            name = ExtractIdentifierPrefix(rest.substr(close + 1));
          }
        } else {
          kind = SymbolKind::kFunction;
          name = ExtractIdentifierPrefix(rest);
        }
      } else if (core.starts_with("type ")) {
        name = ExtractIdentifierPrefix(core.substr(5));
        kind = core.find("interface") != std::string_view::npos
                   ? SymbolKind::kInterface
                   : SymbolKind::kStruct;
      }
    } else if (family == LangFamily::kTypeScriptJs) {
      if (core.starts_with("function ")) {
        kind = SymbolKind::kFunction;
        name = ExtractIdentifierPrefix(core.substr(9));
      } else if (core.starts_with("class ")) {
        kind = SymbolKind::kClass;
        name = ExtractIdentifierPrefix(core.substr(6));
      } else if (core.starts_with("interface ")) {
        kind = SymbolKind::kInterface;
        name = ExtractIdentifierPrefix(core.substr(10));
      } else if (core.starts_with("enum ")) {
        kind = SymbolKind::kEnum;
        name = ExtractIdentifierPrefix(core.substr(5));
      } else if (core.starts_with("type ")) {
        kind = SymbolKind::kTypeAlias;
        name = ExtractIdentifierPrefix(core.substr(5));
      }
    }

    if (name.empty()) {
      continue;
    }
    SymbolEntry entry{};
    entry.kind = kind;
    entry.name = name;
    entry.qualified_name = qualified.empty() ? name : std::move(qualified);
    entry.signature = CollapseSignaturePreview(trimmed);
    entry.start_line = static_cast<std::uint32_t>(i + 1U);
    entry.end_line = FindBraceBlockEndLine(lines, i);
    out.push_back(std::move(entry));
  }
  return out;
}

bool ShouldSkipDirName(std::string_view name) noexcept {
  return name.empty() || name.starts_with('.') || name == "build" ||
         name == "node_modules" || name == "target" || name == "dist" ||
         name == "__pycache__" || name == "vendor";
}

}  // namespace

std::string_view SymbolKindToString(SymbolKind kind) noexcept {
  switch (kind) {
    case SymbolKind::kNamespace:
      return "namespace";
    case SymbolKind::kClass:
      return "class";
    case SymbolKind::kStruct:
      return "struct";
    case SymbolKind::kEnum:
      return "enum";
    case SymbolKind::kFunction:
      return "function";
    case SymbolKind::kMethod:
      return "method";
    case SymbolKind::kInterface:
      return "interface";
    case SymbolKind::kTypeAlias:
      return "type";
  }
  return "symbol";
}

bool SymbolIndex::SupportsPath(std::string_view file_path) noexcept {
  return ClassifyLanguage(file_path) != LangFamily::kUnsupported;
}

Result<std::vector<SymbolEntry>> SymbolIndex::ExtractFileSymbols(
    std::string_view file_path, std::string_view source) {
  const LangFamily lang = ClassifyLanguage(file_path);
  switch (lang) {
    case LangFamily::kCpp:
      return ExtractCppSymbols(source);
    case LangFamily::kPython:
      return ExtractPythonSymbols(source);
    case LangFamily::kRust:
    case LangFamily::kGo:
    case LangFamily::kTypeScriptJs:
      return ExtractBraceLanguageSymbols(source, lang);
    case LangFamily::kUnsupported:
      return Fail(ErrorCode::kInvalidArgument,
                  "Unsupported language extension for SymbolIndex: '" +
                      std::string{file_path} + "'");
  }
  return std::vector<SymbolEntry>{};
}

Result<std::vector<SymbolEntry>> SymbolIndex::IndexFile(
    const std::string& file_path) {
  PIKE_ASSIGN_OR_RETURN(const std::string content, ReadFileBytes(file_path));
  return ExtractFileSymbols(file_path, content);
}

Result<std::vector<FileOutline>> SymbolIndex::BuildRepoOutline(
    const std::string& target_path, std::size_t max_files) {
  if (max_files == 0) {
    max_files = 1;
  }
  std::error_code ec;
  const fs::path root{target_path};
  if (!fs::exists(root, ec) || ec) {
    return Fail(ErrorCode::kNotFound,
                "Outline path does not exist: '" + target_path + "'");
  }

  if (fs::is_regular_file(root, ec)) {
    PIKE_ASSIGN_OR_RETURN(auto syms, IndexFile(root.string()));
    std::vector<FileOutline> single;
    single.push_back(FileOutline{
        .relative_path = root.filename().generic_string(),
        .symbols = std::move(syms),
    });
    return single;
  }

  std::vector<fs::path> candidates;
  fs::recursive_directory_iterator it{
      root, fs::directory_options::skip_permission_denied, ec};
  fs::recursive_directory_iterator end{};
  for (; !ec && it != end; it.increment(ec)) {
    const fs::path cur = it->path();
    const std::string fname = cur.filename().string();
    if (it->is_directory(ec)) {
      if (ShouldSkipDirName(fname)) {
        it.disable_recursion_pending();
      }
      continue;
    }
    if (it->is_regular_file(ec) && SupportsPath(fname)) {
      candidates.push_back(cur);
    }
  }
  std::sort(candidates.begin(), candidates.end());
  if (candidates.size() > max_files) {
    candidates.resize(max_files);
  }

  std::vector<FileOutline> outlines;
  outlines.reserve(candidates.size());
  for (const fs::path& file : candidates) {
    auto syms = IndexFile(file.string());
    if (!syms.has_value()) {
      continue;
    }
    fs::path rel = fs::relative(file, root, ec);
    if (ec || rel.empty()) {
      rel = file;
    }
    outlines.push_back(FileOutline{
        .relative_path = rel.generic_string(),
        .symbols = std::move(*syms),
    });
  }
  return outlines;
}

Result<SymbolSnippet> SymbolIndex::ReadSymbol(const std::string& file_path,
                                              std::string_view symbol_query) {
  if (symbol_query.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "Symbol query must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(const std::string source, ReadFileBytes(file_path));
  PIKE_ASSIGN_OR_RETURN(const auto symbols,
                        ExtractFileSymbols(file_path, source));

  const SymbolEntry* best = nullptr;
  int best_rank = -1;
  std::uint32_t best_span = 0;

  for (const SymbolEntry& sym : symbols) {
    int rank = -1;
    if (sym.qualified_name == symbol_query) {
      rank = 3;
    } else if (sym.name == symbol_query) {
      rank = 2;
    } else if (sym.qualified_name.ends_with("::" + std::string{symbol_query}) ||
               sym.qualified_name.ends_with("." + std::string{symbol_query})) {
      rank = 1;
    }
    if (rank < 0) {
      continue;
    }
    const std::uint32_t span = sym.end_line - sym.start_line + 1U;
    if (rank > best_rank || (rank == best_rank && span > best_span)) {
      best = &sym;
      best_rank = rank;
      best_span = span;
    }
  }

  if (best == nullptr) {
    return Fail(ErrorCode::kNotFound, "Symbol '" + std::string{symbol_query} +
                                          "' not found in '" + file_path + "'");
  }

  const auto lines = SplitLines(source);
  const std::size_t start_idx =
      best->start_line > 0 ? static_cast<std::size_t>(best->start_line - 1U)
                           : 0;
  const std::size_t end_idx =
      std::min<std::size_t>(lines.size(), best->end_line);

  std::string numbered;
  for (std::size_t idx = start_idx; idx < end_idx; ++idx) {
    numbered.append(std::to_string(idx + 1U));
    numbered.append(": ");
    numbered.append(lines[idx]);
    numbered.push_back('\n');
  }

  return SymbolSnippet{
      .symbol = *best,
      .numbered_source = std::move(numbered),
  };
}

}  // namespace pike::code_intel
