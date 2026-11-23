#include "TuiController.hpp"

#include "pike/session/SessionDirectory.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {

std::string TrimAscii(std::string_view text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' ||
                         text[begin] == '\r' || text[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r' || text[end - 1] == '\n')) {
    --end;
  }
  return std::string{text.substr(begin, end - begin)};
}

std::string ShortSessionId(std::string_view id) {
  if (id.size() <= 8) {
    return std::string{id};
  }
  return std::string{id.substr(0, 8)};
}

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

std::string ResultMessage(const pike::Error& error) {
  return std::string{pike::ErrorCodeName(error.code)} + ": " + error.message;
}

FullscreenExitOutput ParseExitOutput(std::string_view value) {
  return value == "resume-hint" ? FullscreenExitOutput::kResumeHint
                                : FullscreenExitOutput::kTranscript;
}

ScrollbarMode ParseScrollbarMode(std::string_view value) {
  if (value == "always") return ScrollbarMode::kAlways;
  if (value == "never") return ScrollbarMode::kNever;
  return ScrollbarMode::kAuto;
}

std::optional<pike::session::ProjectTrustAction> ParseProjectTrustAction(
    std::string_view arg) {
  if (arg == "approve" || arg == "trust" || arg == "yes") {
    return pike::session::ProjectTrustAction::kTrust;
  }
  if (arg == "parent") {
    return pike::session::ProjectTrustAction::kTrustParent;
  }
  if (arg == "session") {
    return pike::session::ProjectTrustAction::kTrustSessionOnly;
  }
  if (arg == "deny" || arg == "untrust" || arg == "no") {
    return pike::session::ProjectTrustAction::kUntrust;
  }
  if (arg == "deny-session") {
    return pike::session::ProjectTrustAction::kUntrustSessionOnly;
  }
  if (arg == "clear" || arg == "reset") {
    return pike::session::ProjectTrustAction::kClear;
  }
  return std::nullopt;
}

namespace {

TuiMode ParseTuiMode(std::string_view value) {
  return value == "regular" ? TuiMode::kRegular : TuiMode::kFullscreen;
}

int ParseWheelScrollLines(std::string_view value) {
  if (value.empty() || value == "auto") {
    return 0;
  }
  char* end = nullptr;
  const std::string owned{value};
  const long v = std::strtol(owned.c_str(), &end, 10);
  if (end != owned.c_str() && *end == '\0' && v > 0 && v <= 50) {
    return static_cast<int>(v);
  }
  return 0;
}

bool HasTrailingTerminalAssistantRecord(
    const pike::session::ReadModelBase& base,
    std::string_view expected_stop_reason) {
  const std::vector<const pike::session::ReadRecord*> lineage =
      pike::session::ActiveLineageRecords(base);
  if (lineage.empty()) {
    return false;
  }
  const auto* assistant =
      std::get_if<pike::session::AssistantTurnRecord>(&lineage.back()->record);
  return assistant != nullptr && assistant->tool_calls.empty() &&
         assistant->stop_reason == expected_stop_reason;
}

}  // namespace

// ---- TuiController lifecycle, settings & ReadModel -----------------------

TuiController::TuiController(pike::frontend::FrontendRuntime& runtime,
                             DifferentialRenderer& renderer, TerminalHost& host,
                             const TuiOptions& options)
    : runtime_(runtime),
      renderer_(renderer),
      host_(host),
      cli_tui_mode_(options.tui_mode),
      cli_use_theme_(options.use_theme),
      open_resume_picker_(options.open_resume_picker) {
  if (!options.initial_prompt.empty()) {
    editor_.SetText(options.initial_prompt, kEditorEnd);
    ResetHistoryCursor(history_cursor_, history_);
  }
}

TuiController::~TuiController() {
  OnLiveStateStop();
  *alive_ = false;
  active_model_refresh_op_.Cancel();
}

