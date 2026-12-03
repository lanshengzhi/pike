#pragma once

#include "pike/tui/TuiSession.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::test {

// Minimal test-side ANSI/VT screen interpreter implementing TerminalPort
// (ADR-0011). Reconstructs the visible 2D screen grid and records OSC/host
// side effects so TUI specs verify observable terminal behavior independently
// of DifferentialRenderer internals.
class VirtualTerminal final : public pike::tui::TerminalPort {
 public:
  explicit VirtualTerminal(int cols = 80, int rows = 24)
      : cols_(std::max(1, cols)), rows_(std::max(1, rows)) {
    ClearGrid(main_grid_);
    ClearGrid(alt_grid_);
  }

  void Resize(int cols, int rows) {
    cols_ = std::max(1, cols);
    rows_ = std::max(1, rows);
    ResizeGrid(main_grid_);
    ResizeGrid(alt_grid_);
    row_ = std::clamp(row_, 0, rows_ - 1);
    col_ = std::clamp(col_, 0, cols_ - 1);
  }

  // ---- TerminalPort implementation --------------------------------------
  void WriteOutput(std::string_view bytes) override {
    raw_output_.append(bytes);
    Feed(bytes);
  }

  [[nodiscard]] std::optional<pike::tui::TerminalSize> QuerySize()
      const override {
    return pike::tui::TerminalSize{.columns = cols_, .rows = rows_};
  }

  void ReadClipboardAsync(
      std::function<void(pike::tui::ClipboardPaste)> callback) override {
    ++clipboard_reads_;
    if (callback) {
      callback(next_paste_);
    }
  }

  pike::Result<std::string> EditExternally(
      std::string_view editor_cmd, std::string_view initial_text) override {
    alt_screen_during_edit_ = alt_screen_;
    last_editor_cmd_ = std::string{editor_cmd};
    last_editor_initial_ = std::string{initial_text};
    if (on_edit_) {
      on_edit_();
    }
    if (edit_result_.has_value()) {
      return *edit_result_;
    }
    return std::string{initial_text};
  }

  void SetKeepAwake(bool active) override {
    keep_awake_history_.push_back(active);
  }
  void NotifyTurnComplete() override { ++notify_count_; }
  void SuspendProcess() override {
    alt_screen_during_suspend_ = alt_screen_;
    ++suspend_count_;
    if (on_suspend_) {
      on_suspend_();
    }
  }
  void RequestExit(int code) override { exit_code_ = code; }

  // ---- Test configuration -----------------------------------------------
  void SetNextPaste(pike::tui::ClipboardPaste paste) {
    next_paste_ = std::move(paste);
  }
  void SetEditResult(pike::Result<std::string> result) {
    edit_result_ = std::move(result);
  }
  void SetOnEdit(std::function<void()> hook) { on_edit_ = std::move(hook); }
  void SetOnSuspend(std::function<void()> hook) {
    on_suspend_ = std::move(hook);
  }
  void ClearRawOutput() { raw_output_.clear(); }

  // ---- Observable screen & host state -----------------------------------
  [[nodiscard]] int Columns() const noexcept { return cols_; }
  [[nodiscard]] int Rows() const noexcept { return rows_; }
  [[nodiscard]] bool AltScreen() const noexcept { return alt_screen_; }
  [[nodiscard]] std::optional<bool> AltScreenDuringEdit() const noexcept {
    return alt_screen_during_edit_;
  }
  [[nodiscard]] std::optional<bool> AltScreenDuringSuspend() const noexcept {
    return alt_screen_during_suspend_;
  }
  [[nodiscard]] bool CursorVisible() const noexcept { return cursor_visible_; }
  [[nodiscard]] int CursorRow() const noexcept { return row_; }
  [[nodiscard]] int CursorCol() const noexcept { return col_; }
  [[nodiscard]] const std::string& RawOutput() const noexcept {
    return raw_output_;
  }
  [[nodiscard]] const std::vector<std::string>& OscPayloads() const noexcept {
    return osc_payloads_;
  }
  [[nodiscard]] const std::vector<bool>& KeepAwakeHistory() const noexcept {
    return keep_awake_history_;
  }
  [[nodiscard]] int NotifyCount() const noexcept { return notify_count_; }
  [[nodiscard]] int SuspendCount() const noexcept { return suspend_count_; }
  [[nodiscard]] int ClipboardReads() const noexcept { return clipboard_reads_; }
  [[nodiscard]] std::optional<int> ExitCode() const noexcept {
    return exit_code_;
  }
  [[nodiscard]] const std::string& LastEditorInitial() const noexcept {
    return last_editor_initial_;
  }

