#include "TuiAppInternal.hpp"

#include "TextLayout.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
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

}  // namespace

// ---- Modal Overlay Rendering ----------------------------------------------

std::pair<std::string, std::string> TuiApp::OverlayHeaderMeta() const {
  switch (overlay_) {
    case Overlay::kModel:
      return {"Select model", "type to filter, up/down, Enter, Esc"};
    case Overlay::kThinking:
      return {"Thinking level (current: " + base_.thinking_level + ")",
              "up/down, Enter, Esc"};
    case Overlay::kScopedModels:
      return {"Scoped models",
              "Enter/Space toggle, Ctrl+A all, Ctrl+X clear, Ctrl+S save, Esc"};
    case Overlay::kSettings:
      return {"Settings", "up/down, Enter change, Esc close"};
    case Overlay::kSession:
      return {session_all_dirs_ ? "Select session (all directories)"
                                : "Select session",
              "Tab scope, Ctrl+D delete, type filter, Enter, Esc"};
    case Overlay::kTree:
      return {"Session tree", "up/down, Enter switch, Shift+L label, Esc"};
    case Overlay::kTreeLabelInput:
      return {"Edit bookmark label", "Enter save (empty clears), Esc cancel"};
    case Overlay::kFork:
      return {"Fork from message", "up/down, Enter, Esc"};
    case Overlay::kTrust:
      return {"Project trust (" +
                  std::string{base_.resources.project_trusted ? "trusted"
                                                              : "untrusted"} +
                  ")",
              "up/down, Enter, Esc"};
    case Overlay::kMcp:
      return {"MCP servers", "Enter toggle, r reconnect, e exposure, Esc"};
    case Overlay::kHotkeys:
      return {"Hotkeys", "up/down scroll, Esc close"};
    case Overlay::kNone:
    case Overlay::kComplete:
      return {"", ""};
  }
  return {"", ""};
}

void TuiApp::AppendSelectorBody(std::vector<std::string>& lines, int inner_w,
                                int max_h) {
  const std::vector<std::size_t> visible_indices = FilteredSelectorIndices();
  const int body_rows = std::max(1, max_h - (overlay_filter_.empty() ? 4 : 5));
  if (visible_indices.empty()) {
    const std::string fitted =
        PadToWidth(TruncateToWidth(theme_.Dim("(none)"), inner_w), inner_w);
    lines.push_back(theme_.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
                    theme_.Fg(ThemeToken::kBorderAccent, " │"));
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
    if (overlay_ == Overlay::kScopedModels) {
      row_text += item.checked ? "[x] " : "[ ] ";
    }
    row_text += item.label;
    if (!item.detail.empty()) {
      row_text += "  " + item.detail;
    }
    const std::string fitted =
        PadToWidth(TruncateToWidth(row_text, inner_w), inner_w);
    lines.push_back(
        theme_.Fg(ThemeToken::kBorderAccent, "│ ") +
        (sel ? theme_.Bg(ThemeToken::kSelectedBg, theme_.Inverse(fitted))
             : fitted) +
        theme_.Fg(ThemeToken::kBorderAccent, " │"));
  }
}

OverlaySpec TuiApp::BuildModalOverlay(int screen_width, int screen_height) {
  const int box_w = std::clamp(screen_width - 4, 24, 92);
  const int inner_w = std::max(10, box_w - 4);
  const int max_h = std::clamp(screen_height - 4, 6, 24);
  const auto [title, hint] = OverlayHeaderMeta();

  auto border_line = [&](const char* left, const char* right) {
    std::string s = left;
    for (int i = 0; i < box_w - 2; ++i) s += "─";
    s += right;
    return theme_.Fg(ThemeToken::kBorderAccent, s);
  };
  auto wrap_row = [&](std::string_view content) {
    const std::string fitted =
        PadToWidth(TruncateToWidth(content, inner_w), inner_w);
    return theme_.Fg(ThemeToken::kBorderAccent, "│ ") + fitted +
           theme_.Fg(ThemeToken::kBorderAccent, " │");
  };

  std::vector<std::string> lines;
  lines.push_back(border_line("┌", "┐"));
  lines.push_back(wrap_row(theme_.Bold(theme_.Fg(ThemeToken::kAccent, title))));
  if (!overlay_filter_.empty() || overlay_ == Overlay::kTreeLabelInput) {
    const std::string prefix =
        overlay_ == Overlay::kTreeLabelInput ? "label: " : "filter: ";
    lines.push_back(wrap_row(
        theme_.Fg(ThemeToken::kWarning, prefix + overlay_filter_ + "_")));
  }

  if (overlay_ == Overlay::kTreeLabelInput) {
    lines.push_back(wrap_row(theme_.Dim("Target: " + label_target_id_)));
  } else if (overlay_ == Overlay::kHotkeys) {
    const int body_rows = std::max(1, max_h - 4);
    const int total = static_cast<int>(hotkey_lines_.size());
    hotkey_scroll_ =
        std::clamp(hotkey_scroll_, 0, std::max(0, total - body_rows));
    for (int i = hotkey_scroll_;
         i < std::min(total, hotkey_scroll_ + body_rows); ++i) {
      lines.push_back(wrap_row(hotkey_lines_[static_cast<std::size_t>(i)]));
    }
  } else {
    AppendSelectorBody(lines, inner_w, max_h);
  }

  lines.push_back(wrap_row(theme_.Dim(hint)));
  lines.push_back(border_line("└", "┘"));

  return OverlaySpec{
      .lines = std::move(lines),
      .width = box_w,
      .max_height = max_h,
      .row = -1,
      .col = -1,
  };
}

