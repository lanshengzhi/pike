#include "OverlayInternal.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "Unicode.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace pike::tui::detail {
namespace {

std::string ApplySelectedBg(std::string_view fitted, const Theme& theme) {
  const std::string bg = theme.BgSgr(ThemeToken::kSelectedBg);
  if (bg.empty()) return std::string{fitted};
  std::string out = bg;
  out.reserve(bg.size() * 2 + fitted.size() + 8);
  for (std::size_t pos = 0; pos < fitted.size();) {
    const std::size_t reset = fitted.find("\x1b[0m", pos);
    if (reset == std::string_view::npos) {
      out.append(fitted.substr(pos));
      break;
    }
    out.append(fitted.substr(pos, reset - pos));
    out += "\x1b[0m" + bg;
    pos = reset + 4;
  }
  out += "\x1b[0m";
  return out;
}

}  // namespace

ModalFrame::ModalFrame(const Theme& theme, int screen_w, int screen_h,
                       std::string_view title)
    : theme_(theme),
      box_w_(std::clamp(screen_w - 4, 24, 92)),
      inner_w_(std::max(10, box_w_ - 4)),
      max_h_(std::clamp(screen_h - 4, 6, 24)) {
  lines_.push_back(BorderLine("┌", "┐"));
  Row(theme_.Bold(
      theme_.Fg(ThemeToken::kAccent, SanitizeUntrustedOutput(title))));
}

std::string ModalFrame::BorderLine(const char* left, const char* right) const {
  return theme_.Fg(ThemeToken::kBorderAccent,
                   std::string{left} + RepeatRule(box_w_ - 2) + right);
}

void ModalFrame::ItemRow(bool selected, std::string_view content) {
  std::string fitted = PadToWidth(TruncateToWidth(content, inner_w_), inner_w_);
  if (selected) fitted = ApplySelectedBg(fitted, theme_);
  lines_.push_back(theme_.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
                   theme_.Fg(ThemeToken::kBorderAccent, " │"));
}

void ModalFrame::StatusBanner(std::string_view text, ThemeToken color) {
  if (!text.empty()) {
    Row(theme_.Fg(color, "  " + SanitizeUntrustedOneLine(text)));
  }
}

void ModalFrame::InputRow(std::string_view label, std::string_view value,
                          ThemeToken label_color) {
  Row(theme_.Fg(label_color, label) +
      theme_.Fg(ThemeToken::kText, SanitizeUntrustedOutput(value)) +
      theme_.Fg(ThemeToken::kAccent, "_"));
}

void ModalFrame::WrappedBlock(std::string_view text, int max_lines,
                              ThemeToken color) {
  if (text.empty() || max_lines <= 0) return;
  const auto wrapped = WrapAnsiText(text, std::max(8, inner_w_ - 2));
  const int count = std::min(static_cast<int>(wrapped.size()), max_lines);
  for (int i = 0; i < count; ++i) {
    std::string line = wrapped[static_cast<std::size_t>(i)];
    if (i == count - 1 && static_cast<int>(wrapped.size()) > count) {
      line = TruncateToWidth(line, std::max(4, inner_w_ - 5)) + "...";
    }
    Row("  " + theme_.Fg(color, line));
  }
}

void ModalFrame::Footer(std::string_view text, bool raw_styled, bool wrap) {
  if (!wrap) {
    Row(raw_styled ? text : std::string_view{theme_.Dim(text)});
    return;
  }
  for (const std::string& f : WrapAnsiText(text, inner_w_)) {
    Row(raw_styled ? std::string_view{f} : std::string_view{theme_.Dim(f)});
  }
}

OverlaySpec ModalFrame::Finish() {
  lines_.push_back(BorderLine("└", "┘"));
  return {.lines = std::move(lines_), .width = box_w_, .max_height = max_h_};
}

std::string DisplayTextInput(const TextInputState& input) {
  if (!input.masked) return SanitizeUntrustedOneLine(input.value);
  const std::size_t n = CountCodepoints(input.value);
  std::string out;
  out.reserve(n * 3);
  for (std::size_t i = 0; i < n; ++i) out += "•";
  return out;
}

}  // namespace pike::tui::detail
