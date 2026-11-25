#include "pike/code_intel/SymbolIndex.hpp"

#include "SymbolScanners.hpp"

#include <tree_sitter/api.h>

#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

extern "C" const TSLanguage* tree_sitter_cpp();

namespace pike::code_intel {

std::size_t SymbolCacheKeyHash::operator()(
    const SymbolCacheKey& key) const noexcept {
  std::size_t h = std::hash<std::string>{}(key.canonical_path);
  h ^= std::hash<std::int64_t>{}(key.mtime_ns) + 0x9e3779b97f4a7c15ULL +
       (h << 6U) + (h >> 2U);
  h ^= std::hash<std::uint64_t>{}(key.file_size) + 0x9e3779b97f4a7c15ULL +
       (h << 6U) + (h >> 2U);
  return h;
}

SymbolCache::SymbolCache(std::size_t max_entries) noexcept
    : max_entries_(std::max<std::size_t>(1, max_entries)) {}

std::optional<std::vector<SymbolEntry>> SymbolCache::Lookup(
    const SymbolCacheKey& key) {
  const auto it = entries_.find(key);
  if (it != entries_.end()) {
    ++hits_;
    return it->second;
  }
  ++misses_;
  return std::nullopt;
}

void SymbolCache::Store(SymbolCacheKey key, std::vector<SymbolEntry> symbols) {
  if (const auto existing = entries_.find(key); existing != entries_.end()) {
    existing->second = std::move(symbols);
    return;
  }

  // Drop stale entry for the same canonical path when mtime/size changed.
  if (const auto prev = latest_by_path_.find(key.canonical_path);
      prev != latest_by_path_.end()) {
    entries_.erase(prev->second);
    latest_by_path_.erase(prev);
  }

  while (entries_.size() >= max_entries_ && !order_.empty()) {
    const SymbolCacheKey oldest = std::move(order_.front());
    order_.pop_front();
    if (const auto lp = latest_by_path_.find(oldest.canonical_path);
        lp != latest_by_path_.end() && lp->second == oldest) {
      latest_by_path_.erase(lp);
    }
    entries_.erase(oldest);
  }

  latest_by_path_[key.canonical_path] = key;
  order_.push_back(key);
  entries_.emplace(std::move(key), std::move(symbols));
}

void SymbolCache::MergeFrom(const SymbolCache& other) {
  for (const SymbolCacheKey& key : other.order_) {
    const auto it = other.entries_.find(key);
    if (it != other.entries_.end()) {
      Store(key, it->second);
    }
  }
}

void SymbolCache::Clear() noexcept {
  entries_.clear();
  order_.clear();
  latest_by_path_.clear();
  hits_ = 0;
  misses_ = 0;
}

namespace {

namespace fs = std::filesystem;

SymbolCache& DefaultThreadCache() noexcept {
  thread_local SymbolCache cache{};
  return cache;
}

std::optional<SymbolCacheKey> BuildFileCacheKey(const std::string& file_path) {
  char resolved[PATH_MAX];
  if (::realpath(file_path.c_str(), resolved) == nullptr) {
    return std::nullopt;
  }
  struct stat st{};
  if (::stat(resolved, &st) != 0 || !S_ISREG(st.st_mode)) {
    return std::nullopt;
  }
  const std::int64_t mtime_ns =
      static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1'000'000'000LL +
      static_cast<std::int64_t>(st.st_mtim.tv_nsec);
  return SymbolCacheKey{
      .canonical_path = std::string{resolved},
      .mtime_ns = mtime_ns,
      .file_size = static_cast<std::uint64_t>(st.st_size),
  };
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

std::string ExtractNodeText(TSNode node, std::string_view source) {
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

// ---- Tree-sitter C++ extractor ----------------------------------------------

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
      type == "operator_name" || type == "qualified_identifier" ||
      type == "template_function") {
    info.raw_name =
        detail::CollapseSignaturePreview(ExtractNodeText(node, source));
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
  entry.signature =
      detail::CollapseSignaturePreview(ExtractNodeText(span_node, source));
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
    const std::string ns_name = ts_node_is_null(name_node)
                                    ? std::string{}
                                    : detail::CollapseSignaturePreview(
                                          ExtractNodeText(name_node, source));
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
          detail::CollapseSignaturePreview(ExtractNodeText(name_node, source));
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
      EmitCppSymbol(
          SymbolKind::kEnum,
          detail::CollapseSignaturePreview(ExtractNodeText(name_node, source)),
          outer_span, source, state, out);
    }
    return;
  }

