#include "SqliteRecordCodec.hpp"

#include "GeneratedId.hpp"
#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::session {

// ---- Declarative glaze Wire Structs for ConversationRecord & JSONL v1 -------
// Named namespace so glaze template reflection has external linkage under
// Clang.
namespace session_store_wire {

struct ToolSchemaWire {
  std::string name{};
  std::string description{};
  std::string parameters_json{};
};

struct ContentBlockWire {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<std::string> signature{};
  std::optional<std::string> mime_type{};
  std::optional<std::string> data{};
};

struct ToolCallWire {
  std::string id{};
  std::string name{};
  std::string arguments{};
  std::optional<std::string> thought_signature{};
  std::optional<std::string> tool_namespace{};
};

struct UsageCostWire {
  double input{0.0};
  double output{0.0};
  double cache_read{0.0};
  double cache_write{0.0};
  double total{0.0};
  bool total_from_provider{false};
};

struct TokenUsageWire {
  std::int64_t input{0};
  std::int64_t output{0};
  std::optional<std::int64_t> reasoning{};
  std::int64_t cache_read{0};
  std::int64_t cache_write{0};
  std::optional<std::int64_t> cache_write_1h{};
  std::int64_t total_tokens{0};
  std::optional<UsageCostWire> cost{};
};

struct SessionGenesisWire {
  std::string frozen_system_prompt{};
  std::vector<ToolSchemaWire> frozen_tools{};
  std::int64_t timestamp_ms{0};
};

struct RuntimeContextDeltaWire {
  std::string kind{};
  std::string content{};
  std::vector<ToolSchemaWire> added_tools{};
  std::int64_t timestamp_ms{0};
};

struct UserPromptWire {
  std::string text{};
  std::vector<ContentBlockWire> content_blocks{};
  std::int64_t timestamp_ms{0};
};

struct AssistantTurnWire {
  std::string text{};
  std::string text_signature{};
  std::string reasoning{};
  std::string reasoning_signature{};
  std::vector<ToolCallWire> tool_calls{};
  std::string provider{};
  std::string model{};
  std::string thinking_level{};
  std::optional<TokenUsageWire> usage{};
  std::string stop_reason{"stop"};
  std::string error_message{};
  std::int64_t timestamp_ms{0};
};

struct ToolExecutionWire {
  std::string tool_call_id{};
  std::string tool_name{};
  std::string arguments_json{};
  bool success{true};
  std::string content{};
  std::vector<ContentBlockWire> content_blocks{};
  std::string error_code{};
  std::string error_message{};
  std::string details_json{};
  std::string spilled_output_path{};
  std::size_t raw_byte_size{0};
  std::int64_t timestamp_ms{0};
};

struct UserBashWire {
  std::string command{};
  std::string output{};
  std::int32_t exit_code{0};
  bool success{true};
  bool cancelled{false};
  bool truncated{false};
  std::string full_output_path{};
  bool exclude_from_context{false};
  std::int64_t timestamp_ms{0};
};

struct ModelChangeWire {
  std::string provider{};
  std::string model_id{};
};

struct ThinkingLevelChangeWire {
  std::string thinking_level{};
};

struct UsageRecordWire {
  std::string kind{};
  std::string provider{};
  std::string model{};
  TokenUsageWire usage{};
  std::string note{};
};

struct BranchSummaryWire {
  std::string summary{};
  std::string source_branch_id{};
  std::string source_record_id{};
  std::string details_json{};
  std::optional<TokenUsageWire> usage{};
  bool from_hook{false};
};

struct CompactionBoundaryWire {
  std::string summary{};
  std::size_t compacted_record_count{0};
  std::string first_kept_record_id{};
  std::size_t kept_record_count{0};
  std::int64_t tokens_before{0};
  std::optional<TokenUsageWire> usage{};
  std::string details_json{};
  bool from_hook{false};
};

struct LabelWire {
  std::string target_id{};
  std::optional<std::string> label{};
};

struct SessionInfoWire {
  std::optional<std::string> name{};
};

struct CheckpointWire {
  std::string git_tree_sha{};
  std::string label{};
  std::int64_t timestamp_ms{0};
};

struct SubagentExecutionWire {
  std::string child_session_id{};
  std::string agent_role{};
  std::string task_summary{};
  std::string result_summary{};
  bool success{true};
  std::int64_t timestamp_ms{0};
};

struct JsonlHeaderWire {
  std::string type{"pike_session_v1"};
  int version{1};
  std::string id{};
  std::string parent_session{};
  std::string cwd{};
  std::string name{};
  std::string active_cursor_id{};
  std::string timestamp{};
};

struct JsonlEntryEnvelopeWire {
  std::string type{"record"};
  std::string id{};
  std::string parent_id{};
  std::int64_t seq{0};
  std::string kind{};
  std::string timestamp{};
  glz::raw_json payload{};
};

}  // namespace session_store_wire

