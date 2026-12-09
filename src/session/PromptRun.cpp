#include "SessionInternal.hpp"

#include "pike/ai/Thinking.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/support/Overloaded.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace prun_detail {

constexpr std::string_view kRemovedSectionsPrefix =
    "Removed system prompt sections: ";

enum class RecoveryAction : std::uint8_t { kFail = 0, kRetry, kCompact };

struct RecoveryDecision {
  RecoveryAction action{RecoveryAction::kFail};
  std::chrono::milliseconds delay{};
  std::uint32_t attempt{0};
  std::uint32_t retry_budget{0};
};

RecoveryConfig NormalizeRecoveryConfig(RecoveryConfig cfg) noexcept {
  constexpr auto kZero = std::chrono::milliseconds{0};
  constexpr auto kOne = std::chrono::milliseconds{1};
  cfg.base_retry_delay = std::max(cfg.base_retry_delay, kZero);
  cfg.max_retry_delay = std::max(cfg.max_retry_delay, cfg.base_retry_delay);
  cfg.countdown_tick = std::max(cfg.countdown_tick, kOne);
  return cfg;
}

bool IsTransientError(pike::ErrorCode code) noexcept {
  return code == pike::ErrorCode::kRateLimited ||
         code == pike::ErrorCode::kNetworkError ||
         code == pike::ErrorCode::kTimeout ||
         code == pike::ErrorCode::kUpstreamServerError;
}

std::chrono::milliseconds ComputeRetryDelay(const RecoveryConfig& cfg,
                                            const pike::Error& error,
                                            std::uint32_t attempt) noexcept {
  if (error.retry_after_ms > 0) {
    constexpr auto kMaxMs = std::chrono::milliseconds::max().count();
    return std::chrono::milliseconds{
        static_cast<std::int64_t>(std::min<std::uint64_t>(
            error.retry_after_ms, static_cast<std::uint64_t>(kMaxMs)))};
  }
  auto delay = cfg.base_retry_delay;
  if (delay <= std::chrono::milliseconds{0}) {
    return delay;
  }
  for (std::uint32_t i = 1; i < attempt && delay < cfg.max_retry_delay; ++i) {
    delay = std::min(delay * 2, cfg.max_retry_delay);
  }
  return delay;
}

std::string NormalizeOutcome(const pike::tools::ToolOutcome& outcome) {
  if (outcome.success ||
      outcome.error_presentation ==
          pike::tools::ToolErrorPresentation::kToolRenderedBody) {
    return outcome.content;
  }
  std::string text = "Error[" +
                     std::string{pike::ErrorCodeName(outcome.error.code)} +
                     "]: " + outcome.error.message;
  if (!outcome.content.empty()) {
    text += '\n' + outcome.content;
  }
  return text;
}

