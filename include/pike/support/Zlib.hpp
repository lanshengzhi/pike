#pragma once

#include "pike/support/Result.hpp"

#include <cstdint>
#include <span>
#include <string>

namespace pike {

// Decompresses a zlib-wrapped (RFC 1950) byte stream using the embedded
// zlib decoder. Returns an error on malformed or truncated input.
[[nodiscard]] Result<std::string> ZlibDecompress(
    std::span<const std::uint8_t> compressed);

}  // namespace pike
