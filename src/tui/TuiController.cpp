#include "TuiController.hpp"

#include "StartupHeader.hpp"
#include "pike/config/ProjectTrust.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {

std::string TrimAscii(std::string_view text) {
  return std::string{pike::TrimAscii(text)};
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

std::string ResultMessage(const pike::Error& error) {
  return std::string{pike::ErrorCodeName(error.code)} + ": " + error.message;
}

FullscreenExitOutput ParseExitOutput(std::string_view value) {
  return value == "resume_hint" ? FullscreenExitOutput::kResumeHint
                                : FullscreenExitOutput::kTranscript;
}

ScrollbarMode ParseScrollbarMode(std::string_view value) {
  if (value == "always") return ScrollbarMode::kAlways;
  if (value == "hidden") return ScrollbarMode::kNever;
  return ScrollbarMode::kAuto;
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
  if (arg == "deny_session") {
    return pike::session::ProjectTrustAction::kUntrustSessionOnly;
  }
  if (arg == "clear" || arg == "reset") {
    return pike::session::ProjectTrustAction::kClear;
  }
  return std::nullopt;
}

namespace {

constexpr pike::EventLoop::Milliseconds kDoublePressWindow{500};

std::string FirstLineOrError(std::string_view text,
                             std::string_view fallback = {}) {
  const std::size_t eol = text.find_first_of("\r\n");
  std::string line =
      TrimAscii(eol == std::string_view::npos ? text : text.substr(0, eol));
  if (!line.empty()) {
    return line;
  }
  const std::size_t fb_eol = fallback.find_first_of("\r\n");
  line = TrimAscii(
      fb_eol == std::string_view::npos ? fallback : fallback.substr(0, fb_eol));
  return line.empty() ? std::string{"Error"} : line;
}

TuiMode ParseTuiMode(std::string_view value) {
  return value == "regular" ? TuiMode::kRegular : TuiMode::kFullscreen;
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

TuiController::TuiController(pike::frontend::SessionChannel& channel,
                             DifferentialRenderer& renderer, TerminalPort& port,
                             const TuiOptions& options)
    : channel_(channel),
      renderer_(renderer),
      port_(port),
      cli_tui_mode_(options.tui_mode),
      cli_use_theme_(options.use_theme),
      open_resume_picker_(options.open_resume_picker),
      verbose_startup_(options.verbose),
      prompt_project_trust_on_startup_(options.prompt_project_trust_on_startup),
      has_cli_trust_override_(
          options.runtime.resources.project_trust_override.has_value()),
      session_trash_procs_(channel_.Loop()),
      render_scheduler_(RenderScheduler::Callbacks{
          .now = [this]() { return Now(); },
          .schedule_timer =
              [this](pike::EventLoop::Milliseconds delay,
                     pike::EventLoop::TimerCallback cb) {
                return channel_.Loop().ScheduleTimerAfter(delay, std::move(cb));
              },
          .cancel_timer =
              [this](pike::OpId id) { (void)channel_.Loop().CancelTimer(id); },
          .on_render = [this]() { RenderFrameNow(); },
      }) {
  if (!options.initial_prompt.empty()) {
    editor_.SetText(options.initial_prompt, kEditorEnd);
    ResetHistoryCursor(history_cursor_, history_);
  }
}

TuiController::~TuiController() {
  render_scheduler_.Cancel();
  OnLiveStateStop();
  lifetime_.Invalidate();
  CancelPendingSessionDeletes();
  CancelPendingProviderOps();
  CancelFlashTimer();
  CancelStatusTimer();
  if (esc_timer_id_ != 0) {
    (void)channel_.Loop().CancelTimer(esc_timer_id_);
    esc_timer_id_ = 0;
  }
  esc_timer_pending_ = false;
  StopTerminalProgressKeepalive();
  active_model_refresh_op_.Cancel();
}

bool TuiController::HasZeroReadyProviders() const noexcept {
  if (channel_.Models().Inference().IsMock() || base_.provider == "mock") {
    return false;
  }
  if (!base_.model.empty() || !channel_.Snapshot().model.empty()) {
    return false;
  }
  return !channel_.Models().Catalog().HasReadyProvider();
}

void TuiController::RefreshStartupHeader() {
  const pike::config::Settings& eff = EffectiveSettings();
  const int width = renderer_.columns();
  const bool reserve_scrollbar = renderer_.mode() == TuiMode::kRegular ||
                                 (renderer_.mode() == TuiMode::kFullscreen &&
                                  eff.tui.fullscreen_scrollbar == "always");
  const int content_w = reserve_scrollbar ? std::max(1, width - 1) : width;
  const std::vector<pike::ai::ScopedModel> scoped_models =
      channel_.Models().Catalog().ScopedModels();
  const StartupHeaderOptions header_opts{
      .verbose = verbose_startup_,
      .expanded = expand_tools_,
      .output_pad = static_cast<int>(eff.tui.output_pad),
      .startup_diagnostics = &channel_.StartupDiagnostics(),
      .scoped_models = &scoped_models,
      .no_ready_providers = HasZeroReadyProviders(),
  };
  transcript_.SetStartupHeaderLines(RenderStartupHeaderLines(
      base_, keybindings_, theme_, content_w, header_opts));
}

void TuiController::Start() {
  render_scheduler_.Reset();
  lifetime_.Reset(this);
  StopTerminalProgressKeepalive();
  resting_program_status_ = ProgramStatus{.state = ProgramStatusState::kIdle};
  last_program_status_report_.reset();
  oauth_blocked_server_.reset();
  oauth_blocked_message_.reset();
  last_ctrl_c_at_.reset();
  last_escape_at_.reset();
  esc_timer_pending_ = false;
  esc_timer_id_ = 0;

  ClearStatus();
  ClearPendingImages();
  clipboard_read_in_flight_ = false;
  ++clipboard_paste_generation_;
  base_ = channel_.Snapshot();
  history_.SeedFromRecords(base_);
  ResetHistoryCursor(history_cursor_, history_);
  ApplySettingsAndResources(/*is_reload=*/false);
  OnLiveStateStart();
  renderer_.Start();
  input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
  UpdateWindowTitle();
  UpdateProgramStatus();
  SyncTerminalProgress();

  // Query terminal colors for `system` theme (non-blocking; replies arrive
  // through stdin and update the theme live if supported by the terminal).
  if (active_theme_selector_.empty() || active_theme_selector_ == "system" ||
      active_theme_selector_.find('/') != std::string::npos) {
    renderer_.WriteRaw(TerminalColorQuerySequence());
  }

  subscription_ = channel_.Subscribe(
      [this, ignore_initial_base =
                 true](const pike::session::ReadModelEvent& event) mutable {
        if (ignore_initial_base) {
          ignore_initial_base = false;
          if (std::holds_alternative<pike::session::ReadModelBase>(event)) {
            return;
          }
        }
        OnEvent(event);
      });
  catalog_subscription_ = channel_.Models().Catalog().SubscribeUpdated(
      [this]() { OnCatalogUpdated(); });

  bool should_prompt_trust = prompt_project_trust_on_startup_;
  if (!should_prompt_trust && !has_cli_trust_override_ &&
      !base_.resources.config_dir.empty() &&
      base_.resources.has_trust_requiring_resources &&
      !base_.resources.project_trusted &&
      base_.resources.settings.default_project_trust ==
          pike::config::DefaultProjectTrust::kAsk) {
    const pike::config::ProjectTrustStore store{base_.resources.config_dir};
    const auto saved = store.GetEntry(base_.cwd);
    if (!saved.has_value()) {
      SetPersistentStatus(ResultMessage(saved.error()));
    } else if (!saved->has_value()) {
      should_prompt_trust = true;
    }
  }

  if (should_prompt_trust) {
    OpenTrustSelector();
  } else if (open_resume_picker_) {
    OpenSessionSelector(/*all_dirs=*/false);
  } else {
    if (status_message_.empty() && HasZeroReadyProviders()) {
      SetPersistentStatus(
          "No providers configured — run /provider to connect a preset or "
          "custom gateway",
          StatusKind::kNoReadyProviders);
    }
    Render();
  }
}

void TuiController::Stop() {
  render_scheduler_.FlushIfDirty();
  render_scheduler_.Cancel();
  lifetime_.Invalidate();
  OnLiveStateStop();
  CancelPendingSessionDeletes();
  CancelPendingProviderOps();
  CancelFlashTimer();
  CancelStatusTimer();
  if (esc_timer_id_ != 0) {
    (void)channel_.Loop().CancelTimer(esc_timer_id_);
    esc_timer_id_ = 0;
  }
  esc_timer_pending_ = false;
  StopTerminalProgressKeepalive();
  pending_model_refresh_after_reload_ = false;
  clipboard_read_in_flight_ = false;
  ++clipboard_paste_generation_;
  active_model_refresh_op_.Cancel();
  port_.SetKeepAwake(false);
  catalog_subscription_ = {};
  subscription_ = {};
  renderer_.viewport().ResetInteraction();
  last_left_click_.reset();
  left_press_.Reset();
  prompt_jump_cursor_.reset();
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
  SetPersistentStatus("MCP OAuth required for '" + std::string{server_name} +
                          "': " + std::string{url},
                      StatusKind::kOAuthRequired);
  oauth_blocked_server_ = std::string{server_name};
  oauth_blocked_message_ = "MCP OAuth (" + std::string{server_name} + ")";
  UpdateProgramStatus();
  Render();
}

const pike::config::Settings& TuiController::EffectiveSettings()
    const noexcept {
  return base_.resources.config_dir.empty() ? local_settings_
                                            : base_.resources.settings;
}

ThemeAppearance TuiController::CurrentTerminalAppearance() const noexcept {
  if (terminal_colors_.background.has_value()) {
    return DetectTerminalAppearance(*terminal_colors_.background,
                                    terminal_colors_.foreground);
  }
  return terminal_appearance_hint_.value_or(ThemeAppearance::kDark);
}

void TuiController::ApplySettingsAndResources(bool is_reload) {
  local_settings_ = base_.resources.settings;
  const pike::config::Settings& s = EffectiveSettings();
  caps_ = DetectTerminalCapabilities(s);
  renderer_.SetCapabilities(caps_);
  if (is_reload ||
      caps_.program_status_override != ProgramStatusOverride::kAuto) {
    renderer_.SetProgramStatusOverride(caps_.program_status_override);
  }
  renderer_.SetExitOutput(ParseExitOutput(s.tui.fullscreen_exit_output));
  FullscreenViewport& viewport = renderer_.viewport();
  viewport.SetScrollbarMode(ParseScrollbarMode(s.tui.fullscreen_scrollbar));
  viewport.SetCopyOnSelect(s.tui.fullscreen_copy_on_select);
  viewport.SetWheelScrollLines(
      ParseWheelScrollLines(s.tui.fullscreen_wheel_scroll_lines));
  overlays_.SetAutocompleteMaxVisible(static_cast<int>(
      std::clamp<std::uint32_t>(s.tui.autocomplete_max_visible, 1u, 100u)));

  if (!is_reload) {
    hide_thinking_ = s.tui.hide_thinking_block;
    const std::string mode_str =
        !cli_tui_mode_.empty() ? cli_tui_mode_ : s.tui.mode;
    renderer_.SetMode(ParseTuiMode(mode_str));
  } else {
    SyncTerminalProgress();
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
    } else if (s.tui.theme.has_value() && !s.tui.theme->empty()) {
      active_theme_selector_ = *s.tui.theme;
    } else {
      active_theme_selector_ = "system";
    }
  } else if (cli_use_theme_.empty() && s.tui.theme.has_value() &&
             !s.tui.theme->empty()) {
    active_theme_selector_ = *s.tui.theme;
  }

  std::string theme_diag;
  theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                          terminal_colors_, caps_.true_color, &theme_diag,
                          terminal_appearance_hint_);
  transcript_.InvalidateAll();
  RefreshStartupHeader();
  if (!kb_err.empty()) {
    SetPersistentStatus(kb_err);
  } else if (!theme_diag.empty() && !is_reload) {
    SetPersistentStatus(theme_diag);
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
                            terminal_colors_, caps_.true_color, nullptr,
                            terminal_appearance_hint_);
    transcript_.InvalidateAll();
    RefreshStartupHeader();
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
    SetTransientStatus("shell command finished");
  } else if (std::holds_alternative<pike::session::CompactionBoundaryRecord>(
                 payload.record)) {
    SetTransientStatus("compaction boundary recorded");
    SyncTerminalProgress();
    UpdateProgramStatus();
  } else if (std::holds_alternative<pike::session::SessionInfoRecord>(
                 payload.record)) {
    UpdateWindowTitle();
    UpdateProgramStatus();
  }
}

