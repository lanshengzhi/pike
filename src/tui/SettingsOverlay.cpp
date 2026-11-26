#include "OverlayController.hpp"

#include "Completion.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/ai/ModelResolver.hpp"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {
namespace {

constexpr const char* kClearOverrideValue = "__clear__";

void AppendWrappedMutedBlock(std::vector<std::string>& lines,
                             std::string_view text, const Theme& theme,
                             int inner_w, int max_lines, ThemeToken color) {
  if (text.empty() || max_lines <= 0) {
    return;
  }
  const std::vector<std::string> wrapped =
      WrapAnsiText(std::string{text}, std::max(8, inner_w - 2));
  const int count = std::min(static_cast<int>(wrapped.size()), max_lines);
  for (int i = 0; i < count; ++i) {
    std::string line = wrapped[static_cast<std::size_t>(i)];
    if (i == count - 1 && static_cast<int>(wrapped.size()) > count) {
      line = TruncateToWidth(line, std::max(4, inner_w - 5)) + "...";
    }
    lines.push_back(WrapModalRow("  " + theme.Fg(color, line), theme, inner_w));
  }
}

struct SubmenuOption {
  std::string value{};
  std::string label{};
  std::string description{};
  bool is_current{false};
};

std::optional<std::pair<std::string, std::string>> ParseAutoThemeSelector(
    std::string_view selector) {
  const std::size_t slash = selector.find('/');
  if (slash == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view light = TrimAsciiView(selector.substr(0, slash));
  const std::string_view dark = TrimAsciiView(selector.substr(slash + 1));
  if (light.empty() || dark.empty()) {
    return std::nullopt;
  }
  return std::pair<std::string, std::string>{std::string{light},
                                             std::string{dark}};
}

std::string PreferredThemeName(const std::vector<std::string>& available,
                               std::string_view preferred,
                               std::string_view fallback) {
  if (!preferred.empty() && std::find(available.begin(), available.end(),
                                      preferred) != available.end()) {
    return std::string{preferred};
  }
  if (std::find(available.begin(), available.end(), fallback) !=
      available.end()) {
    return std::string{fallback};
  }
  return available.empty() ? std::string{fallback} : available.front();
}

std::string ThemeDescriptionFor(std::string_view value) {
  if (value == "system") {
    return "Theme created from your terminal's colors";
  }
  if (value == "/") {
    return "Use separate themes for light and dark terminal appearance";
  }
  return "";
}

std::vector<SubmenuOption> BuildThemeOptions(const SettingsOverlayState& s,
                                             bool include_automatic) {
  std::vector<SubmenuOption> out;
  std::string active_value = s.single_theme;
  if (s.submenu == SettingsSubmenuKind::kThemeAutoLightPick) {
    active_value = s.light_theme;
  } else if (s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick) {
    active_value = s.dark_theme;
  }

  const bool has_system =
      std::find(s.available_themes.begin(), s.available_themes.end(),
                "system") != s.available_themes.end();
  if (has_system) {
    out.push_back(SubmenuOption{
        .value = "system",
        .label = "system",
        .description = ThemeDescriptionFor("system"),
        .is_current = (active_value == "system"),
    });
  }
  if (include_automatic) {
    out.push_back(SubmenuOption{
        .value = "/",
        .label = "automatic",
        .description = ThemeDescriptionFor("/"),
        .is_current = false,
    });
  }
  for (const std::string& name : s.available_themes) {
    if (name == "system") {
      continue;
    }
    out.push_back(SubmenuOption{
        .value = name,
        .label = name,
        .description = "",
        .is_current = (active_value == name),
    });
  }
  return out;
}

std::vector<SubmenuOption> FilterSubmenuOptions(
    const std::vector<SubmenuOption>& options, std::string_view query) {
  if (query.empty()) {
    return options;
  }
  struct Scored {
    double score{0.0};
    std::size_t idx{0};
  };
  std::vector<Scored> matches;
  for (std::size_t i = 0; i < options.size(); ++i) {
    const std::string text = options[i].label + " " + options[i].description;
    const FuzzyMatchResult res = FuzzyMatch(query, text);
    if (res.matches) {
      matches.push_back(Scored{.score = res.score, .idx = i});
    }
  }
  std::stable_sort(
      matches.begin(), matches.end(),
      [](const Scored& a, const Scored& b) { return a.score < b.score; });
  std::vector<SubmenuOption> filtered;
  filtered.reserve(matches.size());
  for (const Scored& m : matches) {
    filtered.push_back(options[m.idx]);
  }
  return filtered;
}

std::vector<SubmenuOption> BuildAutomaticThemeMenuOptions(
    const SettingsOverlayState& s) {
  return {
      SubmenuOption{
          .value = "light",
          .label = "Light theme",
          .description =
              "Theme to use in automatic mode when the terminal is light (" +
              s.light_theme + ")",
      },
      SubmenuOption{
          .value = "dark",
          .label = "Dark theme",
          .description =
              "Theme to use in automatic mode when the terminal is dark (" +
              s.dark_theme + ")",
      },
      SubmenuOption{
          .value = "apply",
          .label = "Apply",
          .description =
              "Save and go back (" + s.light_theme + "/" + s.dark_theme + ")",
      },
      SubmenuOption{
          .value = "single",
          .label = "Change mode",
          .description = "Switch to one theme for light and dark",
      },
  };
}

std::vector<SubmenuOption> BuildModelThinkingModelOptions(
    const SettingsOverlayState& s) {
  std::vector<pike::ai::ModelInfo> models = s.available_models;
  SortModelsByPriority(models, s.current_provider, s.current_model_id,
                       s.default_provider, s.default_model_id);
  std::vector<SubmenuOption> out;
  for (const pike::ai::ModelInfo& m : models) {
    const std::string key = MakeFullModelId(m.provider, m.id);
    std::string desc;
    if (const auto it = s.model_thinking_levels.find(key);
        it != s.model_thinking_levels.end()) {
      desc = it->second;
    }
    out.push_back(SubmenuOption{
        .value = key,
        .label = m.id + " [" + m.provider + "]",
        .description = std::move(desc),
        .is_current = ModelsMatch(m, s.current_provider, s.current_model_id),
    });
  }
  if (out.empty()) {
    out.push_back(SubmenuOption{
        .value = "__none__",
        .label = "No models available",
        .description = "Configure a provider or API key first",
    });
  }
  return out;
}

std::vector<SubmenuOption> BuildModelThinkingLevelOptions(
    const SettingsOverlayState& s) {
  const std::string key =
      MakeFullModelId(s.selected_model_provider, s.selected_model_id);
  const auto ov_it = s.model_thinking_levels.find(key);
  const std::string active_override =
      ov_it != s.model_thinking_levels.end() ? ov_it->second : std::string{};

  std::vector<SubmenuOption> out;
  for (const pike::ai::ThinkingLevel lvl : s.selected_model_levels) {
    const std::string name{pike::ai::ThinkingLevelName(lvl)};
    out.push_back(SubmenuOption{
        .value = name,
        .label = name,
        .description = std::string{ThinkingLevelDescription(lvl)},
        .is_current = (name == active_override),
    });
  }
  if (!active_override.empty()) {
    out.push_back(SubmenuOption{
        .value = kClearOverrideValue,
        .label = "(clear override)",
        .description =
            "Revert to global default (" + s.global_default_thinking + ")",
    });
  }
  return out;
}

std::vector<SubmenuOption> ActiveSubmenuOptions(const SettingsOverlayState& s) {
  switch (s.submenu) {
    case SettingsSubmenuKind::kThemeSingle:
      return FilterSubmenuOptions(
          BuildThemeOptions(s, /*include_automatic=*/true), s.submenu_filter);
    case SettingsSubmenuKind::kThemeAutomatic:
      return BuildAutomaticThemeMenuOptions(s);
    case SettingsSubmenuKind::kThemeAutoLightPick:
    case SettingsSubmenuKind::kThemeAutoDarkPick:
      return FilterSubmenuOptions(
          BuildThemeOptions(s, /*include_automatic=*/false), s.submenu_filter);
    case SettingsSubmenuKind::kModelThinkingModel:
      return FilterSubmenuOptions(BuildModelThinkingModelOptions(s),
                                  s.submenu_filter);
    case SettingsSubmenuKind::kModelThinkingLevel:
      return BuildModelThinkingLevelOptions(s);
    case SettingsSubmenuKind::kNone:
      return {};
  }
  return {};
}

bool IsSearchableSettingsSubmenu(SettingsSubmenuKind submenu) noexcept {
  return submenu == SettingsSubmenuKind::kThemeSingle ||
         submenu == SettingsSubmenuKind::kThemeAutoLightPick ||
         submenu == SettingsSubmenuKind::kThemeAutoDarkPick ||
         submenu == SettingsSubmenuKind::kModelThinkingModel;
}

std::size_t FindOptionIndex(const std::vector<SubmenuOption>& opts,
                            std::string_view value) {
  for (std::size_t i = 0; i < opts.size(); ++i) {
    if (opts[i].value == value) {
      return i;
    }
  }
  return 0;
}

std::vector<std::size_t> FilteredSettingsItemIndices(
    const std::vector<SettingsItemSpec>& items, std::string_view query) {
  std::vector<std::size_t> out;
  if (query.empty()) {
    out.reserve(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
      out.push_back(i);
    }
    return out;
  }
  struct Scored {
    double score{0.0};
    std::size_t idx{0};
  };
  std::vector<Scored> matches;
  for (std::size_t i = 0; i < items.size(); ++i) {
    const SettingsItemSpec& item = items[i];
    const FuzzyMatchResult label_match =
        FuzzyMatch(query, item.label + " " + item.key);
    if (label_match.matches) {
      matches.push_back(Scored{.score = label_match.score, .idx = i});
      continue;
    }
    const FuzzyMatchResult desc_match =
        FuzzyMatch(query, item.value + " " + item.description);
    if (desc_match.matches) {
      matches.push_back(Scored{.score = desc_match.score + 50.0, .idx = i});
    }
  }
  std::stable_sort(
      matches.begin(), matches.end(),
      [](const Scored& a, const Scored& b) { return a.score < b.score; });
  out.reserve(matches.size());
  for (const Scored& m : matches) {
    out.push_back(m.idx);
  }
  return out;
}

void PreviewHighlightedTheme(const SettingsOverlayState& s,
                             const std::vector<SubmenuOption>& opts,
                             OverlayHost& host) {
  if (s.submenu != SettingsSubmenuKind::kThemeSingle &&
      s.submenu != SettingsSubmenuKind::kThemeAutoLightPick &&
      s.submenu != SettingsSubmenuKind::kThemeAutoDarkPick) {
    return;
  }
  if (opts.empty() || s.submenu_index >= opts.size()) {
    return;
  }
  const std::string& val = opts[s.submenu_index].value;
  const std::string selector =
      val == "/" ? (s.light_theme + "/" + s.dark_theme) : val;
  host.OnPreviewTheme(selector);
}

void EnterThemeSubmenu(SettingsOverlayState& s, std::size_t saved_main_idx,
                       std::string_view current_theme, OverlayHost& host) {
  s.saved_main_index = saved_main_idx;
  s.original_theme = std::string{current_theme};
  s.submenu_filter.clear();

  const auto auto_pair = ParseAutoThemeSelector(current_theme);
  const std::string fixed = current_theme.find('/') == std::string_view::npos
                                ? std::string{current_theme}
                                : std::string{};
  const std::string fallback =
      PreferredThemeName(s.available_themes, fixed, "system");
  s.light_theme =
      auto_pair.has_value()
          ? PreferredThemeName(s.available_themes, auto_pair->first, "system")
          : fallback;
  s.dark_theme =
      auto_pair.has_value()
          ? PreferredThemeName(s.available_themes, auto_pair->second, "system")
          : fallback;
  const std::string active_auto =
      s.terminal_appearance == ThemeAppearance::kLight ? s.light_theme
                                                       : s.dark_theme;
  s.single_theme = PreferredThemeName(
      s.available_themes, fixed.empty() ? active_auto : fixed, "system");

  if (auto_pair.has_value()) {
    s.submenu = SettingsSubmenuKind::kThemeAutomatic;
    s.submenu_index = 0;
  } else {
    s.submenu = SettingsSubmenuKind::kThemeSingle;
    const std::vector<SubmenuOption> opts = ActiveSubmenuOptions(s);
    s.submenu_index = FindOptionIndex(opts, s.single_theme);
    PreviewHighlightedTheme(s, opts, host);
  }
}

void EnterModelThinkingSubmenu(SettingsOverlayState& s,
                               std::size_t saved_main_idx) {
  s.saved_main_index = saved_main_idx;
  s.submenu_filter.clear();
  s.submenu = SettingsSubmenuKind::kModelThinkingModel;
  const std::vector<SubmenuOption> opts = ActiveSubmenuOptions(s);
  const std::string cur_key =
      MakeFullModelId(s.current_provider, s.current_model_id);
  const std::string def_key =
      MakeFullModelId(s.default_provider, s.default_model_id);
  s.submenu_index = 0;
  for (std::size_t i = 0; i < opts.size(); ++i) {
    if (opts[i].value == cur_key ||
        (s.current_model_id.empty() && opts[i].value == def_key)) {
      s.submenu_index = i;
      break;
    }
  }
}

std::string SubmenuPromptText(SettingsSubmenuKind submenu) {
  switch (submenu) {
    case SettingsSubmenuKind::kThemeSingle:
      return "Select a theme, or choose automatic to follow terminal "
             "appearance.";
    case SettingsSubmenuKind::kThemeAutomatic:
      return "Choose themes for terminal light and dark appearance.";
    case SettingsSubmenuKind::kThemeAutoLightPick:
      return "Select the theme to use for light terminal appearance.";
    case SettingsSubmenuKind::kThemeAutoDarkPick:
      return "Select the theme to use for dark terminal appearance.";
    case SettingsSubmenuKind::kModelThinkingModel:
      return "Select a model to configure";
    case SettingsSubmenuKind::kModelThinkingLevel:
      return "Select default thinking level for this model";
    case SettingsSubmenuKind::kNone:
      return "";
  }
  return "";
}

std::string AutomaticThemeValueTag(const SettingsOverlayState& s,
                                   std::string_view value) {
  if (value == "light") return s.light_theme;
  if (value == "dark") return s.dark_theme;
  if (value == "apply") return "save and go back";
  if (value == "single") return "switch to single theme";
  return "";
}

void AppendSettingsMainBody(std::vector<std::string>& lines,
                            const SettingsOverlayState& s,
                            std::string_view filter, std::size_t& selected_idx,
                            const Theme& theme, int inner_w, int max_h) {
  const int avail_body = std::max(1, max_h - 4);
  AppendOverlayFilterRow(lines, filter, theme, inner_w,
                         "type to filter settings...");

  const std::vector<std::size_t> visible =
      FilteredSettingsItemIndices(s.items, filter);
  if (visible.empty()) {
    lines.push_back(
        WrapModalRow(theme.Fg(ThemeToken::kMuted, "  No matching settings"),
                     theme, inner_w));
    return;
  }
  selected_idx = std::min(selected_idx, visible.size() - 1);
  const SettingsItemSpec& active = s.items[visible[selected_idx]];
  const int desc_cap = avail_body >= 8 ? 2 : (avail_body >= 5 ? 1 : 0);
  const std::vector<std::string> desc_lines =
      (!active.description.empty() && desc_cap > 0)
          ? WrapAnsiText(active.description, std::max(8, inner_w - 2))
          : std::vector<std::string>{};
  const int desc_rows = std::min(desc_cap, static_cast<int>(desc_lines.size()));
  const int spacer_rows = (desc_rows > 0 && avail_body >= 7) ? 1 : 0;

  const int count = static_cast<int>(visible.size());
  const int non_list = 1 + spacer_rows + desc_rows;
  const int raw_list = std::max(1, avail_body - non_list);
  const int list_rows = count > raw_list ? std::max(1, raw_list - 1) : raw_list;

  int max_label_w = 18;
  for (const std::size_t idx : visible) {
    max_label_w = std::max(max_label_w, VisibleWidth(s.items[idx].label));
  }
  const int label_col =
      std::clamp(max_label_w + 2, 16, std::max(16, inner_w - 18));

  const auto [start, end] =
      ComputeOverlayWindow(count, selected_idx, list_rows);
  for (int i = start; i < end; ++i) {
    const bool sel = static_cast<std::size_t>(i) == selected_idx;
    const SettingsItemSpec& item =
        s.items[visible[static_cast<std::size_t>(i)]];
    const std::string prefix =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string padded_label =
        PadToWidth(TruncateToWidth(item.label, label_col), label_col);
    const std::string styled_label =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, padded_label))
            : theme.Fg(ThemeToken::kText, padded_label);
    const std::string val_str = SanitizeUntrustedOneLine(item.value);
    const std::string styled_val = sel ? theme.Fg(ThemeToken::kAccent, val_str)
                                       : theme.Fg(ThemeToken::kMuted, val_str);
    const std::string row = prefix + styled_label + styled_val;
    lines.push_back(sel ? StyleModalSelectedRow(row, theme, inner_w)
                        : WrapModalRow(row, theme, inner_w));
  }
  AppendOverlayScrollIndicator(lines, selected_idx, start, end, count, theme,
                               inner_w);
  if (spacer_rows > 0) {
    lines.push_back(WrapModalRow("", theme, inner_w));
  }
  AppendWrappedMutedBlock(lines, active.description, theme, inner_w, desc_rows,
                          ThemeToken::kMuted);
}

