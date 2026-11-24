#include "pike/frontend/ReadModelWireCodec.hpp"

#include "pike/support/AlwaysFalse.hpp"

#include <glaze/glaze.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace pike::frontend {

namespace codec_wire {

struct ContentBlockWire {
  std::string type{};
  std::string text{};
  std::string signature{};
  std::string data{};
  std::string mime_type{};
};

struct UserPromptWire {
  std::string text{};
  std::vector<ContentBlockWire> content_blocks{};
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

struct RecordEnvelopeWire {
  std::string id{};
  std::string parent_id{};
  std::string timestamp{};
  std::string record_kind{};
  glz::raw_json record{};
};

struct ReadModelBaseWire {
  std::uint64_t revision{0};
  std::string session_id{};
  std::string session_timestamp{};
  std::string session_file{};
  std::string session_dir{};
  std::string cwd{};
  std::string parent_session{};
  std::string session_name{};
  std::string provider{};
  std::string model{};
  std::string thinking_level{"off"};
  std::string steering_mode{"one-at-a-time"};
  std::string follow_up_mode{"one-at-a-time"};
  bool auto_compaction_enabled{true};
  bool auto_retry_enabled{true};
  bool persisted{true};
  std::uint8_t status{0};
  std::string active_cursor{};
  std::vector<std::string> lineage{};
  std::vector<RecordEnvelopeWire> records{};
  std::vector<pike::session::ReadLabel> labels{};
  std::string prompt{};
  std::string streaming_text{};
  std::string streaming_reasoning{};
  std::vector<pike::session::ActiveToolExecution> active_tools{};
  pike::session::ReadRecoveryState recovery{};
  std::vector<pike::session::QueuedPrompt> queued_prompts{};
  std::uint64_t prompt_runs{0};
  bool interrupt_requested{false};
  std::uint8_t last_outcome{0};
  std::string last_error_code{};
  std::string last_error_message{};
  std::string last_export_path{};
  std::string forked_editor_text{};
  pike::session::ReadResources resources{};
  std::vector<pike::session::ReadMcpServer> mcp_servers{};
  std::string last_mcp_status{};
  std::optional<pike::session::PendingApproval> pending_approval{};
  std::vector<pike::session::ReadBackgroundProcess> background_processes{};
  std::vector<pike::session::ActiveSubagent> active_subagents{};
};

struct RecordAppendedWire {
  std::string record_id{};
  std::string parent_id{};
  std::string timestamp{};
  std::string record_kind{};
  glz::raw_json record{};
};

struct ToolCompletedWire {
  std::string tool_call_id{};
  std::string record_id{};
  std::string parent_id{};
  std::string timestamp{};
  std::string record_kind{};
  glz::raw_json record{};
};

struct SessionReplacedWire {
  std::string reason{};
  std::string session_id{};
  std::string session_timestamp{};
  std::string session_file{};
  std::string session_dir{};
  std::string cwd{};
  std::string parent_session{};
  std::string session_name{};
  std::string provider{};
  std::string model{};
  std::string thinking_level{"off"};
  bool persisted{true};
  std::string active_cursor{};
  std::vector<std::string> lineage{};
  std::vector<RecordEnvelopeWire> records{};
  std::vector<pike::session::ReadLabel> labels{};
  std::string forked_editor_text{};
};

struct ReadModelEventWire {
  std::string type{};  // "read_model_base" | "read_model_patch"
  std::uint64_t revision{0};
  std::string patch_kind{};
  glz::raw_json payload{};
};

struct SessionCommandWire {
  std::string kind{};
  glz::raw_json payload{};
};

struct DaemonClientWire {
  std::string pike_channel{};  // "attach" | "command" | "detach"
  std::uint64_t req_id{0};
  std::optional<pike::session::SessionOpenSpec> spec{};
  glz::raw_json command{};
};

struct DaemonServerWire {
  std::string pike_channel{};  // "attached" | "ack" | "event"
  std::uint64_t req_id{0};
  bool ok{true};
  std::string error_code{};
  std::string error_message{};
  glz::raw_json snapshot_event{};
  std::vector<pike::ai::ModelInfo> available_models{};
  std::vector<std::string> active_tools{};
  glz::raw_json event{};
};

}  // namespace codec_wire

namespace {

using namespace codec_wire;
constexpr glz::opts kLenient{.error_on_unknown_keys = false};

std::vector<ContentBlockWire> EncodeBlocks(
    const std::vector<pike::ai::ContentBlock>& blocks) {
  std::vector<ContentBlockWire> out;
  out.reserve(blocks.size());
  for (const pike::ai::ContentBlock& blk : blocks) {
    std::visit(
        [&out](const auto& b) {
          using T = std::decay_t<decltype(b)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            out.push_back(ContentBlockWire{
                .type = "text", .text = b.text, .signature = b.signature});
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            out.push_back(ContentBlockWire{
                .type = "image", .data = b.data, .mime_type = b.mime_type});
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled content block");
          }
        },
        blk);
  }
  return out;
}

std::vector<pike::ai::ContentBlock> DecodeBlocks(
    const std::vector<ContentBlockWire>& wires) {
  std::vector<pike::ai::ContentBlock> out;
  out.reserve(wires.size());
  for (const ContentBlockWire& w : wires) {
    if (w.type == "image") {
      out.emplace_back(
          pike::ai::ImageBlock{.data = w.data, .mime_type = w.mime_type});
    } else {
      out.emplace_back(
          pike::ai::TextBlock{.text = w.text, .signature = w.signature});
    }
  }
  return out;
}

void EncodeRecord(const pike::session::ConversationRecord& rec,
                  std::string& kind_out, std::string& json_out) {
  kind_out = std::string{pike::session::ConversationRecordKind(rec)};
  std::visit(
      [&json_out](const auto& val) {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, pike::session::UserPromptRecord>) {
          const UserPromptWire w{
              .text = val.text,
              .content_blocks = EncodeBlocks(val.content_blocks),
              .timestamp_ms = val.timestamp_ms,
          };
          json_out = glz::write_json(w).value_or("{}");
        } else if constexpr (std::is_same_v<
                                 T, pike::session::ToolExecutionRecord>) {
          const ToolExecutionWire w{
              .tool_call_id = val.tool_call_id,
              .tool_name = val.tool_name,
              .arguments_json = val.arguments_json,
              .success = val.success,
              .content = val.content,
              .content_blocks = EncodeBlocks(val.content_blocks),
              .error_code = val.error_code,
              .error_message = val.error_message,
              .details_json = val.details_json,
              .spilled_output_path = val.spilled_output_path,
              .raw_byte_size = val.raw_byte_size,
              .timestamp_ms = val.timestamp_ms,
          };
          json_out = glz::write_json(w).value_or("{}");
        } else if constexpr (
            std::is_same_v<T, pike::session::SessionGenesisRecord> ||
            std::is_same_v<T, pike::session::RuntimeContextDeltaRecord> ||
            std::is_same_v<T, pike::session::AssistantTurnRecord> ||
            std::is_same_v<T, pike::session::UserBashRecord> ||
            std::is_same_v<T, pike::session::ModelChangeRecord> ||
            std::is_same_v<T, pike::session::ThinkingLevelChangeRecord> ||
            std::is_same_v<T, pike::session::UsageRecord> ||
            std::is_same_v<T, pike::session::BranchSummaryRecord> ||
            std::is_same_v<T, pike::session::CompactionBoundaryRecord> ||
            std::is_same_v<T, pike::session::LabelRecord> ||
            std::is_same_v<T, pike::session::SessionInfoRecord> ||
            std::is_same_v<T, pike::session::CheckpointRecord> ||
            std::is_same_v<T, pike::session::SubagentExecutionRecord>) {
          json_out = glz::write_json(val).value_or("{}");
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled record kind");
        }
      },
      rec);
}

