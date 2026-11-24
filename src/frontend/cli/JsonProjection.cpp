#include "JsonProjection.hpp"

#include "JsonRpcWire.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/Result.hpp"

#include <glaze/glaze.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli {
namespace {

std::int64_t NowEpochMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// Validates and compacts genuinely dynamic JSON payloads (arbitrary tool
// arguments and passthrough `details`) into single-line JSON for JSONL framing.
glz::raw_json NormalizeDynamicJsonOrObject(std::string_view raw) {
  if (raw.empty()) {
    return glz::raw_json{"{}"};
  }
  glz::generic parsed{};
  if (glz::read_json(parsed, raw)) {
    return glz::raw_json{"{}"};
  }
  auto dumped = parsed.dump();
  return dumped.has_value() ? glz::raw_json{std::move(*dumped)}
                            : glz::raw_json{"{}"};
}

wire::UsageWire MakeUsageWire(
    const std::optional<pike::ai::TokenUsage>& usage) {
  wire::UsageWire u;
  if (!usage.has_value()) {
    return u;
  }
  u.input = usage->input;
  u.output = usage->output;
  u.cacheRead = usage->cache_read;
  u.cacheWrite = usage->cache_write;
  u.cacheWrite1h = usage->cache_write_1h;
  u.reasoning = usage->reasoning;
  u.totalTokens = usage->total_tokens > 0
                      ? usage->total_tokens
                      : (usage->input + usage->output + usage->cache_read +
                         usage->cache_write);
  if (usage->cost.has_value()) {
    u.cost.input = usage->cost->input;
    u.cost.output = usage->cost->output;
    u.cost.cacheRead = usage->cost->cache_read;
    u.cost.cacheWrite = usage->cost->cache_write;
    u.cost.total = usage->cost->total;
    if (usage->cost->total_from_provider) {
      u.cost.totalFromProvider = true;
    }
  }
  return u;
}

std::vector<wire::UserContentBlockWire> MakeContentBlocksWire(
    const std::vector<pike::ai::ContentBlock>& blocks) {
  std::vector<wire::UserContentBlockWire> arr;
  arr.reserve(blocks.size());
  for (const pike::ai::ContentBlock& blk : blocks) {
    std::visit(
        [&arr](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            wire::TextContentWire w;
            w.text = item.text;
            if (!item.signature.empty()) {
              w.textSignature = item.signature;
            }
            arr.emplace_back(std::move(w));
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            arr.emplace_back(wire::ImageContentWire{
                .data = item.data,
                .mimeType = item.mime_type,
            });
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled content block");
          }
        },
        blk);
  }
  return arr;
}

wire::ToolCallBlockWire MakeToolCallBlockWire(
    const pike::session::ToolCallRecord& tc) {
  wire::ToolCallBlockWire blk;
  blk.id = tc.id;
  blk.name = tc.name;
  blk.arguments = NormalizeDynamicJsonOrObject(tc.arguments);
  if (!tc.thought_signature.empty()) {
    blk.thoughtSignature = tc.thought_signature;
  }
  return blk;
}

wire::UserMessageWire MakeUserMessageWire(
    const pike::session::UserPromptRecord& rec) {
  wire::UserMessageWire msg;
  if (!rec.content_blocks.empty()) {
    msg.content = MakeContentBlocksWire(rec.content_blocks);
  } else {
    msg.content = rec.text;
  }
  msg.timestamp = rec.timestamp_ms > 0 ? rec.timestamp_ms : NowEpochMs();
  return msg;
}

wire::AssistantMessageWire MakeAssistantMessageWire(
    const pike::session::AssistantTurnRecord& rec,
    const pike::session::ReadModelBase& base) {
  wire::AssistantMessageWire msg;
  if (!rec.reasoning.empty() || !rec.reasoning_signature.empty()) {
    wire::ThinkingContentWire blk;
    blk.thinking = rec.reasoning;
    if (!rec.reasoning_signature.empty()) {
      blk.thinkingSignature = rec.reasoning_signature;
    }
    msg.content.emplace_back(std::move(blk));
  }
  if (!rec.text.empty() || !rec.text_signature.empty()) {
    wire::TextContentWire blk;
    blk.text = rec.text;
    if (!rec.text_signature.empty()) {
      blk.textSignature = rec.text_signature;
    }
    msg.content.emplace_back(std::move(blk));
  }
  for (const pike::session::ToolCallRecord& tc : rec.tool_calls) {
    msg.content.emplace_back(MakeToolCallBlockWire(tc));
  }
  msg.api = "pike-native";
  msg.provider =
      !rec.provider.empty()
          ? rec.provider
          : (!base.provider.empty() ? base.provider : std::string{"anthropic"});
  msg.model = !rec.model.empty() ? rec.model : base.model;
  if (!rec.thinking_level.empty()) {
    msg.thinkingLevel = rec.thinking_level;
  }
  msg.usage = MakeUsageWire(rec.usage);
  msg.stopReason =
      rec.stop_reason.empty() ? std::string{"stop"} : rec.stop_reason;
  if (!rec.error_message.empty()) {
    msg.errorMessage = rec.error_message;
  }
  msg.timestamp = rec.timestamp_ms > 0 ? rec.timestamp_ms : NowEpochMs();
  return msg;
}

