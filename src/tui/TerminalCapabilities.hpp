#pragma once

#include "pike/config/Settings.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace pike::tui {

enum class ImageProtocol : std::uint8_t { kNone = 0, kKitty, kITerm2 };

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

[[nodiscard]] TerminalCapabilities DetectTerminalCapabilities(
    const pike::config::Settings& settings);
[[nodiscard]] std::string FormatWindowTitle(std::string_view title);
[[nodiscard]] std::string FormatTerminalProgress(bool active);
[[nodiscard]] bool IsProgramStatusReply(std::string_view sequence) noexcept;
[[nodiscard]] std::string FormatProgramStatus(const ProgramStatus& status);
[[nodiscard]] pike::Result<std::string> FormatOsc52Clipboard(
    std::string_view text);
[[nodiscard]] std::string FormatNotification(std::string_view message,
                                             bool is_tty);

}  // namespace pike::tui
