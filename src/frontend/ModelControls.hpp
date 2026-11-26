#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::frontend::detail {

struct ModelCyclePlan {
  pike::ai::ModelInfo model{};
  std::string model_key{};
  std::optional<pike::ai::ThinkingLevel> set_thinking{};
  pike::ai::ThinkingLevel effective_thinking{pike::ai::ThinkingLevel::kOff};
  bool is_scoped{false};
};

// Shared pure model-catalog, scoped-model, and model/thinking cycling logic
// reused by both `FrontendRuntime` and `SessionChannel` so in-process and
// remote daemon frontends never drift.
class ModelControls {
 public:
  static bool MatchesModelInfo(const pike::ai::ModelInfo& candidate,
                               const pike::ai::ModelInfo& target) noexcept {
    return candidate.id == target.id &&
           (target.provider.empty() || candidate.provider.empty() ||
            candidate.provider == target.provider);
  }

  static bool MatchesModelKey(const pike::ai::ModelInfo& model,
                              std::string_view key) {
    return model.id == key || (!model.provider.empty() &&
                               (model.provider + "/" + model.id) == key);
  }

  static bool MatchesAvailableModel(
      const pike::ai::ModelInfo& scoped,
      std::span<const pike::ai::ModelInfo> available_models) {
    for (const pike::ai::ModelInfo& avail : available_models) {
      if (MatchesModelInfo(avail, scoped)) {
        return true;
      }
    }
    return false;
  }

  static std::string FormatModelKey(const pike::ai::ModelInfo& model,
                                    bool prefer_unqualified_id) {
    if (prefer_unqualified_id || model.provider.empty()) {
      return model.id;
    }
    return model.provider + "/" + model.id;
  }

  [[nodiscard]] std::string FormatModelKey(
      const pike::ai::ModelInfo& model) const {
    return FormatModelKey(model, prefer_unqualified_id_);
  }

  void SetInitialState(std::vector<pike::ai::ModelInfo> available,
                       std::vector<std::string> ids,
                       std::vector<pike::ai::ScopedModel> scoped,
                       bool user_overrode = false,
                       bool prefer_unqualified_id = false) {
    available_models_ = std::move(available);
    if (!ids.empty() || available_models_.empty()) {
      model_ids_ = std::move(ids);
    } else {
      model_ids_.clear();
      model_ids_.reserve(available_models_.size());
      for (const pike::ai::ModelInfo& m : available_models_) {
        model_ids_.push_back(m.id);
      }
    }
    scoped_models_ = std::move(scoped);
    user_overrode_scoped_models_ = user_overrode;
    prefer_unqualified_id_ = prefer_unqualified_id;
  }

  void SetPreferUnqualifiedId(bool prefer) noexcept {
    prefer_unqualified_id_ = prefer;
  }

  [[nodiscard]] bool PreferUnqualifiedId() const noexcept {
    return prefer_unqualified_id_;
  }

  void ApplyCatalog(std::vector<pike::ai::ModelInfo> models,
                    std::span<const std::string> default_scope_patterns,
                    bool filter_chat_only = false) {
    std::vector<pike::ai::ModelInfo> next_available;
    std::vector<std::string> next_ids;
    next_available.reserve(models.size());
    next_ids.reserve(models.size());
    for (pike::ai::ModelInfo& model : models) {
      if (filter_chat_only && model.kind != pike::ai::ModelKind::kChat) {
        continue;
      }
      next_ids.push_back(model.id);
      next_available.push_back(std::move(model));
    }
    available_models_ = std::move(next_available);
    model_ids_ = std::move(next_ids);

    if (!user_overrode_scoped_models_) {
      if (!default_scope_patterns.empty() && !available_models_.empty()) {
        std::vector<std::string> patterns(default_scope_patterns.begin(),
                                          default_scope_patterns.end());
        scoped_models_ =
            pike::ai::ResolveModelScope(patterns, available_models_)
                .scoped_models;
      } else if (default_scope_patterns.empty()) {
        scoped_models_.clear();
      }
    } else if (!available_models_.empty()) {
      for (pike::ai::ScopedModel& sm : scoped_models_) {
        for (const pike::ai::ModelInfo& avail : available_models_) {
          if (MatchesModelInfo(avail, sm.model)) {
            sm.model = avail;
            break;
          }
        }
      }
    }
  }

  void SetScopedModels(std::vector<pike::ai::ScopedModel> scoped) {
    scoped_models_ = std::move(scoped);
    user_overrode_scoped_models_ = true;
  }

  void ReplaceScopedModels(std::vector<pike::ai::ScopedModel> scoped) {
    scoped_models_ = std::move(scoped);
  }

  [[nodiscard]] const std::vector<pike::ai::ModelInfo>& AvailableModels()
      const noexcept {
    return available_models_;
  }

  [[nodiscard]] const std::vector<std::string>& ModelIds() const noexcept {
    return model_ids_;
  }

  [[nodiscard]] const std::vector<pike::ai::ScopedModel>& ScopedModels()
      const noexcept {
    return scoped_models_;
  }

  [[nodiscard]] bool UserOverrodeScopedModels() const noexcept {
    return user_overrode_scoped_models_;
  }

