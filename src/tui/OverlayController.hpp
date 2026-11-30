#pragma once

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "TerminalInput.hpp"
#include "Theme.hpp"
#include "pike/ai/ModelCatalog.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/frontend/ProviderManager.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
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
  kProvider,
  kHotkeys,
  kComplete,
};

enum class TreeFilterMode : std::uint8_t {
  kDefault = 0,
  kNoTools,
  kUserOnly,
  kLabeledOnly,
  kAll,
};

[[nodiscard]] TreeFilterMode ParseTreeFilterMode(
    std::string_view value) noexcept;
[[nodiscard]] std::string_view TreeFilterModeName(TreeFilterMode mode) noexcept;

enum class TreeNodeKind : std::uint8_t {
  kRoot = 0,
  kUser,
  kAssistant,
  kToolResult,
  kBashExecution,
  kCustomMessage,
  kCompaction,
  kBranchSummary,
  kMetadata,
  kUsage,
};

struct TreeNode {
  std::string id{};
  std::string parent_id{};
  TreeNodeKind kind{TreeNodeKind::kMetadata};
  std::string role_tag{};
  std::string display_text{};
  std::string raw_copy_text{};
  std::string searchable_text{};
  std::optional<std::string> label{};
  std::string label_timestamp{};
  std::string timestamp{};
  std::int64_t timestamp_ms{0};
  bool is_active_leaf{false};
  bool on_active_branch{false};
  bool hide_in_default_unless_leaf{false};
};

struct BranchSwitchRequest {
  std::string record_id{};
  bool generate_summary{false};
  std::string summary_instructions{};
};

[[nodiscard]] std::vector<TreeNode> BuildTreeNodes(
    const pike::session::ReadModelBase& base);
[[nodiscard]] std::string ApplySelectedBg(std::string_view fitted,
                                          const Theme& theme);
[[nodiscard]] std::string WrapModalRow(std::string_view content,
                                       const Theme& theme, int inner_w);
[[nodiscard]] std::string StyleModalSelectedRow(std::string_view content,
                                                const Theme& theme,
                                                int inner_w);
inline void AppendModalItemRow(std::vector<std::string>& lines, bool selected,
                               std::string_view content, const Theme& theme,
                               int inner_w) {
  lines.push_back(selected ? StyleModalSelectedRow(content, theme, inner_w)
                           : WrapModalRow(content, theme, inner_w));
}
[[nodiscard]] inline std::string FormatModalCursor(bool selected,
                                                   const Theme& theme) {
  return selected ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
}
[[nodiscard]] inline std::string FormatModalLabel(bool selected,
                                                  std::string_view text,
                                                  const Theme& theme,
                                                  bool dimmed = false) {
  return selected
             ? theme.Bold(theme.Fg(ThemeToken::kAccent, text))
             : theme.Fg(dimmed ? ThemeToken::kDim : ThemeToken::kText, text);
}
[[nodiscard]] std::string FormatOverlayKeyLabel(
    const KeybindingsManager* keybindings, std::string_view action_id,
    std::string_view fallback);
inline constexpr int kDefaultOverlayPageStep = 10;

[[nodiscard]] std::string ToLowerAscii(std::string_view text);
[[nodiscard]] std::string_view TrimAsciiView(std::string_view text);
[[nodiscard]] std::size_t StepOverlayIndex(std::size_t current,
                                           std::size_t count, int delta);
[[nodiscard]] std::size_t PageOverlayIndex(std::size_t current,
                                           std::size_t count, int direction,
                                           int step = kDefaultOverlayPageStep);
[[nodiscard]] bool HandleOverlayListNavKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    std::size_t& index, std::size_t count);
[[nodiscard]] bool ApplyOverlayFilterKey(const InputEvent& event,
                                         std::string& filter);
void AppendOverlayFilterRow(std::vector<std::string>& lines,
                            std::string_view query, const Theme& theme,
                            int inner_w, std::string_view placeholder);
void AppendOverlayScrollIndicator(std::vector<std::string>& lines,
                                  std::size_t selected, int start, int end,
                                  int count, const Theme& theme, int inner_w);
[[nodiscard]] std::pair<int, int> ComputeOverlayWindow(int count,
                                                       std::size_t selected,
                                                       int visible_rows);

