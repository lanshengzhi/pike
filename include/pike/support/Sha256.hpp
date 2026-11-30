#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace pike {

// Computes the FIPS 180-4 SHA-256 digest of `input`.
[[nodiscard]] std::array<std::uint8_t, 32> Sha256Digest(std::string_view input);

// Returns the 64-character lowercase hexadecimal SHA-256 digest of `input`.
[[nodiscard]] std::string Sha256Hex(std::string_view input);

}  // namespace pike