std::vector<wire::UserContentBlockWire> MakeToolResultContentWire(
    const pike::session::ToolExecutionRecord& rec) {
  if (!rec.content_blocks.empty()) {
    return MakeContentBlocksWire(rec.content_blocks);
  }
  return {wire::TextContentWire{.text = rec.content}};
}

wire::ToolResultMessageWire MakeToolResultMessageWire(
    const pike::session::ToolExecutionRecord& rec) {
  wire::ToolResultMessageWire msg;
  msg.toolCallId = rec.tool_call_id;
  msg.toolName = rec.tool_name;
  msg.content = MakeToolResultContentWire(rec);
  msg.details = NormalizeDynamicJsonOrObject(rec.details_json);
  msg.isError = !rec.success;
  msg.timestamp = rec.timestamp_ms > 0 ? rec.timestamp_ms : NowEpochMs();
  return msg;
}

wire::BashExecutionMessageWire MakeBashMessageWire(
    const pike::session::UserBashRecord& rec) {
  wire::BashExecutionMessageWire msg;
  msg.command = rec.command;
  msg.output = rec.output;
  if (!rec.cancelled && rec.exit_code >= 0) {
    msg.exitCode = rec.exit_code;
  } else {
    msg.exitCode = nullptr;
  }
  msg.cancelled = rec.cancelled;
  msg.truncated = rec.truncated;
  if (!rec.full_output_path.empty()) {
    msg.fullOutputPath = rec.full_output_path;
  }
  if (rec.exclude_from_context) {
    msg.excludeFromContext = true;
  }
  msg.timestamp = rec.timestamp_ms > 0 ? rec.timestamp_ms : NowEpochMs();
  return msg;
}

wire::BranchSummaryMessageWire MakeBranchSummaryMessageWire(
    const pike::session::BranchSummaryRecord& rec) {
  wire::BranchSummaryMessageWire msg;
  msg.summary = rec.summary;
  if (rec.source_record_id.empty()) {
    msg.fromId = nullptr;
  } else {
    msg.fromId = rec.source_record_id;
  }
  msg.timestamp = NowEpochMs();
  return msg;
}

wire::CompactionSummaryMessageWire MakeCompactionSummaryMessageWire(
    const pike::session::CompactionBoundaryRecord& rec) {
  return wire::CompactionSummaryMessageWire{
      .summary = rec.summary,
      .tokensBefore = rec.tokens_before,
      .timestamp = NowEpochMs(),
  };
}

