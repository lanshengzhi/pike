#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace pike::tui {

// Stateful streaming sanitizer for untrusted terminal output. Strips 7-bit
// ECMA-48 escape sequences (CSI, OSC, DCS/APC/PM/SOS control strings, 2-byte
// and intermediate ESC sequences), C0 controls other than HT and LF, and DEL
// (0x7F). Bytes >= 0x80 are preserved so UTF-8 passes through intact. LF, CAN
// (0x18), and SUB (0x1A) cancel an incomplete escape sequence. State carries
// across Feed() calls.
class CtrlStrip {
 public:
  void Reset() noexcept { state_ = State::kText; }

  void Feed(std::string_view input, std::string& output);
  [[nodiscard]] std::string Feed(std::string_view input);

 private:
  enum class State : std::uint8_t {
    kText = 0,
    kEscape,
    kCsi,
    kOsc,
    kOscEscape,
    kControlString,
    kControlStringEscape,
    kEscapeIntermediate,
  };

  enum class ByteAction : std::uint8_t {
    kConsume = 0,
    kEmit,
    kReprocess,
  };

  ByteAction Step(unsigned char byte) noexcept;

  State state_{State::kText};
};

// Strips 7-bit terminal escape sequences and unsafe C0/DEL control bytes while
// preserving HT, LF, and bytes >= 0x80.
[[nodiscard]] std::string StripTerminalControls(std::string_view input);

// Single-line variant of StripTerminalControls: also converts HT and LF into
// spaces so untrusted text cannot break a single-line field.
[[nodiscard]] std::string StripTerminalControlsOneLine(std::string_view input);

// Prepares UTF-8 text for multi-line terminal display: preserves HT and LF,
// replaces malformed UTF-8, unsafe C0/DEL/C1 controls, and BiDi/invisible
// format codepoints with '?', and caps consecutive zero-width combining marks
// per base character at 8 (preventing Zalgo layout corruption).
[[nodiscard]] std::string SanitizeForDisplay(std::string_view text);

// Prepares UTF-8 text for single-line display: collapses ASCII whitespace and
// controls into single spaces (trimming leading/trailing space), replaces
// malformed UTF-8, C1 controls, and BiDi/format codepoints with '?', and caps
// consecutive zero-width combining marks per base character at 8.
[[nodiscard]] std::string FlattenForDisplay(std::string_view text);

// Full multi-line untrusted output pipeline: strips terminal escape sequences
// first, then applies UTF-8 / BiDi / combining-mark display sanitization.
[[nodiscard]] std::string SanitizeUntrustedOutput(std::string_view text);

// Full single-line untrusted output pipeline: strips terminal escape sequences
// first, then flattens and sanitizes for one-line display.
[[nodiscard]] std::string SanitizeUntrustedOneLine(std::string_view text);

}  // namespace pike::tui
