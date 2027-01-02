#pragma once

#include "pike/tui/internal/Completion.hpp"
#include "ApprovalPrompt.hpp"
#include "DifferentialRenderer.hpp"
#include "GitStatus.hpp"
#include "Keybindings.hpp"
#include "OverlayEngine.hpp"
#include "PromptEditor.hpp"
#include "QuestionPrompt.hpp"
#include "SessionActivity.hpp"
#include "TerminalCapabilities.hpp"
#include "TerminalInput.hpp"
#include "Theme.hpp"
#include "TranscriptView.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/OAuthLogin.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/ActiveTaskSlot.hpp"
#include "pike/support/CancelSlot.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/tui/internal/RenderScheduler.hpp"
#include "pike/tui/internal/QuestionFocus.hpp"
#include "pike/tui/TuiApp.hpp"
#include "pike/tui/internal/TuiSession.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tui::detail {

[[nodiscard]] std::string TrimAscii(std::string_view text);
[[nodiscard]] std::string ShortSessionId(std::string_view id);
[[nodiscard]] std::string ResultMessage(const pike::Error& error);
[[nodiscard]] FullscreenExitOutput ParseExitOutput(std::string_view value);
[[nodiscard]] ScrollbarMode ParseScrollbarMode(std::string_view value);
[[nodiscard]] int ParseWheelScrollLines(std::string_view value);
[[nodiscard]] std::optional<pike::session::ProjectTrustAction>
ParseProjectTrustAction(std::string_view arg);
[[nodiscard]] int EditorVisibleLineCap(int terminal_rows);

// Headless interactive TUI controller (zero POSIX/TTY dependency). Drives
// PromptEditor, OverlayEngine, TranscriptView, and DifferentialRenderer
// exclusively through SessionCommand + ReadModel and TerminalPort.
class TuiController final {
 public:
  TuiController(pike::frontend::SessionChannel& channel,
                DifferentialRenderer& renderer, TerminalPort& port,
                const TuiOptions& options);
  ~TuiController();

  TuiController(const TuiController&) = delete;
  TuiController& operator=(const TuiController&) = delete;
  TuiController(TuiController&&) = delete;
  TuiController& operator=(TuiController&&) = delete;

  void Start();
  void Stop();
  void HandleInputBytes(std::string_view bytes);
  void HandleInputEvent(const InputEvent& event, QuestionFocus::Time arrived);
  void HandleResize(int columns, int rows);
  enum class ExitOrigin : std::uint8_t { kOperator = 0, kSignal, kEof };

  void HandleSuspendSignal();
  void HandleEof(int exit_code = 0) {
    RequestExit(exit_code, ExitOrigin::kEof);
  }
  void HandleTerminateSignal(int signo) {
    RequestExit(128 + signo, ExitOrigin::kSignal);
  }
  void ShowOAuthPrompt(std::string_view server_name, std::string_view url);

  [[nodiscard]] bool ExitRequested() const noexcept { return exit_requested_; }
  [[nodiscard]] int ExitCode() const noexcept { return exit_code_; }

 private:
  friend struct TuiCommandOps;

  enum class StatusKind : std::uint8_t {
    kNone = 0,
    kTransient,
    kPersistent,
    kNoReadyProviders,
  };
  enum class JumpMode : std::uint8_t { kNone = 0, kForward, kBackward };

  struct PendingImageMeta {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::size_t byte_size{0};
  };
  struct MouseClickState {
    pike::EventLoop::Deadline timestamp{};
    int x{-1};
    int y{-1};
    int click_count{0};
  };
  struct LeftPressState {
    bool active{false};
    int x{-1};
    int y{-1};
    int click_count{0};
    bool dragged{false};
    void Reset() noexcept { *this = {}; }
  };
  struct PendingMissingCwdResume {
    std::string session_path{};
    std::string missing_cwd{};
    std::string fallback_cwd{};
    std::string session_dir{};
  };
  // An MCP server the operator has yet to authorize. Its link is shown
  // whenever there is no other status message.
  struct PendingOAuth {
    std::string server{};
    std::string status{};
  };

  bool SubmitCmd(pike::session::SessionCommand cmd);
  void SubmitCmdAndRender(pike::session::SessionCommand cmd);
  bool PersistSettings(pike::config::UserSettingsPatch patch,
                       const std::function<void()>& apply_local);
  void ApplyResolvedTheme(std::string_view selector, bool full_redraw,
                          std::string* diag_out = nullptr);
  void SyncThemeWatcher();

