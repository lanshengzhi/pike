#pragma once

#include <doctest/doctest.h>

#include "pike/support/Utf8.hpp"

#include <cstddef>
#include <string>
#include <string_view>

namespace pike::test {

// Independent spec literals from issue #260 / L4 Q376 and the documented
// error_message summary bound in docs/tools.md and docs/host-protocol.md.
inline constexpr std::size_t kSpecScriptErrorDiagnosticBytes =
    std::size_t{4} * 1024U;
inline constexpr std::size_t kSpecScriptErrorSummaryBytes =
    std::size_t{1} * 1024U;

inline bool IsStrictUtf8(std::string_view text) {
  for (std::size_t i = 0U; i < text.size();) {
    const auto b0 = static_cast<unsigned char>(text[i]);
    if (b0 < 0x80U) {
      ++i;
      continue;
    }
    const std::size_t len = pike::utf8::SequenceLength(b0);
    if (len < 2U || len > 4U || i + len > text.size()) {
      return false;
    }
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data() + i);
    if (!pike::utf8::IsValidSequence(bytes, len)) {
      return false;
    }
    i += len;
  }
  return true;
}

// Returns the rendered error diagnostic section of a failed Codemode tool
// result: the paragraph between the "[codemode <stop> ...]" status header and
// the next blank-line-separated section. Callers use messages without blank
// lines so the diagnostic itself contains no blank line. Returns a view so an
// unbounded pre-fix diagnostic is never copied.
inline std::string_view ExtractScriptErrorDiagnostic(std::string_view content) {
  const std::size_t header_end = content.find("\n\n");
  CHECK(header_end != std::string_view::npos);
  if (header_end == std::string_view::npos) {
    return {};
  }
  const std::size_t start = header_end + 2U;
  const std::size_t end = content.find("\n\n", start);
  if (end == std::string_view::npos) {
    return content.substr(start);
  }
  return content.substr(start, end - start);
}

// Spec contract: the public error diagnostic shares a 4 KiB UTF-8 budget, is
// cut on a character boundary, and says it was "cut" (issue #260 wording).
inline void CheckBoundedCutDiagnostic(std::string_view content) {
  const std::string preview{content.substr(0U, 120U)};
  CAPTURE(preview);
  const std::string_view diag = ExtractScriptErrorDiagnostic(content);
  const std::size_t diag_bytes = diag.size();
  CAPTURE(diag_bytes);
  CHECK(diag_bytes > 8U);
  CHECK(diag_bytes <= kSpecScriptErrorDiagnosticBytes);
  CHECK(IsStrictUtf8(diag));
  CHECK(diag.find("cut") != std::string_view::npos);
}

}  // namespace pike::test
