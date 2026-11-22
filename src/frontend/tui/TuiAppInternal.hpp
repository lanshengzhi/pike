#pragma once

#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tui/TuiApp.hpp"

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "InputHistory.hpp"
#include "Keybindings.hpp"
#include "PromptEditor.hpp"
#include "TerminalCapabilities.hpp"
#include "TerminalInput.hpp"
#include "TerminalSession.hpp"
#include "Theme.hpp"
#include "TranscriptView.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {

[[nodiscard]] std::string TrimAscii(std::string_view text);
[[nodiscard]] std::string OneLine(std::string_view text);
[[nodiscard]] std::string ShortSessionId(std::string_view id);
[[nodiscard]] std::string ShortenHomePath(std::string_view path);
[[nodiscard]] std::string ResultMessage(const pike::Error& error);
[[nodiscard]] FullscreenExitOutput ParseExitOutput(std::string_view value);
[[nodiscard]] ScrollbarMode ParseScrollbarMode(std::string_view value);
[[nodiscard]] std::optional<pike::session::ProjectTrustAction>
ParseProjectTrustAction(std::string_view arg);

class TuiApp {
 public:
  TuiApp(pike::frontend::FrontendRuntime& runtime, RawTerminal& raw_terminal,
         DifferentialRenderer& renderer, const TuiOptions& options);
  ~TuiApp() = default;

  TuiApp(const TuiApp&) = delete;
  TuiApp& operator=(const TuiApp&) = delete;
  TuiApp(TuiApp&&) = delete;
  TuiApp& operator=(TuiApp&&) = delete;

  [[nodiscard]] int Run();

 private:
  struct SelectorItem {
    std::string label{};
    std::string value{};
    std::string detail{};
    bool checked{false};
  };

  enum class Overlay : std::uint8_t {
    kNone = 0,
    kModel,
    kThinking,
    kScopedModels,
    kSettings,
    kSession,
    kTree,
    kTreeLabelInput,
    kFork,
    kTrust,
    kMcp,
    kHotkeys,
    kComplete,
  };

  // ---- Lifecycle, settings, ReadModel & input (TuiApp.cpp) --------------
  void ApplySettingsAndResources(bool is_reload);
  void HandleTerminalColorReply(std::string_view raw_seq);
  void HandleRecordAppended(const pike::session::RecordAppended& payload);
  void HandleRunFinished(const pike::session::RunFinished& payload);
  void HandleSessionReplaced(const pike::session::SessionReplaced& payload);
  void OnEvent(const pike::session::ReadModelEvent& event);

  void OnResize();
  void OnInput();
  void OnEventInput(const InputEvent& event);
  void HandleMouse(const MouseEvent& m);
  bool HandleFullscreenScrollKey(const InputEvent& event);
  bool HandleAppShortcutKey(const InputEvent& event);
  void HandleEditorKey(const InputEvent& event);
  void OnKey(const InputEvent& event);

  void AfterEditorEdit();
  void ClearEditor();
  void CloseOverlay();
  void CloseCompletion();

  void CopySelectionOrLastAssistant();
  void CopyLastAssistantMessage();
  void OpenExternalEditor();
  void RequestExit(int code);

  // ---- Frame & dock rendering (TuiRender.cpp) ---------------------------
  void Render();
  void AppendStreamingDock(std::vector<std::string>& dock, int width);
  void AppendQueuedDock(std::vector<std::string>& dock, int width);
  int AppendEditorDock(std::vector<std::string>& dock,
                       CursorPosition& cursor_out, int wrap_width, int rows,
                       bool bash_mode);
  void AppendCompletionDock(std::vector<std::string>& dock, int width, int rows,
                            int visible_lines);
  void BuildDock(std::vector<std::string>& dock, CursorPosition& cursor_out,
                 int width, int rows);
  [[nodiscard]] std::string BuildFooterLine(int width);

  // ---- Completion, slash commands & actions (TuiCommands.cpp) -----------
  void DequeuePromptsToEditor();
  [[nodiscard]] std::vector<pike::ai::ThinkingLevel> AvailableThinkingLevels()
      const;
  void SetThinkingLevel(pike::ai::ThinkingLevel level);
  void CycleThinkingLevel();
  void CycleModel(int delta);
  void SelectModel(const std::string& model);
  void SelectModelByPattern(const std::string& pattern);

