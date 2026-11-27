#include "OverlayController.hpp"

#include "PromptEditor.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "pike/config/ProjectTrust.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {

std::string ApplySelectedBg(std::string_view fitted, const Theme& theme) {
  const std::string bg = theme.BgSgr(ThemeToken::kSelectedBg);
  if (bg.empty()) {
    return std::string{fitted};
  }
  std::string out = bg;
  out.reserve(bg.size() * 2 + fitted.size() + 8);
  std::size_t pos = 0;
  while (pos < fitted.size()) {
    const std::size_t reset = fitted.find("\x1b[0m", pos);
    if (reset == std::string_view::npos) {
      out.append(fitted.substr(pos));
      break;
    }
    out.append(fitted.substr(pos, reset - pos));
    out += "\x1b[0m";
    out += bg;
    pos = reset + 4;
  }
  out += "\x1b[0m";
  return out;
}

std::string WrapModalRow(std::string_view content, const Theme& theme,
                         int inner_w) {
  const std::string fitted =
      PadToWidth(TruncateToWidth(content, inner_w), inner_w);
  return theme.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
         theme.Fg(ThemeToken::kBorderAccent, " │");
}

std::string StyleModalSelectedRow(std::string_view content, const Theme& theme,
                                  int inner_w) {
  const std::string fitted =
      PadToWidth(TruncateToWidth(content, inner_w), inner_w);
  return theme.Fg(ThemeToken::kBorderAccent, "│ ") +
         ApplySelectedBg(fitted, theme) +
         theme.Fg(ThemeToken::kBorderAccent, " │");
}

std::string FormatOverlayKeyLabel(const KeybindingsManager* keybindings,
                                  std::string_view action_id,
                                  std::string_view fallback) {
  if (keybindings == nullptr) {
    return std::string{fallback};
  }
  const std::vector<std::string> keys = keybindings->KeysFor(action_id);
  for (const std::string& k : keys) {
    if (!k.empty()) {
      return k;
    }
  }
  return std::string{fallback};
}

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string_view TrimAsciiView(std::string_view text) {
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.front())) != 0) {
    text.remove_prefix(1);
  }
  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.back())) != 0) {
    text.remove_suffix(1);
  }
  return text;
}

std::size_t StepOverlayIndex(std::size_t current, std::size_t count,
                             int delta) {
  if (count == 0) {
    return 0;
  }
  if (delta < 0) {
    return (current + count - 1) % count;
  }
  return (current + 1) % count;
}

std::size_t PageOverlayIndex(std::size_t current, std::size_t count,
                             int direction, int step) {
  if (count == 0) {
    return 0;
  }
  const int safe_step = std::max(1, step);
  const int cur = static_cast<int>(std::min(current, count - 1));
  const int max_idx = static_cast<int>(count - 1);
  return static_cast<std::size_t>(
      std::clamp(cur + direction * safe_step, 0, max_idx));
}

bool HandleOverlayListNavKey(const InputEvent& event,
                             const KeybindingsManager& keybindings,
                             std::size_t& index, std::size_t count) {
  if (keybindings.Matches(event, "tui.select.up")) {
    index = StepOverlayIndex(index, count, -1);
    return true;
  }
  if (keybindings.Matches(event, "tui.select.down")) {
    index = StepOverlayIndex(index, count, 1);
    return true;
  }
  if (keybindings.Matches(event, "tui.select.page_up")) {
    index = PageOverlayIndex(index, count, -1, kDefaultOverlayPageStep);
    return true;
  }
  if (keybindings.Matches(event, "tui.select.page_down")) {
    index = PageOverlayIndex(index, count, 1, kDefaultOverlayPageStep);
    return true;
  }
  return false;
}

bool ApplyOverlayFilterKey(const InputEvent& event, std::string& filter) {
  if (event.key == Key::kBackspace) {
    if (filter.empty()) {
      return false;
    }
    filter.resize(PreviousCodepoint(filter, filter.size()));
    return true;
  }
  if (event.key == Key::kText && !event.ctrl && !event.alt &&
      !event.text.empty()) {
    filter += event.text;
    return true;
  }
  return false;
}

