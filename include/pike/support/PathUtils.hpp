#pragma once

#include "pike/support/Result.hpp"

#include <string>
#include <string_view>

namespace pike {

// Normalizes Unicode space characters (\u00A0, \u2000..\u200A, \u202F, \u205F,
// \u3000) to ASCII spaces, trims surrounding ASCII whitespace, and strips an
// optional leading '@' reference prefix.
[[nodiscard]] std::string NormalizePathInput(std::string_view raw_path);

// Normalizes `raw_path`, expands '~' / '~/', resolves relative paths against
// `cwd` (defaulting to the process working directory when empty), and returns
// the lexically normalized absolute path. Fails with `kInvalidArgument` on
// embedded NUL bytes or an empty path.
[[nodiscard]] Result<std::string> ResolvePathToCwd(std::string_view raw_path,
                                                   std::string_view cwd = {});

}  // namespace pike
