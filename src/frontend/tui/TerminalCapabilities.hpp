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

enum class ProgramStatusState : std::uint8_t {
  kIdle = 0,
  kWorking,
  kBlocked,
  kDone,
  kError,
  kClear,
};

enum class ProgramStatusBlockedKind : std::uint8_t {
  kPermission = 0,
  kQuestion,
  kAuth,
};

struct ProgramStatus {
  ProgramStatusState state{ProgramStatusState::kIdle};
  std::string app{};
  std::optional<ProgramStatusBlockedKind> kind{};
  std::string message{};

  bool operator==(const ProgramStatus&) const = default;
};

enum class ProgramStatusOverride : std::uint8_t {
  kAuto = 0,
  kForceEnable,
  kForceDisable,
};

inline constexpr std::string_view kProgramStatusQuery = "\x1b]7501;?\x1b\\";

struct TerminalCapabilities {
  ImageProtocol images{ImageProtocol::kNone};
  bool true_color{false};
  bool hyperlinks{false};
  bool clipboard_osc52{false};
  bool hardware_cursor{false};
  bool clear_on_shrink{false};
  int escape_timeout_ms{10};
  ProgramStatusOverride program_status_override{ProgramStatusOverride::kAuto};

  bool operator==(const TerminalCapabilities&) const = default;
};

using EnvLookup = std::function<std::optional<std::string>(std::string_view)>;

// Parses PIKE_PROGRAM_STATUS ("1" -> force enable, "0" -> force disable, else
// auto). `env_lookup` defaults to `std::getenv` when empty.
[[nodiscard]] ProgramStatusOverride ParseProgramStatusOverride(
    EnvLookup env_lookup = {});

// Detects terminal capabilities from environment variables and settings.json,
// honoring PIKE_IMAGE_PROTOCOL, PIKE_TRUE_COLOR, PIKE_HYPERLINKS,
// PIKE_CLIPBOARD_OSC52, PIKE_HARDWARE_CURSOR, PIKE_CLEAR_ON_SHRINK,
// PIKE_TUI_ESC_TIMEOUT, and PIKE_PROGRAM_STATUS. `env_lookup` defaults to
// `std::getenv` when empty.
[[nodiscard]] TerminalCapabilities DetectTerminalCapabilities(
    const pike::config::Settings& settings, EnvLookup env_lookup = {});

// Builds an OSC 0 window title sequence (`\x1b]0;<sanitized>\x07`), replacing
// C0/DEL/C1 control characters with spaces so untrusted session titles cannot
// inject terminal control sequences.
[[nodiscard]] std::string FormatWindowTitle(std::string_view title);

// Builds an OSC 9;4 progress indicator sequence (`\x1b]9;4;3\x07` for active
// indeterminate progress, `\x1b]9;4;0\x07` to clear).
[[nodiscard]] std::string FormatTerminalProgress(bool active);

// Returns true when `sequence` is a terminal reply to `kProgramStatusQuery`
// (`\x1b]7501;?...(\x07|\x1b\\)`).
[[nodiscard]] bool IsProgramStatusReply(std::string_view sequence) noexcept;

// Encodes an OSC 7501 program status sequence (`\x1b]7501;<pairs>\x1b\\`),
// validating `app`, emitting `kind` only for `kBlocked`, replacing control
// characters, trimming, truncating UTF-8 messages to 2048 bytes, and
// base64-encoding `msg=`.
[[nodiscard]] std::string FormatProgramStatus(const ProgramStatus& status);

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
