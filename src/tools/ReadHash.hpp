#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace pike::tools::read_kernel {

// Deterministic single-pass 64-bit non-cryptographic page hash shared by
// text and image Read Projections.
class PageHasher {
 public:
  void Update(std::string_view bytes) noexcept {
    for (const char ch : bytes) {
      hash_ ^= static_cast<std::uint8_t>(ch);
      hash_ *= kFnvPrime;
    }
  }

  void Update(std::span<const std::byte> bytes) noexcept {
    for (const std::byte b : bytes) {
      hash_ ^= std::to_integer<std::uint8_t>(b);
      hash_ *= kFnvPrime;
    }
  }

  void UpdateByte(std::uint8_t value) noexcept {
    hash_ ^= value;
    hash_ *= kFnvPrime;
  }

  [[nodiscard]] std::uint64_t Finalize() const noexcept {
    std::uint64_t h = hash_;
    h ^= h >> 33U;
    h *= kMix1;
    h ^= h >> 33U;
    h *= kMix2;
    h ^= h >> 33U;
    return h == 0U ? 1U : h;
  }

 private:
  static constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
  static constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
  static constexpr std::uint64_t kMix1 = 0xff51afd7ed558ccdULL;
  static constexpr std::uint64_t kMix2 = 0xc4ceb9fe1a85ec53ULL;
  std::uint64_t hash_{kFnvOffset};
};

}  // namespace pike::tools::read_kernel
