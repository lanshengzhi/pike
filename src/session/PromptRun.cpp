#include "SessionInternal.hpp"
#include "HookStopGate.hpp"
#include "PromptSubmitHooks.hpp"

#include "pike/ai/Thinking.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/session/ObservationMasking.hpp"
#include "pike/support/Json.hpp"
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

constexpr std::string_view kUpdatedSectionPrefix =
    "Updated system prompt section \"";
constexpr std::string_view kRemovedSectionPrefix =
    "Removed system prompt section \"";

enum class RecoveryAction : std::uint8_t { kFail = 0, kRetry, kCompact };

struct RecoveryDecision {
  RecoveryAction action{RecoveryAction::kFail};
  std::chrono::milliseconds delay{};
  std::uint32_t attempt{0};
  std::uint32_t retry_budget{0};
};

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
  std::size_t cursor = 0U;
  while (cursor < content.size()) {
    while (cursor < content.size() &&
           (content[cursor] == '\n' || content[cursor] == '\r')) {
      ++cursor;
    }
    if (cursor >= content.size()) break;

    const std::string_view rest = content.substr(cursor);
    if (rest.starts_with(kUpdatedSectionPrefix)) {
      const std::size_t name_start = cursor + kUpdatedSectionPrefix.size();
      const std::size_t name_end = content.find("\":\n\n", name_start);
      if (name_end == std::string_view::npos) break;
      const std::string_view name =
          content.substr(name_start, name_end - name_start);
      const std::size_t body_start = name_end + 4U;
      const std::string open_marker = "<" + std::string{name} + ">\n";
      const std::string close_marker = "\n</" + std::string{name} + ">";
      if (!content.substr(body_start).starts_with(open_marker)) break;
      std::size_t search_from = body_start + open_marker.size();
      std::size_t close_pos = std::string_view::npos;
      while (search_from <= content.size()) {
        const std::size_t cand = content.find(close_marker, search_from);
        if (cand == std::string_view::npos) break;
        const std::size_t after = cand + close_marker.size();
        if (after == content.size() || content[after] == '\n') {
          close_pos = cand;
          break;
        }
        search_from = cand + 1U;
      }
      if (close_pos == std::string_view::npos) break;
      const std::size_t block_end = close_pos + close_marker.size();
      std::string text =
          name == "preamble"
              ? std::string{content.substr(
                    body_start + open_marker.size(),
                    close_pos - (body_start + open_marker.size()))}
              : std::string{content.substr(body_start, block_end - body_start)};
      const auto it =
          std::find_if(sections.begin(), sections.end(),
                       [&](const auto& s) { return s.name == name; });
      if (it != sections.end()) {
        it->text = std::move(text);
      } else {
        sections.push_back(
            {.name = std::string{name}, .text = std::move(text)});
      }
      cursor = block_end;
      continue;
    }

    if (rest.starts_with(kRemovedSectionPrefix)) {
      const std::size_t name_start = cursor + kRemovedSectionPrefix.size();
      const std::size_t name_end = content.find("\".", name_start);
      if (name_end == std::string_view::npos) break;
      const std::string_view name =
          content.substr(name_start, name_end - name_start);
      if (!name.empty()) {
        std::erase_if(sections, [&](const auto& s) { return s.name == name; });
      }
      cursor = name_end + 2U;
      continue;
    }

    const std::size_t nl = content.find('\n', cursor);
    cursor = nl == std::string_view::npos ? content.size() : nl + 1U;
  }
}

std::string FormatSystemPromptSectionDeltas(
    const std::vector<pike::config::SystemPromptSectionDelta>& deltas) {
  std::string out;
  for (const auto& d : deltas) {
    if (d.name.empty()) continue;
    if (!out.empty()) out += "\n\n";
    if (!d.value) {
      out += std::string{kRemovedSectionPrefix} + d.name + "\".";
      continue;
    }
    const std::string open_prefix = "<" + d.name + ">\n";
    const std::string wrapped =
        d.value->starts_with(open_prefix)
            ? *d.value
            : (open_prefix + *d.value + "\n</" + d.name + ">");
    out += std::string{kUpdatedSectionPrefix} + d.name + "\":\n\n" + wrapped;
  }
  return out;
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
                                             .input_json = item.arguments,
                                             .item_id = item.item_id};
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

AssistantTurnRecord BuildAssistantTurnRecord(const EffectiveSettings& settings,
                                             const StreamedTurn& turn,
                                             pike::ai::ThinkingLevel thinking,
                                             std::string_view stop_reason,
                                             std::string error_message = {}) {
  AssistantTurnRecord rec{
      .text = turn.text,
      .text_signature = turn.text_signature,
      .reasoning = turn.reasoning,
      .reasoning_signature = turn.signature,
      .provider = settings.provider,
      .model = settings.model,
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
        .item_id = c.item_id,
    });
  }
  return rec;
}

