#pragma once

#include <string>

namespace pike::cli {

struct PrintOptions {
  std::string prompt{};
  // Empty means start a new session. Non-empty reloads that session's
  // persisted branched history from the SQLite WAL journal.
  std::string resume_session_id{};
  // Optional with resume_session_id: re-point the active cursor at this
  // earlier record so the next prompt starts a sibling branch.
  std::string fork_record_id{};
};

// Print-mode tracer bullet: compiles the prompt through the Context Compiler
// into an Inference Request, streams the Provider Adapter reply to stdout, and
// returns the process exit code (0 on completion; non-zero with a formatted
// diagnostic trace on stderr on failure).
int RunPrintMode(const PrintOptions& options);

}  // namespace pike::cli