namespace {

using namespace session_store_wire;
namespace fs = std::filesystem;

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};

std::string ExtractSessionIdOnly(std::string_view id_or_locator) {
  if (const auto split = SplitSessionLocator(id_or_locator);
      split.has_value()) {
    return split->second;
  }
  return std::string{id_or_locator};
}

std::vector<ToolSchemaWire> ToWireTools(
    const std::vector<pike::ai::ToolSchema>& tools) {
  std::vector<ToolSchemaWire> out;
  out.reserve(tools.size());
  for (const auto& t : tools) {
    out.push_back({.name = t.name,
                   .description = t.description,
                   .parameters_json = t.parameters_json});
  }
  return out;
}

std::vector<pike::ai::ToolSchema> FromWireTools(
    const std::vector<ToolSchemaWire>& tools) {
  std::vector<pike::ai::ToolSchema> out;
  out.reserve(tools.size());
  for (const auto& t : tools) {
    out.push_back({.name = t.name,
                   .description = t.description,
                   .parameters_json = t.parameters_json});
  }
  return out;
}

std::vector<ContentBlockWire> ToWireContentBlocks(
    const std::vector<pike::ai::ContentBlock>& blocks) {
  std::vector<ContentBlockWire> out;
  out.reserve(blocks.size());
  for (const auto& b : blocks) {
    std::visit(
        [&out](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            ContentBlockWire w{.type = "text", .text = item.text};
            if (!item.signature.empty()) {
              w.signature = item.signature;
            }
            out.push_back(std::move(w));
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            out.push_back(ContentBlockWire{
                .type = "image",
                .mime_type = item.mime_type,
                .data = item.data,
            });
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled content block");
          }
        },
        b);
  }
  return out;
}

std::vector<pike::ai::ContentBlock> FromWireContentBlocks(
    const std::vector<ContentBlockWire>& blocks) {
  std::vector<pike::ai::ContentBlock> out;
  out.reserve(blocks.size());
  for (const auto& w : blocks) {
    if (w.type == "image") {
      out.push_back(pike::ai::ImageBlock{
          .data = w.data.value_or(""),
          .mime_type = w.mime_type.value_or("image/png"),
      });
    } else {
      out.push_back(pike::ai::TextBlock{
          .text = w.text.value_or(""),
          .signature = w.signature.value_or(""),
      });
    }
  }
  return out;
}

TokenUsageWire ToWireUsage(const pike::ai::TokenUsage& u) {
  TokenUsageWire w{
      .input = u.input,
      .output = u.output,
      .reasoning = u.reasoning,
      .cache_read = u.cache_read,
      .cache_write = u.cache_write,
      .cache_write_1h = u.cache_write_1h,
      .total_tokens = u.total_tokens,
  };
  if (u.cost.has_value()) {
    w.cost = UsageCostWire{
        .input = u.cost->input,
        .output = u.cost->output,
        .cache_read = u.cost->cache_read,
        .cache_write = u.cost->cache_write,
        .total = u.cost->total,
        .total_from_provider = u.cost->total_from_provider,
    };
  }
  return w;
}