  [[nodiscard]] std::string Row(int r) const {
    const auto& g = ActiveGrid();
    if (r < 0 || r >= static_cast<int>(g.size())) {
      return {};
    }
    std::string line;
    for (const auto& cell : g[static_cast<std::size_t>(r)]) {
      line += cell;
    }
    while (!line.empty() && line.back() == ' ') {
      line.pop_back();
    }
    return line;
  }

  [[nodiscard]] std::string ScreenText() const {
    std::string out;
    for (int r = 0; r < rows_; ++r) {
      if (r > 0) {
        out.push_back('\n');
      }
      out += Row(r);
    }
    return out;
  }

  [[nodiscard]] bool Contains(std::string_view needle) const {
    return ScreenText().find(needle) != std::string::npos;
  }

  [[nodiscard]] std::string PlainStreamText() const { return plain_stream_; }

 private:
  using Grid = std::vector<std::vector<std::string>>;

  Grid& ActiveGrid() noexcept { return alt_screen_ ? alt_grid_ : main_grid_; }
  const Grid& ActiveGrid() const noexcept {
    return alt_screen_ ? alt_grid_ : main_grid_;
  }

  void ClearGrid(Grid& g) {
    g.assign(static_cast<std::size_t>(rows_),
             std::vector<std::string>(static_cast<std::size_t>(cols_), " "));
  }

  void ResizeGrid(Grid& g) {
    g.resize(static_cast<std::size_t>(rows_));
    for (auto& line : g) {
      line.resize(static_cast<std::size_t>(cols_), " ");
    }
  }

  void ScrollUp() {
    auto& g = ActiveGrid();
    if (g.empty()) {
      return;
    }
    g.erase(g.begin());
    g.emplace_back(static_cast<std::size_t>(cols_), " ");
  }

  void PutChar(std::string_view utf8_char) {
    if (col_ >= cols_) {
      col_ = 0;
      if (row_ + 1 < rows_) {
        ++row_;
      } else {
        ScrollUp();
      }
    }
    ActiveGrid()[static_cast<std::size_t>(row_)]
                [static_cast<std::size_t>(col_)] = std::string{utf8_char};
    ++col_;
    plain_stream_.append(utf8_char);
  }

  static std::vector<int> ParseParams(std::string_view params) {
    std::vector<int> out;
    int cur = 0;
    bool has_digit = false;
    for (const char ch : params) {
      if (ch >= '0' && ch <= '9') {
        cur = cur * 10 + (ch - '0');
        has_digit = true;
      } else if (ch == ';') {
        out.push_back(has_digit ? cur : 0);
        cur = 0;
        has_digit = false;
      }
    }
    if (has_digit || !params.empty()) {
      out.push_back(has_digit ? cur : 0);
    }
    return out;
  }

  void HandleCsi(std::string_view body, char final_ch) {
    const bool priv = !body.empty() && body[0] == '?';
    if (priv) {
      body.remove_prefix(1);
    }
    const auto params = ParseParams(body);
    const auto param = [&](std::size_t idx, int def) {
      if (idx >= params.size() || params[idx] == 0) {
        return def;
      }
      return params[idx];
    };

    if (priv) {
      for (const int p : params) {
        if (p == 1049) {
          if (final_ch == 'h') {
            alt_screen_ = true;
            ClearGrid(alt_grid_);
            row_ = 0;
            col_ = 0;
          } else if (final_ch == 'l') {
            alt_screen_ = false;
          }
        } else if (p == 25) {
          cursor_visible_ = (final_ch == 'h');
        }
      }
      return;
    }

    switch (final_ch) {
      case 'H':
      case 'f':
        row_ = std::clamp(param(0, 1) - 1, 0, rows_ - 1);
        col_ = std::clamp(param(1, 1) - 1, 0, cols_ - 1);
        break;
      case 'A':
        row_ = std::clamp(row_ - param(0, 1), 0, rows_ - 1);
        break;
      case 'B':
        row_ = std::clamp(row_ + param(0, 1), 0, rows_ - 1);
        break;
      case 'C':
        col_ = std::clamp(col_ + param(0, 1), 0, cols_ - 1);
        break;
      case 'D':
        col_ = std::clamp(col_ - param(0, 1), 0, cols_ - 1);
        break;
      case 'G':
        col_ = std::clamp(param(0, 1) - 1, 0, cols_ - 1);
        break;
      case 'J': {
        const int mode = params.empty() ? 0 : params[0];
        auto& g = ActiveGrid();
        if (mode == 2 || mode == 3) {
          ClearGrid(g);
        } else if (mode == 0) {
          for (int c = col_; c < cols_; ++c) {
            g[static_cast<std::size_t>(row_)][static_cast<std::size_t>(c)] =
                " ";
          }
          for (int r = row_ + 1; r < rows_; ++r) {
            std::fill(g[static_cast<std::size_t>(r)].begin(),
                      g[static_cast<std::size_t>(r)].end(), " ");
          }
        }
        break;
      }
      case 'K': {
        const int mode = params.empty() ? 0 : params[0];
        auto& line = ActiveGrid()[static_cast<std::size_t>(row_)];
        if (mode == 0) {
          for (int c = col_; c < cols_; ++c) {
            line[static_cast<std::size_t>(c)] = " ";
          }
        } else if (mode == 1) {
          for (int c = 0; c <= std::min(col_, cols_ - 1); ++c) {
            line[static_cast<std::size_t>(c)] = " ";
          }
        } else if (mode == 2) {
          std::fill(line.begin(), line.end(), " ");
        }
        break;
      }
      default:
        break;
    }
  }

