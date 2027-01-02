#include "TerminalSanitize.hpp"

#include "TextLayout.hpp"
#include "Unicode.hpp"
#include "pike/frontend/TerminalText.hpp"

#include <cstddef>
#include <format>
#include <string>
#include <string_view>

namespace pike::tui {
namespace {
constexpr int kMaxMarksPerCharacter = 8;
}  // namespace

std::string SanitizeUntrustedOutput(std::string_view text) {
  const auto shown = frontend::TerminalText::Show(text);
  const auto clean = shown.View();
  std::string out;
  out.reserve(clean.size());
  int marks = 0;
  for (std::size_t at = 0; at < clean.size();) {
    const auto decoded = DecodeUtf8(clean.substr(at));
    const bool mark =
        decoded.codepoint >= 0x80 && CharWidth(decoded.codepoint) <= 0;
    marks = mark ? marks + 1 : 0;
    if (marks <= kMaxMarksPerCharacter) out.append(clean, at, decoded.bytes);
    at += decoded.bytes;
  }
  return out;
}

std::string SanitizeUntrustedOneLine(std::string_view text) {
  const auto clean = SanitizeUntrustedOutput(text);
  std::string out;
  out.reserve(clean.size());
  for (const char ch : clean) {
    if (ch == ' ' || ch == '\t' || ch == '\n') {
      if (!out.empty() && out.back() != ' ') out.push_back(' ');
    } else {
      out.push_back(ch);
    }
  }
  if (out.ends_with(' ')) out.pop_back();
  return out;
}

std::string SanitizeDraftOutput(std::string_view text) {
  constexpr std::string_view kJoiner = "\u200d";
  if (!text.contains(kJoiner)) return SanitizeUntrustedOutput(text);
  std::string out;
  std::size_t start = 0;
  for (std::size_t at = 0; at < text.size();) {
    const auto cluster = NextGrapheme(text, at);
    const auto glyph = text.substr(at, cluster.end - at);
    // A joiner followed by another character in the same grapheme joins
    // pictographs. A trailing or isolated joiner remains hidden text.
    const auto join = glyph.find(kJoiner);
    if (join != std::string_view::npos && join > 0 &&
        join + kJoiner.size() < glyph.size()) {
      const auto next = DecodeUtf8(glyph.substr(join + kJoiner.size()));
      if (CharWidth(next.codepoint) < 1) {
        at = cluster.end;
        continue;
      }
      out += SanitizeUntrustedOutput(text.substr(start, at - start));
      out += SanitizeUntrustedOutput(glyph.substr(0, join));
      out += kJoiner;
      start = at + join + kJoiner.size();
    }
    at = cluster.end;
  }
  out += SanitizeUntrustedOutput(text.substr(start));
  return out;
}

std::string RevealUntrusted(std::string_view text, bool keep_newlines) {
  std::string out;
  out.reserve(text.size());
  int marks = 0;
  for (std::size_t at = 0; at < text.size();) {
    const auto byte = static_cast<unsigned char>(text[at]);
    if (byte < 0x80) {
      if (byte == '\t') {
        out += ExpandTabs("\t");
      } else if (!frontend::IsHiddenCharacter(byte) ||
                 (byte == '\n' && keep_newlines)) {
        out.push_back(text[at]);
      } else {
        out += std::format("\\x{:02x}", byte);
      }
      marks = 0;
      ++at;
      continue;
    }
    const auto decoded = DecodeUtf8(text.substr(at));
    if (decoded.bytes == 0 || decoded.codepoint < 0) {
      out += std::format("\\x{:02x}", byte);
      marks = 0;
      ++at;
      continue;
    }
    const bool mark = CharWidth(decoded.codepoint) <= 0;
    marks = mark ? marks + 1 : 0;
    if (frontend::IsHiddenCharacter(static_cast<char32_t>(decoded.codepoint)) ||
        marks > kMaxMarksPerCharacter) {
      out += std::format("\\u{{{:x}}}", decoded.codepoint);
    } else {
      out.append(text, at, decoded.bytes);
    }
    at += decoded.bytes;
  }
  return out;
}

}  // namespace pike::tui