void AppendSettingsSubmenuBody(std::vector<std::string>& lines,
                               SettingsOverlayState& s, const Theme& theme,
                               int inner_w, int max_h) {
  const int avail_body = std::max(1, max_h - 4);
  const std::string prompt = SubmenuPromptText(s.submenu);
  int used = 0;
  if (!prompt.empty() && avail_body >= 4) {
    lines.push_back(
        WrapModalRow(theme.Fg(ThemeToken::kMuted, prompt), theme, inner_w));
    ++used;
  }
  if (IsSearchableSettingsSubmenu(s.submenu)) {
    AppendOverlayFilterRow(lines, s.submenu_filter, theme, inner_w,
                           "type to filter...");
    ++used;
  }

  const std::vector<SubmenuOption> opts = ActiveSubmenuOptions(s);
  if (opts.empty()) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "  No matching entries"), theme, inner_w));
    return;
  }
  s.submenu_index = std::min(s.submenu_index, opts.size() - 1);
  const SubmenuOption& active = opts[s.submenu_index];
  const int desc_rows =
      (!active.description.empty() && avail_body - used >= 4) ? 1 : 0;
  const int raw_list = std::max(1, avail_body - used - desc_rows);
  const int count = static_cast<int>(opts.size());
  const int list_rows = count > raw_list ? std::max(1, raw_list - 1) : raw_list;
  const auto [start, end] =
      ComputeOverlayWindow(count, s.submenu_index, list_rows);
  const bool show_check = s.submenu != SettingsSubmenuKind::kThemeAutomatic &&
                          s.submenu != SettingsSubmenuKind::kModelThinkingModel;

  for (int i = start; i < end; ++i) {
    const bool sel = static_cast<std::size_t>(i) == s.submenu_index;
    const SubmenuOption& opt = opts[static_cast<std::size_t>(i)];
    const std::string prefix =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    std::string mark;
    if (show_check) {
      mark = opt.is_current ? theme.Fg(ThemeToken::kAccent, "✓ ")
                            : std::string{"  "};
    }
    const std::string label =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, opt.label))
            : theme.Fg(ThemeToken::kText, opt.label);
    std::string content = prefix + mark + label;
    if (s.submenu == SettingsSubmenuKind::kThemeAutomatic) {
      content += "  " + theme.Fg(ThemeToken::kMuted,
                                 AutomaticThemeValueTag(s, opt.value));
    } else if (s.submenu == SettingsSubmenuKind::kModelThinkingModel &&
               !opt.description.empty()) {
      content += "  " + theme.Fg(ThemeToken::kMuted, opt.description);
    }
    lines.push_back(sel ? StyleModalSelectedRow(content, theme, inner_w)
                        : WrapModalRow(content, theme, inner_w));
  }
  AppendOverlayScrollIndicator(lines, s.submenu_index, start, end, count, theme,
                               inner_w);
  AppendWrappedMutedBlock(lines, active.description, theme, inner_w, desc_rows,
                          ThemeToken::kMuted);
}