  [[nodiscard]] std::optional<pike::ai::ModelInfo> FindModelInfo(
      std::string_view active_model) const {
    for (const pike::ai::ModelInfo& m : available_models_) {
      if (MatchesModelKey(m, active_model)) {
        return m;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] std::vector<pike::ai::ThinkingLevel> AvailableThinkingLevels(
      std::string_view active_model,
      const std::optional<pike::ai::ModelInfo>& preferred_info =
          std::nullopt) const {
    if (preferred_info.has_value()) {
      return pike::ai::AvailableThinkingLevels(preferred_info);
    }
    return pike::ai::AvailableThinkingLevels(FindModelInfo(active_model));
  }

  [[nodiscard]] std::optional<ModelCyclePlan> PlanModelCycle(
      std::string_view active_model, std::string_view active_thinking,
      std::string_view fallback_provider, bool backward) const {
    const bool is_scoped = !scoped_models_.empty();
    struct Candidate {
      pike::ai::ModelInfo model{};
      std::optional<pike::ai::ThinkingLevel> thinking{};
      bool has_capabilities{true};
    };
    std::vector<Candidate> list;
    if (is_scoped) {
      for (const pike::ai::ScopedModel& sm : scoped_models_) {
        if (available_models_.empty() ||
            MatchesAvailableModel(sm.model, available_models_)) {
          list.push_back(Candidate{
              .model = sm.model,
              .thinking = sm.thinking_level,
              .has_capabilities =
                  !available_models_.empty() || sm.model.SupportsReasoning(),
          });
        }
      }
    } else if (!available_models_.empty()) {
      for (const pike::ai::ModelInfo& m : available_models_) {
        list.push_back(Candidate{
            .model = m,
            .thinking = std::nullopt,
            .has_capabilities = true,
        });
      }
    } else {
      for (const std::string& id : model_ids_) {
        list.push_back(Candidate{
            .model =
                pike::ai::ModelInfo{
                    .id = id,
                    .name = id,
                    .provider = std::string{fallback_provider},
                },
            .thinking = std::nullopt,
            .has_capabilities = false,
        });
      }
    }

    if (list.empty()) {
      return std::nullopt;
    }

    std::string_view active_id = active_model;
    if (active_id.empty() && available_models_.empty() &&
        fallback_provider == "mock") {
      active_id = "mock";
    }
    int current_index = -1;
    for (std::size_t i = 0; i < list.size(); ++i) {
      if (MatchesModelKey(list[i].model, active_id)) {
        current_index = static_cast<int>(i);
        break;
      }
    }

    std::size_t next_index = 0;
    if (current_index == -1) {
      next_index = backward ? (list.size() - 1) : 0;
    } else if (list.size() == 1) {
      return std::nullopt;
    } else if (backward) {
      next_index = (static_cast<std::size_t>(current_index) + list.size() - 1) %
                   list.size();
    } else {
      next_index = (static_cast<std::size_t>(current_index) + 1) % list.size();
    }

    const Candidate& chosen = list[next_index];
    ModelCyclePlan plan{
        .model = chosen.model,
        .model_key = FormatModelKey(chosen.model, prefer_unqualified_id_),
        .is_scoped = is_scoped,
    };

    const auto current_lvl = pike::ai::ParseThinkingLevel(active_thinking);
    plan.effective_thinking =
        current_lvl.value_or(pike::ai::ThinkingLevel::kOff);

    if (chosen.thinking.has_value()) {
      const pike::ai::ThinkingLevel target =
          chosen.has_capabilities ? chosen.model.ClampThinking(*chosen.thinking)
                                  : *chosen.thinking;
      plan.set_thinking = target;
      plan.effective_thinking = target;
    } else if (chosen.has_capabilities && current_lvl.has_value()) {
      const pike::ai::ThinkingLevel clamped =
          chosen.model.ClampThinking(*current_lvl);
      if (clamped != *current_lvl) {
        plan.set_thinking = clamped;
      }
      plan.effective_thinking = clamped;
    }
    return plan;
  }

  [[nodiscard]] std::optional<pike::ai::ThinkingLevel> PlanThinkingCycle(
      std::string_view active_model, std::string_view active_thinking,
      const std::optional<pike::ai::ModelInfo>& preferred_info =
          std::nullopt) const {
    const std::optional<pike::ai::ModelInfo> model_info =
        preferred_info.has_value() ? preferred_info
                                   : FindModelInfo(active_model);
    if (model_info.has_value() && !model_info->SupportsReasoning()) {
      return std::nullopt;
    }
    const std::vector<pike::ai::ThinkingLevel> levels =
        pike::ai::AvailableThinkingLevels(model_info);
    if (levels.size() <= 1) {
      return std::nullopt;
    }
    const pike::ai::ThinkingLevel current =
        pike::ai::ParseThinkingLevel(active_thinking)
            .value_or(pike::ai::ThinkingLevel::kOff);
    std::size_t next_idx = 0;
    for (std::size_t i = 0; i < levels.size(); ++i) {
      if (levels[i] == current) {
        next_idx = (i + 1) % levels.size();
        break;
      }
    }
    return levels[next_idx];
  }

 private:
  std::vector<pike::ai::ModelInfo> available_models_{};
  std::vector<std::string> model_ids_{};
  std::vector<pike::ai::ScopedModel> scoped_models_{};
  bool user_overrode_scoped_models_{false};
  bool prefer_unqualified_id_{false};
};

}  // namespace pike::frontend::detail
