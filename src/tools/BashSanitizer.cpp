#include "BashSanitizer.hpp"

#include "pike/support/Utf8.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace pike::tools::bash_kernel {

namespace {

constexpr std::size_t kMaxCsiBytes = 256U;
constexpr std::size_t kMaxOscBytes = 8192U;

constexpr bool IsCsiParamOrIntermediate(unsigned char b) noexcept {
  return b >= 0x20U && b <= 0x3FU;
}

constexpr bool IsCsiFinal(unsigned char b) noexcept {
  return b >= 0x40U && b <= 0x7EU;
}

constexpr bool IsEscIntermediate(unsigned char b) noexcept {
  return b >= 0x20U && b <= 0x2FU;
}

constexpr bool IsEscFinal(unsigned char b) noexcept {
  return b >= 0x30U && b <= 0x7EU;
}

constexpr bool IsPreservedControl(unsigned char b) noexcept {
  return b == '\t' || b == '\n';
}

constexpr bool IsStrippedControl(unsigned char b) noexcept {
  return (b < 0x20U && !IsPreservedControl(b) && b != '\r') || b == 0x7FU;
}

constexpr bool IsCleanAsciiGround(unsigned char b) noexcept {
  return (b >= 0x20U && b < 0x7FU) || b == '\t' || b == '\n';
}

}  // namespace

std::string BashSanitizer::Feed(std::string_view raw_chunk,
                                std::string* live_delta) {
  total_bytes_ += raw_chunk.size();
  if (raw_chunk.empty() || binary_) {
    return {};
  }
  if (raw_chunk.find('\0') != std::string_view::npos) {
    binary_ = true;
    current_line_.clear();
    live_emitted_len_ = 0U;
    pending_cr_ = false;
    return {};
  }

  std::string emitted;
  emitted.reserve(raw_chunk.size());

  // Fast path: bulk-emit clean printable ASCII/tab/LF spans without
  // intermediate UTF-8 decode or byte-by-byte line buffering.
  std::size_t fast_end = 0U;
  if (esc_state_ == EscapeState::kGround && !pending_cr_ &&
      decode_state_.utf8_expected == 0U) {
    while (
        fast_end < raw_chunk.size() &&
        IsCleanAsciiGround(static_cast<unsigned char>(raw_chunk[fast_end]))) {
      ++fast_end;
    }
    if (fast_end > 0U) {
      decode_state_.started = true;
      const std::string_view clean = raw_chunk.substr(0U, fast_end);
      const std::size_t last_nl = clean.rfind('\n');
      if (last_nl != std::string_view::npos) {
        const std::string_view complete = clean.substr(0U, last_nl + 1U);
        if (!current_line_.empty()) {
          FlushPendingLine(emitted, live_delta);
        }
        emitted.append(complete);
        if (live_delta != nullptr) {
          live_delta->append(complete);
        }
        const std::string_view tail = clean.substr(last_nl + 1U);
        if (tail.size() >= kMaxSanitizerPendingLineBytes) {
          emitted.append(tail);
          if (live_delta != nullptr) {
            live_delta->append(tail);
          }
        } else {
          current_line_.append(tail);
        }
      } else {
        if (current_line_.size() + clean.size() >=
            kMaxSanitizerPendingLineBytes) {
          FlushPendingLine(emitted, live_delta);
        }
        if (clean.size() >= kMaxSanitizerPendingLineBytes) {
          emitted.append(clean);
          if (live_delta != nullptr) {
            live_delta->append(clean);
          }
        } else {
          current_line_.append(clean);
        }
      }
    }
  }

  if (fast_end < raw_chunk.size()) {
    const std::string_view rem = raw_chunk.substr(fast_end);
    std::string decoded;
    const std::span<const std::byte> bytes{
        reinterpret_cast<const std::byte*>(rem.data()), rem.size()};
    read_kernel::DecodeChunk(bytes, /*is_eof=*/false, decode_state_, decoded);
    ProcessDecodedUtf8(decoded, emitted, live_delta);
  }

  if (live_delta != nullptr && !pending_cr_ &&
      live_emitted_len_ < current_line_.size()) {
    live_delta->append(current_line_.data() + live_emitted_len_,
                       current_line_.size() - live_emitted_len_);
    live_emitted_len_ = current_line_.size();
  }
  return emitted;
}

std::string BashSanitizer::Flush(std::string* live_delta) {
  if (binary_) {
    return {};
  }
  std::string decoded;
  read_kernel::DecodeChunk(std::span<const std::byte>{}, /*is_eof=*/true,
                           decode_state_, decoded);
  std::string emitted;
  ProcessDecodedUtf8(decoded, emitted, live_delta);
  pending_cr_ = false;
  FlushPendingLine(emitted, live_delta);
  return emitted;
}

