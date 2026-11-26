#pragma once

#include "TerminalCapabilities.hpp"
#include "pike/support/Result.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui::detail {

struct ClipboardReadResult {
  enum class Kind : std::uint8_t {
    kEmpty = 0,
    kText,
    kImage,
    kUnavailable,
    kError,
  };

  Kind kind{Kind::kEmpty};
  std::vector<std::uint8_t> bytes{};
  std::string text{};
  std::string mime_type{};
  std::string error_message{};
};

enum class ClipboardBackend : std::uint8_t {
  kNone = 0,
  kWayland,
  kX11,
};

struct ClipboardEnvironment {
  std::string wayland_display{};
  std::string xdg_session_type{};
  std::string display{};
};

struct SelectedClipboardMime {
  enum class Kind : std::uint8_t {
    kNone = 0,
    kImage,
    kText,
  };

  Kind kind{Kind::kNone};
  // Raw target advertised by clipboard server (passed to --type / -t).
  std::string raw_target{};
  // Normalized base MIME type (lowercased, parameters stripped).
  std::string mime_type{};
};

struct ClipboardCommandPlan {
  ClipboardBackend backend{ClipboardBackend::kNone};
  std::vector<std::string> list_targets_argv{};
  bool allow_x11_fallback_on_spawn_failure{false};
};

[[nodiscard]] ClipboardBackend DetectClipboardBackend(
    const ClipboardEnvironment& env) noexcept;
[[nodiscard]] std::vector<std::string> ParseClipboardTargetList(
    std::string_view raw_output);
[[nodiscard]] SelectedClipboardMime SelectPreferredClipboardMime(
    const std::vector<std::string>& targets);
[[nodiscard]] ClipboardCommandPlan PlanClipboardProbe(
    const ClipboardEnvironment& env);
[[nodiscard]] std::vector<std::string> ListClipboardTargetsArgv(
    ClipboardBackend backend);
[[nodiscard]] std::vector<std::string> BuildClipboardReadArgv(
    ClipboardBackend backend, const SelectedClipboardMime& selection);
[[nodiscard]] std::vector<std::string> BuildX11TextFallbackArgv();
[[nodiscard]] bool IsEmptyClipboardOutput(
    ClipboardBackend backend, int exit_code, std::string_view stdout_data,
    std::string_view stderr_data) noexcept;

// Narrow port isolating headless TuiController from POSIX terminal and
// subprocess operations (clipboard, external editor, keep-awake, completion
// notifications, and event-loop exit).
class TerminalHost {
 public:
  virtual ~TerminalHost() = default;

  [[nodiscard]] virtual pike::Status CopyToClipboard(
      std::string_view text, const TerminalCapabilities& caps) = 0;

  virtual void ReadClipboardAsync(
      std::function<void(ClipboardReadResult)> callback) {
    if (callback) {
      callback(ClipboardReadResult{
          .kind = ClipboardReadResult::Kind::kUnavailable,
          .error_message = "clipboard reading unavailable",
      });
    }
  }

  [[nodiscard]] virtual pike::Result<std::string> EditExternally(
      std::string_view editor_cmd, std::string_view initial_text) = 0;

  virtual void SetKeepAwake(bool active) = 0;

  virtual void NotifyTurnComplete() = 0;

  virtual void SuspendProcess() = 0;

  virtual void RequestExit(int code) = 0;
};

}  // namespace pike::tui::detail
