#include "pike/support/Utf8.hpp"

#include <algorithm>
#include <array>

namespace pike::utf8 {

bool IsValidSequence(const unsigned char* bytes, std::size_t length) noexcept {
  if (length < 1U || length > 4U || SequenceLength(bytes[0]) != length) {
    return false;
  }
  if (length == 1U) {
    return bytes[0] > 0U && bytes[0] < 0x80U;
  }
  std::uint32_t codepoint = 0;
  if (length == 2U) {
    codepoint = static_cast<std::uint32_t>(bytes[0] & 0x1FU);
  } else if (length == 3U) {
    codepoint = static_cast<std::uint32_t>(bytes[0] & 0x0FU);
  } else {
    codepoint = static_cast<std::uint32_t>(bytes[0] & 0x07U);
  }
  for (std::size_t i = 1U; i < length; ++i) {
    if (!IsContinuationByte(bytes[i])) {
      return false;
    }
    codepoint =
        (codepoint << 6U) | static_cast<std::uint32_t>(bytes[i] & 0x3FU);
  }
  constexpr std::array<std::uint32_t, 5> kMinimumCodepoint = {0U, 0U, 0x80U,
                                                              0x800U, 0x10000U};
  if (codepoint < kMinimumCodepoint[length]) {
    return false;
  }
  if ((codepoint >= 0xD800U && codepoint <= 0xDFFFU) || codepoint > 0x10FFFFU) {
    return false;
  }
  return true;
}

bool DecodeNext(std::string_view text, std::size_t& index,
                char32_t& codepoint) noexcept {
  if (index >= text.size()) {
    return false;
  }
  const auto byte_at = [text](std::size_t at) noexcept {
    return static_cast<unsigned char>(text[at]);
  };
  const unsigned char lead = byte_at(index);
  if (lead < 0x80U) {
    codepoint = lead;
    ++index;
    return true;
  }
  const auto continuation = [&](std::size_t at, char32_t& out) noexcept {
    if (at >= text.size()) {
      return false;
    }
    const unsigned char value = byte_at(at);
    if (!IsContinuationByte(value)) {
      return false;
    }
    out = value & 0x3FU;
    return true;
  };
  char32_t b1 = 0;
  if ((lead & 0xE0U) == 0xC0U) {
    if (!continuation(index + 1U, b1)) {
      return false;
    }
    codepoint = (static_cast<char32_t>(lead & 0x1FU) << 6U) | b1;
    index += 2U;
    return true;
  }
  if ((lead & 0xF0U) == 0xE0U) {
    char32_t b2 = 0;
    if (!continuation(index + 1U, b1) || !continuation(index + 2U, b2)) {
      return false;
    }
    codepoint = (static_cast<char32_t>(lead & 0x0FU) << 12U) | (b1 << 6U) | b2;
    index += 3U;
    return true;
  }
  if ((lead & 0xF8U) == 0xF0U) {
    char32_t b2 = 0;
    char32_t b3 = 0;
    if (!continuation(index + 1U, b1) || !continuation(index + 2U, b2) ||
        !continuation(index + 3U, b3)) {
      return false;
    }
    codepoint = (static_cast<char32_t>(lead & 0x07U) << 18U) | (b1 << 12U) |
                (b2 << 6U) | b3;
    index += 4U;
    return true;
  }
  return false;
}

void AppendCodepoint(std::string& out, char32_t codepoint) {
  if (codepoint <= 0x7FU) {
    out.push_back(static_cast<char>(codepoint));
    return;
  }
  if (codepoint <= 0x7FFU) {
    out.push_back(static_cast<char>(0xC0U | (codepoint >> 6U)));
    out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    return;
  }
  if (codepoint <= 0xFFFFU) {
    out.push_back(static_cast<char>(0xE0U | (codepoint >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    return;
  }
  out.push_back(static_cast<char>(0xF0U | (codepoint >> 18U)));
  out.push_back(static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3FU)));
  out.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
  out.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
}

std::size_t SafeCutHead(std::string_view text, std::size_t max_bytes) noexcept {
  if (text.size() <= max_bytes || max_bytes == 0U) {
    return std::min(text.size(), max_bytes);
  }
  const auto next_byte = static_cast<unsigned char>(text[max_bytes]);
  if (!IsContinuationByte(next_byte)) {
    return max_bytes;
  }
  std::size_t lead = max_bytes - 1U;
  std::size_t walked = 0U;
  while (lead > 0U && walked < 3U &&
         IsContinuationByte(static_cast<unsigned char>(text[lead]))) {
    --lead;
    ++walked;
  }
  const auto lead_byte = static_cast<unsigned char>(text[lead]);
  const std::size_t seq_len = SequenceLength(lead_byte);
  if (seq_len > 1U && lead + seq_len > max_bytes &&
      lead + seq_len <= text.size()) {
    std::array<unsigned char, 4> seq{};
    for (std::size_t i = 0U; i < seq_len; ++i) {
      seq[i] = static_cast<unsigned char>(text[lead + i]);
    }
    if (IsValidSequence(seq.data(), seq_len)) {
      return lead;
    }
  }
  return max_bytes;
}

std::size_t SafeCutTail(std::string_view text, std::size_t max_bytes) noexcept {
  if (text.size() <= max_bytes) {
    return 0U;
  }
  std::size_t start = text.size() - max_bytes;
  std::size_t skipped = 0U;
  while (start < text.size() && skipped < 3U &&
         IsContinuationByte(static_cast<unsigned char>(text[start]))) {
    ++start;
    ++skipped;
  }
  return start;
}

std::string SanitizePerByte(std::string_view input, bool replace_nul) {
  std::string out;
  out.reserve(input.size());
  auto append_replacements = [&out](std::size_t count) {
    for (std::size_t i = 0U; i < count; ++i) {
      out.append(kReplacement);
    }
  };

  std::array<unsigned char, 4> pending{};
  std::size_t pending_len = 0U;
  for (const char ch : input) {
    const auto byte = static_cast<unsigned char>(ch);
    if (pending_len > 0U) {
      if (IsContinuationByte(byte)) {
        pending[pending_len++] = byte;
        const std::size_t seq_len = SequenceLength(pending[0]);
        if (pending_len < seq_len) {
          continue;
        }
        if (IsValidSequence(pending.data(), seq_len)) {
          out.append(reinterpret_cast<const char*>(pending.data()), seq_len);
        } else {
          append_replacements(pending_len);
        }
        pending_len = 0U;
        continue;
      }
      append_replacements(pending_len);
      pending_len = 0U;
    }

    if (byte == 0U) {
      if (replace_nul) {
        append_replacements(1U);
      } else {
        out.push_back('\0');
      }
      continue;
    }
    if (byte < 0x80U) {
      out.push_back(static_cast<char>(byte));
      continue;
    }
    const std::size_t seq_len = SequenceLength(byte);
    if (seq_len == 1U) {
      append_replacements(1U);
      continue;
    }
    pending[0] = byte;
    pending_len = 1U;
  }

  if (pending_len > 0U) {
    append_replacements(pending_len);
  }
  return out;
}

}  // namespace pike::utf8