bool IsAgentMessageRecord(const pike::session::ConversationRecord& record) {
  return std::visit(
      [](const auto& rec) -> bool {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord> ||
                      std::is_same_v<T, pike::session::AssistantTurnRecord> ||
                      std::is_same_v<T, pike::session::ToolExecutionRecord> ||
                      std::is_same_v<T, pike::session::UserBashRecord> ||
                      std::is_same_v<T, pike::session::BranchSummaryRecord> ||
                      std::is_same_v<T,
                                     pike::session::CompactionBoundaryRecord>) {
          return true;
        } else if constexpr (
            std::is_same_v<T, pike::session::SessionGenesisRecord> ||
            std::is_same_v<T, pike::session::RuntimeContextDeltaRecord> ||
            std::is_same_v<T, pike::session::ModelChangeRecord> ||
            std::is_same_v<T, pike::session::ThinkingLevelChangeRecord> ||
            std::is_same_v<T, pike::session::UsageRecord> ||
            std::is_same_v<T, pike::session::LabelRecord> ||
            std::is_same_v<T, pike::session::SessionInfoRecord> ||
            std::is_same_v<T, pike::session::CheckpointRecord> ||
            std::is_same_v<T, pike::session::SubagentExecutionRecord>) {
          return false;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

std::optional<wire::AgentMessageWire> RecordToAgentMessageWire(
    const pike::session::ConversationRecord& record,
    const pike::session::ReadModelBase& base) {
  return std::visit(
      [&base](const auto& rec) -> std::optional<wire::AgentMessageWire> {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          return MakeUserMessageWire(rec);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::AssistantTurnRecord>) {
          return MakeAssistantMessageWire(rec, base);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          return MakeToolResultMessageWire(rec);
        } else if constexpr (std::is_same_v<T, pike::session::UserBashRecord>) {
          return MakeBashMessageWire(rec);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::BranchSummaryRecord>) {
          return MakeBranchSummaryMessageWire(rec);
        } else if constexpr (std::is_same_v<
                                 T, pike::session::CompactionBoundaryRecord>) {
          return MakeCompactionSummaryMessageWire(rec);
        } else if constexpr (
            std::is_same_v<T, pike::session::SessionGenesisRecord> ||
            std::is_same_v<T, pike::session::RuntimeContextDeltaRecord> ||
            std::is_same_v<T, pike::session::ModelChangeRecord> ||
            std::is_same_v<T, pike::session::ThinkingLevelChangeRecord> ||
            std::is_same_v<T, pike::session::UsageRecord> ||
            std::is_same_v<T, pike::session::LabelRecord> ||
            std::is_same_v<T, pike::session::SessionInfoRecord> ||
            std::is_same_v<T, pike::session::CheckpointRecord> ||
            std::is_same_v<T, pike::session::SubagentExecutionRecord>) {
          return std::nullopt;
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

}  // namespace

std::string SerializeSessionHeaderJson(
    const pike::session::ReadModelBase& base) {
  wire::SessionHeaderWire header;
  header.id = base.session_id;
  header.timestamp = base.session_timestamp;
  header.cwd = base.cwd;
  if (!base.parent_session.empty()) {
    header.parentSession = base.parent_session;
  }
  return wire::WriteWireJson(header);
}

wire::ModelWire BuildModelInfoWire(const pike::ai::ModelInfo& info,
                                   std::string_view fallback_provider) {
  wire::ModelWire model;
  model.id = info.id;
  model.name = info.name.empty() ? info.id : info.name;
  model.provider =
      !info.provider.empty() ? info.provider : std::string{fallback_provider};
  model.reasoning = info.SupportsReasoning();
  for (const pike::ai::InputModality mod : info.input_modalities) {
    model.input.emplace_back(pike::ai::InputModalityName(mod));
  }
  if (model.input.empty()) {
    model.input.emplace_back("text");
  }
  if (info.pricing.has_value()) {
    model.cost.input = info.pricing->input_per_million;
    model.cost.output = info.pricing->output_per_million;
    model.cost.cacheRead = info.pricing->cache_read_per_million;
    model.cost.cacheWrite = info.pricing->cache_write_per_million;
  }
  model.contextWindow = info.context_window;
  model.maxTokens = info.max_output_tokens;
  return model;
}

std::vector<wire::AgentMessageWire> BuildBranchMessagesWire(
    const pike::session::ReadModelBase& base) {
  std::vector<wire::AgentMessageWire> messages;
  for (const pike::session::ReadRecord* rec :
       pike::session::ActiveLineageRecords(base)) {
    if (auto msg = RecordToAgentMessageWire(rec->record, base);
        msg.has_value()) {
      messages.push_back(std::move(*msg));
    }
  }
  return messages;
}

std::size_t CountBranchMessages(const pike::session::ReadModelBase& base) {
  std::size_t count = 0;
  for (const pike::session::ReadRecord* rec :
       pike::session::ActiveLineageRecords(base)) {
    if (IsAgentMessageRecord(rec->record)) {
      ++count;
    }
  }
  return count;
}

wire::SessionStatsWire BuildSessionStatsWire(
    const pike::session::ReadModelBase& base,
    const std::optional<pike::ai::ModelInfo>& model_info) {
  const pike::session::SessionStats c =
      pike::session::ComputeSessionStats(base, model_info);

  wire::SessionStatsWire stats;
  if (!base.session_file.empty()) {
    stats.sessionFile = base.session_file;
  }
  stats.sessionId = base.session_id;
  stats.userMessages = c.user_messages;
  stats.assistantMessages = c.assistant_messages;
  stats.toolCalls = c.tool_calls;
  stats.toolResults = c.tool_results;
  stats.totalMessages = c.total_messages;
  stats.tokens = wire::TokenStatsWire{
      .input = c.input_tokens,
      .output = c.output_tokens,
      .cacheRead = c.cache_read_tokens,
      .cacheWrite = c.cache_write_tokens,
      .total = c.total_tokens,
  };
  stats.cost = c.total_cost_usd;

  if (c.context_window > 0) {
    wire::ContextUsageWire ctx;
    ctx.contextWindow = c.context_window;
    if (c.context_tokens.has_value()) {
      ctx.tokens = *c.context_tokens;
      ctx.percent = (static_cast<double>(*c.context_tokens) /
                     static_cast<double>(c.context_window)) *
                    100.0;
    }
    stats.contextUsage = std::move(ctx);
  }

  return stats;
}

std::vector<wire::ForkMessageWire> BuildForkMessagesWire(
    const pike::session::ReadModelBase& base) {
  std::vector<wire::ForkMessageWire> messages;
  for (const pike::session::ForkableUserMessage& msg :
       pike::session::ListForkableUserMessages(base)) {
    messages.push_back(wire::ForkMessageWire{
        .entryId = msg.entry_id,
        .text = msg.text,
    });
  }
  return messages;
}

std::vector<wire::RpcSlashCommandWire> BuildCommandsWire(
    const pike::session::ReadModelBase& base) {
  std::vector<wire::RpcSlashCommandWire> commands;
  for (const pike::session::ResourceCommand& rc :
       pike::session::ListResourceCommands(base)) {
    wire::RpcSlashCommandWire cmd;
    cmd.name = rc.name;
    if (!rc.description.empty()) {
      cmd.description = rc.description;
    }
    cmd.source = rc.source == pike::session::ResourceCommandSource::kSkill
                     ? std::string{"skill"}
                     : std::string{"prompt"};
    cmd.sourceInfo.path = rc.file_path;
    commands.push_back(std::move(cmd));
  }
  return commands;
}

wire::BashResultWire BuildBashResultWire(
    const pike::session::UserBashRecord& record) {
  wire::BashResultWire result;
  result.output = record.output;
  if (!record.cancelled && record.exit_code >= 0) {
    result.exitCode = record.exit_code;
  } else {
    result.exitCode = nullptr;
  }
  result.cancelled = record.cancelled;
  result.truncated = record.truncated;
  if (!record.full_output_path.empty()) {
    result.fullOutputPath = record.full_output_path;
  }
  return result;
}

wire::CompactionResultWire BuildCompactionResultWire(
    const pike::session::CompactionFinished& finished) {
  wire::CompactionResultWire result;
  result.summary = finished.summary;
  result.firstKeptEntryId = finished.first_kept_record_id;
  result.tokensBefore = finished.tokens_before;
  result.estimatedTokensAfter = finished.estimated_tokens_after;
  if (finished.usage.has_value()) {
    result.usage = MakeUsageWire(finished.usage);
  }
  result.details = NormalizeDynamicJsonOrObject(finished.details_json);
  return result;
}

pike::Result<wire::RpcEntriesDataWire> BuildEntriesWire(
    const pike::session::ReadModelBase& base,
    const std::optional<std::string>& since) {
  std::size_t start_index = 0;
  if (since.has_value()) {
    bool found = false;
    for (std::size_t i = 0; i < base.records.size(); ++i) {
      if (base.records[i].id == *since) {
        start_index = i + 1;
        found = true;
        break;
      }
    }
    if (!found) {
      return pike::Fail(pike::ErrorCode::kInvalidArgument,
                        "Entry not found: " + *since);
    }
  }
  wire::RpcEntriesDataWire data;
  if (!base.active_cursor.empty()) {
    data.leafId = base.active_cursor;
  }
  if (start_index < base.records.size()) {
    data.entries.reserve(base.records.size() - start_index);
    for (std::size_t i = start_index; i < base.records.size(); ++i) {
      std::string line =
          pike::session::SerializeReadRecordJson(base.records[i]);
      if (!line.empty()) {
        data.entries.emplace_back(std::move(line));
      }
    }
  }
  return data;
}

wire::RpcTreeDataWire BuildTreeWire(const pike::session::ReadModelBase& base) {
  wire::RpcTreeDataWire data;
  if (!base.active_cursor.empty()) {
    data.leafId = base.active_cursor;
  }
  const std::size_t count = base.records.size();
  if (count == 0) {
    return data;
  }

  std::unordered_map<std::string_view, std::size_t> index_by_id;
  index_by_id.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    index_by_id.emplace(base.records[i].id, i);
  }

  std::unordered_map<std::string_view, const pike::session::ReadLabel*>
      label_by_id;
  label_by_id.reserve(base.labels.size());
  for (const pike::session::ReadLabel& lbl : base.labels) {
    if (!lbl.label.empty()) {
      label_by_id.emplace(lbl.target_id, &lbl);
    }
  }

  std::vector<std::size_t> root_indices;
  std::vector<std::vector<std::size_t>> children_by_parent(count);
  for (std::size_t i = 0; i < count; ++i) {
    const pike::session::ReadRecord& rec = base.records[i];
    if (rec.parent_id.empty() || rec.parent_id == rec.id) {
      root_indices.push_back(i);
      continue;
    }
    const auto it = index_by_id.find(rec.parent_id);
    if (it == index_by_id.end()) {
      root_indices.push_back(i);
    } else {
      children_by_parent[it->second].push_back(i);
    }
  }

  for (std::vector<std::size_t>& kids : children_by_parent) {
    if (kids.size() > 1) {
      std::stable_sort(
          kids.begin(), kids.end(), [&](std::size_t a, std::size_t b) {
            return base.records[a].timestamp < base.records[b].timestamp;
          });
    }
  }

  struct StackFrame {
    std::size_t idx{0};
    bool expanded{false};
  };
  std::vector<bool> visited(count, false);
  std::vector<std::vector<std::size_t>> chosen_children(count);
  std::vector<glz::raw_json> built_nodes(count);
  std::vector<std::size_t> final_roots;
  std::vector<StackFrame> stack;

  auto build_from_root = [&](std::size_t root_idx) {
    if (visited[root_idx]) {
      return;
    }
    visited[root_idx] = true;
    final_roots.push_back(root_idx);
    stack.push_back(StackFrame{.idx = root_idx, .expanded = false});
    while (!stack.empty()) {
      const StackFrame frame = stack.back();
      stack.pop_back();
      if (!frame.expanded) {
        stack.push_back(StackFrame{.idx = frame.idx, .expanded = true});
        std::vector<std::size_t>& kids = chosen_children[frame.idx];
        for (const std::size_t kid : children_by_parent[frame.idx]) {
          if (!visited[kid]) {
            visited[kid] = true;
            kids.push_back(kid);
            stack.push_back(StackFrame{.idx = kid, .expanded = false});
          }
        }
        continue;
      }

      const pike::session::ReadRecord& rec = base.records[frame.idx];
      wire::RpcTreeNodeWire node;
      std::string serialized = pike::session::SerializeReadRecordJson(rec);
      node.entry = glz::raw_json{serialized.empty() ? std::string{"{}"}
                                                    : std::move(serialized)};
      if (const auto lbl_it = label_by_id.find(rec.id);
          lbl_it != label_by_id.end()) {
        node.label = lbl_it->second->label;
        if (!lbl_it->second->timestamp.empty()) {
          node.labelTimestamp = lbl_it->second->timestamp;
        }
      }
      const std::vector<std::size_t>& kids = chosen_children[frame.idx];
      node.children.reserve(kids.size());
      for (const std::size_t kid : kids) {
        node.children.push_back(std::move(built_nodes[kid]));
      }
      built_nodes[frame.idx] = glz::raw_json{wire::WriteWireJson(node)};
    }
  };

  for (const std::size_t root_idx : root_indices) {
    build_from_root(root_idx);
  }
  for (std::size_t i = 0; i < count; ++i) {
    if (!visited[i]) {
      build_from_root(i);
    }
  }

  data.tree.reserve(final_roots.size());
  for (const std::size_t root_idx : final_roots) {
    data.tree.push_back(std::move(built_nodes[root_idx]));
  }
  return data;
}

struct JsonEventProjector::Impl {
  enum class OpenBlock : std::uint8_t {
    kNone = 0,
    kThinking,
    kText,
  };

  struct TrackedTool {
    std::string tool_name{};
    std::string args_json{};
  };

  pike::session::ReadModelBase base{};
  bool run_active{false};
  bool turn_open{false};
  bool assistant_started{false};
  OpenBlock open_block{OpenBlock::kNone};
  int content_index{-1};
  std::string current_thinking{};
  std::string current_text{};

  std::optional<wire::AgentMessageWire> pending_assistant{};
  std::size_t expected_tool_calls{0};
  std::vector<wire::ToolResultMessageWire> pending_tool_results{};
  std::vector<wire::AgentMessageWire> run_messages{};
  std::unordered_map<std::string, TrackedTool> active_tools{};

  bool in_retry{false};
  std::uint32_t retry_attempt{0};

  template <typename EventWireT>
  static void Emit(std::vector<std::string>& out, const EventWireT& event) {
    out.push_back(wire::WriteWireJson(event));
  }

  void EmitMessageStartEnd(std::vector<std::string>& out,
                           wire::AgentMessageWire msg) {
    Emit(out, wire::MessageStartEventWire{.message = msg});
    Emit(out, wire::MessageEndEventWire{.message = std::move(msg)});
  }

  void EnsureTurnOpen(std::vector<std::string>& out) {
    if (!turn_open) {
      turn_open = true;
      Emit(out, wire::TurnStartEventWire{});
    }
  }

  void EnsureAssistantStarted(std::vector<std::string>& out) {
    EnsureTurnOpen(out);
    if (assistant_started) {
      return;
    }
    assistant_started = true;
    open_block = OpenBlock::kNone;
    content_index = -1;
    current_thinking.clear();
    current_text.clear();

    wire::AssistantMessageWire msg;
    msg.provider =
        base.provider.empty() ? std::string{"gateway"} : base.provider;
    msg.model = base.model;
    if (!base.thinking_level.empty()) {
      msg.thinkingLevel = base.thinking_level;
    }
    msg.usage = MakeUsageWire(std::nullopt);
    msg.timestamp = NowEpochMs();

    Emit(out, wire::MessageStartEventWire{.message = std::move(msg)});
  }

  void EmitMessageUpdate(
      std::vector<std::string>& out,
      wire::AssistantMessageEventWire assistant_event,
      const std::optional<pike::ai::TokenUsage>& usage = std::nullopt) {
    Emit(out, wire::MessageUpdateEventWire{
                  .usage = MakeUsageWire(usage),
                  .assistantMessageEvent = std::move(assistant_event),
              });
  }

  void CloseOpenBlock(
      std::vector<std::string>& out,
      const std::optional<pike::ai::TokenUsage>& usage = std::nullopt) {
    if (open_block == OpenBlock::kThinking) {
      EmitMessageUpdate(out,
                        wire::ThinkingEndEventWire{
                            .contentIndex = content_index,
                            .content = current_thinking,
                        },
                        usage);
      current_thinking.clear();
      open_block = OpenBlock::kNone;
    } else if (open_block == OpenBlock::kText) {
      EmitMessageUpdate(out,
                        wire::TextEndEventWire{
                            .contentIndex = content_index,
                            .content = current_text,
                        },
                        usage);
      current_text.clear();
      open_block = OpenBlock::kNone;
    }
  }

  void EmitTurnEnd(std::vector<std::string>& out,
                   wire::AgentMessageWire message,
                   std::vector<wire::ToolResultMessageWire> tool_results) {
    Emit(out, wire::TurnEndEventWire{
                  .message = std::move(message),
                  .toolResults = std::move(tool_results),
              });
    turn_open = false;
    pending_assistant.reset();
    expected_tool_calls = 0;
    pending_tool_results.clear();
  }

  void HandleAssistantRecord(
      const pike::session::AssistantTurnRecord& assistant,
      std::vector<std::string>& out) {
    if (in_retry && assistant.stop_reason != "error" &&
        assistant.stop_reason != "aborted") {
      Emit(out, wire::AutoRetryEndEventWire{
                    .success = true,
                    .attempt = retry_attempt,
                });
      in_retry = false;
    }

    EnsureAssistantStarted(out);
    CloseOpenBlock(out, assistant.usage);

    for (const pike::session::ToolCallRecord& tc : assistant.tool_calls) {
      ++content_index;
      EmitMessageUpdate(out,
                        wire::ToolCallStartEventWire{
                            .contentIndex = content_index,
                            .id = tc.id,
                            .toolName = tc.name,
                        },
                        assistant.usage);
      EmitMessageUpdate(out,
                        wire::ToolCallEndEventWire{
                            .contentIndex = content_index,
                            .toolCall = MakeToolCallBlockWire(tc),
                        },
                        assistant.usage);
    }

    wire::AgentMessageWire msg = MakeAssistantMessageWire(assistant, base);
    if (run_active) {
      run_messages.push_back(msg);
    }
    Emit(out, wire::MessageEndEventWire{.message = msg});

    assistant_started = false;
    open_block = OpenBlock::kNone;
    content_index = -1;
    current_thinking.clear();
    current_text.clear();

    if (assistant.tool_calls.empty()) {
      EmitTurnEnd(out, std::move(msg), {});
    } else {
      pending_assistant = std::move(msg);
      expected_tool_calls = assistant.tool_calls.size();
      pending_tool_results.clear();
    }
  }

  void HandleRecordAppended(const pike::session::RecordAppended& payload,
                            std::vector<std::string>& out) {
    if (const auto* user =
            std::get_if<pike::session::UserPromptRecord>(&payload.record)) {
      if (run_active) {
        EnsureTurnOpen(out);
      }
      wire::AgentMessageWire msg = MakeUserMessageWire(*user);
      if (run_active) {
        run_messages.push_back(msg);
      }
      EmitMessageStartEnd(out, std::move(msg));
      return;
    }

    if (const auto* assistant =
            std::get_if<pike::session::AssistantTurnRecord>(&payload.record)) {
      HandleAssistantRecord(*assistant, out);
      return;
    }

    if (const auto* bash =
            std::get_if<pike::session::UserBashRecord>(&payload.record)) {
      EmitMessageStartEnd(out, MakeBashMessageWire(*bash));
      return;
    }

    if (const auto* info =
            std::get_if<pike::session::SessionInfoRecord>(&payload.record)) {
      wire::SessionInfoChangedEventWire ev;
      if (info->name.has_value() && !info->name->empty()) {
        ev.name = *info->name;
      } else {
        ev.name = nullptr;
      }
      Emit(out, ev);
      return;
    }

    if (const auto* tc = std::get_if<pike::session::ThinkingLevelChangeRecord>(
            &payload.record)) {
      Emit(out, wire::ThinkingLevelChangedEventWire{
                    .level = tc->thinking_level,
                });
      return;
    }

    if (const auto* bs =
            std::get_if<pike::session::BranchSummaryRecord>(&payload.record)) {
      EmitMessageStartEnd(out, MakeBranchSummaryMessageWire(*bs));
      return;
    }
  }

  void HandlePromptAdmitted(std::vector<std::string>& out) {
    run_active = true;
    turn_open = false;
    assistant_started = false;
    open_block = OpenBlock::kNone;
    content_index = -1;
    current_thinking.clear();
    current_text.clear();
    pending_assistant.reset();
    expected_tool_calls = 0;
    pending_tool_results.clear();
    run_messages.clear();
    active_tools.clear();
    in_retry = false;
    retry_attempt = 0;

    Emit(out, wire::AgentStartEventWire{});
  }

  void HandleQueuedPromptsChanged(
      const pike::session::QueuedPromptsChanged& payload,
      std::vector<std::string>& out) {
    wire::QueueUpdateEventWire ev;
    for (const pike::session::QueuedPrompt& qp : payload.prompts) {
      if (qp.delivery == pike::session::PromptDelivery::kSteer) {
        ev.steering.push_back(qp.text);
      } else {
        ev.followUp.push_back(qp.text);
      }
    }
    Emit(out, ev);
  }

  void HandleReasoningDelta(
      const pike::session::AssistantReasoningDelta& payload,
      std::vector<std::string>& out) {
    EnsureAssistantStarted(out);
    if (open_block != OpenBlock::kThinking) {
      CloseOpenBlock(out);
      open_block = OpenBlock::kThinking;
      ++content_index;
      EmitMessageUpdate(
          out, wire::ThinkingStartEventWire{.contentIndex = content_index});
    }
    current_thinking += payload.text;
    EmitMessageUpdate(out, wire::ThinkingDeltaEventWire{
                               .contentIndex = content_index,
                               .delta = payload.text,
                           });
  }

  void HandleTextDelta(const pike::session::AssistantTextDelta& payload,
                       std::vector<std::string>& out) {
    EnsureAssistantStarted(out);
    if (open_block != OpenBlock::kText) {
      CloseOpenBlock(out);
      open_block = OpenBlock::kText;
      ++content_index;
      EmitMessageUpdate(
          out, wire::TextStartEventWire{.contentIndex = content_index});
    }
    current_text += payload.text;
    EmitMessageUpdate(out, wire::TextDeltaEventWire{
                               .contentIndex = content_index,
                               .delta = payload.text,
                           });
  }

  void HandleToolStarted(const pike::session::ToolStarted& payload,
                         std::vector<std::string>& out) {
    active_tools[payload.tool.tool_call_id] = TrackedTool{
        .tool_name = payload.tool.tool_name,
        .args_json = payload.tool.arguments_json,
    };
    Emit(out,
         wire::ToolExecutionStartEventWire{
             .toolCallId = payload.tool.tool_call_id,
             .toolName = payload.tool.tool_name,
             .args = NormalizeDynamicJsonOrObject(payload.tool.arguments_json),
         });
  }

  void HandleToolOutputDelta(const pike::session::ToolOutputDelta& payload,
                             std::vector<std::string>& out) {
    const auto it = active_tools.find(payload.tool_call_id);
    Emit(out,
         wire::ToolExecutionUpdateEventWire{
             .toolCallId = payload.tool_call_id,
             .toolName = it != active_tools.end() ? it->second.tool_name
                                                  : std::string{},
             .args = it != active_tools.end()
                         ? NormalizeDynamicJsonOrObject(it->second.args_json)
                         : glz::raw_json{"{}"},
             .partialResult =
                 wire::ToolExecutionPayloadWire{
                     .content = {wire::TextContentWire{.text = payload.text}},
                     .details = glz::raw_json{"{}"},
                 },
         });
  }

  void HandleToolCompleted(const pike::session::ToolCompleted& payload,
                           std::vector<std::string>& out) {
    active_tools.erase(payload.tool_call_id);
    const auto* tool =
        std::get_if<pike::session::ToolExecutionRecord>(&payload.record);
    if (tool == nullptr) {
      return;
    }

    Emit(out, wire::ToolExecutionEndEventWire{
                  .toolCallId = tool->tool_call_id,
                  .toolName = tool->tool_name,
                  .result =
                      wire::ToolExecutionPayloadWire{
                          .content = MakeToolResultContentWire(*tool),
                          .details =
                              NormalizeDynamicJsonOrObject(tool->details_json),
                      },
                  .isError = !tool->success,
              });

    wire::ToolResultMessageWire tr_msg = MakeToolResultMessageWire(*tool);
    if (run_active) {
      run_messages.emplace_back(tr_msg);
    }
    EmitMessageStartEnd(out, tr_msg);

    if (pending_assistant.has_value()) {
      pending_tool_results.push_back(std::move(tr_msg));
      if (pending_tool_results.size() >= expected_tool_calls) {
        EmitTurnEnd(out, std::move(*pending_assistant),
                    std::move(pending_tool_results));
      }
    }
  }

  void HandleRecoveryRetryScheduled(
      const pike::session::RecoveryRetryScheduled& payload,
      std::vector<std::string>& out) {
    in_retry = true;
    retry_attempt = payload.attempt;
    Emit(out, wire::AutoRetryStartEventWire{
                  .attempt = payload.attempt,
                  .maxAttempts = payload.budget,
                  .delayMs = payload.delay_ms,
                  .errorMessage = payload.error_code,
              });
  }

  void HandleCompactionStarted(const pike::session::CompactionStarted& payload,
                               std::vector<std::string>& out) {
    Emit(out, wire::CompactionStartEventWire{
                  .reason = payload.reason.empty() ? std::string{"overflow"}
                                                   : payload.reason,
              });
  }

  void HandleCompactionFinished(
      const pike::session::CompactionFinished& payload,
      std::vector<std::string>& out) {
    wire::CompactionEndEventWire ev;
    ev.reason = payload.reason.empty() ? std::string{"manual"} : payload.reason;
    if (payload.success) {
      ev.result = BuildCompactionResultWire(payload);
    } else {
      ev.result = nullptr;
    }
    ev.aborted = payload.aborted;
    ev.willRetry = payload.will_retry;
    if (!payload.error_message.empty()) {
      ev.errorMessage = payload.error_message;
    }
    Emit(out, ev);
  }

  void HandleSettingsChanged(
      const pike::session::SessionSettingsChanged& payload,
      std::vector<std::string>& out) {
    if (payload.thinking_level.has_value()) {
      Emit(out, wire::ThinkingLevelChangedEventWire{
                    .level = *payload.thinking_level,
                });
    }
  }

  void HandleRunFinished(const pike::session::RunFinished& payload,
                         std::vector<std::string>& out) {
    if (in_retry) {
      wire::AutoRetryEndEventWire re;
      re.success = payload.outcome == pike::session::RunOutcome::kCompleted;
      re.attempt = retry_attempt;
      if (payload.outcome != pike::session::RunOutcome::kCompleted &&
          !payload.error_message.empty()) {
        re.finalError = payload.error_message;
      }
      Emit(out, re);
      in_retry = false;
    }
    if (turn_open && pending_assistant.has_value()) {
      EmitTurnEnd(out, std::move(*pending_assistant),
                  std::move(pending_tool_results));
    }

    Emit(out, wire::AgentEndEventWire{
                  .messages = run_messages,
                  .willRetry = false,
              });
    Emit(out,
         wire::AgentSettledEventWire{
             .aborted = payload.outcome == pike::session::RunOutcome::kAborted,
         });

    run_active = false;
    turn_open = false;
    assistant_started = false;
    open_block = OpenBlock::kNone;
    content_index = -1;
    active_tools.clear();
  }

  std::vector<std::string> OnEvent(const pike::session::ReadModelEvent& event) {
    std::vector<std::string> out;
    if (const auto* snap = std::get_if<pike::session::ReadModelBase>(&event)) {
      base = *snap;
      return out;
    }

    const auto& patch = std::get<pike::session::ReadModelPatch>(event);
    pike::session::ApplyReadModelPatchInPlace(base, patch);

    std::visit(
        [&](const auto& payload) {
          using T = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<T, pike::session::PromptAdmitted>) {
            HandlePromptAdmitted(out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::QueuedPromptsChanged>) {
            HandleQueuedPromptsChanged(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::AssistantReasoningDelta>) {
            HandleReasoningDelta(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::AssistantTextDelta>) {
            HandleTextDelta(payload, out);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::RecordAppended>) {
            HandleRecordAppended(payload, out);
          } else if constexpr (std::is_same_v<T, pike::session::ToolStarted>) {
            HandleToolStarted(payload, out);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::ToolOutputDelta>) {
            HandleToolOutputDelta(payload, out);
          } else if constexpr (std::is_same_v<T,
                                              pike::session::ToolCompleted>) {
            HandleToolCompleted(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::UserBashOutputDelta>) {
            Emit(out, wire::BashExecutionUpdateEventWire{
                          .id = payload.request_id,
                          .delta = payload.text,
                      });
          } else if constexpr (std::is_same_v<
                                   T, pike::session::RecoveryRetryScheduled>) {
            HandleRecoveryRetryScheduled(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::CompactionStarted>) {
            HandleCompactionStarted(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::CompactionFinished>) {
            HandleCompactionFinished(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::SessionSettingsChanged>) {
            HandleSettingsChanged(payload, out);
          } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
            HandleRunFinished(payload, out);
          } else if constexpr (std::is_same_v<
                                   T, pike::session::ApprovalRequested>) {
            Emit(out,
                 wire::ApprovalRequestedEventWire{
                     .approval =
                         wire::PendingApprovalWire{
                             .approvalId = payload.approval.approval_id,
                             .toolCallId = payload.approval.tool_call_id,
                             .toolName = payload.approval.tool_name,
                             .summary = payload.approval.summary,
                             .riskCategory = payload.approval.risk_category,
                             .reason = payload.approval.reason,
                         },
                 });
          } else if constexpr (std::is_same_v<
                                   T, pike::session::ApprovalResolved>) {
            std::string dec = "approve_once";
            if (payload.decision ==
                pike::session::ApprovalDecision::kApproveForSession) {
              dec = "approve_session";
            } else if (payload.decision ==
                       pike::session::ApprovalDecision::kReject) {
              dec = "reject";
            }
            Emit(out, wire::ApprovalResolvedEventWire{
                          .approvalId = payload.approval_id,
                          .decision = std::move(dec),
                      });
          } else if constexpr (
              std::is_same_v<T, pike::session::ToolPhaseChanged> ||
              std::is_same_v<T, pike::session::BranchSwitched> ||
              std::is_same_v<T, pike::session::InterruptRequested> ||
              std::is_same_v<T, pike::session::RecoveryRetryCountdown> ||
              std::is_same_v<T, pike::session::RecoveryRetryStarted> ||
              std::is_same_v<T, pike::session::SessionReplaced> ||
              std::is_same_v<T, pike::session::SessionExported> ||
              std::is_same_v<T, pike::session::ResourcesReloaded> ||
              std::is_same_v<T, pike::session::McpStateUpdated> ||
              std::is_same_v<T, pike::session::BackgroundProcessesUpdated> ||
              std::is_same_v<T, pike::session::WorkspaceRestored> ||
              std::is_same_v<T, pike::session::SessionClosed>) {
            // ReadModel state updated; no pi wire event emitted.
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled read model patch");
          }
        },
        patch.payload);

    return out;
  }
};

JsonEventProjector::JsonEventProjector() : impl_(std::make_unique<Impl>()) {}
JsonEventProjector::~JsonEventProjector() = default;
JsonEventProjector::JsonEventProjector(JsonEventProjector&&) noexcept = default;
JsonEventProjector& JsonEventProjector::operator=(
    JsonEventProjector&&) noexcept = default;

std::vector<std::string> JsonEventProjector::OnEvent(
    const pike::session::ReadModelEvent& event) {
  return impl_->OnEvent(event);
}

const pike::session::ReadModelBase& JsonEventProjector::State() const noexcept {
  return impl_->base;
}

}  // namespace pike::cli
