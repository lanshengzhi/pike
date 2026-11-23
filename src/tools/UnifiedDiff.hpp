#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace pike::tools::detail {

struct UnifiedDiffOptions {
  std::size_t context_lines{3};
  // Windows larger than this fall back to a bounded single replacement hunk so
  // memory and time stay strictly bounded.
  std::size_t max_window_bytes{std::size_t{4} << 20};
  // Maximum bytes emitted by the large-window fallback path (split evenly
  // across removed and added sides; 0 disables fallback output capping).
  std::size_t max_output_bytes{std::size_t{256} << 10};
  // Maximum line comparisons across the Myers divide-and-conquer search before
  // remaining regions degrade to delete-then-insert replacements.
  std::size_t work_limit{std::size_t{1} << 24};
};

// Computes a standard unified diff between `old_text` and `new_text` with
// `--- <old_label>` / `+++ <new_label>` headers and `@@ -a,b +c,d @@` hunks.
// Returns an empty string when `old_text == new_text`. Output is UTF-8
// sanitized so raw bytes from disk cannot break downstream JSON serialization.
[[nodiscard]] std::string MakeUnifiedDiff(
    std::string_view old_text, std::string_view new_text,
    std::string_view old_label, std::string_view new_label,
    const UnifiedDiffOptions& options = {});

}  // namespace pike::tools::detail
