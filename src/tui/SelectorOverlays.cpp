#include "OverlayController.hpp"

#include "Completion.hpp"
#include "TerminalSanitize.hpp"
#include "TextLayout.hpp"
#include "TranscriptView.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tui::detail {
namespace {

std::vector<std::string> SplitModelLabelWords(std::string_view value) {
  std::vector<std::string> words;
  std::string current;
  for (const char c : value) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc) != 0) {
      current.push_back(static_cast<char>(std::tolower(uc)));
    } else if (!current.empty()) {
      words.push_back(std::move(current));
      current.clear();
    }
  }
  if (!current.empty()) {
    words.push_back(std::move(current));
  }
  return words;
}

std::optional<std::string> GetDistinctModelName(const pike::ai::ModelInfo& m) {
  const std::string_view trimmed = TrimAsciiView(m.name);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  const std::vector<std::string> id_words = SplitModelLabelWords(m.id);
  std::unordered_set<std::string> id_tokens(id_words.begin(), id_words.end());
  std::string compact_id;
  for (const std::string& w : id_words) {
    compact_id += w;
  }
  const std::vector<std::string> name_words = SplitModelLabelWords(trimmed);
  for (const std::string& word : name_words) {
    const bool covered =
        id_tokens.contains(word) ||
        (word.size() > 1 && compact_id.find(word) != std::string::npos);
    if (!covered) {
      return std::string{trimmed};
    }
  }
  return std::nullopt;
}

std::string BuildModelSearchText(const pike::ai::ModelInfo& m,
                                 bool include_leading_id, bool is_default) {
  std::string out;
  if (include_leading_id) {
    out = m.id + " ";
  }
  out += m.provider + " " + MakeFullModelId(m.provider, m.id) + " " + m.id;
  if (!m.name.empty()) {
    out += " " + m.name;
  }
  if (is_default) {
    out += " default";
  }
  return out;
}

bool IsDefaultPrefixQuery(std::string_view query) {
  const std::string lower = ToLowerAscii(TrimAsciiView(query));
  constexpr std::string_view kDefault = "default";
  return !lower.empty() && kDefault.starts_with(lower);
}

void RebuildModelVisible(ModelOverlayState& m, std::string_view filter) {
  const auto& active = (m.scope_scoped && !m.scoped_models.empty())
                           ? m.scoped_models
                           : m.all_models;
  m.visible_indices.clear();
  if (filter.empty()) {
    m.visible_indices.reserve(active.size());
    for (std::size_t i = 0; i < active.size(); ++i) {
      m.visible_indices.push_back(i);
    }
    return;
  }
  struct Scored {
    double score{0.0};
    std::size_t idx{0};
    bool is_default{false};
  };
  std::vector<Scored> matches;
  for (std::size_t i = 0; i < active.size(); ++i) {
    const pike::ai::ModelInfo& item = active[i];
    const bool is_def =
        ModelsMatch(item, m.default_provider, m.default_model_id);
    const std::string haystack =
        BuildModelSearchText(item, /*include_leading_id=*/false, is_def);
    const FuzzyMatchResult res = FuzzyMatch(filter, haystack);
    if (res.matches) {
      matches.push_back(
          Scored{.score = res.score, .idx = i, .is_default = is_def});
    }
  }
  std::stable_sort(
      matches.begin(), matches.end(),
      [](const Scored& a, const Scored& b) { return a.score < b.score; });
  m.visible_indices.reserve(matches.size());
  if (IsDefaultPrefixQuery(filter)) {
    for (std::size_t i = 0; i < active.size(); ++i) {
      if (ModelsMatch(active[i], m.default_provider, m.default_model_id)) {
        m.visible_indices.push_back(i);
      }
    }
    for (const Scored& match : matches) {
      if (!match.is_default) {
        m.visible_indices.push_back(match.idx);
      }
    }
  } else {
    for (const Scored& match : matches) {
      m.visible_indices.push_back(match.idx);
    }
  }
}

std::vector<std::string> ResolveEnabledList(const ScopedModelsOverlayState& s) {
  if (s.enabled_ids.has_value()) {
    return *s.enabled_ids;
  }
  return s.all_ids;
}

std::optional<std::vector<std::string>> NormalizeScopedEnabled(
    std::vector<std::string> list, const std::vector<std::string>& all_ids) {
  if (list.size() == all_ids.size()) {
    std::unordered_set<std::string> enabled_set(list.begin(), list.end());
    const bool all_covered = std::all_of(
        all_ids.begin(), all_ids.end(),
        [&](const std::string& id) { return enabled_set.contains(id); });
    if (all_covered) {
      return std::nullopt;
    }
  }
  return list;
}

std::optional<std::vector<std::string>> ToggleScopedModelId(
    const std::optional<std::vector<std::string>>& enabled,
    const std::vector<std::string>& all_ids, const std::string& full_id) {
  std::vector<std::string> list = enabled.has_value() ? *enabled : all_ids;
  const auto it = std::find(list.begin(), list.end(), full_id);
  if (it != list.end()) {
    list.erase(it);
    return list;
  }
  list.push_back(full_id);
  return NormalizeScopedEnabled(std::move(list), all_ids);
}

std::optional<std::vector<std::string>> EnableScopedTargets(
    const std::optional<std::vector<std::string>>& enabled,
    const std::vector<std::string>& all_ids,
    const std::vector<std::string>* targets) {
  if (targets == nullptr) {
    return std::nullopt;
  }
  std::vector<std::string> list = enabled.has_value() ? *enabled : all_ids;
  std::unordered_set<std::string> present(list.begin(), list.end());
  for (const std::string& id : *targets) {
    if (!present.contains(id)) {
      list.push_back(id);
      present.insert(id);
    }
  }
  return NormalizeScopedEnabled(std::move(list), all_ids);
}

std::vector<std::string> ClearScopedTargets(
    const std::optional<std::vector<std::string>>& enabled,
    const std::vector<std::string>& all_ids,
    const std::vector<std::string>* targets) {
  if (targets == nullptr) {
    return {};
  }
  std::unordered_set<std::string> to_remove(targets->begin(), targets->end());
  std::vector<std::string> source = enabled.has_value() ? *enabled : all_ids;
  std::vector<std::string> out;
  out.reserve(source.size());
  for (std::string& id : source) {
    if (!to_remove.contains(id)) {
      out.push_back(std::move(id));
    }
  }
  return out;
}