  [[nodiscard]] const pike::config::Settings& EffectiveSettings()
      const noexcept {
    return base_.resources.config_dir.empty() ? local_settings_
                                              : base_.resources.settings;
  }
  [[nodiscard]] std::string EffectiveCwd() const;
  [[nodiscard]] ThemeAppearance CurrentTerminalAppearance() const noexcept;
  [[nodiscard]] bool HasZeroReadyProviders() const noexcept;
  void CancelTimersAndOps(bool include_flash) noexcept;
  void ResetClipboardState() noexcept;
  void ApplySettingsAndResources(bool is_reload);
  void HandleTerminalColorReply(std::string_view raw_seq);
  void HandleRunFinished(const pike::session::RunFinished& p);
  void HandleSessionReplaced(const pike::session::SessionReplaced& p);
  void HandleSessionHistoryHydrated();
  void HandleHookStartedPatch(const pike::session::HookStarted& p);
  void HandleHookCompletedPatch(const pike::session::HookCompleted& p);
  bool EnsureHistoryHydrated();
  void OnEvent(const pike::session::ReadModelEvent& event);

  void HandleMouse(const MouseEvent& m);
  void HandleMouseWheel(const MouseEvent& m);
  void HandleMouseLeftPress(const MouseEvent& m);
  bool HandleFullscreenScrollKey(const InputEvent& event,
                                 std::string_view key_id);
  bool HandleHistoryNavigationKey(std::string_view key_id);
  bool HandleFullscreenSearchKey(const InputEvent& event,
                                 std::string_view key_id);
  void OpenFullscreenSearch();
  void AddNotice(TranscriptNotice notice) {
    transcript_.AddNotice(std::move(notice));
    PlaceNotices();
  }
  // Ties the notices to the last record, unless something above them is still
  // to become one.
  void PlaceNotices();
  void ShowFlash(std::string message);
  void CancelFlashTimer() {
    flash_timer_.Cancel();
    renderer_.viewport().ClearFlashMessage();
  }
  void DragScrollbar(int screen_y);
  void CopySelectedTextIfEnabled();
  bool HandleAppShortcutKey(std::string_view key_id);
  void HandleEditorKey(const InputEvent& event, std::string_view key_id);
  void DispatchKey(const InputEvent& event, std::string_view key_id,
                   QuestionFocus::Time arrived);
  void OnKey(const InputEvent& event, QuestionFocus::Time arrived);
  // An Interaction Request has the editor's place.
  [[nodiscard]] bool PromptShown() const noexcept {
    return approval_.IsOpen() || question_.IsOpen();
  }
  void HandlePreFocusKey(const InputEvent& event, std::string_view key_id);
  void HandlePromptKey(const InputEvent& event, std::string_view key_id);
  bool DispatchQuestionKey(const InputEvent& event, std::string_view key_id,
                           QuestionFocus::Time arrived);
  [[nodiscard]] QuestionFocus::Target FocusTarget() const noexcept;
  [[nodiscard]] bool ModalShown() const noexcept {
    return overlays_.IsModalOpen() && !PromptShown();
  }

  void AfterEditorEdit();
  void ClearEditor();
  void ClearPendingImages() noexcept {
    pending_attachments_.clear();
    pending_image_meta_.clear();
  }
  struct InitialInput {
    std::vector<std::string> messages{};
    std::vector<pike::AttachmentInput> attachments{};
    std::vector<PendingImageMeta> metadata{};
    std::unordered_map<std::string, std::string> blobs{};
    bool blocked_images{false};
  };
  static pike::Result<InitialInput> PrepareInitialInput(
      std::vector<std::string> positionals,
      std::vector<pike::AttachmentInput> attachments, bool block_images,
      pike::CancelToken token);
  void DispatchNextInitialMessage();
  void SubmitInitialMessage(InitialInput input);
  void CopyToClipboard(std::string text, std::string success_message);
  void SyncSizeFromPort();
  void ResumeFromTerminalHandoff();
  void CopySelectionOrLastAssistant();
  void CopyLastAssistantMessage();
  void StartClipboardPaste();
  void HandleClipboardReadResult(ClipboardPaste result);
  void OpenExternalEditor();
  void OnExternalEditorDone(pike::Result<std::string> edited);
  void RequestExit(int code, ExitOrigin origin = ExitOrigin::kOperator);

