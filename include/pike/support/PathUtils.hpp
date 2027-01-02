#pragma once

#include "pike/support/Result.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace pike {

// Normalizes Unicode space characters (\u00A0, \u2000..\u200A, \u202F, \u205F,
// \u3000) to ASCII spaces, trims surrounding ASCII whitespace, and strips an
// optional leading '@' reference prefix.
[[nodiscard]] std::string NormalizePathInput(std::string_view raw_path);

// Normalizes `raw_path` (including decoding local `file://` URIs), expands
// '~' / '~/', resolves relative paths against `cwd` (defaulting to the process
// working directory when empty), and returns the lexically normalized absolute
// path. Fails with `kInvalidArgument` on embedded NUL bytes, non-local
// `file://` hosts, or an empty path.
[[nodiscard]] Result<std::string> ResolvePathToCwd(std::string_view raw_path,
                                                   std::string_view cwd = {});

// Resolve an existing directory with filesystem semantics for symlinks and
// '..'.
[[nodiscard]] Result<std::string> ResolveDirectoryToCwd(
    std::string_view raw_path, std::string_view cwd);

// Returns ordered deduplicated candidate paths for `raw_path`: the literal
// path first (preserving Unicode space characters as written, after trimming
// ASCII whitespace, stripping leading '@', and decoding local `file://` URIs),
// followed by the Unicode-space-normalized fallback when it differs.
[[nodiscard]] Result<std::vector<std::string>> ResolvePathCandidates(
    std::string_view raw_path, std::string_view cwd = {});

// Resolves `raw_path` against `cwd`, preferring an existing literal path when
// Unicode spaces are present and falling back to the normalized path otherwise.
[[nodiscard]] Result<std::string> ResolveBestPathToCwd(
    std::string_view raw_path, std::string_view cwd = {});

}  // namespace pike
