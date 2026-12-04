#pragma once

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "GitStatus.hpp"
#include "InputHistory.hpp"
#include "Keybindings.hpp"
#include "OverlayController.hpp"
#include "PromptEditor.hpp"
#include "TerminalCapabilities.hpp"
#include "TerminalInput.hpp"
#include "Theme.hpp"
#include "TranscriptView.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/CancelSlot.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/tui/RenderScheduler.hpp"
#include "pike/tui/TuiApp.hpp"
#include "pike/tui/TuiSession.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pike::tui::detail {

[[nodiscard]] std::string TrimAscii(std::string_view text);
[[nodiscard]] std::string ShortSessionId(std::string_view id);
[[nodiscard]] std::string ShortenHomePath(std::string_view path);
[[nodiscard]] std::string_view PathBasename(std::string_view path) noexcept;
[[nodiscard]] std::string ResultMessage(const pike::Error& error);
[[nodiscard]] FullscreenExitOutput ParseExitOutput(std::string_view value);
[[nodiscard]] ScrollbarMode ParseScrollbarMode(std::string_view value);
[[nodiscard]] int ParseWheelScrollLines(std::string_view value);
[[nodiscard]] std::optional<pike::session::ProjectTrustAction>
ParseProjectTrustAction(std::string_view arg);
[[nodiscard]] int EditorVisibleLineCap(int terminal_rows);

// Headless interactive TUI controller (zero POSIX/TTY dependency). Drives
// PromptEditor, OverlayController, TranscriptView, and DifferentialRenderer
// exclusively through SessionCommand + ReadModel and TerminalPort.
class TuiController final : public OverlayHost {
 public:
  TuiController(pike::frontend::SessionChannel& channel,
                DifferentialRenderer& renderer, TerminalPort& port,
                const TuiOptions& options);
  ~TuiController() override;

  TuiController(const TuiController&) = delete;
  TuiController& operator=(const TuiController&) = delete;
  TuiController(TuiController&&) = delete;
  TuiController& operator=(TuiController&&) = delete;

  // Subscribes to ReadModel, applies initial settings/theme, and renders the
  // initial frame (or opens the resume picker when requested).
  void Start();

  // Unsubscribes from ReadModel and finalizes the renderer.
  void Stop();

  // Drives raw terminal byte chunks (e.g. from stdin or unit tests).
  void HandleInputBytes(std::string_view bytes);

  // Drives one parsed input event (key, mouse, terminal color reply).
  void HandleInputEvent(const InputEvent& event);

  // Handles terminal size updates.
  void HandleResize(int columns, int rows);

  // Handles SIGTSTP / Ctrl+Z by suspending and resuming the TUI process.
  void HandleSuspendSignal();

  // Handles EOF or fatal input error on input stream.
  void HandleEof(int exit_code = 0);

  // Surfaces an MCP OAuth authorization URL cleanly inside the TUI instead of
  // writing raw lines to stderr while RawTerminal is active.
  void ShowOAuthPrompt(std::string_view server_name, std::string_view url);

  // Deterministic test hooks for double-press windows, keepalive interval, and
  // fullscreen flash auto-dismiss duration.
  void SetClockForTest(std::function<pike::EventLoop::Deadline()> clock);
  void SetProgressKeepaliveIntervalForTest(
      pike::EventLoop::Milliseconds interval);
  void SetFlashDurationForTest(pike::EventLoop::Milliseconds duration);
  void SetTrashCommandForTest(std::string command) {
    trash_command_ = std::move(command);
  }
  void SetTrashTimeoutForTest(pike::EventLoop::Milliseconds timeout) {
    trash_timeout_ = timeout;
  }