void AppendOverlayFilterRow(std::vector<std::string>& lines,
                            std::string_view query, const Theme& theme,
                            int inner_w, std::string_view placeholder) {
  std::string content;
  if (query.empty()) {
    content = theme.Fg(ThemeToken::kAccent, "search: ") +
              theme.Fg(ThemeToken::kMuted, placeholder);
  } else {
    content = theme.Fg(ThemeToken::kAccent, "search: ") +
              theme.Fg(ThemeToken::kText, query) +
              theme.Fg(ThemeToken::kAccent, "_");
  }
  lines.push_back(WrapModalRow(content, theme, inner_w));
}

void AppendOverlayScrollIndicator(std::vector<std::string>& lines,
                                  std::size_t selected, int start, int end,
                                  int count, const Theme& theme, int inner_w) {
  if (start > 0 || end < count) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "  (" + std::to_string(selected + 1) +
                                         "/" + std::to_string(count) + ")"),
        theme, inner_w));
  }
}

std::pair<int, int> ComputeOverlayWindow(int count, std::size_t selected,
                                         int visible_rows) {
  if (count <= visible_rows || visible_rows <= 0) {
    return {0, count};
  }
  const int start = std::clamp(static_cast<int>(selected) - visible_rows / 2, 0,
                               count - visible_rows);
  return {start, std::min(count, start + visible_rows)};
}

std::string MakeFullModelId(std::string_view provider, std::string_view id) {
  if (provider.empty()) {
    return std::string{id};
  }
  return std::string{provider} + "/" + std::string{id};
}

bool ModelsMatch(const pike::ai::ModelInfo& m, std::string_view provider,
                 std::string_view id) {
  if (m.id != id) {
    return false;
  }
  return provider.empty() || m.provider.empty() || m.provider == provider;
}

void SortModelsByPriority(std::vector<pike::ai::ModelInfo>& models,
                          std::string_view current_provider,
                          std::string_view current_id,
                          std::string_view default_provider,
                          std::string_view default_id) {
  std::stable_sort(
      models.begin(), models.end(),
      [&](const pike::ai::ModelInfo& a, const pike::ai::ModelInfo& b) {
        const bool a_cur = ModelsMatch(a, current_provider, current_id);
        const bool b_cur = ModelsMatch(b, current_provider, current_id);
        if (a_cur != b_cur) {
          return a_cur;
        }
        const bool a_def = ModelsMatch(a, default_provider, default_id);
        const bool b_def = ModelsMatch(b, default_provider, default_id);
        if (a_def != b_def) {
          return a_def;
        }
        return a.provider < b.provider;
      });
}

std::string_view ThinkingLevelDescription(
    pike::ai::ThinkingLevel level) noexcept {
  switch (level) {
    case pike::ai::ThinkingLevel::kOff:
      return "No reasoning";
    case pike::ai::ThinkingLevel::kMinimal:
      return "Very brief reasoning (~1k tokens)";
    case pike::ai::ThinkingLevel::kLow:
      return "Light reasoning (~2k tokens)";
    case pike::ai::ThinkingLevel::kMedium:
      return "Moderate reasoning (~8k tokens)";
    case pike::ai::ThinkingLevel::kHigh:
      return "Deep reasoning (~16k tokens)";
    case pike::ai::ThinkingLevel::kXHigh:
      return "Extra-high reasoning (~32k tokens)";
    case pike::ai::ThinkingLevel::kMax:
      return "Maximum reasoning";
  }
  return "";
}

