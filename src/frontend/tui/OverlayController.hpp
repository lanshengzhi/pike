#pragma once

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "TerminalInput.hpp"
#include "Theme.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {

enum class OverlayKind : std::uint8_t {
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

struct SelectorItem {
  std::string label{};
  std::string value{};
  std::string detail{};
  bool checked{false};
};

enum class SessionSortMode : std::uint8_t {
  kThreaded = 0,
  kRecent,
  kMessages,
};

struct SessionRow {
  bool is_new_session{false};
  std::size_t summary_index{0};
  int depth{0};
  bool is_last{true};
  std::vector<bool> ancestor_continues{};
};

struct SessionSelectionTarget {
  bool preserve_new_session{false};
  std::string preserve_path{};
  std::string preserve_id{};
};

struct SessionOverlayState {
  bool all_dirs{false};
  std::vector<pike::session::SessionSummary> summaries{};
  std::vector<SessionRow> rows{};
  SessionSortMode sort_mode{SessionSortMode::kThreaded};
  bool named_only{false};
  bool show_path{false};
  bool renaming{false};
  std::string rename_target_path{};
  std::string rename_buffer{};
  std::string pending_delete_path{};
  std::string search_error{};
};

[[nodiscard]] std::string WrapModalRow(std::string_view content,
                                       const Theme& theme, int inner_w);

// Narrow callback interface through which OverlayController emits high-level
// user intentions back to TuiController without exposing controller internals.
class OverlayHost {
 public:
  virtual ~OverlayHost() = default;

  virtual void OnSelectModel(const std::string& model) = 0;
  virtual void OnSelectThinking(pike::ai::ThinkingLevel level) = 0;
  virtual void OnApplyScopedModels(const std::vector<SelectorItem>& items,
                                   bool persist) = 0;
  virtual void OnCycleSetting(const std::string& key) = 0;
  virtual void OnSwitchBranch(const std::string& record_id) = 0;
  virtual void OnSetEntryLabel(const std::string& target_id,
                               const std::optional<std::string>& label) = 0;
  virtual void OnForkSession(const std::string& entry_id) = 0;
  virtual void OnSetProjectTrust(const std::string& action) = 0;
  virtual void OnMcpSubcommand(const std::string& argument) = 0;
  virtual void OnSessionSelected(const std::string& value) = 0;
  virtual void OnToggleSessionScope(bool all_dirs) = 0;
  virtual void OnRenameSession(const std::string& path,
                               const std::string& new_name, bool all_dirs) = 0;
  virtual void OnDeleteSession(const std::string& path, bool all_dirs) = 0;
  virtual void OnAcceptCompletion(const CompletionRequest& request,
                                  const CompletionItem& item) = 0;
  virtual void OnRefreshCompletion(bool allow_exact) = 0;
  virtual void OnStatusMessage(std::string message) = 0;
  virtual void OnRequestRender() = 0;
};

// Owns all modal overlay and inline completion state, rendering, and keyboard
// routing. Encapsulates the 12 overlay/completion fields previously scattered
// across TuiApp.
class OverlayController {
 public:
  [[nodiscard]] OverlayKind Kind() const noexcept { return kind_; }
  [[nodiscard]] bool IsOpen() const noexcept {
    return kind_ != OverlayKind::kNone;
  }
  [[nodiscard]] bool IsModalOpen() const noexcept {
    return kind_ != OverlayKind::kNone && kind_ != OverlayKind::kComplete;
  }
  [[nodiscard]] bool IsCompletionOpen() const noexcept {
    return kind_ == OverlayKind::kComplete;
  }
  [[nodiscard]] std::string_view Filter() const noexcept { return filter_; }
  [[nodiscard]] bool SessionAllDirs() const noexcept {
    return session_.all_dirs;
  }
  [[nodiscard]] SessionSortMode SessionSort() const noexcept {
    return session_.sort_mode;
  }
  [[nodiscard]] bool SessionNamedOnly() const noexcept {
    return session_.named_only;
  }
  [[nodiscard]] bool SessionShowPath() const noexcept {
    return session_.show_path;
  }
  [[nodiscard]] bool IsSessionRenaming() const noexcept {
    return session_.renaming;
  }
  [[nodiscard]] std::string_view SessionRenameBuffer() const noexcept {
    return session_.rename_buffer;
  }
  [[nodiscard]] std::string_view PendingDeleteSession() const noexcept {
    return session_.pending_delete_path;
  }
  [[nodiscard]] const std::vector<SessionRow>& SessionRows() const noexcept {
    return session_.rows;
  }
  [[nodiscard]] const std::vector<pike::session::SessionSummary>&
  SessionSummaries() const noexcept {
    return session_.summaries;
  }
  [[nodiscard]] std::size_t SelectorIndex() const noexcept {
    return selector_index_;
  }
  void SetAutocompleteMaxVisible(int max_visible) noexcept {
    autocomplete_max_visible_ = std::max(1, max_visible);
  }
  [[nodiscard]] int AutocompleteMaxVisible() const noexcept {
    return autocomplete_max_visible_;
  }
  [[nodiscard]] std::size_t CompletionIndex() const noexcept {
    return completion_index_;
  }
  [[nodiscard]] const std::vector<CompletionItem>& CompletionItems()
      const noexcept {
    return completion_items_;
  }