void HandleSettingsSubmenuCancel(SettingsOverlayState& s,
                                 std::size_t& main_index, OverlayHost& host) {
  if (s.submenu == SettingsSubmenuKind::kThemeAutoLightPick ||
      s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick) {
    s.submenu_index =
        s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick ? 1 : 0;
    s.submenu = SettingsSubmenuKind::kThemeAutomatic;
    s.submenu_filter.clear();
    host.OnPreviewTheme(s.light_theme + "/" + s.dark_theme);
    return;
  }
  if (s.submenu == SettingsSubmenuKind::kThemeSingle ||
      s.submenu == SettingsSubmenuKind::kThemeAutomatic) {
    const std::string revert_to = s.original_theme;
    s.submenu = SettingsSubmenuKind::kNone;
    s.submenu_filter.clear();
    main_index = s.saved_main_index;
    host.OnPreviewTheme(revert_to);
    return;
  }
  if (s.submenu == SettingsSubmenuKind::kModelThinkingLevel) {
    const std::string focus =
        MakeFullModelId(s.selected_model_provider, s.selected_model_id);
    s.submenu = SettingsSubmenuKind::kModelThinkingModel;
    s.submenu_filter.clear();
    s.submenu_index = FindOptionIndex(ActiveSubmenuOptions(s), focus);
    host.OnRequestRender();
    return;
  }
  s.submenu = SettingsSubmenuKind::kNone;
  s.submenu_filter.clear();
  main_index = s.saved_main_index;
  host.OnRequestRender();
}