namespace {

struct TrustOverlayMeta {
  std::string trust_path{};
  std::optional<std::string> parent_path{};
  std::optional<pike::config::ProjectTrustEntry> saved_entry{};
  std::string saved_decision_text{"none"};
};

TrustOverlayMeta ResolveTrustOverlayMeta(
    const pike::session::ReadModelBase& base) {
  TrustOverlayMeta meta;
  const std::vector<pike::config::ProjectTrustOption> trust_opts =
      pike::config::GetProjectTrustOptions(base.cwd,
                                           /*include_session_only=*/false);
  if (!trust_opts.empty() && trust_opts.front().saved_path.has_value()) {
    meta.trust_path = *trust_opts.front().saved_path;
  }
  meta.parent_path = pike::config::GetProjectTrustParentPath(base.cwd);
  std::optional<std::string> entry_error;
  if (!base.resources.config_dir.empty()) {
    const pike::config::ProjectTrustStore store{base.resources.config_dir};
    auto entry_res = store.GetEntry(base.cwd);
    if (!entry_res.has_value()) {
      entry_error = SanitizeUntrustedOneLine(entry_res.error().message);
    } else if (entry_res->has_value()) {
      meta.saved_entry = *entry_res;
    }
  }
  if (entry_error.has_value()) {
    meta.saved_decision_text = "unavailable (" + *entry_error + ")";
  } else if (meta.saved_entry.has_value()) {
    const std::string label =
        meta.saved_entry->decision ? "trusted" : "untrusted";
    const std::string safe_path =
        SanitizeUntrustedOneLine(meta.saved_entry->path);
    if (!meta.trust_path.empty() && meta.saved_entry->path != meta.trust_path) {
      meta.saved_decision_text = label + " (inherited from " + safe_path + ")";
    } else {
      meta.saved_decision_text = label + " (" + safe_path + ")";
    }
  }
  return meta;
}

bool IsSavedTrustOption(const SelectorItem& item,
                        const TrustOverlayMeta& meta) {
  if (!meta.saved_entry.has_value()) {
    return false;
  }
  if (item.value == "trust") {
    return meta.saved_entry->decision && !meta.trust_path.empty() &&
           meta.saved_entry->path == meta.trust_path;
  }
  if (item.value == "parent") {
    return meta.saved_entry->decision && meta.parent_path.has_value() &&
           meta.saved_entry->path == *meta.parent_path;
  }
  if (item.value == "untrust") {
    return !meta.saved_entry->decision && !meta.trust_path.empty() &&
           meta.saved_entry->path == meta.trust_path;
  }
  return false;
}

void AppendTrustOverlayBody(std::vector<std::string>& lines,
                            const pike::session::ReadModelBase& base,
                            const std::vector<SelectorItem>& items,
                            std::size_t& selector_index, const Theme& theme,
                            int inner_w, int max_h) {
  const TrustOverlayMeta meta = ResolveTrustOverlayMeta(base);
  const int avail_rows = std::max(1, max_h - 4);
  const bool include_spacers = avail_rows >= static_cast<int>(items.size()) + 7;

  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kMuted, SanitizeUntrustedOneLine(base.cwd)), theme,
      inner_w));
  if (include_spacers) {
    lines.push_back(WrapModalRow("", theme, inner_w));
  }
  lines.push_back(
      WrapModalRow(theme.Fg(ThemeToken::kMuted,
                            "Saved decision: " + meta.saved_decision_text),
                   theme, inner_w));
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kMuted,
               std::string{"Current session: "} +
                   (base.resources.project_trusted ? "trusted" : "untrusted")),
      theme, inner_w));
  if (include_spacers) {
    lines.push_back(WrapModalRow("", theme, inner_w));
  }
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kText, "Trust this project?"), theme, inner_w));

  const int raw_list_rows = std::max(1, avail_rows - (include_spacers ? 7 : 4));
  const int count = static_cast<int>(items.size());
  const int list_rows =
      count > raw_list_rows ? std::max(1, raw_list_rows - 1) : raw_list_rows;
  if (items.empty()) {
    lines.push_back(WrapModalRow(theme.Dim("(none)"), theme, inner_w));
  } else {
    selector_index =
        std::min(selector_index, static_cast<std::size_t>(count - 1));
    const int start =
        count > list_rows
            ? std::clamp(static_cast<int>(selector_index) - list_rows / 2, 0,
                         count - list_rows)
            : 0;
    for (int i = start; i < std::min(count, start + list_rows); ++i) {
      const SelectorItem& item = items[static_cast<std::size_t>(i)];
      const bool sel = static_cast<std::size_t>(i) == selector_index;
      const bool current = IsSavedTrustOption(item, meta);
      const std::string prefix =
          sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
      const std::string marker =
          current ? theme.Fg(ThemeToken::kAccent, "✓ ") : std::string{"  "};
      const std::string label =
          sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, item.label))
              : theme.Fg(ThemeToken::kText, item.label);
      const std::string content = prefix + marker + label;
      lines.push_back(sel ? StyleModalSelectedRow(content, theme, inner_w)
                          : WrapModalRow(content, theme, inner_w));
    }
    if (start > 0 || std::min(count, start + list_rows) < count) {
      lines.push_back(WrapModalRow(
          theme.Fg(ThemeToken::kMuted, "  (" +
                                           std::to_string(selector_index + 1) +
                                           "/" + std::to_string(count) + ")"),
          theme, inner_w));
    }
  }
  if (include_spacers) {
    lines.push_back(WrapModalRow("", theme, inner_w));
  }
}

