#include "ReadDecode.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::read_kernel {

namespace {

constexpr std::string_view kUtf8Replacement = "\xEF\xBF\xBD";

constexpr std::uint8_t ByteAt(std::span<const std::byte> bytes,
                              std::size_t index) noexcept {
  return std::to_integer<std::uint8_t>(bytes[index]);
}

void AppendReplacement(DecodeState& state, std::string& out_utf8) {
  state.started = true;
  state.lossy = true;
  out_utf8.append(kUtf8Replacement);
}

void ResetUtf8Carry(DecodeState& state) noexcept {
  state.utf8_len = 0U;
  state.utf8_expected = 0U;
  state.utf8_lower = 0x80U;
  state.utf8_upper = 0xBFU;
}

void EmitUtf8Sequence(DecodeState& state, std::span<const std::uint8_t> seq,
                      std::string& out_utf8) {
  if (!state.started) {
    state.started = true;
    if (state.strip_leading_bom && seq.size() == 3U && seq[0] == 0xEFU &&
        seq[1] == 0xBBU && seq[2] == 0xBFU) {
      state.bom_stripped = true;
      return;
    }
  }
  out_utf8.append(reinterpret_cast<const char*>(seq.data()), seq.size());
}

void BeginUtf8Sequence(std::uint8_t lead, DecodeState& state,
                       std::string& out_utf8) {
  if (lead >= 0xC2U && lead <= 0xDFU) {
    state.utf8_buf[0] = lead;
    state.utf8_len = 1U;
    state.utf8_expected = 2U;
    state.utf8_lower = 0x80U;
    state.utf8_upper = 0xBFU;
    return;
  }
  if (lead >= 0xE0U && lead <= 0xEFU) {
    state.utf8_buf[0] = lead;
    state.utf8_len = 1U;
    state.utf8_expected = 3U;
    state.utf8_lower = (lead == 0xE0U) ? 0xA0U : 0x80U;
    state.utf8_upper = (lead == 0xEDU) ? 0x9FU : 0xBFU;
    return;
  }
  if (lead >= 0xF0U && lead <= 0xF4U) {
    state.utf8_buf[0] = lead;
    state.utf8_len = 1U;
    state.utf8_expected = 4U;
    state.utf8_lower = (lead == 0xF0U) ? 0x90U : 0x80U;
    state.utf8_upper = (lead == 0xF4U) ? 0x8FU : 0xBFU;
    return;
  }
  AppendReplacement(state, out_utf8);
}

void DecodeUtf8Chunk(std::span<const std::byte> input, bool is_eof,
                     DecodeState& state, std::string& out_utf8) {
  out_utf8.reserve(input.size() + 4U);
  std::size_t i = 0;
  while (i < input.size()) {
    if (state.utf8_expected == 0U) {
      const std::uint8_t b = ByteAt(input, i);
      if (b < 0x80U) {
        const std::size_t ascii_start = i;
        ++i;
        while (i < input.size() && ByteAt(input, i) < 0x80U) {
          ++i;
        }
        state.started = true;
        out_utf8.append(
            reinterpret_cast<const char*>(input.data() + ascii_start),
            i - ascii_start);
        continue;
      }
      BeginUtf8Sequence(b, state, out_utf8);
      ++i;
      continue;
    }

    const std::uint8_t b = ByteAt(input, i);
    if (b >= state.utf8_lower && b <= state.utf8_upper) {
      state.utf8_buf[state.utf8_len] = b;
      ++state.utf8_len;
      state.utf8_lower = 0x80U;
      state.utf8_upper = 0xBFU;
      if (state.utf8_len == state.utf8_expected) {
        EmitUtf8Sequence(state,
                         std::span<const std::uint8_t>{state.utf8_buf.data(),
                                                       state.utf8_len},
                         out_utf8);
        ResetUtf8Carry(state);
      }
      ++i;
    } else {
      AppendReplacement(state, out_utf8);
      ResetUtf8Carry(state);
      // Re-process byte `b` in ground state per Unicode maximal subpart rule.
    }
  }

  if (is_eof && state.utf8_expected > 0U) {
    AppendReplacement(state, out_utf8);
    ResetUtf8Carry(state);
  }
}

void AppendCodepointUtf8(std::uint32_t cp, std::string& out_utf8) {
  if (cp <= 0x7FU) {
    out_utf8.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFU) {
    out_utf8.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
    out_utf8.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp <= 0xFFFFU) {
    out_utf8.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
    out_utf8.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out_utf8.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else {
    out_utf8.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
    out_utf8.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out_utf8.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out_utf8.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  }
}

void ProcessUtf16Unit(std::uint16_t cu, DecodeState& state,
                      std::string& out_utf8) {
  if (state.utf16_pending_high_surrogate != 0U) {
    const std::uint16_t high = state.utf16_pending_high_surrogate;
    state.utf16_pending_high_surrogate = 0U;
    if (cu >= 0xDC00U && cu <= 0xDFFFU) {
      state.started = true;
      const std::uint32_t cp =
          0x10000U + ((static_cast<std::uint32_t>(high - 0xD800U) << 10U) |
                      static_cast<std::uint32_t>(cu - 0xDC00U));
      AppendCodepointUtf8(cp, out_utf8);
      return;
    }
    AppendReplacement(state, out_utf8);
  }

  if (cu >= 0xD800U && cu <= 0xDBFFU) {
    state.utf16_pending_high_surrogate = cu;
    return;
  }
  if (cu >= 0xDC00U && cu <= 0xDFFFU) {
    AppendReplacement(state, out_utf8);
    return;
  }

  if (!state.started) {
    state.started = true;
    if (state.strip_leading_bom && cu == 0xFEFFU) {
      state.bom_stripped = true;
      return;
    }
  }
  AppendCodepointUtf8(cu, out_utf8);
}

std::uint16_t CombineUtf16Bytes(std::uint8_t first, std::uint8_t second,
                                bool big_endian) noexcept {
  if (big_endian) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(first) << 8U) | second);
  }
  return static_cast<std::uint16_t>(first |
                                    (static_cast<std::uint16_t>(second) << 8U));
}

