#include "TerminalRenderer.hpp"

#include <ftxui/screen/screen.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sys/ioctl.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace pike::tui {
namespace {

constexpr int kMinimumWidth = 20;
constexpr int kMaximumWidth = 400;

std::string CursorUp(int rows) {
  if (rows <= 0) {
    return {};
  }
  return "\x1B[" + std::to_string(rows) + "A";
}

std::string CursorRight(int columns) {
  if (columns <= 0) {
    return {};
  }
  return "\x1B[" + std::to_string(columns) + "C";
}

std::vector<std::string> SplitScreenLines(const std::string& text) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t separator = text.find("\r\n", start);
    if (separator == std::string::npos) {
      lines.push_back(text.substr(start));
      break;
    }
    lines.push_back(text.substr(start, separator - start));
    start = separator + 2;
  }
  if (!lines.empty() && lines.back().empty() && text.ends_with("\r\n")) {
    lines.pop_back();
  }
  if (lines.empty()) {
    lines.emplace_back();
  }
  return lines;
}

int ParsePositiveEnvInt(const char* value) {
  if (value == nullptr || value[0] == '\0') {
    return 0;
  }
  char* end = nullptr;
  const long parsed = std::strtol(value, &end, 10);
  if (end == value || *end != '\0' || parsed <= 0 || parsed > 10000) {
    return 0;
  }
  return static_cast<int>(parsed);
}

}  // namespace

int TerminalColumns(int fd) {
  winsize size{};
  if (::ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_col > 0) {
    return std::clamp(static_cast<int>(size.ws_col), kMinimumWidth,
                      kMaximumWidth);
  }
  if (const int parsed = ParsePositiveEnvInt(std::getenv("COLUMNS"));
      parsed > 0) {
    return std::clamp(parsed, kMinimumWidth, kMaximumWidth);
  }
  return 80;
}

TerminalRenderer::TerminalRenderer(int out_fd) : out_fd_(out_fd) {}

int TerminalRows(int fd) {
  winsize size{};
  if (::ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_row > 0) {
    return std::clamp(static_cast<int>(size.ws_row), 6, 200);
  }
  if (const int parsed = ParsePositiveEnvInt(std::getenv("LINES"));
      parsed > 0) {
    return std::clamp(parsed, 6, 200);
  }
  return 24;
}

void TerminalRenderer::SetWidth(int terminal_columns) {
  const int next =
      std::clamp(terminal_columns - 1, kMinimumWidth, kMaximumWidth - 1);
  if (next == width_) {
    return;
  }
  if (previous_rows_ > 0) {
    ClearActive();
  }
  width_ = next;
}

void TerminalRenderer::Write(std::string_view text) {
  std::size_t written = 0;
  while (written < text.size()) {
    const ssize_t chunk =
        ::write(out_fd_, text.data() + written, text.size() - written);
    if (chunk < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    written += static_cast<std::size_t>(chunk);
  }
}

void TerminalRenderer::MoveToTop(std::string& out) const {
  if (previous_rows_ == 0) {
    return;
  }
  out += '\r';
  if (previous_cursor_y_ > 0) {
    out += CursorUp(previous_cursor_y_);
  }
}

void TerminalRenderer::Render(ftxui::Element document) {
  ftxui::Element doc = std::move(document);
  ftxui::Screen screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(width_),
                                               ftxui::Dimension::Fit(doc));
  ftxui::Render(screen, doc);

  std::vector<std::string> current_lines = SplitScreenLines(screen.ToString());
  const int current_rows = static_cast<int>(current_lines.size());
  const ftxui::Screen::Cursor cursor = screen.cursor();
  const bool show_cursor =
      cursor.shape != ftxui::Screen::Cursor::Shape::Hidden && current_rows > 0;
  const int cursor_y = show_cursor ? std::clamp(cursor.y, 0, current_rows - 1)
                                   : std::max(0, current_rows - 1);
  const int cursor_x = show_cursor ? std::max(0, cursor.x) : 0;

  std::string out;
  out.reserve(static_cast<std::size_t>(width_) *
                  static_cast<std::size_t>(current_rows) * 4 +
              128);
  out += "\x1B[?2026h";  // Synchronized output: one atomic frame.
  MoveToTop(out);

  const int max_rows = std::max(previous_rows_, current_rows);
  for (int y = 0; y < max_rows; ++y) {
    const bool has_current = y < current_rows;
    const bool had_previous = y < previous_rows_;
    const bool changed = !has_current || !had_previous ||
                         current_lines[static_cast<std::size_t>(y)] !=
                             previous_lines_[static_cast<std::size_t>(y)];
    if (has_current) {
      if (changed) {
        out += "\r\x1B[2K";
        out += current_lines[static_cast<std::size_t>(y)];
      }
    } else {
      out += "\r\x1B[2K";
    }
    if (y + 1 < max_rows) {
      out += "\r\n";
    }
  }

  if (max_rows > 0) {
    out += '\r';
    const int rows_from_bottom = (max_rows - 1) - cursor_y;
    out += CursorUp(rows_from_bottom);
    out += CursorRight(cursor_x);
  }
  out += show_cursor ? "\x1B[?25h" : "\x1B[?25l";
  out += "\x1B[?2026l";
  Write(out);

  previous_lines_ = std::move(current_lines);
  previous_rows_ = current_rows;
  previous_cursor_y_ = cursor_y;
  previous_cursor_x_ = cursor_x;
}

void TerminalRenderer::CommitBlocks(std::span<const ftxui::Element> blocks) {
  if (blocks.empty()) {
    return;
  }
  ClearActive();
  std::string out;
  for (const ftxui::Element& block : blocks) {
    ftxui::Element doc = block;
    ftxui::Screen screen = ftxui::Screen::Create(
        ftxui::Dimension::Fixed(width_), ftxui::Dimension::Fit(doc));
    ftxui::Render(screen, doc);
    out += screen.ToString();
    out += "\r\n";
  }
  out += "\x1B[?25l";
  Write(out);
}

void TerminalRenderer::ClearActive() {
  if (previous_rows_ <= 0) {
    previous_lines_.clear();
    previous_rows_ = 0;
    previous_cursor_y_ = 0;
    previous_cursor_x_ = 0;
    return;
  }
  std::string out;
  out += "\x1B[?2026h";
  MoveToTop(out);
  for (int y = 0; y < previous_rows_; ++y) {
    out += "\r\x1B[2K";
    if (y + 1 < previous_rows_) {
      out += "\r\n";
    }
  }
  if (previous_rows_ > 1) {
    out += '\r';
    out += CursorUp(previous_rows_ - 1);
  }
  out += "\x1B[?2026l";
  Write(out);
  previous_lines_.clear();
  previous_rows_ = 0;
  previous_cursor_y_ = 0;
  previous_cursor_x_ = 0;
}

void TerminalRenderer::ClearScreen() {
  ClearActive();
  Write("\x1B[2J\x1B[H");
}

void TerminalRenderer::Finish() {
  ClearActive();
  Write("\x1B[?25h\x1B[0m\r\n");
}

}  // namespace pike::tui
