#pragma once

#include "ReadKernelTypes.hpp"

#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tools::read_kernel {

struct ReadPathPair {
  std::string_view resolved{};
  std::string_view display{};
};

struct RecoveredPath {
  std::string resolved_path{};
  std::string display_path{};
};

struct NotFoundRecovery {
  std::optional<RecoveredPath> recovered{};
  std::string detail{};
};

// Folds look-alike Unicode spaces, quotes, and dashes into ASCII equivalents
// for unambiguous sibling filename recovery.
[[nodiscard]] std::string CanonicalizeFilename(std::string_view name);

// Performs a single bounded same-directory lookup on NotFound strictly within
// `policy` confinement: silently recovers a unique canonical look-alike
// regular-file sibling, or builds up to 3 ranked UTF-8-sanitized sibling
// suggestions. Explicitly propagates `Cancelled`.
[[nodiscard]] std::expected<NotFoundRecovery, ReadError>
RecoverNotFoundInParent(ReadPathPair path, const PathPolicy& policy,
                        const StopCheck& stop = {});

}  // namespace pike::tools::read_kernel
