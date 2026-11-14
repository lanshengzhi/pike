#pragma once

namespace pike::cli {

// `pike models`: lists the configured and environment-discovered model
// endpoints from the XDG catalog. Writes the table to stdout; a hint to
// stderr when the catalog is empty. Returns the process exit code (0 on
// success, 2 on catalog configuration errors).
[[nodiscard]] int RunModelsCommand();

}  // namespace pike::cli