void HandleSettingsThemeConfirm(SettingsOverlayState& s,
                                const SubmenuOption& chosen,
                                std::size_t& main_index, OverlayHost& host) {
  if (s.submenu == SettingsSubmenuKind::kThemeSingle) {
    if (chosen.value == "/") {
      s.submenu = SettingsSubmenuKind::kThemeAutomatic;
      s.submenu_index = 0;
      s.submenu_filter.clear();
      host.OnPreviewTheme(s.light_theme + "/" + s.dark_theme);
    } else {
      s.single_theme = chosen.value;
      s.submenu = SettingsSubmenuKind::kNone;
      s.submenu_filter.clear();
      main_index = s.saved_main_index;
      host.OnApplyTheme(chosen.value);
    }
    return;
  }
  if (s.submenu == SettingsSubmenuKind::kThemeAutomatic) {
    if (chosen.value == "light" || chosen.value == "dark") {
      const bool is_dark = chosen.value == "dark";
      s.submenu = is_dark ? SettingsSubmenuKind::kThemeAutoDarkPick
                          : SettingsSubmenuKind::kThemeAutoLightPick;
      s.submenu_filter.clear();
      const std::string& target = is_dark ? s.dark_theme : s.light_theme;
      const std::vector<SubmenuOption> sub_opts = ActiveSubmenuOptions(s);
      s.submenu_index = FindOptionIndex(sub_opts, target);
      PreviewHighlightedTheme(s, sub_opts, host);
    } else if (chosen.value == "apply") {
      const std::string combined = s.light_theme + "/" + s.dark_theme;
      s.submenu = SettingsSubmenuKind::kNone;
      s.submenu_filter.clear();
      main_index = s.saved_main_index;
      host.OnApplyTheme(combined);
    } else if (chosen.value == "single") {
      s.single_theme = s.terminal_appearance == ThemeAppearance::kLight
                           ? s.light_theme
                           : s.dark_theme;
      s.submenu = SettingsSubmenuKind::kThemeSingle;
      s.submenu_filter.clear();
      const std::vector<SubmenuOption> sub_opts = ActiveSubmenuOptions(s);
      s.submenu_index = FindOptionIndex(sub_opts, s.single_theme);
      PreviewHighlightedTheme(s, sub_opts, host);
    }
    return;
  }
  const bool is_dark = s.submenu == SettingsSubmenuKind::kThemeAutoDarkPick;
  if (is_dark) {
    s.dark_theme = chosen.value;
  } else {
    s.light_theme = chosen.value;
  }
  s.submenu = SettingsSubmenuKind::kThemeAutomatic;
  s.submenu_index = is_dark ? 1 : 0;
  s.submenu_filter.clear();
  host.OnPreviewTheme(s.light_theme + "/" + s.dark_theme);
}