template <typename T>
pike::Result<pike::session::ConversationRecord> ParseConcreteRecord(
    std::string_view raw) {
  T val{};
  if (const auto ec = glz::read<kLenient>(val, raw); ec) {
    return pike::Fail(pike::ErrorCode::kParseError, glz::format_error(ec, raw));
  }
  return pike::session::ConversationRecord{std::move(val)};
}

pike::Result<pike::session::ConversationRecord> DecodeRecord(
    std::string_view kind, std::string_view raw) {
  using namespace pike::session;
  if (kind == "session_genesis") {
    return ParseConcreteRecord<SessionGenesisRecord>(raw);
  }
  if (kind == "runtime_context_delta") {
    return ParseConcreteRecord<RuntimeContextDeltaRecord>(raw);
  }
  if (kind == "user") {
    UserPromptWire w{};
    if (const auto ec = glz::read<kLenient>(w, raw); ec) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        glz::format_error(ec, raw));
    }
    return ConversationRecord{UserPromptRecord{
        .text = std::move(w.text),
        .content_blocks = DecodeBlocks(w.content_blocks),
        .timestamp_ms = w.timestamp_ms,
    }};
  }
  if (kind == "assistant") {
    return ParseConcreteRecord<AssistantTurnRecord>(raw);
  }
  if (kind == "tool_result") {
    ToolExecutionWire w{};
    if (const auto ec = glz::read<kLenient>(w, raw); ec) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        glz::format_error(ec, raw));
    }
    return ConversationRecord{ToolExecutionRecord{
        .tool_call_id = std::move(w.tool_call_id),
        .tool_name = std::move(w.tool_name),
        .arguments_json = std::move(w.arguments_json),
        .success = w.success,
        .content = std::move(w.content),
        .content_blocks = DecodeBlocks(w.content_blocks),
        .error_code = std::move(w.error_code),
        .error_message = std::move(w.error_message),
        .details_json = std::move(w.details_json),
        .spilled_output_path = std::move(w.spilled_output_path),
        .raw_byte_size = w.raw_byte_size,
        .timestamp_ms = w.timestamp_ms,
    }};
  }
  if (kind == "bash_execution") {
    return ParseConcreteRecord<UserBashRecord>(raw);
  }
  if (kind == "model_change") {
    return ParseConcreteRecord<ModelChangeRecord>(raw);
  }
  if (kind == "thinking_level_change") {
    return ParseConcreteRecord<ThinkingLevelChangeRecord>(raw);
  }
  if (kind == "usage") {
    return ParseConcreteRecord<UsageRecord>(raw);
  }
  if (kind == "branch_summary") {
    return ParseConcreteRecord<BranchSummaryRecord>(raw);
  }
  if (kind == "compaction") {
    return ParseConcreteRecord<CompactionBoundaryRecord>(raw);
  }
  if (kind == "label") {
    return ParseConcreteRecord<LabelRecord>(raw);
  }
  if (kind == "session_info") {
    return ParseConcreteRecord<SessionInfoRecord>(raw);
  }
  if (kind == "checkpoint") {
    return ParseConcreteRecord<CheckpointRecord>(raw);
  }
  if (kind == "subagent_execution") {
    return ParseConcreteRecord<SubagentExecutionRecord>(raw);
  }
  return pike::Fail(
      pike::ErrorCode::kParseError,
      "unknown conversation record kind '" + std::string{kind} + "'");
}