void RebuildScopedModelItems(ScopedModelsOverlayState& s,
                             std::string_view filter,
                             std::size_t& selected_idx) {
  s.all_ids.clear();
  std::unordered_map<std::string, pike::ai::ModelInfo> by_id;
  for (const pike::ai::ModelInfo& m : s.all_models) {
    const std::string full = MakeFullModelId(m.provider, m.id);
    if (!by_id.contains(full)) {
      s.all_ids.push_back(full);
      by_id.emplace(full, m);
    }
  }

  std::vector<ScopedModelRow> ordered;
  if (!s.enabled_ids.has_value()) {
    for (const std::string& id : s.all_ids) {
      ordered.push_back(ScopedModelRow{
          .full_id = id,
          .model = by_id.at(id),
          .available = true,
          .enabled = true,
      });
    }
  } else {
    std::unordered_set<std::string> seen;
    for (const std::string& id : *s.enabled_ids) {
      if (seen.contains(id)) {
        continue;
      }
      seen.insert(id);
      const auto it = by_id.find(id);
      if (it != by_id.end()) {
        ordered.push_back(ScopedModelRow{
            .full_id = id,
            .model = it->second,
            .available = true,
            .enabled = true,
        });
      } else {
        ordered.push_back(ScopedModelRow{
            .full_id = id,
            .model = pike::ai::ModelInfo{.id = id},
            .available = false,
            .enabled = true,
        });
      }
    }
    for (const std::string& id : s.all_ids) {
      if (!seen.contains(id)) {
        ordered.push_back(ScopedModelRow{
            .full_id = id,
            .model = by_id.at(id),
            .available = true,
            .enabled = false,
        });
      }
    }
  }

  if (filter.empty()) {
    s.items = std::move(ordered);
  } else {
    struct Scored {
      double score{0.0};
      std::size_t idx{0};
    };
    std::vector<Scored> matches;
    for (std::size_t i = 0; i < ordered.size(); ++i) {
      const ScopedModelRow& row = ordered[i];
      const std::string search_text =
          row.available ? BuildModelSearchText(
                              row.model, /*include_leading_id=*/true, false)
                        : row.full_id;
      const FuzzyMatchResult res = FuzzyMatch(filter, search_text);
      if (res.matches) {
        matches.push_back(Scored{.score = res.score, .idx = i});
      }
    }
    std::stable_sort(
        matches.begin(), matches.end(),
        [](const Scored& a, const Scored& b) { return a.score < b.score; });
    s.items.clear();
    s.items.reserve(matches.size());
    for (const Scored& m : matches) {
      s.items.push_back(std::move(ordered[m.idx]));
    }
  }
  selected_idx =
      s.items.empty() ? 0 : std::min(selected_idx, s.items.size() - 1);
}

void HandleScopedModelsReorder(ScopedModelsOverlayState& s,
                               std::string_view filter,
                               std::size_t& selected_idx, int delta,
                               OverlayHost& host) {
  if (!s.enabled_ids.has_value() || selected_idx >= s.items.size()) {
    return;
  }
  const std::string target_id = s.items[selected_idx].full_id;
  std::vector<std::string>& list = *s.enabled_ids;
  const auto it = std::find(list.begin(), list.end(), target_id);
  if (it == list.end()) {
    return;
  }
  const std::size_t idx =
      static_cast<std::size_t>(std::distance(list.begin(), it));
  const bool valid =
      (delta < 0 && idx > 0) || (delta > 0 && idx + 1 < list.size());
  if (!valid) {
    return;
  }
  const std::size_t swap_idx = delta < 0 ? idx - 1 : idx + 1;
  std::swap(list[idx], list[swap_idx]);
  s.is_dirty = true;
  RebuildScopedModelItems(s, filter, selected_idx);
  for (std::size_t i = 0; i < s.items.size(); ++i) {
    if (s.items[i].full_id == target_id) {
      selected_idx = i;
      break;
    }
  }
  host.OnApplyScopedModels(s.enabled_ids, /*persist=*/false);
}

void HandleScopedModelsToggleProvider(ScopedModelsOverlayState& s,
                                      std::string_view filter,
                                      std::size_t& selected_idx,
                                      OverlayHost& host) {
  if (selected_idx >= s.items.size() || !s.items[selected_idx].available) {
    return;
  }
  const std::string provider = s.items[selected_idx].model.provider;
  std::vector<std::string> provider_ids;
  for (const pike::ai::ModelInfo& m : s.all_models) {
    if (m.provider == provider) {
      provider_ids.push_back(MakeFullModelId(m.provider, m.id));
    }
  }
  const std::vector<std::string> active_enabled = ResolveEnabledList(s);
  const std::unordered_set<std::string> enabled_set(active_enabled.begin(),
                                                    active_enabled.end());
  const bool all_prov_enabled = std::all_of(
      provider_ids.begin(), provider_ids.end(),
      [&](const std::string& id) { return enabled_set.contains(id); });
  if (all_prov_enabled) {
    s.enabled_ids = ClearScopedTargets(s.enabled_ids, s.all_ids, &provider_ids);
  } else {
    s.enabled_ids =
        EnableScopedTargets(s.enabled_ids, s.all_ids, &provider_ids);
  }
  s.is_dirty = true;
  RebuildScopedModelItems(s, filter, selected_idx);
  host.OnApplyScopedModels(s.enabled_ids, /*persist=*/false);
}

std::string_view McpExposureNext(std::string_view current) noexcept {
  if (current == "deferred") return "direct";
  if (current == "direct") return "hidden";
  return "deferred";
}

ThemeToken McpStateToken(std::string_view state) noexcept {
  if (state == "connected") return ThemeToken::kSuccess;
  if (state == "needs-auth") return ThemeToken::kWarning;
  if (state == "failed") return ThemeToken::kError;
  return ThemeToken::kMuted;
}