  void Close();
  void CloseCompletion();

  void OpenSelector(OverlayKind kind, std::vector<SelectorItem> items,
                    std::size_t initial_index = 0,
                    bool session_all_dirs = false);
  void OpenSessionOverlay(std::vector<pike::session::SessionSummary> sessions,
                          bool all_dirs,
                          std::string_view current_session_path = {},
                          std::string_view current_session_id = {});
  void RefreshSessionOverlay(
      std::vector<pike::session::SessionSummary> sessions, bool all_dirs);
  void UpdateSelectorItems(std::vector<SelectorItem> items);
  void OpenHotkeys(std::vector<std::string> lines);
  void OpenCompletion(CompletionRequest request,
                      std::vector<CompletionItem> items);

  [[nodiscard]] std::optional<OverlaySpec> BuildModalOverlay(
      const pike::session::ReadModelBase& base, const Theme& theme,
      int screen_width, int screen_height);

  void AppendCompletionDock(std::vector<std::string>& dock, const Theme& theme,
                            int width, int rows, int visible_lines) const;

  bool HandleKey(const InputEvent& event, const KeybindingsManager& keybindings,
                 const pike::session::ReadModelBase& base, OverlayHost& host);

 private:
  [[nodiscard]] std::pair<std::string, std::string> OverlayHeaderMeta(
      const pike::session::ReadModelBase& base) const;
  [[nodiscard]] std::vector<std::size_t> FilteredSelectorIndices() const;
  void AppendSelectorBody(std::vector<std::string>& lines, const Theme& theme,
                          int inner_w, int max_h);

  // ---- /resume session selector (SessionOverlay.cpp) ---------------------
  void ResetSessionState();
  [[nodiscard]] SessionSelectionTarget CaptureSessionSelection() const;
  void RebuildSessionRows(const SessionSelectionTarget& target = {});
  [[nodiscard]] std::pair<std::string, std::string> SessionHeaderMeta() const;
  void AppendSessionOverlayBody(std::vector<std::string>& lines,
                                const pike::session::ReadModelBase& base,
                                const Theme& theme, int inner_w, int max_h);
  void HandleSessionOverlayKey(const InputEvent& event,
                               const KeybindingsManager& keybindings,
                               const pike::session::ReadModelBase& base,
                               OverlayHost& host);
  void StartSessionDeleteConfirmation(const pike::session::ReadModelBase& base,
                                      OverlayHost& host);

  void MoveCompletion(int delta, OverlayHost& host);
  void PageCompletion(int direction, OverlayHost& host);
  bool HandleCompletionKey(const InputEvent& event,
                           const KeybindingsManager& keybindings,
                           OverlayHost& host);
  void HandleHotkeysKey(const InputEvent& event,
                        const KeybindingsManager& keybindings,
                        OverlayHost& host);
  void HandleTreeLabelKey(const InputEvent& event,
                          const KeybindingsManager& keybindings,
                          OverlayHost& host);
  bool HandleScopedModelsKey(const InputEvent& event,
                             const KeybindingsManager& keybindings,
                             const std::vector<std::size_t>& visible,
                             OverlayHost& host);
  bool HandleMcpKey(const InputEvent& event,
                    const pike::session::ReadModelBase& base,
                    const std::vector<std::size_t>& visible, OverlayHost& host);
  void ConfirmSelection(const SelectorItem& selected, OverlayHost& host);

  OverlayKind kind_{OverlayKind::kNone};
  std::vector<SelectorItem> selector_items_{};
  std::size_t selector_index_{0};
  std::string filter_{};
  std::string label_target_id_{};
  SessionOverlayState session_{};
  std::vector<std::string> hotkey_lines_{};
  int hotkey_scroll_{0};
  CompletionRequest completion_request_{};
  std::vector<CompletionItem> completion_items_{};
  std::size_t completion_index_{0};
  int autocomplete_max_visible_{5};
};

}  // namespace pike::tui::detail