std::vector<RecordEnvelopeWire> EncodeReadRecords(
    const std::vector<pike::session::ReadRecord>& records) {
  std::vector<RecordEnvelopeWire> out;
  out.reserve(records.size());
  for (const pike::session::ReadRecord& r : records) {
    RecordEnvelopeWire w;
    w.id = r.id;
    w.parent_id = r.parent_id;
    w.timestamp = r.timestamp;
    EncodeRecord(r.record, w.record_kind, w.record.str);
    out.push_back(std::move(w));
  }
  return out;
}

pike::Result<std::vector<pike::session::ReadRecord>> DecodeReadRecords(
    const std::vector<RecordEnvelopeWire>& wires) {
  std::vector<pike::session::ReadRecord> out;
  out.reserve(wires.size());
  for (const RecordEnvelopeWire& w : wires) {
    PIKE_ASSIGN_OR_RETURN(pike::session::ConversationRecord rec,
                          DecodeRecord(w.record_kind, w.record.str));
    out.push_back(pike::session::ReadRecord{
        .id = w.id,
        .parent_id = w.parent_id,
        .record = std::move(rec),
        .timestamp = w.timestamp,
    });
  }
  return out;
}

ReadModelBaseWire ToBaseWire(const pike::session::ReadModelBase& b) {
  return ReadModelBaseWire{
      .revision = b.revision,
      .session_id = b.session_id,
      .session_timestamp = b.session_timestamp,
      .session_file = b.session_file,
      .session_dir = b.session_dir,
      .cwd = b.cwd,
      .parent_session = b.parent_session,
      .session_name = b.session_name,
      .provider = b.provider,
      .model = b.model,
      .thinking_level = b.thinking_level,
      .steering_mode = b.steering_mode,
      .follow_up_mode = b.follow_up_mode,
      .auto_compaction_enabled = b.auto_compaction_enabled,
      .auto_retry_enabled = b.auto_retry_enabled,
      .persisted = b.persisted,
      .status = static_cast<std::uint8_t>(b.status),
      .active_cursor = b.active_cursor,
      .lineage = b.lineage,
      .records = EncodeReadRecords(b.records),
      .labels = b.labels,
      .prompt = b.prompt,
      .streaming_text = b.streaming_text,
      .streaming_reasoning = b.streaming_reasoning,
      .active_tools = b.active_tools,
      .recovery = b.recovery,
      .queued_prompts = b.queued_prompts,
      .prompt_runs = b.prompt_runs,
      .interrupt_requested = b.interrupt_requested,
      .last_outcome = static_cast<std::uint8_t>(b.last_outcome),
      .last_error_code = b.last_error_code,
      .last_error_message = b.last_error_message,
      .last_export_path = b.last_export_path,
      .forked_editor_text = b.forked_editor_text,
      .resources = b.resources,
      .mcp_servers = b.mcp_servers,
      .last_mcp_status = b.last_mcp_status,
      .pending_approval = b.pending_approval,
      .background_processes = b.background_processes,
      .active_subagents = b.active_subagents,
  };
}

