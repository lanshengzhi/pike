#include "StartupHeader.hpp"

#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "ToolRenderers.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#ifndef PIKE_VERSION_STRING
#define PIKE_VERSION_STRING "0.1.0"
#endif

namespace pike::tui {
namespace {

std::string ShortenHomePath(std::string_view path) {
  const char* home = std::getenv("HOME");
  if (home != nullptr && home[0] != '\0') {
    const std::string_view h{home};
    if (path == h) {
      return "~";
    }
    if (path.size() > h.size() && path.starts_with(h) &&
        path[h.size()] == '/') {
      return "~" + std::string{path.substr(h.size())};
    }
  }
  return std::string{path};
}

std::string_view PathBasename(std::string_view path) noexcept {
  while (!path.empty() && path.back() == '/') {
    path.remove_suffix(1);
  }
  if (path.empty()) {
    return {};
  }
  const std::size_t slash = path.rfind('/');
  return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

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

std::string JoinStrings(const std::vector<std::string>& items,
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
      out, JoinStrings(parts, theme.Fg(ThemeToken::kMuted, " · ")), layout);

  std::string expand_key = KeyText(keybindings, "app.tools.expand", "ctrl+o");
  if (expand_key.empty()) {
    expand_key = "ctrl+o";
  }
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
  push_line(ActionKeyHint(keybindings, theme, "tui.editor.deleteToLineEnd",
                          "to delete to end"));
  push_line(ActionKeyHint(keybindings, theme, "app.thinking.cycle",
                          "to cycle thinking level"));
  const std::string model_cycle =
      CombineSlashKeys(KeyText(keybindings, "app.model.cycleForward", {}),
                       KeyText(keybindings, "app.model.cycleBackward", {}));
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
  push_line(ActionKeyHint(keybindings, theme, "app.message.followUp",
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
  std::string line =
      theme.Fg(ThemeToken::kDim, "Model scope: " + JoinStrings(entries, ", "));
  if (const std::string cycle_key =
          KeyText(keybindings, "app.model.cycleForward", {});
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
      out, theme.Fg(ThemeToken::kDim, "  " + JoinStrings(labels, ", ")),
      layout);
}

void AppendContextSection(
    std::vector<std::string>& out,
    const std::vector<pike::session::ReadContextFile>& files,
    const Theme& theme, const OutputLayout& layout, bool expanded) {
  if (files.empty()) {
    return;
  }
  AppendSectionHeader(out, theme, layout, "Context");
  if (!expanded) {
    std::vector<std::string> labels;
    labels.reserve(files.size());
    for (const auto& cf : files) {
      const std::string short_path = ShortenHomePath(cf.path);
      const std::string_view base = PathBasename(short_path);
      labels.push_back(SanitizeUntrustedOneLine(
          base.empty() ? std::string_view{short_path} : base));
    }
    AppendCompactSectionList(out, theme, layout, std::move(labels),
                             /*sort=*/false);
  } else {
    for (const auto& cf : files) {
      const std::string safe_path =
          SanitizeUntrustedOneLine(ShortenHomePath(cf.path));
      AppendWrappedLine(out, theme.Fg(ThemeToken::kDim, "  " + safe_path),
                        layout);
    }
  }
  out.emplace_back();
}

void AppendSkillsSection(std::vector<std::string>& out,
                         std::vector<pike::session::ReadSkill> skills,
                         const Theme& theme, const OutputLayout& layout,
                         bool expanded) {
  if (skills.empty()) {
    return;
  }
  AppendSectionHeader(out, theme, layout, "Skills");
  if (!expanded) {
    std::vector<std::string> labels;
    labels.reserve(skills.size());
    for (const auto& s : skills) {
      labels.push_back(SanitizeUntrustedOneLine(s.name));
    }
    AppendCompactSectionList(out, theme, layout, std::move(labels),
                             /*sort=*/true);
  } else {
    std::sort(skills.begin(), skills.end(), [](const auto& a, const auto& b) {
      return a.name != b.name ? a.name < b.name : a.file_path < b.file_path;
    });
    for (const auto& s : skills) {
      const std::string safe_name = SanitizeUntrustedOneLine(s.name);
      const std::string safe_path =
          SanitizeUntrustedOneLine(ShortenHomePath(s.file_path));
      AppendWrappedLine(out,
                        "  " + theme.Fg(ThemeToken::kText, safe_name) + "  " +
                            theme.Fg(ThemeToken::kDim, safe_path),
                        layout);
    }
  }
  out.emplace_back();
}

void AppendPromptsSection(
    std::vector<std::string>& out,
    std::vector<pike::session::ReadPromptTemplate> prompts, const Theme& theme,
    const OutputLayout& layout, bool expanded) {
  if (prompts.empty()) {
    return;
  }
  AppendSectionHeader(out, theme, layout, "Prompts");
  if (!expanded) {
    std::vector<std::string> labels;
    labels.reserve(prompts.size());
    for (const auto& p : prompts) {
      labels.push_back("/" + SanitizeUntrustedOneLine(p.name));
    }
    AppendCompactSectionList(out, theme, layout, std::move(labels),
                             /*sort=*/true);
  } else {
    std::sort(prompts.begin(), prompts.end(), [](const auto& a, const auto& b) {
      return a.name != b.name ? a.name < b.name : a.file_path < b.file_path;
    });
    for (const auto& p : prompts) {
      const std::string safe_name = "/" + SanitizeUntrustedOneLine(p.name);
      const std::string safe_path =
          SanitizeUntrustedOneLine(ShortenHomePath(p.file_path));
      AppendWrappedLine(out,
                        "  " + theme.Fg(ThemeToken::kText, safe_name) + "  " +
                            theme.Fg(ThemeToken::kDim, safe_path),
                        layout);
    }
  }
  out.emplace_back();
}

void AppendThemesSection(std::vector<std::string>& out,
                         std::vector<pike::session::ReadTheme> themes,
                         const Theme& theme, const OutputLayout& layout,
                         bool expanded) {
  if (themes.empty()) {
    return;
  }
  AppendSectionHeader(out, theme, layout, "Themes");
  if (!expanded) {
    std::vector<std::string> labels;
    labels.reserve(themes.size());
    for (const auto& t : themes) {
      labels.push_back(SanitizeUntrustedOneLine(t.name));
    }
    AppendCompactSectionList(out, theme, layout, std::move(labels),
                             /*sort=*/true);
  } else {
    std::sort(themes.begin(), themes.end(), [](const auto& a, const auto& b) {
      return a.name != b.name ? a.name < b.name : a.file_path < b.file_path;
    });
    for (const auto& t : themes) {
      const std::string safe_name = SanitizeUntrustedOneLine(t.name);
      const std::string safe_path =
          SanitizeUntrustedOneLine(ShortenHomePath(t.file_path));
      AppendWrappedLine(out,
                        "  " + theme.Fg(ThemeToken::kText, safe_name) + "  " +
                            theme.Fg(ThemeToken::kDim, safe_path),
                        layout);
    }
  }
  out.emplace_back();
}

void AppendMcpSection(std::vector<std::string>& out,
                      std::vector<pike::session::ReadMcpServer> servers,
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
                       SanitizeUntrustedOneLine(srv.state) + ")");
    }
    AppendCompactSectionList(out, theme, layout, std::move(labels),
                             /*sort=*/false);
  } else {
    for (const auto& srv : servers) {
      const std::string safe_name = SanitizeUntrustedOneLine(srv.name);
      const std::string safe_state = SanitizeUntrustedOneLine(srv.state);
      const std::string safe_exposure = SanitizeUntrustedOneLine(srv.exposure);
      ThemeToken state_tok = ThemeToken::kDim;
      if (srv.state == "failed") {
        state_tok = ThemeToken::kError;
      } else if (srv.state == "needs-auth") {
        state_tok = ThemeToken::kWarning;
      } else if (srv.state == "connected") {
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
        const ThemeToken err_tok = srv.state == "needs-auth"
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
    const std::vector<pike::session::ReadResourceDiagnostic>& resource_diags,
    const std::vector<std::string>* startup_diags, const Theme& theme,
    const OutputLayout& layout) {
  const bool has_startup = startup_diags != nullptr && !startup_diags->empty();
  if (resource_diags.empty() && !has_startup) {
    return;
  }
  AppendSectionHeader(out, theme, layout, "Diagnostics", ThemeToken::kWarning);
  for (const auto& diag : resource_diags) {
    const ThemeToken tok =
        diag.severity == "error" ? ThemeToken::kError : ThemeToken::kWarning;
    std::string line = "  ";
    if (!diag.scope.empty()) {
      line += "[" + SanitizeUntrustedOneLine(diag.scope) + "] ";
    }
    if (!diag.path.empty()) {
      line += SanitizeUntrustedOneLine(ShortenHomePath(diag.path)) + ": ";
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
  return verbose || settings.quiet_startup != "true";
}

bool ShouldShowStartupDetails(const pike::config::Settings& settings,
                              bool verbose) noexcept {
  return verbose || (settings.quiet_startup != "true" &&
                     settings.quiet_startup != "header");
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
  const std::string_view version = options.version.empty()
                                       ? std::string_view{PIKE_VERSION_STRING}
                                       : options.version;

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
  AppendWrappedLine(
      out,
      theme.Fg(ThemeToken::kDim,
               "Pike can explain its own features and docs — type a prompt to "
               "begin."),
      layout);
  out.emplace_back();

  if (show_details) {
    if (options.scoped_models != nullptr) {
      AppendModelScopeSection(out, keybindings, theme, layout,
                              *options.scoped_models);
    }
    AppendContextSection(out, base.resources.context_files, theme, layout,
                         expanded);
    AppendSkillsSection(out, base.resources.skills, theme, layout, expanded);
    AppendPromptsSection(out, base.resources.prompt_templates, theme, layout,
                         expanded);
    AppendThemesSection(out, base.resources.themes, theme, layout, expanded);
    AppendMcpSection(out, base.mcp_servers, theme, layout, expanded);
    AppendDiagnosticsSection(out, base.resources.diagnostics,
                             options.startup_diagnostics, theme, layout);
  }

  return out;
}

}  // namespace pike::tui
