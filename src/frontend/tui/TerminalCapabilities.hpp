#pragma once

#include "pike/config/Settings.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tui {

enum class ImageProtocol : std::uint8_t {
  kNone = 0,
  kKitty,
  kITerm2,
};

struct TerminalCapabilities {
  ImageProtocol images{ImageProtocol::kNone};
  bool true_color{false};
  bool hyperlinks{false};
  bool clipboard_osc52{false};
  bool hardware_cursor{false};
  bool clear_on_shrink{false};
  int escape_timeout_ms{10};

  bool operator==(const TerminalCapabilities&) const = default;
};

using EnvLookup = std::function<std::optional<std::string>(std::string_view)>;

// Detects terminal capabilities from environment variables and settings.json,
// honoring PIKE_IMAGE_PROTOCOL, PIKE_TRUE_COLOR, PIKE_HYPERLINKS,
// PIKE_CLIPBOARD_OSC52, PIKE_HARDWARE_CURSOR, PIKE_CLEAR_ON_SHRINK, and
// PIKE_TUI_ESC_TIMEOUT. `env_lookup` defaults to `std::getenv` when empty.
[[nodiscard]] TerminalCapabilities DetectTerminalCapabilities(
    const pike::config::Settings& settings, EnvLookup env_lookup = {});

// Builds the OSC 52 clipboard escape sequence (`\x1b]52;c;<base64>\x07`), or
// fails when the encoded payload exceeds the 100 KB OSC 52 safety cap.
[[nodiscard]] pike::Result<std::string> FormatOsc52Clipboard(
    std::string_view text);

// Copies `text` to the clipboard: uses OSC 52 when `caps.clipboard_osc52` is
// enabled or headless, and also attempts Linux clipboard tools (`wl-copy`,
// `xclip`, `xsel`) when a display is present.
[[nodiscard]] pike::Status CopyToClipboard(std::string_view text,
                                           const TerminalCapabilities& caps,
                                           int out_fd,
                                           EnvLookup env_lookup = {});

// Builds the terminal completion notification sequence (`\x07`, OSC 9, or
// tmux DCS-wrapped OSC 9), or an empty string when notifications are disabled
// (non-TTY, `TERM=dumb`, or `PIKE_NOTIFY=off`). Honors `PIKE_NOTIFY` (`auto`,
// `bel`, `osc9`, `off`).
[[nodiscard]] std::string FormatCompletionNotification(
    bool is_tty, EnvLookup env_lookup = {});

}  // namespace pike::tui