std::vector<std::size_t> TuiApp::FilteredSelectorIndices() const {
  std::vector<std::size_t> out;
  const std::string needle = ToLowerAscii(overlay_filter_);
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

// ---- Overlay Openers & Settings / MCP State -------------------------------

void TuiApp::OpenModelSelector() {
  overlay_ = Overlay::kModel;
  overlay_filter_.clear();
  selector_items_.clear();
  selector_index_ = 0;

  std::set<std::string> scoped_ids;
  for (const auto& sm : runtime_.ScopedModels()) {
    scoped_ids.insert(sm.model.id);
  }

  if (!runtime_.AvailableModels().empty()) {
    for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
      std::string detail;
      if (!m.provider.empty()) detail += m.provider;
      if (m.context_window > 0) {
        if (!detail.empty()) detail += " ";
        detail += FormatCompactCount(m.context_window);
      }
      if (m.SupportsReasoning()) {
        if (!detail.empty()) detail += " ";
        detail += "[thinking]";
      }
      if (scoped_ids.contains(m.id)) {
        if (!detail.empty()) detail += " ";
        detail += "*";
      }
      selector_items_.push_back(SelectorItem{
          .label = m.id, .value = m.id, .detail = std::move(detail)});
    }
  } else {
    for (const std::string& id : runtime_.ModelIds()) {
      if (!id.empty()) {
        selector_items_.push_back(SelectorItem{.label = id, .value = id});
      }
    }
  }
  if (selector_items_.empty()) {
    selector_items_.push_back(
        SelectorItem{.label = "mock (built-in)", .value = "mock"});
  }
  const std::string_view active = runtime_.ActiveModel();
  for (std::size_t i = 0; i < selector_items_.size(); ++i) {
    if (selector_items_[i].value == active) {
      selector_index_ = i;
      break;
    }
  }
  Render();
}

void TuiApp::OpenThinkingSelector() {
  overlay_ = Overlay::kThinking;
  overlay_filter_.clear();
  selector_items_.clear();
  selector_index_ = 0;
  const auto levels = AvailableThinkingLevels();
  for (const pike::ai::ThinkingLevel lvl : levels) {
    const std::string name{pike::ai::ThinkingLevelName(lvl)};
    selector_items_.push_back(SelectorItem{.label = name, .value = name});
    if (name == base_.thinking_level) {
      selector_index_ = selector_items_.size() - 1;
    }
  }
  Render();
}

void TuiApp::OpenScopedModelsOverlay() {
  overlay_ = Overlay::kScopedModels;
  overlay_filter_.clear();
  selector_items_.clear();
  selector_index_ = 0;

  std::set<std::string> enabled;
  for (const auto& sm : runtime_.ScopedModels()) {
    enabled.insert(sm.model.id);
  }
  if (!runtime_.AvailableModels().empty()) {
    for (const pike::ai::ModelInfo& m : runtime_.AvailableModels()) {
      selector_items_.push_back(SelectorItem{
          .label = m.id,
          .value = m.id,
          .detail = m.provider,
          .checked = enabled.contains(m.id),
      });
    }
  } else {
    for (const std::string& id : runtime_.ModelIds()) {
      selector_items_.push_back(SelectorItem{
          .label = id,
          .value = id,
          .checked = enabled.contains(id),
      });
    }
  }
  Render();
}