pike::ai::TokenUsage FromWireUsage(const TokenUsageWire& w) {
  pike::ai::TokenUsage u{
      .input = w.input,
      .output = w.output,
      .cache_read = w.cache_read,
      .cache_write = w.cache_write,
      .cache_write_1h = w.cache_write_1h,
      .reasoning = w.reasoning,
      .total_tokens = w.total_tokens,
  };
  if (w.cost.has_value()) {
    u.cost = pike::ai::TokenCost{
        .input = w.cost->input,
        .output = w.cost->output,
        .cache_read = w.cost->cache_read,
        .cache_write = w.cost->cache_write,
        .total = w.cost->total,
        .total_from_provider = w.cost->total_from_provider,
    };
  }
  return u;
}

template <typename W>
std::string WriteWireJson(const W& wire) {
  std::string out;
  (void)glz::write_json(wire, out);
  return out;
}

template <typename W>
Result<W> ParseWire(std::string_view json) {
  W w{};
  if (const auto ec = glz::read<kReadOpts>(w, json); ec) {
    return Fail(ErrorCode::kParseError, "Malformed session record JSON: " +
                                            glz::format_error(ec, json));
  }
  return w;
}

}  // namespace

namespace detail {

std::string EncodeRecordPayloadJson(const ConversationRecord& record) {
  return std::visit(
      [](const auto& rec) -> std::string {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, SessionGenesisRecord>) {
          return WriteWireJson(SessionGenesisWire{
              .frozen_system_prompt = rec.frozen_system_prompt,
              .frozen_tools = ToWireTools(rec.frozen_tools),
              .timestamp_ms = rec.timestamp_ms,
          });
        } else if constexpr (std::is_same_v<T, RuntimeContextDeltaRecord>) {
          return WriteWireJson(RuntimeContextDeltaWire{
              .kind = rec.kind,
              .content = rec.content,
              .added_tools = ToWireTools(rec.added_tools),
              .timestamp_ms = rec.timestamp_ms,
          });
        } else if constexpr (std::is_same_v<T, UserPromptRecord>) {
          return WriteWireJson(UserPromptWire{
              .text = rec.text,
              .content_blocks = ToWireContentBlocks(rec.content_blocks),
              .timestamp_ms = rec.timestamp_ms,
          });
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          AssistantTurnWire w{
              .text = rec.text,
              .text_signature = rec.text_signature,
              .reasoning = rec.reasoning,
              .reasoning_signature = rec.reasoning_signature,
              .provider = rec.provider,
              .model = rec.model,
              .thinking_level = rec.thinking_level,
              .stop_reason = rec.stop_reason,
              .error_message = rec.error_message,
              .timestamp_ms = rec.timestamp_ms,
          };
          if (rec.usage.has_value()) {
            w.usage = ToWireUsage(*rec.usage);
          }
          w.tool_calls.reserve(rec.tool_calls.size());
          for (const auto& tc : rec.tool_calls) {
            ToolCallWire tcw{
                .id = tc.id, .name = tc.name, .arguments = tc.arguments};
            if (!tc.thought_signature.empty()) {
              tcw.thought_signature = tc.thought_signature;
            }
            if (!tc.tool_namespace.empty()) {
              tcw.tool_namespace = tc.tool_namespace;
            }
            w.tool_calls.push_back(std::move(tcw));
          }
          return WriteWireJson(w);
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          return WriteWireJson(ToolExecutionWire{
              .tool_call_id = rec.tool_call_id,
              .tool_name = rec.tool_name,
              .arguments_json = rec.arguments_json,
              .success = rec.success,
              .content = rec.content,
              .content_blocks = ToWireContentBlocks(rec.content_blocks),
              .error_code = rec.error_code,
              .error_message = rec.error_message,
              .details_json = rec.details_json,
              .spilled_output_path = rec.spilled_output_path,
              .raw_byte_size = rec.raw_byte_size,
              .timestamp_ms = rec.timestamp_ms,
          });
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          return WriteWireJson(UserBashWire{
              .command = rec.command,
              .output = rec.output,
              .exit_code = rec.exit_code,
              .success = rec.success,
              .cancelled = rec.cancelled,
              .truncated = rec.truncated,
              .full_output_path = rec.full_output_path,
              .exclude_from_context = rec.exclude_from_context,
              .timestamp_ms = rec.timestamp_ms,
          });
        } else if constexpr (std::is_same_v<T, ModelChangeRecord>) {
          return WriteWireJson(ModelChangeWire{
              .provider = rec.provider,
              .model_id = rec.model_id,
          });
        } else if constexpr (std::is_same_v<T, ThinkingLevelChangeRecord>) {
          return WriteWireJson(ThinkingLevelChangeWire{
              .thinking_level = rec.thinking_level,
          });
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          return WriteWireJson(UsageRecordWire{
              .kind = rec.kind,
              .provider = rec.provider,
              .model = rec.model,
              .usage = ToWireUsage(rec.usage),
              .note = rec.note,
          });
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord>) {
          BranchSummaryWire w{
              .summary = rec.summary,
              .source_branch_id = rec.source_branch_id,
              .source_record_id = rec.source_record_id,
              .details_json = rec.details_json,
              .from_hook = rec.from_hook,
          };
          if (rec.usage.has_value()) {
            w.usage = ToWireUsage(*rec.usage);
          }
          return WriteWireJson(w);
        } else if constexpr (std::is_same_v<T, CompactionBoundaryRecord>) {
          CompactionBoundaryWire w{
              .summary = rec.summary,
              .compacted_record_count = rec.compacted_record_count,
              .first_kept_record_id = rec.first_kept_record_id,
              .kept_record_count = rec.kept_record_count,
              .tokens_before = rec.tokens_before,
              .details_json = rec.details_json,
              .from_hook = rec.from_hook,
          };
          if (rec.usage.has_value()) {
            w.usage = ToWireUsage(*rec.usage);
          }
          return WriteWireJson(w);
        } else if constexpr (std::is_same_v<T, LabelRecord>) {
          return WriteWireJson(LabelWire{
              .target_id = rec.target_id,
              .label = rec.label,
          });
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          return WriteWireJson(SessionInfoWire{.name = rec.name});
        } else if constexpr (std::is_same_v<T, CheckpointRecord>) {
          return WriteWireJson(CheckpointWire{
              .git_tree_sha = rec.git_tree_sha,
              .label = rec.label,
              .timestamp_ms = rec.timestamp_ms,
          });
        } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
          return WriteWireJson(SubagentExecutionWire{
              .child_session_id = rec.child_session_id,
              .agent_role = rec.agent_role,
              .task_summary = rec.task_summary,
              .result_summary = rec.result_summary,
              .success = rec.success,
              .timestamp_ms = rec.timestamp_ms,
          });
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
}

Result<ConversationRecord> DecodeRecordPayloadJson(std::string_view kind,
                                                   std::string_view json) {
  if (kind == "session_genesis") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<SessionGenesisWire>(json));
    return ConversationRecord{SessionGenesisRecord{
        .frozen_system_prompt = std::move(w.frozen_system_prompt),
        .frozen_tools = FromWireTools(w.frozen_tools),
        .timestamp_ms = w.timestamp_ms,
    }};
  }
  if (kind == "runtime_context_delta") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<RuntimeContextDeltaWire>(json));
    return ConversationRecord{RuntimeContextDeltaRecord{
        .kind = std::move(w.kind),
        .content = std::move(w.content),
        .added_tools = FromWireTools(w.added_tools),
        .timestamp_ms = w.timestamp_ms,
    }};
  }
  if (kind == "user") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<UserPromptWire>(json));
    return ConversationRecord{UserPromptRecord{
        .text = std::move(w.text),
        .content_blocks = FromWireContentBlocks(w.content_blocks),
        .timestamp_ms = w.timestamp_ms,
    }};
  }
  if (kind == "assistant") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<AssistantTurnWire>(json));
    AssistantTurnRecord rec{
        .text = std::move(w.text),
        .text_signature = std::move(w.text_signature),
        .reasoning = std::move(w.reasoning),
        .reasoning_signature = std::move(w.reasoning_signature),
        .provider = std::move(w.provider),
        .model = std::move(w.model),
        .thinking_level = std::move(w.thinking_level),
        .stop_reason = std::move(w.stop_reason),
        .error_message = std::move(w.error_message),
        .timestamp_ms = w.timestamp_ms,
    };
    if (w.usage.has_value()) {
      rec.usage = FromWireUsage(*w.usage);
    }
    rec.tool_calls.reserve(w.tool_calls.size());
    for (auto& tcw : w.tool_calls) {
      rec.tool_calls.push_back(ToolCallRecord{
          .id = std::move(tcw.id),
          .name = std::move(tcw.name),
          .arguments = std::move(tcw.arguments),
          .thought_signature = tcw.thought_signature.value_or(""),
          .tool_namespace = tcw.tool_namespace.value_or(""),
      });
    }
    return ConversationRecord{std::move(rec)};
  }
  if (kind == "tool_result" || kind == "toolResult") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<ToolExecutionWire>(json));
    return ConversationRecord{ToolExecutionRecord{
        .tool_call_id = std::move(w.tool_call_id),
        .tool_name = std::move(w.tool_name),
        .arguments_json = std::move(w.arguments_json),
        .success = w.success,
        .content = std::move(w.content),
        .content_blocks = FromWireContentBlocks(w.content_blocks),
        .error_code = std::move(w.error_code),
        .error_message = std::move(w.error_message),
        .details_json = std::move(w.details_json),
        .spilled_output_path = std::move(w.spilled_output_path),
        .raw_byte_size = w.raw_byte_size,
        .timestamp_ms = w.timestamp_ms,
    }};
  }
  if (kind == "bash_execution" || kind == "bashExecution") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<UserBashWire>(json));
    return ConversationRecord{UserBashRecord{
        .command = std::move(w.command),
        .output = std::move(w.output),
        .exit_code = w.exit_code,
        .success = w.success,
        .cancelled = w.cancelled,
        .truncated = w.truncated,
        .full_output_path = std::move(w.full_output_path),
        .exclude_from_context = w.exclude_from_context,
        .timestamp_ms = w.timestamp_ms,
    }};
  }
  if (kind == "model_change") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<ModelChangeWire>(json));
    return ConversationRecord{ModelChangeRecord{
        .provider = std::move(w.provider),
        .model_id = std::move(w.model_id),
    }};
  }
  if (kind == "thinking_level_change") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<ThinkingLevelChangeWire>(json));
    return ConversationRecord{ThinkingLevelChangeRecord{
        .thinking_level = std::move(w.thinking_level),
    }};
  }
  if (kind == "usage") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<UsageRecordWire>(json));
    return ConversationRecord{UsageRecord{
        .kind = std::move(w.kind),
        .provider = std::move(w.provider),
        .model = std::move(w.model),
        .usage = FromWireUsage(w.usage),
        .note = std::move(w.note),
    }};
  }
  if (kind == "branch_summary") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<BranchSummaryWire>(json));
    BranchSummaryRecord rec{
        .summary = std::move(w.summary),
        .source_branch_id = std::move(w.source_branch_id),
        .source_record_id = std::move(w.source_record_id),
        .details_json = std::move(w.details_json),
        .from_hook = w.from_hook,
    };
    if (w.usage.has_value()) {
      rec.usage = FromWireUsage(*w.usage);
    }
    return ConversationRecord{std::move(rec)};
  }
  if (kind == "compaction") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<CompactionBoundaryWire>(json));
    CompactionBoundaryRecord rec{
        .summary = std::move(w.summary),
        .compacted_record_count = w.compacted_record_count,
        .first_kept_record_id = std::move(w.first_kept_record_id),
        .kept_record_count = w.kept_record_count,
        .tokens_before = w.tokens_before,
        .details_json = std::move(w.details_json),
        .from_hook = w.from_hook,
    };
    if (w.usage.has_value()) {
      rec.usage = FromWireUsage(*w.usage);
    }
    return ConversationRecord{std::move(rec)};
  }
  if (kind == "label") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<LabelWire>(json));
    return ConversationRecord{LabelRecord{
        .target_id = std::move(w.target_id),
        .label = std::move(w.label),
    }};
  }
  if (kind == "session_info") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<SessionInfoWire>(json));
    return ConversationRecord{SessionInfoRecord{.name = std::move(w.name)}};
  }
  if (kind == "checkpoint") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<CheckpointWire>(json));
    return ConversationRecord{CheckpointRecord{
        .git_tree_sha = std::move(w.git_tree_sha),
        .label = std::move(w.label),
        .timestamp_ms = w.timestamp_ms,
    }};
  }
  if (kind == "subagent_execution") {
    PIKE_ASSIGN_OR_RETURN(auto w, ParseWire<SubagentExecutionWire>(json));
    return ConversationRecord{SubagentExecutionRecord{
        .child_session_id = std::move(w.child_session_id),
        .agent_role = std::move(w.agent_role),
        .task_summary = std::move(w.task_summary),
        .result_summary = std::move(w.result_summary),
        .success = w.success,
        .timestamp_ms = w.timestamp_ms,
    }};
  }
  return Fail(ErrorCode::kParseError,
              "Unknown session record kind '" + std::string{kind} + "'");
}