std::string FormatTrustOverlayHint(const Theme& theme) {
  return theme.Fg(ThemeToken::kDim, "↑↓") +
         theme.Fg(ThemeToken::kMuted, " navigate  ") +
         theme.Fg(ThemeToken::kDim, "enter") +
         theme.Fg(ThemeToken::kMuted, " save  ") +
         theme.Fg(ThemeToken::kDim, "esc") +
         theme.Fg(ThemeToken::kMuted, " cancel");
}

}  // namespace

void OverlayController::Close() {
  kind_ = OverlayKind::kNone;
  ResetTreeState();
  ResetSelectorOverlayStates();
  selector_items_.clear();
  selector_index_ = 0;
  filter_.clear();
  label_target_id_.clear();
  ResetSessionState();
  completion_items_.clear();
  completion_index_ = 0;
  completion_request_ = CompletionRequest{};
}

void OverlayController::CloseCompletion() {
  if (kind_ == OverlayKind::kComplete) {
    Close();
  }
}

void OverlayController::OpenSelector(OverlayKind kind,
                                     std::vector<SelectorItem> items,
                                     std::size_t initial_index,
                                     bool session_all_dirs) {
  ResetSessionState();
  ResetSelectorOverlayStates();
  kind_ = kind;
  filter_.clear();
  session_.all_dirs = session_all_dirs;
  selector_items_ = std::move(items);
  selector_index_ = selector_items_.empty()
                        ? 0
                        : std::min(initial_index, selector_items_.size() - 1);
}

void OverlayController::UpdateSelectorItems(std::vector<SelectorItem> items) {
  selector_items_ = std::move(items);
  selector_index_ = selector_items_.empty()
                        ? 0
                        : std::min(selector_index_, selector_items_.size() - 1);
}

void OverlayController::OpenHotkeys(std::vector<std::string> lines) {
  ResetSessionState();
  kind_ = OverlayKind::kHotkeys;
  filter_.clear();
  hotkey_lines_ = std::move(lines);
  hotkey_scroll_ = 0;
}

void OverlayController::OpenCompletion(CompletionRequest request,
                                       std::vector<CompletionItem> items) {
  const bool same_request =
      kind_ == OverlayKind::kComplete &&
      request.kind == completion_request_.kind &&
      request.token == completion_request_.token &&
      request.replace_begin == completion_request_.replace_begin;
  completion_request_ = std::move(request);
  completion_items_ = std::move(items);
  if (!same_request || completion_index_ >= completion_items_.size()) {
    completion_index_ = 0;
  }
  kind_ = OverlayKind::kComplete;
}

std::pair<std::string, std::string> OverlayController::OverlayHeaderMeta(
    const pike::session::ReadModelBase& base) const {
  switch (kind_) {
    case OverlayKind::kModel:
      return {BuildModelTitle(), ""};
    case OverlayKind::kThinking:
      return {"Thinking Level (current: " + base.thinking_level + ")", ""};
    case OverlayKind::kScopedModels:
      return {"Scoped models", ""};
    case OverlayKind::kSettings:
      return {BuildSettingsTitle(), ""};
    case OverlayKind::kSession:
      return SessionHeaderMeta();
    case OverlayKind::kTree:
      return TreeOverlayHeaderMeta();
    case OverlayKind::kTreeLabelInput:
      return {"Edit bookmark label", "Enter save (empty clears), Esc cancel"};
    case OverlayKind::kFork:
      return {"Fork from message", "up/down, PageUp/PageDown, Enter, Esc"};
    case OverlayKind::kTrust:
      // BuildModalOverlay renders the styled footer hint via
      // FormatTrustOverlayHint(theme).
      return {"Project trust", ""};
    case OverlayKind::kMcp:
      return {"MCP servers",
              "Enter toggle, r reconnect, e exposure, / search, Esc"};
    case OverlayKind::kProvider:
      return {BuildProviderTitle(), ""};
    case OverlayKind::kHotkeys:
      return {"Hotkeys", "up/down scroll, Esc close"};
    case OverlayKind::kNone:
    case OverlayKind::kComplete:
      return {"", ""};
  }
  return {"", ""};
}

