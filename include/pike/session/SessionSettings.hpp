#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/session/CompactionConfig.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/SessionCommand.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>

namespace pike::session {

// Structured recovery budgets and reactor backoff policy for one Prompt Run.
// Decisions inspect only ErrorCode and
// structured Error fields, never human-readable message text.
struct RecoveryConfig {
  std::uint32_t max_retries{4};
  std::uint32_t max_compactions{2};
  std::chrono::milliseconds base_retry_delay{250};
  std::chrono::milliseconds max_retry_delay{8000};
  // How often the retry countdown is projected into the Read Model while the
  // reactor waits for the backoff timer.
  std::chrono::milliseconds countdown_tick{100};
};

// The values inference uses and the Read Model shows.
struct EffectiveSettings {
  std::string provider{};
  std::string model{};
  // Clamped to what `model` supports.
  pike::ai::ThinkingLevel thinking{pike::ai::ThinkingLevel::kOff};
  pike::ai::CacheRetention cache_retention{pike::ai::CacheRetention::kShort};
  pike::ai::PromptCacheScope prompt_cache_scope{
      pike::ai::PromptCacheScope::kPrefix};
  pike::config::QueueDeliveryMode steering_mode{
      pike::config::QueueDeliveryMode::kOneAtATime};
  pike::config::QueueDeliveryMode follow_up_mode{
      pike::config::QueueDeliveryMode::kOneAtATime};
  // Holds `model`'s window and per-model budgets. A window of 0 is unknown.
  CompactionConfig compaction{};
  bool auto_retry{true};
  RecoveryConfig recovery{};
};

// What the session was started with, before history and `config.json` apply.
struct LaunchSettings {
  std::string provider{};
  std::string model{};
  std::optional<pike::ai::ThinkingLevel> thinking{};
  // The caller named the value itself, so it outranks a resumed history.
  bool explicit_model{false};
  bool explicit_thinking{false};
  std::optional<pike::ai::CacheRetention> cache_retention{};
  std::optional<pike::ai::PromptCacheScope> prompt_cache_scope{};
  pike::config::QueueDeliveryMode steering_mode{
      pike::config::QueueDeliveryMode::kOneAtATime};
  pike::config::QueueDeliveryMode follow_up_mode{
      pike::config::QueueDeliveryMode::kOneAtATime};
  CompactionConfig compaction{};
  bool auto_retry{true};
  RecoveryConfig recovery{};
  // Outranks `retry.max_retries`; the retry switch is separate.
  std::optional<std::uint32_t> retry_budget{};
};

// What a branch recorded. Empty strings were never recorded.
struct BranchSettings {
  std::string provider{};
  std::string model{};
  // Level in effect at the end of the branch.
  std::string thinking_level{};
  // Level the user chose; empty when the branch has no change record.
  std::string chosen_thinking_level{};
};

// ---- Changes besides the session commands -----------------------------------

struct ModelSwitched {
  std::string model{};
  // Level named beside the model in the scoped list (`model:level`).
  std::optional<pike::ai::ThinkingLevel> scoped_thinking{};
  std::optional<pike::ai::ThinkingLevel> thinking{};
};
struct ModelCleared {};
// Model metadata may have changed under the active model.
struct CatalogRefreshed {};
// `config.json` was read: at startup or by `/reload`.
struct ConfigLoaded {
  pike::config::Settings merged{};
  // The branch ran at some level, so a new default must not replace it.
  bool branch_has_thinking{false};
};
// The user saved settings from the menu.
struct UserSettingsSaved {
  pike::config::UserSettingsPatch patch{};
  // Settings with the patch applied, or nullopt when the session has no
  // `config.json` loaded.
  std::optional<pike::config::Settings> merged{};
};
// Another session took over this process; choices made for the last one end.
struct HistoryOpened {
  BranchSettings recorded{};
  // The open completes a launch, so explicit launch values outrank `recorded`.
  bool launching{false};
};
struct BranchEntered {
  BranchSettings recorded{};
};

using SettingsChange =
    std::variant<SetThinkingLevel, SetCachePolicy, SetAutoCompaction,
                 SetAutoRetry, SetQueueMode, ModelSwitched, ModelCleared,
                 CatalogRefreshed, ConfigLoaded, UserSettingsSaved,
                 HistoryOpened, BranchEntered>;

// Which Read Model values a change moved.
struct SettingsDelta {
  bool provider{false};
  bool model{false};
  bool thinking{false};
  bool cache_retention{false};
  bool prompt_cache_scope{false};
  bool steering_mode{false};
  bool follow_up_mode{false};
  bool auto_compaction{false};
  bool auto_retry{false};

