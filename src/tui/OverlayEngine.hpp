#pragma once

#include "pike/tui/Completion.hpp"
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

void WipeSecretString(std::string& secret) noexcept;
[[nodiscard]] std::string MakeFullModelId(std::string_view provider,
                                          std::string_view id);

// ---- Overlay Seam Types ---------------------------------------------------

enum class OverlayKind : std::uint8_t {
  kNone = 0,
  kCompletion,
  kHotkeys,
  kSimpleSelector,
  kSettings,
  kModel,
  kScopedModels,
  kThinking,
  kMcp,
  kProvider,
  kSession,
  kTree,
  kStructuredQuestion,
};

enum class SimpleSelectorKind : std::uint8_t { kFork = 0, kTrust };

enum class TreeFilterMode : std::uint8_t {
  kDefault = 0,
  kNoTools,
  kUserOnly,
  kLabeledOnly,
  kAll,
};

[[nodiscard]] TreeFilterMode ParseTreeFilterMode(
    std::string_view value) noexcept;

struct BranchSwitchRequest {
  std::string record_id{};
  bool generate_summary{false};
  std::string summary_instructions{};
};

struct SelectorItem {
  std::string label{}, value{}, detail{};
};

struct SettingsItemSpec {
  std::string key{}, label{}, value{}, description{};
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

// ---- Narrow Open-Overlay Inputs -------------------------------------------

struct SettingsOverlayInit {
  std::vector<SettingsItemSpec> items{};
  std::vector<std::string> available_themes{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::string current_provider{}, current_model_id{};
  std::string default_provider{}, default_model_id{};
  std::string global_default_thinking{"off"};
  std::map<std::string, std::string> model_thinking_levels{};
  ThemeAppearance terminal_appearance{ThemeAppearance::kDark};
};

struct ModelOverlayInit {
  std::vector<pike::ai::ModelInfo> all_models{}, scoped_models{};
  std::string current_provider{}, current_model_id{};
  std::string default_provider{}, default_model_id{};
};

struct ScopedModelsOverlayInit {
  std::vector<pike::ai::ModelInfo> all_models{};
  std::optional<std::vector<std::string>> enabled_ids{};
};

struct ThinkingOverlayInit {
  std::vector<pike::ai::ThinkingLevel> levels{};
  std::string current_level{"off"};
  std::optional<std::string> default_level{};
};

// ---- Closed Overlay Intents & Key Handling Result -------------------------

struct AcceptCompletionIntent {
  CompletionRequest request{};
  CompletionItem item{};
  bool submit{false};
};

struct RefreshCompletionIntent {
  bool allow_exact{true};
};

struct ForkSessionIntent {
  std::string entry_id{};
};

struct SetProjectTrustIntent {
  std::string action{};
};

struct ThemeIntent {
  std::string selector{};
  bool commit{false};
};

struct SetModelThinkingLevelIntent {
  std::string provider{}, model_id{};
  std::optional<pike::ai::ThinkingLevel> level{};
};

struct CycleSettingItemIntent {
  std::string key{};
};

struct SelectModelIntent {
  std::string model{};
};

struct SelectDefaultModelIntent {
  std::string provider{}, model_id{};
};

struct ApplyScopedModelsIntent {
  std::optional<std::vector<std::string>> enabled_model_ids{};
  bool persist{false};
};

struct ThinkingLevelIntent {
  pike::ai::ThinkingLevel level{pike::ai::ThinkingLevel::kOff};
  bool save_default{false};
};

struct McpSubcommandIntent {
  std::string argument{};
};

struct ProviderLoginIntent {
  std::string name{}, api_key{};

  ProviderLoginIntent() = default;
  ProviderLoginIntent(std::string n, std::string k)
      : name(std::move(n)), api_key(std::move(k)) {}
  ~ProviderLoginIntent() { WipeSecretString(api_key); }
  ProviderLoginIntent(ProviderLoginIntent&&) noexcept = default;
  ProviderLoginIntent& operator=(ProviderLoginIntent&&) noexcept = default;
  ProviderLoginIntent(const ProviderLoginIntent&) = delete;
  ProviderLoginIntent& operator=(const ProviderLoginIntent&) = delete;
};

struct ProviderCommandIntent {
  enum class Op : std::uint8_t { kTest = 0, kLogout, kRemove, kReload };
  Op op{Op::kReload};
  std::string name{};
};

struct ProviderAddIntent {
  ProviderAddDraft draft{};

  ProviderAddIntent() = default;
  explicit ProviderAddIntent(ProviderAddDraft d) : draft(std::move(d)) {}
  ~ProviderAddIntent() { WipeSecretString(draft.api_key); }
  ProviderAddIntent(ProviderAddIntent&&) noexcept = default;
  ProviderAddIntent& operator=(ProviderAddIntent&&) noexcept = default;
  ProviderAddIntent(const ProviderAddIntent&) = delete;
  ProviderAddIntent& operator=(const ProviderAddIntent&) = delete;
};

struct CopyTreeNodeIntent {
  std::string text{};
};

struct SwitchBranchIntent {
  BranchSwitchRequest request{};
};

struct SetEntryLabelIntent {
  std::string target_id{};
  std::optional<std::string> label{};
};

struct SelectSessionIntent {
  std::string value{};
};

struct ToggleSessionScopeIntent {
  bool all_dirs{false};
};

struct RenameSessionIntent {
  std::string path{}, new_name{};
  bool all_dirs{false};
};

struct DeleteSessionIntent {
  std::string path{};
  bool all_dirs{false};
};

struct ResolveStructuredQuestionIntent {
  std::string interaction_id{};
  pike::tools::StructuredQuestionResponse response{};
};

using OverlayIntent = std::variant<
    AcceptCompletionIntent, RefreshCompletionIntent, ForkSessionIntent,
    SetProjectTrustIntent, ThemeIntent, SetModelThinkingLevelIntent,
    CycleSettingItemIntent, SelectModelIntent, SelectDefaultModelIntent,
    ApplyScopedModelsIntent, ThinkingLevelIntent, McpSubcommandIntent,
    ProviderLoginIntent, ProviderCommandIntent, ProviderAddIntent,
    CopyTreeNodeIntent, SwitchBranchIntent, SetEntryLabelIntent,
    SelectSessionIntent, ToggleSessionScopeIntent, RenameSessionIntent,
    DeleteSessionIntent, ResolveStructuredQuestionIntent>;

struct OverlayKeyResult {
  bool handled{false};
  bool needs_render{false};
  std::optional<std::string> transient_status{};
  std::optional<OverlayIntent> intent{};
};

// ---- Private Value-Storage Layout (do not reference outside overlay TUs) --

namespace overlay_storage {

struct TextInputState {
  std::string value{};
  bool masked{false};

