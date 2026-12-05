#pragma once

#include "Completion.hpp"
#include "DifferentialRenderer.hpp"
#include "Keybindings.hpp"
#include "TerminalInput.hpp"
#include "Theme.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ProviderTypes.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionDirectory.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::tui::detail {

class TuiController;
class OverlayEngine;

inline constexpr int kDefaultOverlayPageStep = 10;

void WipeSecretString(std::string& secret) noexcept;
[[nodiscard]] std::size_t StepIndex(std::size_t current, std::size_t count,
                                    int delta) noexcept;
[[nodiscard]] std::size_t PageIndex(
    std::size_t current, std::size_t count, int direction,
    int step = kDefaultOverlayPageStep) noexcept;
[[nodiscard]] std::pair<int, int> ComputeWindow(int count, std::size_t selected,
                                                int visible_rows) noexcept;
[[nodiscard]] std::string MakeFullModelId(std::string_view provider,
                                          std::string_view id);
[[nodiscard]] std::string KeyLabel(const KeybindingsManager* kb,
                                   std::string_view action,
                                   std::string_view fallback);
[[nodiscard]] std::string Cursor(bool sel, const Theme& t,
                                 std::string_view glyph = "→ ");
[[nodiscard]] std::string Label(bool sel, std::string_view text, const Theme& t,
                                bool dim = false);
[[nodiscard]] std::string CheckMark(bool on, const Theme& t);
[[nodiscard]] inline bool IsPlainText(const InputEvent& ev,
                                      std::string_view text) noexcept {
  return ev.key == Key::kText && !ev.ctrl && !ev.alt && ev.text == text;
}

template <typename Pred>
[[nodiscard]] std::optional<std::size_t> FindIndexIf(std::size_t count,
                                                     const Pred& pred) {
  for (std::size_t i = 0; i < count; ++i) {
    if (pred(i)) return i;
  }
  return std::nullopt;
}

template <typename MakeTextFn>
[[nodiscard]] std::vector<std::size_t> FuzzyFilterIndices(
    std::size_t count, std::string_view query, const MakeTextFn& make_text) {
  std::vector<std::size_t> out;
  if (query.empty()) {
    out.reserve(count);
    for (std::size_t i = 0; i < count; ++i) out.push_back(i);
    return out;
  }
  std::vector<std::pair<double, std::size_t>> matches;
  for (std::size_t i = 0; i < count; ++i) {
    if (const auto res = FuzzyMatch(query, make_text(i)); res.matches) {
      matches.emplace_back(res.score, i);
    }
  }
  std::stable_sort(matches.begin(), matches.end(),
                   [](auto a, auto b) { return a.first < b.first; });
  out.reserve(matches.size());
  for (const auto& [_, idx] : matches) out.push_back(idx);
  return out;
}

template <typename MakeTextFn>
[[nodiscard]] std::vector<std::size_t> FilterPreserveOrder(
    std::size_t count, std::string_view query, const MakeTextFn& make_text) {
  std::vector<std::size_t> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    if (query.empty() || FuzzyMatch(query, make_text(i)).matches) {
      out.push_back(i);
    }
  }
  return out;
}

class ModalFrame {
 public:
  ModalFrame(const Theme& theme, int screen_w, int screen_h,
             std::string_view title);

  [[nodiscard]] const Theme& theme() const noexcept { return theme_; }
  [[nodiscard]] int inner_w() const noexcept { return inner_w_; }
  [[nodiscard]] int max_h() const noexcept { return max_h_; }
  [[nodiscard]] int avail_body() const noexcept {
    return std::max(1, max_h_ - 4);
  }

  void ItemRow(bool selected, std::string_view content);
  void Row(std::string_view content) { ItemRow(false, content); }
  void Blank() { Row(""); }
  void Muted(std::string_view text) {
    Row(theme_.Fg(ThemeToken::kMuted, text));
  }
  void Dim(std::string_view text) { Row(theme_.Dim(text)); }
  void StatusBanner(std::string_view text, ThemeToken color);
  void InputRow(std::string_view label, std::string_view value,
                ThemeToken label_color = ThemeToken::kAccent);
  void WrappedBlock(std::string_view text, int max_lines,
                    ThemeToken color = ThemeToken::kMuted);
  void Footer(std::string_view text, bool raw_styled = false,
              bool wrap = false);
  [[nodiscard]] OverlaySpec Finish();