  void RefreshCompletion(bool allow_exact);
  void MoveCompletion(int delta);
  void AcceptCompletion();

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

  // ---- Overlays & selectors (TuiOverlays.cpp) ---------------------------
  [[nodiscard]] std::pair<std::string, std::string> OverlayHeaderMeta() const;
  void AppendSelectorBody(std::vector<std::string>& lines, int inner_w,
                          int max_h);
  [[nodiscard]] OverlaySpec BuildModalOverlay(int screen_width,
                                              int screen_height);
  [[nodiscard]] std::vector<std::size_t> FilteredSelectorIndices() const;

  void OpenModelSelector();
  void OpenThinkingSelector();
  void OpenScopedModelsOverlay();
  void ApplyScopedModels(bool persist);
  void OpenSettingsOverlay();
  void PopulateSettingsItems();
  bool CycleDisplaySetting(const std::string& key,
                           pike::config::UserSettingsPatch& patch,
                           std::string& next_status);
  bool CycleSessionSetting(const std::string& key,
                           pike::config::UserSettingsPatch& patch,
                           std::string& next_status);
  void CycleSettingItem(const std::string& key);
  void OpenSessionSelector(bool all_dirs);
  void OpenTreeSelector();
  void OpenForkSelector();
  void OpenTrustSelector();
  void PopulateMcpItems();
  void OpenMcpOverlay();
  void OpenHotkeysOverlay();

  bool HandleCompletionOverlayKey(const InputEvent& event);
  void HandleHotkeysOverlayKey(const InputEvent& event);
  void HandleTreeLabelOverlayKey(const InputEvent& event);
  bool HandleSessionOverlayKey(const InputEvent& event,
                               const std::vector<std::size_t>& visible);
  bool HandleScopedModelsOverlayKey(const InputEvent& event,
                                    const std::vector<std::size_t>& visible);
  bool HandleMcpOverlayKey(const InputEvent& event,
                           const std::vector<std::size_t>& visible);
  void ConfirmOverlaySelection(const SelectorItem& selected);
  bool HandleOverlayKey(const InputEvent& event);

  pike::frontend::FrontendRuntime& runtime_;
  RawTerminal& raw_terminal_;
  DifferentialRenderer& renderer_;
  std::size_t selector_index_{0};
  std::size_t completion_index_{0};
  pike::OpId lifetime_op_{0};
  pike::session::ReadModelSubscription subscription_{};
  FileSearchLimits completion_limits_{};
  InputHistory history_{};
  std::vector<SelectorItem> selector_items_{};
  std::vector<std::string> hotkey_lines_{};
  std::vector<CompletionItem> completion_items_{};
  std::string cli_tui_mode_{};
  std::string cli_use_theme_{};
  TerminalColors terminal_colors_{};
  std::string active_theme_selector_{"system"};
  std::string status_message_{};
  std::string pending_prompt_{};
  std::string overlay_filter_{};
  std::string pending_delete_session_{};
  std::string label_target_id_{};
  TerminalInputParser input_parser_{};
  PromptEditor editor_{};
  HistoryCursor history_cursor_{};
  CompletionRequest completion_request_{};
  KeybindingsManager keybindings_{};
  TranscriptView transcript_{};
  Theme theme_{};
  pike::session::ReadModelBase base_{};
  int editor_scroll_{0};
  int editor_wrap_width_{78};
  int hotkey_scroll_{0};
  int interrupt_retries_{0};
  int exit_code_{0};
  TerminalCapabilities caps_{};
  bool expand_tools_{false};
  bool hide_thinking_{false};
  Overlay overlay_{Overlay::kNone};
  bool session_all_dirs_{false};
  bool esc_timer_pending_{false};
  bool open_resume_picker_{false};
  bool exit_requested_{false};
  std::array<std::optional<RgbColor>, 16> pending_palette_{};
};

}  // namespace pike::tui::detail