  void UpdateWindowTitle();
  [[nodiscard]] SessionActivity Activity() const;
  // Brings the approval prompt and every status indicator in line with the
  // Read Model and Activity(). Call it after anything they depend on changes;
  // OnEvent does so for each patch.
  void SyncActivity();
  void SetKeepAwake(bool active);
  // Times each running bash call, not counting the wait for its approval.
  void SyncToolClocks();
  void ScheduleTerminalProgressKeepalive();
  void SetPersistentStatus(std::string message,
                           StatusKind kind = StatusKind::kPersistent);
  void ReportActionStatus(const pike::Status& status,
                          std::string success_message);
  // The text in the editor's bottom border.
  [[nodiscard]] std::string_view StatusLine() const noexcept;
  void ClearStatus() noexcept;
  void ClearStatusIf(StatusKind kind) noexcept {
    if (status_kind_ == kind) ClearStatus();
  }
  void ClearTransientStatus() noexcept {
    ClearStatusIf(StatusKind::kTransient);
  }
  void InterruptAndRestoreQueue();
  void HandleCtrlC();
  void HandleEscape();

  void RefreshStartupHeader();
  void RenderFrameNow();
  void BuildDock(std::vector<std::string>& dock, CursorPosition& cursor_out,
                 int width, int rows);
  void AppendQueuedPrompts(std::vector<std::string>& dock, int width) const;
  [[nodiscard]] std::string BuildActivityBorder(ThemeToken color, int width,
                                                int hidden_above) const;
  [[nodiscard]] std::vector<std::string> BuildFooterLines(int width) const;
  [[nodiscard]] std::string FormatPendingImageChips() const;
  void OnLiveStateStart();
  void OnLiveStateStop() noexcept;
  void OnLiveStateSessionChanged();
  void ScheduleNextSpinnerTick();

  // Commands, settings, overlays & providers (implemented in TuiCommands.cpp).
  void RestoreQueuedPromptsToEditor(bool quiet_if_empty);
  void DequeuePromptsToEditor();
  void CycleThinkingLevel();
  void CycleModel(int delta);
  void SelectModelByPattern(const std::string& pattern);
  void SubmitPromptLine(const std::string& line,
                        pike::session::PromptDelivery delivery,
                        std::optional<InitialInput> initial = std::nullopt);
  void SubmitEditorPrompt(pike::session::PromptDelivery delivery);
  void HandleSlash(const std::string& line,
                   pike::session::PromptDelivery delivery);
  void ShowSessionStats();
  void HandleShell(std::string command, bool exclude_from_context);
  void InterruptRun();
  void SwitchSession(const std::string& session_path_or_id);
  bool ResumeSession(const std::string& session_path_or_id);
  void StartNewSession();

  [[nodiscard]] std::string_view CurrentActiveModel() const noexcept;
  [[nodiscard]] std::string_view CurrentProviderName() const noexcept;
  [[nodiscard]] std::pair<std::string, std::string> CurrentProviderAndModel()
      const;
  [[nodiscard]] std::optional<pike::ai::ModelInfo> CurrentModelInfo() const;
  [[nodiscard]] std::vector<pike::ai::ModelInfo> AvailableChatModels() const;
  [[nodiscard]] std::vector<pike::ai::ModelInfo> BuildAvailableModelsList()
      const;
  void SelectModelImpl(
      std::string_view provider, const std::string& model_id, bool save_default,
      std::optional<pike::ai::ThinkingLevel> thinking = std::nullopt);
  // Non-empty when `.pike/config.json` overrides a session setting in `patch`
  // that was just saved to the user's config.
  [[nodiscard]] std::string ProjectOverrideNote(
      const pike::config::UserSettingsPatch& patch) const;
  [[nodiscard]] std::vector<SettingsItemSpec> BuildSettingsItems() const;
  void RefreshSettingsOverlayIfOpen();
  void RefreshModelsAsync();
  void OpenModelSelector();
  void OpenThinkingSelector();
  void OpenScopedModelsOverlay();
  void OpenSettingsOverlay();
  void OpenSessionSelector(bool all_dirs, bool preserve_view = false);
  void RefreshSessionOverlayOrRender();
  void CancelPendingSessionDeletes() noexcept;
  void FinishDeleteSessionFallback(const std::string& path,
                                   std::string_view trash_hint);
  void OpenTreeSelector(std::string_view initial_selected_id = {});
  void OpenForkSelector();
  void OpenTrustSelector();
  void OpenMcpOverlay();
  void OpenLoginOverlay(std::string initial_query = {});
  void OpenLogoutOverlay();
  void OpenHotkeysOverlay();

  [[nodiscard]] std::vector<pike::ai::ModelInfo> ScopedModelInfos() const;
  [[nodiscard]] std::vector<ProviderOverlayEntry> BuildProviderOverlayEntries()
      const;
  void FailProviderAction(const pike::Error& err,
                          ProviderOverlayMode return_mode);
  void RunProviderProbe(
      std::string probing_message, pike::ai::ProbeTarget target,
      std::function<void(TuiController&,
                         pike::Result<pike::ai::ProviderProbeResult>)>
          on_done);
  void ProbeSavedProvider(const std::string& name, std::string probing_msg,
                          std::string ok_prefix, std::string fail_prefix,
                          bool announce_auto_model = false);
  void FinishProviderOverlayUpdate(std::string status_banner,
                                   ThemeToken status_color,
                                   bool return_to_list = true);
  void OnCatalogUpdated();