void TuiController::HandleRunFinished(
    const pike::session::RunFinished& payload) {
  port_.SetKeepAwake(false);
  interrupt_retries_ = 0;
  switch (payload.outcome) {
    case pike::session::RunOutcome::kCompleted:
      ClearStatus();
      resting_program_status_ =
          ProgramStatus{.state = ProgramStatusState::kDone};
      break;
    case pike::session::RunOutcome::kAborted:
      SetTransientStatus("aborted");
      resting_program_status_ =
          ProgramStatus{.state = ProgramStatusState::kIdle};
      if (!HasTrailingTerminalAssistantRecord(base_, "aborted")) {
        transcript_.AddNotice(TranscriptNotice{
            .kind = TranscriptNotice::Kind::kAborted,
            .body = payload.error_message,
        });
      }
      break;
    case pike::session::RunOutcome::kError:
      SetPersistentStatus(payload.error_code + ": " + payload.error_message);
      resting_program_status_ = ProgramStatus{
          .state = ProgramStatusState::kError,
          .message =
              FirstLineOrError(payload.error_message, payload.error_code),
      };
      if (!HasTrailingTerminalAssistantRecord(base_, "error")) {
        transcript_.AddNotice(TranscriptNotice{
            .kind = TranscriptNotice::Kind::kError,
            .title = payload.error_code,
            .body = payload.error_message,
        });
      }
      break;
  }
  SyncTerminalProgress();
  UpdateProgramStatus();
  if (!exit_requested_) {
    port_.NotifyTurnComplete();
  }
}