std::vector<std::size_t> OverlayController::FilteredSelectorIndices() const {
  std::vector<std::size_t> out;
  const std::string needle = ToLowerAscii(filter_);
  for (std::size_t i = 0; i < selector_items_.size(); ++i) {
    if (needle.empty() ||
        ToLowerAscii(selector_items_[i].label).find(needle) !=
            std::string::npos ||
        ToLowerAscii(selector_items_[i].value).find(needle) !=
            std::string::npos) {
      out.push_back(i);
    }
  }
  return out;
}

void OverlayController::AppendSelectorBody(std::vector<std::string>& lines,
                                           const Theme& theme, int inner_w,
                                           int max_h) {
  const std::vector<std::size_t> visible_indices = FilteredSelectorIndices();
  if (visible_indices.empty()) {
    lines.push_back(WrapModalRow(theme.Dim("(none)"), theme, inner_w));
    return;
  }
  const int count = static_cast<int>(visible_indices.size());
  const int raw_body_rows = std::max(1, max_h - (filter_.empty() ? 4 : 5));
  const bool needs_scroll = count > raw_body_rows;
  const int body_rows =
      needs_scroll ? std::max(1, raw_body_rows - 1) : raw_body_rows;
  selector_index_ =
      std::min(selector_index_, static_cast<std::size_t>(count - 1));
  const int start =
      count > body_rows
          ? std::clamp(static_cast<int>(selector_index_) - body_rows / 2, 0,
                       count - body_rows)
          : 0;
  const int end = std::min(count, start + body_rows);
  for (int i = start; i < end; ++i) {
    const bool sel = static_cast<std::size_t>(i) == selector_index_;
    const SelectorItem& item =
        selector_items_[visible_indices[static_cast<std::size_t>(i)]];
    const std::string prefix =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string label =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, item.label))
            : theme.Fg(ThemeToken::kText, item.label);
    std::string content = prefix + label;
    if (!item.detail.empty()) {
      content += "  " + theme.Fg(ThemeToken::kMuted, item.detail);
    }
    lines.push_back(sel ? StyleModalSelectedRow(content, theme, inner_w)
                        : WrapModalRow(content, theme, inner_w));
  }
  if (start > 0 || end < count) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "  (" +
                                         std::to_string(selector_index_ + 1) +
                                         "/" + std::to_string(count) + ")"),
        theme, inner_w));
  }
}