pike::Result<pike::session::ReadModelBase> FromBaseWire(ReadModelBaseWire w) {
  PIKE_ASSIGN_OR_RETURN(auto recs, DecodeReadRecords(w.records));
  pike::session::ReadModelBase b;
  b.revision = w.revision;
  b.session_id = std::move(w.session_id);
  b.session_timestamp = std::move(w.session_timestamp);
  b.session_file = std::move(w.session_file);
  b.session_dir = std::move(w.session_dir);
  b.cwd = std::move(w.cwd);
  b.parent_session = std::move(w.parent_session);
  b.session_name = std::move(w.session_name);
  b.provider = std::move(w.provider);
  b.model = std::move(w.model);
  b.thinking_level = std::move(w.thinking_level);
  b.steering_mode = std::move(w.steering_mode);
  b.follow_up_mode = std::move(w.follow_up_mode);
  b.auto_compaction_enabled = w.auto_compaction_enabled;
  b.auto_retry_enabled = w.auto_retry_enabled;
  b.persisted = w.persisted;
  b.status = static_cast<pike::session::SessionStatus>(w.status);
  b.active_cursor = std::move(w.active_cursor);
  b.lineage = std::move(w.lineage);
  b.records = std::move(recs);
  b.labels = std::move(w.labels);
  b.prompt = std::move(w.prompt);
  b.streaming_text = std::move(w.streaming_text);
  b.streaming_reasoning = std::move(w.streaming_reasoning);
  b.active_tools = std::move(w.active_tools);
  b.recovery = std::move(w.recovery);
  b.queued_prompts = std::move(w.queued_prompts);
  b.prompt_runs = w.prompt_runs;
  b.interrupt_requested = w.interrupt_requested;
  b.last_outcome = static_cast<pike::session::RunOutcome>(w.last_outcome);
  b.last_error_code = std::move(w.last_error_code);
  b.last_error_message = std::move(w.last_error_message);
  b.last_export_path = std::move(w.last_export_path);
  b.forked_editor_text = std::move(w.forked_editor_text);
  b.resources = std::move(w.resources);
  b.mcp_servers = std::move(w.mcp_servers);
  b.last_mcp_status = std::move(w.last_mcp_status);
  b.pending_approval = std::move(w.pending_approval);
  b.background_processes = std::move(w.background_processes);
  b.active_subagents = std::move(w.active_subagents);
  return b;
}

template <typename T>
pike::Result<pike::session::ReadModelPatchPayload> ParsePatch(
    std::string_view raw) {
  T val{};
  if (const auto ec = glz::read<kLenient>(val, raw); ec) {
    return pike::Fail(pike::ErrorCode::kParseError, glz::format_error(ec, raw));
  }
  return pike::session::ReadModelPatchPayload{std::move(val)};
}

pike::Result<pike::session::ReadModelPatchPayload> DecodePatchPayload(
    std::string_view kind, std::string_view raw) {
  using namespace pike::session;
  if (kind == "prompt_admitted") return ParsePatch<PromptAdmitted>(raw);
  if (kind == "queued_prompts_changed")
    return ParsePatch<QueuedPromptsChanged>(raw);
  if (kind == "assistant_text_delta")
    return ParsePatch<AssistantTextDelta>(raw);
  if (kind == "assistant_reasoning_delta")
    return ParsePatch<AssistantReasoningDelta>(raw);
  if (kind == "record_appended") {
    RecordAppendedWire w{};
    if (const auto ec = glz::read<kLenient>(w, raw); ec) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        glz::format_error(ec, raw));
    }
    PIKE_ASSIGN_OR_RETURN(ConversationRecord rec,
                          DecodeRecord(w.record_kind, w.record.str));
    return ReadModelPatchPayload{RecordAppended{
        .record_id = std::move(w.record_id),
        .parent_id = std::move(w.parent_id),
        .record = std::move(rec),
        .timestamp = std::move(w.timestamp),
    }};
  }
  if (kind == "tool_started") return ParsePatch<ToolStarted>(raw);
  if (kind == "tool_output_delta") return ParsePatch<ToolOutputDelta>(raw);
  if (kind == "tool_phase_changed") return ParsePatch<ToolPhaseChanged>(raw);
  if (kind == "tool_completed") {
    ToolCompletedWire w{};
    if (const auto ec = glz::read<kLenient>(w, raw); ec) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        glz::format_error(ec, raw));
    }
    PIKE_ASSIGN_OR_RETURN(ConversationRecord rec,
                          DecodeRecord(w.record_kind, w.record.str));
    return ReadModelPatchPayload{ToolCompleted{
        .tool_call_id = std::move(w.tool_call_id),
        .record_id = std::move(w.record_id),
        .parent_id = std::move(w.parent_id),
        .record = std::move(rec),
        .timestamp = std::move(w.timestamp),
    }};
  }
  if (kind == "user_bash_output_delta")
    return ParsePatch<UserBashOutputDelta>(raw);
  if (kind == "branch_switched") return ParsePatch<BranchSwitched>(raw);
  if (kind == "interrupt_requested")
    return ReadModelPatchPayload{InterruptRequested{}};
  if (kind == "recovery_retry_scheduled")
    return ParsePatch<RecoveryRetryScheduled>(raw);
  if (kind == "recovery_retry_countdown")
    return ParsePatch<RecoveryRetryCountdown>(raw);
  if (kind == "recovery_retry_started")
    return ParsePatch<RecoveryRetryStarted>(raw);
  if (kind == "compaction_started") return ParsePatch<CompactionStarted>(raw);
  if (kind == "compaction_finished") return ParsePatch<CompactionFinished>(raw);
  if (kind == "session_settings_changed")
    return ParsePatch<SessionSettingsChanged>(raw);
  if (kind == "run_finished") return ParsePatch<RunFinished>(raw);
  if (kind == "session_replaced") {
    SessionReplacedWire w{};
    if (const auto ec = glz::read<kLenient>(w, raw); ec) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        glz::format_error(ec, raw));
    }
    PIKE_ASSIGN_OR_RETURN(auto recs, DecodeReadRecords(w.records));
    return ReadModelPatchPayload{SessionReplaced{
        .reason = std::move(w.reason),
        .session_id = std::move(w.session_id),
        .session_timestamp = std::move(w.session_timestamp),
        .session_file = std::move(w.session_file),
        .session_dir = std::move(w.session_dir),
        .cwd = std::move(w.cwd),
        .parent_session = std::move(w.parent_session),
        .session_name = std::move(w.session_name),
        .provider = std::move(w.provider),
        .model = std::move(w.model),
        .thinking_level = std::move(w.thinking_level),
        .persisted = w.persisted,
        .active_cursor = std::move(w.active_cursor),
        .lineage = std::move(w.lineage),
        .records = std::move(recs),
        .labels = std::move(w.labels),
        .forked_editor_text = std::move(w.forked_editor_text),
    }};
  }
  if (kind == "session_exported") return ParsePatch<SessionExported>(raw);
  if (kind == "resources_reloaded") return ParsePatch<ResourcesReloaded>(raw);
  if (kind == "mcp_state_updated") return ParsePatch<McpStateUpdated>(raw);
  if (kind == "approval_requested") return ParsePatch<ApprovalRequested>(raw);
  if (kind == "approval_resolved") return ParsePatch<ApprovalResolved>(raw);
  if (kind == "background_processes_updated")
    return ParsePatch<BackgroundProcessesUpdated>(raw);
  if (kind == "subagent_state_changed")
    return ParsePatch<SubagentStateChanged>(raw);
  if (kind == "workspace_restored") return ParsePatch<WorkspaceRestored>(raw);
  if (kind == "session_closed") return ReadModelPatchPayload{SessionClosed{}};
  return pike::Fail(
      pike::ErrorCode::kParseError,
      "unknown read model patch kind '" + std::string{kind} + "'");
}

