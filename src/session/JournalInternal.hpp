#pragma once

#include "pike/session/SessionDirectory.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace pike::session::detail {

// ---- Path & string utilities (implemented in SessionDirectory.cpp) ---------

[[nodiscard]] std::string CurrentWorkingDirectory();
[[nodiscard]] std::string NormalizePath(std::string_view raw,
                                        std::string_view base_cwd = {});
[[nodiscard]] bool PathsEqual(std::string_view a, std::string_view b);
[[nodiscard]] std::string TrimWhitespace(std::string_view text);
[[nodiscard]] std::string SanitizeSessionName(std::string_view name);

// ---- Summary & directory scanning (implemented in SessionDirectory.cpp) ----

void SortSummaries(std::vector<SessionSummary>& summaries);
[[nodiscard]] std::vector<SessionSummary> ScanSessionDirectory(
    const std::string& dir, std::string_view filter_cwd = {});

// ---- Low-level file & ID helpers (implemented in JournalWriter.cpp) --------

[[nodiscard]] Result<std::string> ReadEntireFile(const std::string& path);
[[nodiscard]] std::int64_t FileMtimeMs(const std::string& path);
[[nodiscard]] std::string AllocateShortId(
    const std::unordered_set<std::string>& existing);

}  // namespace pike::session::detail