std::optional<OverlaySpec> OverlayController::BuildModalOverlay(
    const pike::session::ReadModelBase& base, const Theme& theme,
    int screen_width, int screen_height,
    const KeybindingsManager* keybindings) {
  if (!IsModalOpen()) {
    return std::nullopt;
  }
  const int box_w = std::clamp(screen_width - 4, 24, 92);
  const int inner_w = std::max(10, box_w - 4);
  const int max_h = std::clamp(screen_height - 4, 6, 24);
  const auto [title, hint] = OverlayHeaderMeta(base);

  auto border_line = [&](const char* left, const char* right) {
    std::string s = left;
    for (int i = 0; i < box_w - 2; ++i) s += "─";
    s += right;
    return theme.Fg(ThemeToken::kBorderAccent, s);
  };
  auto wrap_row = [&](std::string_view content) {
    return WrapModalRow(content, theme, inner_w);
  };

  std::vector<std::string> lines;
  lines.push_back(border_line("┌", "┐"));
  lines.push_back(wrap_row(theme.Bold(theme.Fg(ThemeToken::kAccent, title))));
  const bool self_managed_filter =
      kind_ == OverlayKind::kTree || kind_ == OverlayKind::kSession ||
      kind_ == OverlayKind::kSettings || kind_ == OverlayKind::kModel ||
      kind_ == OverlayKind::kScopedModels || kind_ == OverlayKind::kThinking ||
      kind_ == OverlayKind::kMcp || kind_ == OverlayKind::kProvider;
  if (!self_managed_filter &&
      (!filter_.empty() || kind_ == OverlayKind::kTreeLabelInput)) {
    const std::string prefix =
        kind_ == OverlayKind::kTreeLabelInput ? "label: " : "filter: ";
    lines.push_back(
        wrap_row(theme.Fg(ThemeToken::kWarning, prefix + filter_ + "_")));
  }

  std::string custom_footer;
  bool custom_footer_wrapped = false;
  if (kind_ == OverlayKind::kTreeLabelInput) {
    lines.push_back(wrap_row(theme.Dim("Target: " + label_target_id_)));
  } else if (kind_ == OverlayKind::kTree) {
    AppendTreeOverlayBody(lines, base, theme, inner_w, max_h);
  } else if (kind_ == OverlayKind::kSession) {
    AppendSessionOverlayBody(lines, base, theme, inner_w, max_h);
  } else if (kind_ == OverlayKind::kTrust) {
    AppendTrustOverlayBody(lines, base, selector_items_, selector_index_, theme,
                           inner_w, max_h);
  } else if (kind_ == OverlayKind::kSettings) {
    AppendSettingsOverlayBody(lines, theme, inner_w, max_h);
    custom_footer = BuildSettingsFooter(keybindings);
  } else if (kind_ == OverlayKind::kModel) {
    AppendModelOverlayBody(lines, theme, inner_w, max_h, keybindings);
    custom_footer = BuildModelFooter(keybindings);
  } else if (kind_ == OverlayKind::kScopedModels) {
    custom_footer = BuildScopedModelsFooter(keybindings, theme, inner_w);
    custom_footer_wrapped = true;
    const int footer_rows =
        static_cast<int>(WrapAnsiText(custom_footer, inner_w).size());
    AppendScopedModelsOverlayBody(lines, theme, inner_w,
                                  std::max(4, max_h - (footer_rows - 1)),
                                  keybindings);
  } else if (kind_ == OverlayKind::kThinking) {
    AppendThinkingOverlayBody(lines, theme, inner_w, max_h, keybindings);
    custom_footer = BuildThinkingFooter(keybindings);
  } else if (kind_ == OverlayKind::kMcp) {
    AppendMcpOverlayBody(lines, theme, inner_w, max_h);
  } else if (kind_ == OverlayKind::kProvider) {
    AppendProviderOverlayBody(lines, theme, inner_w, max_h);
    custom_footer = BuildProviderFooter(keybindings);
  } else if (kind_ == OverlayKind::kHotkeys) {
    const int body_rows = std::max(1, max_h - 4);
    const int total = static_cast<int>(hotkey_lines_.size());
    hotkey_scroll_ =
        std::clamp(hotkey_scroll_, 0, std::max(0, total - body_rows));
    for (int i = hotkey_scroll_;
         i < std::min(total, hotkey_scroll_ + body_rows); ++i) {
      lines.push_back(wrap_row(hotkey_lines_[static_cast<std::size_t>(i)]));
    }
  } else {
    AppendSelectorBody(lines, theme, inner_w, max_h);
  }

  if (kind_ == OverlayKind::kTrust) {
    lines.push_back(wrap_row(FormatTrustOverlayHint(theme)));
  } else if (custom_footer_wrapped) {
    for (const std::string& f : WrapAnsiText(custom_footer, inner_w)) {
      lines.push_back(wrap_row(f));
    }
  } else if (!custom_footer.empty()) {
    lines.push_back(wrap_row(theme.Dim(custom_footer)));
  } else {
    lines.push_back(wrap_row(theme.Dim(hint)));
  }
  lines.push_back(border_line("└", "┘"));

  return OverlaySpec{
      .lines = std::move(lines),
      .width = box_w,
      .max_height = max_h,
      .row = -1,
      .col = -1,
  };
}

void OverlayController::AppendCompletionDock(std::vector<std::string>& dock,
                                             const Theme& theme, int width,
                                             int rows,
                                             int visible_lines) const {
  if (kind_ != OverlayKind::kComplete || completion_items_.empty()) {
    return;
  }
  const std::string hdr =
      theme.Bold(completion_request_.kind ==
                         CompletionRequest::Kind::kSlashCommand
                     ? "commands"
                     : "paths") +
      theme.Dim("  (up/down, Enter, Esc)");
  dock.push_back(TruncateToWidth(hdr, width));
  const int max_fit = std::max(1, rows - 5 - visible_lines);
  const int list_rows =
      std::min(std::max(1, autocomplete_max_visible_), max_fit);
  const int count = static_cast<int>(completion_items_.size());
  const int start =
      count > list_rows
          ? std::clamp(static_cast<int>(completion_index_) - list_rows / 2, 0,
                       count - list_rows)
          : 0;
  for (int i = start; i < std::min(count, start + list_rows); ++i) {
    const bool sel = static_cast<std::size_t>(i) == completion_index_;
    const std::string& raw_label =
        completion_items_[static_cast<std::size_t>(i)].label;
    const std::string prefix =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string styled_label =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, raw_label))
            : theme.Fg(ThemeToken::kText, raw_label);
    const std::string fitted =
        PadToWidth(TruncateToWidth(prefix + styled_label, width), width);
    dock.push_back(sel ? ApplySelectedBg(fitted, theme) : fitted);
  }
}