template <typename T>
pike::Result<pike::session::SessionCommand> ParseCmd(std::string_view raw) {
  T val{};
  if (!raw.empty() && raw != "{}") {
    if (const auto ec = glz::read<kLenient>(val, raw); ec) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        glz::format_error(ec, raw));
    }
  }
  return pike::session::SessionCommand{std::move(val)};
}

}  // namespace

void EncodePatchPayload(const pike::session::ReadModelPatchPayload& payload,
                        ReadModelEventWire& wire) {
  using namespace pike::session;
  std::visit(
      [&wire](const auto& p) {
        using T = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<T, PromptAdmitted>) {
          wire.patch_kind = "prompt_admitted";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, QueuedPromptsChanged>) {
          wire.patch_kind = "queued_prompts_changed";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, AssistantTextDelta>) {
          wire.patch_kind = "assistant_text_delta";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, AssistantReasoningDelta>) {
          wire.patch_kind = "assistant_reasoning_delta";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, RecordAppended>) {
          wire.patch_kind = "record_appended";
          RecordAppendedWire rw{
              .record_id = p.record_id,
              .parent_id = p.parent_id,
              .timestamp = p.timestamp,
          };
          EncodeRecord(p.record, rw.record_kind, rw.record.str);
          wire.payload.str = glz::write_json(rw).value_or("{}");
        } else if constexpr (std::is_same_v<T, ToolStarted>) {
          wire.patch_kind = "tool_started";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, ToolOutputDelta>) {
          wire.patch_kind = "tool_output_delta";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, ToolPhaseChanged>) {
          wire.patch_kind = "tool_phase_changed";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, ToolCompleted>) {
          wire.patch_kind = "tool_completed";
          ToolCompletedWire tw{
              .tool_call_id = p.tool_call_id,
              .record_id = p.record_id,
              .parent_id = p.parent_id,
              .timestamp = p.timestamp,
          };
          EncodeRecord(p.record, tw.record_kind, tw.record.str);
          wire.payload.str = glz::write_json(tw).value_or("{}");
        } else if constexpr (std::is_same_v<T, UserBashOutputDelta>) {
          wire.patch_kind = "user_bash_output_delta";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, BranchSwitched>) {
          wire.patch_kind = "branch_switched";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, InterruptRequested>) {
          wire.patch_kind = "interrupt_requested";
          wire.payload.str = "{}";
        } else if constexpr (std::is_same_v<T, RecoveryRetryScheduled>) {
          wire.patch_kind = "recovery_retry_scheduled";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, RecoveryRetryCountdown>) {
          wire.patch_kind = "recovery_retry_countdown";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, RecoveryRetryStarted>) {
          wire.patch_kind = "recovery_retry_started";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, CompactionStarted>) {
          wire.patch_kind = "compaction_started";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, CompactionFinished>) {
          wire.patch_kind = "compaction_finished";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, SessionSettingsChanged>) {
          wire.patch_kind = "session_settings_changed";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, RunFinished>) {
          wire.patch_kind = "run_finished";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, SessionReplaced>) {
          wire.patch_kind = "session_replaced";
          SessionReplacedWire sw{
              .reason = p.reason,
              .session_id = p.session_id,
              .session_timestamp = p.session_timestamp,
              .session_file = p.session_file,
              .session_dir = p.session_dir,
              .cwd = p.cwd,
              .parent_session = p.parent_session,
              .session_name = p.session_name,
              .provider = p.provider,
              .model = p.model,
              .thinking_level = p.thinking_level,
              .persisted = p.persisted,
              .active_cursor = p.active_cursor,
              .lineage = p.lineage,
              .records = EncodeReadRecords(p.records),
              .labels = p.labels,
              .forked_editor_text = p.forked_editor_text,
          };
          wire.payload.str = glz::write_json(sw).value_or("{}");
        } else if constexpr (std::is_same_v<T, SessionExported>) {
          wire.patch_kind = "session_exported";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, ResourcesReloaded>) {
          wire.patch_kind = "resources_reloaded";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, McpStateUpdated>) {
          wire.patch_kind = "mcp_state_updated";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, ApprovalRequested>) {
          wire.patch_kind = "approval_requested";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, ApprovalResolved>) {
          wire.patch_kind = "approval_resolved";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, BackgroundProcessesUpdated>) {
          wire.patch_kind = "background_processes_updated";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, SubagentStateChanged>) {
          wire.patch_kind = "subagent_state_changed";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, WorkspaceRestored>) {
          wire.patch_kind = "workspace_restored";
          wire.payload.str = glz::write_json(p).value_or("{}");
        } else if constexpr (std::is_same_v<T, SessionClosed>) {
          wire.patch_kind = "session_closed";
          wire.payload.str = "{}";
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled read model patch payload");
        }
      },
      payload);
}