  void Feed(std::string_view bytes) {
    std::string combined;
    std::string_view input = bytes;
    if (!pending_bytes_.empty()) {
      combined.reserve(pending_bytes_.size() + bytes.size());
      combined.append(pending_bytes_);
      combined.append(bytes);
      pending_bytes_.clear();
      input = combined;
    }

    std::size_t i = 0;
    while (i < input.size()) {
      const unsigned char ch = static_cast<unsigned char>(input[i]);
      if (ch == 0x1b) {
        if (i + 1 >= input.size()) {
          pending_bytes_.assign(input.substr(i));
          break;
        }
        const char next = input[i + 1];
        if (next == '[') {
          std::size_t j = i + 2;
          while (j < input.size() &&
                 !(static_cast<unsigned char>(input[j]) >= 0x40 &&
                   static_cast<unsigned char>(input[j]) <= 0x7e)) {
            ++j;
          }
          if (j < input.size()) {
            HandleCsi(input.substr(i + 2, j - (i + 2)), input[j]);
            i = j + 1;
            continue;
          }
          pending_bytes_.assign(input.substr(i));
          break;
        }
        if (next == ']') {
          std::size_t j = i + 2;
          bool closed = false;
          while (j < input.size()) {
            if (input[j] == '\x07') {
              osc_payloads_.emplace_back(input.substr(i + 2, j - (i + 2)));
              i = j + 1;
              closed = true;
              break;
            }
            if (input[j] == 0x1b && j + 1 < input.size() &&
                input[j + 1] == '\\') {
              osc_payloads_.emplace_back(input.substr(i + 2, j - (i + 2)));
              i = j + 2;
              closed = true;
              break;
            }
            ++j;
          }
          if (closed) {
            continue;
          }
          pending_bytes_.assign(input.substr(i));
          break;
        }
        if (next == '_' || next == 'P') {
          // APC / DCS (e.g., Kitty graphics) terminated by ST (`ESC \`).
          std::size_t j = i + 2;
          bool closed = false;
          while (j + 1 < input.size()) {
            if (input[j] == 0x1b && input[j + 1] == '\\') {
              i = j + 2;
              closed = true;
              break;
            }
            ++j;
          }
          if (closed) {
            continue;
          }
          pending_bytes_.assign(input.substr(i));
          break;
        }
        i += 2;
        continue;
      }
      if (ch == '\r') {
        col_ = 0;
        ++i;
        continue;
      }
      if (ch == '\n') {
        col_ = 0;
        if (row_ + 1 < rows_) {
          ++row_;
        } else {
          ScrollUp();
        }
        plain_stream_.push_back('\n');
        ++i;
        continue;
      }
      if (ch < 0x20) {
        ++i;
        continue;
      }
      // Decode UTF-8 scalar sequence length.
      std::size_t len = 1;
      if ((ch & 0xE0U) == 0xC0U) {
        len = 2;
      } else if ((ch & 0xF0U) == 0xE0U) {
        len = 3;
      } else if ((ch & 0xF8U) == 0xF0U) {
        len = 4;
      }
      if (i + len > input.size()) {
        pending_bytes_.assign(input.substr(i));
        break;
      }
      PutChar(input.substr(i, len));
      i += len;
    }
  }

  int cols_;
  int rows_;
  int row_{0};
  int col_{0};
  bool alt_screen_{false};
  bool cursor_visible_{true};
  Grid main_grid_{};
  Grid alt_grid_{};
  std::string raw_output_{};
  std::string pending_bytes_{};
  std::string plain_stream_{};
  std::vector<std::string> osc_payloads_{};
  std::vector<bool> keep_awake_history_{};
  pike::tui::ClipboardPaste next_paste_{};
  std::optional<pike::Result<std::string>> edit_result_{};
  std::function<void()> on_edit_{};
  std::function<void()> on_suspend_{};
  std::optional<bool> alt_screen_during_edit_{};
  std::optional<bool> alt_screen_during_suspend_{};
  std::string last_editor_cmd_{};
  std::string last_editor_initial_{};
  int notify_count_{0};
  int suspend_count_{0};
  int clipboard_reads_{0};
  std::optional<int> exit_code_{};
};

}  // namespace pike::test