void OverlayController::MoveCompletion(int delta, OverlayHost& host) {
  if (completion_items_.empty()) return;
  const std::size_t count = completion_items_.size();
  completion_index_ = delta < 0 ? (completion_index_ + count - 1) % count
                                : (completion_index_ + 1) % count;
  host.OnRequestRender();
}

void OverlayController::PageCompletion(int direction, OverlayHost& host) {
  if (completion_items_.empty()) return;
  const int count = static_cast<int>(completion_items_.size());
  const int step = std::max(1, autocomplete_max_visible_);
  const int current = static_cast<int>(completion_index_);
  const int next = std::clamp(current + direction * step, 0, count - 1);
  if (next != current) {
    completion_index_ = static_cast<std::size_t>(next);
    host.OnRequestRender();
  }
}

bool OverlayController::HandleCompletionKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.up")) {
    MoveCompletion(-1, host);
    return true;
  }
  if (keybindings.Matches(event, "tui.select.down")) {
    MoveCompletion(1, host);
    return true;
  }
  if (keybindings.Matches(event, "tui.select.page_up")) {
    PageCompletion(-1, host);
    return true;
  }
  if (keybindings.Matches(event, "tui.select.page_down")) {
    PageCompletion(1, host);
    return true;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    if (!completion_items_.empty()) {
      const CompletionRequest req = completion_request_;
      const CompletionItem item = completion_items_[completion_index_];
      Close();
      // Enter on the command-name menu accepts and submits, so the completed
      // command runs immediately. Path menus only insert.
      host.OnAcceptCompletion(
          req, item, req.kind == CompletionRequest::Kind::kSlashCommand);
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.cancel")) {
    CloseCompletion();
    host.OnRequestRender();
    return true;
  }
  if (keybindings.Matches(event, "tui.input.tab")) {
    // Tab on an open menu accepts the highlighted candidate without submitting;
    // with no candidates it refreshes the menu.
    if (!completion_items_.empty()) {
      const CompletionRequest req = completion_request_;
      const CompletionItem item = completion_items_[completion_index_];
      Close();
      host.OnAcceptCompletion(req, item, /*submit=*/false);
    } else {
      host.OnRefreshCompletion(/*allow_exact=*/true);
      host.OnRequestRender();
    }
    return true;
  }
  return false;
}

void OverlayController::HandleHotkeysKey(const InputEvent& event,
                                         const KeybindingsManager& keybindings,
                                         OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    Close();
  } else if (keybindings.Matches(event, "tui.select.up")) {
    hotkey_scroll_ = std::max(0, hotkey_scroll_ - 1);
  } else if (keybindings.Matches(event, "tui.select.down")) {
    ++hotkey_scroll_;
  } else if (keybindings.Matches(event, "tui.select.page_up")) {
    hotkey_scroll_ = std::max(0, hotkey_scroll_ - 10);
  } else if (keybindings.Matches(event, "tui.select.page_down")) {
    hotkey_scroll_ += 10;
  } else {
    return;
  }
  host.OnRequestRender();
}

void OverlayController::HandleTreeLabelKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    OverlayHost& host) {
  if (keybindings.Matches(event, "tui.select.cancel")) {
    kind_ = OverlayKind::kTree;
    filter_.clear();
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    const std::optional<std::string> lbl =
        filter_.empty() ? std::nullopt : std::optional<std::string>{filter_};
    const std::string target_id = label_target_id_;
    host.OnSetEntryLabel(target_id, lbl);
    return;
  }
  if (event.key == Key::kBackspace && !filter_.empty()) {
    filter_.resize(PreviousCodepoint(filter_, filter_.size()));
    host.OnRequestRender();
  } else if (event.key == Key::kText) {
    filter_ += event.text;
    host.OnRequestRender();
  }
}

