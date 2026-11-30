#include "pike/tui/TuiSession.hpp"

#include "DifferentialRenderer.hpp"
#include "TerminalHost.hpp"
#include "TuiController.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace pike::tui {
namespace {

detail::ClipboardReadResult ToInternalClipboard(ClipboardPaste paste) {
  detail::ClipboardReadResult out;
  switch (paste.kind) {
    case ClipboardPaste::Kind::kEmpty:
      out.kind = detail::ClipboardReadResult::Kind::kEmpty;
      break;
    case ClipboardPaste::Kind::kText:
      out.kind = detail::ClipboardReadResult::Kind::kText;
      break;
    case ClipboardPaste::Kind::kImage:
      out.kind = detail::ClipboardReadResult::Kind::kImage;
      break;
    case ClipboardPaste::Kind::kUnavailable:
      out.kind = detail::ClipboardReadResult::Kind::kUnavailable;
      break;
    case ClipboardPaste::Kind::kError:
      out.kind = detail::ClipboardReadResult::Kind::kError;
      break;
  }
  out.bytes = std::move(paste.bytes);
  out.text = std::move(paste.text);
  out.mime_type = std::move(paste.mime_type);
  out.error_message = std::move(paste.error_message);
  return out;
}

class TerminalPortHost final : public detail::TerminalHost {
 public:
  explicit TerminalPortHost(TerminalPort& port) noexcept : port_(port) {}

  pike::Status CopyToClipboard(std::string_view text,
                               const TerminalCapabilities& /*caps*/) override {
    return port_.CopyToClipboard(text);
  }

  void ReadClipboardAsync(
      std::function<void(detail::ClipboardReadResult)> callback) override {
    port_.ReadClipboardAsync(
        [cb = std::move(callback)](ClipboardPaste paste) mutable {
          if (cb) {
            cb(ToInternalClipboard(std::move(paste)));
          }
        });
  }

  pike::Result<std::string> EditExternally(
      std::string_view editor_cmd, std::string_view initial_text) override {
    return port_.EditExternally(editor_cmd, initial_text);
  }

  void SetKeepAwake(bool active) override { port_.SetKeepAwake(active); }
  void NotifyTurnComplete() override { port_.NotifyTurnComplete(); }
  void SuspendProcess() override { port_.SuspendProcess(); }
  void RequestExit(int code) override { port_.RequestExit(code); }

 private:
  TerminalPort& port_;
};

}  // namespace

struct TuiSession::Impl {
  // Member order: host & renderer outlive controller (reverse destruction).
  TerminalPortHost host;
  DifferentialRenderer renderer;
  detail::TuiController controller;

  Impl(pike::frontend::SessionChannel& channel, TerminalPort& port,
       const TuiOptions& options, int columns, int rows)
      : host(port),
        renderer(-1, TuiMode::kFullscreen,
                 [&port](std::string_view bytes) { port.WriteOutput(bytes); }),
        controller(channel, renderer, host, options) {
    renderer.SetSize(columns, rows);
  }

  Impl(pike::frontend::FrontendRuntime& runtime, TerminalPort& port,
       const TuiOptions& options, int columns, int rows)
      : host(port),
        renderer(-1, TuiMode::kFullscreen,
                 [&port](std::string_view bytes) { port.WriteOutput(bytes); }),
        controller(runtime, renderer, host, options) {
    renderer.SetSize(columns, rows);
  }
};

TuiSession::TuiSession(pike::frontend::SessionChannel& channel,
                       TerminalPort& port, const TuiOptions& options,
                       int columns, int rows)
    : impl_(std::make_unique<Impl>(channel, port, options, columns, rows)) {}

TuiSession::TuiSession(pike::frontend::FrontendRuntime& runtime,
                       TerminalPort& port, const TuiOptions& options,
                       int columns, int rows)
    : impl_(std::make_unique<Impl>(runtime, port, options, columns, rows)) {}

TuiSession::~TuiSession() = default;

void TuiSession::Start() { impl_->controller.Start(); }
void TuiSession::Stop() { impl_->controller.Stop(); }
void TuiSession::SendInputBytes(std::string_view bytes) {
  impl_->controller.HandleInputBytes(bytes);
}
void TuiSession::Resize(int columns, int rows) {
  impl_->controller.HandleResize(columns, rows);
}
void TuiSession::HandleEof(int exit_code) {
  impl_->controller.HandleEof(exit_code);
}
void TuiSession::HandleSuspendSignal() {
  impl_->controller.HandleSuspendSignal();
}
void TuiSession::HandleResumeAfterSuspend(int columns, int rows) {
  impl_->controller.HandleResumeAfterSuspend(columns, rows);
}
void TuiSession::ShowOAuthPrompt(std::string_view server_name,
                                 std::string_view url) {
  impl_->controller.ShowOAuthPrompt(server_name, url);
}
bool TuiSession::ExitRequested() const noexcept {
  return impl_->controller.ExitRequested();
}
int TuiSession::ExitCode() const noexcept {
  return impl_->controller.ExitCode();
}

}  // namespace pike::tui