void TuiController::Start() {
  *alive_ = true;
  status_message_ =
      "type a prompt  |  Enter sends, Ctrl+J newline  |  !shell  |  "
      "/hotkeys  |  Ctrl+D exits";
  base_ = runtime_.Session().Snapshot();
  history_.SeedFromRecords(base_);
  ResetHistoryCursor(history_cursor_, history_);
  ApplySettingsAndResources(/*is_reload=*/false);
  OnLiveStateStart();
  renderer_.Start();
  input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());

  // Query terminal colors for `system` theme (non-blocking; replies arrive
  // through stdin and update the theme live if supported by the terminal).
  if (active_theme_selector_.empty() || active_theme_selector_ == "system" ||
      active_theme_selector_.find('/') != std::string::npos) {
    renderer_.WriteRaw(TerminalColorQuerySequence());
  }

  subscription_ = runtime_.Session().Subscribe(
      0,
      [this](const pike::session::ReadModelEvent& event) { OnEvent(event); });

  if (open_resume_picker_) {
    OpenSessionSelector(/*all_dirs=*/false);
  } else {
    Render();
  }
}

void TuiController::Stop() {
  *alive_ = false;
  OnLiveStateStop();
  pending_model_refresh_after_reload_ = false;
  active_model_refresh_op_.Cancel();
  active_model_refresh_op_ = {};
  host_.SetKeepAwake(false);
  subscription_ = {};
  renderer_.Finish(base_.persisted ? base_.session_id : std::string_view{});
  input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
}

void TuiController::ShowOAuthPrompt(std::string_view server_name,
                                    std::string_view url) {
  transcript_.AddNotice(TranscriptNotice{
      .kind = TranscriptNotice::Kind::kInfo,
      .title = "MCP OAuth (" + std::string{server_name} + ")",
      .body = "Open to authorize: " + std::string{url},
  });
  status_message_ = "MCP OAuth required for '" + std::string{server_name} +
                    "': " + std::string{url};
  Render();
}

void TuiController::ApplySettingsAndResources(bool is_reload) {
  const pike::config::Settings& s = base_.resources.settings;
  caps_ = DetectTerminalCapabilities(s);
  renderer_.SetCapabilities(caps_);
  renderer_.SetExitOutput(ParseExitOutput(s.fullscreen_exit_output));
  renderer_.SetScrollbarMode(ParseScrollbarMode(s.fullscreen_scrollbar));
  renderer_.SetCopyOnSelect(s.fullscreen_copy_on_select);
  renderer_.SetWheelScrollLines(
      ParseWheelScrollLines(s.fullscreen_wheel_scroll_lines));

  if (!is_reload) {
    hide_thinking_ = s.hide_thinking_block;
    const std::string mode_str =
        !cli_tui_mode_.empty() ? cli_tui_mode_ : s.tui_mode;
    renderer_.SetMode(ParseTuiMode(mode_str));
  }

  std::string kb_err;
  if (base_.resources.keybindings.exists &&
      !base_.resources.keybindings.raw_json.empty()) {
    keybindings_.LoadFromJsonString(base_.resources.keybindings.raw_json,
                                    &kb_err);
  } else if (!base_.resources.keybindings.file_path.empty()) {
    keybindings_.LoadFromFile(base_.resources.keybindings.file_path, &kb_err);
  } else {
    keybindings_.ResetDefaults();
  }

  if (!is_reload) {
    if (!cli_use_theme_.empty()) {
      active_theme_selector_ = cli_use_theme_;
    } else if (s.theme.has_value() && !s.theme->empty()) {
      active_theme_selector_ = *s.theme;
    } else {
      active_theme_selector_ = "system";
    }
  } else if (cli_use_theme_.empty() && s.theme.has_value() &&
             !s.theme->empty()) {
    active_theme_selector_ = *s.theme;
  }

  std::string theme_diag;
  theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                          terminal_colors_, caps_.true_color, &theme_diag);
  transcript_.InvalidateAll();
  if (!kb_err.empty()) {
    status_message_ = kb_err;
  } else if (!theme_diag.empty() && !is_reload) {
    status_message_ = theme_diag;
  }
}

