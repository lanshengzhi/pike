#include "TuiController.hpp"

#include "TextLayout.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {
namespace {

constexpr pike::EventLoop::Milliseconds kMultiClickWindow{400};

std::string FormatSearchHintKey(const KeybindingsManager& keybindings,
                                std::string_view action_id) {
  const std::vector<std::string> keys = keybindings.KeysFor(action_id);
  if (keys.empty() || keys.front().empty()) {
    return "Unbound";
  }
  const std::string& raw = keys.front();
  std::string out;
  std::size_t pos = 0;
  while (pos <= raw.size()) {
    const std::size_t plus = raw.find('+', pos);
    const std::string_view part =
        (plus == std::string_view::npos)
            ? std::string_view{raw}.substr(pos)
            : std::string_view{raw}.substr(pos, plus - pos);
    if (!out.empty()) {
      out.push_back('+');
    }
    if (part == "escape") {
      out += "Esc";
    } else if (!part.empty()) {
      out.push_back(static_cast<char>(
          std::toupper(static_cast<unsigned char>(part.front()))));
      out.append(part.substr(1));
    }
    if (plus == std::string_view::npos) {
      break;
    }
    pos = plus + 1;
  }
  return out.empty() ? std::string{"Unbound"} : out;
}

std::string EraseLastSearchWord(std::string_view text) {
  std::size_t end = text.size();
  while (end > 0 && text[end - 1] == ' ') {
    --end;
  }
  while (end > 0 && text[end - 1] != ' ') {
    --end;
  }
  return std::string{text.substr(0, end)};
}

enum class FullscreenScrollAction : std::uint8_t {
  kPageUp = 0,
  kPageDown,
  kHalfPageUp,
  kHalfPageDown,
  kLineUp,
  kLineDown,
  kTop,
  kBottom,
  kPreviousPrompt,
  kNextPrompt,
};

struct FullscreenScrollBinding {
  std::string_view action_id;
  FullscreenScrollAction action;
};

constexpr std::array<FullscreenScrollBinding, 10> kFullscreenScrollBindings{{
    {"tui.alt_screen.page_up", FullscreenScrollAction::kPageUp},
    {"tui.alt_screen.page_down", FullscreenScrollAction::kPageDown},
    {"tui.alt_screen.half_page_up", FullscreenScrollAction::kHalfPageUp},
    {"tui.alt_screen.half_page_down", FullscreenScrollAction::kHalfPageDown},
    {"tui.alt_screen.line_up", FullscreenScrollAction::kLineUp},
    {"tui.alt_screen.line_down", FullscreenScrollAction::kLineDown},
    {"tui.alt_screen.top", FullscreenScrollAction::kTop},
    {"tui.alt_screen.bottom", FullscreenScrollAction::kBottom},
    {"tui.alt_screen.previous_prompt", FullscreenScrollAction::kPreviousPrompt},
    {"tui.alt_screen.next_prompt", FullscreenScrollAction::kNextPrompt},
}};

std::optional<FullscreenScrollAction> MatchFullscreenScrollAction(
    const InputEvent& event, const KeybindingsManager& keybindings) {
  for (const auto& entry : kFullscreenScrollBindings) {
    if (keybindings.Matches(event, entry.action_id)) {
      return entry.action;
    }
  }
  return std::nullopt;
}

}  // namespace

void TuiController::SetFlashDurationForTest(
    pike::EventLoop::Milliseconds duration) {
  flash_duration_ =
      duration.count() > 0 ? duration : pike::EventLoop::Milliseconds{1};
}

