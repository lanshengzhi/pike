#pragma once

#include "pike/support/FileUtils.hpp"
#include "pike/support/Result.hpp"

#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace pike::config::workspace {

inline constexpr auto kContextCandidates = std::to_array<std::string_view>(
    {"AGENTS.override.md", "AGENTS.md", "AGENTS.MD", "CLAUDE.md", "CLAUDE.MD"});

// Actual directories, nearest first. Outside Git only the cwd is eligible.
[[nodiscard]] Result<std::vector<DirectoryIdentity>> Directories(
    std::string_view cwd);

}  // namespace pike::config::workspace