void HandleSettingsModelThinkingConfirm(SettingsOverlayState& s,
                                        const SubmenuOption& chosen,
                                        std::size_t& main_index,
                                        OverlayHost& host) {
  if (s.submenu == SettingsSubmenuKind::kModelThinkingModel) {
    if (chosen.value == "__none__") {
      return;
    }
    const std::size_t slash = chosen.value.find('/');
    s.selected_model_provider = slash == std::string::npos
                                    ? std::string{}
                                    : chosen.value.substr(0, slash);
    s.selected_model_id = slash == std::string::npos
                              ? chosen.value
                              : chosen.value.substr(slash + 1);
    std::optional<pike::ai::ModelInfo> found_model;
    for (const pike::ai::ModelInfo& m : s.available_models) {
      if (ModelsMatch(m, s.selected_model_provider, s.selected_model_id)) {
        found_model = m;
        break;
      }
    }
    s.selected_model_levels = pike::ai::AvailableThinkingLevels(found_model);
    if (s.selected_model_levels.empty()) {
      s.selected_model_levels.push_back(pike::ai::ThinkingLevel::kOff);
    }
    s.submenu = SettingsSubmenuKind::kModelThinkingLevel;
    s.submenu_filter.clear();
    s.submenu_index = 0;
    if (const auto ov = s.model_thinking_levels.find(chosen.value);
        ov != s.model_thinking_levels.end()) {
      for (std::size_t i = 0; i < s.selected_model_levels.size(); ++i) {
        if (pike::ai::ThinkingLevelName(s.selected_model_levels[i]) ==
            ov->second) {
          s.submenu_index = i;
          break;
        }
      }
    }
    host.OnRequestRender();
    return;
  }

  const std::string provider = s.selected_model_provider;
  const std::string model_id = s.selected_model_id;
  const std::string full_key = MakeFullModelId(provider, model_id);
  std::optional<pike::ai::ThinkingLevel> parsed_lvl;
  if (chosen.value == kClearOverrideValue) {
    s.model_thinking_levels.erase(full_key);
  } else {
    parsed_lvl = pike::ai::ParseThinkingLevel(chosen.value);
    if (parsed_lvl.has_value()) {
      s.model_thinking_levels[full_key] = chosen.value;
    }
  }
  s.submenu = SettingsSubmenuKind::kNone;
  s.submenu_filter.clear();
  main_index = s.saved_main_index;
  host.OnSetModelThinkingLevel(provider, model_id, parsed_lvl);
}

