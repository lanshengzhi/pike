#include "pike/support/Sha256.hpp"

#include <cstddef>
#include <vector>

namespace pike {
namespace {

constexpr std::uint32_t RotateRight(std::uint32_t value,
                                    unsigned int shift) noexcept {
  return (value >> shift) | (value << (32U - shift));
}

constexpr std::array<std::uint32_t, 64> kRoundConstants = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
    0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
    0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
    0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
    0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
    0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
    0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
    0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
    0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

}  // namespace

std::array<std::uint8_t, 32> Sha256Digest(std::string_view input) {
  std::array<std::uint32_t, 8> state = {
      0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
      0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
  };

  const std::uint64_t bit_len = static_cast<std::uint64_t>(input.size()) * 8U;
  std::vector<std::uint8_t> padded;
  padded.reserve(((input.size() + 9U + 63U) / 64U) * 64U);
  for (const char ch : input) {
    padded.push_back(static_cast<std::uint8_t>(ch));
  }
  padded.push_back(0x80U);
  while ((padded.size() % 64U) != 56U) {
    padded.push_back(0x00U);
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    padded.push_back(static_cast<std::uint8_t>((bit_len >> shift) & 0xFFU));
  }

  for (std::size_t chunk = 0U; chunk < padded.size(); chunk += 64U) {
    std::array<std::uint32_t, 64> w{};
    for (std::size_t i = 0U; i < 16U; ++i) {
      const std::size_t base = chunk + i * 4U;
      w[i] = (static_cast<std::uint32_t>(padded[base]) << 24U) |
             (static_cast<std::uint32_t>(padded[base + 1U]) << 16U) |
             (static_cast<std::uint32_t>(padded[base + 2U]) << 8U) |
             static_cast<std::uint32_t>(padded[base + 3U]);
    }
    for (std::size_t i = 16U; i < 64U; ++i) {
      const std::uint32_t s0 = RotateRight(w[i - 15U], 7U) ^
                               RotateRight(w[i - 15U], 18U) ^
                               (w[i - 15U] >> 3U);
      const std::uint32_t s1 = RotateRight(w[i - 2U], 17U) ^
                               RotateRight(w[i - 2U], 19U) ^ (w[i - 2U] >> 10U);
      w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
    }

    auto [a, b, c, d, e, f, g, h] = state;
    for (std::size_t i = 0U; i < 64U; ++i) {
      const std::uint32_t s1 =
          RotateRight(e, 6U) ^ RotateRight(e, 11U) ^ RotateRight(e, 25U);
      const std::uint32_t ch = (e & f) ^ ((~e) & g);
      const std::uint32_t temp1 = h + s1 + ch + kRoundConstants[i] + w[i];
      const std::uint32_t s0 =
          RotateRight(a, 2U) ^ RotateRight(a, 13U) ^ RotateRight(a, 22U);
      const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const std::uint32_t temp2 = s0 + maj;

      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }

  std::array<std::uint8_t, 32> digest{};
  for (std::size_t i = 0U; i < 8U; ++i) {
    digest[i * 4U] = static_cast<std::uint8_t>((state[i] >> 24U) & 0xFFU);
    digest[i * 4U + 1U] = static_cast<std::uint8_t>((state[i] >> 16U) & 0xFFU);
    digest[i * 4U + 2U] = static_cast<std::uint8_t>((state[i] >> 8U) & 0xFFU);
    digest[i * 4U + 3U] = static_cast<std::uint8_t>(state[i] & 0xFFU);
  }
  return digest;
}

std::string Sha256Hex(std::string_view input) {
  static constexpr std::string_view kHex = "0123456789abcdef";
  const auto digest = Sha256Digest(input);
  std::string out;
  out.reserve(64U);
  for (const std::uint8_t byte : digest) {
    out.push_back(kHex[(byte >> 4U) & 0x0FU]);
    out.push_back(kHex[byte & 0x0FU]);
  }
  return out;
}

}  // namespace pike
