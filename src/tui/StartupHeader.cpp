#include "StartupHeader.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "ToolRenderers.hpp"
#include "TuiController.hpp"
#include "pike/support/Version.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace pike::tui {
namespace {

std::string FormatKeyIdForHint(std::string_view key) {
  std::string out;
  std::size_t pos = 0;
  while (pos <= key.size()) {
    const std::size_t plus = key.find('+', pos);
    const std::string_view part = plus == std::string_view::npos
                                      ? key.substr(pos)
                                      : key.substr(pos, plus - pos);
    if (!out.empty()) {
      out.push_back('+');
    }
    out += (part == "escape") ? std::string_view{"esc"} : part;
    if (plus == std::string_view::npos) {
      break;
    }
    pos = plus + 1;
  }
  return out;
}

std::string KeyText(const KeybindingsManager& keybindings,
                    std::string_view action_id, std::string_view fallback) {
  const std::vector<std::string> keys = keybindings.KeysFor(action_id);
  std::string joined;
  for (const std::string& k : keys) {
    if (k.empty()) {
      continue;
    }
    if (!joined.empty()) {
      joined.push_back('/');
    }
    joined += FormatKeyIdForHint(k);
  }
  if (!joined.empty()) {
    return joined;
  }
  return fallback.empty() ? std::string{} : FormatKeyIdForHint(fallback);
}

std::string RawKeyHint(const Theme& theme, std::string_view key_text,
                       std::string_view description) {
  if (key_text.empty()) {
    return {};
  }
  return theme.Fg(ThemeToken::kDim, key_text) +
         theme.Fg(ThemeToken::kMuted, " " + std::string{description});
}

std::string ActionKeyHint(const KeybindingsManager& keybindings,
                          const Theme& theme, std::string_view action_id,
                          std::string_view description) {
  return RawKeyHint(theme, KeyText(keybindings, action_id, {}), description);
}

std::string CombineSlashKeys(std::string_view first, std::string_view second) {
  if (!first.empty() && !second.empty()) {
    return std::string{first} + "/" + std::string{second};
  }
  return !first.empty() ? std::string{first} : std::string{second};
}

std::string JoinHeaderStrings(const std::vector<std::string>& items,
                              std::string_view sep) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      out.append(sep);
    }
    out += items[i];
  }
  return out;
}

void AppendWrappedLine(std::vector<std::string>& out, std::string_view line,
                       const OutputLayout& layout) {
  if (line.empty()) {
    out.emplace_back();
    return;
  }
  for (const std::string& wline : WrapAnsiText(line, layout.content_w)) {
    out.push_back(wline.empty() ? std::string{} : (layout.left_pad + wline));
  }
}

void AppendCompactInstructions(std::vector<std::string>& out,
                               const KeybindingsManager& keybindings,
                               const Theme& theme, const OutputLayout& layout,
                               bool show_details) {
  std::vector<std::string> parts;
  auto push_part = [&](std::string part) {
    if (!part.empty()) {
      parts.push_back(std::move(part));
    }
  };
  push_part(ActionKeyHint(keybindings, theme, "app.interrupt", "interrupt"));
  const std::string clear_exit =
      CombineSlashKeys(KeyText(keybindings, "app.clear", {}),
                       KeyText(keybindings, "app.exit", {}));
  push_part(RawKeyHint(theme, clear_exit, "clear/exit"));
  push_part(RawKeyHint(theme, "/", "commands"));
  push_part(RawKeyHint(theme, "!", "bash"));
  push_part(ActionKeyHint(keybindings, theme, "app.tools.expand", "more"));

  AppendWrappedLine(
      out, JoinHeaderStrings(parts, theme.Fg(ThemeToken::kMuted, " · ")),
      layout);

  const std::string expand_key =
      KeyText(keybindings, "app.tools.expand", "ctrl+o");
  std::string help_line = "Press " + expand_key + " to show full startup help";
  if (show_details) {
    help_line += " and loaded resources";
  }
  help_line.push_back('.');
  AppendWrappedLine(out, theme.Fg(ThemeToken::kDim, help_line), layout);
}