void HandleSettingsSubmenuKey(SettingsOverlayState& s, std::size_t& main_index,
                              const InputEvent& event,
                              const KeybindingsManager& keybindings,
                              OverlayHost& host) {
  const std::vector<SubmenuOption> opts = ActiveSubmenuOptions(s);
  const bool searchable = IsSearchableSettingsSubmenu(s.submenu);

  if (event.key == Key::kCtrlC && !s.submenu_filter.empty() && searchable) {
    s.submenu_filter.clear();
    s.submenu_index = 0;
    PreviewHighlightedTheme(s, ActiveSubmenuOptions(s), host);
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.cancel")) {
    HandleSettingsSubmenuCancel(s, main_index, host);
    return;
  }

  if (HandleOverlayListNavKey(event, keybindings, s.submenu_index,
                              opts.size())) {
    PreviewHighlightedTheme(s, opts, host);
    host.OnRequestRender();
    return;
  }

  if (keybindings.Matches(event, "tui.select.confirm")) {
    if (opts.empty()) {
      return;
    }
    const SubmenuOption chosen =
        opts[std::min(s.submenu_index, opts.size() - 1)];
    if (s.submenu == SettingsSubmenuKind::kModelThinkingModel ||
        s.submenu == SettingsSubmenuKind::kModelThinkingLevel) {
      HandleSettingsModelThinkingConfirm(s, chosen, main_index, host);
    } else {
      HandleSettingsThemeConfirm(s, chosen, main_index, host);
    }
    return;
  }

  if (searchable && ApplyOverlayFilterKey(event, s.submenu_filter)) {
    s.submenu_index = 0;
    PreviewHighlightedTheme(s, ActiveSubmenuOptions(s), host);
    host.OnRequestRender();
  }
}

}  // namespace