 private:
  [[nodiscard]] std::string BorderLine(const char* left,
                                       const char* right) const;

  const Theme& theme_;
  int box_w_{24};
  int inner_w_{20};
  int max_h_{6};
  std::vector<std::string> lines_{};
};

struct TextInputOptions {
  bool allow_ctrl_u{false};
  bool allow_ctrl_w{false};
  bool allow_paste{false};
  bool ignore_newlines{true};
  bool match_backspace_action{false};
};

struct TextInputState {
  std::string value{};
  bool masked{false};

  void Clear() noexcept { value.clear(); }
  void Wipe() noexcept { WipeSecretString(value); }
  [[nodiscard]] bool Empty() const noexcept { return value.empty(); }
  [[nodiscard]] std::string DisplayValue() const;
  bool HandleKey(const InputEvent& event, std::string_view key_id,
                 const KeybindingsManager& kb, TextInputOptions opts = {});
};

enum class ListKeyAction : std::uint8_t {
  kUnhandled = 0,
  kRedraw,
  kClose,
  kFilterChanged,
};

struct OverlayRenderCtx {
  const pike::session::ReadModelBase& base;
  const Theme& theme;
  int screen_w{0};
  int screen_h{0};
  const KeybindingsManager* kb{nullptr};
};

struct OverlayKeyCtx {
  const InputEvent& event;
  std::string_view key_id;
  const KeybindingsManager& kb;
  const pike::session::ReadModelBase& base;
  OverlayEngine& engine;
  TuiController& controller;
};

struct FilteredListState {
  std::size_t index{0};
  TextInputState filter{};

  void Clamp(std::size_t count) noexcept {
    index = count == 0 ? 0 : std::min(index, count - 1);
  }
  bool HandleNavKey(std::string_view key_id, const KeybindingsManager& kb,
                    std::size_t count,
                    int page_step = kDefaultOverlayPageStep) noexcept;
  ListKeyAction HandleStandardKeys(const InputEvent& event,
                                   std::string_view key_id,
                                   const KeybindingsManager& kb,
                                   std::size_t count,
                                   bool esc_clears_filter = false,
                                   bool handle_ctrl_c = true,
                                   TextInputOptions input_opts = {});
  void RenderFilterRow(ModalFrame& frame, std::string_view placeholder,
                       std::string_view prefix = "search: ") const;

  template <typename RenderRowFn>
  void RenderWindowed(ModalFrame& frame, std::size_t count, int raw_rows,
                      const RenderRowFn& render_row) {
    if (count == 0) return;
    Clamp(count);
    const int n = static_cast<int>(count);
    const int list_rows = n > raw_rows ? std::max(1, raw_rows - 1) : raw_rows;
    const auto [start, end] = ComputeWindow(n, index, list_rows);
    for (int i = start; i < end; ++i) {
      const auto idx = static_cast<std::size_t>(i);
      frame.ItemRow(idx == index, render_row(idx, idx == index));
    }
    if (start > 0 || end < n) {
      frame.Muted("  (" + std::to_string(index + 1) + "/" + std::to_string(n) +
                  ")");
    }
  }
};

void DispatchStandardListKeys(FilteredListState& list, const OverlayKeyCtx& ctx,
                              std::size_t count,
                              const std::function<void()>& on_filter,
                              bool esc_clears_filter = false,
                              bool handle_ctrl_c = true,
                              TextInputOptions input_opts = {});

// ---- Domain Types & Overlay Variant States --------------------------------

enum class TreeFilterMode : std::uint8_t {
  kDefault = 0,
  kNoTools,
  kUserOnly,
  kLabeledOnly,
  kAll,
};

