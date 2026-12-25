#include "OperatorPrompt.hpp"

#include "OverlayInternal.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace pike::tui::detail {

void AppendUntrusted(PromptLines& out, const Theme& theme,
                     std::string_view label, std::string_view text, int width,
                     int indent, ThemeToken color) {
  constexpr int kMinTextWidth = 8;
  std::string head = theme.Fg(ThemeToken::kMuted, label);
  int first_width = width - VisibleWidth(label);
  if (first_width < kMinTextWidth) {
    for (auto& line : WrapAnsiText(head, width)) out.push_back(std::move(line));
    head.assign(static_cast<std::size_t>(indent), ' ');
    first_width = width - indent;
  }
  const std::string hanging(static_cast<std::size_t>(indent), ' ');
  const int text_width = std::max(1, std::min(first_width, width - indent));
  bool first = true;
  for (const auto& line : WrapAnsiText(
           RevealUntrusted(text, /*keep_newlines=*/true), text_width)) {
    out.push_back((first ? head : hanging) + theme.Fg(color, line));
    first = false;
  }
  if (first) out.push_back(head);
}

std::string RenderInputLine(const Theme& theme, std::string_view prefix,
                            std::string_view text, int width,
                            CursorPosition& cursor) {
  std::string shown{text};
  const int room = std::max(1, width - VisibleWidth(prefix) - 1);
  if (const int w = VisibleWidth(shown); w > room) {
    shown = "…" + SliceByColumn(shown, w - room + 1, w).text;
  }
  cursor = {.visible = true,
            .row = 0,
            .col = VisibleWidth(prefix) + VisibleWidth(shown)};
  return std::string{prefix} + shown + theme.Inverse(" ");
}

bool ScrollingText::HandleKey(std::string_view key_id,
                              const KeybindingsManager& keys) {
  if (keys.MatchesKeyId(key_id, "tui.select.page_up")) {
    first_ -= page_;  // Append clamps it.
  } else if (keys.MatchesKeyId(key_id, "tui.select.page_down")) {
    first_ += page_;
  } else {
    return false;
  }
  return true;
}

void ScrollingText::Append(PromptLines& out, const PromptLines& body, int room,
                           int width, const Theme& theme,
                           const KeybindingsManager& keys) {
  const int total = static_cast<int>(body.size());
  const int shown = total <= std::max(1, room) ? total : std::max(1, room - 1);
  page_ = shown;
  first_ = std::clamp(first_, 0, total - shown);
  out.insert(out.end(), body.begin() + first_, body.begin() + first_ + shown);
  if (shown == total) return;
  out.push_back(theme.Fg(
      ThemeToken::kWarning,
      TruncateToWidth(std::to_string(total - shown) + " lines hidden (" +
                          std::to_string(first_) + " above, " +
                          std::to_string(total - shown - first_) + " below), " +
                          KeyLabel(&keys, "tui.select.page_up", "PageUp") +
                          "/" +
                          KeyLabel(&keys, "tui.select.page_down", "PageDown") +
                          " to scroll",
                      width)));
}

}  // namespace pike::tui::detail
