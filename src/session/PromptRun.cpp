#include "SessionCoordinatorImpl.hpp"

#include "CompactionRunner.hpp"
#include "ContextCompaction.hpp"
#include "ContextCompiler.hpp"
#include "ContextWindow.hpp"
#include "ConversationHistory.hpp"
#include "GeneratedId.hpp"
#include "PromptRunHost.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ProviderAdapter.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/ContextFiles.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/WorkspaceSnapshotter.hpp"
#include "pike/tools/ToolPipeline.hpp"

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
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {
namespace {

constexpr std::string_view kRemovedSectionsPrefix =
    "Removed system prompt sections: ";

enum class RecoveryAction : std::uint8_t {
  kFail = 0,
  kRetry,
  kCompact,
};

struct RecoveryDecision {
  RecoveryAction action{RecoveryAction::kFail};
  std::chrono::milliseconds delay{};
  std::uint32_t attempt{0};
  std::uint32_t retry_budget{0};
};

RecoveryConfig NormalizeRecoveryConfig(RecoveryConfig config) noexcept {
  constexpr auto kZero = std::chrono::milliseconds{0};
  constexpr auto kOne = std::chrono::milliseconds{1};
  if (config.base_retry_delay < kZero) {
    config.base_retry_delay = kZero;
  }
  if (config.max_retry_delay < config.base_retry_delay) {
    config.max_retry_delay = config.base_retry_delay;
  }
  if (config.countdown_tick < kOne) {
    config.countdown_tick = kOne;
  }
  return config;
}

bool IsTransientError(pike::ErrorCode code) noexcept {
  switch (code) {
    case pike::ErrorCode::kRateLimited:
    case pike::ErrorCode::kNetworkError:
    case pike::ErrorCode::kTimeout:
    case pike::ErrorCode::kUpstreamServerError:
      return true;
    case pike::ErrorCode::kCancelled:
    default:
      return false;
  }
}

bool IsContextOverflowError(pike::ErrorCode code) noexcept {
  return code == pike::ErrorCode::kContextLengthExceeded;
}

std::chrono::milliseconds ComputeRetryDelay(const RecoveryConfig& config,
                                            const pike::Error& error,
                                            std::uint32_t attempt) noexcept {
  if (error.retry_after_ms > 0) {
    constexpr auto kMaxMs = std::chrono::milliseconds::max().count();
    const auto capped = std::min<std::uint64_t>(
        error.retry_after_ms, static_cast<std::uint64_t>(kMaxMs));
    return std::chrono::milliseconds{static_cast<std::int64_t>(capped)};
  }

  std::chrono::milliseconds delay = config.base_retry_delay;
  if (delay <= std::chrono::milliseconds{0}) {
    return delay;
  }
  for (std::uint32_t i = 1; i < attempt && delay < config.max_retry_delay;
       ++i) {
    delay *= 2;
    if (delay > config.max_retry_delay) {
      delay = config.max_retry_delay;
    }
  }
  return delay;
}

std::string NormalizeOutcome(const pike::tools::ToolOutcome& outcome) {
  if (outcome.success) {
    return outcome.content;
  }
  std::string text = "Error[" +
                     std::string{pike::ErrorCodeName(outcome.error.code)} +
                     "]: " + outcome.error.message;
  if (!outcome.content.empty()) {
    text += '\n';
    text += outcome.content;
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

bool IsValidSectionTagChar(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_' || c == '-';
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
    if (!IsValidSectionTagChar(ch)) {
      return std::nullopt;
    }
  }
  return name;
}

std::vector<pike::config::SystemPromptSection> ParsePromptSectionsFromRendered(
    std::string_view rendered) {
  std::vector<pike::config::SystemPromptSection> sections;
  if (rendered.empty()) {
    return sections;
  }

  std::size_t cursor = 0;
  std::size_t preamble_end = std::string_view::npos;

  while (cursor < rendered.size()) {
    const auto open_tag = TryMatchSectionOpenTag(rendered, cursor);
    if (!open_tag.has_value()) {
      const std::size_t sep = rendered.find("\n\n<", cursor);
      if (sep == std::string_view::npos) {
        if (sections.empty()) {
          sections.push_back(pike::config::SystemPromptSection{
              .name = "preamble",
              .text = std::string{rendered.substr(cursor)},
          });
        }
        break;
      }
      if (sections.empty() && preamble_end == std::string_view::npos) {
        preamble_end = sep;
        sections.push_back(pike::config::SystemPromptSection{
            .name = "preamble",
            .text = std::string{rendered.substr(0, preamble_end)},
        });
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
      const std::size_t after_close = cand + close_marker.size();
      if (after_close == rendered.size() ||
          rendered.substr(after_close).starts_with("\n\n") ||
          rendered[after_close] == '\n') {
        close_pos = cand;
        break;
      }
      search_from = cand + 1;
    }

    if (close_pos == std::string_view::npos) {
      break;
    }

    const std::size_t block_end = close_pos + close_marker.size();
    std::string_view full_block = rendered.substr(cursor, block_end - cursor);
    if (*open_tag == "preamble") {
      const std::size_t inner_start = open_tag->size() + 3;
      const std::size_t inner_len = close_pos - (cursor + inner_start);
      sections.push_back(pike::config::SystemPromptSection{
          .name = "preamble",
          .text = std::string{rendered.substr(cursor + inner_start, inner_len)},
      });
    } else {
      sections.push_back(pike::config::SystemPromptSection{
          .name = std::string{*open_tag},
          .text = std::string{full_block},
      });
    }

    cursor = block_end;
    while (cursor < rendered.size() && rendered[cursor] == '\n') {
      ++cursor;
    }
  }
  return sections;
}

void UpsertPromptSection(
    std::vector<pike::config::SystemPromptSection>& sections,
    pike::config::SystemPromptSection updated) {
  for (pike::config::SystemPromptSection& existing : sections) {
    if (existing.name == updated.name) {
      existing.text = std::move(updated.text);
      return;
    }
  }
  sections.push_back(std::move(updated));
}

void ApplyPromptDeltaContentToSections(
    std::vector<pike::config::SystemPromptSection>& sections,
    std::string_view content) {
  for (pike::config::SystemPromptSection& parsed :
       ParsePromptSectionsFromRendered(content)) {
    UpsertPromptSection(sections, std::move(parsed));
  }

  std::size_t pos = 0;
  while (pos < content.size()) {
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
        std::erase_if(sections,
                      [&](const pike::config::SystemPromptSection& s) {
                        return s.name == item;
                      });
      }
    }
  }
}

std::string FormatSystemPromptSectionDeltas(
    const std::vector<pike::config::SystemPromptSectionDelta>& deltas) {
  std::string out;
  std::vector<std::string> removed_ids;

  for (const pike::config::SystemPromptSectionDelta& d : deltas) {
    if (!d.value.has_value()) {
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
      out += open_prefix;
      out += *d.value;
      out += "\n</" + d.name + ">";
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
    for (const pike::ai::ToolSchema& t : tools) {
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
    if (entry == nullptr) {
      continue;
    }
    if (const auto* g = std::get_if<SessionGenesisRecord>(&entry->record)) {
      if (!saw_genesis) {
        saw_genesis = true;
        state.AddTools(g->frozen_tools);
      }
    } else if (const auto* d =
                   std::get_if<RuntimeContextDeltaRecord>(&entry->record)) {
      state.RemoveTools(d->removed_tools);
      state.AddTools(d->added_tools);
    }
  }
  return state;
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

  void Reset() {
    text.clear();
    text_signature.clear();
    reasoning.clear();
    signature.clear();
    blocks.clear();
    tool_slots.clear();
    tool_calls.clear();
    tool_thought_signatures.clear();
    usage.reset();
    finish_reason = pike::ai::FinishReason::kStop;
  }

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

  PendingToolSlot* FindSlotForDelta(std::size_t call_index) noexcept {
    for (PendingToolSlot& slot : tool_slots) {
      if (!slot.finalized && slot.call_index == call_index) {
        return &slot;
      }
    }
    return nullptr;
  }

  PendingToolSlot* FindUnfinalizedSlotForCall(std::string_view id) noexcept {
    if (!id.empty()) {
      for (PendingToolSlot& slot : tool_slots) {
        if (!slot.finalized && slot.id == id) {
          return &slot;
        }
      }
    }
    for (PendingToolSlot& slot : tool_slots) {
      if (!slot.finalized) {
        return &slot;
      }
    }
    return nullptr;
  }

  std::vector<pike::ai::AssistantBlock> BuildFinalizedBlocks() const {
    std::unordered_set<std::size_t> unfinalized_positions;
    for (const PendingToolSlot& slot : tool_slots) {
      if (!slot.finalized) {
        unfinalized_positions.insert(slot.block_pos);
      }
    }
    if (unfinalized_positions.empty()) {
      return blocks;
    }
    std::vector<pike::ai::AssistantBlock> filtered;
    filtered.reserve(blocks.size());
    for (std::size_t i = 0; i < blocks.size(); ++i) {
      if (!unfinalized_positions.contains(i)) {
        filtered.push_back(blocks[i]);
      }
    }
    return filtered;
  }

  void ApplyEvent(const pike::ai::StreamEvent& event) {
    std::visit(
        [this](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextDelta>) {
            text += item.text;
            if (blocks.empty() ||
                !std::holds_alternative<pike::ai::TextBlock>(blocks.back())) {
              blocks.emplace_back(pike::ai::TextBlock{});
            }
            std::get<pike::ai::TextBlock>(blocks.back()).text += item.text;
          } else if constexpr (std::is_same_v<T, pike::ai::TextSignature>) {
            text_signature += item.signature;
            if (blocks.empty() ||
                !std::holds_alternative<pike::ai::TextBlock>(blocks.back())) {
              blocks.emplace_back(pike::ai::TextBlock{});
            }
            std::get<pike::ai::TextBlock>(blocks.back()).signature +=
                item.signature;
          } else if constexpr (std::is_same_v<T, pike::ai::ReasoningDelta>) {
            reasoning += item.text;
            const bool need_new_thinking =
                blocks.empty() ||
                !std::holds_alternative<pike::ai::ThinkingBlock>(
                    blocks.back()) ||
                (std::get<pike::ai::ThinkingBlock>(blocks.back())
                     .thinking.empty() &&
                 !std::get<pike::ai::ThinkingBlock>(blocks.back())
                      .signature.empty());
            if (need_new_thinking) {
              blocks.emplace_back(pike::ai::ThinkingBlock{});
            }
            std::get<pike::ai::ThinkingBlock>(blocks.back()).thinking +=
                item.text;
          } else if constexpr (std::is_same_v<T, pike::ai::ThinkingSignature>) {
            signature += item.signature;
            if (item.signature.starts_with("redacted_thinking:")) {
              blocks.emplace_back(pike::ai::ThinkingBlock{
                  .thinking = {},
                  .signature = item.signature,
              });
              return;
            }
            const bool need_new_sig_block =
                blocks.empty() ||
                !std::holds_alternative<pike::ai::ThinkingBlock>(
                    blocks.back()) ||
                (std::get<pike::ai::ThinkingBlock>(blocks.back())
                     .thinking.empty() &&
                 !std::get<pike::ai::ThinkingBlock>(blocks.back())
                      .signature.empty());
            if (need_new_sig_block) {
              blocks.emplace_back(pike::ai::ThinkingBlock{});
            }
            std::get<pike::ai::ThinkingBlock>(blocks.back()).signature +=
                item.signature;
          } else if constexpr (std::is_same_v<T, pike::ai::ToolCallDelta>) {
            if (PendingToolSlot* existing = FindSlotForDelta(item.index);
                existing != nullptr) {
              if (existing->id.empty() && !item.id.empty()) {
                existing->id = item.id;
              }
              if (existing->name.empty() && !item.name.empty()) {
                existing->name = item.name;
              }
              existing->arguments += item.arguments_fragment;
              auto& blk =
                  std::get<pike::ai::ToolUseBlock>(blocks[existing->block_pos]);
              blk.id = existing->id;
              blk.name = existing->name;
              blk.input_json = existing->arguments;
              return;
            }
            std::string thought_sig = CapturePrecedingThoughtSignature();
            const std::size_t block_pos = blocks.size();
            blocks.emplace_back(pike::ai::ToolUseBlock{
                .id = item.id,
                .name = item.name,
                .input_json = item.arguments_fragment,
            });
            tool_slots.push_back(PendingToolSlot{
                .call_index = item.index,
                .block_pos = block_pos,
                .id = item.id,
                .name = item.name,
                .arguments = item.arguments_fragment,
                .thought_signature = std::move(thought_sig),
                .finalized = false,
            });
          } else if constexpr (std::is_same_v<T, pike::ai::ToolCall>) {
            if (PendingToolSlot* slot = FindUnfinalizedSlotForCall(item.id);
                slot != nullptr) {
              slot->finalized = true;
              slot->id = item.id;
              slot->name = item.name;
              slot->arguments = item.arguments;
              blocks[slot->block_pos] = pike::ai::ToolUseBlock{
                  .id = item.id,
                  .name = item.name,
                  .input_json = item.arguments,
              };
              tool_calls.push_back(item);
              tool_thought_signatures.push_back(slot->thought_signature);
              return;
            }
            std::string thought_sig = CapturePrecedingThoughtSignature();
            blocks.emplace_back(pike::ai::ToolUseBlock{
                .id = item.id,
                .name = item.name,
                .input_json = item.arguments,
            });
            tool_calls.push_back(item);
            tool_thought_signatures.push_back(std::move(thought_sig));
          } else if constexpr (std::is_same_v<T, pike::ai::TokenUsage>) {
            usage = item;
          } else if constexpr (std::is_same_v<T, pike::ai::StreamFinished>) {
            finish_reason = item.reason;
          } else {
            static_assert(false, "unhandled stream event");
          }
        },
        event);
  }
};

bool IsMutatingToolName(std::string_view name) noexcept {
  if (name == "write" || name == "edit" || name == "apply_patch" ||
      name == "bash" || name == "exec_command" || name == "write_stdin") {
    return true;
  }
  if (name.starts_with("mcp__") && name != "mcp__list_resources" &&
      name != "mcp__read_resource") {
    return true;
  }
  return false;
}

bool HasCheckpointInHistory(const ConversationHistory& history) noexcept {
  for (const HistoryEntry& entry : history.entries()) {
    if (std::holds_alternative<CheckpointRecord>(entry.record)) {
      return true;
    }
  }
  return false;
}

pike::tools::ToolOutcome MakePermissionDeniedOutcome(
    const pike::tools::ToolCallRequest& call, std::string message,
    std::string content = {}) {
  return pike::tools::ToolOutcome{
      .tool_call_id = call.id,
      .name = call.name,
      .success = false,
      .content = std::move(content),
      .error =
          pike::Error{
              .code = pike::ErrorCode::kPermissionDenied,
              .message = std::move(message),
          },
  };
}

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
  for (const pike::ai::ImageBlock& img : images) {
    blocks.push_back(img);
  }
  return blocks;
}

class PromptApprovalAwaiter {
 public:
  PromptApprovalAwaiter(PromptRunHost& host, PendingApproval approval,
                        pike::CancelToken token) noexcept
      : host_(host), approval_(std::move(approval)), token_(std::move(token)) {}

  ~PromptApprovalAwaiter() {
    cancel_reg_.Reset();
    if (resume_timer_id_ != 0) {
      (void)host_.Loop().CancelTimer(resume_timer_id_);
      resume_timer_id_ = 0;
    }
    if (!approval_id_.empty()) {
      host_.CancelLocalApproval(approval_id_);
      approval_id_.clear();
    }
  }

  PromptApprovalAwaiter(const PromptApprovalAwaiter&) = delete;
  PromptApprovalAwaiter& operator=(const PromptApprovalAwaiter&) = delete;
  PromptApprovalAwaiter(PromptApprovalAwaiter&&) = delete;
  PromptApprovalAwaiter& operator=(PromptApprovalAwaiter&&) = delete;

  [[nodiscard]] bool await_ready() noexcept {
    if (token_.IsCancelled() || host_.IsInterruptRequested()) {
      result_ =
          pike::Fail(pike::ErrorCode::kCancelled, "tool approval cancelled");
      return true;
    }
    return false;
  }

  void await_suspend(std::coroutine_handle<> awaiting) {
    continuation_ = awaiting;
    approval_id_ = host_.EnqueueLocalApproval(
        std::move(approval_), [this](pike::Result<ApprovalDecision> res) {
          Complete(std::move(res));
        });
    if (token_.CanBeCancelled()) {
      cancel_reg_ = token_.OnCancel([this]() {
        Complete(
            pike::Fail(pike::ErrorCode::kCancelled, "tool approval cancelled"));
      });
    }
  }

  [[nodiscard]] pike::Result<ApprovalDecision> await_resume() {
    cancel_reg_.Reset();
    return std::move(result_);
  }

 private:
  void Complete(pike::Result<ApprovalDecision> res) {
    if (completed_) {
      return;
    }
    completed_ = true;
    result_ = std::move(res);
    cancel_reg_.Reset();
    if (!approval_id_.empty()) {
      host_.CancelLocalApproval(approval_id_);
      approval_id_.clear();
    }
    resume_timer_id_ = host_.Loop().ScheduleTimerAfter(
        pike::EventLoop::Milliseconds{0}, [this]() {
          resume_timer_id_ = 0;
          continuation_.resume();
        });
  }

  PromptRunHost& host_;
  PendingApproval approval_;
  std::string approval_id_{};
  pike::CancelToken token_;
  pike::CancelToken::Registration cancel_reg_{};
  pike::OpId resume_timer_id_{0};
  std::coroutine_handle<> continuation_{};
  pike::Result<ApprovalDecision> result_{ApprovalDecision::kReject};
  bool completed_{false};
};

}  // namespace

// C++23 `pike::Task<void>` coroutine state machine governing one admitted
// Prompt Run across `SessionGenesisRecord` prefix freezing, streaming turns,
// tool batches, `RuntimeContextDeltaRecord` updates, Steering/Follow-Up queues,
// `RecoveryPolicy` retry countdowns, proactive/overflow compaction, and
// terminal `RunOutcome` publication (ADR-0001, ADR-0003).
struct SessionCoordinator::Impl::PromptRun
    : std::enable_shared_from_this<PromptRun> {
  PromptRun(PromptRunHost& host_ref, std::string prompt_in,
            std::vector<pike::ai::ImageBlock> images_in = {})
      : host_handle(host_ref.WeakHost()),
        user_prompt(std::move(prompt_in)),
        user_images(std::move(images_in)),
        prompt_record(UserPromptRecord{
            .text = user_prompt,
            .content_blocks = BuildUserContentBlocks(user_prompt, user_images),
            .timestamp_ms = detail::NowMs(),
        }),
        recovery_config(NormalizeRecoveryConfig(host_ref.Config().recovery)),
        compaction(host_ref.Config().compaction) {}

  pike::WeakHandle<PromptRunHost> host_handle;
  std::string user_prompt;
  std::vector<pike::ai::ImageBlock> user_images{};

  ConversationRecord prompt_record;
  std::optional<SessionGenesisRecord> pending_genesis{};
  std::vector<pike::config::SystemPromptSection> pending_genesis_sections{};
  std::optional<RuntimeContextDeltaRecord> pending_delta{};
  std::vector<pike::config::SystemPromptSection> pending_delta_sections{};
  bool prompt_pending{false};
  std::size_t committed_records{0};

  RecoveryConfig recovery_config;
  ContextCompaction compaction;
  std::uint32_t retries_used{0};
  std::uint32_t compactions_used{0};
  std::uint32_t proactive_compactions_used{0};

  pike::ai::InferenceRequest current_request{};
  StreamedTurn streamed{};

  pike::CancelSource run_cancel{};
  pike::CancelSource retry_cancel{};
  pike::AsyncOp task_op{};
  bool waiting_retry{false};
  bool retry_aborted{false};
  bool finished{false};

  static bool IsInterruptRequested(const PromptRunHost& host) noexcept {
    return host.IsInterruptRequested();
  }

  pike::Status CommitSingle(PromptRunHost& host,
                            const ConversationRecord& record) {
    PIKE_ASSIGN_OR_RETURN(std::string id, host.CommitRecord(record));
    (void)id;
    ++committed_records;
    return pike::Ok();
  }

  pike::Status FlushPendingAndAppend(
      PromptRunHost& host, std::span<const ConversationRecord> extra_records) {
    std::vector<ConversationRecord> batch;
    batch.reserve(3 + extra_records.size());

    std::optional<std::size_t> genesis_slot;
    std::vector<pike::config::SystemPromptSection> gen_secs;
    if (pending_genesis.has_value()) {
      genesis_slot = batch.size();
      gen_secs = std::move(pending_genesis_sections);
      pending_genesis_sections.clear();
      batch.push_back(ConversationRecord{std::move(*pending_genesis)});
      pending_genesis.reset();
    }

    std::optional<std::size_t> delta_slot;
    std::vector<pike::config::SystemPromptSection> delta_secs;
    if (pending_delta.has_value()) {
      delta_slot = batch.size();
      delta_secs = std::move(pending_delta_sections);
      pending_delta_sections.clear();
      batch.push_back(ConversationRecord{std::move(*pending_delta)});
      pending_delta.reset();
    }

    if (prompt_pending) {
      prompt_pending = false;
      batch.push_back(prompt_record);
    }

    for (const ConversationRecord& rec : extra_records) {
      batch.push_back(rec);
    }

    if (batch.empty()) {
      return pike::Ok();
    }

    PIKE_ASSIGN_OR_RETURN(std::vector<std::string> ids,
                          host.CommitRecords(batch));
    committed_records += ids.size();

    if (genesis_slot.has_value() && *genesis_slot < ids.size() &&
        !gen_secs.empty()) {
      host.RecordPromptSections(ids[*genesis_slot], std::move(gen_secs));
    }
    if (delta_slot.has_value() && *delta_slot < ids.size() &&
        !delta_secs.empty()) {
      host.RecordPromptSections(ids[*delta_slot], std::move(delta_secs));
    }
    return pike::Ok();
  }

  pike::Status CommitPendingPrefixAndPrompt(PromptRunHost& host) {
    return FlushPendingAndAppend(host, {});
  }

  pike::Status Commit(PromptRunHost& host, ConversationRecord record) {
    return FlushPendingAndAppend(
        host, std::span<const ConversationRecord>{&record, 1});
  }

  static std::vector<pike::config::SystemPromptSection>
  ResolveActivePromptSections(const PromptRunHost& host,
                              const std::vector<const HistoryEntry*>& lineage) {
    std::vector<pike::config::SystemPromptSection> sections;
    bool saw_genesis = false;
    for (const HistoryEntry* entry : lineage) {
      if (entry == nullptr) {
        continue;
      }
      if (const auto* g = std::get_if<SessionGenesisRecord>(&entry->record)) {
        if (!saw_genesis) {
          saw_genesis = true;
          if (const auto* cached = host.FindPromptSections(entry->id);
              cached != nullptr) {
            sections = *cached;
          } else {
            sections = ParsePromptSectionsFromRendered(g->frozen_system_prompt);
          }
        }
      } else if (const auto* d =
                     std::get_if<RuntimeContextDeltaRecord>(&entry->record)) {
        if (d->kind == "resources_reload" && !d->content.empty()) {
          if (const auto* cached = host.FindPromptSections(entry->id);
              cached != nullptr) {
            sections = *cached;
          } else {
            ApplyPromptDeltaContentToSections(sections, d->content);
          }
        }
      }
    }
    return sections;
  }

  // Stages SessionGenesisRecord (if none exists on the active branch) or a
  // RuntimeContextDeltaRecord (when `/reload` or `/mcp` added/removed tools or
  // updated system prompt sections since genesis) without mutating frozen
  // prefixes.
  void StagePrefixRecords(PromptRunHost& host) {
    pending_genesis.reset();
    pending_genesis_sections.clear();
    pending_delta.reset();
    pending_delta_sections.clear();

    const std::vector<const HistoryEntry*> lineage =
        host.History().ActiveLineage();
    const SessionGenesisRecord* genesis = nullptr;
    std::string latest_system;

    for (const HistoryEntry* entry : lineage) {
      if (entry == nullptr) {
        continue;
      }
      if (const auto* g = std::get_if<SessionGenesisRecord>(&entry->record)) {
        if (genesis == nullptr) {
          genesis = g;
          latest_system = g->frozen_system_prompt;
        }
      } else if (const auto* d =
                     std::get_if<RuntimeContextDeltaRecord>(&entry->record)) {
        if (d->kind == "resources_reload" && !d->content.empty()) {
          latest_system = d->content;
        }
      }
    }

    const std::vector<pike::ai::ToolSchema> current_tools =
        host.Pipeline().ToolSchemas();
    const std::string effective_system_prompt =
        !host.Config().system_prompt.empty()
            ? host.Config().system_prompt
            : pike::config::RenderSystemPromptSections(
                  host.Config().system_prompt_sections);

    if (genesis == nullptr) {
      pending_genesis_sections = host.Config().system_prompt_sections;
      pending_genesis = SessionGenesisRecord{
          .frozen_system_prompt = effective_system_prompt,
          .frozen_tools = current_tools,
          .timestamp_ms = detail::NowMs(),
      };
      return;
    }

    const ActiveLineageToolState lineage_tools =
        CollectActiveLineageTools(lineage);

    std::unordered_set<std::string_view> current_tool_names;
    current_tool_names.reserve(current_tools.size());
    std::vector<pike::ai::ToolSchema> newly_added_tools;
    for (const pike::ai::ToolSchema& t : current_tools) {
      if (t.name.empty()) {
        continue;
      }
      current_tool_names.insert(t.name);
      if (!lineage_tools.active_set.contains(t.name)) {
        newly_added_tools.push_back(t);
      }
    }

    std::vector<std::string> newly_removed_tools;
    for (const std::string& prev_name : lineage_tools.ordered_names) {
      if (!current_tool_names.contains(prev_name)) {
        newly_removed_tools.push_back(prev_name);
      }
    }

    std::string delta_content;
    if (!host.Config().system_prompt_sections.empty()) {
      const std::vector<pike::config::SystemPromptSection> prev_sections =
          ResolveActivePromptSections(host, lineage);
      if (!prev_sections.empty()) {
        const auto section_deltas = pike::config::DiffSystemPromptSections(
            prev_sections, host.Config().system_prompt_sections);
        delta_content = FormatSystemPromptSectionDeltas(section_deltas);
      } else if (!effective_system_prompt.empty() &&
                 effective_system_prompt != latest_system) {
        delta_content = effective_system_prompt;
      }
      if (!delta_content.empty()) {
        pending_delta_sections = host.Config().system_prompt_sections;
      }
    } else if (!effective_system_prompt.empty() &&
               effective_system_prompt != latest_system) {
      delta_content = effective_system_prompt;
    }

    if (!delta_content.empty() || !newly_added_tools.empty() ||
        !newly_removed_tools.empty()) {
      pending_delta = RuntimeContextDeltaRecord{
          .kind = "resources_reload",
          .content = std::move(delta_content),
          .added_tools = std::move(newly_added_tools),
          .timestamp_ms = detail::NowMs(),
          .removed_tools = std::move(newly_removed_tools),
      };
    }
  }

  static ContextCompiler::Options MakeCompilerOptions(PromptRunHost& host) {
    return ContextCompiler::Options{
        .fallback_tools = host.Pipeline().ToolSchemas(),
        .session_id = std::string{host.History().session_id()},
        .cache_retention = pike::ai::CacheRetention::kShort,
        .mask_stale_tool_outputs = true,
        .keep_recent_tokens = host.Config().compaction.keep_recent_tokens,
        .observation_mask_step_tokens =
            host.Config().compaction.observation_mask_step_tokens,
        .token_estimator = host.Config().compaction.token_estimator,
    };
  }

  pike::ai::InferenceRequest BuildTurnRequest(PromptRunHost& host) const {
    const ContextCompiler compiler;
    const ContextCompiler::Options opts = MakeCompilerOptions(host);

    pike::ai::InferenceRequest req;
    if (pending_genesis.has_value() || pending_delta.has_value() ||
        prompt_pending) {
      std::vector<ConversationRecord> staged = host.History().ActiveRecords();
      if (pending_genesis.has_value()) {
        staged.push_back(*pending_genesis);
      }
      if (pending_delta.has_value()) {
        staged.push_back(*pending_delta);
      }
      if (prompt_pending) {
        staged.push_back(prompt_record);
      }
      req = compiler.Compile(host.Config().system_prompt, staged,
                             host.Config().model, opts);
    } else {
      req = compiler.Compile(host.Config().system_prompt, host.History(),
                             host.Config().model, opts);
    }
    req.thinking = host.Config().thinking;
    return req;
  }

  RecoveryDecision DecideRecovery(const PromptRunHost& host,
                                  const pike::Error& error) const noexcept {
    RecoveryDecision decision;
    if (error.partial_output_emitted) {
      return decision;
    }
    if (IsContextOverflowError(error.code)) {
      if (host.Config().compaction.enabled &&
          compactions_used < recovery_config.max_compactions) {
        decision.action = RecoveryAction::kCompact;
      }
      return decision;
    }
    if (host.Config().auto_retry_enabled && IsTransientError(error.code) &&
        retries_used < recovery_config.max_retries) {
      decision.action = RecoveryAction::kRetry;
      decision.attempt = retries_used + 1;
      decision.retry_budget = recovery_config.max_retries;
      decision.delay =
          ComputeRetryDelay(recovery_config, error, decision.attempt);
    }
    return decision;
  }

  static void ProjectStreamEvent(PromptRunHost& host,
                                 const pike::ai::StreamEvent& event) {
    if (const auto* text = std::get_if<pike::ai::TextDelta>(&event)) {
      host.Publish(AssistantTextDelta{.text = text->text});
    } else if (const auto* reasoning =
                   std::get_if<pike::ai::ReasoningDelta>(&event)) {
      host.Publish(AssistantReasoningDelta{.text = reasoning->text});
    }
  }

  pike::Task<pike::Result<bool>> ExecuteCompaction(bool force,
                                                   std::string reason) {
    PromptRunHost* host = host_handle.Get();
    if (host == nullptr || finished) {
      co_return false;
    }
    if (force) {
      if (const pike::Status st = CommitPendingPrefixAndPrompt(*host);
          !st.has_value()) {
        co_return std::unexpected(st.error());
      }
    }
    auto self = shared_from_this();
    const bool will_retry = (reason == "overflow");
    co_return co_await RunCompactionCommit(
        host->Config().compaction, host->History(), host->Adapter(),
        CompactionRunSpec{
            .reason = std::move(reason),
            .model = host->Config().model,
            .system_prompt = host->Config().system_prompt,
            .custom_instructions = {},
            .force = force,
            .will_retry_on_success = will_retry,
            .nothing_to_compact_error = {},
            .summarizer = host->Config().summarizer,
        },
        [self]() { return self->host_handle.Alive() && !self->finished; },
        [self, force](ConversationRecord rec) -> pike::Status {
          PromptRunHost* live = self->host_handle.Get();
          if (live == nullptr || self->finished) {
            return pike::Fail(pike::ErrorCode::kCancelled,
                              "session closed during compaction");
          }
          return force ? self->Commit(*live, std::move(rec))
                       : self->CommitSingle(*live, rec);
        },
        [self](ReadModelPatchPayload payload) {
          if (PromptRunHost* live = self->host_handle.Get();
              live != nullptr && !self->finished) {
            live->Publish(std::move(payload));
          }
        },
        run_cancel.Token());
  }

  pike::Task<pike::Status> MaybeProactiveCompact() {
    PromptRunHost* host = host_handle.Get();
    if (host == nullptr || finished) {
      co_return pike::Ok();
    }
    if (!compaction.ProactiveEnabled() ||
        proactive_compactions_used >=
            compaction.config().max_proactive_compactions) {
      co_return pike::Ok();
    }
    const pike::ai::InferenceRequest probe = BuildTurnRequest(*host);
    if (!compaction.ShouldCompact(probe)) {
      co_return pike::Ok();
    }
    host->Publish(CompactionStarted{
        .reason = "threshold",
        .error_code = {},
        .compaction_attempt = proactive_compactions_used + 1,
    });
    auto compacted = co_await ExecuteCompaction(/*force=*/false, "threshold");
    if (!compacted.has_value()) {
      co_return std::unexpected(std::move(compacted.error()));
    }
    if (*compacted) {
      ++proactive_compactions_used;
    }
    co_return pike::Ok();
  }

  // Sleeps through `decision.delay` in `countdown_tick` increments using
  // `pike::Sleep`, publishing `RecoveryRetryCountdown` patches and aborting
  // immediately on either `InterruptRun` or `AbortRetry`.
  pike::Task<bool> WaitRetryBackoff(const RecoveryDecision& decision,
                                    const pike::Error& in_flight) {
    PromptRunHost* host = host_handle.Get();
    if (host == nullptr || finished) {
      co_return false;
    }
    const std::uint64_t delay_ms =
        static_cast<std::uint64_t>(decision.delay.count());
    host->Publish(RecoveryRetryScheduled{
        .attempt = decision.attempt,
        .budget = decision.retry_budget,
        .delay_ms = delay_ms,
        .remaining_ms = delay_ms,
        .error_code = std::string{ErrorCodeName(in_flight.code)},
    });

    if (IsInterruptRequested(*host) || run_cancel.IsCancelled()) {
      co_return false;
    }

    retry_cancel = pike::CancelSource{};
    retry_aborted = false;
    waiting_retry = true;

    const auto retry_at = pike::EventLoop::Now() + decision.delay;
    std::uint64_t last_remaining = delay_ms;

    while (true) {
      host = host_handle.Get();
      if (host == nullptr || finished || IsInterruptRequested(*host) ||
          run_cancel.IsCancelled() || retry_aborted) {
        waiting_retry = false;
        co_return false;
      }
      const auto now = pike::EventLoop::Now();
      if (now >= retry_at) {
        break;
      }

      auto step = recovery_config.countdown_tick;
      const auto remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(retry_at - now);
      if (remaining < step) {
        step = remaining;
      }
      if (step < std::chrono::milliseconds{1}) {
        step = std::chrono::milliseconds{1};
      }

      const pike::Status slept =
          co_await pike::Sleep(host->Loop(), step, retry_cancel.Token());
      host = host_handle.Get();
      if (host == nullptr || finished) {
        waiting_retry = false;
        co_return false;
      }
      if (!slept.has_value() || IsInterruptRequested(*host) ||
          run_cancel.IsCancelled() || retry_aborted) {
        waiting_retry = false;
        co_return false;
      }

      const auto after = pike::EventLoop::Now();
      if (after < retry_at) {
        const std::uint64_t rem =
            std::min(CeilMs(retry_at - after), last_remaining);
        if (rem < last_remaining) {
          last_remaining = rem;
          host->Publish(RecoveryRetryCountdown{
              .attempt = decision.attempt,
              .remaining_ms = rem,
          });
        }
      } else {
        if (last_remaining > 0) {
          host->Publish(RecoveryRetryCountdown{
              .attempt = decision.attempt,
              .remaining_ms = 0,
          });
        }
        break;
      }
    }

    waiting_retry = false;
    host = host_handle.Get();
    if (host == nullptr || finished) {
      co_return false;
    }
    host->Publish(RecoveryRetryStarted{.attempt = decision.attempt});
    co_return true;
  }

  bool TryDrainQueued(PromptRunHost& host, PromptDelivery delivery,
                      pike::Status& out_err) {
    const std::vector<QueuedPrompt> queued = host.TakeQueuedPrompts(delivery);
    if (queued.empty()) {
      return false;
    }
    std::vector<ConversationRecord> batch;
    batch.reserve(queued.size());
    for (const QueuedPrompt& item : queued) {
      batch.push_back(ConversationRecord{UserPromptRecord{
          .text = item.text,
          .content_blocks = BuildUserContentBlocks(item.text, item.images),
          .timestamp_ms = detail::NowMs(),
      }});
    }
    out_err = FlushPendingAndAppend(host, batch);
    return true;
  }

  pike::Status CommitAssistantTurn(PromptRunHost& host,
                                   StreamedTurn& turn_data) {
    AssistantTurnRecord assistant_record{
        .text = turn_data.text,
        .text_signature = turn_data.text_signature,
        .reasoning = turn_data.reasoning,
        .reasoning_signature = turn_data.signature,
        .provider = host.Config().provider,
        .model = host.Config().model,
        .thinking_level =
            std::string{pike::ai::ThinkingLevelName(current_request.thinking)},
        .usage = turn_data.usage,
        .stop_reason = std::string{FormatStopReason(turn_data.finish_reason,
                                                    RunOutcome::kCompleted)},
        .timestamp_ms = detail::NowMs(),
        .blocks = turn_data.BuildFinalizedBlocks(),
    };
    assistant_record.tool_calls.reserve(turn_data.tool_calls.size());
    for (std::size_t i = 0; i < turn_data.tool_calls.size(); ++i) {
      const pike::ai::ToolCall& call = turn_data.tool_calls[i];
      assistant_record.tool_calls.push_back(ToolCallRecord{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
          .thought_signature = i < turn_data.tool_thought_signatures.size()
                                   ? turn_data.tool_thought_signatures[i]
                                   : std::string{},
      });
    }
    return Commit(host, ConversationRecord{std::move(assistant_record)});
  }

  pike::Task<bool> StreamTurnWithRecovery() {
    PromptRunHost* host = host_handle.Get();
    if (host == nullptr || finished) {
      co_return false;
    }
    auto self = shared_from_this();
    retries_used = 0;
    current_request = BuildTurnRequest(*host);

    while (!finished) {
      host = host_handle.Get();
      if (host == nullptr) {
        co_return false;
      }
      streamed.Reset();
      pike::Status stream_st = co_await host->Adapter().Stream(
          current_request,
          [self](const pike::ai::StreamEvent& event) {
            PromptRunHost* live = self->host_handle.Get();
            if (live == nullptr || self->finished) {
              return;
            }
            ProjectStreamEvent(*live, event);
            self->streamed.ApplyEvent(event);
          },
          run_cancel.Token());

      host = host_handle.Get();
      if (host == nullptr || finished) {
        co_return false;
      }
      if (stream_st.has_value()) {
        co_return true;
      }

      const pike::Error err = std::move(stream_st.error());
      const RecoveryDecision decision = DecideRecovery(*host, err);

      if (decision.action == RecoveryAction::kRetry) {
        ++retries_used;
        const bool ready_to_retry = co_await WaitRetryBackoff(decision, err);
        host = host_handle.Get();
        if (host == nullptr || finished) {
          co_return false;
        }
        if (!ready_to_retry) {
          Finish(*host, std::unexpected(err));
          co_return false;
        }
        continue;
      }

      if (decision.action == RecoveryAction::kCompact) {
        ++compactions_used;
        host->Publish(CompactionStarted{
            .reason = "overflow",
            .error_code = std::string{ErrorCodeName(err.code)},
            .compaction_attempt = compactions_used,
        });
        auto compacted = co_await ExecuteCompaction(/*force=*/true, "overflow");
        host = host_handle.Get();
        if (host == nullptr || finished) {
          co_return false;
        }
        if (!compacted.has_value()) {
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

  bool HandleTurnWithoutToolCalls(PromptRunHost& host, std::size_t& turn) {
    pike::Status queue_st = pike::Ok();
    if (TryDrainQueued(host, PromptDelivery::kSteer, queue_st)) {
      if (!queue_st.has_value()) {
        Finish(host, std::unexpected(queue_st.error()));
        return false;
      }
      ++turn;
      return true;
    }
    if (TryDrainQueued(host, PromptDelivery::kFollowUp, queue_st)) {
      if (!queue_st.has_value()) {
        Finish(host, std::unexpected(queue_st.error()));
        return false;
      }
      ++turn;
      return true;
    }
    std::vector<SubagentExecutionRecord> subagent_records =
        host.TakePendingSubagentRecords();
    std::vector<ConversationRecord> trailing;
    trailing.reserve(subagent_records.size());
    for (SubagentExecutionRecord& sub_rec : subagent_records) {
      trailing.push_back(ConversationRecord{std::move(sub_rec)});
    }
    if (const pike::Status st = FlushPendingAndAppend(host, trailing);
        !st.has_value()) {
      Finish(host, std::unexpected(st.error()));
      return false;
    }
    const pike::ai::FinishReason fr = streamed.finish_reason;
    streamed.Reset();
    Finish(host, fr);
    return false;
  }

  pike::Task<bool> EvaluateBatchPolicies(
      const std::vector<pike::tools::ToolCallRequest>& batch,
      std::vector<std::optional<pike::tools::ToolOutcome>>& resolved_outcomes,
      std::vector<pike::tools::ToolCallRequest>& approved_calls,
      std::vector<std::size_t>& approved_indices) {
    resolved_outcomes.assign(batch.size(), std::nullopt);
    approved_calls.clear();
    approved_indices.clear();

    for (std::size_t i = 0; i < batch.size(); ++i) {
      PromptRunHost* host = host_handle.Get();
      if (host == nullptr || finished) {
        co_return false;
      }
      const pike::tools::ToolCallRequest& call = batch[i];
      const PolicyVerdict verdict = host->EvaluateToolPolicy(call);
      if (verdict.action == PolicyAction::kDeny) {
        resolved_outcomes[i] = MakePermissionDeniedOutcome(
            call, verdict.reason.empty() ? "tool call denied by policy gate"
                                         : verdict.reason);
        continue;
      }
      if (verdict.action == PolicyAction::kAsk) {
        auto decision = co_await PromptApprovalAwaiter{
            *host,
            PendingApproval{
                .tool_call_id = call.id,
                .tool_name = call.name,
                .summary =
                    verdict.summary.empty() ? call.name : verdict.summary,
                .risk_category = verdict.risk_category,
                .reason = verdict.reason,
            },
            run_cancel.Token()};
        host = host_handle.Get();
        if (host == nullptr || finished) {
          co_return false;
        }
        if (!decision.has_value()) {
          Finish(*host, std::unexpected(decision.error()));
          co_return false;
        }
        if (*decision == ApprovalDecision::kReject) {
          resolved_outcomes[i] = MakePermissionDeniedOutcome(
              call,
              verdict.reason.empty()
                  ? "tool call rejected by operator"
                  : ("rejected by operator: " + verdict.reason),
              "Tool execution rejected by operator policy approval.");
          continue;
        }
      }
      approved_calls.push_back(call);
      approved_indices.push_back(i);
    }
    co_return true;
  }

  bool CommitToolSearchDelta(PromptRunHost& host) {
    std::vector<pike::ai::ToolSchema> added_tools =
        host.TakePendingToolsAdded();
    const ActiveLineageToolState lineage_tools =
        CollectActiveLineageTools(host.History().ActiveLineage());
    const std::vector<pike::ai::ToolSchema> current_tools =
        host.Pipeline().ToolSchemas();
    std::unordered_set<std::string_view> current_names;
    current_names.reserve(current_tools.size());
    for (const pike::ai::ToolSchema& t : current_tools) {
      if (!t.name.empty()) {
        current_names.insert(t.name);
      }
    }
    std::vector<std::string> removed_tools;
    for (const std::string& prev_name : lineage_tools.ordered_names) {
      if (!current_names.contains(prev_name)) {
        removed_tools.push_back(prev_name);
      }
    }

    if (added_tools.empty() && removed_tools.empty()) {
      return true;
    }
    RuntimeContextDeltaRecord tools_delta{
        .kind = "tool_search",
        .added_tools = std::move(added_tools),
        .timestamp_ms = detail::NowMs(),
        .removed_tools = std::move(removed_tools),
    };
    if (const pike::Status st = Commit(host, std::move(tools_delta));
        !st.has_value()) {
      Finish(host, std::unexpected(st.error()));
      return false;
    }
    return true;
  }

  pike::Task<bool> ExecuteAndCommitToolBatch() {
    std::vector<pike::tools::ToolCallRequest> batch;
    batch.reserve(streamed.tool_calls.size());
    for (const pike::ai::ToolCall& call : streamed.tool_calls) {
      batch.push_back(pike::tools::ToolCallRequest{
          .id = call.id,
          .name = call.name,
          .arguments = call.arguments,
      });
    }
    streamed.Reset();

    std::vector<std::optional<pike::tools::ToolOutcome>> resolved_outcomes;
    std::vector<pike::tools::ToolCallRequest> approved_calls;
    std::vector<std::size_t> approved_indices;
    if (!(co_await EvaluateBatchPolicies(batch, resolved_outcomes,
                                         approved_calls, approved_indices))) {
      co_return false;
    }

    PromptRunHost* host = host_handle.Get();
    if (host == nullptr || finished) {
      co_return false;
    }

    const bool has_mutating_approved =
        std::any_of(approved_calls.begin(), approved_calls.end(),
                    [](const pike::tools::ToolCallRequest& c) {
                      return IsMutatingToolName(c.name);
                    });
    std::string captured_baseline;
    if (has_mutating_approved && !host->Config().snapshots_dir.empty() &&
        !host->BaselineWorkspaceTree().has_value() &&
        !HasCheckpointInHistory(host->History())) {
      const std::string ws = host->ResolveSnapshotWorkspaceRoot();
      if (!ws.empty()) {
        pike::WorkspaceSnapshotter snapshotter{
            host->Loop(), host->SnapshotProcs(), ws,
            host->Config().snapshots_dir, host->Config().offload_pool};
        auto pre_tree = co_await snapshotter.CaptureTree(run_cancel.Token());
        host = host_handle.Get();
        if (host == nullptr || finished) {
          co_return false;
        }
        if (pre_tree.has_value() && pre_tree->has_value() &&
            !(*pre_tree)->empty()) {
          captured_baseline = **pre_tree;
          host->SetBaselineWorkspaceTree(captured_baseline);
        }
      }
    }

    pike::tools::ToolBatchContext batch_ctx = host->BeginToolBatch();
    if (!approved_calls.empty()) {
      std::vector<pike::tools::ToolOutcome> executed =
          co_await host->Pipeline().ExecuteBatch(
              approved_calls, std::move(batch_ctx), run_cancel.Token());
      host = host_handle.Get();
      if (host == nullptr || finished) {
        co_return false;
      }
      for (std::size_t j = 0;
           j < executed.size() && j < approved_indices.size(); ++j) {
        resolved_outcomes[approved_indices[j]] = std::move(executed[j]);
      }
    }

    std::vector<SubagentExecutionRecord> subagent_records =
        host->TakePendingSubagentRecords();
    std::vector<ConversationRecord> batch_records;
    batch_records.reserve(batch.size() + subagent_records.size());

    for (std::size_t i = 0; i < batch.size(); ++i) {
      std::optional<pike::tools::ToolOutcome>& slot = resolved_outcomes[i];
      const pike::tools::ToolOutcome outcome =
          slot.has_value()
              ? std::move(*slot)
              : MakePermissionDeniedOutcome(batch[i], "missing tool outcome");
      const std::string normalized = NormalizeOutcome(outcome);
      ToolExecutionRecord record{
          .tool_call_id = outcome.tool_call_id,
          .tool_name = outcome.name,
          .arguments_json = batch[i].arguments,
          .success = outcome.success,
          .content = normalized,
          .content_blocks = outcome.content_blocks,
          .spilled_output_path =
              outcome.spilled_output_path.value_or(std::string{}),
          .raw_byte_size = outcome.raw_byte_size > 0 ? outcome.raw_byte_size
                                                     : normalized.size(),
          .timestamp_ms = detail::NowMs(),
      };
      if (!outcome.success) {
        record.error_code =
            std::string{pike::ErrorCodeName(outcome.error.code)};
        record.error_message = outcome.error.message;
      }
      batch_records.push_back(ConversationRecord{std::move(record)});
    }

    for (SubagentExecutionRecord& sub_rec : subagent_records) {
      batch_records.push_back(ConversationRecord{std::move(sub_rec)});
    }

    if (const pike::Status st = FlushPendingAndAppend(*host, batch_records);
        !st.has_value()) {
      Finish(*host, std::unexpected(st.error()));
      co_return false;
    }

    if (has_mutating_approved && !host->Config().snapshots_dir.empty()) {
      const std::string ws = host->ResolveSnapshotWorkspaceRoot();
      if (!ws.empty()) {
        pike::WorkspaceSnapshotter snapshotter{
            host->Loop(), host->SnapshotProcs(), ws,
            host->Config().snapshots_dir, host->Config().offload_pool};
        auto post_tree = co_await snapshotter.CaptureTree(run_cancel.Token());
        host = host_handle.Get();
        if (host == nullptr || finished) {
          co_return false;
        }
        if (post_tree.has_value() && post_tree->has_value() &&
            !(*post_tree)->empty()) {
          std::string label = "post-tool-batch";
          if (!captured_baseline.empty()) {
            label += ";baseline=" + captured_baseline;
          }
          CheckpointRecord cp{
              .git_tree_sha = **post_tree,
              .label = std::move(label),
              .timestamp_ms = detail::NowMs(),
          };
          if (const pike::Status st = Commit(*host, std::move(cp));
              !st.has_value()) {
            Finish(*host, std::unexpected(st.error()));
            co_return false;
          }
        }
      }
    }

    co_return CommitToolSearchDelta(*host);
  }

  pike::Task<void> RunCoroutine() {
    auto self = shared_from_this();
    (void)self;

    PromptRunHost* host = host_handle.Get();
    if (host == nullptr || finished) {
      co_return;
    }

    StagePrefixRecords(*host);
    prompt_pending = true;

    if (!host->History().ActiveLineage().empty()) {
      const pike::Status compact_st = co_await MaybeProactiveCompact();
      host = host_handle.Get();
      if (host == nullptr || finished) {
        co_return;
      }
      if (!compact_st.has_value()) {
        Finish(*host, std::unexpected(compact_st.error()));
        co_return;
      }
      StagePrefixRecords(*host);
    }

    std::size_t turn = 1;
    bool steering_boundary = false;

    while (!finished) {
      host = host_handle.Get();
      if (host == nullptr) {
        co_return;
      }
      if (IsInterruptRequested(*host) || run_cancel.IsCancelled()) {
        Finish(*host, pike::Fail(pike::ErrorCode::kCancelled,
                                 "prompt run interrupted"));
        co_return;
      }
      if (host->Config().max_turns.has_value() &&
          turn > *host->Config().max_turns) {
        Finish(*host,
               pike::Fail(pike::ErrorCode::kInternal,
                          "prompt run exceeded max_turns without the model "
                          "completing the run"));
        co_return;
      }

      if (steering_boundary) {
        steering_boundary = false;
        pike::Status steer_st = pike::Ok();
        if (TryDrainQueued(*host, PromptDelivery::kSteer, steer_st) &&
            !steer_st.has_value()) {
          Finish(*host, std::unexpected(steer_st.error()));
          co_return;
        }
      }

      if (turn > 1) {
        const pike::Status compact_st = co_await MaybeProactiveCompact();
        host = host_handle.Get();
        if (host == nullptr || finished) {
          co_return;
        }
        if (!compact_st.has_value()) {
          Finish(*host, std::unexpected(compact_st.error()));
          co_return;
        }
      }

      if (!(co_await StreamTurnWithRecovery())) {
        co_return;
      }
      host = host_handle.Get();
      if (host == nullptr || finished) {
        co_return;
      }

      retries_used = 0;
      if (const pike::Status committed = CommitAssistantTurn(*host, streamed);
          !committed.has_value()) {
        Finish(*host, std::unexpected(committed.error()));
        co_return;
      }

      if (streamed.tool_calls.empty()) {
        if (HandleTurnWithoutToolCalls(*host, turn)) {
          continue;
        }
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
    PromptRunHost* host = host_handle.Get();
    if (host == nullptr) {
      return;
    }
    const std::shared_ptr<PromptRun> self = shared_from_this();
    pike::AsyncOp op = pike::StartTask(host->Loop(), RunCoroutine());
    if (!self->finished) {
      self->task_op = std::move(op);
    }
  }

  void Cancel() {
    if (finished) {
      return;
    }
    retry_cancel.Cancel();
    run_cancel.Cancel();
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

  void Finish(PromptRunHost& host,
              pike::Result<pike::ai::FinishReason> result) {
    if (finished) {
      return;
    }
    finished = true;
    waiting_retry = false;

    RunFinished finish_patch{};
    std::optional<pike::Error> terminal_error{};
    if (result.has_value()) {
      finish_patch.outcome = RunOutcome::kCompleted;
      finish_patch.finish_reason = *result;
    } else {
      const pike::Error& error = result.error();
      finish_patch.outcome =
          ClassifyRunOutcome(error, IsInterruptRequested(host));
      finish_patch.error_code = std::string{ErrorCodeName(error.code)};
      finish_patch.error_message = error.message;
      terminal_error = error;
    }
    host.OnPromptRunFinished(this, std::move(terminal_error));

    // Aborted and failed turns persist stop_reason and error_message on the
    // assistant entry unless this was an empty session failing before any
    // output or committed record.
    if (!result.has_value()) {
      const bool has_partial = !streamed.text.empty() ||
                               !streamed.reasoning.empty() ||
                               !streamed.tool_calls.empty();
      if (committed_records > 0 || has_partial ||
          !host.History().entries().empty()) {
        const pike::ai::ThinkingLevel effective_thinking =
            !current_request.messages.empty() ? current_request.thinking
                                              : host.Config().thinking;
        AssistantTurnRecord failed_turn{
            .text = streamed.text,
            .text_signature = streamed.text_signature,
            .reasoning = streamed.reasoning,
            .reasoning_signature = streamed.signature,
            .provider = host.Config().provider,
            .model = host.Config().model,
            .thinking_level =
                std::string{pike::ai::ThinkingLevelName(effective_thinking)},
            .usage = streamed.usage,
            .stop_reason = std::string{FormatStopReason(
                finish_patch.finish_reason, finish_patch.outcome)},
            .error_message = finish_patch.error_message,
            .timestamp_ms = detail::NowMs(),
            .blocks = streamed.BuildFinalizedBlocks(),
        };
        failed_turn.tool_calls.reserve(streamed.tool_calls.size());
        for (std::size_t i = 0; i < streamed.tool_calls.size(); ++i) {
          const pike::ai::ToolCall& call = streamed.tool_calls[i];
          failed_turn.tool_calls.push_back(ToolCallRecord{
              .id = call.id,
              .name = call.name,
              .arguments = call.arguments,
              .thought_signature = i < streamed.tool_thought_signatures.size()
                                       ? streamed.tool_thought_signatures[i]
                                       : std::string{},
          });
        }
        (void)Commit(host, ConversationRecord{std::move(failed_turn)});
      }
    }

    host.Publish(finish_patch);
  }
};

void SessionCoordinator::Impl::StartPromptRun(
    std::string_view user_prompt, std::vector<pike::ai::ImageBlock> images) {
  const std::shared_ptr<PromptRun> run = std::make_shared<PromptRun>(
      *this, std::string{user_prompt}, std::move(images));
  active_run = run;
  run->Start();
}

void SessionCoordinator::Impl::CancelActiveRun() {
  if (active_run != nullptr) {
    const std::shared_ptr<PromptRun> run = active_run;
    run->Cancel();
  }
}

void SessionCoordinator::Impl::ShutdownActiveRun() {
  if (active_run != nullptr) {
    const std::shared_ptr<PromptRun> run = std::move(active_run);
    run->Shutdown();
  }
}

void SessionCoordinator::Impl::AbortActiveRetry() {
  if (active_run != nullptr) {
    const std::shared_ptr<PromptRun> run = active_run;
    run->AbortRetryOnly();
  }
}

}  // namespace pike::session
