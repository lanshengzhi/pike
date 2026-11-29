#pragma once

#include "ToolWireSchemas.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::detail {

struct EditPlan {
  std::string updated{};   // exact bytes to write back (BOM re-attached)
  std::string old_text{};  // BOM-stripped content with LF line endings
  std::string new_text{};  // post-edit content in the same LF space
  std::size_t edit_count{0};
};

// Plans a multi-edit replacement against `raw_file` exactly as read from disk.
// Edits are matched against one frozen view of the file: verbatim first, then a
// fuzzy view (per-line trailing whitespace, smart quotes, dashes, special
// spaces, fullwidth forms). Fuzzy hits are widened to whole lines so untouched
// lines keep their bytes, line endings, and byte-order mark. Returns
// `kToolExecutionFailed` with agent-facing wording when an edit cannot be
// placed unambiguously, overlaps another one, or changes nothing.
[[nodiscard]] pike::Result<EditPlan> BuildEditPlan(
    std::string_view raw_file, std::span<const EditPair> edits,
    std::string_view display_path);

}  // namespace pike::tools::detail
