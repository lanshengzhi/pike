#include "TerminalCapabilities.hpp"

#include "Unicode.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>

namespace pike::tui {
namespace {

constexpr std::size_t kMaxOsc52EncodedLength = 100000;
constexpr std::size_t kMaxProgramStatusMessageBytes = 2048;
constexpr std::size_t kMaxProgramStatusAppLength = 32;
constexpr int kDefaultEscapeTimeoutMs = 10;
constexpr int kDefaultSshEscapeTimeoutMs = 100;

// Replaces each contiguous run of C0 (0x00..0x1F), DEL (0x7F), and C1
// (U+0080..U+009F in UTF-8 or raw 0x80..0x9F bytes) with a single space while
// preserving valid multi-byte UTF-8 characters.
std::string ReplaceControlCharacters(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool in_control_run = false;
  auto emit_space = [&]() {
    if (!in_control_run) {
      out.push_back(' ');
      in_control_run = true;
    }
  };

  std::size_t i = 0;
  while (i < text.size()) {
    const auto b0 = static_cast<unsigned char>(text[i]);
    if (b0 < 0x80u) {
      if (b0 <= 0x1Fu || b0 == 0x7Fu) {
        emit_space();
      } else {
        out.push_back(static_cast<char>(b0));
        in_control_run = false;
      }
      ++i;
      continue;
    }

    const Utf8Decoded decoded = DecodeUtf8(text.substr(i));
    if (decoded.bytes > 0U) {
      if (decoded.codepoint >= 0x80 && decoded.codepoint <= 0x9F) {
        emit_space();
      } else {
        out.append(text.substr(i, decoded.bytes));
        in_control_run = false;
      }
      i += decoded.bytes;
      continue;
    }

    if (b0 >= 0x80u && b0 <= 0x9Fu) {
      emit_space();
    } else {
      out.push_back(static_cast<char>(b0));
      in_control_run = false;
    }
    ++i;
  }
  return out;
}

std::string_view TrimAsciiSpaces(std::string_view text) noexcept {
  while (!text.empty() && text.front() == ' ') {
    text.remove_prefix(1);
  }
  while (!text.empty() && text.back() == ' ') {
    text.remove_suffix(1);
  }
  return text;
}

bool IsValidProgramStatusApp(std::string_view app) noexcept {
  if (app.empty() || app.size() > kMaxProgramStatusAppLength) {
    return false;
  }
  for (const char c : app) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '.' ||
                    c == '+' || c == '-';
    if (!ok) {
      return false;
    }
  }
  return true;
}

std::string_view ProgramStatusStateName(ProgramStatusState state) noexcept {
  switch (state) {
    case ProgramStatusState::kIdle:
      return "idle";
    case ProgramStatusState::kWorking:
      return "working";
    case ProgramStatusState::kBlocked:
      return "blocked";
    case ProgramStatusState::kDone:
      return "done";
    case ProgramStatusState::kError:
      return "error";
    case ProgramStatusState::kClear:
      return "clear";
  }
  return "idle";
}

std::string_view ProgramStatusBlockedKindName(
    ProgramStatusBlockedKind kind) noexcept {
  switch (kind) {
    case ProgramStatusBlockedKind::kPermission:
      return "permission";
    case ProgramStatusBlockedKind::kQuestion:
      return "question";
    case ProgramStatusBlockedKind::kAuth:
      return "auth";
  }
  return "auth";
}

std::optional<std::string_view> ReadEnv(const char* key) noexcept {
  const char* val = std::getenv(key);
  if (val == nullptr) {
    return std::nullopt;
  }
  return std::string_view{val};
}

std::string ReadEnvLower(const char* key) {
  const auto val = ReadEnv(key);
  return val.has_value() ? pike::ToLowerAscii(*val) : std::string{};
}

bool HasNonEmptyEnv(const char* key) noexcept {
  const auto val = ReadEnv(key);
  return val.has_value() && !val->empty();
}

std::optional<bool> ParseBoolOverride(std::optional<std::string_view> raw) {
  if (!raw.has_value() || raw->empty()) {
    return std::nullopt;
  }
  const std::string lower = pike::ToLowerAscii(*raw);
  if (lower == "1" || lower == "true") {
    return true;
  }
  if (lower == "0" || lower == "false") {
    return false;
  }
  return std::nullopt;
}

std::optional<ImageProtocol> ParseImageOverride(
    std::optional<std::string_view> raw) {
  if (!raw.has_value() || raw->empty()) {
    return std::nullopt;
  }
  const std::string lower = pike::ToLowerAscii(*raw);
  if (lower == "kitty") {
    return ImageProtocol::kKitty;
  }
  if (lower == "iterm2") {
    return ImageProtocol::kITerm2;
  }
  if (lower == "none" || lower == "0" || lower == "false") {
    return ImageProtocol::kNone;
  }
  return std::nullopt;
}

bool IsKittyCapableTerminal(std::string_view term_program,
                            std::string_view term) {
  if (term_program == "rex" || term_program == "kitty" ||
      term_program == "ghostty" || term_program == "wezterm" ||
      term_program == "warpterminal") {
    return true;
  }
  if (term_program == "orca" &&
      ReadEnvLower("ORCA_IMAGE_PROTOCOL") == "kitty") {
    return true;
  }
  return HasNonEmptyEnv("KITTY_WINDOW_ID") ||
         term.find("ghostty") != std::string_view::npos ||
         HasNonEmptyEnv("GHOSTTY_RESOURCES_DIR") ||
         HasNonEmptyEnv("WEZTERM_PANE") || HasNonEmptyEnv("WARP_SESSION_ID") ||
         HasNonEmptyEnv("WARP_TERMINAL_SESSION_UUID");
}

bool IsModernHyperlinkTerminal(std::string_view term_program,
                               std::string_view term) {
  return HasNonEmptyEnv("WT_SESSION") || term_program == "alacritty" ||
         term.starts_with("alacritty") ||
         HasNonEmptyEnv("ALACRITTY_WINDOW_ID") || term_program == "vscode" ||
         term_program == "zed";
}

void DetectBaseCapabilities(TerminalCapabilities& caps) {
  const std::string term_program = ReadEnvLower("TERM_PROGRAM");
  const std::string term_emulator = ReadEnvLower("TERMINAL_EMULATOR");
  const std::string term = ReadEnvLower("TERM");
  const std::string color_term = ReadEnvLower("COLORTERM");
  const bool has_truecolor_hint =
      color_term == "truecolor" || color_term == "24bit" ||
      (term.size() >= 7 && term.ends_with("-direct"));

  // Auto-detect base terminal capabilities.
  // Multiplexers (`tmux` / `screen`) disable images and hyperlinks cleanly,
  // matching the conservative default fallback.
  if (HasNonEmptyEnv("TMUX") || term.starts_with("tmux") ||
      term.starts_with("screen")) {
    caps.images = ImageProtocol::kNone;
    caps.true_color = has_truecolor_hint;
    caps.hyperlinks = false;
    return;
  }
  if (term_program == "herdr") {
    caps.images = ImageProtocol::kKitty;
    caps.true_color = has_truecolor_hint;
    caps.hyperlinks = true;
  } else if (IsKittyCapableTerminal(term_program, term)) {
    caps.images = ImageProtocol::kKitty;
    caps.true_color = true;
    caps.hyperlinks = true;
  } else if (HasNonEmptyEnv("ITERM_SESSION_ID") ||
             term_program == "iterm.app") {
    caps.images = ImageProtocol::kITerm2;
    caps.true_color = true;
    caps.hyperlinks = true;
  } else if (IsModernHyperlinkTerminal(term_program, term)) {
    caps.images = ImageProtocol::kNone;
    caps.true_color = true;
    caps.hyperlinks = true;
  } else if (term_emulator == "jetbrains-jediterm") {
    caps.images = ImageProtocol::kNone;
    caps.true_color = true;
    caps.hyperlinks = false;
  } else {
    caps.images = ImageProtocol::kNone;
    caps.true_color = has_truecolor_hint;
    caps.hyperlinks = false;
  }
}

bool TerminalSupportsOsc9() {
  // Kitty consumes unsupported OSC 9 including its BEL terminator, so detect
  // OSC 9 support positively instead of assuming every modern terminal has it.
  const std::string term_program = ReadEnvLower("TERM_PROGRAM");
  if (term_program == "iterm.app" || term_program == "ghostty" ||
      term_program == "wezterm" || term_program == "warpterminal") {
    return true;
  }
  return HasNonEmptyEnv("GHOSTTY_RESOURCES_DIR") ||
         HasNonEmptyEnv("GHOSTTY_BIN_DIR") ||
         HasNonEmptyEnv("WEZTERM_EXECUTABLE") || HasNonEmptyEnv("WEZTERM_PANE");
}

ProgramStatusOverride ParseProgramStatusOverride() noexcept {
  if (const auto raw = ReadEnv("PIKE_PROGRAM_STATUS"); raw.has_value()) {
    if (*raw == "1") {
      return ProgramStatusOverride::kForceEnable;
    }
    if (*raw == "0") {
      return ProgramStatusOverride::kForceDisable;
    }
  }
  return ProgramStatusOverride::kAuto;
}

}  // namespace