void TuiController::HandleSessionReplaced(
    const pike::session::SessionReplaced& payload) {
  port_.SetKeepAwake(false);
  pending_prompt_.clear();
  ClearPendingImages();
  clipboard_read_in_flight_ = false;
  ++clipboard_paste_generation_;
  interrupt_retries_ = 0;
  ClearOAuthBlocked();
  resting_program_status_ = ProgramStatus{.state = ProgramStatusState::kIdle};
  CancelFlashTimer();
  last_ctrl_c_at_.reset();
  last_escape_at_.reset();
  jump_mode_ = JumpMode::kNone;
  last_left_click_.reset();
  left_press_.Reset();
  prompt_jump_cursor_.reset();
  transcript_.ClearNotices();
  transcript_.ClearRecordOverrides();
  transcript_.InvalidateAll();
  RefreshStartupHeader();
  renderer_.viewport().ResetInteraction();
  renderer_.RequestFullRedraw();
  history_.SeedFromRecords(base_);
  ResetHistoryCursor(history_cursor_, history_);
  if (!payload.forked_editor_text.empty()) {
    editor_.SetText(payload.forked_editor_text, kEditorEnd);
  }
  OnLiveStateSessionChanged();
  if (payload.reason == "new") {
    SetTransientStatus("new session");
  } else if (payload.reason == "fork") {
    SetTransientStatus("forked session " + ShortSessionId(payload.session_id));
  } else if (payload.reason == "clone") {
    SetTransientStatus("cloned session " + ShortSessionId(payload.session_id));
  } else if (payload.reason == "import") {
    SetTransientStatus("imported session " +
                       ShortSessionId(payload.session_id));
  } else {
    SetTransientStatus("session " + ShortSessionId(payload.session_id));
  }
  UpdateWindowTitle();
  SyncTerminalProgress();
  UpdateProgramStatus();
}

void TuiController::HandleSessionSettingsChanged(
    const pike::session::SessionSettingsChanged& payload) {
  if (payload.model.has_value() || payload.provider.has_value()) {
    RefreshStartupHeader();
  }
  if (payload.user_settings.has_value()) {
    hide_thinking_ = payload.user_settings->tui.hide_thinking_block;
    ApplySettingsAndResources(/*is_reload=*/true);
    if (overlays_.Kind() == OverlayKind::kSettings) {
      const pike::config::Settings& eff = EffectiveSettings();
      overlays_.RefreshSettingsOverlay(BuildSettingsItems(),
                                       eff.tui.model_thinking_levels,
                                       eff.default_thinking.value_or("off"));
    }
  }
}

void TuiController::HandleMcpStateUpdated(
    const pike::session::McpStateUpdated& payload) {
  if (!payload.status_message.empty()) {
    SetTransientStatus(payload.status_message);
  }
  if (oauth_blocked_server_.has_value()) {
    const bool still_needs_auth =
        std::any_of(base_.mcp_servers.begin(), base_.mcp_servers.end(),
                    [this](const pike::session::ReadMcpServer& srv) {
                      return srv.name == *oauth_blocked_server_ &&
                             srv.state == "needs-auth";
                    });
    if (!still_needs_auth) {
      ClearOAuthBlocked();
      UpdateProgramStatus();
    }
  }
  if (overlays_.Kind() == OverlayKind::kMcp) {
    overlays_.RefreshMcpOverlay(base_.mcp_servers);
  }
  RefreshStartupHeader();
}

void TuiController::HandleCompactionFinished(
    const pike::session::CompactionFinished& payload) {
  if (base_.status != pike::session::SessionStatus::kRunning) {
    if (payload.aborted) {
      resting_program_status_ =
          ProgramStatus{.state = ProgramStatusState::kIdle};
    } else if (payload.reason == "manual") {
      if (!payload.success || !payload.error_message.empty()) {
        resting_program_status_ = ProgramStatus{
            .state = ProgramStatusState::kError,
            .message = FirstLineOrError(payload.error_message),
        };
      } else {
        resting_program_status_ =
            ProgramStatus{.state = ProgramStatusState::kDone};
      }
    }
  }
  SyncTerminalProgress();
  UpdateProgramStatus();
}

void TuiController::OnEvent(const pike::session::ReadModelEvent& event) {
  if (const auto* base = std::get_if<pike::session::ReadModelBase>(&event)) {
    base_ = *base;
    port_.SetKeepAwake(base_.status == pike::session::SessionStatus::kRunning);
    OnLiveStateSessionChanged();
    RefreshStartupHeader();
    UpdateWindowTitle();
    SyncTerminalProgress();
    UpdateProgramStatus();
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

  const bool coalesced_patch = std::visit(
      [this](const auto& payload) -> bool {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, pike::session::RecordAppended>) {
          HandleRecordAppended(payload);
          return false;
        } else if constexpr (std::is_same_v<T, pike::session::BranchSwitched>) {
          ClearOAuthBlocked();
          renderer_.viewport().CloseSearch();
          transcript_.ClearNotices();
          transcript_.ClearRecordOverrides();
          transcript_.InvalidateAll();
          renderer_.RequestFullRedraw();
          SetTransientStatus(payload.active_cursor.empty()
                                 ? "switched to root"
                                 : "switched to " +
                                       ShortSessionId(payload.active_cursor));
          UpdateProgramStatus();
          return false;
        } else if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
          interrupt_retries_ = 0;
          ClearOAuthBlocked();
          if (payload.synthetic) {
            pending_prompt_.clear();
            SetTransientStatus("background job wakeup");
          } else {
            pending_prompt_ = payload.prompt;
            ClearStatus();
          }
          port_.SetKeepAwake(true);
          SyncTerminalProgress();
          UpdateProgramStatus();
          return false;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::InterruptRequested>) {
          ClearTransientStatus();
          return false;
        } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
          HandleRunFinished(payload);
          return false;
        } else if constexpr (std::is_same_v<T,
                                            pike::session::SessionReplaced>) {
          HandleSessionReplaced(payload);
          return false;
        } else if constexpr (std::is_same_v<T,
                                            pike::session::SessionExported>) {
          SetTransientStatus("exported " + payload.format + ": " +
                             payload.output_path);
          return false;
        } else if constexpr (std::is_same_v<T,
                                            pike::session::ResourcesReloaded>) {
          ApplySettingsAndResources(/*is_reload=*/true);
          renderer_.RequestFullRedraw();
          SetTransientStatus(
              "reloaded resources (trust=" +
              std::string{payload.resources.project_trusted ? "trusted"
                                                            : "untrusted"} +
              ", context=" +
              std::to_string(payload.resources.context_files.size()) +
              ", skills=" + std::to_string(payload.resources.skills.size()) +
              ", prompts=" +
              std::to_string(payload.resources.prompt_templates.size()) + ")");
          if (pending_model_refresh_after_reload_) {
            pending_model_refresh_after_reload_ = false;
            RefreshModelsAsync();
          }
          return false;
        } else if constexpr (std::is_same_v<T,
                                            pike::session::McpStateUpdated>) {
          HandleMcpStateUpdated(payload);
          return false;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::SessionSettingsChanged>) {
          HandleSessionSettingsChanged(payload);
          return false;
        } else if constexpr (std::is_same_v<T, pike::session::SessionClosed>) {
          port_.SetKeepAwake(false);
          ClearOAuthBlocked();
          resting_program_status_ =
              ProgramStatus{.state = ProgramStatusState::kIdle};
          SetPersistentStatus("session closed");
          SyncTerminalProgress();
          UpdateProgramStatus();
          return false;
        } else if constexpr (std::is_same_v<T,
                                            pike::session::CompactionStarted>) {
          SyncTerminalProgress();
          UpdateProgramStatus();
          return false;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionFinished>) {
          HandleCompactionFinished(payload);
          return false;
        } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
          SetTransientStatus("tool " + payload.tool.tool_name + " running");
          return false;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BackgroundJobStarted>) {
          SetTransientStatus("background job " + payload.job.job_id +
                             " running");
          return false;
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BackgroundJobFinished>) {
          SetTransientStatus(
              "background job " + payload.job.job_id +
              (payload.job.stopped_by_request ? " stopped" : " finished"));
          return false;
        } else if constexpr (
            std::is_same_v<T, pike::session::AssistantTextDelta> ||
            std::is_same_v<T, pike::session::AssistantReasoningDelta> ||
            std::is_same_v<T, pike::session::ToolOutputDelta> ||
            std::is_same_v<T, pike::session::ToolProgressUpdated> ||
            std::is_same_v<T, pike::session::ToolPhaseChanged> ||
            std::is_same_v<T, pike::session::UserBashOutputDelta> ||
            std::is_same_v<T, pike::session::RecoveryRetryCountdown>) {
          // High-frequency streaming updates coalesce on the 16 ms cadence.
          return true;
        } else if constexpr (
            std::is_same_v<T, pike::session::ToolCompleted> ||
            std::is_same_v<T, pike::session::UserBashFinished> ||
            std::is_same_v<T, pike::session::QueuedPromptsChanged> ||
            std::is_same_v<T, pike::session::RecoveryRetryScheduled> ||
            std::is_same_v<T, pike::session::RecoveryRetryStarted>) {
          // Projected directly in `base_`, rendered immediately.
          return false;
        } else {
          static_assert(false, "unhandled read model patch");
        }
      },
      patch->payload);

  OnLiveStateEvent(*patch);
  if (coalesced_patch) {
    RequestCoalescedRender();
  } else {
    Render();
  }
}