[[nodiscard]] TreeFilterMode ParseTreeFilterMode(
    std::string_view value) noexcept;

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
  std::string id{}, parent_id{};
  TreeNodeKind kind{TreeNodeKind::kMetadata};
  std::string role_tag{}, display_text{}, raw_copy_text{}, searchable_text{};
  std::optional<std::string> label{};
  std::string label_timestamp{}, timestamp{};
  std::int64_t timestamp_ms{0};
  bool is_active_leaf{false}, on_active_branch{false};
  bool hide_in_default_unless_leaf{false};
};

struct BranchSwitchRequest {
  std::string record_id{};
  bool generate_summary{false};
  std::string summary_instructions{};
};

[[nodiscard]] std::vector<TreeNode> BuildTreeNodes(
    const pike::session::ReadModelBase& base);

struct SelectorItem {
  std::string label{}, value{}, detail{};
};

struct SettingsItemSpec {
  std::string key{}, label{}, value{}, description{};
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

struct ScopedModelRow {
  std::string full_id{};
  pike::ai::ModelInfo model{};
  bool available{true}, enabled{true};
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
  bool has_stored_key{false}, unreachable{false};
  std::string probe_note{};
  bool is_add_custom{false};
};

struct ProviderAddDraft {
  std::string name{}, base_url{};
  pike::ai::ProviderProtocol protocol{
      pike::ai::ProviderProtocol::kOpenAiChatCompletions};
  pike::ai::ProviderAuthMode auth_mode{pike::ai::ProviderAuthMode::kStoredKey};
  std::string api_key{}, api_key_env{};
  bool is_loopback{false}, needs_http_confirm{false};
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
  std::string label{}, detail{};
};

enum class SessionSortMode : std::uint8_t { kThreaded = 0, kRecent, kMessages };

struct SessionRow {
  bool is_new_session{false};
  std::size_t summary_index{0};
  int depth{0};
  bool is_last{true};
  std::vector<bool> ancestor_continues{};
};

struct CompletionOverlay {
  CompletionRequest request{};
  std::vector<CompletionItem> items{};
  std::size_t index{0};
};

struct HotkeysOverlay {
  std::vector<std::string> lines{};
  int scroll{0};
};

struct SimpleSelectorOverlay {
  enum class Kind : std::uint8_t { kFork = 0, kTrust };
  Kind kind{Kind::kFork};
  std::vector<SelectorItem> items{};
  FilteredListState list{};
};

struct SettingsOverlay {
  std::vector<SettingsItemSpec> items{};
  std::vector<std::string> available_themes{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::string current_provider{}, current_model_id{};
  std::string default_provider{}, default_model_id{};
  std::string global_default_thinking{"off"};
  std::map<std::string, std::string> model_thinking_levels{};
  ThemeAppearance terminal_appearance{ThemeAppearance::kDark};
  FilteredListState main{};
  SettingsSubmenuKind submenu{SettingsSubmenuKind::kNone};
  FilteredListState sub{};
  std::string original_theme{"system"}, single_theme{"system"};
  std::string light_theme{"system"}, dark_theme{"system"};
  std::string selected_model_provider{}, selected_model_id{};
  std::vector<pike::ai::ThinkingLevel> selected_model_levels{};
  std::size_t saved_main_index{0};
};

struct ModelOverlay {
  std::vector<pike::ai::ModelInfo> all_models{}, scoped_models{};
  std::string current_provider{}, current_model_id{};
  std::string default_provider{}, default_model_id{};
  bool scope_scoped{false};
  std::string refresh_status{};
  bool refresh_success{false};
  std::string error_message{};
  std::vector<std::size_t> visible_indices{};
  FilteredListState list{};
};

struct ScopedModelsOverlay {
  std::vector<pike::ai::ModelInfo> all_models{};
  std::vector<std::string> all_ids{};
  std::optional<std::vector<std::string>> enabled_ids{};
  bool is_dirty{false};
  std::string refresh_status{};
  ThemeToken refresh_color{ThemeToken::kMuted};
  std::vector<ScopedModelRow> items{};
  FilteredListState list{};
};

struct ThinkingOverlay {
  std::vector<pike::ai::ThinkingLevel> levels{};
  std::string current_level{"off"};
  std::optional<std::string> default_level{};
  std::vector<std::size_t> visible_indices{};
  FilteredListState list{};
};

struct McpOverlay {
  std::vector<pike::tools::McpServerSnapshot> servers{};
  std::vector<std::size_t> visible_indices{};
  bool search_active{false};
  FilteredListState list{};
};

struct ProviderOverlay {
  ProviderOverlayMode mode{ProviderOverlayMode::kList};
  std::vector<ProviderOverlayEntry> entries{};
  std::size_t list_index{0};
  std::string target_provider{};
  std::vector<ProviderOverlayAction> actions{};
  std::size_t sub_index{0};
  TextInputState input{};
  TextInputState secret{.masked = true};
  ProviderAddDraft draft{};
  std::string status_banner{};
  ThemeToken status_color{ThemeToken::kMuted};
  std::string probing_message{};