std::uint64_t CeilMs(std::chrono::steady_clock::duration duration) noexcept {
  if (duration <= std::chrono::steady_clock::duration::zero()) {
    return 0;
  }
  const auto ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  return static_cast<std::uint64_t>((ns + 999'999) / 1'000'000);
}

std::optional<std::string_view> TryMatchSectionOpenTag(std::string_view text,
                                                       std::size_t pos) {
  if (pos >= text.size() || text[pos] != '<') {
    return std::nullopt;
  }
  const std::size_t gt = text.find('>', pos + 1);
  if (gt == std::string_view::npos || gt == pos + 1 || gt + 1 >= text.size() ||
      text[gt + 1] != '\n') {
    return std::nullopt;
  }
  const std::string_view name = text.substr(pos + 1, gt - (pos + 1));
  for (const char ch : name) {
    if (std::isalnum(static_cast<unsigned char>(ch)) == 0 && ch != '_' &&
        ch != '-') {
      return std::nullopt;
    }
  }
  return name;
}

std::vector<pike::config::SystemPromptSection> ParsePromptSectionsFromRendered(
    std::string_view rendered) {
  std::vector<pike::config::SystemPromptSection> sections;
  std::size_t cursor = 0;
  std::size_t preamble_end = std::string_view::npos;
  while (cursor < rendered.size()) {
    const auto open_tag = TryMatchSectionOpenTag(rendered, cursor);
    if (!open_tag) {
      const std::size_t sep = rendered.find("\n\n<", cursor);
      if (sep == std::string_view::npos) {
        if (sections.empty()) {
          sections.push_back({.name = "preamble",
                              .text = std::string{rendered.substr(cursor)}});
        }
        break;
      }
      if (sections.empty() && preamble_end == std::string_view::npos) {
        preamble_end = sep;
        sections.push_back(
            {.name = "preamble", .text = std::string{rendered.substr(0, sep)}});
      }
      cursor = sep + 2;
      continue;
    }
    const std::string close_marker = "\n</" + std::string{*open_tag} + ">";
    std::size_t search_from = cursor + open_tag->size() + 3;
    std::size_t close_pos = std::string_view::npos;
    while (search_from <= rendered.size()) {
      const std::size_t cand = rendered.find(close_marker, search_from);
      if (cand == std::string_view::npos) {
        break;
      }
      const std::size_t after = cand + close_marker.size();
      if (after == rendered.size() || rendered[after] == '\n') {
        close_pos = cand;
        break;
      }
      search_from = cand + 1;
    }
    if (close_pos == std::string_view::npos) {
      break;
    }
    const std::size_t block_end = close_pos + close_marker.size();
    if (*open_tag == "preamble") {
      const std::size_t inner = open_tag->size() + 3;
      sections.push_back({.name = "preamble",
                          .text = std::string{rendered.substr(
                              cursor + inner, close_pos - (cursor + inner))}});
    } else {
      sections.push_back(
          {.name = std::string{*open_tag},
           .text = std::string{rendered.substr(cursor, block_end - cursor)}});
    }
    cursor = block_end;
    while (cursor < rendered.size() && rendered[cursor] == '\n') {
      ++cursor;
    }
  }
  return sections;
}

void ApplyPromptDeltaContentToSections(
    std::vector<pike::config::SystemPromptSection>& sections,
    std::string_view content) {
  for (auto& parsed : ParsePromptSectionsFromRendered(content)) {
    const auto it =
        std::find_if(sections.begin(), sections.end(),
                     [&](const auto& s) { return s.name == parsed.name; });
    if (it != sections.end()) {
      it->text = std::move(parsed.text);
    } else {
      sections.push_back(std::move(parsed));
    }
  }
  for (std::size_t pos = 0; pos < content.size();) {
    const std::size_t nl = content.find('\n', pos);
    const std::string_view line = nl == std::string_view::npos
                                      ? content.substr(pos)
                                      : content.substr(pos, nl - pos);
    pos = nl == std::string_view::npos ? content.size() : nl + 1;
    if (!line.starts_with(kRemovedSectionsPrefix)) {
      continue;
    }
    std::string_view rest = line.substr(kRemovedSectionsPrefix.size());
    while (!rest.empty()) {
      const std::size_t comma = rest.find(',');
      std::string_view item =
          comma == std::string_view::npos ? rest : rest.substr(0, comma);
      rest = comma == std::string_view::npos ? std::string_view{}
                                             : rest.substr(comma + 1);
      while (!item.empty() && item.front() == ' ') {
        item.remove_prefix(1);
      }
      while (!item.empty() && (item.back() == ' ' || item.back() == '\r')) {
        item.remove_suffix(1);
      }
      if (!item.empty()) {
        std::erase_if(sections, [&](const auto& s) { return s.name == item; });
      }
    }
  }
}

std::string FormatSystemPromptSectionDeltas(
    const std::vector<pike::config::SystemPromptSectionDelta>& deltas) {
  std::string out;
  std::vector<std::string> removed_ids;
  for (const auto& d : deltas) {
    if (!d.value) {
      if (!d.name.empty()) {
        removed_ids.push_back(d.name);
      }
      continue;
    }
    if (!out.empty()) {
      out += "\n\n";
    }
    const std::string open_prefix = "<" + d.name + ">\n";
    if (d.value->starts_with(open_prefix)) {
      out += *d.value;
    } else {
      out += open_prefix + *d.value + "\n</" + d.name + ">";
    }
  }
  if (!removed_ids.empty()) {
    if (!out.empty()) {
      out += "\n\n";
    }
    out += kRemovedSectionsPrefix;
    for (std::size_t i = 0; i < removed_ids.size(); ++i) {
      if (i > 0) {
        out += ", ";
      }
      out += removed_ids[i];
    }
  }
  return out;
}

struct ActiveLineageToolState {
  std::vector<std::string> ordered_names{};
  std::unordered_set<std::string> active_set{};

  void AddTools(const std::vector<pike::ai::ToolSchema>& tools) {
    for (const auto& t : tools) {
      if (!t.name.empty() && active_set.insert(t.name).second) {
        ordered_names.push_back(t.name);
      }
    }
  }
  void RemoveTools(const std::vector<std::string>& removed) {
    for (const std::string& name : removed) {
      if (active_set.erase(name) > 0) {
        std::erase(ordered_names, name);
      }
    }
  }
};

ActiveLineageToolState CollectActiveLineageTools(
    const std::vector<const HistoryEntry*>& lineage) {
  ActiveLineageToolState state;
  bool saw_genesis = false;
  for (const HistoryEntry* entry : lineage) {
    if (!entry) {
      continue;
    }
    if (const auto* g =
            std::get_if<SessionGenesisRecord>(entry->record.get())) {
      if (!saw_genesis) {
        saw_genesis = true;
        state.AddTools(g->frozen_tools);
      }
    } else if (const auto* d = std::get_if<RuntimeContextDeltaRecord>(
                   entry->record.get())) {
      state.RemoveTools(d->removed_tools);
      state.AddTools(d->added_tools);
    }
  }
  return state;
}

std::vector<std::string> ComputeRemovedTools(
    const ActiveLineageToolState& lineage_tools,
    const std::vector<pike::ai::ToolSchema>& current_tools) {
  std::unordered_set<std::string_view> current_names;
  current_names.reserve(current_tools.size());
  for (const auto& t : current_tools) {
    if (!t.name.empty()) {
      current_names.insert(t.name);
    }
  }
  std::vector<std::string> removed;
  for (const std::string& prev : lineage_tools.ordered_names) {
    if (!current_names.contains(prev)) {
      removed.push_back(prev);
    }
  }
  return removed;
}

struct StreamedTurn {
  struct PendingToolSlot {
    std::size_t call_index{0};
    std::size_t block_pos{0};
    std::string id{};
    std::string name{};
    std::string arguments{};
    std::string thought_signature{};
    bool finalized{false};
  };

  std::string text{};
  std::string text_signature{};
  std::string reasoning{};
  std::string signature{};
  std::vector<pike::ai::AssistantBlock> blocks{};
  std::vector<PendingToolSlot> tool_slots{};
  std::vector<pike::ai::ToolCall> tool_calls{};
  std::vector<std::string> tool_thought_signatures{};
  std::optional<pike::ai::TokenUsage> usage{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};

  void Reset() { *this = StreamedTurn{}; }

  std::string CapturePrecedingThoughtSignature() const {
    for (std::size_t i = blocks.size(); i > 0; --i) {
      if (const auto* tb =
              std::get_if<pike::ai::ThinkingBlock>(&blocks[i - 1])) {
        return tb->signature;
      }
      if (std::holds_alternative<pike::ai::ToolUseBlock>(blocks[i - 1])) {
        break;
      }
    }
    return {};
  }

  pike::ai::ThinkingBlock& EnsureWritableThinkingBlock() {
    const auto* back =
        blocks.empty() ? nullptr
                       : std::get_if<pike::ai::ThinkingBlock>(&blocks.back());
    if (!back || (back->thinking.empty() && !back->signature.empty())) {
      blocks.emplace_back(pike::ai::ThinkingBlock{});
    }
    return std::get<pike::ai::ThinkingBlock>(blocks.back());
  }

  pike::ai::TextBlock& EnsureTextBlock() {
    if (blocks.empty() ||
        !std::holds_alternative<pike::ai::TextBlock>(blocks.back())) {
      blocks.emplace_back(pike::ai::TextBlock{});
    }
    return std::get<pike::ai::TextBlock>(blocks.back());
  }

  std::vector<pike::ai::AssistantBlock> BuildFinalizedBlocks() const {
    std::unordered_set<std::size_t> unfinalized;
    for (const auto& s : tool_slots) {
      if (!s.finalized) {
        unfinalized.insert(s.block_pos);
      }
    }
    if (unfinalized.empty()) {
      return blocks;
    }
    std::vector<pike::ai::AssistantBlock> filtered;
    filtered.reserve(blocks.size());
    for (std::size_t i = 0; i < blocks.size(); ++i) {
      if (!unfinalized.contains(i)) {
        filtered.push_back(blocks[i]);
      }
    }
    return filtered;
  }

  void ApplyEvent(const pike::ai::StreamEvent& event) {
    std::visit(
        pike::Overloaded{
            [&](const pike::ai::TextDelta& item) {
              text += item.text;
              EnsureTextBlock().text += item.text;
            },
            [&](const pike::ai::TextSignature& item) {
              text_signature += item.signature;
              EnsureTextBlock().signature += item.signature;
            },
            [&](const pike::ai::ReasoningDelta& item) {
              reasoning += item.text;
              EnsureWritableThinkingBlock().thinking += item.text;
            },
            [&](const pike::ai::ThinkingSignature& item) {
              signature += item.signature;
              if (item.signature.starts_with("redacted_thinking:")) {
                blocks.emplace_back(
                    pike::ai::ThinkingBlock{.signature = item.signature});
              } else {
                EnsureWritableThinkingBlock().signature += item.signature;
              }
            },
            [&](const pike::ai::ToolCallDelta& item) {
              for (PendingToolSlot& s : tool_slots) {
                if (!s.finalized && s.call_index == item.index) {
                  if (s.id.empty() && !item.id.empty()) {
                    s.id = item.id;
                  }
                  if (s.name.empty() && !item.name.empty()) {
                    s.name = item.name;
                  }
                  s.arguments += item.arguments_fragment;
                  blocks[s.block_pos] = pike::ai::ToolUseBlock{
                      .id = s.id, .name = s.name, .input_json = s.arguments};
                  return;
                }
              }
              std::string thought_sig = CapturePrecedingThoughtSignature();
              const std::size_t pos = blocks.size();
              blocks.emplace_back(pike::ai::ToolUseBlock{
                  .id = item.id,
                  .name = item.name,
                  .input_json = item.arguments_fragment});
              tool_slots.push_back(
                  {.call_index = item.index,
                   .block_pos = pos,
                   .id = item.id,
                   .name = item.name,
                   .arguments = item.arguments_fragment,
                   .thought_signature = std::move(thought_sig)});
            },
            [&](const pike::ai::ToolCall& item) {
              PendingToolSlot* slot = nullptr;
              if (!item.id.empty()) {
                for (auto& s : tool_slots) {
                  if (!s.finalized && s.id == item.id) {
                    slot = &s;
                    break;
                  }
                }
              }
              if (!slot) {
                for (auto& s : tool_slots) {
                  if (!s.finalized) {
                    slot = &s;
                    break;
                  }
                }
              }
              pike::ai::ToolUseBlock use_blk{.id = item.id,
                                             .name = item.name,
                                             .input_json = item.arguments};
              if (slot) {
                slot->finalized = true;
                slot->id = item.id;
                slot->name = item.name;
                slot->arguments = item.arguments;
                blocks[slot->block_pos] = std::move(use_blk);
                tool_calls.push_back(item);
                tool_thought_signatures.push_back(slot->thought_signature);
              } else {
                std::string thought_sig = CapturePrecedingThoughtSignature();
                blocks.emplace_back(std::move(use_blk));
                tool_calls.push_back(item);
                tool_thought_signatures.push_back(std::move(thought_sig));
              }
            },
            [&](const pike::ai::TokenUsage& item) { usage = item; },
            [&](const pike::ai::StreamFinished& item) {
              finish_reason = item.reason;
            },
        },
        event);
  }
};

std::vector<pike::ai::ContentBlock> BuildUserContentBlocks(
    const std::string& text, const std::vector<pike::ai::ImageBlock>& images) {
  if (images.empty()) {
    return {};
  }
  std::vector<pike::ai::ContentBlock> blocks;
  blocks.reserve(1 + images.size());
  if (!text.empty()) {
    blocks.push_back(pike::ai::TextBlock{.text = text});
  }
  for (const auto& img : images) {
    blocks.push_back(img);
  }
  return blocks;
}

AssistantTurnRecord BuildAssistantTurnRecord(
    const SessionCoordinator::Config& cfg, const StreamedTurn& turn,
    pike::ai::ThinkingLevel thinking, std::string_view stop_reason,
    std::string error_message = {}) {
  AssistantTurnRecord rec{
      .text = turn.text,
      .text_signature = turn.text_signature,
      .reasoning = turn.reasoning,
      .reasoning_signature = turn.signature,
      .provider = cfg.provider,
      .model = cfg.model,
      .thinking_level = std::string{pike::ai::ThinkingLevelName(thinking)},
      .usage = turn.usage,
      .stop_reason = std::string{stop_reason},
      .error_message = std::move(error_message),
      .timestamp_ms = detail::NowMs(),
      .blocks = turn.BuildFinalizedBlocks(),
  };
  rec.tool_calls.reserve(turn.tool_calls.size());
  for (std::size_t i = 0; i < turn.tool_calls.size(); ++i) {
    const auto& c = turn.tool_calls[i];
    rec.tool_calls.push_back({
        .id = c.id,
        .name = c.name,
        .arguments = c.arguments,
        .thought_signature = i < turn.tool_thought_signatures.size()
                                 ? turn.tool_thought_signatures[i]
                                 : std::string{},
    });
  }
  return rec;
}

}  // namespace prun_detail

struct SessionCoordinator::Impl::PromptRun
    : std::enable_shared_from_this<PromptRun> {
  using Host = SessionCoordinator::Impl;

  PromptRun(Host& host_ref, std::string turn_id_in, std::string prompt_in,
            std::vector<pike::ai::ImageBlock> images_in = {})
      : host_handle(host_ref.lifetime.Weak()),
        turn_id(std::move(turn_id_in)),
        prompt_record(UserPromptRecord{
            .text = prompt_in,
            .content_blocks =
                prun_detail::BuildUserContentBlocks(prompt_in, images_in),
            .timestamp_ms = detail::NowMs(),
        }),
        recovery_config(
            prun_detail::NormalizeRecoveryConfig(host_ref.config.recovery)),
        compaction(host_ref.EffectiveCompactionConfig()) {}

  PromptRun(Host& host_ref, std::string turn_id_in,
            RuntimeContextDeltaRecord synthetic_record)
      : host_handle(host_ref.lifetime.Weak()),
        turn_id(std::move(turn_id_in)),
        prompt_record(std::move(synthetic_record)),
        recovery_config(
            prun_detail::NormalizeRecoveryConfig(host_ref.config.recovery)),
        compaction(host_ref.EffectiveCompactionConfig()) {}

  PromptRun(Host& host_ref, std::string turn_id_in)
      : host_handle(host_ref.lifetime.Weak()),
        turn_id(std::move(turn_id_in)),
        recovery_config(
            prun_detail::NormalizeRecoveryConfig(host_ref.config.recovery)),
        compaction(host_ref.EffectiveCompactionConfig()) {}

  pike::WeakHandle<Host> host_handle;
  std::string turn_id{};
  std::optional<ConversationRecord> prompt_record{};
  std::optional<SessionGenesisRecord> pending_genesis{};
  std::vector<pike::config::SystemPromptSection> pending_genesis_sections{};
  std::optional<RuntimeContextDeltaRecord> pending_delta{};
  std::vector<pike::config::SystemPromptSection> pending_delta_sections{};
  bool prompt_pending{false};
  bool prompt_committed{false};
  bool inference_started{false};
  std::size_t committed_records{0};

  RecoveryConfig recovery_config;
  ContextCompaction compaction;
  std::uint32_t retries_used{0};
  std::uint32_t compactions_used{0};
  std::uint32_t proactive_compactions_used{0};

  pike::ai::InferenceRequest current_request{};
  prun_detail::StreamedTurn streamed{};

  pike::CancelSource run_cancel{};
  pike::CancelSource retry_cancel{};
  pike::AsyncOp task_op{};
  bool waiting_retry{false};
  bool retry_aborted{false};
  bool finished{false};

  pike::Status CommitSingle(Host& host, const ConversationRecord& record) {
    PIKE_TRY(host.CommitRecord(record, turn_id));
    ++committed_records;
    return pike::Ok();
  }

  pike::Status FlushPendingAndAppend(
      Host& host, std::span<const ConversationRecord> extra_records) {
    std::vector<ConversationRecord> batch;
    batch.reserve(3 + extra_records.size());
    std::optional<std::size_t> genesis_slot, delta_slot;
    bool includes_prompt = false;
    if (pending_genesis) {
      genesis_slot = batch.size();
      batch.push_back(*pending_genesis);
    }
    if (pending_delta) {
      delta_slot = batch.size();
      batch.push_back(*pending_delta);
    }
    if (prompt_pending && prompt_record) {
      includes_prompt = true;
      batch.push_back(*prompt_record);
    }
    batch.insert(batch.end(), extra_records.begin(), extra_records.end());
    if (batch.empty()) {
      return pike::Ok();
    }
    PIKE_ASSIGN_OR_RETURN(auto ids, host.CommitRecords(batch, turn_id));
    committed_records += ids.size();
    if (genesis_slot) {
      pending_genesis.reset();
      auto gen_secs = std::exchange(pending_genesis_sections, {});
      if (*genesis_slot < ids.size() && !gen_secs.empty()) {
        host.RecordPromptSections(ids[*genesis_slot], std::move(gen_secs));
      }
    }
    if (delta_slot) {
      pending_delta.reset();
      auto delta_secs = std::exchange(pending_delta_sections, {});
      if (*delta_slot < ids.size() && !delta_secs.empty()) {
        host.RecordPromptSections(ids[*delta_slot], std::move(delta_secs));
      }
    }
    if (includes_prompt) {
      prompt_pending = false;
      prompt_committed = true;
    }
    return pike::Ok();
  }

  pike::Status Commit(Host& host, ConversationRecord record) {
    return FlushPendingAndAppend(host, {&record, 1});
  }

  static std::vector<pike::config::SystemPromptSection>
  ResolveActivePromptSections(const Host& host,
                              const std::vector<const HistoryEntry*>& lineage) {
    std::vector<pike::config::SystemPromptSection> sections;
    bool saw_genesis = false;
    for (const HistoryEntry* entry : lineage) {
      if (!entry) {
        continue;
      }
      if (const auto* g =
              std::get_if<SessionGenesisRecord>(entry->record.get());
          g && !saw_genesis) {
        saw_genesis = true;
        const auto* cached = host.FindPromptSections(entry->id);
        sections = cached ? *cached
                          : prun_detail::ParsePromptSectionsFromRendered(
                                g->frozen_system_prompt);
      } else if (const auto* d = std::get_if<RuntimeContextDeltaRecord>(
                     entry->record.get());
                 d && d->kind == "resources_reload" && !d->content.empty()) {
        if (const auto* cached = host.FindPromptSections(entry->id)) {
          sections = *cached;
        } else {
          prun_detail::ApplyPromptDeltaContentToSections(sections, d->content);
        }
      }
    }
    return sections;
  }

  void StagePrefixRecords(Host& host) {
    pending_genesis.reset();
    pending_genesis_sections.clear();
    pending_delta.reset();
    pending_delta_sections.clear();

    const auto lineage = host.history.ActiveLineage();
    const SessionGenesisRecord* genesis = nullptr;
    std::string latest_system;
    for (const HistoryEntry* entry : lineage) {
      if (!entry) {
        continue;
      }
      if (const auto* g =
              std::get_if<SessionGenesisRecord>(entry->record.get());
          g && !genesis) {
        genesis = g;
        latest_system = g->frozen_system_prompt;
      } else if (const auto* d = std::get_if<RuntimeContextDeltaRecord>(
                     entry->record.get());
                 d && d->kind == "resources_reload" && !d->content.empty()) {
        latest_system = d->content;
      }
    }

    const auto current_tools = host.pipeline.ToolSchemas();
    const std::string effective_system =
        !host.config.system_prompt.empty()
            ? host.config.system_prompt
            : pike::config::RenderSystemPromptSections(
                  host.config.system_prompt_sections);
    if (!genesis) {
      pending_genesis_sections = host.config.system_prompt_sections;
      pending_genesis = SessionGenesisRecord{
          .frozen_system_prompt = effective_system,
          .frozen_tools = current_tools,
          .timestamp_ms = detail::NowMs(),
      };
      return;
    }

    const auto lineage_tools = prun_detail::CollectActiveLineageTools(lineage);
    std::vector<pike::ai::ToolSchema> newly_added;
    for (const auto& t : current_tools) {
      if (!t.name.empty() && !lineage_tools.active_set.contains(t.name)) {
        newly_added.push_back(t);
      }
    }
    auto newly_removed =
        prun_detail::ComputeRemovedTools(lineage_tools, current_tools);

    std::string delta_content;
    if (!host.config.system_prompt_sections.empty()) {
      const auto prev = ResolveActivePromptSections(host, lineage);
      if (!prev.empty()) {
        delta_content = prun_detail::FormatSystemPromptSectionDeltas(
            pike::config::DiffSystemPromptSections(
                prev, host.config.system_prompt_sections));
      } else if (!effective_system.empty() &&
                 effective_system != latest_system) {
        delta_content = effective_system;
      }
      if (!delta_content.empty()) {
        pending_delta_sections = host.config.system_prompt_sections;
      }
    } else if (!effective_system.empty() && effective_system != latest_system) {
      delta_content = effective_system;
    }

    if (!delta_content.empty() || !newly_added.empty() ||
        !newly_removed.empty()) {
      pending_delta = RuntimeContextDeltaRecord{
          .kind = "resources_reload",
          .content = std::move(delta_content),
          .added_tools = std::move(newly_added),
          .timestamp_ms = detail::NowMs(),
          .removed_tools = std::move(newly_removed),
      };
    }
  }

  std::vector<ConversationRecord> CollectStagedRecords() const {
    std::vector<ConversationRecord> extra;
    extra.reserve(3);
    if (pending_genesis) {
      extra.push_back(*pending_genesis);
    }
    if (pending_delta) {
      extra.push_back(*pending_delta);
    }
    if (prompt_pending && prompt_record) {
      extra.push_back(*prompt_record);
    }
    return extra;
  }

  pike::ai::InferenceRequest BuildTurnRequest(
      Host& host, std::span<const ConversationRecord> extra) const {
    const ContextCompiler compiler;
    const ContextCompiler::Options opts{
        .fallback_tools = host.pipeline.ToolSchemas(),
        .session_id = std::string{host.history.session_id()},
        .system_suffix = host.EffectiveWorkspaceSystemSuffix(),
        .cache_retention = host.EffectiveCacheRetention(),
        .cache_scope = host.EffectivePromptCacheScope(),
        .cache_scope_override = host.config.prompt_cache_scope,
    };
    pike::ai::InferenceRequest req;
    if (!extra.empty()) {
      auto staged = host.history.ActiveRecords();
      staged.insert(staged.end(), extra.begin(), extra.end());
      req = compiler.Compile(host.config.system_prompt, staged,
                             host.config.model, opts);
    } else {
      req = compiler.Compile(host.config.system_prompt, host.history,
                             host.config.model, opts);
    }
    req.thinking = host.config.thinking;
    return req;
  }

  pike::ai::InferenceRequest BuildTurnRequest(Host& host) const {
    return BuildTurnRequest(host, CollectStagedRecords());
  }

  prun_detail::RecoveryDecision DecideRecovery(
      const Host& host, const pike::Error& error) const noexcept {
    prun_detail::RecoveryDecision d;
    if (error.partial_output_emitted) {
      return d;
    }
    if (error.code == pike::ErrorCode::kContextLengthExceeded) {
      if (host.config.compaction.enabled &&
          compactions_used < recovery_config.max_compactions) {
        d.action = prun_detail::RecoveryAction::kCompact;
      }
      return d;
    }
    if (host.config.auto_retry_enabled &&
        prun_detail::IsTransientError(error.code) &&
        retries_used < recovery_config.max_retries) {
      d.action = prun_detail::RecoveryAction::kRetry;
      d.attempt = retries_used + 1;
      d.retry_budget = recovery_config.max_retries;
      d.delay =
          prun_detail::ComputeRetryDelay(recovery_config, error, d.attempt);
    }
    return d;
  }

  pike::Task<pike::Result<bool>> ExecuteCompaction(bool force,
                                                   std::string reason) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (force) {
      if (const auto st = FlushPendingAndAppend(*host, {}); !st) {
        co_return std::unexpected(st.error());
      }
    }
    auto self = shared_from_this();
    const bool will_retry = (reason == "overflow");
    co_return co_await RunCompactionCommit(
        compaction.config(), host->history, host->models.Inference(),
        {.reason = std::move(reason),
         .provider = host->config.provider,
         .model = host->config.model,
         .system_prompt = host->config.system_prompt,
         .fallback_tools = host->pipeline.ToolSchemas(),
         .force = force,
         .will_retry_on_success = will_retry},
        [self]() { return self->host_handle.Alive() && !self->finished; },
        [self, force](ConversationRecord rec) -> pike::Status {
          Host* live = self->host_handle.Get();
          if (!live || self->finished) {
            return pike::Fail(pike::ErrorCode::kCancelled,
                              "session closed during compaction");
          }
          return force ? self->Commit(*live, std::move(rec))
                       : self->CommitSingle(*live, rec);
        },
        [self](ReadModelPatchPayload payload) {
          if (Host* live = self->host_handle.Get(); live && !self->finished) {
            live->Publish(std::move(payload));
          }
        },
        run_cancel.Token());
  }

  pike::Task<pike::Status> MaybeProactiveCompact() {
    Host* host = host_handle.Get();
    if (!host || finished || !compaction.ProactiveEnabled() ||
        proactive_compactions_used >=
            compaction.config().max_proactive_compactions) {
      co_return pike::Ok();
    }
    const auto staged = CollectStagedRecords();
    if (!compaction.ShouldCompact(host->history, staged,
                                  BuildTurnRequest(*host, staged))) {
      co_return pike::Ok();
    }
    host->Publish(CompactionStarted{
        .reason = "threshold",
        .compaction_attempt = proactive_compactions_used + 1});
    auto compacted = co_await ExecuteCompaction(false, "threshold");
    if (!compacted) {
      co_return std::unexpected(std::move(compacted.error()));
    }
    if (*compacted) {
      ++proactive_compactions_used;
    }
    co_return pike::Ok();
  }

  pike::Task<bool> WaitRetryBackoff(const prun_detail::RecoveryDecision& dec,
                                    const pike::Error& in_flight) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    const auto delay_ms = static_cast<std::uint64_t>(dec.delay.count());
    host->Publish(RecoveryRetryScheduled{
        .attempt = dec.attempt,
        .budget = dec.retry_budget,
        .delay_ms = delay_ms,
        .remaining_ms = delay_ms,
        .error_code = std::string{ErrorCodeName(in_flight.code)},
    });
    if (host->IsInterruptRequested() || run_cancel.IsCancelled()) {
      co_return false;
    }

    retry_cancel = pike::CancelSource{};
    retry_aborted = false;
    waiting_retry = true;
    const auto retry_at = pike::EventLoop::Now() + dec.delay;
    std::uint64_t last_remaining = delay_ms;

    while (true) {
      host = host_handle.Get();
      if (!host || finished || host->IsInterruptRequested() ||
          run_cancel.IsCancelled() || retry_aborted) {
        waiting_retry = false;
        co_return false;
      }
      const auto now = pike::EventLoop::Now();
      if (now >= retry_at) {
        break;
      }
      const auto rem_dur =
          std::chrono::duration_cast<std::chrono::milliseconds>(retry_at - now);
      const auto step =
          std::max(std::chrono::milliseconds{1},
                   std::min(recovery_config.countdown_tick, rem_dur));
      const auto slept =
          co_await pike::Sleep(host->loop, step, retry_cancel.Token());
      host = host_handle.Get();
      if (!host || finished || !slept || host->IsInterruptRequested() ||
          run_cancel.IsCancelled() || retry_aborted) {
        waiting_retry = false;
        co_return false;
      }
      const auto after = pike::EventLoop::Now();
      if (after < retry_at) {
        const std::uint64_t rem =
            std::min(prun_detail::CeilMs(retry_at - after), last_remaining);
        if (rem < last_remaining) {
          last_remaining = rem;
          host->Publish(RecoveryRetryCountdown{.attempt = dec.attempt,
                                               .remaining_ms = rem});
        }
      } else {
        if (last_remaining > 0) {
          host->Publish(RecoveryRetryCountdown{.attempt = dec.attempt,
                                               .remaining_ms = 0});
        }
        break;
      }
    }

    waiting_retry = false;
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    host->Publish(RecoveryRetryStarted{.attempt = dec.attempt});
    co_return true;
  }

  bool TryDrainQueued(Host& host, PromptDelivery delivery,
                      pike::Status& out_err) {
    const auto queued = host.TakeQueuedPrompts(delivery);
    if (queued.empty()) {
      return false;
    }
    std::vector<ConversationRecord> batch;
    batch.reserve(queued.size());
    for (const auto& item : queued) {
      if (item.synthetic) {
        batch.push_back(RuntimeContextDeltaRecord{
            .kind = item.synthetic_kind.empty() ? "background_job_completed"
                                                : item.synthetic_kind,
            .content = item.text,
            .timestamp_ms = detail::NowMs(),
            .details_json = item.details_json});
      } else {
        batch.push_back(UserPromptRecord{
            .text = item.text,
            .content_blocks =
                prun_detail::BuildUserContentBlocks(item.text, item.images),
            .timestamp_ms = detail::NowMs()});
      }
    }
    out_err = FlushPendingAndAppend(host, batch);
    return true;
  }

  pike::Task<bool> StreamTurnWithRecovery() {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    auto self = shared_from_this();
    retries_used = 0;
    current_request = BuildTurnRequest(*host);

    while (!finished) {
      host = host_handle.Get();
      if (!host) {
        co_return false;
      }
      streamed.Reset();
      inference_started = true;
      auto stream_st = co_await host->models.Inference().Stream(
          current_request,
          [self](const pike::ai::StreamEvent& event) {
            Host* live = self->host_handle.Get();
            if (!live || self->finished) {
              return;
            }
            if (const auto* t = std::get_if<pike::ai::TextDelta>(&event)) {
              live->Publish(AssistantTextDelta{.text = t->text});
            } else if (const auto* r =
                           std::get_if<pike::ai::ReasoningDelta>(&event)) {
              live->Publish(AssistantReasoningDelta{.text = r->text});
            }
            self->streamed.ApplyEvent(event);
          },
          run_cancel.Token());
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (stream_st) {
        co_return true;
      }

      const pike::Error err = std::move(stream_st.error());
      const auto decision = DecideRecovery(*host, err);
      if (decision.action == prun_detail::RecoveryAction::kRetry) {
        ++retries_used;
        const bool ready = co_await WaitRetryBackoff(decision, err);
        host = host_handle.Get();
        if (!host || finished) {
          co_return false;
        }
        if (!ready) {
          Finish(*host, std::unexpected(err));
          co_return false;
        }
        // Refresh request before retrying so mid-run SetThinkingLevel /
        // SetCachePolicy updates apply immediately to the next inference call.
        current_request = BuildTurnRequest(*host);
        continue;
      }
      if (decision.action == prun_detail::RecoveryAction::kCompact) {
        ++compactions_used;
        host->Publish(CompactionStarted{
            .reason = "overflow",
            .error_code = std::string{ErrorCodeName(err.code)},
            .compaction_attempt = compactions_used});
        auto compacted = co_await ExecuteCompaction(true, "overflow");
        host = host_handle.Get();
        if (!host || finished) {
          co_return false;
        }
        if (!compacted) {
          Finish(*host, std::unexpected(std::move(compacted.error())));
          co_return false;
        }
        if (!*compacted) {
          Finish(*host,
                 pike::Fail(pike::ErrorCode::kInternal,
                            "context overflow left no records to summarize"));
          co_return false;
        }
        retries_used = 0;
        current_request = BuildTurnRequest(*host);
        continue;
      }
      Finish(*host, std::unexpected(err));
      co_return false;
    }
    co_return false;
  }

  pike::Task<bool> ExecuteAndCommitToolBatch() {
    std::vector<pike::tools::ToolCallRequest> batch;
    batch.reserve(streamed.tool_calls.size());
    for (const auto& c : streamed.tool_calls) {
      batch.push_back({.id = c.id, .name = c.name, .arguments = c.arguments});
    }
    streamed.Reset();

    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    auto executed = co_await host->pipeline.ExecuteBatch(
        batch, host->BeginToolBatch(), run_cancel.Token());
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }

    std::vector<ConversationRecord> batch_records;
    batch_records.reserve(batch.size());
    for (std::size_t i = 0; i < batch.size(); ++i) {
      pike::tools::ToolOutcome outcome =
          i < executed.size()
              ? std::move(executed[i])
              : pike::tools::ToolOutcome{
                    .tool_call_id = batch[i].id,
                    .name = batch[i].name,
                    .success = false,
                    .error = pike::MakeError(pike::ErrorCode::kInternal,
                                             "missing tool outcome"),
                };
      const std::string normalized = prun_detail::NormalizeOutcome(outcome);
      ToolExecutionRecord rec{
          .tool_call_id = outcome.tool_call_id,
          .tool_name = outcome.name,
          .arguments_json = batch[i].arguments,
          .success = outcome.success,
          .content = normalized,
          .content_blocks = outcome.content_blocks,
          .details_json = outcome.structured_json.value_or(""),
          .spilled_output_path = outcome.spilled_output_path.value_or(""),
          .raw_byte_size = outcome.raw_byte_size > 0 ? outcome.raw_byte_size
                                                     : normalized.size(),
          .timestamp_ms = detail::NowMs(),
      };
      if (!outcome.success) {
        rec.error_code = std::string{pike::ErrorCodeName(outcome.error.code)};
        rec.error_message = outcome.error.message;
      }
      batch_records.push_back(std::move(rec));
      if (outcome.success && !outcome.codemode_store_writes.empty()) {
        batch_records.push_back(CodemodeStoreRecord{
            .writes = std::move(outcome.codemode_store_writes),
        });
      }
    }
    if (const auto st = FlushPendingAndAppend(*host, batch_records); !st) {
      Finish(*host, std::unexpected(st.error()));
      co_return false;
    }

    auto added_tools = host->TakePendingToolsAdded();
    auto removed_tools = prun_detail::ComputeRemovedTools(
        prun_detail::CollectActiveLineageTools(host->history.ActiveLineage()),
        host->pipeline.ToolSchemas());
    if (!added_tools.empty() || !removed_tools.empty()) {
      if (const auto st =
              Commit(*host,
                     RuntimeContextDeltaRecord{
                         .kind = "tool_search",
                         .added_tools = std::move(added_tools),
                         .timestamp_ms = detail::NowMs(),
                         .removed_tools = std::move(removed_tools)});
          !st) {
        Finish(*host, std::unexpected(st.error()));
        co_return false;
      }
    }
    co_return true;
  }

  pike::Task<void> RunCoroutine() {
    auto self = shared_from_this();
    (void)self;
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return;
    }
    StagePrefixRecords(*host);
    prompt_pending = prompt_record.has_value();

    if (!host->history.ActiveLineage().empty()) {
      const auto compact_st = co_await MaybeProactiveCompact();
      host = host_handle.Get();
      if (!host || finished) {
        co_return;
      }
      if (!compact_st) {
        Finish(*host, std::unexpected(compact_st.error()));
        co_return;
      }
      StagePrefixRecords(*host);
    }

    std::size_t turn = 1;
    bool steering_boundary = false;
    while (!finished) {
      host = host_handle.Get();
      if (!host) {
        co_return;
      }
      if (host->IsInterruptRequested() || run_cancel.IsCancelled()) {
        Finish(*host, pike::Fail(pike::ErrorCode::kCancelled,
                                 "prompt run interrupted"));
        co_return;
      }
      if (steering_boundary) {
        steering_boundary = false;
        pike::Status steer_st = pike::Ok();
        if (TryDrainQueued(*host, PromptDelivery::kSteer, steer_st) &&
            !steer_st) {
          Finish(*host, std::unexpected(steer_st.error()));
          co_return;
        }
      }
      if (turn > 1) {
        const auto compact_st = co_await MaybeProactiveCompact();
        host = host_handle.Get();
        if (!host || finished) {
          co_return;
        }
        if (!compact_st) {
          Finish(*host, std::unexpected(compact_st.error()));
          co_return;
        }
      }
      if (!(co_await StreamTurnWithRecovery())) {
        co_return;
      }
      host = host_handle.Get();
      if (!host || finished) {
        co_return;
      }

      retries_used = 0;
      const auto committed =
          Commit(*host, prun_detail::BuildAssistantTurnRecord(
                            host->config, streamed, current_request.thinking,
                            FormatStopReason(streamed.finish_reason,
                                             RunOutcome::kCompleted)));
      if (!committed) {
        Finish(*host, std::unexpected(committed.error()));
        co_return;
      }

      if (streamed.tool_calls.empty()) {
        pike::Status qst = pike::Ok();
        if (TryDrainQueued(*host, PromptDelivery::kSteer, qst) ||
            TryDrainQueued(*host, PromptDelivery::kFollowUp, qst)) {
          if (!qst) {
            Finish(*host, std::unexpected(qst.error()));
            co_return;
          }
          ++turn;
          continue;
        }
        if (const auto st = FlushPendingAndAppend(*host, {}); !st) {
          Finish(*host, std::unexpected(st.error()));
          co_return;
        }
        const auto fr = streamed.finish_reason;
        streamed.Reset();
        Finish(*host, fr);
        co_return;
      }

      if (!(co_await ExecuteAndCommitToolBatch())) {
        co_return;
      }
      steering_boundary = true;
      ++turn;
    }
  }

  void Start() {
    Host* host = host_handle.Get();
    if (!host) {
      return;
    }
    const auto self = shared_from_this();
    pike::AsyncOp op = pike::StartTask(host->loop, RunCoroutine());
    if (!self->finished) {
      self->task_op = std::move(op);
    }
  }

  void Cancel() {
    if (!finished) {
      retry_cancel.Cancel();
      run_cancel.Cancel();
    }
  }

  void AbortRetryOnly() {
    if (!finished && waiting_retry) {
      retry_aborted = true;
      retry_cancel.Cancel();
    }
  }

  void Shutdown() {
    finished = true;
    waiting_retry = false;
    retry_cancel.Cancel();
    run_cancel.Cancel();
    task_op.Cancel();
  }

  void Finish(Host& host, pike::Result<pike::ai::FinishReason> result) {
    if (finished) {
      return;
    }
    finished = true;
    waiting_retry = false;

    RunFinished finish_patch{};
    std::optional<pike::Error> terminal_error;
    if (result) {
      finish_patch.outcome = RunOutcome::kCompleted;
      finish_patch.finish_reason = *result;
    } else {
      const pike::Error& err = result.error();
      finish_patch.outcome =
          ClassifyRunOutcome(err, host.IsInterruptRequested());
      finish_patch.error_code = std::string{ErrorCodeName(err.code)};
      finish_patch.error_message = err.message;
      terminal_error = err;
    }
    host.OnPromptRunFinished(this, std::move(terminal_error));

    if (!result) {
      const bool has_partial = !streamed.text.empty() ||
                               !streamed.reasoning.empty() ||
                               !streamed.tool_calls.empty();
      const bool should_commit_terminal =
          committed_records > 0 || has_partial ||
          (inference_started && !host.history.entries().empty());
      if (should_commit_terminal) {
        const auto eff_thinking = !current_request.messages.empty()
                                      ? current_request.thinking
                                      : host.config.thinking;
        (void)Commit(host, prun_detail::BuildAssistantTurnRecord(
                               host.config, streamed, eff_thinking,
                               FormatStopReason(finish_patch.finish_reason,
                                                finish_patch.outcome),
                               finish_patch.error_message));
      }
    }
    finish_patch.turn_id = turn_id;
    finish_patch.prompt_dropped =
        prompt_record.has_value() &&
        std::holds_alternative<UserPromptRecord>(*prompt_record) &&
        !prompt_committed;
    host.Publish(finish_patch);
  }
};