void BashSanitizer::FlushPendingLine(std::string& emitted,
                                     std::string* live_delta) {
  if (!current_line_.empty()) {
    if (live_delta != nullptr && live_emitted_len_ < current_line_.size()) {
      live_delta->append(current_line_.data() + live_emitted_len_,
                         current_line_.size() - live_emitted_len_);
    }
    emitted.append(current_line_);
    current_line_.clear();
  }
  live_emitted_len_ = 0U;
}

void BashSanitizer::ProcessDecodedUtf8(std::string_view utf8,
                                       std::string& emitted,
                                       std::string* live_delta) {
  for (const char ch : utf8) {
    const auto byte = static_cast<unsigned char>(ch);
    if (esc_state_ == EscapeState::kGround) {
      ProcessGroundByte(byte, emitted, live_delta);
    } else {
      ProcessEscByte(byte, emitted, live_delta);
    }
  }
}

void BashSanitizer::ProcessGroundByte(unsigned char byte, std::string& emitted,
                                      std::string* live_delta) {
  if (byte == 0x1BU) {
    esc_state_ = EscapeState::kEsc;
    esc_len_ = 0U;
    return;
  }
  if (byte == '\r') {
    pending_cr_ = true;
    return;
  }
  if (byte == '\n') {
    pending_cr_ = false;
    current_line_.push_back('\n');
    FlushPendingLine(emitted, live_delta);
    return;
  }
  if (IsStrippedControl(byte)) {
    return;
  }
  if (pending_cr_) {
    current_line_.clear();
    live_emitted_len_ = 0U;
    pending_cr_ = false;
  }
  if (!pike::utf8::IsContinuationByte(byte) &&
      current_line_.size() >= kMaxSanitizerPendingLineBytes) {
    FlushPendingLine(emitted, live_delta);
  }
  current_line_.push_back(static_cast<char>(byte));
}

void BashSanitizer::ProcessEscByte(unsigned char byte, std::string& emitted,
                                   std::string* live_delta) {
  switch (esc_state_) {
    case EscapeState::kGround:
      ProcessGroundByte(byte, emitted, live_delta);
      return;
    case EscapeState::kEsc:
      if (byte == '[') {
        esc_state_ = EscapeState::kCsi;
        esc_len_ = 0U;
        return;
      }
      if (byte == ']') {
        esc_state_ = EscapeState::kOsc;
        esc_len_ = 0U;
        return;
      }
      if (IsEscIntermediate(byte)) {
        esc_state_ = EscapeState::kEscIntermediate;
        esc_len_ = 1U;
        return;
      }
      if (IsEscFinal(byte)) {
        esc_state_ = EscapeState::kGround;
        return;
      }
      if (byte == 0x1BU) {
        return;
      }
      esc_state_ = EscapeState::kGround;
      ProcessGroundByte(byte, emitted, live_delta);
      return;
    case EscapeState::kEscIntermediate:
      if (IsEscIntermediate(byte) && esc_len_ < kMaxCsiBytes) {
        ++esc_len_;
        return;
      }
      esc_state_ = EscapeState::kGround;
      if (IsEscFinal(byte)) {
        return;
      }
      ProcessGroundByte(byte, emitted, live_delta);
      return;
    case EscapeState::kCsi:
      if (IsCsiParamOrIntermediate(byte) && esc_len_ < kMaxCsiBytes) {
        ++esc_len_;
        return;
      }
      esc_state_ = EscapeState::kGround;
      if (IsCsiFinal(byte)) {
        return;
      }
      ProcessGroundByte(byte, emitted, live_delta);
      return;
    case EscapeState::kOsc:
      if (byte == 0x07U) {
        esc_state_ = EscapeState::kGround;
        return;
      }
      if (byte == 0x1BU) {
        esc_state_ = EscapeState::kOscEsc;
        return;
      }
      ++esc_len_;
      if (esc_len_ >= kMaxOscBytes) {
        esc_state_ = EscapeState::kGround;
      }
      return;
    case EscapeState::kOscEsc:
      if (byte == '\\') {
        esc_state_ = EscapeState::kGround;
        return;
      }
      if (byte == 0x1BU) {
        return;
      }
      esc_state_ = EscapeState::kEsc;
      ProcessEscByte(byte, emitted, live_delta);
      return;
  }
}

}  // namespace pike::tools::bash_kernel