template <typename RenderRowFn>
void AppendModalWindowedList(std::vector<std::string>& lines, std::size_t count,
                             std::size_t& selected, int raw_list_rows,
                             const Theme& theme, int inner_w,
                             const RenderRowFn& render_row) {
  if (count == 0) {
    return;
  }
  selected = std::min(selected, count - 1);
  const int n = static_cast<int>(count);
  const int list_rows =
      n > raw_list_rows ? std::max(1, raw_list_rows - 1) : raw_list_rows;
  const auto [start, end] = ComputeOverlayWindow(n, selected, list_rows);
  for (int i = start; i < end; ++i) {
    const auto idx = static_cast<std::size_t>(i);
    const bool sel = idx == selected;
    AppendModalItemRow(lines, sel, render_row(idx, sel), theme, inner_w);
  }
  AppendOverlayScrollIndicator(lines, selected, start, end, n, theme, inner_w);
}

template <typename MakeTextFn>
[[nodiscard]] std::vector<std::size_t> FuzzyFilterAndSortIndices(
    std::size_t count, std::string_view query, const MakeTextFn& make_text) {
  std::vector<std::size_t> out;
  if (query.empty()) {
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      out.push_back(i);
    }
    return out;
  }
  struct Scored {
    double score{0.0};
    std::size_t idx{0};
  };
  std::vector<Scored> matches;
  for (std::size_t i = 0; i < count; ++i) {
    if (const FuzzyMatchResult res = FuzzyMatch(query, make_text(i));
        res.matches) {
      matches.push_back(Scored{.score = res.score, .idx = i});
    }
  }
  std::stable_sort(
      matches.begin(), matches.end(),
      [](const Scored& a, const Scored& b) { return a.score < b.score; });
  out.reserve(matches.size());
  for (const Scored& m : matches) {
    out.push_back(m.idx);
  }
  return out;
}
[[nodiscard]] std::string MakeFullModelId(std::string_view provider,
                                          std::string_view id);
[[nodiscard]] bool ModelsMatch(const pike::ai::ModelInfo& m,
                               std::string_view provider, std::string_view id);
void SortModelsByPriority(std::vector<pike::ai::ModelInfo>& models,
                          std::string_view current_provider,
                          std::string_view current_id,
                          std::string_view default_provider,
                          std::string_view default_id);
[[nodiscard]] std::string_view ThinkingLevelDescription(
    pike::ai::ThinkingLevel level) noexcept;

struct SelectorItem {
  std::string label{};
  std::string value{};
  std::string detail{};
  bool checked{false};
};

struct SettingsItemSpec {
  std::string key{};
  std::string label{};
  std::string value{};
  std::string description{};
  bool has_submenu{false};
};

enum class SettingsSubmenuKind : std::uint8_t {
  kNone = 0,
  kThemeSingle,
  kThemeAutomatic,
  kThemeAutoLightPick,
  kThemeAutoDarkPick,
  kModelThinkingModel,
  kModelThinkingLevel,
};