void TuiController::HandleTerminalColorReply(std::string_view raw_seq) {
  const auto parsed = ParseOscColorResponse(raw_seq);
  if (!parsed.has_value() || !parsed->rgb.has_value()) {
    return;
  }
  if (parsed->target == -1) {
    terminal_colors_.foreground = *parsed->rgb;
  } else if (parsed->target == -2) {
    terminal_colors_.background = *parsed->rgb;
  } else if (parsed->target >= 0 && parsed->target < 16) {
    pending_palette_[static_cast<std::size_t>(parsed->target)] = *parsed->rgb;
    bool all_present = true;
    for (const auto& slot : pending_palette_) {
      if (!slot.has_value()) {
        all_present = false;
        break;
      }
    }
    if (all_present) {
      terminal_colors_.palette.resize(16);
      for (std::size_t i = 0; i < 16; ++i) {
        terminal_colors_.palette[i] = pending_palette_[i].value_or(RgbColor{});
      }
    }
  }
  if (active_theme_selector_ == "system" ||
      active_theme_selector_.find('/') != std::string::npos) {
    theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                            terminal_colors_, caps_.true_color);
    transcript_.InvalidateAll();
    renderer_.RequestFullRedraw();
    Render();
  }
}

void TuiController::HandleRecordAppended(
    const pike::session::RecordAppended& payload) {
  if (std::holds_alternative<pike::session::UserPromptRecord>(payload.record)) {
    pending_prompt_.clear();
  } else if (std::holds_alternative<pike::session::UserBashRecord>(
                 payload.record)) {
    status_message_ = "shell command finished";
  } else if (std::holds_alternative<pike::session::CompactionBoundaryRecord>(
                 payload.record)) {
    status_message_ = "compaction boundary recorded";
  }
}

void TuiController::HandleRunFinished(
    const pike::session::RunFinished& payload) {
  host_.SetKeepAwake(false);
  interrupt_retries_ = 0;
  switch (payload.outcome) {
    case pike::session::RunOutcome::kCompleted:
      status_message_ = "ready";
      break;
    case pike::session::RunOutcome::kAborted:
      status_message_ = "aborted";
      if (!HasTrailingTerminalAssistantRecord(base_, "aborted")) {
        transcript_.AddNotice(TranscriptNotice{
            .kind = TranscriptNotice::Kind::kAborted,
            .body = payload.error_message,
        });
      }
      break;
    case pike::session::RunOutcome::kError:
      status_message_ = payload.error_code + ": " + payload.error_message;
      if (!HasTrailingTerminalAssistantRecord(base_, "error")) {
        transcript_.AddNotice(TranscriptNotice{
            .kind = TranscriptNotice::Kind::kError,
            .title = payload.error_code,
            .body = payload.error_message,
        });
      }
      break;
  }
  if (!exit_requested_) {
    host_.NotifyTurnComplete();
  }
}

void TuiController::HandleSessionReplaced(
    const pike::session::SessionReplaced& payload) {
  host_.SetKeepAwake(false);
  pending_prompt_.clear();
  interrupt_retries_ = 0;
  transcript_.ClearNotices();
  transcript_.InvalidateAll();
  renderer_.ClearSelection();
  renderer_.RequestFullRedraw();
  history_.SeedFromRecords(base_);
  ResetHistoryCursor(history_cursor_, history_);
  if (!payload.forked_editor_text.empty()) {
    editor_.SetText(payload.forked_editor_text, kEditorEnd);
  }
  OnLiveStateSessionChanged();
  if (payload.reason == "new") {
    status_message_ = "new session";
  } else if (payload.reason == "fork") {
    status_message_ = "forked session " + ShortSessionId(payload.session_id);
  } else if (payload.reason == "clone") {
    status_message_ = "cloned session " + ShortSessionId(payload.session_id);
  } else if (payload.reason == "import") {
    status_message_ = "imported session " + ShortSessionId(payload.session_id);
  } else {
    status_message_ = "session " + ShortSessionId(payload.session_id);
  }
}

