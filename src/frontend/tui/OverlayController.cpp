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
namespace {

std::string ToLowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out;
}

std::string WrapModalRow(std::string_view content, const Theme& theme,
                         int inner_w) {
  const std::string fitted =
      PadToWidth(TruncateToWidth(content, inner_w), inner_w);
  return theme.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
         theme.Fg(ThemeToken::kBorderAccent, " │");
}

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
  if (!base.resources.agent_dir.empty()) {
    const pike::config::ProjectTrustStore store{base.resources.agent_dir};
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

  const int list_rows = std::max(1, avail_rows - (include_spacers ? 7 : 4));
  if (items.empty()) {
    lines.push_back(WrapModalRow(theme.Dim("(none)"), theme, inner_w));
  } else {
    const int count = static_cast<int>(items.size());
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
      const std::string label = sel ? theme.Fg(ThemeToken::kAccent, item.label)
                                    : theme.Fg(ThemeToken::kText, item.label);
      lines.push_back(WrapModalRow(prefix + marker + label, theme, inner_w));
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
  selector_items_.clear();
  selector_index_ = 0;
  filter_.clear();
  pending_delete_session_.clear();
  label_target_id_.clear();
  session_all_dirs_ = false;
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
  kind_ = kind;
  filter_.clear();
  pending_delete_session_.clear();
  session_all_dirs_ = session_all_dirs;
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
      return {"Select model", "type to filter, up/down, Enter, Esc"};
    case OverlayKind::kThinking:
      return {"Thinking level (current: " + base.thinking_level + ")",
              "up/down, Enter, Esc"};
    case OverlayKind::kScopedModels:
      return {"Scoped models",
              "Enter/Space toggle, Ctrl+A all, Ctrl+X clear, Ctrl+S save, Esc"};
    case OverlayKind::kSettings:
      return {"Settings", "up/down, Enter change, Esc close"};
    case OverlayKind::kSession:
      return {session_all_dirs_ ? "Select session (all directories)"
                                : "Select session",
              "Tab scope, Ctrl+D delete, type filter, Enter, Esc"};
    case OverlayKind::kTree:
      return {"Session tree", "up/down, Enter switch, Shift+L label, Esc"};
    case OverlayKind::kTreeLabelInput:
      return {"Edit bookmark label", "Enter save (empty clears), Esc cancel"};
    case OverlayKind::kFork:
      return {"Fork from message", "up/down, Enter, Esc"};
    case OverlayKind::kTrust:
      // BuildModalOverlay renders the styled footer hint via
      // FormatTrustOverlayHint(theme).
      return {"Project trust", ""};
    case OverlayKind::kMcp:
      return {"MCP servers", "Enter toggle, r reconnect, e exposure, Esc"};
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
  const int body_rows = std::max(1, max_h - (filter_.empty() ? 4 : 5));
  if (visible_indices.empty()) {
    const std::string fitted =
        PadToWidth(TruncateToWidth(theme.Dim("(none)"), inner_w), inner_w);
    lines.push_back(theme.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
                    theme.Fg(ThemeToken::kBorderAccent, " │"));
    return;
  }
  const int count = static_cast<int>(visible_indices.size());
  selector_index_ =
      std::min(selector_index_, static_cast<std::size_t>(count - 1));
  const int start =
      count > body_rows
          ? std::clamp(static_cast<int>(selector_index_) - body_rows / 2, 0,
                       count - body_rows)
          : 0;
  for (int i = start; i < std::min(count, start + body_rows); ++i) {
    const bool sel = static_cast<std::size_t>(i) == selector_index_;
    const SelectorItem& item =
        selector_items_[visible_indices[static_cast<std::size_t>(i)]];
    std::string row_text = std::string{sel ? "> " : "  "};
    if (kind_ == OverlayKind::kScopedModels) {
      row_text += item.checked ? "[x] " : "[ ] ";
    }
    row_text += item.label;
    if (!item.detail.empty()) {
      row_text += "  " + item.detail;
    }
    const std::string fitted =
        PadToWidth(TruncateToWidth(row_text, inner_w), inner_w);
    lines.push_back(
        theme.Fg(ThemeToken::kBorderAccent, "│ ") +
        (sel ? theme.Bg(ThemeToken::kSelectedBg, theme.Inverse(fitted))
             : fitted) +
        theme.Fg(ThemeToken::kBorderAccent, " │"));
  }
}

std::optional<OverlaySpec> OverlayController::BuildModalOverlay(
    const pike::session::ReadModelBase& base, const Theme& theme,
    int screen_width, int screen_height) {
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
  if (!filter_.empty() || kind_ == OverlayKind::kTreeLabelInput) {
    const std::string prefix =
        kind_ == OverlayKind::kTreeLabelInput ? "label: " : "filter: ";
    lines.push_back(
        wrap_row(theme.Fg(ThemeToken::kWarning, prefix + filter_ + "_")));
  }

  if (kind_ == OverlayKind::kTreeLabelInput) {
    lines.push_back(wrap_row(theme.Dim("Target: " + label_target_id_)));
  } else if (kind_ == OverlayKind::kTrust) {
    AppendTrustOverlayBody(lines, base, selector_items_, selector_index_, theme,
                           inner_w, max_h);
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

  lines.push_back(wrap_row(kind_ == OverlayKind::kTrust
                               ? FormatTrustOverlayHint(theme)
                               : theme.Dim(hint)));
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
    const std::string text_line = TruncateToWidth(
        std::string{sel ? "> " : "  "} +
            completion_items_[static_cast<std::size_t>(i)].label,
        width);
    dock.push_back(
        sel ? theme.Bg(ThemeToken::kSelectedBg, theme.Inverse(text_line))
            : text_line);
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
  if (keybindings.Matches(event, "tui.select.pageUp")) {
    PageCompletion(-1, host);
    return true;
  }
  if (keybindings.Matches(event, "tui.select.pageDown")) {
    PageCompletion(1, host);
    return true;
  }
  if (keybindings.Matches(event, "tui.select.confirm")) {
    if (!completion_items_.empty()) {
      const CompletionRequest req = completion_request_;
      const CompletionItem item = completion_items_[completion_index_];
      Close();
      host.OnAcceptCompletion(req, item);
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.cancel")) {
    CloseCompletion();
    host.OnRequestRender();
    return true;
  }
  if (keybindings.Matches(event, "tui.input.tab")) {
    host.OnRefreshCompletion(/*allow_exact=*/true);
    host.OnRequestRender();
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
  } else if (keybindings.Matches(event, "tui.select.pageUp")) {
    hotkey_scroll_ = std::max(0, hotkey_scroll_ - 10);
  } else if (keybindings.Matches(event, "tui.select.pageDown")) {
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

bool OverlayController::HandleSessionKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    const pike::session::ReadModelBase& base,
    const std::vector<std::size_t>& visible, OverlayHost& host) {
  if (keybindings.Matches(event, "tui.input.tab")) {
    host.OnToggleSessionScope(!session_all_dirs_);
    return true;
  }
  if (!keybindings.Matches(event, "app.session.delete") &&
      event.key != Key::kCtrlD) {
    return false;
  }
  if (visible.empty()) {
    return true;
  }
  const SelectorItem& item = selector_items_[visible[selector_index_]];
  if (item.value == "@new" || !item.value.ends_with(".jsonl")) {
    return true;
  }
  if (!base.session_file.empty() && item.value == base.session_file) {
    host.OnStatusMessage("cannot delete active session");
    host.OnRequestRender();
  } else if (pending_delete_session_ == item.value) {
    const std::string path = item.value;
    const bool all_dirs = session_all_dirs_;
    pending_delete_session_.clear();
    host.OnDeleteSession(path, all_dirs);
  } else {
    pending_delete_session_ = item.value;
    host.OnStatusMessage("press Ctrl+D again to delete session");
    host.OnRequestRender();
  }
  return true;
}

bool OverlayController::HandleScopedModelsKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    const std::vector<std::size_t>& visible, OverlayHost& host) {
  if (keybindings.Matches(event, "app.models.enableAll")) {
    for (auto& item : selector_items_) item.checked = true;
    host.OnApplyScopedModels(selector_items_, /*persist=*/false);
    host.OnRequestRender();
    return true;
  }
  if (keybindings.Matches(event, "app.models.clearAll")) {
    for (auto& item : selector_items_) item.checked = false;
    host.OnApplyScopedModels(selector_items_, /*persist=*/false);
    host.OnRequestRender();
    return true;
  }
  if (keybindings.Matches(event, "app.models.save")) {
    const auto items_copy = selector_items_;
    Close();
    host.OnApplyScopedModels(items_copy, /*persist=*/true);
    host.OnRequestRender();
    return true;
  }
  if (keybindings.Matches(event, "tui.select.confirm") ||
      (event.key == Key::kText && event.text == " ")) {
    if (!visible.empty()) {
      auto& item = selector_items_[visible[selector_index_]];
      item.checked = !item.checked;
      host.OnApplyScopedModels(selector_items_, /*persist=*/false);
      host.OnRequestRender();
    }
    return true;
  }
  return false;
}

bool OverlayController::HandleMcpKey(const InputEvent& event,
                                     const pike::session::ReadModelBase& base,
                                     const std::vector<std::size_t>& visible,
                                     OverlayHost& host) {
  if (visible.empty() || event.key != Key::kText) {
    return false;
  }
  const SelectorItem& item = selector_items_[visible[selector_index_]];
  if (event.text == "r") {
    host.OnMcpSubcommand("reconnect " + item.value);
    return true;
  }
  if (event.text == "e") {
    std::string cur_exp = "codemode";
    for (const auto& s : base.mcp_servers) {
      if (s.name == item.value) cur_exp = s.exposure;
    }
    std::string next_exp = "codemode";
    if (cur_exp == "codemode")
      next_exp = "deferred";
    else if (cur_exp == "deferred")
      next_exp = "direct";
    else if (cur_exp == "direct")
      next_exp = "hidden";
    host.OnMcpSubcommand("exposure " + item.value + " " + next_exp);
    return true;
  }
  return false;
}

void OverlayController::ConfirmSelection(const SelectorItem& selected,
                                         OverlayHost& host) {
  switch (kind_) {
    case OverlayKind::kModel:
      Close();
      host.OnSelectModel(selected.value);
      return;
    case OverlayKind::kThinking:
      Close();
      if (auto lvl = pike::ai::ParseThinkingLevel(selected.value)) {
        host.OnSelectThinking(*lvl);
      } else {
        host.OnRequestRender();
      }
      return;
    case OverlayKind::kSettings:
      host.OnCycleSetting(selected.value);
      return;
    case OverlayKind::kTree:
      Close();
      host.OnSwitchBranch(selected.value);
      return;
    case OverlayKind::kFork:
      Close();
      host.OnForkSession(selected.value);
      return;
    case OverlayKind::kTrust:
      Close();
      host.OnSetProjectTrust(selected.value);
      return;
    case OverlayKind::kMcp:
      host.OnMcpSubcommand((selected.checked ? "disable " : "enable ") +
                           selected.value);
      return;
    case OverlayKind::kSession:
      Close();
      host.OnSessionSelected(selected.value);
      return;
    case OverlayKind::kNone:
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
  if (keybindings.Matches(event, "tui.select.cancel")) {
    Close();
    host.OnRequestRender();
    return true;
  }

  const std::vector<std::size_t> visible = FilteredSelectorIndices();
  if (keybindings.Matches(event, "tui.select.up")) {
    if (!visible.empty()) {
      selector_index_ = (selector_index_ + visible.size() - 1) % visible.size();
      pending_delete_session_.clear();
      host.OnRequestRender();
    }
    return true;
  }
  if (keybindings.Matches(event, "tui.select.down")) {
    if (!visible.empty()) {
      selector_index_ = (selector_index_ + 1) % visible.size();
      pending_delete_session_.clear();
      host.OnRequestRender();
    }
    return true;
  }

  if (kind_ == OverlayKind::kSession &&
      HandleSessionKey(event, keybindings, base, visible, host)) {
    return true;
  }
  if (kind_ == OverlayKind::kScopedModels &&
      HandleScopedModelsKey(event, keybindings, visible, host)) {
    return true;
  }
  if (kind_ == OverlayKind::kTree &&
      keybindings.Matches(event, "app.tree.editLabel")) {
    if (!visible.empty() &&
        !selector_items_[visible[selector_index_]].value.empty()) {
      label_target_id_ = selector_items_[visible[selector_index_]].value;
      filter_.clear();
      kind_ = OverlayKind::kTreeLabelInput;
      host.OnRequestRender();
    }
    return true;
  }
  if (kind_ == OverlayKind::kMcp && HandleMcpKey(event, base, visible, host)) {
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

  if (kind_ == OverlayKind::kModel || kind_ == OverlayKind::kSession) {
    if (event.key == Key::kBackspace && !filter_.empty()) {
      filter_.resize(PreviousCodepoint(filter_, filter_.size()));
      selector_index_ = 0;
      host.OnRequestRender();
      return true;
    }
    if (event.key == Key::kText && !event.alt && !event.ctrl) {
      filter_ += event.text;
      selector_index_ = 0;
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