void OverlayController::OpenSettingsOverlay(SettingsOverlayState state) {
  ResetSessionState();
  ResetSelectorOverlayStates();
  kind_ = OverlayKind::kSettings;
  filter_.clear();
  settings_ = std::move(state);
  selector_index_ = 0;
}

void OverlayController::RefreshSettingsOverlay(
    std::vector<SettingsItemSpec> items,
    std::map<std::string, std::string> model_thinking_levels,
    std::string global_default_thinking) {
  if (kind_ != OverlayKind::kSettings) {
    return;
  }
  settings_.items = std::move(items);
  settings_.model_thinking_levels = std::move(model_thinking_levels);
  settings_.global_default_thinking = std::move(global_default_thinking);
  const std::vector<std::size_t> visible =
      FilteredSettingsItemIndices(settings_.items, filter_);
  selector_index_ =
      visible.empty() ? 0 : std::min(selector_index_, visible.size() - 1);
}

std::string OverlayController::BuildSettingsTitle() const {
  switch (settings_.submenu) {
    case SettingsSubmenuKind::kNone:
      return "Settings";
    case SettingsSubmenuKind::kThemeSingle:
      return "Settings › Theme";
    case SettingsSubmenuKind::kThemeAutomatic:
      return "Settings › Automatic Theme";
    case SettingsSubmenuKind::kThemeAutoLightPick:
      return "Settings › Light Theme";
    case SettingsSubmenuKind::kThemeAutoDarkPick:
      return "Settings › Dark Theme";
    case SettingsSubmenuKind::kModelThinkingModel:
      return "Settings › Per-Model Thinking Level";
    case SettingsSubmenuKind::kModelThinkingLevel:
      return "Thinking Level for " + settings_.selected_model_id + " [" +
             settings_.selected_model_provider + "]";
  }
  return "Settings";
}