bool IsSilentOverflow(const StreamedTurn& turn,
                      std::size_t context_window) noexcept {
  if (context_window == 0 || !turn.usage.has_value()) {
    return false;
  }
  const std::int64_t prompt_tokens =
      std::max<std::int64_t>(0, turn.usage->input) +
      std::max<std::int64_t>(0, turn.usage->cache_read) +
      std::max<std::int64_t>(0, turn.usage->cache_write);
  return static_cast<std::size_t>(prompt_tokens) > context_window;
}

bool IsRecoverableLengthStop(const StreamedTurn& turn,
                             std::size_t context_window,
                             std::size_t max_output_tokens) noexcept {
  if (turn.finish_reason != pike::ai::FinishReason::kLength ||
      !turn.usage.has_value()) {
    return false;
  }
  if (max_output_tokens > 0 && turn.usage->output >= 0 &&
      static_cast<std::size_t>(turn.usage->output) < max_output_tokens) {
    return true;
  }
  if (context_window > 0 && turn.usage->output == 0) {
    const std::int64_t prompt_tokens =
        std::max<std::int64_t>(0, turn.usage->input) +
        std::max<std::int64_t>(0, turn.usage->cache_read) +
        std::max<std::int64_t>(0, turn.usage->cache_write);
    const std::size_t threshold = (context_window * 99U) / 100U;
    if (static_cast<std::size_t>(prompt_tokens) >= threshold &&
        prompt_tokens > 0) {
      return true;
    }
  }
  return false;
}

}  // namespace prun_detail

