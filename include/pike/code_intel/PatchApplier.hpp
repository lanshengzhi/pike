#pragma once

#include "pike/support/Result.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace pike::code_intel {

struct PatchApplyResult {
  std::vector<std::string> added_files{};
  std::vector<std::string> modified_files{};
  std::vector<std::string> deleted_files{};
  std::vector<std::string> touched_paths{};
  std::string summary{};
};

class PatchApplier {
 public:
  // Extracts all raw file paths referenced by `*** Add File:`, `*** Update
  // File:`,
  // `*** Move to:`, and `*** Delete File:` headers without touching disk.
  [[nodiscard]] static Result<std::vector<std::string>> ExtractTargetPaths(
      std::string_view patch_text);

  // Validates all hunks and regular-file/inode invariants in memory before
  // atomically committing changes to disk.
  [[nodiscard]] static Result<PatchApplyResult> Apply(
      std::string_view patch_text, const std::string& workspace_root);
};

}  // namespace pike::code_intel
