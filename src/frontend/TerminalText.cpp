#include "pike/frontend/TerminalText.hpp"

#include "pike/support/Utf8.hpp"

#include <cstddef>
#include <cstdio>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>

namespace pike::frontend {
namespace {

// Read valid UTF-8 as a unit so a continuation byte cannot start a sequence.
// An isolated 8-bit introducer still has its terminal meaning.
char32_t DecodeNextOrByte(std::string_view input, std::size_t& at) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(input.data() + at);
  const auto size = utf8::SequenceLength(*bytes);
  char32_t cp{};
  if (size <= input.size() - at && utf8::IsValidSequence(bytes, size) &&
      utf8::DecodeNext(input, at, cp))
    return cp;
  const auto byte = static_cast<unsigned char>(input[at++]);
  return byte <= 0x9f ? byte : U'?';
}

bool EndsLine(char32_t cp) {
  return cp == U'\n' || cp == U'\r' || cp == 0x18 || cp == 0x1a;
}

// Return the first byte after the sequence. Leave line boundaries and
// cancellation characters for the text pass, even for an unfinished string.
std::size_t SkipSequence(std::string_view input, std::size_t at, char32_t cp) {
  const auto start = at;
  if (cp == 0x1b) {
    if (at == input.size()) return start;
    cp = DecodeNextOrByte(input, at);
    if (cp < 0x20 || cp > 0x7e) return start;
    if (cp >= 0x40 && cp <= 0x5f) cp += 0x40;
  }
  const bool osc = cp == 0x9d;
  const bool control_string =
      osc || cp == 0x90 || cp == 0x98 || cp == 0x9e || cp == 0x9f;
  const bool csi = cp == 0x9b;
  const bool intermediate = cp >= 0x20 && cp <= 0x2f;
  if (!control_string && !csi && !intermediate) return at;
  while (at < input.size()) {
    const auto pos = at;
    cp = DecodeNextOrByte(input, at);
    if (EndsLine(cp)) return pos;
    if (control_string) {
      if (cp == 0x9c || (osc && cp == 0x07)) return at;
      if (cp == 0x1b && at < input.size() && input[at] == '\\') return at + 1;
    } else {
      if (cp == 0x1b || (cp >= 0x80 && cp <= 0x9f)) return pos;
      if (cp >= (csi ? 0x40 : 0x30) && cp <= 0x7e) return at;
    }
  }
  return at;
}

}  // namespace

bool IsHiddenCharacter(char32_t cp) noexcept {
  return cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) ||
         (cp >= 0x200b && cp <= 0x200f) || (cp >= 0x2028 && cp <= 0x202e) ||
         (cp >= 0x2060 && cp <= 0x206f) || (cp >= 0xfff9 && cp <= 0xfffb) ||
         (cp >= 0xe0000 && cp <= 0xe0fff) || cp == 0xad || cp == 0x34f ||
         cp == 0x61c || cp == 0x115f || cp == 0x1160 || cp == 0x180e ||
         cp == 0x3164 || cp == 0xfeff || cp == 0xffa0;
}

TerminalText TerminalText::Show(std::string_view outside) {
  TerminalText result;
  result.text_.reserve(outside.size());
  for (std::size_t at = 0; at < outside.size();) {
    const auto start = at;
    const auto cp = DecodeNextOrByte(outside, at);
    if (cp == 0x1b || cp == 0x90 || cp == 0x98 || cp == 0x9b || cp == 0x9d ||
        cp == 0x9e || cp == 0x9f) {
      const auto end = SkipSequence(outside, at, cp);
      if (end != at) {
        at = end;
        continue;
      }
    }
    if (cp == U'?' || (cp != U'\n' && cp != U'\t' && IsHiddenCharacter(cp))) {
      result.text_.push_back('?');
    } else {
      result.text_.append(outside.substr(start, at - start));
    }
  }
  return result;
}

TerminalText TerminalText::Reveal(std::string_view outside) {
  TerminalText result;
  result.text_.reserve(outside.size());
  for (std::size_t at = 0; at < outside.size();) {
    const auto start = at;
    const auto cp = DecodeNextOrByte(outside, at);
    const auto byte = static_cast<unsigned char>(outside[start]);
    if (at == start + 1 && (byte >= 0x80 || IsHiddenCharacter(cp))) {
      result.text_ += std::format("\\x{:02x}", byte);
    } else if (IsHiddenCharacter(cp)) {
      result.text_ += std::format("\\u{{{:x}}}", static_cast<unsigned>(cp));
    } else {
      result.text_.append(outside.substr(start, at - start));
    }
  }
  return result;
}

std::optional<TerminalText> ShowIfTerminal(int fd, std::string_view text) {
  if (::isatty(fd) != 0) return TerminalText::Show(text);
  return std::nullopt;
}

std::string TextForOutput(int fd, std::string_view text) {
  if (auto shown = ShowIfTerminal(fd, text)) return std::move(*shown).Take();
  return std::string{text};
}

void WriteOutputLine(FILE* stream, std::string_view text) {
  const auto shown = ShowIfTerminal(::fileno(stream), text);
  if (shown) text = shown->View();
  std::fwrite(text.data(), 1, text.size(), stream);
  std::fputc('\n', stream);
}

void PrintDiagnostic(std::string_view text) { WriteOutputLine(stderr, text); }

}  // namespace pike::frontend
