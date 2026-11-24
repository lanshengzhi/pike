#pragma once

#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pike::code_intel {

enum class SymbolKind : std::uint8_t {
  kNamespace = 0,
  kClass,
  kStruct,
  kEnum,
  kFunction,
  kMethod,
  kInterface,
  kTypeAlias,
};

[[nodiscard]] std::string_view SymbolKindToString(SymbolKind kind) noexcept;

struct SymbolEntry {
  SymbolKind kind{SymbolKind::kFunction};
  std::string name{};
  std::string qualified_name{};
  std::string signature{};
  std::uint32_t start_line{1};  // 1-based inclusive
  std::uint32_t end_line{1};    // 1-based inclusive
};

struct FileOutline {
  std::string relative_path{};
  std::vector<SymbolEntry> symbols{};
};

struct SymbolSnippet {
  SymbolEntry symbol{};
  std::string numbered_source{};
};

class SymbolIndex {
 public:
  [[nodiscard]] static bool SupportsPath(std::string_view file_path) noexcept;

  [[nodiscard]] static Result<std::vector<SymbolEntry>> ExtractFileSymbols(
      std::string_view file_path, std::string_view source);

  [[nodiscard]] static Result<std::vector<SymbolEntry>> IndexFile(
      const std::string& file_path);

  [[nodiscard]] static Result<std::vector<FileOutline>> BuildRepoOutline(
      const std::string& target_path, std::size_t max_files = 100);

  [[nodiscard]] static Result<SymbolSnippet> ReadSymbol(
      const std::string& file_path, std::string_view symbol_query);
};

}  // namespace pike::code_intel