TerminalCapabilities DetectTerminalCapabilities(
    const pike::config::Settings& settings) {
  TerminalCapabilities caps;
  DetectBaseCapabilities(caps);

  // Apply config.json overrides (when not "auto").
  if (settings.tui.terminal.images.has_value() &&
      pike::ToLowerAscii(*settings.tui.terminal.images) != "auto") {
    if (const auto parsed = ParseImageOverride(*settings.tui.terminal.images)) {
      caps.images = *parsed;
    }
  }
  if (settings.tui.terminal.true_color.has_value() &&
      pike::ToLowerAscii(*settings.tui.terminal.true_color) != "auto") {
    if (const auto parsed =
            ParseBoolOverride(*settings.tui.terminal.true_color)) {
      caps.true_color = *parsed;
    }
  }
  if (settings.tui.terminal.hyperlinks.has_value() &&
      pike::ToLowerAscii(*settings.tui.terminal.hyperlinks) != "auto") {
    if (const auto parsed =
            ParseBoolOverride(*settings.tui.terminal.hyperlinks)) {
      caps.hyperlinks = *parsed;
    }
  }

  // Apply explicit PIKE_* env overrides (highest precedence).
  if (const auto img = ParseImageOverride(ReadEnv("PIKE_IMAGE_PROTOCOL"))) {
    caps.images = *img;
  }
  if (const auto tc = ParseBoolOverride(ReadEnv("PIKE_TRUE_COLOR"))) {
    caps.true_color = *tc;
  }
  if (const auto hl = ParseBoolOverride(ReadEnv("PIKE_HYPERLINKS"))) {
    caps.hyperlinks = *hl;
  }

  // OSC 52 clipboard: enabled by default so clipboard copies stay strictly
  // non-blocking on the single-threaded reactor (disable via
  // PIKE_CLIPBOARD_OSC52=0).
  if (const auto osc52 = ParseBoolOverride(ReadEnv("PIKE_CLIPBOARD_OSC52"))) {
    caps.clipboard_osc52 = *osc52;
  } else {
    caps.clipboard_osc52 = true;
  }

  // Hardware cursor.
  if (const auto hc = ParseBoolOverride(ReadEnv("PIKE_HARDWARE_CURSOR"))) {
    caps.hardware_cursor = *hc;
  } else if (settings.tui.show_hardware_cursor.has_value()) {
    caps.hardware_cursor = *settings.tui.show_hardware_cursor;
  } else {
    caps.hardware_cursor = false;
  }

  // Clear on shrink.
  if (const auto cos = ParseBoolOverride(ReadEnv("PIKE_CLEAR_ON_SHRINK"))) {
    caps.clear_on_shrink = *cos;
  } else {
    caps.clear_on_shrink = settings.tui.terminal.clear_on_shrink;
  }

  // Escape sequence reassembly timeout.
  caps.escape_timeout_ms =
      (HasNonEmptyEnv("SSH_CONNECTION") || HasNonEmptyEnv("SSH_TTY"))
          ? kDefaultSshEscapeTimeoutMs
          : kDefaultEscapeTimeoutMs;
  if (const char* raw_timeout = std::getenv("PIKE_TUI_ESC_TIMEOUT");
      raw_timeout != nullptr && raw_timeout[0] != '\0') {
    char* end = nullptr;
    const long parsed = std::strtol(raw_timeout, &end, 10);
    if (end != raw_timeout && *end == '\0' && parsed > 0 && parsed <= 5000) {
      caps.escape_timeout_ms = static_cast<int>(parsed);
    }
  }

  // OSC 7501 program status protocol override.
  caps.program_status_override = ParseProgramStatusOverride();

  return caps;
}