void TuiController::OnEvent(const pike::session::ReadModelEvent& event) {
  if (const auto* base = std::get_if<pike::session::ReadModelBase>(&event)) {
    base_ = *base;
    host_.SetKeepAwake(base_.status == pike::session::SessionStatus::kRunning);
    OnLiveStateSessionChanged();
    Render();
    return;
  }

  const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
  if (patch == nullptr) {
    return;
  }

  if (const auto* finished =
          std::get_if<pike::session::RunFinished>(&patch->payload)) {
    if (!pending_prompt_.empty()) {
      transcript_.AddNotice(TranscriptNotice{
          .kind = TranscriptNotice::Kind::kInfo,
          .title = "",
          .body = pending_prompt_,
      });
      pending_prompt_.clear();
    }
    if (finished->outcome != pike::session::RunOutcome::kCompleted &&
        !base_.streaming_text.empty()) {
      transcript_.AddNotice(TranscriptNotice{
          .kind = TranscriptNotice::Kind::kPartialAssistant,
          .body = base_.streaming_text,
      });
    }
  }

  pike::session::ApplyReadModelPatchInPlace(base_, *patch);

  std::visit(
      [this](const auto& payload) {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, pike::session::RecordAppended>) {
          HandleRecordAppended(payload);
        } else if constexpr (std::is_same_v<T, pike::session::BranchSwitched>) {
          transcript_.ClearNotices();
          transcript_.InvalidateAll();
          renderer_.RequestFullRedraw();
          status_message_ =
              payload.active_cursor.empty()
                  ? "switched to root"
                  : "switched to " + ShortSessionId(payload.active_cursor);
        } else if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
          interrupt_retries_ = 0;
          pending_prompt_ = payload.prompt;
          status_message_ = "running";
          host_.SetKeepAwake(true);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::InterruptRequested>) {
          status_message_ = "stopping";
        } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
          HandleRunFinished(payload);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::SessionReplaced>) {
          HandleSessionReplaced(payload);
        } else if constexpr (std::is_same_v<T,
                                            pike::session::SessionExported>) {
          status_message_ =
              "exported " + payload.format + ": " + payload.output_path;
        } else if constexpr (std::is_same_v<T,
                                            pike::session::ResourcesReloaded>) {
          ApplySettingsAndResources(/*is_reload=*/true);
          renderer_.RequestFullRedraw();
          status_message_ =
              "reloaded resources (trust=" +
              std::string{payload.resources.project_trusted ? "trusted"
                                                            : "untrusted"} +
              ", context=" +
              std::to_string(payload.resources.context_files.size()) +
              ", skills=" + std::to_string(payload.resources.skills.size()) +
              ", prompts=" +
              std::to_string(payload.resources.prompt_templates.size()) + ")";
          if (pending_model_refresh_after_reload_) {
            pending_model_refresh_after_reload_ = false;
            RefreshModelsAsync();
          }
        } else if constexpr (std::is_same_v<T,
                                            pike::session::McpStateUpdated>) {
          if (!payload.status_message.empty()) {
            status_message_ = payload.status_message;
          }
          if (overlays_.Kind() == OverlayKind::kMcp) {
            overlays_.UpdateSelectorItems(BuildMcpItems());
          }
        } else if constexpr (std::is_same_v<
                                 T, pike::session::SessionSettingsChanged>) {
          if (payload.user_settings.has_value()) {
            ApplySettingsAndResources(/*is_reload=*/true);
            if (overlays_.Kind() == OverlayKind::kSettings) {
              overlays_.UpdateSelectorItems(BuildSettingsItems());
            }
          }
        } else if constexpr (std::is_same_v<T, pike::session::SessionClosed>) {
          host_.SetKeepAwake(false);
          status_message_ = "session closed";
        } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
          status_message_ = "tool " + payload.tool.tool_name + " running";
        } else if constexpr (
            std::is_same_v<T, pike::session::ToolCompleted> ||
            std::is_same_v<T, pike::session::UserBashOutputDelta> ||
            std::is_same_v<T, pike::session::QueuedPromptsChanged> ||
            std::is_same_v<T, pike::session::AssistantTextDelta> ||
            std::is_same_v<T, pike::session::AssistantReasoningDelta> ||
            std::is_same_v<T, pike::session::ToolOutputDelta> ||
            std::is_same_v<T, pike::session::ToolPhaseChanged> ||
            std::is_same_v<T, pike::session::RecoveryRetryScheduled> ||
            std::is_same_v<T, pike::session::RecoveryRetryCountdown> ||
            std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
            std::is_same_v<T, pike::session::CompactionStarted> ||
            std::is_same_v<T, pike::session::CompactionFinished>) {
          // Projected directly in `base_`.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled read model patch");
        }
      },
      patch->payload);

  OnLiveStateEvent(*patch);
  Render();
}

