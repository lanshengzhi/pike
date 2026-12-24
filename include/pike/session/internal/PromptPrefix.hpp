#pragma once

#include "pike/ai/InferenceRequest.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/config/Skills.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::session {

// Flat value snapshot of live session inputs to PromptPrefix.
// Derived presentation fields (hidden tools, tool snippets/guidelines,
// direct-MCP rule) are computed internally by PromptPrefix.
struct PrefixInput {
  bool structured{false};
  std::string opaque_prompt{};
  std::optional<std::string> custom_prompt{};
  std::string append_system_prompt{};
  std::string host_instructions{};
  std::string cwd{};
  std::vector<pike::config::ContextFile> context_files{};
  // Unfiltered skills discovered from disk (before disabled_skills filtering).
  std::vector<pike::config::Skill> discovered_skills{};
  std::vector<std::string> disabled_skills{};
  std::string model_id{};
  std::string model_name{};
  std::string model_provider{};
  std::vector<pike::ai::ToolSchema> tool_schemas{};
  std::vector<std::string> active_tools{};
  std::vector<std::string> promoted_tools{};
  std::string codemode_section{};
  std::string mcp_servers_section{};
  // An MCP server is replacing a working connection, so its tools are missing
  // for a moment. The sections derived from tools keep their committed text
  // until it settles; `mcp_servers_section` accounts for it already.
  bool mcp_reconnecting{false};
};

// Only the note of `FormatContextDelta`: `content` followed by the introduced
// skill entries.
[[nodiscard]] std::string FormatContextDeltaNote(
    const RuntimeContextDeltaRecord& delta);

// Whether `FormatContextDelta` gives any text.
[[nodiscard]] bool HasVisibleText(
    const RuntimeContextDeltaRecord& delta) noexcept;

struct PromptPrefixFallback {
  std::string system_prompt{};
  std::vector<pike::ai::ToolSchema> tools{};
};

// Single in-process owner of the cacheable model-visible prefix on the active
// branch: structured system prompt sections, Tool Selection declarations, and
// skill visibility. Holds only values, all rebuilt from Conversation Records;
// persisting a staged record is left to the function passed to `Commit`.
class PromptPrefix {
 public:
  class TurnStage {
   public:
    TurnStage() = default;
    ~TurnStage() = default;
    TurnStage(const TurnStage&) = delete;
    TurnStage& operator=(const TurnStage&) = delete;
    TurnStage(TurnStage&&) noexcept = default;
    TurnStage& operator=(TurnStage&&) noexcept = default;

    // Idempotently stages SessionGenesisRecord (if `!committed.HasGenesis()`)
    // or at most one atomic RuntimeContextDeltaRecord against `committed`.
    // Never mutates `committed`.
    void Stage(const PromptPrefix& committed, const PrefixInput& live,
               std::int64_t timestamp_ms);

    // Stages what a run that stops early must still record: the record already
    // staged for an inference, or else the tools promoted since the last one.
    // Tools that disappeared
    // are left to the next inference, because a reconnecting MCP server only
    // lacks its tools for a moment. Stages nothing new before Session Genesis.
    void StageForStop(const PromptPrefix& committed, const PrefixInput& live,
                      std::int64_t timestamp_ms);

    // Returns 0 or 1 staged prefix record for preview/compilation before
    // commit.
    [[nodiscard]] std::span<const ConversationRecord> StagedRecord()
        const noexcept PIKE_LIFETIMEBOUND;

    // Commits `[staged?, ...body...]` atomically through `commit_fn`. Only on
    // success folds the staged record into `committed` and clears it.
    template <typename CommitFn>
    [[nodiscard]] Status Commit(PromptPrefix& committed,
                                std::span<const ConversationRecord> body,
                                CommitFn&& commit_fn) {
      std::vector<ConversationRecord> batch;
      batch.reserve((staged_.has_value() ? 1U : 0U) + body.size());
      if (staged_.has_value()) {
        batch.push_back(*staged_);
      }
      batch.insert(batch.end(), body.begin(), body.end());
      if (batch.empty()) {
        return pike::Ok();
      }
      PIKE_TRY(std::forward<CommitFn>(commit_fn)(
          std::span<const ConversationRecord>{batch}));
      if (staged_.has_value()) {
        committed.Fold(*staged_);
        staged_.reset();
      }
      return pike::Ok();
    }