  // Read-only observability accessors (used by unit tests and thin POSIX
  // shell).
  [[nodiscard]] std::string_view StatusMessage() const noexcept {
    return status_message_;
  }
  [[nodiscard]] std::string_view EditorText() const noexcept {
    return editor_.text();
  }
  [[nodiscard]] std::size_t EditorCursor() const noexcept {
    return editor_.cursor();
  }
  [[nodiscard]] std::string EditorExpandedText() const {
    return editor_.ExpandedText();
  }
  [[nodiscard]] const pike::session::ReadModelBase& State() const noexcept {
    return base_;
  }
  [[nodiscard]] const OverlayController& Overlays() const noexcept {
    return overlays_;
  }
  [[nodiscard]] OverlayController& Overlays() noexcept { return overlays_; }
  [[nodiscard]] const TranscriptView& Transcript() const noexcept {
    return transcript_;
  }
  [[nodiscard]] const Theme& ActiveTheme() const noexcept { return theme_; }
  [[nodiscard]] bool ExpandTools() const noexcept { return expand_tools_; }
  [[nodiscard]] bool HideThinking() const noexcept { return hide_thinking_; }
  [[nodiscard]] const std::vector<pike::ai::ImageBlock>& PendingImages()
      const noexcept {
    return pending_images_;
  }
  [[nodiscard]] bool ClipboardReadInFlight() const noexcept {
    return clipboard_read_in_flight_;
  }
  [[nodiscard]] bool ExitRequested() const noexcept { return exit_requested_; }
  [[nodiscard]] int ExitCode() const noexcept { return exit_code_; }

 private:
  // ---- OverlayHost overrides --------------------------------------------
  void OnSelectModel(const std::string& model) override;
  void OnSelectDefaultModel(const std::string& provider,
                            const std::string& model_id) override;
  void OnSelectThinking(pike::ai::ThinkingLevel level) override;
  void OnSaveDefaultThinking(pike::ai::ThinkingLevel level) override;
  void OnApplyScopedModels(
      const std::optional<std::vector<std::string>>& enabled_model_ids,
      bool persist) override;
  void OnCycleSetting(const std::string& key) override;
  void OnPreviewTheme(const std::string& theme_selector) override;
  void OnApplyTheme(const std::string& theme_selector) override;
  void OnSetModelThinkingLevel(
      const std::string& provider, const std::string& model_id,
      const std::optional<pike::ai::ThinkingLevel>& level) override;
  void OnSwitchBranch(const BranchSwitchRequest& request) override;
  void OnSetEntryLabel(const std::string& target_id,
                       const std::optional<std::string>& label) override;
  void OnCopyTreeNode(const std::string& text) override;
  void OnForkSession(const std::string& entry_id) override;
  void OnSetProjectTrust(const std::string& action) override;
  void OnMcpSubcommand(const std::string& argument) override;
  void OnProviderLogin(const std::string& name,
                       const std::string& api_key) override;
  void OnProviderLogout(const std::string& name) override;
  void OnProviderRemove(const std::string& name) override;
  void OnProviderTest(const std::string& name) override;
  void OnProviderAdd(const ProviderAddDraft& draft) override;
  void OnProviderReload() override;
  void OnSessionSelected(const std::string& value) override;
  void OnToggleSessionScope(bool all_dirs) override;
  void OnRenameSession(const std::string& path, const std::string& new_name,
                       bool all_dirs) override;
  void OnDeleteSession(const std::string& path, bool all_dirs) override;
  void OnAcceptCompletion(const CompletionRequest& request,
                          const CompletionItem& item, bool submit) override;
  void OnRefreshCompletion(bool allow_exact) override;
  void OnStatusMessage(std::string message) override;
  void OnRequestRender() override;

  // ---- Lifecycle, settings, ReadModel & input (TuiController.cpp) -------
  [[nodiscard]] const pike::config::Settings& EffectiveSettings()
      const noexcept;
  [[nodiscard]] ThemeAppearance CurrentTerminalAppearance() const noexcept;
  void ApplySettingsAndResources(bool is_reload);
  void HandleTerminalColorReply(std::string_view raw_seq);
  void HandleRecordAppended(const pike::session::RecordAppended& payload);
  void HandleRunFinished(const pike::session::RunFinished& payload);
  void HandleSessionReplaced(const pike::session::SessionReplaced& payload);
  void HandleMcpStateUpdated(const pike::session::McpStateUpdated& payload);
  void HandleSessionSettingsChanged(
      const pike::session::SessionSettingsChanged& payload);
  void HandleCompactionFinished(
      const pike::session::CompactionFinished& payload);
  void OnEvent(const pike::session::ReadModelEvent& event);

