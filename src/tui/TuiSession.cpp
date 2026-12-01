#include "pike/tui/TuiSession.hpp"

#include "DifferentialRenderer.hpp"
#include "TuiController.hpp"

#include <memory>
#include <string_view>

namespace pike::tui {

struct TuiSession::Impl {
  // Member order: renderer outlives controller (reverse destruction).
  DifferentialRenderer renderer;
  detail::TuiController controller;

  Impl(pike::frontend::SessionChannel& channel, TerminalPort& port,
       const TuiOptions& options, int columns, int rows)
      : renderer([&port](std::string_view bytes) { port.WriteOutput(bytes); },
                 TuiMode::kFullscreen),
        controller(channel, renderer, port, options) {
    renderer.SetSize(columns, rows);
  }
};

TuiSession::TuiSession(pike::frontend::SessionChannel& channel,
                       TerminalPort& port, const TuiOptions& options,
                       int columns, int rows)
    : impl_(std::make_unique<Impl>(channel, port, options, columns, rows)) {}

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