  if (type == "alias_declaration") {
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(name_node)) {
      EmitCppSymbol(
          SymbolKind::kTypeAlias,
          detail::CollapseSignaturePreview(ExtractNodeText(name_node, source)),
          outer_span, source, state, out);
    }
    return;
  }

  if (type == "function_definition" || type == "declaration" ||
      type == "field_declaration") {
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

// ---- Directory / .gitignore filtering ---------------------------------------

bool ShouldSkipDirName(std::string_view name) noexcept {
  return name.empty() || name.starts_with('.') || name == "build" ||
         name == "out" || name == ".cache" || name == ".venv" ||
         name == "venv" || name == "node_modules" || name == "target" ||
         name == "dist" || name == "__pycache__" || name == "vendor" ||
         name.starts_with("cmake-build-");
}

bool MatchSimpleIgnoreGlob(std::string_view pattern,
                           std::string_view text) noexcept {
  std::size_t p = 0;
  std::size_t t = 0;
  std::size_t star_p = std::string_view::npos;
  std::size_t star_t = 0;
  bool double_star = false;

  while (t < text.size()) {
    if (p < pattern.size() &&
        ((pattern[p] == '?' && text[t] != '/') || pattern[p] == text[t])) {
      ++p;
      ++t;
      continue;
    }
    if (p < pattern.size() && pattern[p] == '*') {
      double_star = (p + 1 < pattern.size() && pattern[p + 1] == '*');
      while (p < pattern.size() && pattern[p] == '*') {
        ++p;
      }
      if (double_star && p < pattern.size() && pattern[p] == '/') {
        ++p;
      }
      star_p = p;
      star_t = t;
      continue;
    }
    if (star_p != std::string_view::npos &&
        (double_star || text[star_t] != '/')) {
      ++star_t;
      t = star_t;
      p = star_p;
      continue;
    }
    return false;
  }
  while (p < pattern.size() && pattern[p] == '*') {
    ++p;
  }
  return p == pattern.size();
}

struct GitIgnoreRule {
  std::string pattern{};
  bool negated{false};
  bool dir_only{false};
  bool anchored{false};
};

std::vector<GitIgnoreRule> LoadRootGitIgnore(const fs::path& root) {
  std::vector<GitIgnoreRule> rules;
  std::error_code ec;
  const fs::path ignore_path = root / ".gitignore";
  if (!fs::is_regular_file(ignore_path, ec) || ec) {
    return rules;
  }
  auto content = ReadFileBytes(ignore_path.string());
  if (!content.has_value()) {
    return rules;
  }
  for (std::string_view line : detail::SplitLines(*content)) {
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) {
      line.remove_suffix(1);
    }
    if (line.empty() || line.starts_with('#')) {
      continue;
    }
    GitIgnoreRule rule{};
    if (line.starts_with('!')) {
      rule.negated = true;
      line.remove_prefix(1);
    }
    if (line.ends_with('/')) {
      rule.dir_only = true;
      line.remove_suffix(1);
    }
    if (line.starts_with('/')) {
      rule.anchored = true;
      line.remove_prefix(1);
    } else if (line.find('/') != std::string_view::npos) {
      rule.anchored = true;
    }
    if (!line.empty()) {
      rule.pattern = std::string{line};
      rules.push_back(std::move(rule));
    }
  }
  return rules;
}

bool MatchesGitIgnore(const std::vector<GitIgnoreRule>& rules,
                      std::string_view rel_path, std::string_view filename,
                      bool is_dir) noexcept {
  bool ignored = false;
  for (const GitIgnoreRule& rule : rules) {
    if (rule.dir_only && !is_dir) {
      continue;
    }
    const bool matched = rule.anchored
                             ? MatchSimpleIgnoreGlob(rule.pattern, rel_path)
                             : (MatchSimpleIgnoreGlob(rule.pattern, filename) ||
                                MatchSimpleIgnoreGlob(rule.pattern, rel_path));
    if (matched) {
      ignored = !rule.negated;
    }
  }
  return ignored;
}

std::string NormalizeSymbolSeparator(std::string_view qname) {
  std::string out;
  out.reserve(qname.size());
  for (std::size_t i = 0; i < qname.size(); ++i) {
    if (qname[i] == ':' && i + 1 < qname.size() && qname[i + 1] == ':') {
      out.push_back('.');
      ++i;
    } else {
      out.push_back(qname[i]);
    }
  }
  return out;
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
  return detail::ClassifyLanguage(file_path) !=
         detail::LangFamily::kUnsupported;
}

void SymbolIndex::ClearDefaultCache() noexcept { DefaultThreadCache().Clear(); }

Result<std::vector<SymbolEntry>> SymbolIndex::ExtractFileSymbols(
    std::string_view file_path, std::string_view source) {
  const detail::LangFamily lang = detail::ClassifyLanguage(file_path);
  switch (lang) {
    case detail::LangFamily::kCpp:
      return ExtractCppSymbols(source);
    case detail::LangFamily::kPython:
      return detail::ExtractPythonSymbols(source);
    case detail::LangFamily::kRust:
    case detail::LangFamily::kGo:
    case detail::LangFamily::kTypeScriptJs:
      return detail::ExtractBraceLanguageSymbols(source, lang);
    case detail::LangFamily::kUnsupported:
      return Fail(ErrorCode::kInvalidArgument,
                  "Unsupported language extension for SymbolIndex: '" +
                      std::string{file_path} + "'");
  }
  return std::vector<SymbolEntry>{};
}

Result<std::vector<SymbolEntry>> SymbolIndex::IndexFile(
    const std::string& file_path, SymbolCache* cache) {
  if (!SupportsPath(file_path)) {
    return Fail(
        ErrorCode::kInvalidArgument,
        "Unsupported language extension for SymbolIndex: '" + file_path + "'");
  }
  SymbolCache& active_cache = cache != nullptr ? *cache : DefaultThreadCache();
  const auto cache_key = BuildFileCacheKey(file_path);
  if (cache_key.has_value()) {
    if (auto cached = active_cache.Lookup(*cache_key); cached.has_value()) {
      return std::move(*cached);
    }
  }

  PIKE_ASSIGN_OR_RETURN(const std::string content, ReadFileBytes(file_path));
  PIKE_ASSIGN_OR_RETURN(auto extracted, ExtractFileSymbols(file_path, content));
  if (cache_key.has_value()) {
    active_cache.Store(*cache_key, extracted);
  }
  return extracted;
}

Result<std::vector<FileOutline>> SymbolIndex::BuildRepoOutline(
    const std::string& target_path, std::size_t max_files, SymbolCache* cache) {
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
    PIKE_ASSIGN_OR_RETURN(auto syms, IndexFile(root.string(), cache));
    std::vector<FileOutline> single;
    single.push_back(FileOutline{
        .relative_path = root.filename().generic_string(),
        .symbols = std::move(syms),
    });
    return single;
  }