  // Overlay intent dispatch & internal action handlers.
  bool HandleOverlayKeyEvent(const InputEvent& event, std::string_view key_id);
  void ApplyOverlayIntent(OverlayIntent intent);
  void SelectModel(const std::string& model);
  void SelectDefaultModel(const std::string& provider,
                          const std::string& model_id);
  void SetThinkingLevel(pike::ai::ThinkingLevel level);
  void SaveDefaultThinking(pike::ai::ThinkingLevel level);
  void ApplyScopedModels(
      const std::optional<std::vector<std::string>>& enabled_model_ids,
      bool persist);
  void CycleSettingItem(const std::string& key);
  void PreviewTheme(const std::string& theme_selector);
  void ApplyTheme(const std::string& theme_selector);
  void SetModelThinkingLevel(
      const std::string& provider, const std::string& model_id,
      const std::optional<pike::ai::ThinkingLevel>& level);
  void SwitchBranch(const BranchSwitchRequest& request);
  void SetEntryLabel(const std::string& target_id,
                     const std::optional<std::string>& label);
  void CopyTreeNode(const std::string& text);
  void ForkSession(const std::string& entry_id);
  void SetProjectTrust(const std::string& action);
  void ResolveMissingSessionCwd(const std::string& action);
  void HandleMcpSubcommand(const std::string& argument);
  void ProviderLogin(const std::string& name, const std::string& api_key);
  void CancelActiveOAuthSession() noexcept;
  void ProviderOAuthStart(const std::string& name, bool device_code);
  void ProviderOAuthSubmitManual(std::string_view input);
  void ProviderOAuthCancel();
  void ProviderLogout(const std::string& name);
  void ProviderRemove(const std::string& name);
  void ProviderTest(const std::string& name);
  void ProviderAdd(const ProviderAddDraft& draft);
  void ProviderReload();
  void SelectSession(const std::string& value);
  void ToggleSessionScope(bool all_dirs);
  void RenameSession(const std::string& path, const std::string& new_name,
                     bool all_dirs);
  void DeleteSession(const std::string& path, bool all_dirs);
  void AcceptCompletion(const CompletionRequest& request,
                        const CompletionItem& item, bool submit);
  void ApplyCompletionItems(const CompletionRequest& req,
                            std::vector<CompletionItem> items,
                            bool allow_exact);
  void InvalidateWorkspaceFileCache() noexcept;
  void RefreshCompletion(bool allow_exact);
  void SetTransientStatus(
      std::string message,
      pike::EventLoop::Milliseconds ttl = pike::EventLoop::Milliseconds{3000});
  void Render() { render_scheduler_.FlushNow(); }

  pike::frontend::SessionChannel& channel_;
  DifferentialRenderer& renderer_;
  TerminalPort& port_;
  pike::session::ReadModelSubscription subscription_{};
  pike::ai::CatalogSubscription catalog_subscription_{};
  FileSearchLimits completion_limits_{};
  InputHistory history_{};
  OverlayEngine overlays_{};
  // Shown instead of the editor and any overlay, which keep their state.
  ApprovalPrompt approval_{};
  QuestionPrompt question_{};
  QuestionFocus focus_{};
  std::string cli_tui_mode_{};
  std::string cli_use_theme_{};
  pike::config::Settings local_settings_{};
  TerminalColors terminal_colors_{};
  std::optional<ThemeAppearance> terminal_appearance_hint_{};
  std::string active_theme_selector_{"system"};
  std::string active_theme_file_path_{};
  CellDimensions cell_dims_{};
  bool user_cleared_scoped_models_{false};
  std::string status_message_{};
  StatusKind status_kind_{StatusKind::kNone};
  std::string pending_prompt_{};
  TerminalInputParser input_parser_{};
  std::optional<QuestionFocus::Time> pending_arrival_{};
  PromptEditor editor_{};
  HistoryCursor history_cursor_{};
  KeybindingsManager keybindings_{};
  TranscriptView transcript_{};
  Theme theme_{};
  pike::session::ReadModelBase base_{};
  int editor_scroll_{0};
  int editor_wrap_width_{78};
  int interrupt_retries_{0};
  int exit_code_{0};
  JumpMode jump_mode_{JumpMode::kNone};
  TerminalCapabilities caps_{};
  bool expand_tools_{false};
  bool hide_thinking_{true};
  bool open_resume_picker_{false};
  bool verbose_startup_{false};
  bool prompt_project_trust_on_startup_{false};
  bool has_cli_trust_override_{false};
  bool exit_requested_{false};
  ExitOrigin exit_origin_{ExitOrigin::kOperator};
  bool editing_externally_{false};
  bool suspending_{false};
  bool pending_model_refresh_after_reload_{false};
  pike::LifetimeOwner<TuiController> lifetime_{this};
  pike::CancelSlot active_model_refresh_op_{};
  std::array<std::optional<RgbColor>, 16> pending_palette_{};