std::string FormatWindowTitle(std::string_view title) {
  return "\x1b]0;" + ReplaceControlCharacters(title) + "\x07";
}

std::string FormatTerminalProgress(bool active) {
  return active ? "\x1b]9;4;3\x07" : "\x1b]9;4;0\x07";
}

bool IsProgramStatusReply(std::string_view sequence) noexcept {
  constexpr std::string_view kPrefix = "\x1b]7501;?";
  if (!sequence.starts_with(kPrefix)) {
    return false;
  }
  std::size_t terminator_len = 0;
  if (sequence.size() >= kPrefix.size() + 1 && sequence.back() == '\x07') {
    terminator_len = 1;
  } else if (sequence.size() >= kPrefix.size() + 2 &&
             sequence.ends_with("\x1b\\")) {
    terminator_len = 2;
  } else {
    return false;
  }
  const std::string_view body = sequence.substr(
      kPrefix.size(), sequence.size() - kPrefix.size() - terminator_len);
  return body.find('\x07') == std::string_view::npos &&
         body.find('\x1b') == std::string_view::npos;
}

std::string FormatProgramStatus(const ProgramStatus& status) {
  std::string seq = "\x1b]7501;state=";
  seq += ProgramStatusStateName(status.state);

  if (IsValidProgramStatusApp(status.app)) {
    seq += ":app=";
    seq += status.app;
  }
  if (status.state == ProgramStatusState::kBlocked && status.kind.has_value()) {
    seq += ":kind=";
    seq += ProgramStatusBlockedKindName(*status.kind);
  }
  const std::string sanitized = ReplaceControlCharacters(status.message);
  const std::string_view trimmed = TrimAsciiSpaces(sanitized);
  const std::string_view truncated = trimmed.substr(
      0U, pike::utf8::SafeCutHead(trimmed, kMaxProgramStatusMessageBytes));
  if (!truncated.empty()) {
    const std::span<const std::uint8_t> bytes(
        reinterpret_cast<const std::uint8_t*>(truncated.data()),
        truncated.size());
    seq += ":msg=";
    seq += pike::Base64Encode(bytes);
  }
  seq += "\x1b\\";
  return seq;
}