  void HandleMouse(const MouseEvent& m);
  bool HandleFullscreenScrollKey(const InputEvent& event);
  bool HandleHistoryNavigationKey(const InputEvent& event);
  bool HandleFullscreenSearchKey(const InputEvent& event);
  void OpenFullscreenSearch();
  void JumpToPrompt(int direction);
  void ShowFlash(std::string message);
  void CancelFlashTimer();
  bool TryToggleCardAt(int screen_x, int screen_y);
  void CopySelectedTextIfEnabled();
  bool HandleAppShortcutKey(const InputEvent& event);
  void HandleEditorKey(const InputEvent& event);
  void DispatchKey(const InputEvent& event);
  void OnKey(const InputEvent& event);

  void AfterEditorEdit();
  void ClearEditor();

  [[nodiscard]] pike::Status CopyToClipboard(std::string_view text);
  void SyncSizeFromPort();
  void ResumeFromTerminalHandoff();
  void CopySelectionOrLastAssistant();
  void CopyLastAssistantMessage();
  void StartClipboardPaste();
  void HandleClipboardReadResult(ClipboardPaste result);
  void OpenExternalEditor();
  void RequestExit(int code);

  // ---- Terminal status protocols & suspend/exit controls ----------------
  [[nodiscard]] pike::EventLoop::Deadline Now() const;
  void UpdateWindowTitle();
  void SyncTerminalProgress();
  void ScheduleTerminalProgressKeepalive();
  void StopTerminalProgressKeepalive();
  [[nodiscard]] ProgramStatus ComputeProgramStatus() const;
  void UpdateProgramStatus();
  enum class StatusKind : std::uint8_t {
    kNone = 0,
    kTransient,
    kPersistent,
    kNoReadyProviders,
    kOAuthRequired,
  };

  void ClearOAuthBlocked();
  void SetTransientStatus(
      std::string message,
      pike::EventLoop::Milliseconds ttl = pike::EventLoop::Milliseconds{3000});
  void SetPersistentStatus(std::string message,
                           StatusKind kind = StatusKind::kPersistent);
  void ReportActionStatus(const pike::Status& status,
                          std::string success_message);
  void ClearStatus() noexcept;
  void ClearStatusIf(StatusKind kind) noexcept;
  void ClearTransientStatus() noexcept;
  void CancelStatusTimer() noexcept;
  void HandleCtrlC();
  void HandleEscape();

  // ---- Frame & dock rendering (TuiRender.cpp) ---------------------------
  [[nodiscard]] bool HasZeroReadyProviders() const noexcept;
  void RefreshStartupHeader();
  void Render();
  void RequestCoalescedRender();
  void RequestResizeRender();
  void RenderFrameNow();
  void AppendQueuedDock(std::vector<std::string>& dock, int width);
  [[nodiscard]] std::string FormatPendingImageChips() const;
  int AppendEditorDock(std::vector<std::string>& dock,
                       CursorPosition& cursor_out, int width, int rows,
                       bool bash_mode, int padding_x, int layout_width);
  void BuildDock(std::vector<std::string>& dock, CursorPosition& cursor_out,
                 int width, int rows);
  [[nodiscard]] std::vector<std::string> BuildFooterLines(int width) const;
  void OnLiveStateStart();
  void OnLiveStateStop() noexcept;
  void OnLiveStateSessionChanged();
  void OnLiveStateEvent(const pike::session::ReadModelPatch& patch);
  void OnUserBashStarted(std::string command, bool exclude_from_context);
  [[nodiscard]] bool HasActiveSpinnerWork() const noexcept;
  void SyncSpinnerTimer();
  void ScheduleNextSpinnerTick();