  ProgramStatus resting_program_status_{.state = ProgramStatusState::kIdle};
  std::optional<ProgramStatus> last_program_status_report_{};
  bool keep_awake_{false};
  std::optional<PendingOAuth> pending_oauth_{};
  std::optional<pike::EventLoop::Deadline> last_ctrl_c_at_{};
  std::optional<pike::EventLoop::Deadline> last_escape_at_{};

  std::optional<MouseClickState> last_left_click_{};
  LeftPressState left_press_{};

  std::optional<GitStatusWatcher> git_watcher_{};
  std::optional<ThemeFileWatcher> theme_watcher_{};
  std::string live_user_bash_output_{};
  std::unordered_map<std::string, pike::EventLoop::Deadline>
      active_tool_started_at_{};
  std::optional<PendingMissingCwdResume> pending_missing_cwd_resume_{};
  std::optional<std::string> pending_continue_cwd_override_{};
  std::optional<std::string> session_cwd_override_{};
  std::string launch_workspace_root_{};
  std::size_t spinner_frame_index_{0};

  std::optional<InitialInput> restoring_prompts_{};
  std::vector<pike::AttachmentInput> pending_attachments_{};
  std::vector<PendingImageMeta> pending_image_meta_{};
  std::unordered_map<std::string, std::string> inline_media_blobs_{};
  std::vector<std::string> initial_positionals_{};
  std::deque<std::string> pending_initial_messages_{};
  std::vector<pike::AttachmentInput> pending_initial_attachments_{};
  bool clipboard_read_in_flight_{false};
  std::uint64_t clipboard_paste_generation_{0};
  std::uint64_t clipboard_write_generation_{0};

  pike::ProcDriver session_trash_procs_;
  std::uint64_t session_delete_generation_{0};
  std::unordered_set<std::string> in_flight_delete_paths_{};

  pike::CancelSlot active_provider_op_{};
  std::unique_ptr<pike::ai::OAuthLoginSession> active_oauth_session_{};
  std::optional<WorkspaceFileIndex> workspace_file_cache_{};
  pike::EventLoop::Deadline workspace_file_cache_expires_{};
  std::string workspace_scan_root_{};
  bool workspace_scan_allow_exact_{false};
  std::unordered_map<std::string, std::string> provider_unreachable_reasons_{};
  std::unordered_map<std::string, std::string> provider_probe_notes_{};

  struct FooterLeftCache {
    HistoryFingerprint history{};
    bool auto_compaction_enabled{true};
    bool has_deferred_prefix{false};
    std::string model_id{};
    std::int64_t context_window{0};
    int width{0};
    std::string dim_sgr{};
    std::string warning_sgr{};
    std::string error_sgr{};
    std::string rendered{};
    bool valid{false};
  };
  mutable FooterLeftCache footer_left_cache_{};

  // RAII timers, task slots, and frame scheduler declared last so reverse
  // destruction cancels all pending callbacks before controller state is torn
  // down.
  pike::ActiveTaskSlot initial_input_{};
  pike::ActiveTaskSlot clipboard_image_{};
  pike::ActiveTaskSlot workspace_scan_slot_{};
  pike::ScopedLoopTimer status_timer_{};
  pike::ScopedLoopTimer esc_timer_{};
  pike::ScopedLoopTimer progress_timer_{};
  pike::ScopedLoopTimer flash_timer_{};
  pike::ScopedLoopTimer spinner_timer_{};
  pike::ScopedLoopTimer interrupt_retry_timer_{};
  pike::ScopedLoopTimer initial_msg_timer_{};
  pike::ScopedLoopTimer regular_resize_timer_{};
  bool coalesce_regular_resize_{true};
  std::optional<pike::EventLoop::Deadline> last_regular_resize_render_{};
  std::optional<pike::EventLoop::Deadline> regular_resize_burst_start_{};

  std::uint64_t render_generation_{0};
  RenderScheduler render_scheduler_;
};

}  // namespace pike::tui::detail