// ---- Input, Mouse & Editor Keys ------------------------------------------

void TuiController::HandleResize(int columns, int rows) {
  renderer_.SetSize(columns, rows);
  transcript_.InvalidateAll();
  RefreshStartupHeader();
  RequestResizeRender();
}

void TuiController::HandleSuspendSignal() {
  if (suspending_) {
    return;
  }
  suspending_ = true;
  render_scheduler_.FlushIfDirty();
  render_scheduler_.Cancel();
  renderer_.Suspend();
  port_.SuspendProcess();
  suspending_ = false;
  if (exit_requested_) {
    return;
  }
  ResumeFromTerminalHandoff();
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
    const auto weak = lifetime_.Weak();
    esc_timer_id_ = channel_.Loop().ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{caps_.escape_timeout_ms}, [weak]() {
          TuiController* self = weak.Get();
          if (self == nullptr) {
            return;
          }
          self->esc_timer_pending_ = false;
          self->esc_timer_id_ = 0;
          if (self->exit_requested_) {
            return;
          }
          for (const InputEvent& ev :
               self->input_parser_.FlushPendingEscape()) {
            self->HandleInputEvent(ev);
            if (!weak.Alive() || self->exit_requested_) {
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
  if (event.key == Key::kTerminalProgramStatusReply) {
    renderer_.OnProgramStatusReply();
    return;
  }
  if (event.key == Key::kTerminalColorScheme) {
    const ThemeAppearance hint = event.text == "light" ? ThemeAppearance::kLight
                                                       : ThemeAppearance::kDark;
    terminal_appearance_hint_ = hint;
    if ((active_theme_selector_ == "system" ||
         active_theme_selector_.find('/') != std::string::npos) &&
        !terminal_colors_.background.has_value()) {
      theme_ = Theme::Resolve(active_theme_selector_, base_.resources.themes,
                              terminal_colors_, caps_.true_color, nullptr,
                              terminal_appearance_hint_);
      transcript_.InvalidateAll();
      RefreshStartupHeader();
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

bool TuiController::HandleHistoryNavigationKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "tui.editor.history_previous")) {
    overlays_.CloseCompletion();
    if (const auto recalled =
            HistoryPrevious(history_, history_cursor_, editor_.text());
        recalled.has_value()) {
      editor_.SetText(*recalled, kEditorEnd);
    }
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "tui.editor.history_next")) {
    overlays_.CloseCompletion();
    if (const auto recalled =
            HistoryNext(history_, history_cursor_, editor_.text());
        recalled.has_value()) {
      editor_.SetText(*recalled, kEditorEnd);
    }
    Render();
    return true;
  }
  return false;
}

bool TuiController::HandleAppShortcutKey(const InputEvent& event) {
  if (keybindings_.Matches(event, "app.interrupt")) {
    HandleEscape();
    return true;
  }
  if (keybindings_.Matches(event, "app.suspend")) {
    HandleSuspendSignal();
    return true;
  }
  if (keybindings_.Matches(event, "app.thinking.cycle")) {
    CycleThinkingLevel();
    return true;
  }
  if (keybindings_.Matches(event, "app.model.cycle_forward")) {
    CycleModel(+1);
    return true;
  }
  if (keybindings_.Matches(event, "app.model.cycle_backward")) {
    CycleModel(-1);
    return true;
  }
  if (keybindings_.Matches(event, "app.model.select")) {
    OpenModelSelector();
    return true;
  }
  if (keybindings_.Matches(event, "app.tools.expand")) {
    expand_tools_ = !expand_tools_;
    transcript_.ClearToolOverrides();
    transcript_.InvalidateAll();
    RefreshStartupHeader();
    renderer_.RequestFullRedraw();
    SetTransientStatus(expand_tools_ ? "tool outputs expanded"
                                     : "tool outputs collapsed");
    Render();
    return true;
  }
  if (keybindings_.Matches(event, "app.thinking.toggle")) {
    hide_thinking_ = !hide_thinking_;
    transcript_.ClearThinkingOverrides();
    transcript_.InvalidateAll();
    renderer_.RequestFullRedraw();
    SetTransientStatus(hide_thinking_ ? "thinking blocks hidden"
                                      : "thinking blocks shown");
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
  if (keybindings_.Matches(event, "app.message.follow_up")) {
    AdmitFollowUp();
    return true;
  }
  if (keybindings_.Matches(event, "app.message.dequeue")) {
    DequeuePromptsToEditor();
    return true;
  }
  if (keybindings_.Matches(event, "app.clipboard.paste_image")) {
    StartClipboardPaste();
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
    if (editor_.empty() && pending_images_.empty()) {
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
  if (keybindings_.Matches(event, "tui.input.new_line")) {
    editor_.InsertNewline();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.input.tab")) {
    RefreshCompletion(/*allow_exact=*/true);
    Render();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.delete_char_backward")) {
    if (editor_.empty() && !pending_images_.empty()) {
      PopPendingImage();
      SetTransientStatus(pending_images_.empty()
                             ? "removed draft image"
                             : "removed draft image (" +
                                   std::to_string(pending_images_.size()) +
                                   " remaining)");
      Render();
      return;
    }
    editor_.Backspace();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.delete_char_forward")) {
    editor_.DeleteAtCursor();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursor_left")) {
    editor_.MoveLeft();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursor_right")) {
    editor_.MoveRight();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursor_word_left")) {
    editor_.MoveWordLeft();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursor_word_right")) {
    editor_.MoveWordRight();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursor_line_start")) {
    editor_.MoveHome();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursor_line_end")) {
    editor_.MoveEnd();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.delete_to_line_start")) {
    editor_.EraseToLineStart();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.delete_to_line_end")) {
    editor_.EraseToLineEnd();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.delete_word_backward")) {
    editor_.ErasePreviousWord();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.delete_word_forward")) {
    editor_.EraseNextWord();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.yank")) {
    editor_.Yank();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.yank_pop")) {
    editor_.YankPop();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.undo")) {
    editor_.Undo();
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.jump_forward")) {
    overlays_.CloseCompletion();
    jump_mode_ = JumpMode::kForward;
    Render();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.jump_backward")) {
    overlays_.CloseCompletion();
    jump_mode_ = JumpMode::kBackward;
    Render();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.page_up")) {
    editor_.MovePageUp(editor_wrap_width_,
                       EditorVisibleLineCap(renderer_.rows()));
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.page_down")) {
    editor_.MovePageDown(editor_wrap_width_,
                         EditorVisibleLineCap(renderer_.rows()));
    AfterEditorEdit();
    return;
  }
  if (keybindings_.Matches(event, "tui.editor.cursor_up")) {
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
  if (keybindings_.Matches(event, "tui.editor.cursor_down")) {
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
  if (overlays_.IsModalOpen()) {
    jump_mode_ = JumpMode::kNone;
  } else if (jump_mode_ != JumpMode::kNone) {
    const JumpMode mode = jump_mode_;
    jump_mode_ = JumpMode::kNone;
    last_ctrl_c_at_.reset();
    last_escape_at_.reset();
    if (event.key == Key::kText && !event.ctrl && !event.alt && !event.super &&
        !event.text.empty()) {
      const std::size_t cp_end = NextCodepoint(event.text, 0);
      const std::string_view target{event.text.data(), cp_end};
      if (mode == JumpMode::kForward) {
        editor_.JumpForward(target);
      } else {
        editor_.JumpBackward(target);
      }
      if (cp_end < event.text.size()) {
        editor_.InsertText(std::string_view{event.text}.substr(cp_end));
      }
      AfterEditorEdit();
      return;
    }
    Render();
    return;
  }

  if (!overlays_.IsModalOpen() &&
      keybindings_.Matches(event, "tui.input.copy")) {
    if (const auto sel = renderer_.viewport().SelectedText();
        sel.has_value() && !sel->empty()) {
      last_ctrl_c_at_.reset();
      last_escape_at_.reset();
      auto res = CopyToClipboard(*sel);
      renderer_.viewport().ClearSelection();
      ReportActionStatus(
          res, "copied selection (" + std::to_string(sel->size()) + " bytes)");
      Render();
      return;
    }
  }

  const bool is_clear =
      keybindings_.Matches(event, "app.clear") || event.key == Key::kCtrlC;
  bool cleared_ctrl_c_hint = false;
  if (!is_clear && last_ctrl_c_at_.has_value()) {
    last_ctrl_c_at_.reset();
    if (status_kind_ == StatusKind::kTransient && !status_message_.empty()) {
      ClearTransientStatus();
      cleared_ctrl_c_hint = true;
    }
  }
  const std::uint64_t render_before = render_generation_;
  DispatchKey(event);
  if (cleared_ctrl_c_hint && !exit_requested_ &&
      render_generation_ == render_before) {
    Render();
  }
}

void TuiController::DispatchKey(const InputEvent& event) {
  const bool is_clear =
      keybindings_.Matches(event, "app.clear") || event.key == Key::kCtrlC;
  if (is_clear && overlays_.IsModalOpen() &&
      base_.status != pike::session::SessionStatus::kRunning &&
      !HasActiveSpinnerWork()) {
    if (overlays_.HandleKey(event, keybindings_, base_, *this)) {
      last_escape_at_.reset();
      last_ctrl_c_at_.reset();
      return;
    }
  }
  if (is_clear) {
    last_escape_at_.reset();
    HandleCtrlC();
    return;
  }

  if (overlays_.IsOpen() &&
      overlays_.HandleKey(event, keybindings_, base_, *this)) {
    last_escape_at_.reset();
    return;
  }
  if (!keybindings_.Matches(event, "app.interrupt")) {
    last_escape_at_.reset();
  }
  if (HandleFullscreenScrollKey(event) || HandleHistoryNavigationKey(event) ||
      HandleAppShortcutKey(event)) {
    return;
  }
  HandleEditorKey(event);
}

void TuiController::AfterEditorEdit() {
  ClearTransientStatus();
  RefreshCompletion(/*allow_exact=*/false);
  Render();
}

void TuiController::ClearEditor() {
  jump_mode_ = JumpMode::kNone;
  editor_.Clear();
  ClearPendingImages();
  editor_scroll_ = 0;
  ResetHistoryCursor(history_cursor_, history_);
  overlays_.CloseCompletion();
}

void TuiController::AppendPendingImage(pike::ai::ImageBlock block,
                                       PendingImageMeta meta) {
  pending_images_.push_back(std::move(block));
  pending_image_meta_.push_back(meta);
}

void TuiController::PopPendingImage() {
  if (!pending_images_.empty()) {
    pending_images_.pop_back();
  }
  if (!pending_image_meta_.empty()) {
    pending_image_meta_.pop_back();
  }
}

void TuiController::ClearPendingImages() noexcept {
  pending_images_.clear();
  pending_image_meta_.clear();
}

void TuiController::StartClipboardPaste() {
  const bool closed_completion = overlays_.IsCompletionOpen();
  overlays_.CloseCompletion();
  if (clipboard_read_in_flight_) {
    if (closed_completion) {
      Render();
    }
    return;
  }

  clipboard_read_in_flight_ = true;
  const std::uint64_t generation = clipboard_paste_generation_;
  const auto weak = lifetime_.Weak();
  port_.ReadClipboardAsync([weak, generation](ClipboardPaste result) {
    TuiController* self = weak.Get();
    if (self == nullptr || self->exit_requested_ ||
        generation != self->clipboard_paste_generation_) {
      return;
    }
    self->clipboard_read_in_flight_ = false;
    self->HandleClipboardReadResult(std::move(result));
  });
  if (closed_completion && clipboard_read_in_flight_) {
    Render();
  }
}

void TuiController::HandleClipboardReadResult(ClipboardPaste result) {
  const pike::config::Settings& eff = EffectiveSettings();
  switch (result.kind) {
    case ClipboardPaste::Kind::kImage: {
      if (eff.tui.images.block_images) {
        SetPersistentStatus(
            "clipboard image blocked by settings "
            "(tui.images.block_images=true)");
        Render();
        return;
      }
      const std::span<const std::uint8_t> bytes{result.bytes};
      const std::optional<std::string> detected_mime =
          pike::DetectSupportedImageMimeType(bytes);
      if (!detected_mime.has_value()) {
        SetPersistentStatus("clipboard image format is unsupported or invalid");
        Render();
        return;
      }
      const std::optional<pike::ImageDimensions> dims =
          pike::ParseImageDimensions(bytes, *detected_mime);
      pike::ai::ImageBlock block{
          .data = pike::Base64Encode(bytes),
          .mime_type = *detected_mime,
      };
      const PendingImageMeta meta{
          .width = dims.has_value() ? dims->width : 0,
          .height = dims.has_value() ? dims->height : 0,
          .byte_size = bytes.size(),
      };
      AppendPendingImage(std::move(block), meta);
      const std::string read_note = pike::FormatImageReadNote(
          *detected_mime, dims, bytes.size(), eff.tui.images.auto_resize);
      std::string attached_msg = "attached image #" +
                                 std::to_string(pending_images_.size()) + " (" +
                                 *detected_mime + ")";
      if (const std::size_t nl = read_note.find('\n');
          nl != std::string::npos && nl + 1 < read_note.size()) {
        attached_msg += " " + read_note.substr(nl + 1);
      }
      SetTransientStatus(std::move(attached_msg));
      Render();
      return;
    }
    case ClipboardPaste::Kind::kText: {
      if (result.text.empty()) {
        SetTransientStatus("clipboard is empty");
        Render();
        return;
      }
      editor_.InsertPaste(result.text);
      AfterEditorEdit();
      return;
    }
    case ClipboardPaste::Kind::kEmpty:
      SetTransientStatus("clipboard is empty");
      Render();
      return;
    case ClipboardPaste::Kind::kUnavailable:
      SetTransientStatus(result.error_message.empty()
                             ? std::string{"clipboard unavailable"}
                             : std::move(result.error_message));
      Render();
      return;
    case ClipboardPaste::Kind::kError:
      SetPersistentStatus(result.error_message.empty()
                              ? std::string{"failed to read clipboard"}
                              : "failed to read clipboard: " +
                                    result.error_message);
      Render();
      return;
  }
}

// ---- Clipboard, External Editor & Exit -----------------------------------

pike::Status TuiController::CopyToClipboard(std::string_view text) {
  if (!caps_.clipboard_osc52) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      "Clipboard disabled (PIKE_CLIPBOARD_OSC52=0)");
  }
  PIKE_ASSIGN_OR_RETURN(std::string seq, FormatOsc52Clipboard(text));
  renderer_.WriteRaw(seq);
  return pike::Ok();
}

void TuiController::SyncSizeFromPort() {
  const std::optional<TerminalSize> size = port_.QuerySize();
  if (!size.has_value() || size->columns <= 0 || size->rows <= 0) {
    return;
  }
  const int prev_cols = renderer_.columns();
  const int prev_rows = renderer_.rows();
  renderer_.SetSize(size->columns, size->rows);
  if (renderer_.columns() == prev_cols && renderer_.rows() == prev_rows) {
    return;
  }
  transcript_.InvalidateAll();
  RefreshStartupHeader();
}

void TuiController::ResumeFromTerminalHandoff() {
  renderer_.Resume();
  input_parser_.SetKittyProtocolActive(renderer_.kitty_keyboard_active());
  UpdateWindowTitle();
  SyncTerminalProgress();
  SyncSizeFromPort();
}

void TuiController::CopySelectionOrLastAssistant() {
  if (const auto sel = renderer_.viewport().SelectedText();
      sel.has_value() && !sel->empty()) {
    auto res = CopyToClipboard(*sel);
    ReportActionStatus(
        res, "copied selection (" + std::to_string(sel->size()) + " bytes)");
    Render();
    return;
  }
  CopyLastAssistantMessage();
}

void TuiController::CopyLastAssistantMessage() {
  const std::optional<std::string> last_text =
      pike::session::ExtractLastAssistantText(base_);
  if (!last_text.has_value()) {
    SetTransientStatus("no assistant message to copy");
    Render();
    return;
  }
  auto res = CopyToClipboard(*last_text);
  ReportActionStatus(res, "copied last assistant message (" +
                              std::to_string(last_text->size()) + " bytes)");
  Render();
}

void TuiController::OpenExternalEditor() {
  std::string editor_cmd;
  const pike::config::Settings& eff = EffectiveSettings();
  if (eff.tui.external_editor.has_value() &&
      !eff.tui.external_editor->empty()) {
    editor_cmd = *eff.tui.external_editor;
  } else if (const char* visual = std::getenv("VISUAL");
             visual != nullptr && visual[0] != '\0') {
    editor_cmd = visual;
  } else if (const char* ed = std::getenv("EDITOR");
             ed != nullptr && ed[0] != '\0') {
    editor_cmd = ed;
  } else {
    SetPersistentStatus("no external editor configured ($VISUAL / $EDITOR)");
    Render();
    return;
  }

  render_scheduler_.FlushIfDirty();
  render_scheduler_.Cancel();
  renderer_.Suspend();
  auto edited = port_.EditExternally(editor_cmd, editor_.ExpandedText());
  if (exit_requested_) {
    return;
  }
  ResumeFromTerminalHandoff();
  if (!edited.has_value()) {
    SetPersistentStatus(ResultMessage(edited.error()));
  } else {
    editor_.SetText(std::move(*edited), kEditorEnd);
    SetTransientStatus("loaded prompt from external editor");
  }
  Render();
}

void TuiController::RequestExit(int code) {
  if (exit_requested_) return;
  exit_requested_ = true;
  exit_code_ = code;
  SyncTerminalProgress();
  port_.SetKeepAwake(false);
  port_.RequestExit(code);
}

// ---- Terminal status protocols & suspend/exit controls -------------------

void TuiController::SetClockForTest(
    std::function<pike::EventLoop::Deadline()> clock) {
  clock_ = std::move(clock);
}

void TuiController::SetProgressKeepaliveIntervalForTest(
    pike::EventLoop::Milliseconds interval) {
  progress_keepalive_interval_ =
      interval.count() > 0 ? interval : pike::EventLoop::Milliseconds{1};
}

pike::EventLoop::Deadline TuiController::Now() const {
  return clock_ ? clock_() : pike::EventLoop::Now();
}

void TuiController::UpdateWindowTitle() {
  const std::string_view cwd_base = PathBasename(base_.cwd);
  std::string title = "pike";
  if (!base_.session_name.empty()) {
    title += " - " + base_.session_name;
  }
  if (!cwd_base.empty()) {
    title += " - ";
    title += cwd_base;
  }
  renderer_.SetWindowTitle(title);
}

void TuiController::SyncTerminalProgress() {
  const bool want_active =
      !exit_requested_ &&
      EffectiveSettings().tui.terminal.show_terminal_progress &&
      (base_.status == pike::session::SessionStatus::kRunning ||
       base_.recovery.phase == pike::session::RecoveryPhase::kCompacting);
  if (want_active) {
    if (!renderer_.terminal_progress_active()) {
      renderer_.SetTerminalProgress(true);
    }
    if (!terminal_progress_timer_active_) {
      ScheduleTerminalProgressKeepalive();
    }
    return;
  }
  StopTerminalProgressKeepalive();
  if (renderer_.terminal_progress_active()) {
    renderer_.SetTerminalProgress(false);
  }
}

void TuiController::ScheduleTerminalProgressKeepalive() {
  StopTerminalProgressKeepalive();
  terminal_progress_timer_active_ = true;
  const std::uint64_t generation = terminal_progress_generation_;
  const auto weak = lifetime_.Weak();
  terminal_progress_timer_id_ = channel_.Loop().ScheduleTimerAfter(
      progress_keepalive_interval_, [weak, generation]() {
        TuiController* self = weak.Get();
        if (self == nullptr ||
            generation != self->terminal_progress_generation_) {
          return;
        }
        self->terminal_progress_timer_active_ = false;
        self->terminal_progress_timer_id_ = 0;
        if (self->exit_requested_ ||
            !self->EffectiveSettings().tui.terminal.show_terminal_progress ||
            (self->base_.status != pike::session::SessionStatus::kRunning &&
             self->base_.recovery.phase !=
                 pike::session::RecoveryPhase::kCompacting)) {
          if (self->renderer_.terminal_progress_active()) {
            self->renderer_.SetTerminalProgress(false);
          }
          return;
        }
        self->renderer_.SetTerminalProgress(true);
        self->ScheduleTerminalProgressKeepalive();
      });
}

void TuiController::StopTerminalProgressKeepalive() {
  ++terminal_progress_generation_;
  if (terminal_progress_timer_id_ != 0) {
    (void)channel_.Loop().CancelTimer(terminal_progress_timer_id_);
    terminal_progress_timer_id_ = 0;
  }
  terminal_progress_timer_active_ = false;
}

ProgramStatus TuiController::ComputeProgramStatus() const {
  ProgramStatus status;
  if (oauth_blocked_message_.has_value()) {
    status.state = ProgramStatusState::kBlocked;
    status.kind = ProgramStatusBlockedKind::kAuth;
    status.message = *oauth_blocked_message_;
  } else if (base_.recovery.phase ==
             pike::session::RecoveryPhase::kCompacting) {
    status.state = ProgramStatusState::kWorking;
    status.message = "Compacting context";
  } else if (base_.status == pike::session::SessionStatus::kRunning) {
    status.state = ProgramStatusState::kWorking;
    status.message = base_.session_name;
  } else {
    status = resting_program_status_;
    if (status.state == ProgramStatusState::kDone) {
      status.message = base_.session_name;
    }
  }
  status.app = "pike";
  return status;
}

void TuiController::UpdateProgramStatus() {
  const ProgramStatus next = ComputeProgramStatus();
  if (last_program_status_report_.has_value() &&
      *last_program_status_report_ == next) {
    return;
  }
  last_program_status_report_ = next;
  renderer_.SetProgramStatus(next);
}

void TuiController::ClearOAuthBlocked() {
  oauth_blocked_server_.reset();
  oauth_blocked_message_.reset();
  ClearStatusIf(StatusKind::kOAuthRequired);
}

void TuiController::CancelStatusTimer() noexcept {
  ++status_generation_;
  if (status_timer_id_ != 0) {
    (void)channel_.Loop().CancelTimer(status_timer_id_);
    status_timer_id_ = 0;
  }
}

void TuiController::ClearStatus() noexcept {
  CancelStatusTimer();
  status_message_.clear();
  status_kind_ = StatusKind::kNone;
}

void TuiController::ClearStatusIf(StatusKind kind) noexcept {
  if (status_kind_ == kind) {
    ClearStatus();
  }
}

void TuiController::ClearTransientStatus() noexcept {
  ClearStatusIf(StatusKind::kTransient);
}

void TuiController::SetPersistentStatus(std::string message, StatusKind kind) {
  CancelStatusTimer();
  status_message_ = std::move(message);
  status_kind_ = status_message_.empty() ? StatusKind::kNone : kind;
}

void TuiController::ReportActionStatus(const pike::Status& status,
                                       std::string success_message) {
  if (status.has_value()) {
    SetTransientStatus(std::move(success_message));
  } else {
    SetPersistentStatus(ResultMessage(status.error()));
  }
}

void TuiController::SetTransientStatus(std::string message,
                                       pike::EventLoop::Milliseconds ttl) {
  CancelStatusTimer();
  status_message_ = std::move(message);
  status_kind_ =
      status_message_.empty() ? StatusKind::kNone : StatusKind::kTransient;
  if (status_kind_ != StatusKind::kTransient || ttl.count() <= 0 ||
      !lifetime_.Alive() || exit_requested_) {
    return;
  }
  const std::uint64_t generation = status_generation_;
  const auto weak = lifetime_.Weak();
  status_timer_id_ =
      channel_.Loop().ScheduleTimerAfter(ttl, [weak, generation]() {
        TuiController* self = weak.Get();
        if (self == nullptr || generation != self->status_generation_) {
          return;
        }
        self->status_timer_id_ = 0;
        if (self->status_kind_ != StatusKind::kTransient) {
          return;
        }
        self->status_message_.clear();
        self->status_kind_ = StatusKind::kNone;
        self->last_ctrl_c_at_.reset();
        if (!self->exit_requested_) {
          self->RequestCoalescedRender();
        }
      });
}

void TuiController::HandleCtrlC() {
  if (base_.status == pike::session::SessionStatus::kRunning ||
      HasActiveSpinnerWork()) {
    last_ctrl_c_at_.reset();
    InterruptRun();
    return;
  }
  if (overlays_.IsOpen()) {
    last_ctrl_c_at_.reset();
    overlays_.Close();
    Render();
    return;
  }
  const pike::EventLoop::Deadline now = Now();
  if (last_ctrl_c_at_.has_value() &&
      (now - *last_ctrl_c_at_) < kDoublePressWindow) {
    last_ctrl_c_at_.reset();
    ClearTransientStatus();
    RequestExit(0);
    return;
  }
  if (!editor_.empty() || !pending_images_.empty()) {
    ClearEditor();
  }
  last_ctrl_c_at_ = now;
  SetTransientStatus("Press Ctrl+C again to exit", kDoublePressWindow);
  Render();
}

void TuiController::HandleEscape() {
  if (base_.status == pike::session::SessionStatus::kRunning ||
      HasActiveSpinnerWork()) {
    last_escape_at_.reset();
    InterruptRun();
    return;
  }
  if (renderer_.viewport().SelectedText().has_value()) {
    last_escape_at_.reset();
    renderer_.viewport().ClearSelection();
    Render();
    return;
  }
  if (!editor_.empty() && editor_.text().front() == '!') {
    last_escape_at_.reset();
    ClearEditor();
    Render();
    return;
  }
  if (!TrimAscii(editor_.text()).empty() || !pending_images_.empty()) {
    last_escape_at_.reset();
    return;
  }
  const std::string& action = EffectiveSettings().tui.double_escape_action;
  if (action == "none") {
    last_escape_at_.reset();
    return;
  }
  const pike::EventLoop::Deadline now = Now();
  if (last_escape_at_.has_value() &&
      (now - *last_escape_at_) < kDoublePressWindow) {
    last_escape_at_.reset();
    if (action == "tree") {
      OpenTreeSelector();
    } else if (action == "fork") {
      OpenForkSelector();
    }
    return;
  }
  last_escape_at_ = now;
}

// ---- OverlayHost overrides -----------------------------------------------

void TuiController::OnSwitchBranch(const BranchSwitchRequest& request) {
  auto res =
      channel_.Submit(pike::session::SessionCommand{pike::session::SwitchBranch{
          .record_id = request.record_id,
          .generate_summary = request.generate_summary,
          .summary_instructions = request.summary_instructions,
      }});
  if (!res.has_value()) {
    SetPersistentStatus(ResultMessage(res.error()));
  }
  Render();
}

void TuiController::OnSetEntryLabel(const std::string& target_id,
                                    const std::optional<std::string>& label) {
  auto res = channel_.Submit(pike::session::SessionCommand{
      pike::session::SetEntryLabel{.target_id = target_id, .label = label}});
  if (res.has_value()) {
    SetTransientStatus(label.has_value() ? "label set: " + *label
                                         : "label cleared");
  } else {
    SetPersistentStatus(ResultMessage(res.error()));
  }
  overlays_.RefreshTreeNodes(BuildTreeNodes(base_), base_.active_cursor,
                             target_id);
  Render();
}

void TuiController::OnCopyTreeNode(const std::string& text) {
  if (text.empty()) {
    SetTransientStatus("selected entry has no text to copy");
    Render();
    return;
  }
  auto res = CopyToClipboard(text);
  ReportActionStatus(
      res, "copied tree entry (" + std::to_string(text.size()) + " bytes)");
  Render();
}

void TuiController::OnForkSession(const std::string& entry_id) {
  auto res = channel_.Submit(pike::session::SessionCommand{
      pike::session::ForkSession{.entry_id = entry_id, .at_entry = false}});
  if (!res.has_value()) {
    SetPersistentStatus(ResultMessage(res.error()));
    Render();
  }
}

void TuiController::OnSetProjectTrust(const std::string& action) {
  const pike::session::ProjectTrustAction parsed =
      ParseProjectTrustAction(action).value_or(
          pike::session::ProjectTrustAction::kTrust);
  auto res = channel_.Submit(pike::session::SessionCommand{
      pike::session::SetProjectTrust{.action = parsed}});
  if (!res.has_value()) {
    SetPersistentStatus(ResultMessage(res.error()));
  }
  Render();
}

void TuiController::OnMcpSubcommand(const std::string& argument) {
  HandleMcpSubcommand(argument);
}

void TuiController::OnSessionSelected(const std::string& value) {
  if (value == "@new") {
    StartNewSession();
  } else if (value != base_.session_locator && value != base_.session_id) {
    SwitchSession(value);
  } else {
    SetTransientStatus("session unchanged");
    Render();
  }
}

void TuiController::OnToggleSessionScope(bool all_dirs) {
  SetTransientStatus(all_dirs ? "showing sessions from all dirs"
                              : "showing current-dir sessions");
  OpenSessionSelector(all_dirs, /*preserve_view=*/true);
}

namespace {

bool SameSessionFile(std::string_view a, std::string_view b) {
  if (a.empty() || b.empty()) {
    return false;
  }
  if (a == b) {
    return true;
  }
  std::error_code ec_a;
  std::error_code ec_b;
  const std::filesystem::path ca =
      std::filesystem::weakly_canonical(std::filesystem::path{a}, ec_a);
  const std::filesystem::path cb =
      std::filesystem::weakly_canonical(std::filesystem::path{b}, ec_b);
  if (!ec_a && !ec_b) {
    return ca == cb;
  }
  return std::filesystem::path{a}.lexically_normal() ==
         std::filesystem::path{b}.lexically_normal();
}

std::string FormatTrashOutcomeHint(const pike::ProcDriver::Outcome& outcome) {
  std::string hint;
  if (outcome.spawn_error.has_value() &&
      !outcome.spawn_error->message.empty()) {
    hint = outcome.spawn_error->message;
  } else if (!outcome.stderr_data.empty()) {
    const std::size_t nl = outcome.stderr_data.find('\n');
    hint =
        TrimAscii(nl == std::string::npos ? outcome.stderr_data
                                          : outcome.stderr_data.substr(0, nl));
  } else if (outcome.reason == pike::ProcDriver::ExitReason::kTimeout) {
    hint = "trash timed out";
  } else if (outcome.reason == pike::ProcDriver::ExitReason::kSignaled) {
    hint = "trash killed by signal " + std::to_string(outcome.term_signal);
  } else if (outcome.exit_code != 0) {
    hint = "trash exited with status " + std::to_string(outcome.exit_code);
  }
  if (hint.size() > 160) {
    hint.resize(160);
  }
  return hint;
}

}  // namespace

void TuiController::RefreshSessionOverlayOrRender() {
  if (overlays_.Kind() == OverlayKind::kSession) {
    OpenSessionSelector(overlays_.SessionAllDirs(), /*preserve_view=*/true);
  } else {
    Render();
  }
}

void TuiController::CancelPendingSessionDeletes() noexcept {
  ++session_delete_generation_;
  in_flight_delete_paths_.clear();
  std::ignore = session_trash_procs_.CancelAll();
}

void TuiController::FinishDeleteSessionFallback(const std::string& path,
                                                std::string_view trash_hint) {
  auto del = pike::session::DeletePersistedSession(path);
  if (del.has_value()) {
    SetTransientStatus("deleted session");
  } else {
    std::string msg = ResultMessage(del.error());
    if (!trash_hint.empty()) {
      msg += " (trash: " + std::string{trash_hint} + ")";
    }
    SetPersistentStatus(std::move(msg));
  }
  RefreshSessionOverlayOrRender();
}

void TuiController::OnRenameSession(const std::string& path,
                                    const std::string& new_name,
                                    bool all_dirs) {
  const std::string trimmed = TrimAscii(new_name);
  if (trimmed.empty()) {
    SetTransientStatus("session name cannot be empty");
    Render();
    return;
  }
  Result<void> res = Ok();
  if (SameSessionFile(path, base_.session_locator)) {
    res = channel_.Submit(pike::session::SessionCommand{
        pike::session::SetSessionName{.name = trimmed}});
    if (res.has_value()) {
      RefreshStartupHeader();
    }
  } else {
    res = pike::session::RenamePersistedSession(path, trimmed);
  }
  if (res.has_value()) {
    SetTransientStatus("session named: " + trimmed);
  } else {
    SetPersistentStatus(ResultMessage(res.error()));
  }
  if (overlays_.Kind() == OverlayKind::kSession) {
    OpenSessionSelector(all_dirs, /*preserve_view=*/true);
  } else {
    Render();
  }
}

void TuiController::OnDeleteSession(const std::string& path,
                                    bool /*all_dirs*/) {
  if (path.empty() || SameSessionFile(path, base_.session_locator)) {
    SetTransientStatus("cannot delete active session");
    Render();
    return;
  }
  if (in_flight_delete_paths_.contains(path)) {
    SetTransientStatus("delete already in progress");
    Render();
    return;
  }
  if (trash_command_.empty()) {
    FinishDeleteSessionFallback(path, {});
    return;
  }

  std::vector<std::string> argv;
  argv.push_back(trash_command_);
  if (path.starts_with('-')) {
    argv.emplace_back("--");
  }
  argv.push_back(path);

  pike::ProcDriver::SpawnConfig cfg;
  cfg.max_output_bytes = 4096;
  cfg.retain_output = true;
  cfg.deadline = pike::EventLoop::Now() + trash_timeout_;
  cfg.termination_grace = pike::EventLoop::Milliseconds{250};

  in_flight_delete_paths_.insert(path);
  const std::uint64_t expected_gen = session_delete_generation_;
  const auto weak = lifetime_.Weak();
  auto spawned = session_trash_procs_.Spawn(
      std::move(argv), std::move(cfg),
      [](pike::ProcDriver::Stream, std::string_view) {},
      [weak, expected_gen, path](pike::OpId /*op*/,
                                 const pike::ProcDriver::Outcome& outcome) {
        TuiController* self = weak.Get();
        if (self == nullptr ||
            expected_gen != self->session_delete_generation_) {
          return;
        }
        self->in_flight_delete_paths_.erase(path);
        if (outcome.reason == pike::ProcDriver::ExitReason::kCancelled) {
          return;
        }
        std::error_code ec;
        const bool removed_by_trash =
            (outcome.reason == pike::ProcDriver::ExitReason::kExited &&
             outcome.exit_code == 0) ||
            (!std::filesystem::exists(std::filesystem::path{path}, ec) && !ec);
        if (removed_by_trash) {
          self->SetTransientStatus("deleted session (moved to trash)");
          self->RefreshSessionOverlayOrRender();
          return;
        }
        self->FinishDeleteSessionFallback(path,
                                          FormatTrashOutcomeHint(outcome));
      });
  if (!spawned.has_value()) {
    in_flight_delete_paths_.erase(path);
    FinishDeleteSessionFallback(path, spawned.error().message);
  }
}

void TuiController::OnAcceptCompletion(const CompletionRequest& request,
                                       const CompletionItem& item,
                                       bool submit) {
  const CompletionInsertion ins = FormatCompletionInsertion(request, item);
  editor_.ReplaceRange(request.replace_begin, request.replace_end, ins.text,
                       ins.cursor_offset);
  if (submit) {
    SubmitEditor();
    return;
  }
  RefreshCompletion(/*allow_exact=*/false);
  Render();
}

void TuiController::OnRefreshCompletion(bool allow_exact) {
  RefreshCompletion(allow_exact);
}

void TuiController::OnStatusMessage(std::string message) {
  SetTransientStatus(std::move(message));
}

void TuiController::OnRequestRender() { Render(); }

}  // namespace pike::tui::detail