std::string OverlayController::BuildSettingsFooter(
    const KeybindingsManager* keybindings) const {
  const std::string confirm =
      FormatOverlayKeyLabel(keybindings, "tui.select.confirm", "enter");
  const std::string cancel =
      FormatOverlayKeyLabel(keybindings, "tui.select.cancel", "esc");
  if (settings_.submenu == SettingsSubmenuKind::kNone) {
    return "Type to filter · " + confirm + " change · " + cancel + " close";
  }
  return confirm + " select · " + cancel + " back";
}

void OverlayController::AppendSettingsOverlayBody(
    std::vector<std::string>& lines, const Theme& theme, int inner_w,
    int max_h) {
  if (settings_.submenu == SettingsSubmenuKind::kNone) {
    AppendSettingsMainBody(lines, settings_, filter_, selector_index_, theme,
                           inner_w, max_h);
  } else {
    AppendSettingsSubmenuBody(lines, settings_, theme, inner_w, max_h);
  }
}

void OverlayController::HandleSettingsKey(const InputEvent& event,
                                          const KeybindingsManager& keybindings,
                                          OverlayHost& host) {
  if (settings_.submenu != SettingsSubmenuKind::kNone) {
    HandleSettingsSubmenuKey(settings_, selector_index_, event, keybindings,
                             host);
    return;
  }
  const std::vector<std::size_t> visible =
      FilteredSettingsItemIndices(settings_.items, filter_);
  if (event.key == Key::kCtrlC ||
      keybindings.Matches(event, "tui.select.cancel")) {
    if (!filter_.empty()) {
      filter_.clear();
      selector_index_ = 0;
    } else {
      Close();
    }
    host.OnRequestRender();
    return;
  }

  if (HandleOverlayListNavKey(event, keybindings, selector_index_,
                              visible.size())) {
    host.OnRequestRender();
    return;
  }

  const bool space_toggle = event.key == Key::kText && !event.ctrl &&
                            !event.alt && event.text == " " && filter_.empty();
  if (keybindings.Matches(event, "tui.select.confirm") || space_toggle) {
    if (visible.empty()) {
      return;
    }
    const SettingsItemSpec& item = settings_.items[visible[selector_index_]];
    if (item.key == "theme") {
      EnterThemeSubmenu(settings_, selector_index_, item.value, host);
      host.OnRequestRender();
    } else if (item.key == "model_thinking_levels") {
      EnterModelThinkingSubmenu(settings_, selector_index_);
      host.OnRequestRender();
    } else {
      host.OnCycleSetting(item.key);
    }
    return;
  }
  if (ApplyOverlayFilterKey(event, filter_)) {
    selector_index_ = 0;
    host.OnRequestRender();
  }
}

}  // namespace pike::tui::detail