  // ---- Completion, slash commands, overlay openers & actions
  // (TuiCommands.cpp) -----------------------------------------------------
  void DequeuePromptsToEditor();
  void SetThinkingLevel(pike::ai::ThinkingLevel level);
  void CycleThinkingLevel();
  void CycleModel(int delta);
  void SelectModel(const std::string& model);
  void SelectModelByPattern(const std::string& pattern);

  void RefreshCompletion(bool allow_exact);

  void AdmitFollowUp();
  void SubmitEditor();
  [[nodiscard]] bool IsPromptTemplateOrSkillInvocation(
      std::string_view line) const;
  void SubmitPromptLine(const std::string& line,
                        pike::session::PromptDelivery delivery);
  void SubmitEditorPrompt(pike::session::PromptDelivery delivery);

  bool HandleImmediateSlash(const std::string& command,
                            const std::string& argument);
  bool HandleSessionSlash(const std::string& command,
                          const std::string& argument);
  bool HandleWorkspaceSlash(const std::string& command,
                            const std::string& argument);
  void HandleSlash(const std::string& line,
                   pike::session::PromptDelivery delivery);
  void ShowSessionStats();
  void HandleMcpSubcommand(const std::string& argument);
  void HandleShell(std::string command, bool exclude_from_context);
  void InterruptRun();
  void SwitchSession(const std::string& session_path_or_id);
  void StartNewSession();

  [[nodiscard]] std::string_view CurrentActiveModel() const noexcept;
  [[nodiscard]] std::string_view CurrentProviderName() const noexcept;
  [[nodiscard]] std::optional<pike::ai::ModelInfo> CurrentModelInfo() const;
  [[nodiscard]] std::vector<pike::ai::ModelInfo> AvailableChatModels() const;
  [[nodiscard]] std::vector<pike::ai::ModelInfo> BuildAvailableModelsList()
      const;
  void ApplyModelThinkingOverrideAfterSwitch(
      std::string_view chosen_provider, const std::string& model_id,
      const std::optional<pike::ai::ModelInfo>& chosen_info);
  [[nodiscard]] std::vector<SettingsItemSpec> BuildSettingsItems() const;
  [[nodiscard]] SettingsOverlayState BuildSettingsOverlayState() const;
  void RefreshModelsAsync();
  void OpenModelSelector();
  void OpenThinkingSelector();
  void OpenScopedModelsOverlay();
  void OpenSettingsOverlay();
  void CycleSettingItem(const std::string& key);
  void OpenSessionSelector(bool all_dirs, bool preserve_view = false);
  void RefreshSessionOverlayOrRender();
  void CancelPendingSessionDeletes() noexcept;
  void FinishDeleteSessionFallback(const std::string& path,
                                   std::string_view trash_hint);
  void OpenTreeSelector(std::string_view initial_selected_id = {});
  void OpenForkSelector();
  void OpenTrustSelector();
  void OpenMcpOverlay();
  void OpenProviderOverlay(std::string initial_login_provider = {});
  void OpenHotkeysOverlay();

  // ---- Provider management & hot-reload (TuiProviders.cpp) --------------
  [[nodiscard]] std::vector<ProviderOverlayEntry> BuildProviderOverlayEntries()
      const;
  void CancelPendingProviderOps() noexcept;
  void FinishProviderOverlayUpdate(std::string status_banner, bool is_error,
                                   bool is_success, bool return_to_list = true);
  void OnCatalogUpdated();

  struct PendingImageMeta {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::size_t byte_size{0};
  };

  void AppendPendingImage(pike::ai::ImageBlock block, PendingImageMeta meta);
  void PopPendingImage();
  void ClearPendingImages() noexcept;

  enum class JumpMode : std::uint8_t {
    kNone = 0,
    kForward,
    kBackward,
  };