void TuiApp::ApplyScopedModels(bool persist) {
  std::vector<pike::ai::ScopedModel> scoped;
  std::vector<std::string> patterns;
  for (const SelectorItem& item : selector_items_) {
    if (!item.checked) continue;
    patterns.push_back(item.value);
    pike::ai::ModelInfo info{.id = item.value};
    for (const auto& m : runtime_.AvailableModels()) {
      if (m.id == item.value) {
        info = m;
        break;
      }
    }
    scoped.push_back(pike::ai::ScopedModel{.model = std::move(info)});
  }
  runtime_.SetScopedModels(std::move(scoped));
  if (persist && !base_.resources.agent_dir.empty()) {
    pike::config::UserSettingsPatch patch;
    patch.enabled_models = patterns;
    auto saved =
        pike::config::UpdateUserSettings(base_.resources.agent_dir, patch);
    if (!saved.has_value()) {
      status_message_ = ResultMessage(saved.error());
    } else {
      auto reloaded = runtime_.Session().Submit(
          pike::session::SessionCommand{pike::session::ReloadResources{}});
      status_message_ =
          reloaded.has_value()
              ? "saved " + std::to_string(patterns.size()) + " scoped model(s)"
              : ResultMessage(reloaded.error());
    }
  } else {
    status_message_ =
        std::to_string(patterns.size()) + " scoped model(s) active";
  }
}

void TuiApp::OpenSettingsOverlay() {
  overlay_ = Overlay::kSettings;
  overlay_filter_.clear();
  PopulateSettingsItems();
  selector_index_ =
      std::min(selector_index_,
               selector_items_.empty() ? 0 : selector_items_.size() - 1);
  Render();
}

void TuiApp::PopulateSettingsItems() {
  selector_items_.clear();
  const pike::config::Settings& s = base_.resources.settings;
  auto add = [&](std::string key, std::string label, std::string value) {
    selector_items_.push_back(SelectorItem{
        .label = std::move(label),
        .value = std::move(key),
        .detail = "[" + value + "]",
    });
  };
  add("theme", "Theme", active_theme_selector_);
  add("thinking", "Thinking level", base_.thinking_level);
  add("tuiMode", "TUI mode",
      renderer_.mode() == TuiMode::kFullscreen ? "fullscreen" : "regular");
  add("fullscreenExitOutput", "Fullscreen exit output",
      s.fullscreen_exit_output);
  add("fullscreenScrollbar", "Fullscreen scrollbar", s.fullscreen_scrollbar);
  add("fullscreenCopyOnSelect", "Copy on select",
      renderer_.copy_on_select() ? "true" : "false");
  add("hideThinkingBlock", "Hide thinking blocks",
      hide_thinking_ ? "true" : "false");
  add("steeringMode", "Steering queue mode", base_.steering_mode);
  add("followUpMode", "Follow-up queue mode", base_.follow_up_mode);
  add("autoCompaction", "Auto compaction",
      base_.auto_compaction_enabled ? "true" : "false");
  add("autoRetry", "Auto retry", base_.auto_retry_enabled ? "true" : "false");
  add("showImages", "Inline images", s.terminal.show_images ? "true" : "false");
  add("showHardwareCursor", "Hardware cursor",
      caps_.hardware_cursor ? "true" : "false");
  add("clearOnShrink", "Clear on shrink",
      caps_.clear_on_shrink ? "true" : "false");
}