struct SettingsOverlayState {
  std::vector<SettingsItemSpec> items{};
  std::vector<std::string> available_themes{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::string current_provider{};
  std::string current_model_id{};
  std::string default_provider{};
  std::string default_model_id{};
  std::string global_default_thinking{"off"};
  std::map<std::string, std::string> model_thinking_levels{};
  ThemeAppearance terminal_appearance{ThemeAppearance::kDark};

  SettingsSubmenuKind submenu{SettingsSubmenuKind::kNone};
  std::size_t submenu_index{0};
  std::string submenu_filter{};
  std::string original_theme{"system"};
  std::string single_theme{"system"};
  std::string light_theme{"system"};
  std::string dark_theme{"system"};
  std::string selected_model_provider{};
  std::string selected_model_id{};
  std::vector<pike::ai::ThinkingLevel> selected_model_levels{};
  std::size_t saved_main_index{0};
};

struct ModelOverlayState {
  std::vector<pike::ai::ModelInfo> all_models{};
  std::vector<pike::ai::ModelInfo> scoped_models{};
  std::string current_provider{};
  std::string current_model_id{};
  std::string default_provider{};
  std::string default_model_id{};
  bool scope_scoped{false};
  std::string refresh_status{};
  bool refresh_success{false};
  std::string error_message{};
  std::vector<std::size_t> visible_indices{};
};

struct ScopedModelRow {
  std::string full_id{};
  pike::ai::ModelInfo model{};
  bool available{true};
  bool enabled{true};
};

struct ScopedModelsOverlayState {
  std::vector<pike::ai::ModelInfo> all_models{};
  std::vector<std::string> all_ids{};
  std::optional<std::vector<std::string>> enabled_ids{};
  bool is_dirty{false};
  std::string refresh_status{};
  bool refresh_success{false};
  bool refresh_warning{false};
  std::vector<ScopedModelRow> items{};
};

struct ThinkingOverlayState {
  std::vector<pike::ai::ThinkingLevel> levels{};
  std::string current_level{"off"};
  std::optional<std::string> default_level{};
  std::vector<std::size_t> visible_indices{};
};

struct McpOverlayState {
  std::vector<pike::session::ReadMcpServer> servers{};
  std::vector<std::size_t> visible_indices{};
  bool search_active{false};
};

enum class ProviderOverlayMode : std::uint8_t {
  kList = 0,
  kActions,
  kApiKeyInput,
  kAddName,
  kAddUrl,
  kAddProtocol,
  kAddAuthMode,
  kAddAuthValue,
  kAddConfirmHttp,
  kProbing,
};

struct ProviderOverlayEntry {
  pike::ai::ProviderStatus status{};
  bool has_stored_key{false};
  bool unreachable{false};
  std::string probe_note{};
  bool is_add_custom{false};
};

struct ProviderAddDraft {
  std::string name{};
  std::string base_url{};
  pike::ai::ProviderProtocol protocol{
      pike::ai::ProviderProtocol::kOpenAiChatCompletions};
  pike::frontend::ProviderAuthMode auth_mode{
      pike::frontend::ProviderAuthMode::kStoredKey};
  std::string api_key{};
  std::string api_key_env{};
  bool is_loopback{false};
  bool needs_http_confirm{false};
  bool allow_insecure_http{false};
};

enum class ProviderActionKind : std::uint8_t {
  kSetApiKey = 0,
  kTestConnection,
  kLogoutKey,
  kRemoveProvider,
};

struct ProviderOverlayAction {
  ProviderActionKind kind{ProviderActionKind::kSetApiKey};
  std::string label{};
  std::string detail{};
};

struct ProviderOverlayState {
  ProviderOverlayMode mode{ProviderOverlayMode::kList};
  std::vector<ProviderOverlayEntry> entries{};
  std::string target_provider{};
  std::vector<ProviderOverlayAction> actions{};
  std::size_t sub_index{0};
  std::string input_buffer{};
  // Stored in memory only during masked entry; never echoed or rendered.
  std::string secret_buffer{};
  ProviderAddDraft draft{};
  std::string status_banner{};
  bool status_is_error{false};
  bool status_is_success{false};
  std::string probing_message{};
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

// Narrow callback interface through which OverlayController emits high-level
// user intentions back to TuiController without exposing controller internals.
class OverlayHost {
 public:
  virtual ~OverlayHost() = default;

