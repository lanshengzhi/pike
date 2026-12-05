#include "TerminalCapabilities.hpp"

#include "TextLayout.hpp"
#include "Unicode.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/Utf8.hpp"

#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>

namespace pike::tui {
namespace {

constexpr std::array<std::string_view, 6> kStatusStateNames = {
    "idle", "working", "blocked", "done", "error", "clear"};
constexpr std::array<std::string_view, 3> kBlockedKindNames = {
    "permission", "question", "auth"};

std::string ReplaceControlChars(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool in_ctrl = false;
  auto emit_space = [&]() {
    if (!std::exchange(in_ctrl, true)) out.push_back(' ');
  };
  for (std::size_t i = 0; i < text.size();) {
    const auto b0 = static_cast<unsigned char>(text[i]);
    if (b0 < 0x80U) {
      if (b0 <= 0x1FU || b0 == 0x7FU) {
        emit_space();
      } else {
        out.push_back(static_cast<char>(b0));
        in_ctrl = false;
      }
      ++i;
      continue;
    }
    if (const auto d = DecodeUtf8(text.substr(i)); d.bytes > 0U) {
      if (d.codepoint >= 0x80 && d.codepoint <= 0x9F) {
        emit_space();
      } else {
        out.append(text.substr(i, d.bytes));
        in_ctrl = false;
      }
      i += d.bytes;
    } else {
      if (b0 <= 0x9FU) {
        emit_space();
      } else {
        out.push_back(static_cast<char>(b0));
        in_ctrl = false;
      }
      ++i;
    }
  }
  return out;
}

bool IsValidApp(std::string_view app) noexcept {
  if (app.empty() || app.size() > 32) return false;
  for (const char c : app) {
    if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_' &&
        c != '.' && c != '+' && c != '-') {
      return false;
    }
  }
  return true;
}

std::optional<std::string_view> ReadEnv(const char* key) noexcept {
  const char* v = std::getenv(key);
  return v ? std::optional<std::string_view>{v} : std::nullopt;
}
std::string ReadEnvLower(const char* key) {
  const auto v = ReadEnv(key);
  return v ? pike::ToLowerAscii(*v) : std::string{};
}
bool HasEnv(const char* key) noexcept {
  const auto v = ReadEnv(key);
  return v && !v->empty();
}

std::optional<bool> ParseBoolOvr(std::optional<std::string_view> raw) {
  if (!raw || raw->empty()) return std::nullopt;
  const auto l = pike::ToLowerAscii(*raw);
  if (l == "1" || l == "true") return true;
  if (l == "0" || l == "false") return false;
  return std::nullopt;
}

std::optional<ImageProtocol> ParseImgOvr(std::optional<std::string_view> raw) {
  if (!raw || raw->empty()) return std::nullopt;
  const auto l = pike::ToLowerAscii(*raw);
  if (l == "kitty") return ImageProtocol::kKitty;
  if (l == "iterm2") return ImageProtocol::kITerm2;
  if (l == "none" || l == "0" || l == "false") return ImageProtocol::kNone;
  return std::nullopt;
}

bool IsKittyTerminal(std::string_view tp, std::string_view term) {
  if (tp == "rex" || tp == "kitty" || tp == "ghostty" || tp == "wezterm" ||
      tp == "warpterminal" ||
      (tp == "orca" && ReadEnvLower("ORCA_IMAGE_PROTOCOL") == "kitty")) {
    return true;
  }
  return HasEnv("KITTY_WINDOW_ID") ||
         term.find("ghostty") != std::string_view::npos ||
         HasEnv("GHOSTTY_RESOURCES_DIR") || HasEnv("WEZTERM_PANE") ||
         HasEnv("WARP_SESSION_ID") || HasEnv("WARP_TERMINAL_SESSION_UUID");
}

void DetectBaseCapabilities(TerminalCapabilities& caps) {
  const auto tp = ReadEnvLower("TERM_PROGRAM");
  const auto te = ReadEnvLower("TERMINAL_EMULATOR");
  const auto term = ReadEnvLower("TERM");
  const auto ct = ReadEnvLower("COLORTERM");
  const bool tc = ct == "truecolor" || ct == "24bit" ||
                  (term.size() >= 7 && term.ends_with("-direct"));
  if (HasEnv("TMUX") || term.starts_with("tmux") ||
      term.starts_with("screen")) {
    caps.true_color = tc;
    return;
  }
  if (tp == "herdr") {
    caps.images = ImageProtocol::kKitty;
    caps.true_color = tc;
    caps.hyperlinks = true;
  } else if (IsKittyTerminal(tp, term)) {
    caps.images = ImageProtocol::kKitty;
    caps.true_color = caps.hyperlinks = true;
  } else if (HasEnv("ITERM_SESSION_ID") || tp == "iterm.app") {
    caps.images = ImageProtocol::kITerm2;
    caps.true_color = caps.hyperlinks = true;
  } else if (HasEnv("WT_SESSION") || tp == "alacritty" ||
             term.starts_with("alacritty") || HasEnv("ALACRITTY_WINDOW_ID") ||
             tp == "vscode" || tp == "zed") {
    caps.true_color = caps.hyperlinks = true;
  } else {
    caps.true_color = (te == "jetbrains-jediterm") || tc;
  }
}

bool TerminalSupportsOsc9() {
  const auto tp = ReadEnvLower("TERM_PROGRAM");
  return tp == "iterm.app" || tp == "ghostty" || tp == "wezterm" ||
         tp == "warpterminal" || HasEnv("GHOSTTY_RESOURCES_DIR") ||
         HasEnv("GHOSTTY_BIN_DIR") || HasEnv("WEZTERM_EXECUTABLE") ||
         HasEnv("WEZTERM_PANE");
}

}  // namespace