void TuiController::HandleMouse(const MouseEvent& m) {
  if (renderer_.mode() != TuiMode::kFullscreen) {
    return;
  }
  FullscreenViewport& viewport = renderer_.viewport();
  if (m.kind == MouseEventKind::kWheel) {
    prompt_jump_cursor_.reset();
    const int mult = m.alt ? 5 : 1;
    viewport.ScrollBy(m.wheel_delta * viewport.wheel_step() * mult);
    Render();
    return;
  }
  if (overlays_.IsModalOpen()) {
    return;
  }
  if (viewport.scrollbar_dragging()) {
    prompt_jump_cursor_.reset();
    if (m.kind == MouseEventKind::kDrag) {
      viewport.UpdateScrollbarDrag(m.y);
      Render();
    } else if (m.kind == MouseEventKind::kRelease) {
      viewport.EndScrollbarDrag();
      Render();
    }
    return;
  }
  if (viewport.search_active() && m.kind == MouseEventKind::kPress &&
      m.button == 0) {
    const int nav = viewport.SearchNavDirectionAt(m.x, m.y);
    if (nav != 0) {
      last_left_click_.reset();
      left_press_.Reset();
      prompt_jump_cursor_.reset();
      if (nav < 0) {
        viewport.PreviousSearchMatch();
      } else {
        viewport.NextSearchMatch();
      }
      Render();
      return;
    }
    if (viewport.IsPointInSearchBox(m.x, m.y)) {
      last_left_click_.reset();
      left_press_.Reset();
      return;
    }
  }
  if (m.kind == MouseEventKind::kPress && m.button == 0) {
    if (viewport.BeginScrollbarDrag(m.x, m.y)) {
      last_left_click_.reset();
      left_press_.Reset();
      prompt_jump_cursor_.reset();
      Render();
      return;
    }
    const pike::EventLoop::Deadline now = Now();
    int click_count = 1;
    if (last_left_click_.has_value() &&
        (now - last_left_click_->timestamp) <= kMultiClickWindow &&
        last_left_click_->x == m.x && last_left_click_->y == m.y) {
      click_count = (last_left_click_->click_count % 3) + 1;
    }
    last_left_click_ = MouseClickState{
        .timestamp = now, .x = m.x, .y = m.y, .click_count = click_count};
    left_press_ = LeftPressState{
        .active = true,
        .x = m.x,
        .y = m.y,
        .click_count = click_count,
        .dragged = false,
    };

    if (click_count == 1) {
      viewport.BeginSelection(m.x, m.y);
    } else if (click_count == 2) {
      (void)viewport.SelectWordAt(m.x, m.y);
    } else {
      (void)viewport.SelectLineAt(m.y);
    }
    Render();
  } else if (m.kind == MouseEventKind::kDrag && m.button == 0) {
    if (!left_press_.active) {
      return;
    }
    if (m.x != left_press_.x || m.y != left_press_.y) {
      left_press_.dragged = true;
      last_left_click_.reset();
    }
    if (left_press_.click_count == 1) {
      viewport.UpdateSelection(m.x, m.y);
      Render();
    }
  } else if (m.kind == MouseEventKind::kRelease && m.button == 0) {
    if (!left_press_.active) {
      return;
    }
    const LeftPressState press = left_press_;
    left_press_.Reset();
    const bool single_clean_click = (press.click_count == 1 && !press.dragged &&
                                     m.x == press.x && m.y == press.y);
    if (single_clean_click) {
      viewport.ClearSelection();
      if (TryToggleCardAt(m.x, m.y)) {
        last_left_click_.reset();
      }
      Render();
      return;
    }
    CopySelectedTextIfEnabled();
    Render();
  }
}

void TuiController::CopySelectedTextIfEnabled() {
  FullscreenViewport& viewport = renderer_.viewport();
  const auto selected = viewport.FinishSelection();
  if (selected.has_value() && !selected->empty() && viewport.copy_on_select()) {
    auto copied = CopyToClipboard(*selected);
    status_message_ = copied.has_value()
                          ? "copied selection (" +
                                std::to_string(selected->size()) + " bytes)"
                          : ResultMessage(copied.error());
  }
}

bool TuiController::TryToggleCardAt(int screen_x, int screen_y) {
  const FullscreenViewport& viewport = renderer_.viewport();
  if (viewport.IsOnScrollbar(screen_x, screen_y) ||
      viewport.IsPointInSearchBox(screen_x, screen_y)) {
    return false;
  }
  const std::optional<int> doc_row = viewport.DocumentRowAt(screen_y);
  if (!doc_row.has_value()) {
    return false;
  }
  for (const CardSpan& span : transcript_.LastLayoutMeta().card_spans) {
    if (*doc_row >= span.start_row && *doc_row < span.end_row) {
      transcript_.ToggleRecordExpanded(span.record_id);
      return true;
    }
  }
  return false;
}