RecordMetrics ExtractRecordMetrics(const ConversationRecord& record) {
  RecordMetrics m;
  std::visit(
      [&m](const auto& rec) {
        using T = std::decay_t<decltype(rec)>;
        if constexpr (std::is_same_v<T, UserPromptRecord>) {
          m.searchable_text = rec.text;
        } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
          m.searchable_text = rec.text;
          for (const auto& tc : rec.tool_calls) {
            if (!m.searchable_text.empty()) {
              m.searchable_text += '\n';
            }
            m.searchable_text += tc.name + " " + tc.arguments;
          }
          if (rec.usage.has_value()) {
            m.input_tokens = rec.usage->input;
            m.output_tokens = rec.usage->output;
            m.cache_read_tokens = rec.usage->cache_read;
            m.cost_usd =
                rec.usage->cost.has_value() ? rec.usage->cost->total : 0.0;
          }
        } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
          m.searchable_text =
              rec.tool_name + "\n" + rec.content.substr(0, 16384);
        } else if constexpr (std::is_same_v<T, UserBashRecord>) {
          m.searchable_text = rec.command + "\n" + rec.output.substr(0, 16384);
        } else if constexpr (std::is_same_v<T, BranchSummaryRecord> ||
                             std::is_same_v<T, CompactionBoundaryRecord>) {
          m.searchable_text = rec.summary;
          if (rec.usage.has_value()) {
            m.input_tokens = rec.usage->input;
            m.output_tokens = rec.usage->output;
            m.cache_read_tokens = rec.usage->cache_read;
            m.cost_usd =
                rec.usage->cost.has_value() ? rec.usage->cost->total : 0.0;
          }
        } else if constexpr (std::is_same_v<T, UsageRecord>) {
          m.input_tokens = rec.usage.input;
          m.output_tokens = rec.usage.output;
          m.cache_read_tokens = rec.usage.cache_read;
          m.cost_usd = rec.usage.cost.has_value() ? rec.usage.cost->total : 0.0;
        } else if constexpr (std::is_same_v<T, SessionInfoRecord>) {
          m.searchable_text = rec.name.value_or("");
        } else if constexpr (std::is_same_v<T, CheckpointRecord>) {
          m.searchable_text = rec.label + " " + rec.git_tree_sha;
        } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
          m.searchable_text = rec.agent_role + "\n" + rec.task_summary + "\n" +
                              rec.result_summary;
        } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                             std::is_same_v<T, RuntimeContextDeltaRecord> ||
                             std::is_same_v<T, ModelChangeRecord> ||
                             std::is_same_v<T, ThinkingLevelChangeRecord> ||
                             std::is_same_v<T, LabelRecord>) {
          // Non-searchable metadata.
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled conversation record");
        }
      },
      record);
  return m;
}