// ---- Input, Mouse & Editor Keys ------------------------------------------

void TuiController::HandleResize(int columns, int rows) {
  renderer_.SetSize(columns, rows);
  transcript_.InvalidateAll();
  Render();
}

void TuiController::HandleEof(int exit_code) { RequestExit(exit_code); }

void TuiController::HandleInputBytes(std::string_view bytes) {
  if (bytes.empty() || exit_requested_) {
    return;
  }
  const bool hold_esc = caps_.escape_timeout_ms > 0;
  const std::vector<InputEvent> events = input_parser_.Feed(bytes, hold_esc);
  for (const InputEvent& event : events) {
    HandleInputEvent(event);
    if (exit_requested_) {
      return;
    }
  }
  if (input_parser_.HasPendingEscape() && !esc_timer_pending_) {
    esc_timer_pending_ = true;
    (void)runtime_.Loop().ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{caps_.escape_timeout_ms},
        [this, alive = alive_]() {
          if (!*alive) {
            return;
          }
          esc_timer_pending_ = false;
          if (exit_requested_) {
            return;
          }
          for (const InputEvent& ev : input_parser_.FlushPendingEscape()) {
            HandleInputEvent(ev);
            if (exit_requested_ || !*alive) {
              return;
            }
          }
        });
  }
}

void TuiController::HandleInputEvent(const InputEvent& event) {
  if (event.key == Key::kTerminalColorReply) {
    HandleTerminalColorReply(event.text);
    return;
  }
  if (event.key == Key::kTerminalKeyboardProtocol) {
    if (const auto flags = ParseKittyKeyboardProtocolReply(event.text);
        flags.has_value()) {
      renderer_.OnKittyKeyboardProtocolReply(*flags);
      input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
    }
    return;
  }
  if (event.key == Key::kTerminalDeviceAttributes) {
    renderer_.OnDeviceAttributesReply();
    input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
    return;
  }
  if (event.key == Key::kTerminalColorScheme) {
    if (active_theme_selector_ == "system" &&
        !terminal_colors_.background.has_value()) {
      const ThemeAppearance hint = event.text == "light"
                                       ? ThemeAppearance::kLight
                                       : ThemeAppearance::kDark;
      theme_ = Theme::System(terminal_colors_, caps_.true_color, hint);
      transcript_.InvalidateAll();
      renderer_.RequestFullRedraw();
      Render();
    }
    return;
  }
  if (event.key == Key::kMouse) {
    HandleMouse(event.mouse);
    return;
  }
  OnKey(event);
}

void TuiController::HandleMouse(const MouseEvent& m) {
  if (renderer_.mode() != TuiMode::kFullscreen) {
    return;
  }
  if (m.kind == MouseEventKind::kWheel) {
    const int mult = m.alt ? 5 : 1;
    renderer_.ScrollBy(m.wheel_delta * renderer_.wheel_step() * mult);
    Render();
    return;
  }
  if (overlays_.IsModalOpen()) {
    return;
  }
  if (m.kind == MouseEventKind::kPress && m.button == 0) {
    renderer_.BeginSelection(m.x, m.y);
    Render();
  } else if (m.kind == MouseEventKind::kDrag && m.button == 0) {
    renderer_.UpdateSelection(m.x, m.y);
    Render();
  } else if (m.kind == MouseEventKind::kRelease && m.button == 0) {
    const auto selected = renderer_.FinishSelection();
    if (selected.has_value() && !selected->empty() &&
        renderer_.copy_on_select()) {
      auto copied = host_.CopyToClipboard(*selected, caps_);
      status_message_ = copied.has_value()
                            ? "copied selection (" +
                                  std::to_string(selected->size()) + " bytes)"
                            : ResultMessage(copied.error());
    }
    Render();
  }
}