  virtual void OnSelectModel(const std::string& model) = 0;
  virtual void OnSelectDefaultModel(const std::string& provider,
                                    const std::string& model_id) = 0;
  virtual void OnSelectThinking(pike::ai::ThinkingLevel level) = 0;
  virtual void OnSaveDefaultThinking(pike::ai::ThinkingLevel level) = 0;
  virtual void OnApplyScopedModels(
      const std::optional<std::vector<std::string>>& enabled_model_ids,
      bool persist) = 0;
  virtual void OnCycleSetting(const std::string& key) = 0;
  virtual void OnPreviewTheme(const std::string& theme_selector) = 0;
  virtual void OnApplyTheme(const std::string& theme_selector) = 0;
  virtual void OnSetModelThinkingLevel(
      const std::string& provider, const std::string& model_id,
      const std::optional<pike::ai::ThinkingLevel>& level) = 0;
  virtual void OnSwitchBranch(const BranchSwitchRequest& request) = 0;
  virtual void OnSetEntryLabel(const std::string& target_id,
                               const std::optional<std::string>& label) = 0;
  virtual void OnCopyTreeNode(const std::string& text) = 0;
  virtual void OnForkSession(const std::string& entry_id) = 0;
  virtual void OnSetProjectTrust(const std::string& action) = 0;
  virtual void OnMcpSubcommand(const std::string& argument) = 0;
  virtual void OnProviderLogin(const std::string& /*name*/,
                               const std::string& /*api_key*/) {}
  virtual void OnProviderLogout(const std::string& /*name*/) {}
  virtual void OnProviderRemove(const std::string& /*name*/) {}
  virtual void OnProviderTest(const std::string& /*name*/) {}
  virtual void OnProviderAdd(const ProviderAddDraft& /*draft*/) {}
  virtual void OnProviderReload() {}
  virtual void OnSessionSelected(const std::string& value) = 0;
  virtual void OnToggleSessionScope(bool all_dirs) = 0;
  virtual void OnRenameSession(const std::string& path,
                               const std::string& new_name, bool all_dirs) = 0;
  virtual void OnDeleteSession(const std::string& path, bool all_dirs) = 0;
  virtual void OnAcceptCompletion(const CompletionRequest& request,
                                  const CompletionItem& item, bool submit) = 0;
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
  [[nodiscard]] std::string_view Filter() const noexcept {
    return kind_ == OverlayKind::kTree ? std::string_view{tree_.search_query}
                                       : std::string_view{filter_};
  }
  [[nodiscard]] TreeFilterMode ActiveTreeFilterMode() const noexcept {
    return tree_.filter_mode;
  }
  [[nodiscard]] bool TreeShowTimestamps() const noexcept {
    return tree_.show_timestamps;
  }
  [[nodiscard]] std::size_t TreeVisibleCount() const noexcept {
    return tree_.visible_rows.size();
  }
  [[nodiscard]] std::string_view TreeSelectedId() const noexcept {
    if (tree_.visible_rows.empty() ||
        tree_.selected_index >= tree_.visible_rows.size()) {
      return {};
    }
    return tree_.nodes[tree_.visible_rows[tree_.selected_index].node_index].id;
  }
  [[nodiscard]] bool IsTreeNodeFolded(std::string_view id) const {
    return tree_.folded_ids.contains(std::string{id});
  }
  [[nodiscard]] bool IsTreeSummaryPromptOpen() const noexcept {
    return kind_ == OverlayKind::kTree &&
           tree_.sub_mode != TreeSubMode::kBrowse;
  }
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
  [[nodiscard]] bool IsSettingsSubmenuOpen() const noexcept {
    return kind_ == OverlayKind::kSettings &&
           settings_.submenu != SettingsSubmenuKind::kNone;
  }
  [[nodiscard]] SettingsSubmenuKind SettingsSubmenu() const noexcept {
    return settings_.submenu;
  }
  [[nodiscard]] std::size_t SettingsSubmenuIndex() const noexcept {
    return settings_.submenu_index;
  }
  [[nodiscard]] std::string_view SettingsSubmenuFilter() const noexcept {
    return settings_.submenu_filter;
  }
  [[nodiscard]] const SettingsOverlayState& SettingsState() const noexcept {
    return settings_;
  }
  [[nodiscard]] const ModelOverlayState& ModelState() const noexcept {
    return model_;
  }
  [[nodiscard]] bool ModelScopeIsScoped() const noexcept {
    return model_.scope_scoped;
  }
  [[nodiscard]] const ScopedModelsOverlayState& ScopedModelsState()
      const noexcept {
    return scoped_models_;
  }
  [[nodiscard]] bool ScopedModelsDirty() const noexcept {
    return scoped_models_.is_dirty;
  }
  [[nodiscard]] const std::optional<std::vector<std::string>>&
  ScopedModelsEnabledIds() const noexcept {
    return scoped_models_.enabled_ids;
  }
  [[nodiscard]] const std::vector<ScopedModelRow>& ScopedModelRows()
      const noexcept {
    return scoped_models_.items;
  }
  [[nodiscard]] const ThinkingOverlayState& ThinkingState() const noexcept {
    return thinking_;
  }
  [[nodiscard]] const McpOverlayState& McpState() const noexcept {
    return mcp_;
  }
  [[nodiscard]] bool McpSearchActive() const noexcept {
    return mcp_.search_active;
  }
  [[nodiscard]] const ProviderOverlayState& ProviderState() const noexcept {
    return provider_;
  }
  [[nodiscard]] ProviderOverlayMode ProviderMode() const noexcept {
    return provider_.mode;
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
  void OpenSettingsOverlay(SettingsOverlayState state);
  void RefreshSettingsOverlay(
      std::vector<SettingsItemSpec> items,
      std::map<std::string, std::string> model_thinking_levels,
      std::string global_default_thinking);
  void OpenModelOverlay(ModelOverlayState state);
  void RefreshModelOverlay(std::vector<pike::ai::ModelInfo> all_models,
                           std::vector<pike::ai::ModelInfo> scoped_models,
                           std::string refresh_status, bool refresh_success,
                           std::string error_message);
  void OpenScopedModelsOverlay(ScopedModelsOverlayState state);
  void RefreshScopedModelsOverlay(std::vector<pike::ai::ModelInfo> all_models,
                                  std::string refresh_status,
                                  bool refresh_success, bool refresh_warning);
  void OpenThinkingOverlay(ThinkingOverlayState state);
  void OpenMcpOverlay(std::vector<pike::session::ReadMcpServer> servers);
  void RefreshMcpOverlay(std::vector<pike::session::ReadMcpServer> servers);
  void OpenProviderOverlay(std::vector<ProviderOverlayEntry> entries,
                           std::string status_banner = {},
                           bool status_is_error = false,
                           bool status_is_success = false,
                           std::string initial_login_provider = {});
  void RefreshProviderOverlay(std::vector<ProviderOverlayEntry> entries,
                              std::string status_banner = {},
                              bool status_is_error = false,
                              bool status_is_success = false,
                              bool return_to_list = true);
  void SetProviderProbing(std::string message);
  void SetProviderError(
      std::string error_message,
      std::optional<ProviderOverlayMode> fallback_mode = std::nullopt);
  void OpenTreeOverlay(
      std::vector<TreeNode> nodes, std::string active_leaf_id,
      TreeFilterMode initial_filter_mode = TreeFilterMode::kDefault,
      std::string_view initial_selected_id = {});
  void RefreshTreeNodes(std::vector<TreeNode> nodes, std::string active_leaf_id,
                        std::string_view focus_id = {});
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
      int screen_width, int screen_height,
      const KeybindingsManager* keybindings = nullptr);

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
  void ConfirmSelection(const SelectorItem& selected, OverlayHost& host);