bool TuiApp::CycleDisplaySetting(const std::string& key,
                                 pike::config::UserSettingsPatch& patch,
                                 std::string& next_status) {
  const pike::config::Settings& s = base_.resources.settings;
  if (key == "theme") {
    std::vector<std::string> names{"system", "dark", "light"};
    for (const auto& t : base_.resources.themes) {
      if (std::find(names.begin(), names.end(), t.name) == names.end()) {
        names.push_back(t.name);
      }
    }
    std::size_t idx = 0;
    for (std::size_t i = 0; i < names.size(); ++i) {
      if (names[i] == active_theme_selector_) {
        idx = i;
        break;
      }
    }
    active_theme_selector_ = names[(idx + 1) % names.size()];
    patch.theme = active_theme_selector_;
    theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                            terminal_colors_, caps_.true_color);
    transcript_.Invalidate();
    renderer_.RequestFullRedraw();
    next_status = "theme=" + active_theme_selector_;
    return true;
  }
  if (key == "tuiMode") {
    const TuiMode next = renderer_.mode() == TuiMode::kFullscreen
                             ? TuiMode::kRegular
                             : TuiMode::kFullscreen;
    renderer_.SetMode(next);
    const std::string mode_str =
        next == TuiMode::kFullscreen ? "fullscreen" : "regular";
    patch.tui_mode = mode_str;
    next_status = "tuiMode=" + mode_str;
    return true;
  }
  if (key == "fullscreenExitOutput") {
    const std::string next_out =
        s.fullscreen_exit_output == "transcript" ? "resume-hint" : "transcript";
    renderer_.SetExitOutput(ParseExitOutput(next_out));
    patch.fullscreen_exit_output = next_out;
    next_status = "fullscreenExitOutput=" + next_out;
    return true;
  }
  if (key == "fullscreenScrollbar") {
    std::string next_sb = "auto";
    if (s.fullscreen_scrollbar == "auto") {
      next_sb = "always";
    } else if (s.fullscreen_scrollbar == "always") {
      next_sb = "never";
    }
    renderer_.SetScrollbarMode(ParseScrollbarMode(next_sb));
    patch.fullscreen_scrollbar = next_sb;
    next_status = "fullscreenScrollbar=" + next_sb;
    return true;
  }
  if (key == "fullscreenCopyOnSelect") {
    const bool next = !renderer_.copy_on_select();
    renderer_.SetCopyOnSelect(next);
    patch.fullscreen_copy_on_select = next;
    next_status =
        std::string{"fullscreenCopyOnSelect="} + (next ? "true" : "false");
    return true;
  }
  if (key == "hideThinkingBlock") {
    hide_thinking_ = !hide_thinking_;
    patch.hide_thinking_block = hide_thinking_;
    transcript_.Invalidate();
    renderer_.RequestFullRedraw();
    next_status =
        std::string{"hideThinkingBlock="} + (hide_thinking_ ? "true" : "false");
    return true;
  }
  if (key == "showImages") {
    const bool next = !s.terminal.show_images;
    patch.show_images = next;
    transcript_.Invalidate();
    renderer_.RequestFullRedraw();
    next_status = std::string{"showImages="} + (next ? "true" : "false");
    return true;
  }
  if (key == "showHardwareCursor") {
    caps_.hardware_cursor = !caps_.hardware_cursor;
    renderer_.SetCapabilities(caps_);
    patch.show_hardware_cursor = caps_.hardware_cursor;
    next_status = std::string{"showHardwareCursor="} +
                  (caps_.hardware_cursor ? "true" : "false");
    return true;
  }
  if (key == "clearOnShrink") {
    caps_.clear_on_shrink = !caps_.clear_on_shrink;
    renderer_.SetCapabilities(caps_);
    patch.clear_on_shrink = caps_.clear_on_shrink;
    next_status = std::string{"clearOnShrink="} +
                  (caps_.clear_on_shrink ? "true" : "false");
    return true;
  }
  return false;
}

bool TuiApp::CycleSessionSetting(const std::string& key,
                                 pike::config::UserSettingsPatch& patch,
                                 std::string& next_status) {
  if (key == "thinking") {
    CycleThinkingLevel();
    patch.default_thinking_level = base_.thinking_level;
    next_status = status_message_;
    return true;
  }
  if (key == "steeringMode") {
    const auto next = base_.steering_mode == "all"
                          ? pike::config::QueueDeliveryMode::kOneAtATime
                          : pike::config::QueueDeliveryMode::kAll;
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetQueueMode{.steering_mode = next}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      return false;
    }
    patch.steering_mode = next;
    next_status =
        std::string{"steeringMode="} +
        (next == pike::config::QueueDeliveryMode::kAll ? "all"
                                                       : "one-at-a-time");
    return true;
  }
  if (key == "followUpMode") {
    const auto next = base_.follow_up_mode == "all"
                          ? pike::config::QueueDeliveryMode::kOneAtATime
                          : pike::config::QueueDeliveryMode::kAll;
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetQueueMode{.follow_up_mode = next}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      return false;
    }
    patch.follow_up_mode = next;
    next_status =
        std::string{"followUpMode="} +
        (next == pike::config::QueueDeliveryMode::kAll ? "all"
                                                       : "one-at-a-time");
    return true;
  }
  if (key == "autoCompaction") {
    const bool next = !base_.auto_compaction_enabled;
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetAutoCompaction{.enabled = next}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      return false;
    }
    patch.auto_compaction_enabled = next;
    next_status = std::string{"autoCompaction="} + (next ? "true" : "false");
    return true;
  }
  if (key == "autoRetry") {
    const bool next = !base_.auto_retry_enabled;
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetAutoRetry{.enabled = next}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      return false;
    }
    patch.auto_retry_enabled = next;
    next_status = std::string{"autoRetry="} + (next ? "true" : "false");
    return true;
  }
  return false;
}