std::string SerializeReadModelEventJson(
    const pike::session::ReadModelEvent& event) {
  ReadModelEventWire wire;
  std::visit(
      [&wire](const auto& ev) {
        using T = std::decay_t<decltype(ev)>;
        if constexpr (std::is_same_v<T, pike::session::ReadModelBase>) {
          wire.type = "read_model_base";
          wire.revision = ev.revision;
          wire.payload.str = glz::write_json(ToBaseWire(ev)).value_or("{}");
        } else if constexpr (std::is_same_v<T, pike::session::ReadModelPatch>) {
          wire.type = "read_model_patch";
          wire.revision = ev.revision;
          EncodePatchPayload(ev.payload, wire);
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled read model event");
        }
      },
      event);
  return glz::write_json(wire).value_or("{}");
}

pike::Result<pike::session::ReadModelEvent> ParseReadModelEventJson(
    std::string_view json) {
  ReadModelEventWire wire{};
  if (const auto ec = glz::read<kLenient>(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      glz::format_error(ec, json));
  }
  if (wire.type == "read_model_base") {
    ReadModelBaseWire bw{};
    if (const auto ec = glz::read<kLenient>(bw, wire.payload.str); ec) {
      return pike::Fail(pike::ErrorCode::kParseError,
                        glz::format_error(ec, wire.payload.str));
    }
    PIKE_ASSIGN_OR_RETURN(pike::session::ReadModelBase base,
                          FromBaseWire(std::move(bw)));
    return pike::session::ReadModelEvent{std::move(base)};
  }
  if (wire.type == "read_model_patch") {
    PIKE_ASSIGN_OR_RETURN(
        pike::session::ReadModelPatchPayload payload,
        DecodePatchPayload(wire.patch_kind, wire.payload.str));
    return pike::session::ReadModelEvent{pike::session::ReadModelPatch{
        .revision = wire.revision,
        .payload = std::move(payload),
    }};
  }
  return pike::Fail(pike::ErrorCode::kParseError,
                    "unknown read model event type '" + wire.type + "'");
}

