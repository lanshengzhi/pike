#include "TuiController.hpp"

#include <string_view>
#include <utility>

namespace pike::tui::detail {

QuestionFocus::Target TuiController::FocusTarget() const noexcept {
  using Target = QuestionFocus::Target;
  if (PromptShown()) return Target::kInteraction;
  if (overlays_.NeedsQuietFocus()) return Target::kChoice;
  if (open_resume_picker_ && overlays_.ActiveKind() == OverlayKind::kSession)
    return Target::kStartup;
  return Target::kNone;
}

bool TuiController::DispatchQuestionKey(const InputEvent& event,
                                        std::string_view key_id,
                                        QuestionFocus::Time arrived) {
  const auto target = FocusTarget();
  focus_.Track(target);
  if (target == QuestionFocus::Target::kNone) return false;
  // Ctrl+D belongs to the delete action in the Session picker.
  if (keybindings_.MatchesKeyId(key_id, "app.exit") &&
      (PromptShown() || overlays_.ActiveKind() != OverlayKind::kSession)) {
    RequestExit(0);
  } else if (event.IsCtrl('c') ||
             keybindings_.MatchesKeyId(key_id, "app.clear")) {
    HandleCtrlC();
  } else if (!focus_.RouteToQuestion(arrived, pike::EventLoop::Now())) {
    HandlePreFocusKey(event, key_id);
  } else if (PromptShown()) {
    HandlePromptKey(event, key_id);
  } else {
    return HandleOverlayKeyEvent(event, key_id);
  }
  return true;
}

void TuiController::HandlePreFocusKey(const InputEvent& event,
                                      std::string_view key_id) {
  if (keybindings_.MatchesKeyId(key_id, "app.interrupt") ||
      keybindings_.MatchesKeyId(key_id, "tui.select.cancel")) {
    if (PromptShown()) return HandleEscape();
    // A rebound interrupt must never reach an overlay as a selection key.
    return HandleCtrlC();
  }
  if (keybindings_.MatchesKeyId(key_id, "app.clipboard.paste_image")) {
    return StartClipboardPaste();
  }
  // Keep a typed line in the draft. History navigation could replace it
  // with the prompt that triggered this question.
  if (keybindings_.MatchesKeyId(key_id, "tui.input.submit")) {
    editor_.InsertNewline();
    return AfterEditorEdit();
  }
  if (event.key == Key::kUp || event.key == Key::kDown) {
    event.key == Key::kUp ? editor_.MoveUp(editor_wrap_width_)
                          : editor_.MoveDown(editor_wrap_width_);
    return AfterEditorEdit();
  }
  HandleEditorKey(event, key_id);
}

void TuiController::HandlePromptKey(const InputEvent& event,
                                    std::string_view key_id) {
  last_escape_at_.reset();
  if (keybindings_.MatchesKeyId(key_id, "app.tools.expand") ||
      keybindings_.MatchesKeyId(key_id, "app.suspend")) {
    (void)HandleAppShortcutKey(key_id);
    return;
  }
  if (auto answer = approval_.IsOpen()
                        ? approval_.HandleKey(event, key_id, keybindings_)
                        : question_.HandleKey(event, key_id, keybindings_)) {
    return SubmitCmdAndRender(std::move(*answer));
  }
  Render();
}

}  // namespace pike::tui::detail