void TuiApp::CycleSettingItem(const std::string& key) {
  pike::config::UserSettingsPatch patch;
  std::string next_status;
  const bool need_persist = CycleDisplaySetting(key, patch, next_status) ||
                            CycleSessionSetting(key, patch, next_status);

  if (need_persist) {
    status_message_ = next_status;
    if (!base_.resources.agent_dir.empty()) {
      auto saved =
          pike::config::UpdateUserSettings(base_.resources.agent_dir, patch);
      if (!saved.has_value()) {
        status_message_ = ResultMessage(saved.error());
      } else {
        auto reloaded = runtime_.Session().Submit(
            pike::session::SessionCommand{pike::session::ReloadResources{}});
        if (!reloaded.has_value()) {
          status_message_ = ResultMessage(reloaded.error());
        } else if (!next_status.empty()) {
          status_message_ = next_status;
        }
      }
    }
  }
  PopulateSettingsItems();
  Render();
}

void TuiApp::OpenSessionSelector(bool all_dirs) {
  overlay_ = Overlay::kSession;
  session_all_dirs_ = all_dirs;
  overlay_filter_.clear();
  pending_delete_session_.clear();
  selector_items_.clear();
  selector_index_ = 0;

  selector_items_.push_back(
      SelectorItem{.label = "+ new session", .value = "@new"});
  auto sessions = all_dirs ? pike::session::ListAllPersistedSessions(
                                 std::string{runtime_.SessionDir()})
                           : pike::session::ListPersistedSessions(
                                 std::string{runtime_.SessionDir()},
                                 std::string{runtime_.WorkspaceRoot()});
  if (!sessions.has_value()) {
    status_message_ = ResultMessage(sessions.error());
  } else {
    for (const pike::session::SessionSummary& session : *sessions) {
      const std::string title =
          session.title.empty() ? "(untitled)" : session.title;
      std::string label = ShortSessionId(session.session_id) + "  " + title +
                          "  [" + std::to_string(session.record_count) + "]";
      std::string detail;
      if (all_dirs && !session.cwd.empty()) {
        detail = ShortenHomePath(session.cwd);
      }
      selector_items_.push_back(SelectorItem{
          .label = std::move(label),
          .value = session.path.empty() ? session.session_id : session.path,
          .detail = std::move(detail),
      });
      if (session.session_id == base_.session_id) {
        selector_index_ = selector_items_.size() - 1;
      }
    }
  }
  Render();
}

void TuiApp::OpenTreeSelector() {
  overlay_ = Overlay::kTree;
  overlay_filter_.clear();
  selector_items_.clear();
  selector_index_ = 0;

  std::unordered_map<std::string_view, std::string_view> labels_by_id;
  for (const auto& lbl : base_.labels) {
    labels_by_id.emplace(lbl.target_id, lbl.label);
  }

  // Build parent -> children map for indented tree traversal.
  std::unordered_map<std::string, std::vector<const pike::session::ReadRecord*>>
      children;
  for (const pike::session::ReadRecord& rec : base_.records) {
    children[rec.parent_id].push_back(&rec);
  }

  selector_items_.push_back(SelectorItem{
      .label = base_.active_cursor.empty() ? "* (root)" : "  (root)",
      .value = "",
  });

  std::function<void(const std::string&, int)> visit =
      [&](const std::string& parent_id, int depth) {
        const auto it = children.find(parent_id);
        if (it == children.end()) return;
        for (const pike::session::ReadRecord* rec : it->second) {
          std::string preview{
              pike::session::ConversationRecordKind(rec->record)};
          if (const auto* u =
                  std::get_if<pike::session::UserPromptRecord>(&rec->record)) {
            preview += ": " + TruncateToWidth(OneLine(u->text), 46);
          } else if (const auto* a =
                         std::get_if<pike::session::AssistantTurnRecord>(
                             &rec->record)) {
            preview += ": " + TruncateToWidth(OneLine(a->text), 46);
          }
          const bool is_cur = (rec->id == base_.active_cursor);
          std::string indent(static_cast<std::size_t>(std::min(depth, 8) * 2),
                             ' ');
          std::string detail;
          if (const auto lit = labels_by_id.find(rec->id);
              lit != labels_by_id.end()) {
            detail = "[" + std::string{lit->second} + "]";
          }
          selector_items_.push_back(SelectorItem{
              .label = std::string{is_cur ? "* " : "  "} + indent +
                       ShortSessionId(rec->id) + "  " + preview,
              .value = rec->id,
              .detail = std::move(detail),
          });
          if (is_cur) {
            selector_index_ = selector_items_.size() - 1;
          }
          visit(rec->id, depth + 1);
        }
      };
  visit("", 0);
  Render();
}