  const std::vector<GitIgnoreRule> ignore_rules = LoadRootGitIgnore(root);

  std::vector<fs::path> candidates;
  fs::recursive_directory_iterator it{
      root, fs::directory_options::skip_permission_denied, ec};
  const fs::recursive_directory_iterator end{};
  for (; !ec && it != end; it.increment(ec)) {
    const fs::path cur = it->path();
    const std::string fname = cur.filename().string();
    const bool is_dir = it->is_directory(ec);
    if (is_dir && ShouldSkipDirName(fname)) {
      it.disable_recursion_pending();
      continue;
    }
    if (!ignore_rules.empty()) {
      std::error_code rel_ec;
      const fs::path rel = fs::relative(cur, root, rel_ec);
      if (!rel_ec && !rel.empty() &&
          MatchesGitIgnore(ignore_rules, rel.generic_string(), fname, is_dir)) {
        if (is_dir) {
          it.disable_recursion_pending();
        }
        continue;
      }
    }
    if (is_dir) {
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
    auto syms = IndexFile(file.string(), cache);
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
                                              std::string_view symbol_query,
                                              SymbolCache* cache) {
  if (symbol_query.empty()) {
    return Fail(ErrorCode::kInvalidArgument, "Symbol query must not be empty");
  }
  PIKE_ASSIGN_OR_RETURN(const std::string source, ReadFileBytes(file_path));

  SymbolCache& active_cache = cache != nullptr ? *cache : DefaultThreadCache();
  std::vector<SymbolEntry> symbols;
  const auto cache_key = BuildFileCacheKey(file_path);
  if (cache_key.has_value()) {
    if (auto cached = active_cache.Lookup(*cache_key); cached.has_value()) {
      symbols = std::move(*cached);
    }
  }
  if (symbols.empty()) {
    PIKE_ASSIGN_OR_RETURN(symbols, ExtractFileSymbols(file_path, source));
    if (cache_key.has_value()) {
      active_cache.Store(*cache_key, symbols);
    }
  }

  const std::string normalized_query = NormalizeSymbolSeparator(symbol_query);
  const SymbolEntry* best = nullptr;
  int best_rank = -1;
  std::uint32_t best_span = 0;

  for (const SymbolEntry& sym : symbols) {
    int rank = -1;
    if (sym.qualified_name == symbol_query) {
      rank = 4;
    } else if (NormalizeSymbolSeparator(sym.qualified_name) ==
               normalized_query) {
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

  const auto lines = detail::SplitLines(source);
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