bool TuiController::HandleFullscreenScrollKey(const InputEvent& event) {
  if (renderer_.mode() != TuiMode::kFullscreen) {
    return false;
  }
  if (keybindings_.Matches(event, "tui.altScreen.pageUp")) {
    renderer_.ScrollPage(-1);
  } else if (keybindings_.Matches(event, "tui.altScreen.pageDown")) {
    renderer_.ScrollPage(1);
  } else if (keybindings_.Matches(event, "tui.altScreen.top")) {
    renderer_.ScrollToTop();
  } else if (keybindings_.Matches(event, "tui.altScreen.bottom")) {
    renderer_.ScrollToBottom();
  } else {
    return false;
  }
  Render();
  return true;
}

bool TuiController::HandleAppShortcutKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "app.interrupt")) {
    if (base_.status == pike::session::SessionStatus::kRunning ||
        runtime_.Session().HasActiveWork()) {
      InterruptRun();
    } else if (renderer_.SelectedText().has_value()) {
      renderer_.ClearSelection();
      Render();
    }
    return true;
  }
  if (keybindings_.Matches(event, "app.thinking.cycle")) {
    CycleThinkingLevel();
    return true;
  }
  if (keybindings_.Matches(event, "app.model.cycleForward")) {
    CycleModel(+1);
    return true;
  }
  if (keybindings_.Matches(event, "app.model.cycleBackward")) {
    CycleModel(-1);
    return true;
  }
  if (keybindings_.Matches(event, "app.model.select")) {
    OpenModelSelector();
    return true;
  }
  if (keybindings_.Matches(event, "app.tools.expand")) {
    expand_tools_ = !expand_tools_;
    transcript_.InvalidateAll();
    renderer_.RequestFullRedraw();
    status_message_ =
        expand_tools_ ? "tool outputs expanded" : "tool outputs collapsed";
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "app.thinking.toggle")) {
    hide_thinking_ = !hide_thinking_;
    transcript_.InvalidateAll();
    renderer_.RequestFullRedraw();
    status_message_ =
        hide_thinking_ ? "thinking blocks hidden" : "thinking blocks shown";
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "app.editor.external")) {
    OpenExternalEditor();
    return true;
  }
  if (keybindings_.Matches(event, "app.message.copy")) {
    CopySelectionOrLastAssistant();
    return true;
  }
  if (keybindings_.Matches(event, "app.message.followUp")) {
    AdmitFollowUp();
    return true;
  }
  if (keybindings_.Matches(event, "app.message.dequeue")) {
    DequeuePromptsToEditor();
    return true;
  }
  if (keybindings_.Matches(event, "app.session.new")) {
    StartNewSession();
    return true;
  }
  if (keybindings_.Matches(event, "app.session.tree")) {
    OpenTreeSelector();
    return true;
  }
  if (keybindings_.Matches(event, "app.session.fork")) {
    OpenForkSelector();
    return true;
  }
  if (keybindings_.Matches(event, "app.session.resume")) {
    OpenSessionSelector(/*all_dirs=*/false);
    return true;
  }
  if (keybindings_.Matches(event, "app.exit")) {
    if (editor_.empty()) {
      RequestExit(0);
    } else {
      editor_.DeleteAtCursor();
      AfterEditorEdit();
    }
    return true;
  }
  return false;
}

void TuiController::HandleEditorKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "tui.input.submit")) {
    SubmitEditor();
    return;
  }
  if (keybindings_.Matches(event, "tui.input.newLine")) {
    editor_.InsertNewline();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.input.tab")) {
    RefreshCompletion(/*allow_exact=*/true);
    Render();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteCharBackward")) {
    editor_.Backspace();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteCharForward")) {
    editor_.DeleteAtCursor();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorLeft")) {
    editor_.MoveLeft();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorRight")) {
    editor_.MoveRight();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorLineStart")) {
    editor_.MoveHome();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorLineEnd")) {
    editor_.MoveEnd();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteToLineStart")) {
    editor_.EraseToLineStart();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteToLineEnd")) {
    editor_.EraseToLineEnd();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.deleteWordBackward")) {
    editor_.ErasePreviousWord();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorUp")) {
    if (editor_.AtFirstVisualLine(editor_wrap_width_)) {
      if (const auto recalled =
              HistoryPrevious(history_, history_cursor_, editor_.text());
          recalled.has_value()) {
        editor_.SetText(*recalled, kEditorEnd);
        Render();
      }
      return;
    }
    editor_.MoveUp(editor_wrap_width_);
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursorDown")) {
    if (editor_.AtLastVisualLine(editor_wrap_width_)) {
      if (const auto recalled =
              HistoryNext(history_, history_cursor_, editor_.text());
          recalled.has_value()) {
        editor_.SetText(*recalled, kEditorEnd);
        Render();
      }
      return;
    }
    editor_.MoveDown(editor_wrap_width_);
    AfterEditorEdit();
    return;
  }
  if (event.key == Key::kPaste) {
    editor_.InsertPaste(event.text);
    AfterEditorEdit();
    return;
  }
  if (event.key == Key::kText) {
    editor_.InsertText(event.text);
    AfterEditorEdit();
  }
}