void AppendExpandedInstructions(std::vector<std::string>& out,
                                const KeybindingsManager& keybindings,
                                const Theme& theme,
                                const OutputLayout& layout) {
  auto push_line = [&](std::string line) {
    if (!line.empty()) {
      AppendWrappedLine(out, line, layout);
    }
  };
  push_line(ActionKeyHint(keybindings, theme, "app.interrupt", "to interrupt"));
  push_line(ActionKeyHint(keybindings, theme, "app.clear", "to clear"));
  if (const std::string clear_key = KeyText(keybindings, "app.clear", {});
      !clear_key.empty()) {
    push_line(RawKeyHint(theme, clear_key + " twice", "to exit"));
  }
  push_line(ActionKeyHint(keybindings, theme, "app.exit", "to exit (empty)"));
  push_line(ActionKeyHint(keybindings, theme, "app.suspend", "to suspend"));
  push_line(ActionKeyHint(keybindings, theme, "tui.editor.delete_to_line_end",
                          "to delete to end"));
  push_line(ActionKeyHint(keybindings, theme, "app.thinking.cycle",
                          "to cycle thinking level"));
  const std::string model_cycle =
      CombineSlashKeys(KeyText(keybindings, "app.model.cycle_forward", {}),
                       KeyText(keybindings, "app.model.cycle_backward", {}));
  push_line(RawKeyHint(theme, model_cycle, "to cycle models"));
  push_line(
      ActionKeyHint(keybindings, theme, "app.model.select", "to select model"));
  push_line(
      ActionKeyHint(keybindings, theme, "app.tools.expand", "to expand tools"));
  push_line(ActionKeyHint(keybindings, theme, "app.thinking.toggle",
                          "to expand thinking"));
  push_line(ActionKeyHint(keybindings, theme, "app.editor.external",
                          "for external editor"));
  push_line(ActionKeyHint(keybindings, theme, "app.message.copy",
                          "to copy last response"));
  push_line(RawKeyHint(theme, "/", "for commands"));
  push_line(RawKeyHint(theme, "!", "to run bash"));
  push_line(RawKeyHint(theme, "!!", "to run bash (no context)"));
  push_line(ActionKeyHint(keybindings, theme, "app.message.follow_up",
                          "to queue follow-up"));
  push_line(ActionKeyHint(keybindings, theme, "app.message.dequeue",
                          "to edit all queued messages"));
}

void AppendModelScopeSection(
    std::vector<std::string>& out, const KeybindingsManager& keybindings,
    const Theme& theme, const OutputLayout& layout,
    const std::vector<pike::ai::ScopedModel>& scoped_models) {
  if (scoped_models.empty()) {
    return;
  }
  std::vector<std::string> entries;
  entries.reserve(scoped_models.size());
  for (const pike::ai::ScopedModel& sm : scoped_models) {
    std::string label = SanitizeUntrustedOneLine(sm.model.id);
    if (sm.thinking_level.has_value()) {
      label.push_back(':');
      label += pike::ai::ThinkingLevelName(*sm.thinking_level);
    }
    entries.push_back(std::move(label));
  }
  std::string line = theme.Fg(
      ThemeToken::kDim, "Model scope: " + JoinHeaderStrings(entries, ", "));
  if (const std::string cycle_key =
          KeyText(keybindings, "app.model.cycle_forward", {});
      !cycle_key.empty()) {
    line += theme.Fg(ThemeToken::kMuted, " (" + cycle_key + " to cycle)");
  }
  AppendWrappedLine(out, line, layout);
  out.emplace_back();
}

void AppendSectionHeader(std::vector<std::string>& out, const Theme& theme,
                         const OutputLayout& layout, std::string_view name,
                         ThemeToken color = ThemeToken::kMdHeading) {
  AppendWrappedLine(out, theme.Fg(color, "[" + std::string{name} + "]"),
                    layout);
}

void AppendCompactSectionList(std::vector<std::string>& out, const Theme& theme,
                              const OutputLayout& layout,
                              std::vector<std::string> labels, bool sort) {
  if (sort) {
    std::sort(labels.begin(), labels.end());
  }
  AppendWrappedLine(
      out, theme.Fg(ThemeToken::kDim, "  " + JoinHeaderStrings(labels, ", ")),
      layout);
}

void AppendContextSection(std::vector<std::string>& out,
                          const std::vector<pike::config::ContextFile>& files,
                          const Theme& theme, const OutputLayout& layout,
                          bool expanded) {
  if (files.empty()) {
    return;
  }
  AppendSectionHeader(out, theme, layout, "Context");
  if (!expanded) {
    std::vector<std::string> labels;
    labels.reserve(files.size());
    for (const auto& cf : files) {
      const std::string short_path = detail::ShortenHomePath(cf.path);
      const std::string_view base = detail::PathBasename(short_path);
      labels.push_back(SanitizeUntrustedOneLine(
          base.empty() ? std::string_view{short_path} : base));
    }
    AppendCompactSectionList(out, theme, layout, std::move(labels),
                             /*sort=*/false);
  } else {
    for (const auto& cf : files) {
      const std::string safe_path =
          SanitizeUntrustedOneLine(detail::ShortenHomePath(cf.path));
      AppendWrappedLine(out, theme.Fg(ThemeToken::kDim, "  " + safe_path),
                        layout);
    }
  }
  out.emplace_back();
}

