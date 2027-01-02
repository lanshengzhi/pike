#pragma once

#include "pike/support/Result.hpp"

#include <cstdint>
#include <span>

namespace pike {

// Cryptographically strong random bytes via getrandom(2) with /dev/urandom
// fallback.
[[nodiscard]] Result<void> FillRandomBytes(std::span<std::uint8_t> out);

}  // namespace pike