bool IsCountedMessageKind(std::string_view kind) noexcept {
  return kind == "user" || kind == "assistant" || kind == "tool_result" ||
         kind == "bash_execution";
}

Result<std::string> ExtractFirstUserMessageTitle(
    std::string_view payload_json) {
  UserPromptWire uw{};
  if (const auto ec = glz::read<kReadOpts>(uw, payload_json); ec) {
    return Fail(ErrorCode::kParseError, "Invalid user prompt JSON");
  }
  return SanitizeSessionName(uw.text);
}

std::string SerializeRecordJsonObject(std::string_view id,
                                      std::string_view parent_id,
                                      std::string_view timestamp,
                                      const ConversationRecord& record) {
  JsonlEntryEnvelopeWire env{
      .type = "record",
      .id = std::string{id},
      .parent_id = std::string{parent_id},
      .seq = 0,
      .kind = std::string{ConversationRecordKind(record)},
      .timestamp = std::string{timestamp},
      .payload = glz::raw_json{EncodeRecordPayloadJson(record)},
  };
  return WriteWireJson(env);
}

Result<std::string> ExportSnapshotToJsonlFile(
    const SessionHeader& header, std::span<const StoredRecord> records,
    std::string_view active_cursor_id, std::string_view default_cwd,
    std::string_view output_path) {
  const std::string base_cwd = default_cwd.empty() ? CurrentWorkingDirectory()
                                                   : NormalizePath(default_cwd);
  const std::string sid = header.id.empty() ? "session" : header.id;
  const std::string target_path =
      output_path.empty()
          ? (fs::path{base_cwd} / ("pike-session-" + sid + ".jsonl")).string()
          : NormalizePath(output_path, base_cwd);

  std::error_code ec;
  const fs::path parent = fs::path{target_path}.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      return Fail(ErrorCode::kIoError, "Failed to create export directory '" +
                                           parent.string() +
                                           "': " + ec.message());
    }
  }

  std::string body;
  JsonlHeaderWire hdr{
      .type = "pike_session_v1",
      .version = 1,
      .id = header.id,
      .parent_session = ExtractSessionIdOnly(header.parent_session),
      .cwd = header.cwd.empty() ? base_cwd : header.cwd,
      .name = header.name,
      .active_cursor_id = std::string{active_cursor_id},
      .timestamp = header.timestamp.empty() ? FormatIsoTimestampMs(NowMs())
                                            : header.timestamp,
  };
  body += WriteWireJson(hdr);
  body.push_back('\n');

  std::int64_t seq = 1;
  for (const StoredRecord& rec : records) {
    JsonlEntryEnvelopeWire env{
        .type = "record",
        .id = rec.id,
        .parent_id = rec.parent_id,
        .seq = rec.seq > 0 ? rec.seq : seq,
        .kind = std::string{ConversationRecordKind(rec.record)},
        .timestamp = rec.timestamp.empty()
                         ? FormatIsoTimestampMs(rec.created_at_ms)
                         : rec.timestamp,
        .payload = glz::raw_json{EncodeRecordPayloadJson(rec.record)},
    };
    ++seq;
    body += WriteWireJson(env);
    body.push_back('\n');
  }

  std::FILE* f = std::fopen(target_path.c_str(), "wb");
  if (f == nullptr) {
    return Fail(ErrorCode::kIoError,
                "Failed to open export file '" + target_path + "' for writing");
  }
  const std::size_t written = std::fwrite(body.data(), 1, body.size(), f);
  const int closed = std::fclose(f);
  if (written != body.size() || closed != 0) {
    return Fail(ErrorCode::kIoError,
                "Failed to write export file '" + target_path + "'");
  }
  return target_path;
}