void OverlayController::ConfirmSelection(const SelectorItem& selected,
                                         OverlayHost& host) {
  switch (kind_) {
    case OverlayKind::kFork:
      Close();
      host.OnForkSession(selected.value);
      return;
    case OverlayKind::kTrust:
      Close();
      host.OnSetProjectTrust(selected.value);
      return;
    case OverlayKind::kModel:
    case OverlayKind::kThinking:
    case OverlayKind::kSettings:
    case OverlayKind::kMcp:
    case OverlayKind::kProvider:
    case OverlayKind::kSession:
    case OverlayKind::kNone:
    case OverlayKind::kTree:
    case OverlayKind::kScopedModels:
    case OverlayKind::kTreeLabelInput:
    case OverlayKind::kHotkeys:
    case OverlayKind::kComplete:
      return;
  }
}

bool OverlayController::HandleKey(const InputEvent& event,
                                  const KeybindingsManager& keybindings,
                                  const pike::session::ReadModelBase& base,
                                  OverlayHost& host) {
  if (kind_ == OverlayKind::kNone) {
    return false;
  }
  if (kind_ == OverlayKind::kComplete) {
    return HandleCompletionKey(event, keybindings, host);
  }
  if (kind_ == OverlayKind::kHotkeys) {
    HandleHotkeysKey(event, keybindings, host);
    return true;
  }
  if (kind_ == OverlayKind::kTreeLabelInput) {
    HandleTreeLabelKey(event, keybindings, host);
    return true;
  }
  if (kind_ == OverlayKind::kTree) {
    HandleTreeKey(event, keybindings, base, host);
    return true;
  }
  if (kind_ == OverlayKind::kSession) {
    HandleSessionOverlayKey(event, keybindings, base, host);
    return true;
  }
  if (kind_ == OverlayKind::kSettings) {
    HandleSettingsKey(event, keybindings, host);
    return true;
  }
  if (kind_ == OverlayKind::kModel) {
    HandleModelKey(event, keybindings, host);
    return true;
  }
  if (kind_ == OverlayKind::kScopedModels) {
    HandleScopedModelsOverlayKey(event, keybindings, host);
    return true;
  }
  if (kind_ == OverlayKind::kThinking) {
    HandleThinkingKey(event, keybindings, host);
    return true;
  }
  if (kind_ == OverlayKind::kMcp) {
    HandleMcpOverlayKey(event, keybindings, base, host);
    return true;
  }
  if (kind_ == OverlayKind::kProvider) {
    HandleProviderOverlayKey(event, keybindings, host);
    return true;
  }

  if (keybindings.Matches(event, "tui.select.cancel")) {
    Close();
    host.OnRequestRender();
    return true;
  }

  const std::vector<std::size_t> visible = FilteredSelectorIndices();
  if (keybindings.Matches(event, "tui.select.up")) {
    if (!visible.empty()) {
      selector_index_ = (selector_index_ + visible.size() - 1) % visible.size();
      host.OnRequestRender();
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.down")) {
    if (!visible.empty()) {
      selector_index_ = (selector_index_ + 1) % visible.size();
      host.OnRequestRender();
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.page_up")) {
    if (!visible.empty()) {
      constexpr std::size_t kPageStep = 10;
      const std::size_t next =
          selector_index_ > kPageStep ? selector_index_ - kPageStep : 0;
      if (next != selector_index_) {
        selector_index_ = next;
        host.OnRequestRender();
      }
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.page_down")) {
    if (!visible.empty()) {
      constexpr std::size_t kPageStep = 10;
      const std::size_t next =
          std::min(visible.size() - 1, selector_index_ + kPageStep);
      if (next != selector_index_) {
        selector_index_ = next;
        host.OnRequestRender();
      }
    }
    return true;
  }

  if (kind_ == OverlayKind::kTrust && event.key == Key::kText && !event.ctrl &&
      !event.alt && !visible.empty()) {
    if (event.text == "k") {
      selector_index_ = (selector_index_ + visible.size() - 1) % visible.size();
      host.OnRequestRender();
      return true;
    }
    if (event.text == "j") {
      selector_index_ = (selector_index_ + 1) % visible.size();
      host.OnRequestRender();
      return true;
    }
  }

  if (keybindings.Matches(event, "tui.select.confirm")) {
    if (visible.empty()) {
      Close();
      host.OnRequestRender();
    } else {
      const SelectorItem selected = selector_items_[visible[selector_index_]];
      ConfirmSelection(selected, host);
    }
  }
  return true;
}

}  // namespace pike::tui::detail
