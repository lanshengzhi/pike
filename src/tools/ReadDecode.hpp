#pragma once

#include "ReadKernelTypes.hpp"

#include <array>
#include <cstddef>
#include <span>
#include <string>

namespace pike::tools::read_kernel {

// Streaming byte-to-UTF-8 decoder seam. Keeps encoding state and cross-chunk
// byte carry decoupled from text pagination so full lossy UTF-8 DFA and
// streaming UTF-16 transcoding can evolve independently.
struct DecodeState {
  TextEncoding encoding{TextEncoding::kUtf8};
  bool strip_leading_bom{false};
  bool bom_stripped{false};
  bool started{false};
  bool lossy{false};
  std::array<std::byte, 4> carry{};
  std::size_t carry_len{0};
};

void DecodeChunk(std::span<const std::byte> input, bool is_eof,
                 DecodeState& state, std::string& out_utf8);

}  // namespace pike::tools::read_kernel
