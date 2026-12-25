#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace pike::tui {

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
  enum class ByteAction : std::uint8_t { kConsume = 0, kEmit, kReprocess };
  ByteAction Step(unsigned char byte) noexcept;
  State state_{State::kText};
};

[[nodiscard]] std::string StripTerminalControls(std::string_view input);
[[nodiscard]] std::string StripTerminalControlsOneLine(std::string_view input);
[[nodiscard]] std::string SanitizeForDisplay(std::string_view text);
[[nodiscard]] std::string FlattenForDisplay(std::string_view text);
[[nodiscard]] std::string SanitizeUntrustedOutput(std::string_view text);
[[nodiscard]] std::string SanitizeUntrustedOneLine(std::string_view text);
// For text the operator decides on: shows every control, invisible or invalid
// character as an escape (`\x1b`, `\u{202e}`) instead of dropping it, because
// dropped text may still do something. A tab becomes spaces. Keeps newlines if
// asked.
[[nodiscard]] std::string RevealUntrusted(std::string_view text,
                                          bool keep_newlines);

}  // namespace pike::tui