  ProviderOverlay() = default;
  ~ProviderOverlay() {
    secret.Wipe();
    WipeSecretString(draft.api_key);
  }
  ProviderOverlay(ProviderOverlay&&) noexcept = default;
  ProviderOverlay& operator=(ProviderOverlay&&) noexcept = default;
  ProviderOverlay(const ProviderOverlay&) = delete;
  ProviderOverlay& operator=(const ProviderOverlay&) = delete;
};

struct SessionOverlay {
  bool all_dirs{false};
  std::vector<pike::session::SessionSummary> summaries{};
  std::vector<SessionRow> rows{};
  SessionSortMode sort_mode{SessionSortMode::kThreaded};
  bool named_only{false}, show_path{false}, renaming{false};
  std::string rename_target_path{};
  TextInputState rename_input{};
  std::string pending_delete_path{}, search_error{};
  FilteredListState list{};
};

struct TreeOverlay {
  enum class SubMode : std::uint8_t {
    kBrowse = 0,
    kSummaryChoice,
    kSummaryCustomInput,
    kLabelInput,
  };
  struct GutterInfo {
    int position{0};
    bool show{false};
  };
  struct FlatRow {
    std::size_t node_index{0};
    int indent{0};
    bool show_connector{false}, is_last{false};
    std::vector<GutterInfo> gutters{};
    bool is_virtual_root_child{false};
    std::size_t hidden_descendants{0};
  };

  std::vector<TreeNode> nodes{};
  std::unordered_map<std::string, std::size_t> id_to_index{};
  std::unordered_set<std::string> active_path_ids{};
  std::string active_leaf_id{};
  std::vector<std::size_t> flat_order{};
  std::vector<FlatRow> visible_rows{};
  std::unordered_map<std::string, std::string> visible_parent{};
  std::unordered_map<std::string, std::vector<std::string>> visible_children{};
  std::unordered_set<std::string> folded_ids{};
  TreeFilterMode filter_mode{TreeFilterMode::kDefault};
  TextInputState search{};
  std::size_t selected_index{0};
  std::string last_selected_id{};
  bool multiple_roots{false}, show_timestamps{false};
  SubMode sub_mode{SubMode::kBrowse};
  std::string pending_target_id{};
  std::size_t summary_choice_index{0};
  TextInputState summary_input{}, label_input{};
};

using OverlayVariant =
    std::variant<std::monostate, CompletionOverlay, HotkeysOverlay,
                 SimpleSelectorOverlay, SettingsOverlay, ModelOverlay,
                 ScopedModelsOverlay, ThinkingOverlay, McpOverlay,
                 ProviderOverlay, SessionOverlay, TreeOverlay>;

class OverlayEngine {
 public:
  [[nodiscard]] bool IsOpen() const noexcept {
    return !std::holds_alternative<std::monostate>(active_);
  }
  [[nodiscard]] bool IsCompletionOpen() const noexcept {
    return std::holds_alternative<CompletionOverlay>(active_);
  }
  [[nodiscard]] bool IsModalOpen() const noexcept {
    return IsOpen() && !IsCompletionOpen();
  }
  template <typename T>
  [[nodiscard]] bool IsActive() const noexcept {
    return std::holds_alternative<T>(active_);
  }
  template <typename T>
  [[nodiscard]] T* ActiveAs() noexcept {
    return std::get_if<T>(&active_);
  }
  template <typename T>
  [[nodiscard]] const T* ActiveAs() const noexcept {
    return std::get_if<T>(&active_);
  }