void TuiController::OnKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "app.clear") || event.key == Key::kCtrlC) {
    if (base_.status == pike::session::SessionStatus::kRunning ||
        runtime_.Session().HasActiveWork()) {
      InterruptRun();
    } else if (overlays_.IsOpen()) {
      overlays_.Close();
      Render();
    } else if (!editor_.empty()) {
      ClearEditor();
      status_message_ = "input cleared";
      Render();
    } else {
      status_message_ = "Ctrl+D exits";
      Render();
    }
    return;
  }

  if (overlays_.IsOpen() &&
      overlays_.HandleKey(event, keybindings_, base_, *this)) {
    return;
  }
  if (HandleFullscreenScrollKey(event) || HandleAppShortcutKey(event)) {
    return;
  }
  HandleEditorKey(event);
}

void TuiController::AfterEditorEdit() {
  RefreshCompletion(/*allow_exact=*/false);
  Render();
}

void TuiController::ClearEditor() {
  editor_.Clear();
  editor_scroll_ = 0;
  ResetHistoryCursor(history_cursor_, history_);
  overlays_.CloseCompletion();
}

// ---- Clipboard, External Editor & Exit -----------------------------------

void TuiController::CopySelectionOrLastAssistant() {
  if (const auto sel = renderer_.SelectedText();
      sel.has_value() && !sel->empty()) {
    auto res = host_.CopyToClipboard(*sel, caps_);
    status_message_ =
        res.has_value()
            ? "copied selection (" + std::to_string(sel->size()) + " bytes)"
            : ResultMessage(res.error());
    Render();
    return;
  }
  CopyLastAssistantMessage();
}

void TuiController::CopyLastAssistantMessage() {
  const std::optional<std::string> last_text =
      pike::session::ExtractLastAssistantText(base_);
  if (!last_text.has_value()) {
    status_message_ = "no assistant message to copy";
    Render();
    return;
  }
  auto res = host_.CopyToClipboard(*last_text, caps_);
  status_message_ = res.has_value()
                        ? "copied last assistant message (" +
                              std::to_string(last_text->size()) + " bytes)"
                        : ResultMessage(res.error());
  Render();
}

void TuiController::OpenExternalEditor() {
  std::string editor_cmd;
  if (base_.resources.settings.external_editor.has_value() &&
      !base_.resources.settings.external_editor->empty()) {
    editor_cmd = *base_.resources.settings.external_editor;
  } else if (const char* visual = std::getenv("VISUAL");
             visual != nullptr && visual[0] != '\0') {
    editor_cmd = visual;
  } else if (const char* ed = std::getenv("EDITOR");
             ed != nullptr && ed[0] != '\0') {
    editor_cmd = ed;
  } else {
    status_message_ = "no external editor configured ($VISUAL / $EDITOR)";
    Render();
    return;
  }

  auto edited = host_.EditExternally(editor_cmd, editor_.ExpandedText());
  input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
  if (!edited.has_value()) {
    status_message_ = ResultMessage(edited.error());
  } else {
    editor_.SetText(std::move(*edited), kEditorEnd);
    status_message_ = "loaded prompt from external editor";
  }
  Render();
}

void TuiController::RequestExit(int code) {
  if (exit_requested_) return;
  exit_requested_ = true;
  exit_code_ = code;
  host_.SetKeepAwake(false);
  host_.RequestExit(code);
}

// ---- OverlayHost overrides -----------------------------------------------

