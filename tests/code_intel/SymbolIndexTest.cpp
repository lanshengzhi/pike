#include <doctest/doctest.h>

#include "pike/code_intel/SymbolIndex.hpp"
#include "pike/support/EventLoop.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct IntelTempDir {
  fs::path path{};
  IntelTempDir() {
    std::error_code ec;
    path = fs::temp_directory_path(ec) /
           ("pike_sym_test_" +
            std::to_string(pike::EventLoop::Now().time_since_epoch().count()));
    (void)fs::create_directories(path, ec);
  }
  ~IntelTempDir() {
    std::error_code ec;
    (void)fs::remove_all(path, ec);
  }
  IntelTempDir(const IntelTempDir&) = delete;
  IntelTempDir& operator=(const IntelTempDir&) = delete;
  IntelTempDir(IntelTempDir&&) = delete;
  IntelTempDir& operator=(IntelTempDir&&) = delete;
};

void WriteSource(const fs::path& p, std::string_view src) {
  std::error_code ec;
  (void)fs::create_directories(p.parent_path(), ec);
  std::ofstream out{p, std::ios::binary | std::ios::trunc};
  out.write(src.data(), static_cast<std::streamsize>(src.size()));
}

const pike::code_intel::SymbolEntry* FindSym(
    const std::vector<pike::code_intel::SymbolEntry>& syms,
    std::string_view qname, pike::code_intel::SymbolKind kind) {
  for (const auto& s : syms) {
    if (s.qualified_name == qname && s.kind == kind) {
      return &s;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE(
    "SymbolIndex: real tree-sitter C++ AST symbol extraction, repo_outline, "
    "and read_symbol") {
  IntelTempDir tmp;
  const fs::path cpp_file = tmp.path / "src" / "Engine.cpp";
  WriteSource(cpp_file,
              "namespace demo {\n"
              "\n"
              "enum class Mode { kFast, kSafe };\n"
              "\n"
              "class Worker {\n"
              " public:\n"
              "  int Compute(int x) const {\n"
              "    return x * 2;\n"
              "  }\n"
              "};\n"
              "\n"
              "int HelperFree(int a, int b) {\n"
              "  return a + b;\n"
              "}\n"
              "\n"
              "}  // namespace demo\n");

  const fs::path py_file = tmp.path / "scripts" / "tool.py";
  WriteSource(py_file,
              "class Runner:\n"
              "    def execute(self, cmd):\n"
              "        return cmd\n"
              "\n"
              "def top_helper():\n"
              "    return 42\n");

  auto cpp_syms = pike::code_intel::SymbolIndex::IndexFile(cpp_file.string());
  REQUIRE(cpp_syms.has_value());

  CHECK(FindSym(*cpp_syms, "demo", pike::code_intel::SymbolKind::kNamespace) !=
        nullptr);
  CHECK(FindSym(*cpp_syms, "demo::Mode", pike::code_intel::SymbolKind::kEnum) !=
        nullptr);
  CHECK(FindSym(*cpp_syms, "demo::Worker",
                pike::code_intel::SymbolKind::kClass) != nullptr);
  CHECK(FindSym(*cpp_syms, "demo::Worker::Compute",
                pike::code_intel::SymbolKind::kMethod) != nullptr);
  CHECK(FindSym(*cpp_syms, "demo::HelperFree",
                pike::code_intel::SymbolKind::kFunction) != nullptr);

  auto snippet = pike::code_intel::SymbolIndex::ReadSymbol(
      cpp_file.string(), "demo::Worker::Compute");
  REQUIRE(snippet.has_value());
  CHECK(snippet->symbol.start_line == 7);
  CHECK(snippet->symbol.end_line == 9);
  CHECK(snippet->numbered_source.find("7:   int Compute(int x) const {") !=
        std::string::npos);
  CHECK(snippet->numbered_source.find("8:     return x * 2;") !=
        std::string::npos);
  CHECK(snippet->numbered_source.find("HelperFree") == std::string::npos);

  auto outline =
      pike::code_intel::SymbolIndex::BuildRepoOutline(tmp.path.string(), 20);
  REQUIRE(outline.has_value());
  CHECK(outline->size() == 2);
}

TEST_CASE(
    "SymbolIndex: Rust impl blocks, raw strings, lifetimes, and nested block "
    "comments keep exact end_line") {
  constexpr std::string_view kRustSrc =
      "/* outer /* nested fn ignored() { */ still comment */\n"
      "pub struct Engine {\n"
      "    name: String,\n"
      "}\n"
      "\n"
      "impl<'a> Engine {\n"
      "    pub fn new(label: &'a str) -> Self {\n"
      "        let brace_str = \"unbalanced {{{ in string\";\n"
      "        let raw = r#\"multiline raw {\n"
      "fn not_a_symbol() {\n"
      "still raw {{{\"#;\n"
      "        let ch = '{';\n"
      "        Self { name: format!(\"{}{}{}\", label, brace_str, raw) }\n"
      "    }\n"
      "}\n"
      "\n"
      "impl std::fmt::Display for crate::Engine {\n"
      "    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result "
      "{\n"
      "        // trailing comment brace {\n"
      "        write!(f, \"{}\", self.name)\n"
      "    }\n"
      "}\n"
      "\n"
      "pub async fn free_fn() -> usize {\n"
      "    1\n"
      "}\n";

  auto syms =
      pike::code_intel::SymbolIndex::ExtractFileSymbols("lib.rs", kRustSrc);
  REQUIRE(syms.has_value());

  CHECK(FindSym(*syms, "ignored", pike::code_intel::SymbolKind::kFunction) ==
        nullptr);
  CHECK(FindSym(*syms, "not_a_symbol",
                pike::code_intel::SymbolKind::kFunction) == nullptr);

  const auto* st =
      FindSym(*syms, "Engine", pike::code_intel::SymbolKind::kStruct);
  REQUIRE(st != nullptr);
  CHECK(st->start_line == 2);
  CHECK(st->end_line == 4);

  const auto* new_method =
      FindSym(*syms, "Engine::new", pike::code_intel::SymbolKind::kMethod);
  REQUIRE(new_method != nullptr);
  CHECK(new_method->name == "new");
  CHECK(new_method->start_line == 7);
  CHECK(new_method->end_line == 14);

  const auto* fmt_method =
      FindSym(*syms, "Engine::fmt", pike::code_intel::SymbolKind::kMethod);
  REQUIRE(fmt_method != nullptr);
  CHECK(fmt_method->start_line == 18);
  CHECK(fmt_method->end_line == 21);

  const auto* free_fn =
      FindSym(*syms, "free_fn", pike::code_intel::SymbolKind::kFunction);
  REQUIRE(free_fn != nullptr);
  CHECK(free_fn->start_line == 24);
  CHECK(free_fn->end_line == 26);
}

TEST_CASE(
    "SymbolIndex: TypeScript/JavaScript arrow functions, class methods, "
    "template strings, and Go raw strings") {
  constexpr std::string_view kTsSrc =
      "export interface Config {\n"
      "  host: string;\n"
      "}\n"
      "\n"
      "export const buildUrl = async (\n"
      "  cfg: Config,\n"
      "  path: string = \"{\",\n"
      "): Promise<string> => {\n"
      "  const tpl = `https://${cfg.host}/${path.replace(/}/g, '')} {raw`;\n"
      "  return tpl;\n"
      "};\n"
      "\n"
      "let addOne = (x: number): number => x + 1;\n"
      "const plainConst = { nested: () => 42 };\n"
      "\n"
      "export class Client {\n"
      "  constructor(private readonly base: string) {\n"
      "    const s = '{';\n"
      "  }\n"
      "\n"
      "  public async request<T>(route: string): Promise<T> {\n"
      "    /* comment { */\n"
      "    return JSON.parse(\"{}\") as T;\n"
      "  }\n"
      "\n"
      "  readonly ping = async (): Promise<boolean> => {\n"
      "    return true;\n"
      "  };\n"
      "}\n";

  auto ts_syms =
      pike::code_intel::SymbolIndex::ExtractFileSymbols("client.ts", kTsSrc);
  REQUIRE(ts_syms.has_value());

  CHECK(FindSym(*ts_syms, "Config", pike::code_intel::SymbolKind::kInterface) !=
        nullptr);

  const auto* arrow_block =
      FindSym(*ts_syms, "buildUrl", pike::code_intel::SymbolKind::kFunction);
  REQUIRE(arrow_block != nullptr);
  CHECK(arrow_block->start_line == 5);
  CHECK(arrow_block->end_line == 11);

  const auto* arrow_expr =
      FindSym(*ts_syms, "addOne", pike::code_intel::SymbolKind::kFunction);
  REQUIRE(arrow_expr != nullptr);
  CHECK(arrow_expr->start_line == 13);
  CHECK(arrow_expr->end_line == 13);

  CHECK(FindSym(*ts_syms, "plainConst",
                pike::code_intel::SymbolKind::kFunction) == nullptr);

  const auto* cls =
      FindSym(*ts_syms, "Client", pike::code_intel::SymbolKind::kClass);
  REQUIRE(cls != nullptr);
  CHECK(cls->start_line == 16);
  CHECK(cls->end_line == 29);

  const auto* ctor = FindSym(*ts_syms, "Client.constructor",
                             pike::code_intel::SymbolKind::kMethod);
  REQUIRE(ctor != nullptr);
  CHECK(ctor->start_line == 17);
  CHECK(ctor->end_line == 19);

  const auto* req = FindSym(*ts_syms, "Client.request",
                            pike::code_intel::SymbolKind::kMethod);
  REQUIRE(req != nullptr);
  CHECK(req->start_line == 21);
  CHECK(req->end_line == 24);

  const auto* ping =
      FindSym(*ts_syms, "Client.ping", pike::code_intel::SymbolKind::kMethod);
  REQUIRE(ping != nullptr);
  CHECK(ping->start_line == 26);
  CHECK(ping->end_line == 28);

  constexpr std::string_view kGoSrc =
      "package srv\n"
      "type Server struct {\n"
      "    addr string\n"
      "}\n"
      "func (s *Server) Start() error {\n"
      "    raw := `unbalanced {\n"
      "{\n"
      "still raw`\n"
      "    return nil\n"
      "}\n";
  auto go_syms =
      pike::code_intel::SymbolIndex::ExtractFileSymbols("srv.go", kGoSrc);
  REQUIRE(go_syms.has_value());
  const auto* start_m =
      FindSym(*go_syms, "Server.Start", pike::code_intel::SymbolKind::kMethod);
  REQUIRE(start_m != nullptr);
  CHECK(start_m->start_line == 5);
  CHECK(start_m->end_line == 10);
}

TEST_CASE(
    "SymbolIndex: Python multiline signatures and triple-quoted strings do not "
    "corrupt indentation scopes") {
  constexpr std::string_view kPySrc =
      "class Service(\n"
      "    BaseService,\n"
      "):\n"
      "    async def query(\n"
      "        self,\n"
      "        sql: str = \") :\",\n"
      "        limit: int = 10,\n"
      "    ) -> list[str]:\n"
      "        payload = \"\"\"\n"
      "SELECT *\n"
      "def fake_symbol_in_triple_quote():\n"
      "    pass\n"
      "\"\"\"\n"
      "        return [payload]\n"
      "\n"
      "    def second(self):\n"
      "        return '''\n"
      "unindented single triple quote\n"
      "'''\n";

  auto syms =
      pike::code_intel::SymbolIndex::ExtractFileSymbols("svc.py", kPySrc);
  REQUIRE(syms.has_value());

  CHECK(FindSym(*syms, "fake_symbol_in_triple_quote",
                pike::code_intel::SymbolKind::kFunction) == nullptr);

  const auto* svc =
      FindSym(*syms, "Service", pike::code_intel::SymbolKind::kClass);
  REQUIRE(svc != nullptr);
  CHECK(svc->start_line == 1);
  CHECK(svc->end_line == 19);

  const auto* query_m =
      FindSym(*syms, "Service.query", pike::code_intel::SymbolKind::kMethod);
  REQUIRE(query_m != nullptr);
  CHECK(query_m->start_line == 4);
  CHECK(query_m->end_line == 14);
  CHECK(query_m->signature.find("limit: int = 10") != std::string::npos);

  const auto* second_m =
      FindSym(*syms, "Service.second", pike::code_intel::SymbolKind::kMethod);
  REQUIRE(second_m != nullptr);
  CHECK(second_m->start_line == 16);
  CHECK(second_m->end_line == 19);
}

TEST_CASE(
    "SymbolIndex: SymbolCache hits on unchanged files, invalidates on edit, "
    "and BuildRepoOutline skips build/venv/.gitignore directories") {
  IntelTempDir tmp;
  const fs::path good = tmp.path / "src" / "main.rs";
  WriteSource(good, "pub fn real_entry() {}\n");

  // Ignored directories: common build/env dirs + custom .gitignore rule.
  WriteSource(tmp.path / "out" / "gen.rs", "pub fn ignored_out() {}\n");
  WriteSource(tmp.path / "venv" / "pkg.py", "def ignored_venv():\n    pass\n");
  WriteSource(tmp.path / ".venv" / "pkg.py",
              "def ignored_dot_venv():\n    pass\n");
  WriteSource(tmp.path / ".cache" / "c.cpp", "void ignored_cache() {}\n");
  WriteSource(tmp.path / "generated" / "proto.ts",
              "export function ignoredProto() {}\n");
  WriteSource(tmp.path / ".gitignore", "generated/\n");

  pike::code_intel::SymbolCache cache;
  auto outline1 = pike::code_intel::SymbolIndex::BuildRepoOutline(
      tmp.path.string(), 50, &cache);
  REQUIRE(outline1.has_value());
  REQUIRE(outline1->size() == 1);
  CHECK((*outline1)[0].relative_path == "src/main.rs");
  CHECK(cache.Misses() == 1);
  CHECK(cache.Hits() == 0);

  // Second outline hits cache without re-parsing.
  auto outline2 = pike::code_intel::SymbolIndex::BuildRepoOutline(
      tmp.path.string(), 50, &cache);
  REQUIRE(outline2.has_value());
  REQUIRE(outline2->size() == 1);
  CHECK(cache.Hits() == 1);

  // Modifying file size/content invalidates cache key automatically.
  WriteSource(good, "pub fn real_entry() {}\npub fn added_fn() -> i32 { 7 }\n");
  auto syms_updated =
      pike::code_intel::SymbolIndex::IndexFile(good.string(), &cache);
  REQUIRE(syms_updated.has_value());
  CHECK(syms_updated->size() == 2);
  CHECK(cache.Misses() == 2);
}