std::optional<pike::ai::CacheRetention>
SessionCoordinator::Impl::ActiveRunCacheRetention() const noexcept {
  if (active_run) {
    return active_run->current_request.cache.retention;
  }
  return std::nullopt;
}

void SessionCoordinator::Impl::StartPromptRun(
    std::string turn_id, std::string_view user_prompt,
    std::vector<pike::ai::ImageBlock> images) {
  auto run = std::make_shared<PromptRun>(
      *this, std::move(turn_id), std::string{user_prompt}, std::move(images));
  active_run = run;
  run->Start();
}

void SessionCoordinator::Impl::StartSyntheticPromptRun(
    std::string turn_id, RuntimeContextDeltaRecord record) {
  auto run =
      std::make_shared<PromptRun>(*this, std::move(turn_id), std::move(record));
  active_run = run;
  run->Start();
}

void SessionCoordinator::Impl::StartResumeRun(std::string turn_id) {
  auto run = std::make_shared<PromptRun>(*this, std::move(turn_id));
  active_run = run;
  run->Start();
}

void SessionCoordinator::Impl::CancelActiveRun() {
  if (auto run = active_run) {
    run->Cancel();
  }
}

void SessionCoordinator::Impl::ShutdownActiveRun() {
  if (auto run = std::move(active_run)) {
    run->Shutdown();
  }
}

void SessionCoordinator::Impl::AbortActiveRetry() {
  if (auto run = active_run) {
    run->AbortRetryOnly();
  }
}

}  // namespace pike::session
