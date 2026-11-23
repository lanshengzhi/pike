#pragma once

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "TerminalInput.hpp"
#include "Theme.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/session/ReadModel.hpp"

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
  bool HandleSessionKey(const InputEvent& event,
                        const KeybindingsManager& keybindings,
                        const pike::session::ReadModelBase& base,
                        const std::vector<std::size_t>& visible,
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
  std::string pending_delete_session_{};
  std::string label_target_id_{};
  bool session_all_dirs_{false};
  std::vector<std::string> hotkey_lines_{};
  int hotkey_scroll_{0};
  CompletionRequest completion_request_{};
  std::vector<CompletionItem> completion_items_{};
  std::size_t completion_index_{0};
  int autocomplete_max_visible_{5};
};

}  // namespace pike::tui::detail