void TuiApp::OpenForkSelector() {
  overlay_ = Overlay::kFork;
  overlay_filter_.clear();
  selector_items_.clear();
  selector_index_ = 0;
  for (const pike::session::ReadRecord& rec : base_.records) {
    if (const auto* u =
            std::get_if<pike::session::UserPromptRecord>(&rec.record)) {
      selector_items_.push_back(SelectorItem{
          .label = ShortSessionId(rec.id) + "  " +
                   TruncateToWidth(OneLine(u->text), 60),
          .value = rec.id,
      });
    }
  }
  if (selector_items_.empty()) {
    overlay_ = Overlay::kNone;
    status_message_ = "no user messages to fork";
  }
  Render();
}

void TuiApp::OpenTrustSelector() {
  overlay_ = Overlay::kTrust;
  overlay_filter_.clear();
  selector_items_.clear();
  selector_index_ = 0;
  selector_items_.push_back(
      SelectorItem{.label = "Trust (save to trust.json)", .value = "trust"});
  selector_items_.push_back(SelectorItem{
      .label = "Trust parent folder (save to trust.json)", .value = "parent"});
  selector_items_.push_back(
      SelectorItem{.label = "Trust (this session only)", .value = "session"});
  selector_items_.push_back(SelectorItem{
      .label = "Do not trust (save to trust.json)", .value = "untrust"});
  selector_items_.push_back(SelectorItem{
      .label = "Do not trust (this session only)", .value = "deny-session"});
  selector_items_.push_back(
      SelectorItem{.label = "Clear saved decision", .value = "clear"});
  Render();
}

void TuiApp::PopulateMcpItems() {
  selector_items_.clear();
  for (const pike::session::ReadMcpServer& srv : base_.mcp_servers) {
    selector_items_.push_back(SelectorItem{
        .label = srv.name + " (" + srv.state + ")",
        .value = srv.name,
        .detail = srv.exposure + " tools=" + std::to_string(srv.tool_count),
        .checked = srv.enabled,
    });
  }
}

void TuiApp::OpenMcpOverlay() {
  overlay_ = Overlay::kMcp;
  overlay_filter_.clear();
  selector_index_ = 0;
  PopulateMcpItems();
  Render();
}

void TuiApp::OpenHotkeysOverlay() {
  overlay_ = Overlay::kHotkeys;
  hotkey_lines_ = keybindings_.FormatHotkeysLines();
  hotkey_scroll_ = 0;
  Render();
}

// ---- Overlay Key Dispatch -------------------------------------------------

bool TuiApp::HandleCompletionOverlayKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "tui.select.up")) {
    MoveCompletion(-1);
    return true;
  }
  if (keybindings_.Matches(event, "tui.select.down")) {
    MoveCompletion(1);
    return true;
  }
  if (keybindings_.Matches(event, "tui.select.confirm")) {
    AcceptCompletion();
    return true;
  }
  if (keybindings_.Matches(event, "tui.select.cancel")) {
    CloseCompletion();
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "tui.input.tab")) {
    RefreshCompletion(/*allow_exact=*/true);
    Render();
    return true;
  }
  return false;
}

void TuiApp::HandleHotkeysOverlayKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "tui.select.cancel")) {
    CloseOverlay();
  } else if (keybindings_.Matches(event, "tui.select.up")) {
    hotkey_scroll_ = std::max(0, hotkey_scroll_ - 1);
  } else if (keybindings_.Matches(event, "tui.select.down")) {
    ++hotkey_scroll_;
  } else if (keybindings_.Matches(event, "tui.select.pageUp")) {
    hotkey_scroll_ = std::max(0, hotkey_scroll_ - 10);
  } else if (keybindings_.Matches(event, "tui.select.pageDown")) {
    hotkey_scroll_ += 10;
  } else {
    return;
  }
  Render();
}

void TuiApp::HandleTreeLabelOverlayKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "tui.select.cancel")) {
    overlay_ = Overlay::kTree;
    overlay_filter_.clear();
    Render();
    return;
  }
  if (keybindings_.Matches(event, "tui.select.confirm")) {
    const std::optional<std::string> lbl =
        overlay_filter_.empty() ? std::nullopt
                                : std::optional<std::string>{overlay_filter_};
    auto res = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::SetEntryLabel{
            .target_id = label_target_id_, .label = lbl}});
    status_message_ = res.has_value() ? (lbl.has_value() ? "label set: " + *lbl
                                                         : "label cleared")
                                      : ResultMessage(res.error());
    OpenTreeSelector();
    return;
  }
  if (event.key == Key::kBackspace && !overlay_filter_.empty()) {
    overlay_filter_.resize(
        PreviousCodepoint(overlay_filter_, overlay_filter_.size()));
    Render();
  } else if (event.key == Key::kText) {
    overlay_filter_ += event.text;
    Render();
  }
}

bool TuiApp::HandleSessionOverlayKey(const InputEvent& event,
                                     const std::vector<std::size_t>& visible) {
  if (keybindings_.Matches(event, "tui.input.tab")) {
    OpenSessionSelector(!session_all_dirs_);
    status_message_ = session_all_dirs_ ? "showing sessions from all dirs"
                                        : "showing current-dir sessions";
    Render();
    return true;
  }
  if (!keybindings_.Matches(event, "app.session.delete") &&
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
  if (!base_.session_file.empty() && item.value == base_.session_file) {
    status_message_ = "cannot delete active session";
    Render();
  } else if (pending_delete_session_ == item.value) {
    auto del = pike::session::DeletePersistedSession(item.value);
    pending_delete_session_.clear();
    status_message_ =
        del.has_value() ? "deleted session" : ResultMessage(del.error());
    OpenSessionSelector(session_all_dirs_);
  } else {
    pending_delete_session_ = item.value;
    status_message_ = "press Ctrl+D again to delete session";
    Render();
  }
  return true;
}

bool TuiApp::HandleScopedModelsOverlayKey(
    const InputEvent& event, const std::vector<std::size_t>& visible) {
  if (keybindings_.Matches(event, "app.models.enableAll")) {
    for (auto& item : selector_items_) item.checked = true;
    ApplyScopedModels(/*persist=*/false);
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "app.models.clearAll")) {
    for (auto& item : selector_items_) item.checked = false;
    ApplyScopedModels(/*persist=*/false);
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "app.models.save")) {
    ApplyScopedModels(/*persist=*/true);
    CloseOverlay();
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "tui.select.confirm") ||
      (event.key == Key::kText && event.text == " ")) {
    if (!visible.empty()) {
      auto& item = selector_items_[visible[selector_index_]];
      item.checked = !item.checked;
      ApplyScopedModels(/*persist=*/false);
      Render();
    }
    return true;
  }
  return false;
}

bool TuiApp::HandleMcpOverlayKey(const InputEvent& event,
                                 const std::vector<std::size_t>& visible) {
  if (visible.empty() || event.key != Key::kText) {
    return false;
  }
  const SelectorItem& item = selector_items_[visible[selector_index_]];
  if (event.text == "r") {
    HandleMcpSubcommand("reconnect " + item.value);
    return true;
  }
  if (event.text == "e") {
    std::string cur_exp = "codemode";
    for (const auto& s : base_.mcp_servers) {
      if (s.name == item.value) cur_exp = s.exposure;
    }
    std::string next_exp = "codemode";
    if (cur_exp == "codemode")
      next_exp = "deferred";
    else if (cur_exp == "deferred")
      next_exp = "direct";
    else if (cur_exp == "direct")
      next_exp = "hidden";
    HandleMcpSubcommand("exposure " + item.value + " " + next_exp);
    return true;
  }
  return false;
}