  // ---- Rich selector overlays (SelectorOverlays.cpp) ---------------------
  void ResetSelectorOverlayStates();
  [[nodiscard]] std::string BuildSettingsTitle() const;
  [[nodiscard]] std::string BuildSettingsFooter(
      const KeybindingsManager* keybindings) const;
  void AppendSettingsOverlayBody(std::vector<std::string>& lines,
                                 const Theme& theme, int inner_w, int max_h);
  void HandleSettingsKey(const InputEvent& event,
                         const KeybindingsManager& keybindings,
                         OverlayHost& host);

  [[nodiscard]] std::string BuildModelTitle() const;
  [[nodiscard]] std::string BuildModelFooter(
      const KeybindingsManager* keybindings) const;
  void AppendModelOverlayBody(std::vector<std::string>& lines,
                              const Theme& theme, int inner_w, int max_h,
                              const KeybindingsManager* keybindings);
  void HandleModelKey(const InputEvent& event,
                      const KeybindingsManager& keybindings, OverlayHost& host);

  [[nodiscard]] std::string BuildScopedModelsFooter(
      const KeybindingsManager* keybindings, const Theme& theme,
      int inner_w) const;
  void AppendScopedModelsOverlayBody(std::vector<std::string>& lines,
                                     const Theme& theme, int inner_w, int max_h,
                                     const KeybindingsManager* keybindings);
  void HandleScopedModelsOverlayKey(const InputEvent& event,
                                    const KeybindingsManager& keybindings,
                                    OverlayHost& host);

  [[nodiscard]] std::string BuildThinkingFooter(
      const KeybindingsManager* keybindings) const;
  void AppendThinkingOverlayBody(std::vector<std::string>& lines,
                                 const Theme& theme, int inner_w, int max_h,
                                 const KeybindingsManager* keybindings);
  void HandleThinkingKey(const InputEvent& event,
                         const KeybindingsManager& keybindings,
                         OverlayHost& host);

  void AppendMcpOverlayBody(std::vector<std::string>& lines, const Theme& theme,
                            int inner_w, int max_h);
  void HandleMcpOverlayKey(const InputEvent& event,
                           const KeybindingsManager& keybindings,
                           const pike::session::ReadModelBase& base,
                           OverlayHost& host);

  // ---- /provider overlay (ProviderOverlay.cpp) ---------------------------
  void ResetProviderState();
  [[nodiscard]] std::string BuildProviderTitle() const;
  [[nodiscard]] std::string BuildProviderFooter(
      const KeybindingsManager* keybindings) const;
  void AppendProviderOverlayBody(std::vector<std::string>& lines,
                                 const Theme& theme, int inner_w, int max_h);
  void HandleProviderOverlayKey(const InputEvent& event,
                                const KeybindingsManager& keybindings,
                                OverlayHost& host);