std::string SerializeSessionCommandJson(
    const pike::session::SessionCommand& command) {
  using namespace pike::session;
  SessionCommandWire wire;
  std::visit(
      [&wire](const auto& cmd) {
        using T = std::decay_t<decltype(cmd)>;
        if constexpr (std::is_same_v<T, SubmitPrompt>) {
          wire.kind = "submit_prompt";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, InterruptRun>) {
          wire.kind = "interrupt_run";
          wire.payload.str = "{}";
        } else if constexpr (std::is_same_v<T, SwitchBranch>) {
          wire.kind = "switch_branch";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, ResolveApproval>) {
          wire.kind = "resolve_approval";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, UndoLastTurn>) {
          wire.kind = "undo_last_turn";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, RunUserBash>) {
          wire.kind = "run_user_bash";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, AbortUserBash>) {
          wire.kind = "abort_user_bash";
          wire.payload.str = "{}";
        } else if constexpr (std::is_same_v<T, SwitchModel>) {
          wire.kind = "switch_model";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, SetThinkingLevel>) {
          wire.kind = "set_thinking_level";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, CompactSession>) {
          wire.kind = "compact_session";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, SetAutoCompaction>) {
          wire.kind = "set_auto_compaction";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, SetQueueMode>) {
          wire.kind = "set_queue_mode";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, SetAutoRetry>) {
          wire.kind = "set_auto_retry";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, AbortRetry>) {
          wire.kind = "abort_retry";
          wire.payload.str = "{}";
        } else if constexpr (std::is_same_v<T, AppendBranchSummary>) {
          wire.kind = "append_branch_summary";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, ClearQueuedPrompts>) {
          wire.kind = "clear_queued_prompts";
          wire.payload.str = "{}";
        } else if constexpr (std::is_same_v<T, NewSession>) {
          wire.kind = "new_session";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, ResumeSession>) {
          wire.kind = "resume_session";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, SetSessionName>) {
          wire.kind = "set_session_name";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, SetEntryLabel>) {
          wire.kind = "set_entry_label";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, ForkSession>) {
          wire.kind = "fork_session";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, CloneSession>) {
          wire.kind = "clone_session";
          wire.payload.str = "{}";
        } else if constexpr (std::is_same_v<T, ImportSession>) {
          wire.kind = "import_session";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, ExportSession>) {
          wire.kind = "export_session";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, SetProjectTrust>) {
          wire.kind = "set_project_trust";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, ReloadResources>) {
          wire.kind = "reload_resources";
          wire.payload.str = "{}";
        } else if constexpr (std::is_same_v<T, ManageMcp>) {
          wire.kind = "manage_mcp";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, UpdateUserSettings>) {
          wire.kind = "update_user_settings";
          wire.payload.str = glz::write_json(cmd).value_or("{}");
        } else if constexpr (std::is_same_v<T, CloseSession>) {
          wire.kind = "close_session";
          wire.payload.str = "{}";
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled session command");
        }
      },
      command);
  return glz::write_json(wire).value_or("{}");
}

pike::Result<pike::session::SessionCommand> ParseSessionCommandJson(
    std::string_view json) {
  SessionCommandWire wire{};
  if (const auto ec = glz::read<kLenient>(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      glz::format_error(ec, json));
  }
  using namespace pike::session;
  const std::string_view k = wire.kind;
  const std::string_view raw = wire.payload.str;
  if (k == "submit_prompt") return ParseCmd<SubmitPrompt>(raw);
  if (k == "interrupt_run") return SessionCommand{InterruptRun{}};
  if (k == "switch_branch") return ParseCmd<SwitchBranch>(raw);
  if (k == "resolve_approval") return ParseCmd<ResolveApproval>(raw);
  if (k == "undo_last_turn") return ParseCmd<UndoLastTurn>(raw);
  if (k == "run_user_bash") return ParseCmd<RunUserBash>(raw);
  if (k == "abort_user_bash") return SessionCommand{AbortUserBash{}};
  if (k == "switch_model") return ParseCmd<SwitchModel>(raw);
  if (k == "set_thinking_level") return ParseCmd<SetThinkingLevel>(raw);
  if (k == "compact_session") return ParseCmd<CompactSession>(raw);
  if (k == "set_auto_compaction") return ParseCmd<SetAutoCompaction>(raw);
  if (k == "set_queue_mode") return ParseCmd<SetQueueMode>(raw);
  if (k == "set_auto_retry") return ParseCmd<SetAutoRetry>(raw);
  if (k == "abort_retry") return SessionCommand{AbortRetry{}};
  if (k == "append_branch_summary") return ParseCmd<AppendBranchSummary>(raw);
  if (k == "clear_queued_prompts") return SessionCommand{ClearQueuedPrompts{}};
  if (k == "new_session") return ParseCmd<NewSession>(raw);
  if (k == "resume_session") return ParseCmd<ResumeSession>(raw);
  if (k == "set_session_name") return ParseCmd<SetSessionName>(raw);
  if (k == "set_entry_label") return ParseCmd<SetEntryLabel>(raw);
  if (k == "fork_session") return ParseCmd<ForkSession>(raw);
  if (k == "clone_session") return SessionCommand{CloneSession{}};
  if (k == "import_session") return ParseCmd<ImportSession>(raw);
  if (k == "export_session") return ParseCmd<ExportSession>(raw);
  if (k == "set_project_trust") return ParseCmd<SetProjectTrust>(raw);
  if (k == "reload_resources") return SessionCommand{ReloadResources{}};
  if (k == "manage_mcp") return ParseCmd<ManageMcp>(raw);
  if (k == "update_user_settings") return ParseCmd<UpdateUserSettings>(raw);
  if (k == "close_session") return SessionCommand{CloseSession{}};
  return pike::Fail(pike::ErrorCode::kParseError,
                    "unknown session command kind '" + wire.kind + "'");
}