std::string FormatModelPricingSummary(
    const std::optional<pike::ai::ModelPricing>& pricing) {
  if (!pricing.has_value()) {
    return "—";
  }
  if (pricing->IsFree()) {
    return "free";
  }
  std::array<char, 64> buf{};
  std::snprintf(buf.data(), buf.size(), "$%.2f/$%.2f per 1M",
                pricing->input_per_million, pricing->output_per_million);
  return buf.data();
}

}  // namespace

void OverlayController::ResetSelectorOverlayStates() {
  settings_ = {};
  model_ = {};
  scoped_models_ = {};
  thinking_ = {};
  mcp_ = {};
  ResetProviderState();
}

// ---- /model Overlay ------------------------------------------------------

void OverlayController::OpenModelOverlay(ModelOverlayState state) {
  ResetSessionState();
  ResetSelectorOverlayStates();
  kind_ = OverlayKind::kModel;
  filter_.clear();
  model_ = std::move(state);
  SortModelsByPriority(model_.all_models, model_.current_provider,
                       model_.current_model_id, model_.default_provider,
                       model_.default_model_id);
  SortModelsByPriority(model_.scoped_models, model_.current_provider,
                       model_.current_model_id, model_.default_provider,
                       model_.default_model_id);
  model_.scope_scoped = !model_.scoped_models.empty();
  RebuildModelVisible(model_, filter_);

  const auto& active = (model_.scope_scoped && !model_.scoped_models.empty())
                           ? model_.scoped_models
                           : model_.all_models;
  selector_index_ = 0;
  for (std::size_t i = 0; i < model_.visible_indices.size(); ++i) {
    const pike::ai::ModelInfo& m = active[model_.visible_indices[i]];
    if (ModelsMatch(m, model_.current_provider, model_.current_model_id)) {
      selector_index_ = i;
      break;
    }
  }
}

void OverlayController::RefreshModelOverlay(
    std::vector<pike::ai::ModelInfo> all_models,
    std::vector<pike::ai::ModelInfo> scoped_models, std::string refresh_status,
    bool refresh_success, std::string error_message) {
  if (kind_ != OverlayKind::kModel) {
    return;
  }
  std::optional<std::pair<std::string, std::string>> prev_selected;
  const auto& prev_list = (model_.scope_scoped && !model_.scoped_models.empty())
                              ? model_.scoped_models
                              : model_.all_models;
  if (!model_.visible_indices.empty() &&
      selector_index_ < model_.visible_indices.size()) {
    const std::size_t idx = model_.visible_indices[selector_index_];
    if (idx < prev_list.size()) {
      prev_selected = {prev_list[idx].provider, prev_list[idx].id};
    }
  }

  model_.all_models = std::move(all_models);
  model_.scoped_models = std::move(scoped_models);
  model_.refresh_status = std::move(refresh_status);
  model_.refresh_success = refresh_success;
  model_.error_message = std::move(error_message);

  SortModelsByPriority(model_.all_models, model_.current_provider,
                       model_.current_model_id, model_.default_provider,
                       model_.default_model_id);
  SortModelsByPriority(model_.scoped_models, model_.current_provider,
                       model_.current_model_id, model_.default_provider,
                       model_.default_model_id);
  if (model_.scoped_models.empty()) {
    model_.scope_scoped = false;
  }
  RebuildModelVisible(model_, filter_);

  if (prev_selected.has_value()) {
    const auto& cur_list =
        (model_.scope_scoped && !model_.scoped_models.empty())
            ? model_.scoped_models
            : model_.all_models;
    for (std::size_t i = 0; i < model_.visible_indices.size(); ++i) {
      const pike::ai::ModelInfo& m = cur_list[model_.visible_indices[i]];
      if (ModelsMatch(m, prev_selected->first, prev_selected->second)) {
        selector_index_ = i;
        return;
      }
    }
  }
  selector_index_ =
      model_.visible_indices.empty()
          ? 0
          : std::min(selector_index_, model_.visible_indices.size() - 1);
}

std::string OverlayController::BuildModelTitle() const {
  return "Select model";
}

std::string OverlayController::BuildModelFooter(
    const KeybindingsManager* keybindings) const {
  const std::string confirm =
      FormatOverlayKeyLabel(keybindings, "tui.select.confirm", "enter");
  const std::string save =
      FormatOverlayKeyLabel(keybindings, "app.models.save", "ctrl+s");
  const std::string cancel =
      FormatOverlayKeyLabel(keybindings, "tui.select.cancel", "esc");
  return confirm + " select · " + save + " set default · " + cancel + " cancel";
}