void TuiController::OpenFullscreenSearch() {
  overlays_.CloseCompletion();
  prompt_jump_cursor_.reset();
  renderer_.viewport().OpenSearch(
      FormatSearchHintKey(keybindings_, "tui.alt_screen.search_previous"),
      FormatSearchHintKey(keybindings_, "tui.alt_screen.search_next"));
}

bool TuiController::HandleFullscreenSearchKey(const InputEvent& event) {
  FullscreenViewport& viewport = renderer_.viewport();
  if (keybindings_.Matches(event, "tui.alt_screen.search_next")) {
    prompt_jump_cursor_.reset();
    viewport.NextSearchMatch();
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "tui.alt_screen.search_previous")) {
    prompt_jump_cursor_.reset();
    viewport.PreviousSearchMatch();
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "tui.alt_screen.search_close")) {
    last_escape_at_.reset();
    viewport.CloseSearch();
    Render();
    return true;
  }
  if (MatchFullscreenScrollAction(event, keybindings_).has_value()) {
    return false;
  }
  if (event.key == Key::kBackspace && !event.ctrl && !event.alt &&
      !event.super) {
    const std::string& query = viewport.search_query();
    const std::size_t prev = PreviousCodepoint(query, query.size());
    prompt_jump_cursor_.reset();
    viewport.SetSearchQuery(query.substr(0, prev));
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "tui.editor.delete_to_line_start") ||
      event.key == Key::kCtrlU) {
    prompt_jump_cursor_.reset();
    viewport.SetSearchQuery({});
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "tui.editor.delete_word_backward") ||
      event.key == Key::kCtrlW) {
    prompt_jump_cursor_.reset();
    viewport.SetSearchQuery(EraseLastSearchWord(viewport.search_query()));
    Render();
    return true;
  }
  if (event.key == Key::kText && !event.text.empty()) {
    prompt_jump_cursor_.reset();
    viewport.SetSearchQuery(viewport.search_query() + event.text);
    Render();
    return true;
  }
  if (event.key == Key::kPaste && !event.text.empty()) {
    prompt_jump_cursor_.reset();
    viewport.SetSearchQuery(viewport.search_query() + OneLine(event.text));
    Render();
    return true;
  }
  return true;
}

void TuiController::JumpToPrompt(int direction) {
  const std::vector<int>& rows = transcript_.LastLayoutMeta().prompt_rows;
  if (rows.empty()) {
    prompt_jump_cursor_.reset();
    ShowFlash(direction < 0 ? "No previous prompt" : "No next prompt");
    return;
  }
  FullscreenViewport& viewport = renderer_.viewport();
  const int cur = viewport.scroll_top();
  const int max_top = viewport.max_scroll_top();
  int found_idx = -1;
  if (prompt_jump_cursor_.has_value() &&
      prompt_jump_cursor_->scroll_top == cur &&
      prompt_jump_cursor_->prompt_count == rows.size() &&
      prompt_jump_cursor_->prompt_index < rows.size() &&
      rows[prompt_jump_cursor_->prompt_index] ==
          prompt_jump_cursor_->target_row) {
    const int candidate = static_cast<int>(prompt_jump_cursor_->prompt_index) +
                          (direction < 0 ? -1 : 1);
    if (candidate >= 0 && candidate < static_cast<int>(rows.size())) {
      found_idx = candidate;
    }
  } else if (direction < 0) {
    if (cur >= max_top && rows.back() > cur) {
      found_idx = static_cast<int>(rows.size()) - 1;
    } else {
      for (int i = static_cast<int>(rows.size()) - 1; i >= 0; --i) {
        if (rows[static_cast<std::size_t>(i)] < cur) {
          found_idx = i;
          break;
        }
      }
    }
  } else if (!(max_top > 0 && cur >= max_top)) {
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
      if (rows[static_cast<std::size_t>(i)] > cur) {
        found_idx = i;
        break;
      }
    }
  }
  if (found_idx < 0) {
    ShowFlash(direction < 0 ? "No previous prompt" : "No next prompt");
    return;
  }
  const int target_row = rows[static_cast<std::size_t>(found_idx)];
  viewport.ScrollTo(target_row);
  prompt_jump_cursor_ = PromptJumpCursor{
      .scroll_top = viewport.scroll_top(),
      .prompt_index = static_cast<std::size_t>(found_idx),
      .prompt_count = rows.size(),
      .target_row = target_row,
  };
  ShowFlash("Prompt " + std::to_string(found_idx + 1) + "/" +
            std::to_string(rows.size()));
}