  void SetAutocompleteMaxVisible(int max_visible) noexcept {
    autocomplete_max_visible_ = std::max(1, max_visible);
  }
  [[nodiscard]] int AutocompleteMaxVisible() const noexcept {
    return autocomplete_max_visible_;
  }
  void Close() noexcept { active_.emplace<std::monostate>(); }
  void CloseCompletion() noexcept {
    if (IsCompletionOpen()) Close();
  }

  void OpenSimpleSelector(SimpleSelectorOverlay::Kind kind,
                          std::vector<SelectorItem> items);
  void OpenHotkeys(std::vector<std::string> lines);
  void OpenCompletion(CompletionRequest request,
                      std::vector<CompletionItem> items);
  void OpenSettings(SettingsOverlay state);
  void RefreshSettings(std::vector<SettingsItemSpec> items,
                       std::map<std::string, std::string> model_thinking_levels,
                       std::string global_default_thinking);
  void OpenModel(ModelOverlay state);
  void RefreshModel(std::vector<pike::ai::ModelInfo> all_models,
                    std::vector<pike::ai::ModelInfo> scoped_models,
                    std::string refresh_status, bool refresh_success,
                    std::string error_message);
  void OpenScopedModels(ScopedModelsOverlay state);
  void RefreshScopedModels(std::vector<pike::ai::ModelInfo> all_models,
                           std::string refresh_status,
                           ThemeToken refresh_color = ThemeToken::kMuted);
  void OpenThinking(ThinkingOverlay state);
  void OpenMcp(std::vector<pike::tools::McpServerSnapshot> servers);
  void RefreshMcp(std::vector<pike::tools::McpServerSnapshot> servers);
  void OpenProvider(std::vector<ProviderOverlayEntry> entries,
                    std::string initial_login_provider = {});
  void RefreshProvider(std::vector<ProviderOverlayEntry> entries,
                       std::string status_banner = {},
                       ThemeToken status_color = ThemeToken::kMuted,
                       bool return_to_list = true);
  void SetProviderProbing(std::string message);
  void SetProviderError(
      std::string error_message,
      std::optional<ProviderOverlayMode> fallback_mode = std::nullopt);
  void OpenTree(std::vector<TreeNode> nodes, std::string active_leaf_id,
                TreeFilterMode initial_filter_mode = TreeFilterMode::kDefault,
                std::string_view initial_selected_id = {});
  void RefreshTree(std::vector<TreeNode> nodes, std::string active_leaf_id,
                   std::string_view focus_id = {});
  void OpenSession(std::vector<pike::session::SessionSummary> sessions,
                   bool all_dirs, std::string_view current_session_path = {},
                   std::string_view current_session_id = {});
  void RefreshSession(std::vector<pike::session::SessionSummary> sessions,
                      bool all_dirs);

  [[nodiscard]] std::optional<OverlaySpec> BuildModalOverlay(
      const pike::session::ReadModelBase& base, const Theme& theme,
      int screen_width, int screen_height,
      const KeybindingsManager* keybindings = nullptr);
  void AppendCompletionDock(std::vector<std::string>& dock, const Theme& theme,
                            int width, int rows, int visible_lines) const;
  bool HandleKey(const InputEvent& event, std::string_view key_id,
                 const KeybindingsManager& keybindings,
                 const pike::session::ReadModelBase& base,
                 TuiController& controller);

 private:
  OverlayVariant active_{};
  int autocomplete_max_visible_{5};
};

// Cross-TU data-view overlay hooks (OverlayDataViews.cpp).
[[nodiscard]] OverlaySpec RenderOverlay(SessionOverlay& state,
                                        const OverlayRenderCtx& ctx);
bool HandleOverlayKey(SessionOverlay& state, const OverlayKeyCtx& ctx);
[[nodiscard]] OverlaySpec RenderOverlay(TreeOverlay& state,
                                        const OverlayRenderCtx& ctx);
bool HandleOverlayKey(TreeOverlay& state, const OverlayKeyCtx& ctx);

}  // namespace pike::tui::detail
