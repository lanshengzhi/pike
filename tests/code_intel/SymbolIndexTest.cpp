#include <doctest/doctest.h>

#include "pike/code_intel/SymbolIndex.hpp"
#include "pike/support/EventLoop.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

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

  auto has_qual = [&](std::string_view qname,
                      pike::code_intel::SymbolKind kind) {
    return std::any_of(cpp_syms->begin(), cpp_syms->end(),
                       [&](const pike::code_intel::SymbolEntry& e) {
                         return e.qualified_name == qname && e.kind == kind;
                       });
  };
  CHECK(has_qual("demo", pike::code_intel::SymbolKind::kNamespace));
  CHECK(has_qual("demo::Mode", pike::code_intel::SymbolKind::kEnum));
  CHECK(has_qual("demo::Worker", pike::code_intel::SymbolKind::kClass));
  CHECK(
      has_qual("demo::Worker::Compute", pike::code_intel::SymbolKind::kMethod));
  CHECK(has_qual("demo::HelperFree", pike::code_intel::SymbolKind::kFunction));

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