void TuiController::ShowFlash(std::string message) {
  CancelFlashTimer();
  renderer_.viewport().SetFlashMessage(std::move(message));
  const std::uint64_t generation = flash_generation_;
  const auto weak = lifetime_.Weak();
  flash_timer_id_ =
      channel_.Loop().ScheduleTimerAfter(flash_duration_, [weak, generation]() {
        TuiController* self = weak.Get();
        if (self == nullptr || generation != self->flash_generation_) {
          return;
        }
        self->flash_timer_id_ = 0;
        self->renderer_.viewport().ClearFlashMessage();
        if (!self->exit_requested_) {
          self->Render();
        }
      });
}

void TuiController::CancelFlashTimer() {
  ++flash_generation_;
  if (flash_timer_id_ != 0) {
    (void)channel_.Loop().CancelTimer(flash_timer_id_);
    flash_timer_id_ = 0;
  }
  renderer_.viewport().ClearFlashMessage();
}

bool TuiController::HandleFullscreenScrollKey(const InputEvent& event) {
  if (renderer_.mode() != TuiMode::kFullscreen || overlays_.IsModalOpen()) {
    return false;
  }
  FullscreenViewport& viewport = renderer_.viewport();
  if (keybindings_.Matches(event, "tui.alt_screen.search")) {
    if (viewport.search_active()) {
      viewport.CloseSearch();
    } else {
      OpenFullscreenSearch();
    }
    Render();
    return true;
  }
  if (viewport.search_active() && HandleFullscreenSearchKey(event)) {
    return true;
  }
  const std::optional<FullscreenScrollAction> action =
      MatchFullscreenScrollAction(event, keybindings_);
  if (!action.has_value()) {
    return false;
  }
  switch (*action) {
    case FullscreenScrollAction::kPageUp:
      prompt_jump_cursor_.reset();
      viewport.ScrollPage(-1);
      break;
    case FullscreenScrollAction::kPageDown:
      prompt_jump_cursor_.reset();
      viewport.ScrollPage(1);
      break;
    case FullscreenScrollAction::kHalfPageUp:
      prompt_jump_cursor_.reset();
      viewport.ScrollHalfPage(-1);
      break;
    case FullscreenScrollAction::kHalfPageDown:
      prompt_jump_cursor_.reset();
      viewport.ScrollHalfPage(1);
      break;
    case FullscreenScrollAction::kLineUp:
      prompt_jump_cursor_.reset();
      viewport.ScrollBy(-1);
      break;
    case FullscreenScrollAction::kLineDown:
      prompt_jump_cursor_.reset();
      viewport.ScrollBy(1);
      break;
    case FullscreenScrollAction::kTop:
      prompt_jump_cursor_.reset();
      viewport.ScrollToTop();
      break;
    case FullscreenScrollAction::kBottom:
      prompt_jump_cursor_.reset();
      viewport.ScrollToBottom();
      break;
    case FullscreenScrollAction::kPreviousPrompt:
      JumpToPrompt(-1);
      break;
    case FullscreenScrollAction::kNextPrompt:
      JumpToPrompt(1);
      break;
  }
  Render();
  return true;
}

}  // namespace pike::tui::detail