TerminalCapabilities DetectTerminalCapabilities(
    const pike::config::Settings& settings) {
  TerminalCapabilities caps;
  DetectBaseCapabilities(caps);
  const auto& term_cfg = settings.tui.terminal;
  auto apply_cfg = [](const std::optional<std::string>& cfg, auto parse,
                      auto& dst) {
    if (cfg && pike::ToLowerAscii(*cfg) != "auto") {
      if (const auto p = parse(*cfg)) dst = *p;
    }
  };
  apply_cfg(term_cfg.images, ParseImgOvr, caps.images);
  apply_cfg(term_cfg.true_color, ParseBoolOvr, caps.true_color);
  apply_cfg(term_cfg.hyperlinks, ParseBoolOvr, caps.hyperlinks);
  if (const auto v = ParseImgOvr(ReadEnv("PIKE_IMAGE_PROTOCOL")))
    caps.images = *v;
  if (const auto v = ParseBoolOvr(ReadEnv("PIKE_TRUE_COLOR")))
    caps.true_color = *v;
  if (const auto v = ParseBoolOvr(ReadEnv("PIKE_HYPERLINKS")))
    caps.hyperlinks = *v;
  caps.clipboard_osc52 =
      ParseBoolOvr(ReadEnv("PIKE_CLIPBOARD_OSC52")).value_or(true);
  caps.hardware_cursor =
      ParseBoolOvr(ReadEnv("PIKE_HARDWARE_CURSOR"))
          .value_or(settings.tui.show_hardware_cursor.value_or(false));
  caps.clear_on_shrink = ParseBoolOvr(ReadEnv("PIKE_CLEAR_ON_SHRINK"))
                             .value_or(term_cfg.clear_on_shrink);
  caps.escape_timeout_ms =
      (HasEnv("SSH_CONNECTION") || HasEnv("SSH_TTY")) ? 100 : 10;
  if (const auto raw = ReadEnv("PIKE_TUI_ESC_TIMEOUT")) {
    if (const auto p = ParseIntExact<int>(*raw); p && *p > 0 && *p <= 5000) {
      caps.escape_timeout_ms = *p;
    }
  }
  if (const auto ps = ReadEnv("PIKE_PROGRAM_STATUS")) {
    caps.program_status_override =
        *ps == "1"   ? ProgramStatusOverride::kForceEnable
        : *ps == "0" ? ProgramStatusOverride::kForceDisable
                     : ProgramStatusOverride::kAuto;
  }
  return caps;
}

std::string FormatWindowTitle(std::string_view title) {
  return "\x1b]0;" + ReplaceControlChars(title) + "\x07";
}

std::string FormatTerminalProgress(bool active) {
  return active ? "\x1b]9;4;3\x07" : "\x1b]9;4;0\x07";
}

bool IsProgramStatusReply(std::string_view seq) noexcept {
  constexpr std::string_view kPre = "\x1b]7501;?";
  if (!seq.starts_with(kPre)) return false;
  const std::size_t tlen =
      (seq.size() >= kPre.size() + 1 && seq.back() == '\x07')      ? 1
      : (seq.size() >= kPre.size() + 2 && seq.ends_with("\x1b\\")) ? 2
                                                                   : 0;
  if (tlen == 0) return false;
  const auto body = seq.substr(kPre.size(), seq.size() - kPre.size() - tlen);
  return body.find('\x07') == std::string_view::npos &&
         body.find('\x1b') == std::string_view::npos;
}

std::string FormatProgramStatus(const ProgramStatus& st) {
  std::string seq = "\x1b]7501;state=";
  seq += kStatusStateNames[static_cast<std::size_t>(st.state)];
  if (IsValidApp(st.app)) seq += ":app=" + st.app;
  if (st.state == ProgramStatusState::kBlocked && st.kind) {
    seq += ":kind=";
    seq += kBlockedKindNames[static_cast<std::size_t>(*st.kind)];
  }
  const std::string san = ReplaceControlChars(st.message);
  const auto trim = pike::TrimAscii(san);
  if (const auto trunc = trim.substr(0, pike::utf8::SafeCutHead(trim, 2048));
      !trunc.empty()) {
    seq += ":msg=" + pike::Base64Encode(std::span<const std::uint8_t>{
                         reinterpret_cast<const std::uint8_t*>(trunc.data()),
                         trunc.size()});
  }
  return seq + "\x1b\\";
}

pike::Result<std::string> FormatOsc52Clipboard(std::string_view text) {
  const std::string enc = pike::Base64Encode(std::span<const std::uint8_t>{
      reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
  if (enc.size() > 100000) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "Clipboard unavailable: text exceeds OSC 52 size limit");
  }
  return "\x1b]52;c;" + enc + "\x07";
}

std::string FormatCompletionNotification(bool is_tty) {
  if (!is_tty || ReadEnvLower("TERM") == "dumb") return {};
  const auto cfg = ReadEnvLower("PIKE_NOTIFY");
  if (cfg == "off") return {};
  constexpr std::string_view kBel = "\x07";
  constexpr std::string_view kOsc9 = "\x1b]9;pike: ready\x07";
  constexpr std::string_view kTmuxOsc9 =
      "\x1bPtmux;\x1b\x1b]9;pike: ready\x07\x1b\\";
  const bool tmux = HasEnv("TMUX");
  if (cfg == "bel") return std::string{kBel};
  if (cfg == "osc9") return std::string{tmux ? kTmuxOsc9 : kOsc9};
  return std::string{(!tmux && TerminalSupportsOsc9()) ? kOsc9 : kBel};
}

}  // namespace pike::tui