void OverlayController::AppendModelOverlayBody(
    std::vector<std::string>& lines, const Theme& theme, int inner_w, int max_h,
    const KeybindingsManager* keybindings) {
  const int avail_body = std::max(1, max_h - 4);
  if (!model_.scoped_models.empty()) {
    const std::string all_tok = model_.scope_scoped
                                    ? theme.Fg(ThemeToken::kMuted, "all")
                                    : theme.Fg(ThemeToken::kAccent, "all");
    const std::string scoped_tok = model_.scope_scoped
                                       ? theme.Fg(ThemeToken::kAccent, "scoped")
                                       : theme.Fg(ThemeToken::kMuted, "scoped");
    const std::string tab_key =
        FormatOverlayKeyLabel(keybindings, "tui.input.tab", "tab");
    const std::string scope_row =
        theme.Fg(ThemeToken::kMuted, "Scope: ") + all_tok +
        theme.Fg(ThemeToken::kMuted, " | ") + scoped_tok + "   " +
        theme.Fg(ThemeToken::kDim, tab_key) +
        theme.Fg(ThemeToken::kMuted, " scope (all/scoped)");
    lines.push_back(WrapModalRow(scope_row, theme, inner_w));
  } else {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "Only showing configured models"), theme,
        inner_w));
  }

  AppendOverlayFilterRow(lines, filter_, theme, inner_w,
                         "type to filter models...");
  const int used = 2;

  const auto& active_list =
      (model_.scope_scoped && !model_.scoped_models.empty())
          ? model_.scoped_models
          : model_.all_models;
  const bool has_status =
      !model_.error_message.empty() || !model_.refresh_status.empty();
  const int status_rows = has_status && (avail_body - used >= 5) ? 1 : 0;

  auto append_status = [&]() {
    if (status_rows <= 0) {
      return;
    }
    if (!model_.error_message.empty()) {
      lines.push_back(WrapModalRow(
          theme.Fg(ThemeToken::kError,
                   "  " + SanitizeUntrustedOneLine(model_.error_message)),
          theme, inner_w));
    } else {
      lines.push_back(WrapModalRow(
          theme.Fg(model_.refresh_success ? ThemeToken::kSuccess
                                          : ThemeToken::kMuted,
                   "  " + SanitizeUntrustedOneLine(model_.refresh_status)),
          theme, inner_w));
    }
  };

  if (model_.visible_indices.empty()) {
    const std::string empty_msg =
        active_list.empty() && filter_.empty()
            ? "  No ready models — run /provider to connect a provider"
            : "  No matching models";
    lines.push_back(
        WrapModalRow(theme.Fg(ThemeToken::kMuted, empty_msg), theme, inner_w));
    append_status();
    return;
  }

  selector_index_ =
      std::min(selector_index_, model_.visible_indices.size() - 1);
  const pike::ai::ModelInfo& selected =
      active_list[model_.visible_indices[selector_index_]];
  const int detail_rows = (avail_body - used - status_rows >= 4) ? 1 : 0;
  const int raw_list =
      std::max(1, avail_body - used - detail_rows - status_rows);
  const int count = static_cast<int>(model_.visible_indices.size());
  const int list_rows = count > raw_list ? std::max(1, raw_list - 1) : raw_list;
  const auto [start, end] =
      ComputeOverlayWindow(count, selector_index_, list_rows);

  for (int i = start; i < end; ++i) {
    const bool sel = static_cast<std::size_t>(i) == selector_index_;
    const pike::ai::ModelInfo& m =
        active_list[model_.visible_indices[static_cast<std::size_t>(i)]];
    const bool is_cur =
        ModelsMatch(m, model_.current_provider, model_.current_model_id);
    const bool is_def =
        ModelsMatch(m, model_.default_provider, model_.default_model_id);

    const std::string cursor =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string mark =
        is_cur ? theme.Fg(ThemeToken::kAccent, "✓ ") : std::string{"  "};
    const std::string id_str =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, m.id))
            : theme.Fg(ThemeToken::kText, m.id);
    std::string meta;
    if (const auto distinct = GetDistinctModelName(m); distinct.has_value()) {
      meta += " (" + SanitizeUntrustedOneLine(*distinct) + ")";
    }
    if (!m.provider.empty()) {
      meta += " [" + m.provider + "]";
    }
    if (m.context_window > 0) {
      meta += " " + FormatCompactCount(m.context_window);
    }
    if (m.SupportsReasoning()) {
      meta += " [thinking]";
    }
    if (is_def) {
      meta += " · default";
    }
    const std::string row =
        cursor + mark + id_str + theme.Fg(ThemeToken::kMuted, meta);
    lines.push_back(sel ? StyleModalSelectedRow(row, theme, inner_w)
                        : WrapModalRow(row, theme, inner_w));
  }
  AppendOverlayScrollIndicator(lines, selector_index_, start, end, count, theme,
                               inner_w);
  if (detail_rows > 0) {
    const std::string disp_name = selected.name.empty()
                                      ? selected.id
                                      : SanitizeUntrustedOneLine(selected.name);
    const std::string detail = "  Model Name: " + disp_name + " · Pricing: " +
                               FormatModelPricingSummary(selected.pricing);
    lines.push_back(
        WrapModalRow(theme.Fg(ThemeToken::kMuted, detail), theme, inner_w));
  }
  append_status();
}

void OverlayController::HandleModelKey(const InputEvent& event,
                                       const KeybindingsManager& keybindings,
                                       OverlayHost& host) {
  if (event.key == Key::kCtrlC) {
    if (!filter_.empty()) {
      filter_.clear();
      RebuildModelVisible(model_, filter_);
      selector_index_ = 0;
    } else {
      Close();
    }
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.cancel")) {
    Close();
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.input.tab")) {
    if (!model_.scoped_models.empty()) {
      model_.scope_scoped = !model_.scope_scoped;
      RebuildModelVisible(model_, filter_);
      const auto& active =
          model_.scope_scoped ? model_.scoped_models : model_.all_models;
      selector_index_ = 0;
      for (std::size_t i = 0; i < model_.visible_indices.size(); ++i) {
        const pike::ai::ModelInfo& m = active[model_.visible_indices[i]];
        if (ModelsMatch(m, model_.current_provider, model_.current_model_id)) {
          selector_index_ = i;
          break;
        }
      }
      host.OnRequestRender();
    }
    return;
  }

  if (HandleOverlayListNavKey(event, keybindings, selector_index_,
                              model_.visible_indices.size())) {
    host.OnRequestRender();
    return;
  }

  const auto& active_list =
      (model_.scope_scoped && !model_.scoped_models.empty())
          ? model_.scoped_models
          : model_.all_models;
  if (keybindings.Matches(event, "tui.select.confirm")) {
    if (!model_.visible_indices.empty() &&
        selector_index_ < model_.visible_indices.size()) {
      const std::string chosen_id =
          active_list[model_.visible_indices[selector_index_]].id;
      Close();
      host.OnSelectModel(chosen_id);
    }
    return;
  }
  if (keybindings.Matches(event, "app.models.save")) {
    if (!model_.visible_indices.empty() &&
        selector_index_ < model_.visible_indices.size()) {
      const pike::ai::ModelInfo chosen =
          active_list[model_.visible_indices[selector_index_]];
      Close();
      host.OnSelectDefaultModel(chosen.provider, chosen.id);
    }
    return;
  }
  if (ApplyOverlayFilterKey(event, filter_)) {
    RebuildModelVisible(model_, filter_);
    selector_index_ = 0;
    host.OnRequestRender();
  }
}

// ---- /scoped-models Overlay ----------------------------------------------

