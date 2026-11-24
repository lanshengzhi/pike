#include "TerminalCapabilities.hpp"

#include "pike/support/ImageUtils.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>

namespace pike::tui {
namespace {

constexpr std::size_t kMaxOsc52EncodedLength = 100000;
constexpr std::size_t kMaxProgramStatusMessageBytes = 2048;
constexpr std::size_t kMaxProgramStatusAppLength = 32;
constexpr int kDefaultEscapeTimeoutMs = 10;
constexpr int kDefaultSshEscapeTimeoutMs = 100;

bool IsUtf8Continuation(unsigned char byte) noexcept {
  return (byte & 0xC0u) == 0x80u;
}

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

    if (b0 >= 0xC2u && b0 <= 0xDFu && i + 1 < text.size()) {
      const auto b1 = static_cast<unsigned char>(text[i + 1]);
      if (IsUtf8Continuation(b1)) {
        if (b0 == 0xC2u && b1 <= 0x9Fu) {
          emit_space();
        } else {
          out.append(text.substr(i, 2));
          in_control_run = false;
        }
        i += 2;
        continue;
      }
    } else if (b0 >= 0xE0u && b0 <= 0xEFu && i + 2 < text.size()) {
      const auto b1 = static_cast<unsigned char>(text[i + 1]);
      const auto b2 = static_cast<unsigned char>(text[i + 2]);
      const bool valid_lead =
          !(b0 == 0xE0u && b1 < 0xA0u) && !(b0 == 0xEDu && b1 >= 0xA0u);
      if (valid_lead && IsUtf8Continuation(b1) && IsUtf8Continuation(b2)) {
        out.append(text.substr(i, 3));
        in_control_run = false;
        i += 3;
        continue;
      }
    } else if (b0 >= 0xF0u && b0 <= 0xF4u && i + 3 < text.size()) {
      const auto b1 = static_cast<unsigned char>(text[i + 1]);
      const auto b2 = static_cast<unsigned char>(text[i + 2]);
      const auto b3 = static_cast<unsigned char>(text[i + 3]);
      const bool valid_lead =
          !(b0 == 0xF0u && b1 < 0x90u) && !(b0 == 0xF4u && b1 > 0x8Fu);
      if (valid_lead && IsUtf8Continuation(b1) && IsUtf8Continuation(b2) &&
          IsUtf8Continuation(b3)) {
        out.append(text.substr(i, 4));
        in_control_run = false;
        i += 4;
        continue;
      }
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

std::string_view TruncateUtf8Bytes(std::string_view text,
                                   std::size_t max_bytes) noexcept {
  if (text.size() <= max_bytes) {
    return text;
  }
  std::size_t i = 0;
  while (i < text.size()) {
    const auto b0 = static_cast<unsigned char>(text[i]);
    std::size_t len = 1;
    if (b0 < 0x80u) {
      len = 1;
    } else if ((b0 & 0xE0u) == 0xC0u && i + 1 < text.size() &&
               IsUtf8Continuation(static_cast<unsigned char>(text[i + 1]))) {
      len = 2;
    } else if ((b0 & 0xF0u) == 0xE0u && i + 2 < text.size() &&
               IsUtf8Continuation(static_cast<unsigned char>(text[i + 1])) &&
               IsUtf8Continuation(static_cast<unsigned char>(text[i + 2]))) {
      len = 3;
    } else if ((b0 & 0xF8u) == 0xF0u && i + 3 < text.size() &&
               IsUtf8Continuation(static_cast<unsigned char>(text[i + 1])) &&
               IsUtf8Continuation(static_cast<unsigned char>(text[i + 2])) &&
               IsUtf8Continuation(static_cast<unsigned char>(text[i + 3]))) {
      len = 4;
    }
    if (i + len > max_bytes) {
      break;
    }
    i += len;
  }
  return text.substr(0, i);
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

std::string ToLower(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (const char c : value) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::optional<std::string> ReadEnv(const EnvLookup& lookup,
                                   std::string_view key) {
  if (lookup) {
    return lookup(key);
  }
  const std::string owned{key};
  const char* val = std::getenv(owned.c_str());
  if (val == nullptr) {
    return std::nullopt;
  }
  return std::string{val};
}

std::string ReadEnvLower(const EnvLookup& lookup, std::string_view key) {
  const auto val = ReadEnv(lookup, key);
  return val.has_value() ? ToLower(*val) : std::string{};
}

bool HasNonEmptyEnv(const EnvLookup& lookup, std::string_view key) {
  const auto val = ReadEnv(lookup, key);
  return val.has_value() && !val->empty();
}

std::optional<bool> ParseBoolOverride(const std::optional<std::string>& raw) {
  if (!raw.has_value() || raw->empty()) {
    return std::nullopt;
  }
  const std::string lower = ToLower(*raw);
  if (lower == "1" || lower == "true") {
    return true;
  }
  if (lower == "0" || lower == "false") {
    return false;
  }
  return std::nullopt;
}

std::optional<ImageProtocol> ParseImageOverride(
    const std::optional<std::string>& raw) {
  if (!raw.has_value() || raw->empty()) {
    return std::nullopt;
  }
  const std::string lower = ToLower(*raw);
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

void WriteAll(int fd, std::string_view text) {
  std::size_t written = 0;
  while (written < text.size()) {
    const ssize_t chunk =
        ::write(fd, text.data() + written, text.size() - written);
    if (chunk < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;
    }
    written += static_cast<std::size_t>(chunk);
  }
}

bool IsKittyCapableTerminal(const EnvLookup& env_lookup,
                            std::string_view term_program,
                            std::string_view term) {
  if (term_program == "rex" || term_program == "kitty" ||
      term_program == "ghostty" || term_program == "wezterm" ||
      term_program == "warpterminal") {
    return true;
  }
  if (term_program == "orca" &&
      ReadEnvLower(env_lookup, "ORCA_IMAGE_PROTOCOL") == "kitty") {
    return true;
  }
  return HasNonEmptyEnv(env_lookup, "KITTY_WINDOW_ID") ||
         term.find("ghostty") != std::string_view::npos ||
         HasNonEmptyEnv(env_lookup, "GHOSTTY_RESOURCES_DIR") ||
         HasNonEmptyEnv(env_lookup, "WEZTERM_PANE") ||
         HasNonEmptyEnv(env_lookup, "WARP_SESSION_ID") ||
         HasNonEmptyEnv(env_lookup, "WARP_TERMINAL_SESSION_UUID");
}

bool IsModernHyperlinkTerminal(const EnvLookup& env_lookup,
                               std::string_view term_program,
                               std::string_view term) {
  return HasNonEmptyEnv(env_lookup, "WT_SESSION") ||
         term_program == "alacritty" || term.starts_with("alacritty") ||
         HasNonEmptyEnv(env_lookup, "ALACRITTY_WINDOW_ID") ||
         term_program == "vscode" || term_program == "zed";
}

void DetectBaseCapabilities(const EnvLookup& env_lookup,
                            TerminalCapabilities& caps) {
  const std::string term_program = ReadEnvLower(env_lookup, "TERM_PROGRAM");
  const std::string term_emulator =
      ReadEnvLower(env_lookup, "TERMINAL_EMULATOR");
  const std::string term = ReadEnvLower(env_lookup, "TERM");
  const std::string color_term = ReadEnvLower(env_lookup, "COLORTERM");
  const bool has_truecolor_hint =
      color_term == "truecolor" || color_term == "24bit" ||
      (term.size() >= 7 && term.ends_with("-direct"));

  // Auto-detect base capabilities matching pi's terminal-image.ts.
  // Multiplexers (`tmux` / `screen`) disable images and hyperlinks cleanly,
  // matching the conservative default fallback.
  if (HasNonEmptyEnv(env_lookup, "TMUX") || term.starts_with("tmux") ||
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
  } else if (IsKittyCapableTerminal(env_lookup, term_program, term)) {
    caps.images = ImageProtocol::kKitty;
    caps.true_color = true;
    caps.hyperlinks = true;
  } else if (HasNonEmptyEnv(env_lookup, "ITERM_SESSION_ID") ||
             term_program == "iterm.app") {
    caps.images = ImageProtocol::kITerm2;
    caps.true_color = true;
    caps.hyperlinks = true;
  } else if (IsModernHyperlinkTerminal(env_lookup, term_program, term)) {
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

bool TerminalSupportsOsc9(const EnvLookup& env_lookup) {
  // Kitty consumes unsupported OSC 9 including its BEL terminator, so detect
  // OSC 9 support positively instead of assuming every modern terminal has it.
  const std::string term_program = ReadEnvLower(env_lookup, "TERM_PROGRAM");
  if (term_program == "iterm.app" || term_program == "ghostty" ||
      term_program == "wezterm" || term_program == "warpterminal") {
    return true;
  }
  return HasNonEmptyEnv(env_lookup, "GHOSTTY_RESOURCES_DIR") ||
         HasNonEmptyEnv(env_lookup, "GHOSTTY_BIN_DIR") ||
         HasNonEmptyEnv(env_lookup, "WEZTERM_EXECUTABLE") ||
         HasNonEmptyEnv(env_lookup, "WEZTERM_PANE");
}

}  // namespace

ProgramStatusOverride ParseProgramStatusOverride(EnvLookup env_lookup) {
  const std::optional<std::string> raw =
      ReadEnv(env_lookup, "PIKE_PROGRAM_STATUS");
  if (raw.has_value()) {
    if (*raw == "1") {
      return ProgramStatusOverride::kForceEnable;
    }
    if (*raw == "0") {
      return ProgramStatusOverride::kForceDisable;
    }
  }
  return ProgramStatusOverride::kAuto;
}

TerminalCapabilities DetectTerminalCapabilities(
    const pike::config::Settings& settings, EnvLookup env_lookup) {
  TerminalCapabilities caps;
  DetectBaseCapabilities(env_lookup, caps);

  // Apply config.json overrides (when not "auto").
  if (settings.tui.terminal.images.has_value() &&
      ToLower(*settings.tui.terminal.images) != "auto") {
    if (const auto parsed = ParseImageOverride(settings.tui.terminal.images)) {
      caps.images = *parsed;
    }
  }
  if (settings.tui.terminal.true_color.has_value() &&
      ToLower(*settings.tui.terminal.true_color) != "auto") {
    if (const auto parsed =
            ParseBoolOverride(settings.tui.terminal.true_color)) {
      caps.true_color = *parsed;
    }
  }
  if (settings.tui.terminal.hyperlinks.has_value() &&
      ToLower(*settings.tui.terminal.hyperlinks) != "auto") {
    if (const auto parsed =
            ParseBoolOverride(settings.tui.terminal.hyperlinks)) {
      caps.hyperlinks = *parsed;
    }
  }

  // Apply explicit PIKE_* env overrides (highest precedence).
  if (const auto img =
          ParseImageOverride(ReadEnv(env_lookup, "PIKE_IMAGE_PROTOCOL"))) {
    caps.images = *img;
  }
  if (const auto tc =
          ParseBoolOverride(ReadEnv(env_lookup, "PIKE_TRUE_COLOR"))) {
    caps.true_color = *tc;
  }
  if (const auto hl =
          ParseBoolOverride(ReadEnv(env_lookup, "PIKE_HYPERLINKS"))) {
    caps.hyperlinks = *hl;
  }

  // OSC 52 clipboard: enabled by default so clipboard copies stay strictly
  // non-blocking on the single-threaded reactor (disable via
  // PIKE_CLIPBOARD_OSC52=0).
  if (const auto osc52 =
          ParseBoolOverride(ReadEnv(env_lookup, "PIKE_CLIPBOARD_OSC52"))) {
    caps.clipboard_osc52 = *osc52;
  } else {
    caps.clipboard_osc52 = true;
  }

  // Hardware cursor.
  if (const auto hc =
          ParseBoolOverride(ReadEnv(env_lookup, "PIKE_HARDWARE_CURSOR"))) {
    caps.hardware_cursor = *hc;
  } else if (settings.tui.show_hardware_cursor.has_value()) {
    caps.hardware_cursor = *settings.tui.show_hardware_cursor;
  } else {
    caps.hardware_cursor = false;
  }

  // Clear on shrink.
  if (const auto cos =
          ParseBoolOverride(ReadEnv(env_lookup, "PIKE_CLEAR_ON_SHRINK"))) {
    caps.clear_on_shrink = *cos;
  } else {
    caps.clear_on_shrink = settings.tui.terminal.clear_on_shrink;
  }

  // Escape sequence reassembly timeout.
  caps.escape_timeout_ms = (HasNonEmptyEnv(env_lookup, "SSH_CONNECTION") ||
                            HasNonEmptyEnv(env_lookup, "SSH_TTY"))
                               ? kDefaultSshEscapeTimeoutMs
                               : kDefaultEscapeTimeoutMs;
  if (const auto raw_timeout = ReadEnv(env_lookup, "PIKE_TUI_ESC_TIMEOUT");
      raw_timeout.has_value() && !raw_timeout->empty()) {
    char* end = nullptr;
    const long parsed = std::strtol(raw_timeout->c_str(), &end, 10);
    if (end != raw_timeout->c_str() && *end == '\0' && parsed > 0 &&
        parsed <= 5000) {
      caps.escape_timeout_ms = static_cast<int>(parsed);
    }
  }

  // OSC 7501 program status protocol override.
  caps.program_status_override = ParseProgramStatusOverride(env_lookup);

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
  const std::string_view truncated =
      TruncateUtf8Bytes(trimmed, kMaxProgramStatusMessageBytes);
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

pike::Status CopyToClipboard(std::string_view text,
                             const TerminalCapabilities& caps, int out_fd,
                             EnvLookup /*env_lookup*/) {
  if (!caps.clipboard_osc52) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "Clipboard disabled (PIKE_CLIPBOARD_OSC52=0)");
  }
  PIKE_ASSIGN_OR_RETURN(std::string seq, FormatOsc52Clipboard(text));
  if (out_fd >= 0) {
    WriteAll(out_fd, seq);
  }
  return pike::Ok();
}

std::string FormatCompletionNotification(bool is_tty, EnvLookup env_lookup) {
  if (!is_tty) {
    return {};
  }
  if (ReadEnvLower(env_lookup, "TERM") == "dumb") {
    return {};
  }
  const std::string configured = ReadEnvLower(env_lookup, "PIKE_NOTIFY");
  if (configured == "off") {
    return {};
  }

  constexpr std::string_view kBel = "\x07";
  constexpr std::string_view kOsc9 = "\x1b]9;pike: ready\x07";
  // In tmux DCS passthrough, the inner leading ESC is doubled.
  constexpr std::string_view kTmuxOsc9 =
      "\x1bPtmux;\x1b\x1b]9;pike: ready\x07\x1b\\";
  const bool in_tmux = HasNonEmptyEnv(env_lookup, "TMUX");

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
  return std::string{TerminalSupportsOsc9(env_lookup) ? kOsc9 : kBel};
}

}  // namespace pike::tui
