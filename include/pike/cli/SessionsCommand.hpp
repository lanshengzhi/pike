#pragma once

#include <string_view>

namespace pike::cli {

// `pike sessions`: lists persisted JSONL v3 sessions from the resolved session
// directory. Returns the process exit code (0 on success, 2 on
// configuration/storage failure).
int RunSessionsCommand(std::string_view session_dir = {});

}  // namespace pike::cli