  void Clear() noexcept { value.clear(); }
  void Wipe() noexcept { WipeSecretString(value); }
  [[nodiscard]] bool Empty() const noexcept { return value.empty(); }
};

struct FilteredListState {
  std::size_t index{0};
  TextInputState filter{};

  void Clamp(std::size_t count) noexcept {
    index = count == 0 ? 0 : std::min(index, count - 1);
  }
};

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
  SimpleSelectorKind kind{SimpleSelectorKind::kFork};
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

struct StructuredQuestionDraft {
  std::size_t cursor{0};
  std::vector<bool> selected_options{};
  TextInputState custom_input{};
};

struct StructuredQuestionOverlay {
  std::string interaction_id{};
  pike::tools::StructuredQuestionRequest request{};
  std::size_t question_index{0};
  std::vector<StructuredQuestionDraft> drafts{};
  std::string error_message{};
};

using OverlayVariant =
    std::variant<std::monostate, CompletionOverlay, HotkeysOverlay,
                 SimpleSelectorOverlay, SettingsOverlay, ModelOverlay,
                 ScopedModelsOverlay, ThinkingOverlay, McpOverlay,
                 ProviderOverlay, SessionOverlay, TreeOverlay,
                 StructuredQuestionOverlay>;

}  // namespace overlay_storage

// ---- Deep Overlay Engine Module -------------------------------------------

class OverlayEngine {
 public:
  [[nodiscard]] bool IsOpen() const noexcept {
    return ActiveKind() != OverlayKind::kNone;
  }
  [[nodiscard]] bool IsCompletionOpen() const noexcept {
    return ActiveKind() == OverlayKind::kCompletion;
  }
  [[nodiscard]] bool IsModalOpen() const noexcept {
    const auto kind = ActiveKind();
    return kind != OverlayKind::kNone && kind != OverlayKind::kCompletion;
  }
  [[nodiscard]] OverlayKind ActiveKind() const noexcept;
  [[nodiscard]] bool IsProviderListActive() const noexcept;
  [[nodiscard]] std::optional<bool> SessionOverlayAllDirs() const noexcept;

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

  void OpenSimpleSelector(SimpleSelectorKind kind,
                          std::vector<SelectorItem> items);
  void OpenHotkeys(std::vector<std::string> lines);
  void OpenCompletion(CompletionRequest request,
                      std::vector<CompletionItem> items);
  void OpenSettings(SettingsOverlayInit init);
  void RefreshSettings(std::vector<SettingsItemSpec> items,
                       std::map<std::string, std::string> model_thinking_levels,
                       std::string global_default_thinking);
  void OpenModel(ModelOverlayInit init);
  void RefreshModel(std::vector<pike::ai::ModelInfo> all_models,
                    std::vector<pike::ai::ModelInfo> scoped_models,
                    std::string refresh_status, bool refresh_success,
                    std::string error_message);
  void OpenScopedModels(ScopedModelsOverlayInit init);
  void RefreshScopedModels(std::vector<pike::ai::ModelInfo> all_models,
                           std::string refresh_status,
                           ThemeToken refresh_color = ThemeToken::kMuted);
  void OpenThinking(ThinkingOverlayInit init);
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
  void OpenTree(const pike::session::ReadModelBase& base,
                TreeFilterMode initial_filter_mode = TreeFilterMode::kDefault,
                std::string_view initial_selected_id = {});
  void RefreshTree(const pike::session::ReadModelBase& base,
                   std::string_view focus_id = {});
  void OpenSession(std::vector<pike::session::SessionSummary> sessions,
                   bool all_dirs, std::string_view current_session_path = {},
                   std::string_view current_session_id = {});
  void RefreshSession(std::vector<pike::session::SessionSummary> sessions,
                      bool all_dirs);
  void OpenStructuredQuestion(std::string interaction_id,
                              pike::tools::StructuredQuestionRequest request);
  [[nodiscard]] std::optional<std::string_view> ActiveStructuredQuestionId()
      const noexcept;
  void SetStructuredQuestionError(std::string error_message);

  [[nodiscard]] std::optional<OverlaySpec> BuildModalOverlay(
      const pike::session::ReadModelBase& base, const Theme& theme,
      int screen_width, int screen_height,
      const KeybindingsManager* keybindings = nullptr);
  void AppendCompletionDock(std::vector<std::string>& dock, const Theme& theme,
                            int width, int rows, int visible_lines) const;
  [[nodiscard]] OverlayKeyResult HandleKey(
      const InputEvent& event, std::string_view key_id,
      const KeybindingsManager& keybindings,
      const pike::session::ReadModelBase& base);

 private:
  overlay_storage::OverlayVariant active_{};
  int autocomplete_max_visible_{5};
};

}  // namespace pike::tui::detail
