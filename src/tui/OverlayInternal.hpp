#pragma once

#include "OverlayEngine.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::tui::detail {

using overlay_storage::CompletionOverlay;
using overlay_storage::FilteredListState;
using overlay_storage::HotkeysOverlay;
using overlay_storage::McpOverlay;
using overlay_storage::ModelOverlay;
using overlay_storage::OverlayVariant;
using overlay_storage::ProviderActionKind;
using overlay_storage::ProviderAuthChoice;
using overlay_storage::ProviderAuthChoiceKind;
using overlay_storage::ProviderOAuthUiState;
using overlay_storage::ProviderOverlay;
using overlay_storage::ProviderOverlayAction;
using overlay_storage::ScopedModelRow;
using overlay_storage::ScopedModelsOverlay;
using overlay_storage::SessionOverlay;
using overlay_storage::SessionRow;
using overlay_storage::SessionSortMode;
using overlay_storage::SettingsOverlay;
using overlay_storage::SettingsSubmenuKind;
using overlay_storage::SimpleSelectorOverlay;
using overlay_storage::TextInputState;
using overlay_storage::ThinkingOverlay;
using overlay_storage::TreeNode;
using overlay_storage::TreeNodeKind;
using overlay_storage::TreeOverlay;

inline constexpr int kDefaultOverlayPageStep = 10;

[[nodiscard]] std::size_t StepIndex(std::size_t current, std::size_t count,
                                    int delta) noexcept;
[[nodiscard]] std::size_t PageIndex(
    std::size_t current, std::size_t count, int direction,
    int step = kDefaultOverlayPageStep) noexcept;
[[nodiscard]] std::pair<int, int> ComputeWindow(int count, std::size_t selected,
                                                int visible_rows) noexcept;
[[nodiscard]] std::string KeyLabel(const KeybindingsManager* kb,
                                   std::string_view action,
                                   std::string_view fallback);
[[nodiscard]] std::string Cursor(bool sel, const Theme& t,
                                 std::string_view glyph = "→ ");
[[nodiscard]] std::string Label(bool sel, std::string_view text, const Theme& t,
                                bool dim = false);
[[nodiscard]] std::string CheckMark(bool on, const Theme& t);
[[nodiscard]] std::string ApplySelectedBg(std::string_view fitted,
                                          const Theme& theme);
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

[[nodiscard]] std::string DisplayTextInput(const TextInputState& input);
bool HandleTextInputKey(TextInputState& input, const InputEvent& event,
                        std::string_view key_id, const KeybindingsManager& kb,
                        TextInputOptions opts = {});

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
  bool hyperlinks{false};
  const KeybindingsManager* kb{nullptr};
};

struct OverlayKeyCtx {
  const InputEvent& event;
  std::string_view key_id;
  const KeybindingsManager& kb;
  const pike::session::ReadModelBase& base;
  int autocomplete_max_visible{5};
};

// Returned by per-overlay HandleOverlayKey overloads. `close` instructs
// OverlayEngine::HandleKey to close the active overlay AFTER the std::visit
// finishes, eliminating all variant-invalidation hazards during key handling.
struct OverlayKeyStep {
  bool handled{false};
  bool needs_render{false};
  bool close{false};
  std::optional<std::string> transient_status{};
  std::optional<OverlayIntent> intent{};
};

[[nodiscard]] inline OverlayKeyStep HandledStep(bool needs_render = false,
                                                bool close = false) noexcept {
  return {.handled = true, .needs_render = needs_render, .close = close};
}

[[nodiscard]] inline OverlayKeyStep IntentStep(OverlayIntent intent,
                                               bool close = false,
                                               bool needs_render = false) {
  return {.handled = true,
          .needs_render = needs_render,
          .close = close,
          .intent = std::move(intent)};
}

[[nodiscard]] inline OverlayKeyStep StatusStep(std::string message,
                                               bool close = false,
                                               bool needs_render = true) {
  return {.handled = true,
          .needs_render = needs_render,
          .close = close,
          .transient_status = std::move(message)};
}

bool HandleListNavKey(FilteredListState& list, std::string_view key_id,
                      const KeybindingsManager& kb, std::size_t count,
                      int page_step = kDefaultOverlayPageStep) noexcept;
ListKeyAction HandleStandardListKeys(
    FilteredListState& list, const InputEvent& event, std::string_view key_id,
    const KeybindingsManager& kb, std::size_t count,
    bool esc_clears_filter = false, bool handle_ctrl_c = true,
    TextInputOptions input_opts = {});
void RenderListFilterRow(const FilteredListState& list, ModalFrame& frame,
                         std::string_view placeholder,
                         std::string_view prefix = "search: ");

template <typename RenderRowFn>
void RenderListWindowed(FilteredListState& list, ModalFrame& frame,
                        std::size_t count, int raw_rows,
                        const RenderRowFn& render_row) {
  if (count == 0) return;
  list.Clamp(count);
  const int n = static_cast<int>(count);
  const int list_rows = n > raw_rows ? std::max(1, raw_rows - 1) : raw_rows;
  const auto [start, end] = ComputeWindow(n, list.index, list_rows);
  for (int i = start; i < end; ++i) {
    const auto idx = static_cast<std::size_t>(i);
    frame.ItemRow(idx == list.index, render_row(idx, idx == list.index));
  }
  if (start > 0 || end < n) {
    frame.Muted("  (" + std::to_string(list.index + 1) + "/" +
                std::to_string(n) + ")");
  }
}

[[nodiscard]] OverlayKeyStep DispatchStandardListKeys(
    FilteredListState& list, const OverlayKeyCtx& ctx, std::size_t count,
    const std::function<void()>& on_filter, bool esc_clears_filter = false,
    bool handle_ctrl_c = true, TextInputOptions input_opts = {});

// Cross-TU data-view overlay hooks (OverlayDataViews.cpp).
[[nodiscard]] std::vector<TreeNode> BuildTreeNodes(
    const pike::session::ReadModelBase& base);
[[nodiscard]] OverlaySpec RenderOverlay(SessionOverlay& state,
                                        const OverlayRenderCtx& ctx);
[[nodiscard]] OverlayKeyStep HandleOverlayKey(SessionOverlay& state,
                                              const OverlayKeyCtx& ctx);
[[nodiscard]] OverlaySpec RenderOverlay(TreeOverlay& state,
                                        const OverlayRenderCtx& ctx);
[[nodiscard]] OverlayKeyStep HandleOverlayKey(TreeOverlay& state,
                                              const OverlayKeyCtx& ctx);

}  // namespace pike::tui::detail