void OverlayController::OpenScopedModelsOverlay(
    ScopedModelsOverlayState state) {
  ResetSessionState();
  ResetSelectorOverlayStates();
  kind_ = OverlayKind::kScopedModels;
  filter_.clear();
  selector_index_ = 0;
  scoped_models_ = std::move(state);
  RebuildScopedModelItems(scoped_models_, filter_, selector_index_);
}

void OverlayController::RefreshScopedModelsOverlay(
    std::vector<pike::ai::ModelInfo> all_models, std::string refresh_status,
    bool refresh_success, bool refresh_warning) {
  if (kind_ != OverlayKind::kScopedModels) {
    return;
  }
  std::string focused_id;
  if (selector_index_ < scoped_models_.items.size()) {
    focused_id = scoped_models_.items[selector_index_].full_id;
  }
  scoped_models_.all_models = std::move(all_models);
  scoped_models_.refresh_status = std::move(refresh_status);
  scoped_models_.refresh_success = refresh_success;
  scoped_models_.refresh_warning = refresh_warning;
  RebuildScopedModelItems(scoped_models_, filter_, selector_index_);
  if (!focused_id.empty()) {
    for (std::size_t i = 0; i < scoped_models_.items.size(); ++i) {
      if (scoped_models_.items[i].full_id == focused_id) {
        selector_index_ = i;
        break;
      }
    }
  }
}

std::string OverlayController::BuildScopedModelsFooter(
    const KeybindingsManager* keybindings, const Theme& theme,
    int /*inner_w*/) const {
  const std::string confirm =
      FormatOverlayKeyLabel(keybindings, "tui.select.confirm", "enter");
  const std::string enable_all =
      FormatOverlayKeyLabel(keybindings, "app.models.enable_all", "ctrl+a");
  const std::string clear_all =
      FormatOverlayKeyLabel(keybindings, "app.models.clear_all", "ctrl+x");
  const std::string toggle_prov = FormatOverlayKeyLabel(
      keybindings, "app.models.toggle_provider", "ctrl+p");
  const std::string reorder_up =
      FormatOverlayKeyLabel(keybindings, "app.models.reorder_up", "alt+up");
  const std::string reorder_dn =
      FormatOverlayKeyLabel(keybindings, "app.models.reorder_down", "alt+down");
  const std::string save =
      FormatOverlayKeyLabel(keybindings, "app.models.save", "ctrl+s");

  std::string count_text;
  if (!scoped_models_.enabled_ids.has_value()) {
    count_text = "all enabled";
  } else {
    std::size_t unavailable = 0;
    std::unordered_set<std::string> avail_set(scoped_models_.all_ids.begin(),
                                              scoped_models_.all_ids.end());
    for (const std::string& id : *scoped_models_.enabled_ids) {
      if (!avail_set.contains(id)) {
        ++unavailable;
      }
    }
    const std::size_t enabled_avail =
        scoped_models_.enabled_ids->size() - unavailable;
    count_text = std::to_string(enabled_avail) + "/" +
                 std::to_string(scoped_models_.all_ids.size()) + " enabled";
    if (unavailable > 0) {
      count_text += " · " + std::to_string(unavailable) + " unavailable";
    }
  }

  std::string text = confirm + " toggle · " + enable_all + " all · " +
                     clear_all + " clear · " + toggle_prov + " provider · " +
                     reorder_up + "/" + reorder_dn + " reorder · " + save +
                     " save · " + count_text;
  std::string out = theme.Fg(ThemeToken::kDim, text);
  if (scoped_models_.is_dirty) {
    out += " " + theme.Fg(ThemeToken::kWarning, "(unsaved)");
  }
  return out;
}

void OverlayController::AppendScopedModelsOverlayBody(
    std::vector<std::string>& lines, const Theme& theme, int inner_w, int max_h,
    const KeybindingsManager* /*keybindings*/) {
  const int avail_body = std::max(1, max_h - 4);
  lines.push_back(WrapModalRow(
      theme.Fg(ThemeToken::kMuted, "Enable/disable models for Ctrl+P cycling"),
      theme, inner_w));
  AppendOverlayFilterRow(lines, filter_, theme, inner_w,
                         "type to filter models...");
  const int used = 2;

  const int status_rows =
      (!scoped_models_.refresh_status.empty() && avail_body - used >= 5) ? 1
                                                                         : 0;
  const ThemeToken status_tok =
      scoped_models_.refresh_success
          ? ThemeToken::kSuccess
          : (scoped_models_.refresh_warning ? ThemeToken::kWarning
                                            : ThemeToken::kMuted);

  if (scoped_models_.items.empty()) {
    const std::string empty_msg =
        scoped_models_.all_models.empty() && filter_.empty()
            ? "  No ready models — run /provider to connect a provider"
            : "  No matching models";
    lines.push_back(
        WrapModalRow(theme.Fg(ThemeToken::kMuted, empty_msg), theme, inner_w));
    if (status_rows > 0) {
      lines.push_back(WrapModalRow(
          theme.Fg(status_tok, "  " + SanitizeUntrustedOneLine(
                                          scoped_models_.refresh_status)),
          theme, inner_w));
    }
    return;
  }

  selector_index_ = std::min(selector_index_, scoped_models_.items.size() - 1);
  const ScopedModelRow& selected = scoped_models_.items[selector_index_];
  const int detail_rows = (avail_body - used - status_rows >= 4) ? 1 : 0;
  const int raw_list =
      std::max(1, avail_body - used - detail_rows - status_rows);
  const int count = static_cast<int>(scoped_models_.items.size());
  const int list_rows = count > raw_list ? std::max(1, raw_list - 1) : raw_list;
  const auto [start, end] =
      ComputeOverlayWindow(count, selector_index_, list_rows);

  for (int i = start; i < end; ++i) {
    const bool sel = static_cast<std::size_t>(i) == selector_index_;
    const ScopedModelRow& item =
        scoped_models_.items[static_cast<std::size_t>(i)];
    const std::string prefix =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string mark = (item.available && item.enabled)
                                 ? theme.Fg(ThemeToken::kAccent, "✓ ")
                                 : std::string{"  "};
    const std::string base_id = item.available ? item.model.id : item.full_id;
    std::string id_str;
    if (sel) {
      id_str = theme.Bold(theme.Fg(ThemeToken::kAccent, base_id));
    } else if (item.available) {
      id_str = theme.Fg(ThemeToken::kText, base_id);
    } else {
      id_str = theme.Strikethrough(theme.Fg(ThemeToken::kMuted, base_id));
    }
    std::string meta;
    if (item.available) {
      if (const auto distinct = GetDistinctModelName(item.model);
          distinct.has_value()) {
        meta += " (" + SanitizeUntrustedOneLine(*distinct) + ")";
      }
      meta += " [" + item.model.provider + "]";
    } else {
      meta += " [unavailable]";
    }
    const std::string row =
        prefix + mark + id_str + theme.Fg(ThemeToken::kMuted, meta);
    lines.push_back(sel ? StyleModalSelectedRow(row, theme, inner_w)
                        : WrapModalRow(row, theme, inner_w));
  }
  AppendOverlayScrollIndicator(lines, selector_index_, start, end, count, theme,
                               inner_w);
  if (detail_rows > 0) {
    const std::string detail =
        selected.available
            ? ("Model Name: " +
               SanitizeUntrustedOneLine(selected.model.name.empty()
                                            ? selected.model.id
                                            : selected.model.name))
            : "Model unavailable";
    lines.push_back(WrapModalRow(theme.Fg(ThemeToken::kMuted, "  " + detail),
                                 theme, inner_w));
  }
  if (status_rows > 0) {
    lines.push_back(WrapModalRow(
        theme.Fg(status_tok, "  " + SanitizeUntrustedOneLine(
                                        scoped_models_.refresh_status)),
        theme, inner_w));
  }
}

void OverlayController::HandleScopedModelsOverlayKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    OverlayHost& host) {
  if (event.key == Key::kCtrlC) {
    if (!filter_.empty()) {
      filter_.clear();
      selector_index_ = 0;
      RebuildScopedModelItems(scoped_models_, filter_, selector_index_);
    } else {
      Close();
    }
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.cancel")) {
    Close();
    host.OnRequestRender();
    return;
  }

  if (HandleOverlayListNavKey(event, keybindings, selector_index_,
                              scoped_models_.items.size())) {
    host.OnRequestRender();
    return;
  }

  if (keybindings.Matches(event, "app.models.reorder_up")) {
    HandleScopedModelsReorder(scoped_models_, filter_, selector_index_, -1,
                              host);
    return;
  }
  if (keybindings.Matches(event, "app.models.reorder_down")) {
    HandleScopedModelsReorder(scoped_models_, filter_, selector_index_, 1,
                              host);
    return;
  }

  const bool space_toggle = event.key == Key::kText && !event.ctrl &&
                            !event.alt && event.text == " " && filter_.empty();
  if (keybindings.Matches(event, "tui.select.confirm") || space_toggle) {
    if (selector_index_ < scoped_models_.items.size()) {
      const std::string target = scoped_models_.items[selector_index_].full_id;
      scoped_models_.enabled_ids = ToggleScopedModelId(
          scoped_models_.enabled_ids, scoped_models_.all_ids, target);
      scoped_models_.is_dirty = true;
      RebuildScopedModelItems(scoped_models_, filter_, selector_index_);
      host.OnApplyScopedModels(scoped_models_.enabled_ids, /*persist=*/false);
    }
    return;
  }

  const bool do_enable_all =
      keybindings.Matches(event, "app.models.enable_all");
  const bool do_clear_all = keybindings.Matches(event, "app.models.clear_all");
  if (do_enable_all || do_clear_all) {
    std::vector<std::string> targets;
    const std::vector<std::string>* target_ptr = nullptr;
    if (!filter_.empty()) {
      for (const ScopedModelRow& row : scoped_models_.items) {
        targets.push_back(row.full_id);
      }
      target_ptr = &targets;
    }
    scoped_models_.enabled_ids =
        do_enable_all ? EnableScopedTargets(scoped_models_.enabled_ids,
                                            scoped_models_.all_ids, target_ptr)
                      : ClearScopedTargets(scoped_models_.enabled_ids,
                                           scoped_models_.all_ids, target_ptr);
    scoped_models_.is_dirty = true;
    RebuildScopedModelItems(scoped_models_, filter_, selector_index_);
    host.OnApplyScopedModels(scoped_models_.enabled_ids, /*persist=*/false);
    return;
  }

  if (keybindings.Matches(event, "app.models.toggle_provider")) {
    HandleScopedModelsToggleProvider(scoped_models_, filter_, selector_index_,
                                     host);
    return;
  }
  if (keybindings.Matches(event, "app.models.save")) {
    scoped_models_.is_dirty = false;
    host.OnApplyScopedModels(scoped_models_.enabled_ids, /*persist=*/true);
    return;
  }
  if (ApplyOverlayFilterKey(event, filter_)) {
    if (!filter_.empty()) {
      selector_index_ = 0;
    }
    RebuildScopedModelItems(scoped_models_, filter_, selector_index_);
    host.OnRequestRender();
  }
}

// ---- /thinking Overlay ---------------------------------------------------

void OverlayController::OpenThinkingOverlay(ThinkingOverlayState state) {
  ResetSessionState();
  ResetSelectorOverlayStates();
  kind_ = OverlayKind::kThinking;
  filter_.clear();
  thinking_ = std::move(state);
  thinking_.visible_indices.clear();
  for (std::size_t i = 0; i < thinking_.levels.size(); ++i) {
    thinking_.visible_indices.push_back(i);
  }
  selector_index_ = 0;
  for (std::size_t i = 0; i < thinking_.visible_indices.size(); ++i) {
    if (pike::ai::ThinkingLevelName(
            thinking_.levels[thinking_.visible_indices[i]]) ==
        thinking_.current_level) {
      selector_index_ = i;
      break;
    }
  }
}

