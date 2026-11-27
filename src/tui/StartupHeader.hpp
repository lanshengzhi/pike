#pragma once

#include "Keybindings.hpp"
#include "Theme.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/ReadModel.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {

struct StartupHeaderOptions {
  bool verbose{false};
  bool expanded{false};
  int output_pad{1};
  std::string_view version{};
  const std::vector<std::string>* startup_diagnostics{nullptr};
  const std::vector<pike::ai::ScopedModel>* scoped_models{nullptr};
  bool no_ready_providers{false};
};

[[nodiscard]] bool ShouldShowStartupHeader(
    const pike::config::Settings& settings, bool verbose) noexcept;
[[nodiscard]] bool ShouldShowStartupDetails(
    const pike::config::Settings& settings, bool verbose) noexcept;
[[nodiscard]] bool IsStartupHeaderExpanded(bool verbose,
                                           bool expand_tools) noexcept;

[[nodiscard]] std::vector<std::string> RenderStartupHeaderLines(
    const pike::session::ReadModelBase& base,
    const KeybindingsManager& keybindings, const Theme& theme, int width,
    const StartupHeaderOptions& options = {});

}  // namespace pike::tui