template <typename T>
void AppendNamedPathSection(std::vector<std::string>& out, std::vector<T> items,
                            std::string_view title,
                            std::string_view name_prefix, const Theme& theme,
                            const OutputLayout& layout, bool expanded) {
  if (items.empty()) {
    return;
  }
  AppendSectionHeader(out, theme, layout, title);
  if (!expanded) {
    std::vector<std::string> labels;
    labels.reserve(items.size());
    for (const auto& item : items) {
      labels.push_back(std::string{name_prefix} +
                       SanitizeUntrustedOneLine(item.name));
    }
    AppendCompactSectionList(out, theme, layout, std::move(labels),
                             /*sort=*/true);
  } else {
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
      return a.name != b.name ? a.name < b.name : a.file_path < b.file_path;
    });
    for (const auto& item : items) {
      const std::string safe_name =
          std::string{name_prefix} + SanitizeUntrustedOneLine(item.name);
      const std::string safe_path =
          SanitizeUntrustedOneLine(detail::ShortenHomePath(item.file_path));
      AppendWrappedLine(out,
                        "  " + theme.Fg(ThemeToken::kText, safe_name) + "  " +
                            theme.Fg(ThemeToken::kDim, safe_path),
                        layout);
    }
  }
  out.emplace_back();
}

void AppendMcpSection(std::vector<std::string>& out,
                      std::vector<pike::tools::McpServerSnapshot> servers,
                      const Theme& theme, const OutputLayout& layout,
                      bool expanded) {
  if (servers.empty()) {
    return;
  }
  AppendSectionHeader(out, theme, layout, "MCP");
  std::sort(servers.begin(), servers.end(), [](const auto& a, const auto& b) {
    return a.name != b.name ? a.name < b.name : a.scope < b.scope;
  });
  if (!expanded) {
    std::vector<std::string> labels;
    labels.reserve(servers.size());
    for (const auto& srv : servers) {
      labels.push_back(SanitizeUntrustedOneLine(srv.name) + " (" +
                       SanitizeUntrustedOneLine(
                           pike::tools::McpServerStateToString(srv.state)) +
                       ")");
    }
    AppendCompactSectionList(out, theme, layout, std::move(labels),
                             /*sort=*/false);
  } else {
    for (const auto& srv : servers) {
      const std::string safe_name = SanitizeUntrustedOneLine(srv.name);
      const std::string safe_state = SanitizeUntrustedOneLine(
          pike::tools::McpServerStateToString(srv.state));
      const std::string safe_exposure = SanitizeUntrustedOneLine(
          pike::tools::ToolExposureToString(srv.exposure));
      ThemeToken state_tok = ThemeToken::kDim;
      if (srv.state == pike::tools::McpServerState::kFailed) {
        state_tok = ThemeToken::kError;
      } else if (srv.state == pike::tools::McpServerState::kNeedsAuth) {
        state_tok = ThemeToken::kWarning;
      } else if (srv.state == pike::tools::McpServerState::kConnected) {
        state_tok = ThemeToken::kSuccess;
      }
      AppendWrappedLine(
          out,
          "  " + theme.Fg(ThemeToken::kText, safe_name) + " " +
              theme.Fg(state_tok, "(" + safe_state + ")") +
              theme.Fg(ThemeToken::kDim, " " + safe_exposure + ", " +
                                             std::to_string(srv.tool_count) +
                                             " tools"),
          layout);
      if (!srv.error_message.empty()) {
        const ThemeToken err_tok =
            srv.state == pike::tools::McpServerState::kNeedsAuth
                ? ThemeToken::kWarning
                : ThemeToken::kError;
        AppendWrappedLine(out,
                          theme.Fg(err_tok, "    " + SanitizeUntrustedOneLine(
                                                         srv.error_message)),
                          layout);
      }
    }
  }
  out.emplace_back();
}

