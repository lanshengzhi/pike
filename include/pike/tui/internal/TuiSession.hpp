#pragma once

#include "pike/frontend/SessionChannel.hpp"
#include "pike/support/Result.hpp"
#include "pike/tui/TuiApp.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

// Terminal viewport dimensions reported across TerminalPort.
struct TerminalSize {
  int columns{0};
  int rows{0};
};

// Result of an asynchronous clipboard read across TerminalPort.
struct ClipboardPaste {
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

// Narrow terminal and OS host boundary beneath an interactive TuiSession.
class TerminalPort {
 public:
  virtual ~TerminalPort() = default;

  // Emits raw ANSI/terminal output bytes produced by the TUI renderer
  // (including OSC 52 clipboard sequences).
  virtual void WriteOutput(std::string_view bytes) = 0;
  // False after an incomplete write. A differential frame depends on every
  // earlier write having reached the terminal.
  [[nodiscard]] virtual bool OutputComplete() const noexcept { return true; }

  // Optional current viewport dimensions queried after an external editor
  // or SuspendProcess() hands the terminal back.
  [[nodiscard]] virtual std::optional<TerminalSize> QuerySize() const {
    return std::nullopt;
  }

  virtual void ReadClipboardAsync(
      std::function<void(ClipboardPaste)> callback) {
    if (callback) {
      callback(ClipboardPaste{
          .kind = ClipboardPaste::Kind::kUnavailable,
          .error_message = "clipboard reading unavailable",
      });
    }
  }

  // Optional asynchronous native clipboard write (e.g. wl-copy, xclip, xsel).
  // Calls `callback` with Ok() on success or an error (kNotFound when no
  // native display/tool is available) so the caller can fall back to OSC 52.
  virtual void WriteClipboardAsync(std::string text,
                                   std::function<void(pike::Status)> callback) {
    (void)text;
    if (callback) {
      callback(pike::Fail(pike::ErrorCode::kNotFound,
                          "native clipboard unavailable"));
    }
  }

  [[nodiscard]] virtual pike::Result<std::string> EditExternally(
      std::string_view, std::string_view) {
    return pike::Fail(pike::ErrorCode::kInvalidArgument,
                      "synchronous external editing unavailable");
  }

  // Starts an external editor. The default runs EditExternally() synchronously
  // and invokes `on_done` once. Terminal-owning ports override this to spawn
  // without blocking the EventLoop so process signals keep working during the
  // editor; they deliver normal editor results via `on_done` and must never
  // deliver partial editor text once RequestExit() has been called.
  virtual void EditExternallyAsync(
      std::string_view editor_cmd, std::string_view initial_text,
      std::function<void(pike::Result<std::string>)> on_done) {
    if (on_done) on_done(EditExternally(editor_cmd, initial_text));
  }

  virtual void SetKeepAwake(bool active) = 0;
  // Asks for the operator's attention with a short message.
  virtual void Notify(std::string_view message) = 0;
  virtual void SuspendProcess() = 0;
  virtual void RequestExit(int code) = 0;
};

// Public headless interactive TUI session seam. Drives the TUI
// state machine, overlays, editor, and differential renderer over an injected
// TerminalPort and SessionChannel without exposing POSIX TTY mechanics or
// internal TUI headers.
class TuiSession {
 public:
  TuiSession(pike::frontend::SessionChannel& channel, TerminalPort& port,
             const TuiOptions& options, int columns = 80, int rows = 24);
  ~TuiSession();

  TuiSession(const TuiSession&) = delete;
  TuiSession& operator=(const TuiSession&) = delete;
  TuiSession(TuiSession&&) = delete;
  TuiSession& operator=(TuiSession&&) = delete;

  void Start();
  void Stop();

  void SendInputBytes(std::string_view bytes);
  void Resize(int columns, int rows);
  void HandleEof(int exit_code = 0);
  // Managed exit on a process termination signal (SIGINT, SIGTERM, SIGHUP):
  // exits with 128 + signo (130, 143, 129) and never replays conversation.
  void HandleTerminateSignal(int signo);
  void HandleSuspendSignal();
  void ShowOAuthPrompt(std::string_view server_name, std::string_view url);

  [[nodiscard]] bool ExitRequested() const noexcept;
  [[nodiscard]] int ExitCode() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tui
