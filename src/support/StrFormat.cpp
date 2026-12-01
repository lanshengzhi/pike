#include "pike/support/StrFormat.hpp"

#include <array>
#include <cinttypes>
#include <cstddef>
#include <cstdio>

namespace pike {

std::string StrCat(std::initializer_list<std::string_view> parts) {
  std::size_t total = 0;
  for (const std::string_view part : parts) {
    total += part.size();
  }
  std::string out;
  out.reserve(total);
  for (const std::string_view part : parts) {
    out.append(part);
  }
  return out;
}

void StrAppend(std::string& out,
               std::initializer_list<std::string_view> parts) {
  std::size_t extra = 0;
  for (const std::string_view part : parts) {
    extra += part.size();
  }
  out.reserve(out.size() + extra);
  for (const std::string_view part : parts) {
    out.append(part);
  }
}

std::string FormatFixed1(double value) {
  std::array<char, 64> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "%.1f", value);
  if (n <= 0) {
    return "0.0";
  }
  const auto len = static_cast<std::size_t>(n);
  return std::string(buf.data(), len < buf.size() ? len : buf.size() - 1);
}

std::string FormatGeneral(double value) {
  std::array<char, 64> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "%g", value);
  if (n <= 0) {
    return "0";
  }
  const auto len = static_cast<std::size_t>(n);
  return std::string(buf.data(), len < buf.size() ? len : buf.size() - 1);
}

std::string FormatGeneral3(double value) {
  std::array<char, 64> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "%.3g", value);
  if (n <= 0) {
    return "0";
  }
  const auto len = static_cast<std::size_t>(n);
  return std::string(buf.data(), len < buf.size() ? len : buf.size() - 1);
}

std::string FormatHexPrefix(std::uint64_t value) {
  if (value == 0) {
    return "0x0";
  }
  std::array<char, 32> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "%#" PRIx64, value);
  if (n <= 0) {
    return "0x0";
  }
  const auto len = static_cast<std::size_t>(n);
  return std::string(buf.data(), len < buf.size() ? len : buf.size() - 1);
}

std::string FormatHex16(std::uint64_t value) {
  std::array<char, 32> buf{};
  const int n = std::snprintf(buf.data(), buf.size(), "%016" PRIx64, value);
  if (n <= 0) {
    return "0000000000000000";
  }
  const auto len = static_cast<std::size_t>(n);
  return std::string(buf.data(), len < buf.size() ? len : buf.size() - 1);
}

}  // namespace pike