void DecodeUtf16Chunk(std::span<const std::byte> input, bool is_eof,
                      bool big_endian, DecodeState& state,
                      std::string& out_utf8) {
  out_utf8.reserve(input.size() + 6U);
  std::size_t i = 0;

  if (state.utf16_has_pending_byte && !input.empty()) {
    const std::uint16_t cu = CombineUtf16Bytes(state.utf16_pending_byte,
                                               ByteAt(input, 0U), big_endian);
    state.utf16_has_pending_byte = false;
    state.utf16_pending_byte = 0U;
    i = 1U;
    ProcessUtf16Unit(cu, state, out_utf8);
  }

  while (i + 1U < input.size()) {
    const std::uint16_t cu =
        CombineUtf16Bytes(ByteAt(input, i), ByteAt(input, i + 1U), big_endian);
    i += 2U;
    ProcessUtf16Unit(cu, state, out_utf8);
  }

  if (i < input.size()) {
    state.utf16_has_pending_byte = true;
    state.utf16_pending_byte = ByteAt(input, i);
  }

  if (is_eof) {
    if (state.utf16_pending_high_surrogate != 0U) {
      state.utf16_pending_high_surrogate = 0U;
      AppendReplacement(state, out_utf8);
    }
    if (state.utf16_has_pending_byte) {
      state.utf16_has_pending_byte = false;
      state.utf16_pending_byte = 0U;
      AppendReplacement(state, out_utf8);
    }
  }
}

}  // namespace

void DecodeChunk(std::span<const std::byte> input, bool is_eof,
                 DecodeState& state, std::string& out_utf8) {
  out_utf8.clear();
  switch (state.encoding) {
    case TextEncoding::kUtf8:
      DecodeUtf8Chunk(input, is_eof, state, out_utf8);
      return;
    case TextEncoding::kUtf16Le:
      DecodeUtf16Chunk(input, is_eof, /*big_endian=*/false, state, out_utf8);
      return;
    case TextEncoding::kUtf16Be:
      DecodeUtf16Chunk(input, is_eof, /*big_endian=*/true, state, out_utf8);
      return;
  }
}

}  // namespace pike::tools::read_kernel
