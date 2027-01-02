#pragma once

#include <string>
#include <string_view>

namespace pike::tools::spill {

// Resolves `<artifacts_dir>/<sanitized session_id>` when `artifacts_dir` is
// non-empty (resolved against `workspace_root` when relative); returns ""
// when `artifacts_dir` is empty. Creates nothing on disk.
[[nodiscard]] std::string ResolveSessionSpillSubdir(
    std::string_view artifacts_dir, std::string_view workspace_root,
    std::string_view session_id);

// Resolves the per-Session Output Spill directory. Non-empty `artifacts_dir`
// (resolved against `workspace_root` when relative) maps to
// `<artifacts_dir>/<sanitized session_id>`. Otherwise reuses or creates one
// private `mkdtemp` directory (`0700`) under the system temp directory per
// `fallback_spill_dir` owner. Returns empty string only when no directory can
// be resolved.
[[nodiscard]] std::string ResolveSessionSpillDir(
    std::string_view artifacts_dir, std::string_view workspace_root,
    std::string_view session_id, std::string_view fallback_prefix,
    std::string& fallback_spill_dir);

}  // namespace pike::tools::spill
