#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace pike {

inline constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";

[[nodiscard]] constexpr bool IsAsciiSpace(unsigned char ch) noexcept {
  return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' ||
         ch == '\v';
}

[[nodiscard]] constexpr bool IsAsciiSpace(char ch) noexcept {
  return IsAsciiSpace(static_cast<unsigned char>(ch));
}

[[nodiscard]] constexpr std::string_view TrimAscii(
    std::string_view sv) noexcept {
  std::size_t start = 0;
  while (start < sv.size() && IsAsciiSpace(sv[start])) {
    ++start;
  }
  std::size_t end = sv.size();
  while (end > start && IsAsciiSpace(sv[end - 1])) {
    --end;
  }
  return sv.substr(start, end - start);
}

[[nodiscard]] constexpr bool HasNonWhitespace(std::string_view sv) noexcept {
  return !TrimAscii(sv).empty();
}

[[nodiscard]] constexpr char ToLowerAsciiChar(char ch) noexcept {
  return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
}

[[nodiscard]] inline std::string ToLowerAscii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (const char ch : sv) {
    out.push_back(ToLowerAsciiChar(ch));
  }
  return out;
}

[[nodiscard]] constexpr bool EqualsIgnoreCaseAscii(
    std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (ToLowerAsciiChar(a[i]) != ToLowerAsciiChar(b[i])) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] constexpr std::string_view StripUtf8BomView(
    std::string_view sv) noexcept {
  if (sv.starts_with(kUtf8Bom)) {
    sv.remove_prefix(kUtf8Bom.size());
  }
  return sv;
}

[[nodiscard]] constexpr int HexDigitValue(char ch) noexcept {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
  if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
  return -1;
}

// Counts '\n' bytes in [data, data + len) using SSE2 when available.
[[nodiscard]] std::uint64_t CountNewlinesFast(const char* data,
                                              std::size_t len) noexcept;

[[nodiscard]] inline std::uint64_t CountNewlinesFast(
    std::string_view sv) noexcept {
  return CountNewlinesFast(sv.data(), sv.size());
}

}  // namespace pike
