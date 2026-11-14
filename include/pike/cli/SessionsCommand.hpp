#pragma once

namespace pike::cli {

// `pike sessions`: lists persisted sessions from the SQLite WAL journal.
// Returns the process exit code (0 on success, 2 on configuration/storage
// failure).
int RunSessionsCommand();

}  // namespace pike::cli