struct SessionCoordinator::Impl::PromptRun
    : std::enable_shared_from_this<PromptRun> {
  using Host = SessionCoordinator::Impl;

  PromptRun(Host& host_ref, std::string turn_id_in,
            UserPromptRecord prompt_record_in,
            std::string prompt_delivery_in = "normal")
      : host_handle(host_ref.lifetime.Weak()),
        turn_id(std::move(turn_id_in)),
        prompt_record(std::move(prompt_record_in)),
        prompt_delivery(std::move(prompt_delivery_in)) {}

  PromptRun(Host& host_ref, std::string turn_id_in)
      : host_handle(host_ref.lifetime.Weak()), turn_id(std::move(turn_id_in)) {}

  pike::WeakHandle<Host> host_handle;
  std::string turn_id{};
  std::optional<ConversationRecord> prompt_record{};
  std::string prompt_delivery{"normal"};
  std::optional<SessionGenesisRecord> pending_genesis{};
  std::vector<pike::config::SystemPromptSection> pending_genesis_sections{};
  std::optional<RuntimeContextDeltaRecord> pending_delta{};
  std::optional<RuntimeContextDeltaRecord> pending_tools{};
  // Branch switching is disallowed during a run. Fold changes as they commit
  // so a multi-step turn does not rescan the lineage after every tool batch.
  detail::BranchTools committed_tools{};
  std::vector<pike::config::SystemPromptSection> pending_delta_sections{};
  bool prompt_pending{false};
  bool prompt_committed{false};
  bool inference_started{false};
  std::size_t committed_records{0};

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

  // Lifecycle hook stop gate state
  bool stop_hook_active{false};
  std::uint64_t stop_continuations_used{0};

  // Read at every decision rather than captured at the start of the run, so a
  // setting changed mid-run applies to the next one.
  static RecoveryConfig Recovery(const Host& host) {
    return detail::NormalizeRecoveryConfig(host.settings.Effective().recovery);
  }
  static ContextCompaction Compaction(const Host& host) {
    return ContextCompaction{host.settings.Effective().compaction};
  }

  pike::Status CommitSingle(Host& host, const ConversationRecord& record) {
    PIKE_TRY(host.CommitRecord(record, turn_id));
    ++committed_records;
    return pike::Ok();
  }

  pike::Status FlushPendingAndAppend(
      Host& host, std::span<const ConversationRecord> extra_records) {
    std::vector<ConversationRecord> batch;
    batch.reserve(4 + extra_records.size());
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
    if (pending_tools) batch.push_back(*pending_tools);
    const bool records_thinking = host.settings.ThinkingUnrecorded();
    if (records_thinking) {
      batch.push_back(host.settings.ThinkingRecord());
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
    for (const auto& record : batch) committed_tools.Fold(record);
    pending_tools.reset();
    if (includes_prompt) {
      prompt_pending = false;
      prompt_committed = true;
    }
    if (!host_handle.Alive()) {
      return pike::Ok();
    }
    if (records_thinking) {
      host.settings.MarkThinkingRecorded();
    }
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
                 d &&
                 (d->kind == "resources_reload" ||
                  d->kind == "mcp_topology_changed") &&
                 !d->content.empty()) {
        if (const auto* cached = host.FindPromptSections(entry->id)) {
          sections = *cached;
        } else if (d->kind == "resources_reload") {
          prun_detail::ApplyPromptDeltaContentToSections(sections, d->content);
        }
      }
    }
    return sections;
  }

  void StagePrefixRecords(Host& host) {
    committed_tools = {};
    pending_genesis.reset();
    pending_genesis_sections.clear();
    pending_tools.reset();
    pending_delta.reset();
    pending_delta_sections.clear();

    const auto lineage = host.history.ActiveLineage();
    const SessionGenesisRecord* genesis = nullptr;
    std::string latest_system;
    for (const HistoryEntry* entry : lineage) {
      if (!entry) {
        continue;
      }
      committed_tools.Fold(*entry->record);
      if (const auto* g =
              std::get_if<SessionGenesisRecord>(entry->record.get());
          g && !genesis) {
        genesis = g;

        latest_system = g->frozen_system_prompt;
      } else if (const auto* d = std::get_if<RuntimeContextDeltaRecord>(
                     entry->record.get());
                 d) {
        if (d->kind == "resources_reload" && !d->content.empty())
          latest_system = d->content;
      }
    }

    const std::string effective_system =
        !host.config.system_prompt.empty()
            ? host.config.system_prompt
            : pike::config::RenderSystemPromptSections(
                  host.config.system_prompt_sections);
    if (!genesis) {
      pending_genesis_sections = host.config.system_prompt_sections;
      pending_genesis = SessionGenesisRecord{
          .frozen_system_prompt = effective_system,
          .frozen_tools = host.pipeline.ToolSchemas(),
          .timestamp_ms = detail::NowMs(),
          .promoted_tools = host.pipeline.PromotedToolNames(),
      };
      const auto active = host.pipeline.ActiveToolNames();
      if (active.size() != pending_genesis->frozen_tools.size())
        pending_genesis->active_tools = active;
      return;
    }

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

    if (!delta_content.empty()) {
      pending_delta = RuntimeContextDeltaRecord{
          .kind = "resources_reload",
          .content = std::move(delta_content),
          .timestamp_ms = detail::NowMs(),
      };
    }
  }

  std::vector<ConversationRecord> CollectStagedRecords() const {
    std::vector<ConversationRecord> extra;
    extra.reserve(4);
    if (pending_genesis) {
      extra.push_back(*pending_genesis);
    }
    if (pending_delta) {
      extra.push_back(*pending_delta);
    }
    if (pending_tools) extra.push_back(*pending_tools);
    if (prompt_pending && prompt_record) {
      extra.push_back(*prompt_record);
    }
    return extra;
  }

  pike::ai::InferenceRequest BuildTurnRequest(
      Host& host, std::span<const ConversationRecord> extra,
      std::vector<std::string>* media_notices = nullptr) const {
    const ContextCompiler compiler;
    const ContextCompiler::Options opts{
        .fallback_tools = host.pipeline.ToolSchemas(),
        .session_id = std::string{host.history.session_id()},
        .system_suffix = host.EffectiveWorkspaceSystemSuffix(),
        .cache_retention = host.settings.Effective().cache_retention,
        .cache_scope = host.settings.Effective().prompt_cache_scope,
        .cache_scope_override = host.settings.Effective().prompt_cache_scope,
        .read_media_blob =
            [&host](std::string_view sha256) {
              return host.ReadMediaBlob(sha256);
            },
        .read_media_blob_base64 =
            [&host](std::string_view sha256) {
              return host.ReadMediaBlobBase64(sha256);
            },
        .active_model =
            host.models.Catalog().ResolveModel(host.settings.Effective().model),
        .active_protocol = host.ActiveProviderProtocol(),
        .media_notices = media_notices,
    };
    pike::ai::InferenceRequest req;
    if (!extra.empty()) {
      auto staged = host.history.ActiveRecords();
      staged.insert(staged.end(), extra.begin(), extra.end());
      req = compiler.Compile(host.config.system_prompt, staged,
                             host.settings.Effective().model, opts);
    } else {
      req = compiler.Compile(host.config.system_prompt, host.history,
                             host.settings.Effective().model, opts);
    }
    req.thinking = host.settings.Effective().thinking;
    const ContextCompaction compaction = Compaction(host);
    const std::size_t est_tokens =
        std::max(compaction.EstimateContextTokens(host.history, extra, req),
                 compaction.EstimateRequestTokens(req));
    const auto mask_res = MaskStaleToolOutputs(
        req, compaction.config().observation_masking,
        compaction.config().context_window_tokens, est_tokens,
        host.observation_masking_latched ? std::optional<bool>{true}
                                         : std::nullopt);
    if (mask_res.active) {
      host.observation_masking_latched = true;
    }
    return req;
  }

  pike::ai::InferenceRequest BuildTurnRequest(
      Host& host, std::vector<std::string>* media_notices = nullptr) const {
    return BuildTurnRequest(host, CollectStagedRecords(), media_notices);
  }

  prun_detail::RecoveryDecision DecideRecovery(
      const Host& host, const pike::Error& error) const noexcept {
    prun_detail::RecoveryDecision d;
    const RecoveryConfig recovery_config = Recovery(host);
    if (error.partial_output_emitted) {
      return d;
    }
    if (error.code == pike::ErrorCode::kContextLengthExceeded) {
      if (host.settings.Effective().compaction.enabled &&
          compactions_used < recovery_config.max_compactions) {
        d.action = prun_detail::RecoveryAction::kCompact;
      }
      return d;
    }
    if (host.settings.Effective().auto_retry &&
        detail::IsTransientError(error.code) &&
        retries_used < recovery_config.max_retries) {
      d.action = prun_detail::RecoveryAction::kRetry;
      d.attempt = retries_used + 1;
      d.retry_budget = recovery_config.max_retries;
      d.delay = detail::ComputeRetryDelay(recovery_config, error, d.attempt);
    }
    return d;
  }

  pike::Task<pike::Result<bool>> ExecuteCompaction(
      bool force, std::string reason,
      std::optional<bool> will_retry_override = std::nullopt) {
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
    const bool will_retry = will_retry_override.value_or(reason == "overflow");
    CompactionRunSpec spec{
        .reason = std::move(reason),
        .provider = host->settings.Effective().provider,
        .model = host->settings.Effective().model,
        .system_prompt = host->config.system_prompt,
        .fallback_tools = host->pipeline.ToolSchemas(),
        .force = force,
        .will_retry_on_success = will_retry,
        .loop = &host->loop,
        .retry_policy = host->LiveRetryPolicy(),
    };
    host->PopulateCompactionHooks(spec, turn_id);
    co_return co_await RunCompactionCommit(
        host->settings.Effective().compaction, host->history,
        host->models.Inference(), std::move(spec),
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
    if (!host || finished) {
      co_return pike::Ok();
    }
    const ContextCompaction compaction = Compaction(*host);
    if (!compaction.ProactiveEnabled() ||
        proactive_compactions_used >=
            compaction.config().max_proactive_compactions) {
      co_return pike::Ok();
    }
    const auto staged = CollectStagedRecords();
    if (!compaction.ShouldCompact(host->history, staged,
                                  BuildTurnRequest(*host, staged))) {
      co_return pike::Ok();
    }
    host->Publish(
        CompactionStarted{.reason = "threshold",
                          .compaction_attempt = proactive_compactions_used + 1,
                          .trigger = "proactive"});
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
                   std::min(Recovery(*host).countdown_tick, rem_dur));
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

  static void RequeuePromptsFront(Host& host,
                                  const std::vector<QueuedPrompt>& items,
                                  std::size_t from_index) {
    if (from_index >= items.size()) {
      return;
    }
    std::vector<QueuedPrompt> merged;
    const auto& current = host.broker.State().queued_prompts;
    merged.reserve(items.size() - from_index + current.size());
    for (std::size_t i = from_index; i < items.size(); ++i) {
      merged.push_back(items[i]);
    }
    for (const auto& q : current) {
      merged.push_back(q);
    }
    host.PublishQueue(std::move(merged));
  }

  pike::Task<prompt_hook_detail::UserPromptHookFold> RunUserPromptHooks(
      prompt_hook_detail::UserPromptHookInput fields) {
    prompt_hook_detail::UserPromptHookFold result{};
    Host* host = host_handle.Get();
    if (!host || finished ||
        !prompt_hook_detail::HasMatchingUserPromptHooks(
            host->hook_runner.get(), host->active_hooks.get())) {
      co_return result;
    }

    pike::tools::HookRunRequest req{};
    req.event_kind = pike::tools::HookEventKind::kUserPromptSubmit;
    req.hooks = host->active_hooks->user_prompt_submit;
    req.matcher_subject = "";
    req.context.session_id = std::string{host->history.session_id()};
    req.context.turn_id = turn_id;
    req.context.cwd = std::string{host->history.cwd()};
    if (req.context.cwd.empty())
      req.context.cwd = host->pipeline.WorkspaceRoot();
    const std::string loc{host->history.session_locator()};
    if (!loc.empty()) req.context.session_locator = loc;
    req.context.model = host->settings.Effective().model;
    req.context.execution_policy = host->broker.State().execution_policy.preset;
    req.default_sandbox = host->active_hooks->sandbox;
    req.sandbox_writable_roots =
        prompt_hook_detail::BuildHookSandboxWritableRoots(
            req.context.cwd, host->broker.State().execution_policy.extra_roots);
    req.cancel_token = run_cancel.Token();
    req.write_event_fields = [fields](pike::json::Writer& w) {
      prompt_hook_detail::WriteUserPromptHookFields(w, fields);
    };
    req.stop_when = [](const pike::tools::HookRunOutcome& o) {
      return o.decision == pike::tools::HookDecision::kDeny;
    };

    const std::string cwd_copy = req.context.cwd;
    const std::string sid_copy = req.context.session_id;
    auto runner = host->hook_runner;
    const pike::tools::HookRunSummary summary =
        co_await runner->RunSync(std::move(req));

    host = host_handle.Get();
    if (!host || finished) {
      result.cancelled = true;
      co_return result;
    }
    if (summary.cancelled || run_cancel.IsCancelled() ||
        host->IsInterruptRequested()) {
      result.cancelled = true;
      co_return result;
    }
    co_return prompt_hook_detail::FoldUserPromptSubmitOutcomes(
        summary.outcomes, cwd_copy, sid_copy);
  }

  pike::Task<prompt_hook_detail::UserPromptHookFold>
  RunInitialPromptSubmitHook() {
    prompt_hook_detail::UserPromptHookFold empty{};
    const Host* host = host_handle.Get();
    if (!host || finished || !prompt_record.has_value() ||
        !std::holds_alternative<UserPromptRecord>(*prompt_record)) {
      co_return empty;
    }
    const auto& urec = std::get<UserPromptRecord>(*prompt_record);
    prompt_hook_detail::UserPromptHookInput fields{};
    fields.prompt = urec.text;
    fields.delivery = prompt_delivery;
    fields.template_name = urec.template_name;
    fields.invoked_skills = urec.invoked_skills;
    co_return co_await RunUserPromptHooks(std::move(fields));
  }

  pike::Task<bool> TryDrainQueued(PromptDelivery delivery, bool& out_drained) {
    out_drained = false;
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    const auto queued = host->TakeQueuedPrompts(delivery);
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (queued.empty()) {
      co_return true;
    }

    std::vector<ConversationRecord> extra;
    extra.reserve(queued.size() * 2U);
    std::size_t committed_items = 0;
    const std::string delivery_name =
        delivery == PromptDelivery::kSteer ? "steer" : "follow_up";

    for (std::size_t i = 0; i < queued.size(); ++i) {
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (run_cancel.IsCancelled() || host->IsInterruptRequested()) {
        RequeuePromptsFront(*host, queued, 0);
        host = host_handle.Get();
        if (!host || finished) {
          co_return false;
        }
        Finish(*host, pike::Fail(pike::ErrorCode::kCancelled,
                                 "prompt run interrupted"));
        co_return false;
      }

      const auto& item = queued[i];
      const std::string raw = item.raw_text.empty() ? item.text : item.raw_text;
      prompt_hook_detail::UserPromptHookInput fields{};
      fields.prompt = raw;
      fields.delivery = delivery_name;
      fields.template_name = item.template_name;
      fields.invoked_skills = item.invoked_skills;

      auto fold = co_await RunUserPromptHooks(std::move(fields));
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (fold.cancelled || run_cancel.IsCancelled() ||
          host->IsInterruptRequested()) {
        RequeuePromptsFront(*host, queued, 0);
        host = host_handle.Get();
        if (!host || finished) {
          co_return false;
        }
        Finish(*host, pike::Fail(pike::ErrorCode::kCancelled,
                                 "prompt run interrupted"));
        co_return false;
      }
      if (fold.denied) {
        // Drop the denied item permanently, restore unprocessed later items,
        // commit already-allowed earlier items, and fail with the hook reason.
        RequeuePromptsFront(*host, queued, i + 1U);
        host = host_handle.Get();
        if (!host || finished) {
          co_return false;
        }
        if (!extra.empty()) {
          if (const auto st = FlushPendingAndAppend(*host, extra); !st) {
            Finish(*host, std::unexpected(st.error()));
            co_return false;
          }
          host = host_handle.Get();
          if (!host || finished) {
            co_return false;
          }
        }
        Finish(*host, pike::Fail(pike::ErrorCode::kPermissionDenied,
                                 std::move(fold.reason)));
        co_return false;
      }

      extra.emplace_back(UserPromptRecord{
          .text = raw,
          .expanded_text = (item.text != raw) ? item.text : std::string{},
          .invoked_skills = item.invoked_skills,
          .template_name = item.template_name,
          .attachments = item.attachments,
          .timestamp_ms = detail::NowMs()});
      if (!fold.context_block.empty()) {
        extra.emplace_back(
            RuntimeContextDeltaRecord{.kind = "hook_context",
                                      .content = std::move(fold.context_block),
                                      .timestamp_ms = detail::NowMs()});
      }
      ++committed_items;
    }

    if (const auto st = FlushPendingAndAppend(*host, extra); !st) {
      Finish(*host, std::unexpected(st.error()));
      co_return false;
    }
    out_drained = committed_items > 0;
    co_return true;
  }

  void HandleStreamEvent(Host& live, const pike::ai::StreamEvent& event) {
    if (const auto* t = std::get_if<pike::ai::TextDelta>(&event)) {
      live.Publish(AssistantTextDelta{.text = t->text});
    } else if (const auto* r = std::get_if<pike::ai::ReasoningDelta>(&event)) {
      live.Publish(AssistantReasoningDelta{.text = r->text});
    } else if (const auto* tc = std::get_if<pike::ai::ToolCallDelta>(&event)) {
      live.Publish(AssistantToolCallDelta{
          .index = tc->index,
          .id = tc->id,
          .name = tc->name,
          .arguments_delta = tc->arguments_fragment,
      });
    }
    streamed.ApplyEvent(event);
  }

  pike::Task<bool> StreamTurnWithRecovery() {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    auto self = shared_from_this();
    retries_used = 0;
    std::vector<std::string> media_notices;
    current_request = BuildTurnRequest(*host, &media_notices);
    if (!media_notices.empty()) {
      std::vector<pike::config::ResourceDiagnostic> diags;
      diags.reserve(media_notices.size());
      for (std::string& notice : media_notices) {
        diags.push_back(pike::config::ResourceDiagnostic{
            .severity = pike::config::DiagnosticSeverity::kWarning,
            .scope = "media",
            .message = std::move(notice),
        });
      }
      host->PublishMediaDiagnostics(diags);
    }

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
            self->HandleStreamEvent(*live, event);
          },
          run_cancel.Token());
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (stream_st) {
        const CompactionConfig ccfg = host->settings.Effective().compaction;
        if (streamed.tool_calls.empty() &&
            host->settings.Effective().compaction.enabled &&
            compactions_used < Recovery(*host).max_compactions &&
            prun_detail::IsRecoverableLengthStop(
                streamed, ccfg.context_window_tokens, ccfg.max_output_tokens)) {
          ++compactions_used;
          host->Publish(
              CompactionStarted{.reason = "overflow",
                                .error_code = "length",
                                .compaction_attempt = compactions_used,
                                .trigger = "reactive"});
          auto compacted = co_await ExecuteCompaction(
              true, "overflow", /*will_retry_override=*/true);
          host = host_handle.Get();
          if (!host || finished) {
            co_return false;
          }
          if (!compacted) {
            Finish(*host, std::unexpected(std::move(compacted.error())));
            co_return false;
          }
          if (*compacted) {
            retries_used = 0;
            current_request = BuildTurnRequest(*host);
            continue;
          }
        }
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
            .compaction_attempt = compactions_used,
            .trigger = "reactive"});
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
    auto context = host->BeginToolBatch();
    auto& declared = context.declared_tools.emplace();
    for (const auto& tool : current_request.tools)
      declared.push_back(tool.name);
    auto executed = co_await host->pipeline.ExecuteBatch(
        batch, std::move(context), run_cancel.Token());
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
          .arguments_json =
              outcome.resolved_arguments_json.value_or(batch[i].arguments),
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
    if (auto change = committed_tools.Diff(host->pipeline))
      batch_records.push_back(std::move(*change));
    if (const auto st = FlushPendingAndAppend(*host, batch_records); !st) {
      Finish(*host, std::unexpected(st.error()));
      co_return false;
    }
    co_return true;
  }

  bool FailTruncatedToolCalls(Host& host) {
    std::vector<ConversationRecord> batch_records;
    batch_records.reserve(streamed.tool_calls.size());
    const std::string code_name{
        pike::ErrorCodeName(pike::ErrorCode::kToolExecutionFailed)};
    for (const auto& c : streamed.tool_calls) {
      const std::string err_msg =
          "Tool call \"" + c.name +
          "\" was not executed: the assistant response hit the output token "
          "limit (length), so its arguments may be truncated. Re-issue the "
          "tool call concisely with complete arguments.";
      std::string content = "Error[" + code_name + "]: " + err_msg;
      const std::size_t raw_size = content.size();
      batch_records.push_back(ToolExecutionRecord{
          .tool_call_id = c.id,
          .tool_name = c.name,
          .arguments_json = c.arguments,
          .success = false,
          .content = std::move(content),
          .error_code = code_name,
          .error_message = err_msg,
          .raw_byte_size = raw_size,
          .timestamp_ms = detail::NowMs(),
      });
    }
    streamed.Reset();
    if (const auto st = FlushPendingAndAppend(host, batch_records); !st) {
      Finish(host, std::unexpected(st.error()));
      return false;
    }
    return true;
  }

  pike::Task<bool> MaybeSilentOverflowCompact(bool silent_overflow) {
    Host* host = host_handle.Get();
    if (!host || finished || !silent_overflow ||
        !host->settings.Effective().compaction.enabled ||
        compactions_used >= Recovery(*host).max_compactions) {
      co_return true;
    }
    ++compactions_used;
    host->Publish(CompactionStarted{.reason = "overflow",
                                    .error_code = "context_length_exceeded",
                                    .compaction_attempt = compactions_used,
                                    .trigger = "reactive"});
    auto compacted = co_await ExecuteCompaction(true, "overflow",
                                                /*will_retry_override=*/false);
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (!compacted) {
      Finish(*host, std::unexpected(std::move(compacted.error())));
      co_return false;
    }
    co_return true;
  }

  pike::Task<bool> AwaitInitialDeclarations() {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (!host->IsMcpEnabled()) {
      co_return true;
    }
    (void)co_await pike::AwaitAsyncOp<pike::Status>(
        [host](std::move_only_function<void(pike::Status)> cb) {
          return host->WatchMcpStartup(std::move(cb),
                                       /*declarations_only=*/true);
        },
        []() -> pike::Status {
          return pike::Fail(pike::ErrorCode::kCancelled,
                            "prompt run interrupted");
        },
        run_cancel.Token());
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (host->IsInterruptRequested() || run_cancel.IsCancelled()) {
      Finish(*host,
             pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
      co_return false;
    }
    host->RebuildSystemPromptSections();
    co_return true;
  }

  bool FlushPendingMcpTopologyDeltas(Host& host) {
    auto mcp_deltas = host.TakePendingMcpTopologyDeltas();
    for (auto& [delta, secs] : mcp_deltas) {
      auto committed_id = host.CommitRecord(delta, turn_id);
      if (!committed_id) {
        Finish(host, std::unexpected(committed_id.error()));
        return false;
      }
      ++committed_records;
      if (!committed_id->empty() && !secs.empty()) {
        host.RecordPromptSections(std::move(*committed_id), std::move(secs));
      }
    }
    return true;
  }

  pike::Task<bool> HandleTurnPrelude(bool& steering_boundary) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (host->IsInterruptRequested() || run_cancel.IsCancelled()) {
      Finish(*host,
             pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
      co_return false;
    }
    if (steering_boundary) {
      steering_boundary = false;
      bool drained = false;
      if (!(co_await TryDrainQueued(PromptDelivery::kSteer, drained))) {
        co_return false;
      }
    }
    co_return true;
  }

  pike::Task<bool> HandleNoToolTurnAfterCompact(pike::ai::FinishReason fr) {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    bool steer_drained = false;
    if (!(co_await TryDrainQueued(PromptDelivery::kSteer, steer_drained))) {
      co_return false;
    }
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (steer_drained) {
      co_return true;
    }

    bool follow_drained = false;
    if (!(co_await TryDrainQueued(PromptDelivery::kFollowUp, follow_drained))) {
      co_return false;
    }
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (follow_drained) {
      co_return true;
    }

    if (co_await HandleStopGateBeforeSettle()) {
      co_return true;
    }
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }

    if (const auto st = FlushPendingAndAppend(*host, {}); !st) {
      Finish(*host, std::unexpected(st.error()));
      co_return false;
    }
    Finish(*host, fr);
    co_return false;
  }

  static std::optional<std::string> LastCommittedAssistantText(
      const Host& host) {
    const auto lineage = host.history.ActiveLineage();
    for (std::size_t i = lineage.size(); i > 0; --i) {
      const HistoryEntry* entry = lineage[i - 1];
      if (entry == nullptr || !entry->record) {
        continue;
      }
      if (const auto* asst =
              std::get_if<AssistantTurnRecord>(entry->record.get())) {
        return asst->text;
      }
    }
    return std::nullopt;
  }

  static void PublishStopCapWarning(Host& host, const std::string& message) {
    ReadResources updated = host.broker.State().resources;
    std::erase_if(updated.diagnostics,
                  [](const pike::config::ResourceDiagnostic& d) {
                    return d.scope == "stop_hooks";
                  });
    updated.diagnostics.push_back(pike::config::ResourceDiagnostic{
        .severity = pike::config::DiagnosticSeverity::kWarning,
        .scope = "stop_hooks",
        .message = message,
    });
    host.Publish(ResourcesReloaded{.resources = std::move(updated)});
  }

  pike::Task<stop_hook_detail::StopHookGateResult> RunStopHooks() {
    stop_hook_detail::StopHookGateResult empty{};
    Host* host = host_handle.Get();
    if (!host || finished ||
        !stop_hook_detail::HasMatchingStopHooks(host->hook_runner.get(),
                                                host->active_hooks.get())) {
      co_return empty;
    }

    stop_hook_detail::StopHookGateInput input{};
    input.hook_runner = host->hook_runner;
    input.active_hooks = host->active_hooks;
    input.common.session_id = std::string{host->history.session_id()};
    input.common.turn_id = turn_id;
    input.common.cwd = std::string{host->history.cwd()};
    if (input.common.cwd.empty()) {
      input.common.cwd = host->pipeline.WorkspaceRoot();
    }
    const std::string loc{host->history.session_locator()};
    if (!loc.empty()) input.common.session_locator = loc;
    input.common.model = host->settings.Effective().model;
    input.common.execution_policy =
        host->broker.State().execution_policy.preset;
    input.last_assistant_message = LastCommittedAssistantText(*host);
    input.stop_hook_active = stop_hook_active;
    input.stop_continuations_used = stop_continuations_used;
    input.default_sandbox = host->active_hooks->sandbox;
    input.sandbox_writable_roots =
        prompt_hook_detail::BuildHookSandboxWritableRoots(
            input.common.cwd,
            host->broker.State().execution_policy.extra_roots);
    input.cancel_token = run_cancel.Token();
    co_return co_await stop_hook_detail::RunStopHookGate(std::move(input));
  }

  // Runs `stop` Lifecycle Hooks at clean-settle point (Steering and Follow-Up
  // queues already drained). Returns true when a blocking `stop` committed a
  // trailing context delta and the caller must continue the Prompt Run loop in
  // the same turn_id. When false the caller re-checks `finished` (an abort may
  // already have called `Finish`) and otherwise proceeds to clean `Finish`.
  pike::Task<bool> HandleStopGateBeforeSettle() {
    stop_hook_detail::StopHookGateResult stop_res = co_await RunStopHooks();
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (stop_res.cancelled) {
      Finish(*host,
             pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
      co_return false;
    }
    if (!stop_res.cap_warning.empty()) {
      PublishStopCapWarning(*host, stop_res.cap_warning);
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
    }
    if (stop_res.blocked) {
      RuntimeContextDeltaRecord delta{
          .kind = "hook_context",
          .content = std::move(stop_res.context_text),
          .timestamp_ms = detail::NowMs()};
      if (const auto st = Commit(*host, std::move(delta)); !st) {
        Finish(*host, std::unexpected(st.error()));
        co_return false;
      }
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      ++stop_continuations_used;
      stop_hook_active = true;
      co_return true;
    }
    co_return false;
  }

  // Runs initial `user_prompt_submit` hooks before prefix staging/commit,
  // commits any trailing hook context delta immediately after
  // `UserPromptRecord`, and runs the initial proactive compaction check.
  pike::Task<bool> RunInitialPromptHookStage() {
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    const bool had_prior_lineage = !host->history.ActiveLineage().empty();
    prompt_hook_detail::UserPromptHookFold hook_fold =
        co_await RunInitialPromptSubmitHook();
    host = host_handle.Get();
    if (!host || finished) {
      co_return false;
    }
    if (hook_fold.cancelled || run_cancel.IsCancelled() ||
        host->IsInterruptRequested()) {
      prompt_pending = false;
      Finish(*host,
             pike::Fail(pike::ErrorCode::kCancelled, "prompt run interrupted"));
      co_return false;
    }
    if (hook_fold.denied) {
      prompt_pending = false;
      Finish(*host, pike::Fail(pike::ErrorCode::kPermissionDenied,
                               std::move(hook_fold.reason)));
      co_return false;
    }
    StagePrefixRecords(*host);
    prompt_pending = prompt_record.has_value();
    if (!hook_fold.context_block.empty()) {
      RuntimeContextDeltaRecord delta{
          .kind = "hook_context",
          .content = std::move(hook_fold.context_block),
          .timestamp_ms = detail::NowMs()};
      if (const auto st = Commit(*host, std::move(delta)); !st) {
        Finish(*host, std::unexpected(st.error()));
        co_return false;
      }
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
    }
    if (had_prior_lineage) {
      const auto compact_st = co_await MaybeProactiveCompact();
      host = host_handle.Get();
      if (!host || finished) {
        co_return false;
      }
      if (!compact_st) {
        Finish(*host, std::unexpected(compact_st.error()));
        co_return false;
      }
      StagePrefixRecords(*host);
    }
    co_return true;
  }

  pike::Task<void> RunCoroutine() {
    auto self = shared_from_this();
    (void)self;
    if (!(co_await AwaitInitialDeclarations())) {
      co_return;
    }
    Host* host = host_handle.Get();
    if (!host || finished) {
      co_return;
    }
    if (!(co_await RunInitialPromptHookStage())) {
      co_return;
    }
    host = host_handle.Get();
    if (!host || finished) {
      co_return;
    }

    std::size_t turn = 1;
    bool steering_boundary = false;
    while (!finished) {
      host = host_handle.Get();
      if (!host) {
        co_return;
      }
      if (!(co_await HandleTurnPrelude(steering_boundary))) {
        co_return;
      }
      host = host_handle.Get();
      if (!host || finished) {
        co_return;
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
      if (!pending_genesis) {
        pending_tools = committed_tools.Diff(host->pipeline);
      }
      if (!FlushPendingMcpTopologyDeltas(*host) ||
          !(co_await StreamTurnWithRecovery())) {
        co_return;
      }
      host = host_handle.Get();
      if (!host || finished) {
        co_return;
      }

      retries_used = 0;
      const bool silent_overflow = prun_detail::IsSilentOverflow(
          streamed,
          host->settings.Effective().compaction.context_window_tokens);
      const auto fr = streamed.finish_reason;
      const auto committed =
          Commit(*host, prun_detail::BuildAssistantTurnRecord(
                            host->settings.Effective(), streamed,
                            current_request.thinking,
                            FormatStopReason(fr, RunOutcome::kCompleted)));
      if (!committed) {
        Finish(*host, std::unexpected(committed.error()));
        co_return;
      }

      if (streamed.tool_calls.empty()) {
        streamed.Reset();
        if (!(co_await MaybeSilentOverflowCompact(silent_overflow))) {
          co_return;
        }
        host = host_handle.Get();
        if (!host || finished) {
          co_return;
        }
        if (!(co_await HandleNoToolTurnAfterCompact(fr))) {
          co_return;
        }
        host = host_handle.Get();
        if (!host || finished) {
          co_return;
        }
        ++turn;
        continue;
      }

      if (fr == pike::ai::FinishReason::kLength) {
        if (!FailTruncatedToolCalls(*host)) {
          co_return;
        }
      } else if (!(co_await ExecuteAndCommitToolBatch())) {
        co_return;
      }
      if (!(co_await MaybeSilentOverflowCompact(silent_overflow))) {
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
                                      : host.settings.Effective().thinking;
        (void)Commit(host,
                     prun_detail::BuildAssistantTurnRecord(
                         host.settings.Effective(), streamed, eff_thinking,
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

void SessionCoordinator::Impl::StartPromptRun(std::string turn_id,
                                              UserPromptRecord prompt_record,
                                              std::string delivery) {
  auto run = std::make_shared<PromptRun>(
      *this, std::move(turn_id), std::move(prompt_record), std::move(delivery));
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
