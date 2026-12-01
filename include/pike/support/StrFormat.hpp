#pragma once

#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

namespace pike {

// Non-templated string concatenation helpers (avoid <format> template bloat).
[[nodiscard]] std::string StrCat(std::initializer_list<std::string_view> parts);
void StrAppend(std::string& out, std::initializer_list<std::string_view> parts);

// Lightweight numeric formatters matching std::format("{:.1f}"), "{:g}",
// "{:.3g}", and "{:#x}" without pulling in libstdc++ <format>.
[[nodiscard]] std::string FormatFixed1(double value);
[[nodiscard]] std::string FormatGeneral(double value);
[[nodiscard]] std::string FormatGeneral3(double value);
[[nodiscard]] std::string FormatHexPrefix(std::uint64_t value);
[[nodiscard]] std::string FormatHex16(std::uint64_t value);

}  // namespace pike
