#include "ReadDecode.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace pike::tools::read_kernel {

namespace {

constexpr std::uint8_t ByteAt(std::span<const std::byte> bytes,
                              std::size_t index) noexcept {
  return std::to_integer<std::uint8_t>(bytes[index]);
}

}  // namespace

void DecodeChunk(std::span<const std::byte> input, bool /*is_eof*/,
                 DecodeState& state, std::string& out_utf8) {
  out_utf8.clear();
  if (input.empty()) {
    return;
  }

  std::span<const std::byte> remaining = input;
  if (!state.started) {
    state.started = true;
    if (state.strip_leading_bom && state.encoding == TextEncoding::kUtf8 &&
        remaining.size() >= 3U && ByteAt(remaining, 0) == 0xEFU &&
        ByteAt(remaining, 1) == 0xBBU && ByteAt(remaining, 2) == 0xBFU) {
      remaining = remaining.subspan(3U);
      state.bom_stripped = true;
    }
  }

  if (remaining.empty()) {
    return;
  }
  out_utf8.append(reinterpret_cast<const char*>(remaining.data()),
                  remaining.size());
}

}  // namespace pike::tools::read_kernel