  pike::frontend::SessionChannel& channel_;
  DifferentialRenderer& renderer_;
  TerminalPort& port_;
  pike::session::ReadModelSubscription subscription_{};
  pike::ai::CatalogSubscription catalog_subscription_{};
  FileSearchLimits completion_limits_{};
  InputHistory history_{};
  OverlayController overlays_{};
  std::string cli_tui_mode_{};
  std::string cli_use_theme_{};
  pike::config::Settings local_settings_{};
  TerminalColors terminal_colors_{};
  std::optional<ThemeAppearance> terminal_appearance_hint_{};
  std::string active_theme_selector_{"system"};
  bool user_cleared_scoped_models_{false};
  std::string status_message_{};
  StatusKind status_kind_{StatusKind::kNone};
  pike::OpId status_timer_id_{0};
  std::uint64_t status_generation_{0};
  std::string pending_prompt_{};
  TerminalInputParser input_parser_{};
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
  bool hide_thinking_{false};
  bool esc_timer_pending_{false};
  pike::OpId esc_timer_id_{0};
  bool open_resume_picker_{false};
  bool verbose_startup_{false};
  bool prompt_project_trust_on_startup_{false};
  bool has_cli_trust_override_{false};
  bool exit_requested_{false};
  bool suspending_{false};
  bool pending_model_refresh_after_reload_{false};
  pike::LifetimeOwner<TuiController> lifetime_{this};
  pike::CancelSlot active_model_refresh_op_{};
  std::array<std::optional<RgbColor>, 16> pending_palette_{};

  // ---- Terminal status protocols & suspend/exit state -------------------
  std::function<pike::EventLoop::Deadline()> clock_{};
  pike::EventLoop::Milliseconds progress_keepalive_interval_{1000};
  bool terminal_progress_timer_active_{false};
  pike::OpId terminal_progress_timer_id_{0};
  std::uint64_t terminal_progress_generation_{0};
  ProgramStatus resting_program_status_{.state = ProgramStatusState::kIdle};
  std::optional<ProgramStatus> last_program_status_report_{};
  std::optional<std::string> oauth_blocked_server_{};
  std::optional<std::string> oauth_blocked_message_{};
  std::optional<pike::EventLoop::Deadline> last_ctrl_c_at_{};
  std::optional<pike::EventLoop::Deadline> last_escape_at_{};

  // ---- Fullscreen search, flash & rich mouse state ---------------------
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
  struct PromptJumpCursor {
    int scroll_top{-1};
    std::size_t prompt_index{0};
    std::size_t prompt_count{0};
    int target_row{0};
  };
  pike::EventLoop::Milliseconds flash_duration_{1000};
  pike::OpId flash_timer_id_{0};
  std::uint64_t flash_generation_{0};
  std::optional<MouseClickState> last_left_click_{};
  LeftPressState left_press_{};
  std::optional<PromptJumpCursor> prompt_jump_cursor_{};

  // ---- Live streaming, spinner & git watcher state (TuiRender.cpp) ------
  std::optional<GitStatusWatcher> git_watcher_{};
  LiveUserBashState live_user_bash_{};
  std::string compaction_reason_{};
  std::optional<pike::OpId> spinner_timer_{};
  std::size_t spinner_frame_index_{0};

  // ---- Draft clipboard images -------------------------------------------
  std::vector<pike::ai::ImageBlock> pending_images_{};
  std::vector<PendingImageMeta> pending_image_meta_{};
  bool clipboard_read_in_flight_{false};
  std::uint64_t clipboard_paste_generation_{0};

  // ---- Async `/resume` trash subprocess state ---------------------------
  pike::ProcDriver session_trash_procs_;
  std::string trash_command_{"trash"};
  pike::EventLoop::Milliseconds trash_timeout_{5000};
  std::uint64_t session_delete_generation_{0};
  std::unordered_set<std::string> in_flight_delete_paths_{};

  // ---- Async `/provider` HTTP probe & hot-reload state ------------------
  pike::CancelSlot active_provider_op_{};
  std::unordered_map<std::string, std::string> provider_unreachable_reasons_{};
  std::unordered_map<std::string, std::string> provider_probe_notes_{};

  // Declared last so its destructor cancels any pending frame timer before
  // controller state is torn down (reverse member destruction order).
  std::uint64_t render_generation_{0};
  RenderScheduler render_scheduler_;
};

}  // namespace pike::tui::detail