std::string OverlayController::BuildThinkingFooter(
    const KeybindingsManager* keybindings) const {
  const std::string confirm =
      FormatOverlayKeyLabel(keybindings, "tui.select.confirm", "enter");
  const std::string save =
      FormatOverlayKeyLabel(keybindings, "app.thinking.save", "ctrl+s");
  const std::string cancel =
      FormatOverlayKeyLabel(keybindings, "tui.select.cancel", "esc");
  return confirm + " to select · " + save + " to set as default · " + cancel +
         " to cancel";
}

void OverlayController::AppendThinkingOverlayBody(
    std::vector<std::string>& lines, const Theme& theme, int inner_w, int max_h,
    const KeybindingsManager* keybindings) {
  const int avail_body = std::max(1, max_h - 4);
  const std::string cycle_key =
      FormatOverlayKeyLabel(keybindings, "app.thinking.cycle", "shift+tab");
  lines.push_back(
      WrapModalRow(theme.Fg(ThemeToken::kMuted,
                            cycle_key + " cycles thinking levels in-session"),
                   theme, inner_w));
  AppendOverlayFilterRow(lines, filter_, theme, inner_w,
                         "type to filter thinking levels...");
  const int used = 2;

  if (thinking_.visible_indices.empty()) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "  No matching thinking levels"), theme,
        inner_w));
    return;
  }

  selector_index_ =
      std::min(selector_index_, thinking_.visible_indices.size() - 1);
  const int count = static_cast<int>(thinking_.visible_indices.size());
  const int raw_list = std::max(1, avail_body - used);
  const int list_rows = count > raw_list ? std::max(1, raw_list - 1) : raw_list;
  const auto [start, end] =
      ComputeOverlayWindow(count, selector_index_, list_rows);

  for (int i = start; i < end; ++i) {
    const bool sel = static_cast<std::size_t>(i) == selector_index_;
    const pike::ai::ThinkingLevel lvl =
        thinking_
            .levels[thinking_.visible_indices[static_cast<std::size_t>(i)]];
    const std::string name{pike::ai::ThinkingLevelName(lvl)};
    const bool is_cur = (name == thinking_.current_level);
    const bool is_def = thinking_.default_level.has_value() &&
                        (name == *thinking_.default_level);

    const std::string cursor =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string mark =
        is_cur ? theme.Fg(ThemeToken::kAccent, "✓ ") : std::string{"  "};
    const std::string padded_name = PadToWidth(name, 10);
    const std::string styled_name =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, padded_name))
            : theme.Fg(ThemeToken::kText, padded_name);
    std::string desc{ThinkingLevelDescription(lvl)};
    if (is_def) {
      desc += " · default";
    }
    const std::string row =
        cursor + mark + styled_name + " " + theme.Fg(ThemeToken::kMuted, desc);
    lines.push_back(sel ? StyleModalSelectedRow(row, theme, inner_w)
                        : WrapModalRow(row, theme, inner_w));
  }
  AppendOverlayScrollIndicator(lines, selector_index_, start, end, count, theme,
                               inner_w);
}

void OverlayController::HandleThinkingKey(const InputEvent& event,
                                          const KeybindingsManager& keybindings,
                                          OverlayHost& host) {
  if (event.key == Key::kCtrlC) {
    if (!filter_.empty()) {
      filter_.clear();
      thinking_.visible_indices.clear();
      for (std::size_t i = 0; i < thinking_.levels.size(); ++i) {
        thinking_.visible_indices.push_back(i);
      }
      selector_index_ = 0;
    } else {
      Close();
    }
    host.OnRequestRender();
    return;
  }
  if (keybindings.Matches(event, "tui.select.cancel")) {
    Close();
    host.OnRequestRender();
    return;
  }

  if (HandleOverlayListNavKey(event, keybindings, selector_index_,
                              thinking_.visible_indices.size())) {
    host.OnRequestRender();
    return;
  }

  if (keybindings.Matches(event, "tui.select.confirm") &&
      !thinking_.visible_indices.empty() &&
      selector_index_ < thinking_.visible_indices.size()) {
    const pike::ai::ThinkingLevel chosen =
        thinking_.levels[thinking_.visible_indices[selector_index_]];
    Close();
    host.OnSelectThinking(chosen);
    return;
  }
  if (keybindings.Matches(event, "app.thinking.save") &&
      !thinking_.visible_indices.empty() &&
      selector_index_ < thinking_.visible_indices.size()) {
    const pike::ai::ThinkingLevel chosen =
        thinking_.levels[thinking_.visible_indices[selector_index_]];
    Close();
    host.OnSaveDefaultThinking(chosen);
    return;
  }
  if (ApplyOverlayFilterKey(event, filter_)) {
    std::optional<pike::ai::ThinkingLevel> prev_lvl;
    if (!thinking_.visible_indices.empty() &&
        selector_index_ < thinking_.visible_indices.size()) {
      prev_lvl = thinking_.levels[thinking_.visible_indices[selector_index_]];
    }
    thinking_.visible_indices.clear();
    for (std::size_t i = 0; i < thinking_.levels.size(); ++i) {
      const pike::ai::ThinkingLevel lvl = thinking_.levels[i];
      const std::string hay = std::string{pike::ai::ThinkingLevelName(lvl)} +
                              " " + std::string{ThinkingLevelDescription(lvl)};
      if (filter_.empty() || FuzzyMatch(filter_, hay).matches) {
        thinking_.visible_indices.push_back(i);
      }
    }
    selector_index_ = 0;
    if (prev_lvl.has_value()) {
      for (std::size_t i = 0; i < thinking_.visible_indices.size(); ++i) {
        if (thinking_.levels[thinking_.visible_indices[i]] == *prev_lvl) {
          selector_index_ = i;
          break;
        }
      }
    }
    host.OnRequestRender();
  }
}

// ---- /mcp Overlay --------------------------------------------------------

void OverlayController::OpenMcpOverlay(
    std::vector<pike::session::ReadMcpServer> servers) {
  ResetSessionState();
  ResetSelectorOverlayStates();
  kind_ = OverlayKind::kMcp;
  filter_.clear();
  selector_index_ = 0;
  mcp_.servers = std::move(servers);
  mcp_.search_active = false;
  RefreshMcpOverlay(mcp_.servers);
}