pike::Result<std::string> FormatOsc52Clipboard(std::string_view text) {
  const std::span<const std::uint8_t> bytes(
      reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
  const std::string encoded = pike::Base64Encode(bytes);
  if (encoded.size() > kMaxOsc52EncodedLength) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Clipboard unavailable: text exceeds OSC 52 size limit");
  }
  return "\x1b]52;c;" + encoded + "\x07";
}

std::string FormatCompletionNotification(bool is_tty) {
  if (!is_tty) {
    return {};
  }
  if (ReadEnvLower("TERM") == "dumb") {
    return {};
  }
  const std::string configured = ReadEnvLower("PIKE_NOTIFY");
  if (configured == "off") {
    return {};
  }

  constexpr std::string_view kBel = "\x07";
  constexpr std::string_view kOsc9 = "\x1b]9;pike: ready\x07";
  // In tmux DCS passthrough, the inner leading ESC is doubled.
  constexpr std::string_view kTmuxOsc9 =
      "\x1bPtmux;\x1b\x1b]9;pike: ready\x07\x1b\\";
  const bool in_tmux = HasNonEmptyEnv("TMUX");

  if (configured == "bel") {
    return std::string{kBel};
  }
  if (configured == "osc9") {
    return std::string{in_tmux ? kTmuxOsc9 : kOsc9};
  }
  // Auto mode: tmux may drop DCS passthrough, so use BEL under tmux.
  if (in_tmux) {
    return std::string{kBel};
  }
  return std::string{TerminalSupportsOsc9() ? kOsc9 : kBel};
}

}  // namespace pike::tui
