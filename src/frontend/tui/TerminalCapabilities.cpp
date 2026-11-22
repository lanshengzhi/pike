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
constexpr int kDefaultEscapeTimeoutMs = 10;
constexpr int kDefaultSshEscapeTimeoutMs = 100;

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

TerminalCapabilities DetectTerminalCapabilities(
    const pike::config::Settings& settings, EnvLookup env_lookup) {
  TerminalCapabilities caps;
  DetectBaseCapabilities(env_lookup, caps);

  // Apply settings.json overrides (when not "auto").
  if (settings.terminal.images.has_value() &&
      ToLower(*settings.terminal.images) != "auto") {
    if (const auto parsed = ParseImageOverride(settings.terminal.images)) {
      caps.images = *parsed;
    }
  }
  if (settings.terminal.true_color.has_value() &&
      ToLower(*settings.terminal.true_color) != "auto") {
    if (const auto parsed = ParseBoolOverride(settings.terminal.true_color)) {
      caps.true_color = *parsed;
    }
  }
  if (settings.terminal.hyperlinks.has_value() &&
      ToLower(*settings.terminal.hyperlinks) != "auto") {
    if (const auto parsed = ParseBoolOverride(settings.terminal.hyperlinks)) {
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
  } else if (settings.show_hardware_cursor.has_value()) {
    caps.hardware_cursor = *settings.show_hardware_cursor;
  } else {
    caps.hardware_cursor = false;
  }

  // Clear on shrink.
  if (const auto cos =
          ParseBoolOverride(ReadEnv(env_lookup, "PIKE_CLEAR_ON_SHRINK"))) {
    caps.clear_on_shrink = *cos;
  } else {
    caps.clear_on_shrink = settings.terminal.clear_on_shrink;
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

  return caps;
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