Result<SessionSnapshot> ParseSnapshotFromJsonlFile(
    std::string_view input_path, std::string_view fallback_cwd) {
  const std::string resolved = NormalizePath(input_path, fallback_cwd);
  const int fd = ::open(resolved.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return Fail(ErrorCode::kNotFound,
                "Session JSONL file '" + resolved + "' does not exist");
  }
  std::string content;
  char buf[4096];
  bool rd_err = false;
  for (;;) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      content.append(buf, static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    rd_err = true;
    break;
  }
  (void)::close(fd);
  if (rd_err) {
    return Fail(ErrorCode::kIoError,
                "Failed to read session JSONL file '" + resolved + "'");
  }

  SessionSnapshot snap;
  bool saw_header = false;
  std::size_t pos = 0;
  std::int64_t next_seq = 1;
  while (pos < content.size()) {
    const std::size_t nl = content.find('\n', pos);
    std::string_view line =
        nl == std::string::npos
            ? std::string_view{content}.substr(pos)
            : std::string_view{content}.substr(pos, nl - pos);
    pos = nl == std::string::npos ? content.size() : nl + 1;
    while (!line.empty() &&
           (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
      line.remove_suffix(1);
    }
    if (line.empty()) {
      continue;
    }

    if (!saw_header) {
      JsonlHeaderWire hdr{};
      if (const auto ec = glz::read<kReadOpts>(hdr, line);
          ec || hdr.type != "pike_session_v1") {
        return Fail(
            ErrorCode::kParseError,
            "Invalid pike_session_v1 JSONL header in '" + resolved + "'");
      }
      saw_header = true;
      snap.header = SessionHeader{
          .version = hdr.version,
          .id = hdr.id.empty() ? GenerateSessionId() : hdr.id,
          .timestamp = hdr.timestamp,
          .cwd = hdr.cwd.empty() ? std::string{fallback_cwd} : hdr.cwd,
          .parent_session = hdr.parent_session,
          .name = hdr.name,
      };
      snap.summary.session_id = snap.header.id;
      snap.summary.cwd = snap.header.cwd;
      snap.summary.name = hdr.name;
      snap.summary.active_record_id = hdr.active_cursor_id;
      snap.summary.created_ms =
          ParseIsoTimestampMs(hdr.timestamp).value_or(NowMs());
      snap.summary.updated_ms = snap.summary.created_ms;
      continue;
    }

    JsonlEntryEnvelopeWire env{};
    if (const auto ec = glz::read<kReadOpts>(env, line);
        ec || env.type != "record") {
      return Fail(ErrorCode::kParseError,
                  "Invalid pike_session_v1 record line in '" + resolved + "'");
    }
    PIKE_ASSIGN_OR_RETURN(ConversationRecord decoded,
                          DecodeRecordPayloadJson(env.kind, env.payload.str));
    const std::int64_t ms =
        ParseIsoTimestampMs(env.timestamp).value_or(snap.summary.updated_ms);
    snap.summary.updated_ms = std::max(snap.summary.updated_ms, ms);
    if (snap.summary.first_message.empty()) {
      if (const auto* u = std::get_if<UserPromptRecord>(&decoded)) {
        snap.summary.first_message = SanitizeSessionName(u->text);
      }
    }
    if (const auto* info = std::get_if<SessionInfoRecord>(&decoded)) {
      snap.summary.name = SanitizeSessionName(info->name.value_or(""));
      snap.header.name = snap.summary.name;
    }
    if (IsCountedMessageKind(env.kind)) {
      ++snap.summary.message_count;
    }
    snap.records.push_back(StoredRecord{
        .id = env.id.empty() ? GenerateShortHexId() : env.id,
        .parent_id = env.parent_id,
        .seq = env.seq > 0 ? env.seq : next_seq,
        .timestamp = env.timestamp,
        .created_at_ms = ms,
        .record = std::move(decoded),
    });
    ++next_seq;
  }

  if (!saw_header) {
    return Fail(ErrorCode::kParseError,
                "Empty session JSONL file '" + resolved + "'");
  }
  snap.summary.record_count = snap.records.size();
  snap.summary.title = !snap.summary.name.empty() ? snap.summary.name
                                                  : snap.summary.first_message;
  if (snap.summary.active_record_id.empty() && !snap.records.empty()) {
    snap.summary.active_record_id = snap.records.back().id;
  }
  return snap;
}

}  // namespace detail
}  // namespace pike::session