  bool operator==(const SettingsDelta&) const = default;
};

// Sole owner of a session's settings (ADR-0012): holds every source, and
// resolves them in one order. Does no disk, history, or event I/O; the Session
// Coordinator feeds it changes and publishes the result.
class SessionSettings {
 public:
  // `models` must outlive this object.
  SessionSettings(const pike::ai::ModelRuntime& models, LaunchSettings launch);

  [[nodiscard]] const EffectiveSettings& Effective() const noexcept {
    return effective_;
  }
  // Applies `change` and returns the values that actually changed.
  SettingsDelta Apply(const SettingsChange& change);

  // The history record for the thinking level in effect.
  [[nodiscard]] ThinkingLevelChangeRecord ThinkingRecord() const;
  // True while history lacks a level the user chose.
  [[nodiscard]] bool ThinkingUnrecorded() const noexcept {
    return thinking_unrecorded_;
  }
  // History now holds `ThinkingRecord()`. Changes no effective value.
  void MarkThinkingRecorded();

 private:
  // Chosen for this session only; never written to disk or history.
  struct Overrides {
    std::optional<pike::ai::CacheRetention> cache_retention{};
    std::optional<pike::ai::PromptCacheScope> prompt_cache_scope{};
    std::optional<pike::config::QueueDeliveryMode> steering_mode{};
    std::optional<pike::config::QueueDeliveryMode> follow_up_mode{};
    std::optional<bool> auto_compaction{};
    std::optional<bool> auto_retry{};
  };

  void On(const SetThinkingLevel& change);
  void On(const SetCachePolicy& change);
  void On(const SetAutoCompaction& change);
  void On(const SetAutoRetry& change);
  void On(const SetQueueMode& change);
  void On(const ModelSwitched& change);
  void On(const ModelCleared& change);
  void On(const CatalogRefreshed& change);
  void On(const ConfigLoaded& change);
  void On(const UserSettingsSaved& change);
  void On(const HistoryOpened& change);
  void On(const BranchEntered& change);

  void DropOverrides();
  void Restore(const BranchSettings& recorded, bool launching);
  void MoveToModel(std::string model, std::string provider);
  void AdoptMetadata(const pike::ai::ModelInfo& info);
  void ClearWindow() noexcept;
  void ResolveThinkingForModel(
      std::optional<pike::ai::ThinkingLevel> scoped = std::nullopt);
  [[nodiscard]] pike::ai::ThinkingLevel DefaultThinking() const;
  [[nodiscard]] std::optional<pike::ai::ThinkingLevel> ModelThinking() const;
  [[nodiscard]] pike::ai::CacheRetention ResolveCacheRetention() const;
  [[nodiscard]] pike::ai::PromptCacheScope ResolvePromptCacheScope() const;
  [[nodiscard]] bool IsActiveModel(const std::string& model) const;
  // Recomputes `effective_` from the sources below.
  void Resolve();

  std::reference_wrapper<const pike::ai::ModelRuntime> models_;
  LaunchSettings launch_;
  std::optional<pike::config::Settings> config_{};
  Overrides overrides_{};
  // What the user chose. Kept across model switches, so a level that one model
  // cannot reach comes back with the next model that can.
  std::optional<pike::ai::ThinkingLevel> chosen_thinking_{};
  // What the active model should run at, before clamping.
  pike::ai::ThinkingLevel target_thinking_{pike::ai::ThinkingLevel::kOff};
  bool thinking_unrecorded_{false};
  std::size_t context_window_tokens_{0};
  std::size_t max_output_tokens_{0};
  EffectiveSettings effective_{};
};

}  // namespace pike::session