   private:
    std::optional<ConversationRecord> staged_{};
  };

  class Replay;

  // Rebuilds this state from the records of the active branch, then restores
  // (or, without a Session Genesis, optionally resets) the Tool Selection of
  // `pipeline`.
  void SyncBranch(std::span<const ConversationRecord* const> branch,
                  pike::tools::ToolPipeline& pipeline,
                  bool reset_if_no_genesis = true);

  [[nodiscard]] bool HasGenesis() const noexcept { return has_genesis_; }

  // Builds the fallback `(system_prompt, tools)` used before Session Genesis
  // (e.g. pre-genesis compaction or preview compilation).
  [[nodiscard]] static PromptPrefixFallback MakeFallback(
      const PrefixInput& live);

 private:
  friend class TurnStage;
  friend class Replay;

  void Reset() noexcept;
  void Fold(const ConversationRecord& record);
  void BeginGenesis(const SessionGenesisRecord& genesis);
  void AppendDistinctTools(std::span<const pike::ai::ToolSchema> tools);
  // Returns true if the delta reordered tool schemas.
  bool ApplyToolSelectionDelta(const ToolSelectionDelta& delta);

  struct SkillsChange {
    bool section_stale{false};
    std::vector<pike::config::SkillEntry> introduced{};
  };
  [[nodiscard]] SkillsChange DiffSkills(
      const pike::config::SkillCatalog& live,
      std::span<const std::string> live_disabled) const;
  // Fills the section and skill fields of `delta`.
  void StageSections(const PrefixInput& live,
                     std::span<const std::string> live_disabled,
                     RuntimeContextDeltaRecord& delta) const;
  [[nodiscard]] std::optional<ConversationRecord> ComputeNextRecord(
      const PrefixInput& live, std::int64_t timestamp_ms) const;
  // A delta that only adds the tools promoted in `live`.
  [[nodiscard]] std::optional<ConversationRecord> ComputePromotions(
      const PrefixInput& live, std::int64_t timestamp_ms) const;
  [[nodiscard]] bool DropsActiveTool(const ConversationRecord& record) const;

  bool has_genesis_{false};
  std::vector<pike::config::SystemPromptSection> sections_{};
  std::string opaque_content_{};
  std::vector<std::string> disabled_skills_{};
  // Disabled skills the model was told about in a delta, sorted.
  std::vector<std::string> announced_disabled_{};
  // What the model knows of each skill: the names listed in `<skills>`, and
  // later introduced entries, which replace a listed entry of the same name.
  std::vector<std::string> listed_skills_{};
  std::vector<pike::config::SkillEntry> introduced_skills_{};
  pike::tools::ToolSelectionState tool_selection_{};
  std::vector<pike::ai::ToolSchema> tool_schemas_{};
};

class PromptPrefix::Replay {
 public:
  explicit Replay(PromptPrefixFallback fallback = {});

  // Folds records before the active compaction window into the post-
  // compaction system prompt, tool base, and disabled-skill reminder state.
  void FoldPreWindow(const ConversationRecord& record);

  // Advances tool-selection replay (and in-window Session Genesis when no
  // pre-window genesis exists) at `message_index` in `req.messages`.
  void StepInWindow(const ConversationRecord& record, std::size_t message_index,
                    pike::ai::InferenceRequest& req);

  // Renders the system prompt for InferenceRequest::system:
  // - Genesis byte-for-byte if no pre-window section patches exist;
  // - Folded structured sections if pre-window section patches exist;
  // - `fallback.system_prompt` if no Session Genesis was seen.
  [[nodiscard]] std::string RenderSystem() const;

  // What the rendered system prompt leaves out of the pre-window skill state:
  // entries introduced since `<skills>` was sent, and skills disabled
  // mid-session. Empty when there is neither.
  [[nodiscard]] std::string PostCompactionReminder() const;

  [[nodiscard]] std::vector<pike::ai::ToolSchema> TakeTools();

 private:
  void EnsureFallbackToolsInitialized();

  PromptPrefixFallback fallback_{};
  PromptPrefix state_{};
  bool fallback_tools_initialized_{false};
};

}  // namespace pike::session