void TuiApp::ConfirmOverlaySelection(const SelectorItem& selected) {
  if (overlay_ == Overlay::kModel) {
    SelectModel(selected.value);
  } else if (overlay_ == Overlay::kThinking) {
    CloseOverlay();
    if (auto lvl = pike::ai::ParseThinkingLevel(selected.value)) {
      SetThinkingLevel(*lvl);
    }
  } else if (overlay_ == Overlay::kSettings) {
    CycleSettingItem(selected.value);
  } else if (overlay_ == Overlay::kTree) {
    CloseOverlay();
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SwitchBranch{.record_id = selected.value}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
    }
    Render();
  } else if (overlay_ == Overlay::kFork) {
    CloseOverlay();
    auto res = runtime_.Session().Submit(
        pike::session::SessionCommand{pike::session::ForkSession{
            .entry_id = selected.value, .at_entry = false}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      Render();
    }
  } else if (overlay_ == Overlay::kTrust) {
    CloseOverlay();
    const pike::session::ProjectTrustAction action =
        ParseProjectTrustAction(selected.value)
            .value_or(pike::session::ProjectTrustAction::kTrust);
    auto res = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::SetProjectTrust{.action = action}});
    if (!res.has_value()) {
      status_message_ = ResultMessage(res.error());
      Render();
    }
  } else if (overlay_ == Overlay::kMcp) {
    HandleMcpSubcommand((selected.checked ? "disable " : "enable ") +
                        selected.value);
  } else if (overlay_ == Overlay::kSession) {
    CloseOverlay();
    if (selected.value == "@new") {
      StartNewSession();
    } else if (selected.value != base_.session_file &&
               selected.value != base_.session_id) {
      SwitchSession(selected.value);
    } else {
      status_message_ = "session unchanged";
      Render();
    }
  }
}

bool TuiApp::HandleOverlayKey(const InputEvent& event) {
  if (overlay_ == Overlay::kComplete) {
    return HandleCompletionOverlayKey(event);
  }
  if (overlay_ == Overlay::kHotkeys) {
    HandleHotkeysOverlayKey(event);
    return true;
  }
  if (overlay_ == Overlay::kTreeLabelInput) {
    HandleTreeLabelOverlayKey(event);
    return true;
  }
  if (keybindings_.Matches(event, "tui.select.cancel")) {
    CloseOverlay();
    Render();
    return true;
  }

  const std::vector<std::size_t> visible = FilteredSelectorIndices();
  if (keybindings_.Matches(event, "tui.select.up")) {
    if (!visible.empty()) {
      selector_index_ = (selector_index_ + visible.size() - 1) % visible.size();
      pending_delete_session_.clear();
      Render();
    }
    return true;
  }
  if (keybindings_.Matches(event, "tui.select.down")) {
    if (!visible.empty()) {
      selector_index_ = (selector_index_ + 1) % visible.size();
      pending_delete_session_.clear();
      Render();
    }
    return true;
  }

  if (overlay_ == Overlay::kSession &&
      HandleSessionOverlayKey(event, visible)) {
    return true;
  }
  if (overlay_ == Overlay::kScopedModels &&
      HandleScopedModelsOverlayKey(event, visible)) {
    return true;
  }
  if (overlay_ == Overlay::kTree &&
      keybindings_.Matches(event, "app.tree.editLabel")) {
    if (!visible.empty() &&
        !selector_items_[visible[selector_index_]].value.empty()) {
      label_target_id_ = selector_items_[visible[selector_index_]].value;
      overlay_filter_.clear();
      overlay_ = Overlay::kTreeLabelInput;
      Render();
    }
    return true;
  }
  if (overlay_ == Overlay::kMcp && HandleMcpOverlayKey(event, visible)) {
    return true;
  }

  if (overlay_ == Overlay::kModel || overlay_ == Overlay::kSession) {
    if (event.key == Key::kBackspace && !overlay_filter_.empty()) {
      overlay_filter_.resize(
          PreviousCodepoint(overlay_filter_, overlay_filter_.size()));
      selector_index_ = 0;
      Render();
      return true;
    }
    if (event.key == Key::kText && !event.alt && !event.ctrl) {
      overlay_filter_ += event.text;
      selector_index_ = 0;
      Render();
      return true;
    }
  }

  if (keybindings_.Matches(event, "tui.select.confirm")) {
    if (visible.empty()) {
      CloseOverlay();
      Render();
    } else {
      ConfirmOverlaySelection(selector_items_[visible[selector_index_]]);
    }
  }
  return true;
}

}  // namespace pike::tui::detail