  // Implemented in src/tui/TreeOverlay.cpp.
  void ResetTreeState();
  void PopulateTreeGraph(std::vector<TreeNode> nodes,
                         std::string active_leaf_id);
  [[nodiscard]] std::pair<std::string, std::string> TreeOverlayHeaderMeta()
      const;
  void AppendTreeSummaryChoiceBody(std::vector<std::string>& lines,
                                   const Theme& theme, int inner_w) const;
  void AppendTreeSummaryInputBody(std::vector<std::string>& lines,
                                  const Theme& theme, int inner_w) const;
  void AppendTreeOverlayBody(std::vector<std::string>& lines,
                             const pike::session::ReadModelBase& base,
                             const Theme& theme, int inner_w, int max_h);
  void HandleTreeKey(const InputEvent& event,
                     const KeybindingsManager& keybindings,
                     const pike::session::ReadModelBase& base,
                     OverlayHost& host);
  void RebuildTreeView();
  [[nodiscard]] std::pair<std::vector<std::size_t>,
                          std::unordered_map<std::string, std::size_t>>
  CollectVisibleTreeIndices() const;
  void LayoutVisibleTreeRows(
      const std::vector<std::size_t>& visible_indices,
      const std::unordered_map<std::string, std::size_t>& hidden_counts);
  [[nodiscard]] std::size_t FindNearestVisibleTreeIndex(
      std::string_view entry_id) const;
  [[nodiscard]] bool HasAbandonedBranchRecords(
      std::string_view target_id) const;
  void SelectVisibleTreeIndex(std::size_t index, OverlayHost& host);
  void ApplyTreeFilterMode(TreeFilterMode mode, OverlayHost& host);
  bool HandleTreeNavigationKey(const InputEvent& event,
                               const KeybindingsManager& keybindings,
                               OverlayHost& host);
  bool HandleTreeFilterKey(const InputEvent& event,
                           const KeybindingsManager& keybindings,
                           OverlayHost& host);
  bool HandleTreeActionKey(const InputEvent& event,
                           const KeybindingsManager& keybindings,
                           const pike::session::ReadModelBase& base,
                           OverlayHost& host);
  void HandleTreeBrowseKey(const InputEvent& event,
                           const KeybindingsManager& keybindings,
                           const pike::session::ReadModelBase& base,
                           OverlayHost& host);
  void HandleTreeSummaryChoiceKey(const InputEvent& event,
                                  const KeybindingsManager& keybindings,
                                  OverlayHost& host);
  void HandleTreeSummaryInputKey(const InputEvent& event,
                                 const KeybindingsManager& keybindings,
                                 OverlayHost& host);

  enum class TreeSubMode : std::uint8_t {
    kBrowse = 0,
    kSummaryChoice,
    kSummaryCustomInput,
  };

  struct TreeGutterInfo {
    int position{0};
    bool show{false};
  };

  struct TreeFlatRow {
    std::size_t node_index{0};
    int indent{0};
    bool show_connector{false};
    bool is_last{false};
    std::vector<TreeGutterInfo> gutters{};
    bool is_virtual_root_child{false};
    std::size_t hidden_descendants{0};
  };
  [[nodiscard]] static std::string BuildTreePrefix(const TreeFlatRow& row,
                                                   bool multiple_roots);

  struct TreeState {
    std::vector<TreeNode> nodes{};
    std::unordered_map<std::string, std::size_t> id_to_index{};
    std::unordered_set<std::string> active_path_ids{};
    std::string active_leaf_id{};
    std::vector<std::size_t> flat_order{};
    std::vector<TreeFlatRow> visible_rows{};
    std::unordered_map<std::string, std::string> visible_parent{};
    std::unordered_map<std::string, std::vector<std::string>>
        visible_children{};
    std::unordered_set<std::string> folded_ids{};
    TreeFilterMode filter_mode{TreeFilterMode::kDefault};
    std::string search_query{};
    std::size_t selected_index{0};
    std::string last_selected_id{};
    bool multiple_roots{false};
    bool show_timestamps{false};
    TreeSubMode sub_mode{TreeSubMode::kBrowse};
    std::string pending_target_id{};
    std::size_t summary_choice_index{0};
    std::string summary_instructions{};
  };

  OverlayKind kind_{OverlayKind::kNone};
  TreeState tree_{};
  SettingsOverlayState settings_{};
  ModelOverlayState model_{};
  ScopedModelsOverlayState scoped_models_{};
  ThinkingOverlayState thinking_{};
  McpOverlayState mcp_{};
  ProviderOverlayState provider_{};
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