void AppendDiagnosticsSection(
    std::vector<std::string>& out,
    const std::vector<pike::config::ResourceDiagnostic>& resource_diags,
    const std::vector<std::string>* startup_diags, const Theme& theme,
    const OutputLayout& layout) {
  const bool has_startup = startup_diags != nullptr && !startup_diags->empty();
  if (resource_diags.empty() && !has_startup) {
    return;
  }
  AppendSectionHeader(out, theme, layout, "Diagnostics", ThemeToken::kWarning);
  for (const auto& diag : resource_diags) {
    const ThemeToken tok =
        diag.severity == pike::config::DiagnosticSeverity::kError
            ? ThemeToken::kError
            : ThemeToken::kWarning;
    std::string line = "  ";
    if (!diag.scope.empty()) {
      line += "[" + SanitizeUntrustedOneLine(diag.scope) + "] ";
    }
    if (!diag.path.empty()) {
      line +=
          SanitizeUntrustedOneLine(detail::ShortenHomePath(diag.path)) + ": ";
    }
    line += SanitizeUntrustedOneLine(diag.message);
    AppendWrappedLine(out, theme.Fg(tok, line), layout);
  }
  if (has_startup) {
    for (const std::string& msg : *startup_diags) {
      AppendWrappedLine(
          out,
          theme.Fg(ThemeToken::kWarning, "  " + SanitizeUntrustedOneLine(msg)),
          layout);
    }
  }
  out.emplace_back();
}

}  // namespace

bool ShouldShowStartupHeader(const pike::config::Settings& settings,
                             bool verbose) noexcept {
  return verbose || settings.tui.quiet_startup != "true";
}

bool ShouldShowStartupDetails(const pike::config::Settings& settings,
                              bool verbose) noexcept {
  return verbose || (settings.tui.quiet_startup != "true" &&
                     settings.tui.quiet_startup != "header");
}

bool IsStartupHeaderExpanded(bool verbose, bool expand_tools) noexcept {
  return verbose || expand_tools;
}

std::vector<std::string> RenderStartupHeaderLines(
    const pike::session::ReadModelBase& base,
    const KeybindingsManager& keybindings, const Theme& theme, int width,
    const StartupHeaderOptions& options) {
  if (!ShouldShowStartupHeader(base.resources.settings, options.verbose)) {
    return {};
  }

  width = std::max(1, width);
  const OutputLayout layout = ComputeOutputLayout(options.output_pad, width);
  const bool show_details =
      ShouldShowStartupDetails(base.resources.settings, options.verbose);
  const bool expanded =
      IsStartupHeaderExpanded(options.verbose, options.expanded);
  const std::string_view version =
      options.version.empty() ? pike::kVersion : options.version;

  std::vector<std::string> out;
  out.emplace_back();

  const std::string title =
      theme.Bold(theme.Fg(ThemeToken::kAccent, "pike")) + " " +
      theme.Fg(ThemeToken::kDim, "v" + std::string{version});
  AppendWrappedLine(out, title, layout);

  if (expanded) {
    AppendExpandedInstructions(out, keybindings, theme, layout);
  } else {
    AppendCompactInstructions(out, keybindings, theme, layout, show_details);
  }

  out.emplace_back();
  if (options.no_ready_providers) {
    AppendWrappedLine(out,
                      theme.Bold(theme.Fg(ThemeToken::kWarning,
                                          "No LLM providers configured yet.")),
                      layout);
    AppendWrappedLine(
        out,
        theme.Fg(ThemeToken::kText,
                 "Run /provider to connect a preset or custom gateway (or "
                 "'pike provider add' in your shell)."),
        layout);
  } else {
    AppendWrappedLine(
        out,
        theme.Fg(ThemeToken::kDim,
                 "Pike can explain its own features and docs — type a prompt "
                 "to begin."),
        layout);
  }
  out.emplace_back();

  if (show_details) {
    if (options.scoped_models != nullptr) {
      AppendModelScopeSection(out, keybindings, theme, layout,
                              *options.scoped_models);
    }
    AppendContextSection(out, base.resources.context_files, theme, layout,
                         expanded);
    AppendNamedPathSection(out, base.resources.skills, "Skills", "", theme,
                           layout, expanded);
    AppendNamedPathSection(out, base.resources.prompt_templates, "Prompts", "/",
                           theme, layout, expanded);
    AppendNamedPathSection(out, base.resources.themes, "Themes", "", theme,
                           layout, expanded);
    AppendMcpSection(out, base.mcp_servers, theme, layout, expanded);
    AppendDiagnosticsSection(out, base.resources.diagnostics,
                             options.startup_diagnostics, theme, layout);
  }

  // TranscriptView::Render inserts a blank line between blocks, so trim any
  // trailing spacer lines to avoid a double blank gap before record 1.
  while (!out.empty() && out.back().empty()) {
    out.pop_back();
  }

  return out;
}

}  // namespace pike::tui