void TuiController::OnSelectModel(const std::string& model) {
  SelectModel(model);
}

void TuiController::OnSelectThinking(pike::ai::ThinkingLevel level) {
  SetThinkingLevel(level);
}

void TuiController::OnApplyScopedModels(const std::vector<SelectorItem>& items,
                                        bool persist) {
  std::vector<pike::ai::ScopedModel> scoped;
  std::vector<std::string> patterns;
  for (const SelectorItem& item : items) {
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
    auto updated = runtime_.Session().Submit(pike::session::SessionCommand{
        pike::session::UpdateUserSettings{.patch = std::move(patch)}});
    status_message_ =
        updated.has_value()
            ? "saved " + std::to_string(patterns.size()) + " scoped model(s)"
            : ResultMessage(updated.error());
  } else {
    status_message_ =
        std::to_string(patterns.size()) + " scoped model(s) active";
  }
}

void TuiController::OnCycleSetting(const std::string& key) {
  CycleSettingItem(key);
}

void TuiController::OnSwitchBranch(const std::string& record_id) {
  auto res = runtime_.Session().Submit(pike::session::SessionCommand{
      pike::session::SwitchBranch{.record_id = record_id}});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
  }
  Render();
}

void TuiController::OnSetEntryLabel(const std::string& target_id,
                                    const std::optional<std::string>& label) {
  auto res = runtime_.Session().Submit(pike::session::SessionCommand{
      pike::session::SetEntryLabel{.target_id = target_id, .label = label}});
  status_message_ =
      res.has_value()
          ? (label.has_value() ? "label set: " + *label : "label cleared")
          : ResultMessage(res.error());
  OpenTreeSelector();
}

void TuiController::OnForkSession(const std::string& entry_id) {
  auto res = runtime_.Session().Submit(pike::session::SessionCommand{
      pike::session::ForkSession{.entry_id = entry_id, .at_entry = false}});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
    Render();
  }
}

void TuiController::OnSetProjectTrust(const std::string& action) {
  const pike::session::ProjectTrustAction parsed =
      ParseProjectTrustAction(action).value_or(
          pike::session::ProjectTrustAction::kTrust);
  auto res = runtime_.Session().Submit(pike::session::SessionCommand{
      pike::session::SetProjectTrust{.action = parsed}});
  if (!res.has_value()) {
    status_message_ = ResultMessage(res.error());
    Render();
  }
}

void TuiController::OnMcpSubcommand(const std::string& argument) {
  HandleMcpSubcommand(argument);
}

void TuiController::OnSessionSelected(const std::string& value) {
  if (value == "@new") {
    StartNewSession();
  } else if (value != base_.session_file && value != base_.session_id) {
    SwitchSession(value);
  } else {
    status_message_ = "session unchanged";
    Render();
  }
}

void TuiController::OnToggleSessionScope(bool all_dirs) {
  OpenSessionSelector(all_dirs);
  status_message_ = all_dirs ? "showing sessions from all dirs"
                             : "showing current-dir sessions";
  Render();
}

void TuiController::OnDeleteSession(const std::string& path, bool all_dirs) {
  auto del = pike::session::DeletePersistedSession(path);
  status_message_ =
      del.has_value() ? "deleted session" : ResultMessage(del.error());
  OpenSessionSelector(all_dirs);
}

void TuiController::OnAcceptCompletion(const CompletionRequest& request,
                                       const CompletionItem& item) {
  std::string text = editor_.text();
  const std::size_t begin = std::min(request.replace_begin, text.size());
  const std::size_t end =
      std::min(std::max(request.replace_end, begin), text.size());
  const std::string insert = request.kind == CompletionRequest::Kind::kFilePath
                                 ? "@" + item.insert
                                 : item.insert;
  text.replace(begin, end - begin, insert);
  editor_.SetText(std::move(text), begin + insert.size());
  RefreshCompletion(/*allow_exact=*/false);
  Render();
}

void TuiController::OnRefreshCompletion(bool allow_exact) {
  RefreshCompletion(allow_exact);
}

void TuiController::OnStatusMessage(std::string message) {
  status_message_ = std::move(message);
}

void TuiController::OnRequestRender() { Render(); }

}  // namespace pike::tui::detail