std::string SerializeDaemonClientFrame(const DaemonClientFrame& frame) {
  DaemonClientWire wire;
  wire.command.str = "null";
  std::visit(
      [&wire](const auto& f) {
        using T = std::decay_t<decltype(f)>;
        if constexpr (std::is_same_v<T, DaemonClientAttach>) {
          wire.pike_channel = "attach";
          wire.spec = f.spec;
        } else if constexpr (std::is_same_v<T, DaemonClientCommand>) {
          wire.pike_channel = "command";
          wire.req_id = f.req_id;
          wire.command.str = SerializeSessionCommandJson(f.command);
        } else if constexpr (std::is_same_v<T, DaemonClientDetach>) {
          wire.pike_channel = "detach";
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled daemon client frame");
        }
      },
      frame);
  return glz::write_json(wire).value_or("{}");
}

pike::Result<DaemonClientFrame> ParseDaemonClientFrame(std::string_view json) {
  DaemonClientWire wire{};
  if (const auto ec = glz::read<kLenient>(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      glz::format_error(ec, json));
  }
  if (wire.pike_channel == "attach") {
    return DaemonClientFrame{DaemonClientAttach{
        .spec = wire.spec.value_or(pike::session::SessionOpenSpec{}),
    }};
  }
  if (wire.pike_channel == "command") {
    PIKE_ASSIGN_OR_RETURN(pike::session::SessionCommand cmd,
                          ParseSessionCommandJson(wire.command.str));
    return DaemonClientFrame{DaemonClientCommand{
        .req_id = wire.req_id,
        .command = std::move(cmd),
    }};
  }
  if (wire.pike_channel == "detach") {
    return DaemonClientFrame{DaemonClientDetach{}};
  }
  return pike::Fail(
      pike::ErrorCode::kParseError,
      "unknown pike_channel client frame '" + wire.pike_channel + "'");
}

std::string SerializeDaemonServerFrame(const DaemonServerFrame& frame) {
  DaemonServerWire wire;
  wire.snapshot_event.str = "null";
  wire.event.str = "null";
  std::visit(
      [&wire](const auto& f) {
        using T = std::decay_t<decltype(f)>;
        if constexpr (std::is_same_v<T, DaemonServerAttached>) {
          wire.pike_channel = "attached";
          wire.ok = f.ok;
          wire.error_code = f.error_code;
          wire.error_message = f.error_message;
          if (f.ok) {
            wire.snapshot_event.str = SerializeReadModelEventJson(
                pike::session::ReadModelEvent{f.snapshot});
            wire.available_models = f.available_models;
            wire.active_tools = f.active_tools;
          }
        } else if constexpr (std::is_same_v<T, DaemonServerAck>) {
          wire.pike_channel = "ack";
          wire.req_id = f.req_id;
          wire.ok = f.ok;
          wire.error_code = f.error_code;
          wire.error_message = f.error_message;
        } else if constexpr (std::is_same_v<T, DaemonServerEvent>) {
          wire.pike_channel = "event";
          wire.event.str = SerializeReadModelEventJson(f.event);
        } else {
          static_assert(kAlwaysFalse<T>, "unhandled daemon server frame");
        }
      },
      frame);
  return glz::write_json(wire).value_or("{}");
}

pike::Result<DaemonServerFrame> ParseDaemonServerFrame(std::string_view json) {
  DaemonServerWire wire{};
  if (const auto ec = glz::read<kLenient>(wire, json); ec) {
    return pike::Fail(pike::ErrorCode::kParseError,
                      glz::format_error(ec, json));
  }
  if (wire.pike_channel == "attached") {
    DaemonServerAttached out{
        .ok = wire.ok,
        .error_code = std::move(wire.error_code),
        .error_message = std::move(wire.error_message),
        .available_models = std::move(wire.available_models),
        .active_tools = std::move(wire.active_tools),
    };
    if (out.ok && !wire.snapshot_event.str.empty() &&
        wire.snapshot_event.str != "null") {
      PIKE_ASSIGN_OR_RETURN(pike::session::ReadModelEvent ev,
                            ParseReadModelEventJson(wire.snapshot_event.str));
      if (auto* b = std::get_if<pike::session::ReadModelBase>(&ev)) {
        out.snapshot = std::move(*b);
      }
    }
    return DaemonServerFrame{std::move(out)};
  }
  if (wire.pike_channel == "ack") {
    return DaemonServerFrame{DaemonServerAck{
        .req_id = wire.req_id,
        .ok = wire.ok,
        .error_code = std::move(wire.error_code),
        .error_message = std::move(wire.error_message),
    }};
  }
  if (wire.pike_channel == "event") {
    PIKE_ASSIGN_OR_RETURN(pike::session::ReadModelEvent ev,
                          ParseReadModelEventJson(wire.event.str));
    return DaemonServerFrame{DaemonServerEvent{.event = std::move(ev)}};
  }
  return pike::Fail(
      pike::ErrorCode::kParseError,
      "unknown pike_channel server frame '" + wire.pike_channel + "'");
}

bool IsNativeChannelFirstLine(std::string_view json) {
  glz::generic doc{};
  if (glz::read<kLenient>(doc, json)) {
    return false;
  }
  return doc.is_object() && doc.contains("pike_channel");
}

}  // namespace pike::frontend