void OverlayController::RefreshMcpOverlay(
    std::vector<pike::session::ReadMcpServer> servers) {
  if (kind_ != OverlayKind::kMcp) {
    return;
  }
  std::string selected_name;
  if (!mcp_.visible_indices.empty() &&
      selector_index_ < mcp_.visible_indices.size()) {
    const std::size_t idx = mcp_.visible_indices[selector_index_];
    if (idx < mcp_.servers.size()) {
      selected_name = mcp_.servers[idx].name;
    }
  }
  mcp_.servers = std::move(servers);
  mcp_.visible_indices.clear();
  for (std::size_t i = 0; i < mcp_.servers.size(); ++i) {
    const auto& srv = mcp_.servers[i];
    if (filter_.empty() ||
        FuzzyMatch(filter_, srv.name + " " + srv.state + " " + srv.exposure)
            .matches) {
      mcp_.visible_indices.push_back(i);
    }
  }
  if (!selected_name.empty()) {
    for (std::size_t i = 0; i < mcp_.visible_indices.size(); ++i) {
      if (mcp_.servers[mcp_.visible_indices[i]].name == selected_name) {
        selector_index_ = i;
        return;
      }
    }
  }
  selector_index_ =
      mcp_.visible_indices.empty()
          ? 0
          : std::min(selector_index_, mcp_.visible_indices.size() - 1);
}

void OverlayController::AppendMcpOverlayBody(std::vector<std::string>& lines,
                                             const Theme& theme, int inner_w,
                                             int max_h) {
  const int avail_body = std::max(1, max_h - 4);
  int used = 0;
  if (mcp_.search_active || !filter_.empty()) {
    AppendOverlayFilterRow(lines, filter_, theme, inner_w,
                           "type to filter MCP servers...");
    ++used;
  }
  if (mcp_.visible_indices.empty()) {
    lines.push_back(WrapModalRow(
        theme.Fg(ThemeToken::kMuted, "  (no matching MCP servers)"), theme,
        inner_w));
    return;
  }

  selector_index_ = std::min(selector_index_, mcp_.visible_indices.size() - 1);
  const int count = static_cast<int>(mcp_.visible_indices.size());
  const int raw_list = std::max(1, avail_body - used);
  const int list_rows = count > raw_list ? std::max(1, raw_list - 1) : raw_list;
  const auto [start, end] =
      ComputeOverlayWindow(count, selector_index_, list_rows);

  for (int i = start; i < end; ++i) {
    const bool sel = static_cast<std::size_t>(i) == selector_index_;
    const pike::session::ReadMcpServer& srv =
        mcp_.servers[mcp_.visible_indices[static_cast<std::size_t>(i)]];
    const std::string cursor =
        sel ? theme.Fg(ThemeToken::kAccent, "→ ") : std::string{"  "};
    const std::string name_str =
        sel ? theme.Bold(theme.Fg(ThemeToken::kAccent, srv.name))
            : theme.Fg(ThemeToken::kText, srv.name);
    const std::string state_str =
        theme.Fg(McpStateToken(srv.state), "(" + srv.state + ")");
    const std::string detail = theme.Fg(
        ThemeToken::kMuted,
        "  " + srv.exposure + " tools=" + std::to_string(srv.tool_count));
    std::string err;
    if (!srv.error_message.empty()) {
      err = " " + theme.Fg(ThemeToken::kError,
                           SanitizeUntrustedOneLine(srv.error_message));
    }
    const std::string row = cursor + name_str + " " + state_str + detail + err;
    lines.push_back(sel ? StyleModalSelectedRow(row, theme, inner_w)
                        : WrapModalRow(row, theme, inner_w));
  }
  AppendOverlayScrollIndicator(lines, selector_index_, start, end, count, theme,
                               inner_w);
}

void OverlayController::HandleMcpOverlayKey(
    const InputEvent& event, const KeybindingsManager& keybindings,
    const pike::session::ReadModelBase& /*base*/, OverlayHost& host) {
  if (mcp_.search_active) {
    if (event.key == Key::kCtrlC ||
        keybindings.Matches(event, "tui.select.cancel")) {
      if (!filter_.empty()) {
        filter_.clear();
        RefreshMcpOverlay(mcp_.servers);
      } else {
        mcp_.search_active = false;
      }
      host.OnRequestRender();
      return;
    }
    if (ApplyOverlayFilterKey(event, filter_)) {
      RefreshMcpOverlay(mcp_.servers);
      selector_index_ = 0;
      host.OnRequestRender();
      return;
    }
  }

  if (event.key == Key::kCtrlC ||
      keybindings.Matches(event, "tui.select.cancel")) {
    if (!filter_.empty()) {
      filter_.clear();
      mcp_.search_active = false;
      RefreshMcpOverlay(mcp_.servers);
    } else {
      Close();
    }
    host.OnRequestRender();
    return;
  }

  if (HandleOverlayListNavKey(event, keybindings, selector_index_,
                              mcp_.visible_indices.size())) {
    host.OnRequestRender();
    return;
  }

  if (!mcp_.search_active && event.key == Key::kText && !event.ctrl &&
      !event.alt && event.text == "/") {
    mcp_.search_active = true;
    host.OnRequestRender();
    return;
  }
  if (mcp_.visible_indices.empty() ||
      selector_index_ >= mcp_.visible_indices.size()) {
    return;
  }
  const pike::session::ReadMcpServer& selected =
      mcp_.servers[mcp_.visible_indices[selector_index_]];
  if (keybindings.Matches(event, "tui.select.confirm")) {
    const std::string action = selected.enabled ? "disable " : "enable ";
    host.OnMcpSubcommand(action + selected.name);
    return;
  }
  if (!mcp_.search_active && event.key == Key::kText && !event.ctrl &&
      !event.alt) {
    if (event.text == "r") {
      host.OnMcpSubcommand("reconnect " + selected.name);
    } else if (event.text == "e") {
      host.OnMcpSubcommand("exposure " + selected.name + " " +
                           std::string{McpExposureNext(selected.exposure)});
    }
  }
}

}  // namespace pike::tui::detail
