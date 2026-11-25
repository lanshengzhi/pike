#pragma once

#include "pike/code_intel/SymbolIndex.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pike::code_intel::detail {

enum class LangFamily : std::uint8_t {
  kUnsupported = 0,
  kCpp,
  kPython,
  kRust,
  kGo,
  kTypeScriptJs,
};

[[nodiscard]] LangFamily ClassifyLanguage(std::string_view file_path) noexcept;
[[nodiscard]] std::vector<std::string_view> SplitLines(std::string_view source);
[[nodiscard]] std::string CollapseSignaturePreview(std::string_view raw);

[[nodiscard]] std::vector<SymbolEntry> ExtractPythonSymbols(
    std::string_view source);
[[nodiscard]] std::vector<SymbolEntry> ExtractBraceLanguageSymbols(
    std::string_view source, LangFamily family);

}  // namespace pike::code_intel::detail
