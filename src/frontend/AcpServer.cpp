#include "pike/frontend/AcpServer.hpp"

#include "SessionMcpController.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/frontend/ReadModelWireCodec.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PolicyGate.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/RunOutcome.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/AlwaysFalse.hpp"
#include "pike/support/Version.hpp"

#include <glaze/glaze.hpp>

#include <fcntl.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace pike::frontend {

namespace acp_wire {

struct EmptyObjectWire {};

struct AgentInfoWire {
  std::string name{"pike"};
  std::string version{pike::kVersion};
};

struct PromptCapabilitiesWire {
  bool image{true};
};

struct AgentCapabilitiesWire {
  bool loadSession{true};
  PromptCapabilitiesWire promptCapabilities{};
};

struct InitializeResultWire {
  int protocolVersion{1};
  AgentInfoWire agentInfo{};
  AgentCapabilitiesWire agentCapabilities{};
};

struct AcpModelEntryWire {
  std::string modelId{};
  std::string name{};
  std::string provider{};
};

struct AcpModelsStateWire {
  std::string currentModelId{};
  std::vector<AcpModelEntryWire> availableModels{};
};

struct SessionNewParamsWire {
  std::optional<std::string> cwd{};
  glz::raw_json mcpServers{};
};

struct SessionLoadParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<std::string> cwd{};
  std::optional<bool> replayHistory{};
};

struct SessionOpenResultWire {
  std::string sessionId{};
  AcpModelsStateWire models{};
};

struct PromptBlockWire {
  std::string type{};
  std::optional<std::string> text{};
  std::optional<std::string> data{};
  std::optional<std::string> mimeType{};
  std::optional<std::string> mime_type{};
};

struct SessionPromptParamsWire {
  std::optional<std::string> sessionId{};
  glz::raw_json prompt{};
};

struct SessionPromptResultWire {
  std::string stopReason{};
  std::optional<std::string> errorMessage{};
};

struct SessionCancelParamsWire {
  std::optional<std::string> sessionId{};
};

struct SessionSetModelParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<std::string> modelId{};
  std::optional<std::string> model{};
};

struct SessionSetModelResultWire {
  std::string modelId{};
};

struct SessionSetThinkingParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<std::string> thinkingLevel{};
  std::optional<std::string> level{};
};

struct SessionSetThinkingResultWire {
  std::string thinkingLevel{};
};

struct SessionUndoParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<bool> restoreWorkspace{};
};

struct SessionUndoResultWire {
  std::string activeCursor{};
};

struct ResolvePermissionParamsWire {
  std::optional<std::string> sessionId{};
  std::optional<std::string> approvalId{};
  std::optional<std::string> optionId{};
};

struct TextContentWire {
  std::string type{"text"};
  std::string text{};
};

struct ImageContentWire {
  std::string type{"image"};
  std::string data{};
  std::string mimeType{};
};

struct ChunkUpdateWire {
  std::string sessionUpdate{};
  TextContentWire content{};
};

struct ImageChunkUpdateWire {
  std::string sessionUpdate{"user_message_chunk"};
  ImageContentWire content{};
};

struct ToolCallUpdateWire {
  std::string sessionUpdate{};
  std::string toolCallId{};
  std::optional<std::string> title{};
  std::optional<std::string> rawInput{};
  std::string status{};
  std::optional<std::vector<TextContentWire>> content{};
};

struct SubagentUpdateWire {
  std::string sessionUpdate{"subagent_update"};
  std::string agentId{};
  std::string role{};
  std::string status{};
  std::optional<std::string> worktreePath{};
  std::optional<std::string> summary{};
};

struct SessionUpdateParamsWire {
  std::string sessionId{};
  glz::raw_json update{};
};

struct PermissionOptionWire {
  std::string optionId{};
  std::string name{};
  std::string kind{};
};

struct PermissionToolCallWire {
  std::string toolCallId{};
  std::string title{};
  std::string toolName{};
  std::string riskCategory{};
  std::string reason{};
};

struct RequestPermissionParamsWire {
  std::string sessionId{};
  std::string approvalId{};
  PermissionToolCallWire toolCall{};
  std::vector<PermissionOptionWire> options{};
};

struct JsonRpcErrorBodyWire {
  int code{-32603};
  std::string message{};
};

struct JsonRpcResponseWire {
  std::string jsonrpc{"2.0"};
  glz::raw_json id{};
  glz::raw_json result{};
};

struct JsonRpcErrorResponseWire {
  std::string jsonrpc{"2.0"};
  glz::raw_json id{"null"};
  JsonRpcErrorBodyWire error{};
};

struct JsonRpcNotificationWire {
  std::string jsonrpc{"2.0"};
  std::string method{};
  glz::raw_json params{};
};

struct JsonRpcServerRequestWire {
  std::string jsonrpc{"2.0"};
  std::string id{};
  std::string method{};
  glz::raw_json params{};
};

struct RpcEnvelopeWire {
  std::optional<std::string> jsonrpc{};
  glz::raw_json id{};
  std::optional<std::string> method{};
  glz::raw_json params{};
  glz::raw_json result{};
  glz::raw_json error{};
};

}  // namespace acp_wire

namespace {

using namespace acp_wire;
constexpr glz::opts kLenient{.error_on_unknown_keys = false};

constexpr int kJsonRpcParseError = -32700;
constexpr int kJsonRpcInvalidRequest = -32600;
constexpr int kJsonRpcMethodNotFound = -32601;
constexpr int kJsonRpcInvalidParams = -32602;
constexpr int kJsonRpcInternalError = -32603;

std::string EmptyResultJson() {
  return glz::write_json(EmptyObjectWire{}).value_or("{}");
}

std::string MapAcpStopReason(pike::session::RunOutcome outcome,
                             pike::ai::FinishReason finish_reason) {
  switch (outcome) {
    case pike::session::RunOutcome::kAborted:
      return "cancelled";
    case pike::session::RunOutcome::kError:
      return "error";
    case pike::session::RunOutcome::kCompleted:
      return finish_reason == pike::ai::FinishReason::kLength ? "max_tokens"
                                                              : "end_turn";
  }
  return "end_turn";
}

std::string MapSubagentStatus(pike::session::SubagentLifecycle status) {
  switch (status) {
    case pike::session::SubagentLifecycle::kRunning:
      return "running";
    case pike::session::SubagentLifecycle::kCompleted:
      return "completed";
    case pike::session::SubagentLifecycle::kAborted:
      return "cancelled";
    case pike::session::SubagentLifecycle::kError:
      return "failed";
  }
  return "running";
}

pike::session::ApprovalDecision MapPermissionOption(std::string_view option) {
  if (option == "allow_once" || option == "approve_once" || option == "allow") {
    return pike::session::ApprovalDecision::kApproveOnce;
  }
  if (option == "allow_always" || option == "approve_session" ||
      option == "always") {
    return pike::session::ApprovalDecision::kApproveForSession;
  }
  return pike::session::ApprovalDecision::kReject;
}

}  // namespace

struct AcpServer::Impl {
  struct PendingPermissionReq {
    std::string session_id{};
    std::string approval_id{};
  };

  // An unresolved ACP `session/prompt` request. `queued_id` is 0 when the
  // prompt started a run directly; otherwise it is the `QueuedPrompt::id` the
  // coordinator assigned when the prompt was queued behind an active run. The
  // raw (unexpanded) prompt is kept so a re-kick never re-expands an already
  // expanded skill / prompt template.
  struct PendingAcpPrompt {
    std::string rpc_id{};
    std::uint64_t queued_id{0};
    std::string raw_prompt{};
    std::vector<pike::ai::ImageBlock> images{};
  };

  struct AttachedSession {
    std::string session_id{};
    pike::session::SessionCoordinator* coordinator{nullptr};
    pike::session::ReadModelSubscription sub{};
    std::deque<PendingAcpPrompt> pending_prompts{};
  };

  pike::session::WorkspaceEngine& engine;
  std::vector<pike::ai::ModelInfo> available_models{};
  OutputCallback output{};
  SessionMcpController* shared_mcp_controller{nullptr};
  std::unique_ptr<SessionMcpController> owned_mcp_controller{};
  std::unordered_map<std::string, std::unique_ptr<AttachedSession>> attached{};
  std::unordered_map<std::string, PendingPermissionReq> pending_permissions{};
  std::uint64_t next_server_req_seq{1};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};

  Impl(pike::session::WorkspaceEngine& eng,
       std::vector<pike::ai::ModelInfo> models, OutputCallback out_cb,
       SessionMcpController* mcp_ctrl)
      : engine(eng),
        available_models(std::move(models)),
        output(std::move(out_cb)),
        shared_mcp_controller(mcp_ctrl) {
    if (shared_mcp_controller == nullptr) {
      owned_mcp_controller = std::make_unique<SessionMcpController>(
          engine, SessionMcpController::Options{.async_startup = true});
    }
  }

  ~Impl() {
    *alive = false;
    for (auto& [_, sess] : attached) {
      sess->sub.Reset();
      DrainPendingPromptsAsCancelled(*sess);
    }
    attached.clear();
    pending_permissions.clear();
    if (owned_mcp_controller != nullptr) {
      owned_mcp_controller->ShutdownAll();
    }
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  SessionMcpController& ActiveMcpController() noexcept {
    return shared_mcp_controller != nullptr ? *shared_mcp_controller
                                            : *owned_mcp_controller;
  }

  void EmitLine(const std::string& json) {
    if (output) {
      output(json);
    }
  }

  void SendResult(std::string_view raw_id, std::string raw_result_json) {
    if (raw_id.empty()) {
      return;
    }
    JsonRpcResponseWire resp;
    resp.id.str = std::string{raw_id};
    resp.result.str = std::move(raw_result_json);
    EmitLine(glz::write_json(resp).value_or("{}"));
  }

  void SendError(std::string_view raw_id, int code, std::string message) {
    JsonRpcErrorResponseWire resp;
    resp.id.str = raw_id.empty() ? std::string{"null"} : std::string{raw_id};
    resp.error =
        JsonRpcErrorBodyWire{.code = code, .message = std::move(message)};
    EmitLine(glz::write_json(resp).value_or("{}"));
  }

  void SendSessionUpdate(std::string_view session_id, std::string update_json) {
    SessionUpdateParamsWire params;
    params.sessionId = std::string{session_id};
    params.update.str = std::move(update_json);
    JsonRpcNotificationWire notif;
    notif.method = "session/update";
    notif.params.str = glz::write_json(params).value_or("{}");
    EmitLine(glz::write_json(notif).value_or("{}"));
  }

  void ErasePendingPermissions(std::string_view session_id,
                               std::string_view approval_id = {}) {
    for (auto it = pending_permissions.begin();
         it != pending_permissions.end();) {
      if (it->second.session_id == session_id &&
          (approval_id.empty() || it->second.approval_id == approval_id)) {
        it = pending_permissions.erase(it);
      } else {
        ++it;
      }
    }
  }

  void DrainPendingPromptsAsCancelled(AttachedSession& sess) {
    if (sess.pending_prompts.empty()) {
      return;
    }
    const std::string cancelled_json =
        glz::write_json(SessionPromptResultWire{.stopReason = "cancelled"})
            .value_or("{}");
    while (!sess.pending_prompts.empty()) {
      const std::string rpc_id = std::move(sess.pending_prompts.front().rpc_id);
      sess.pending_prompts.pop_front();
      SendResult(rpc_id, cancelled_json);
    }
  }

  void FailQueueRestoration(AttachedSession& sess, std::string diagnostic) {
    SendError("", kJsonRpcInternalError, diagnostic);
    // Interrupt first: its Aborted notification only drains pending RPCs and
    // never requeues them. Close afterwards so the terminal RunFinished patch
    // cannot overwrite Closed with Idle and no new prompt can be admitted.
    if (const pike::Status st = sess.coordinator->Submit(
            pike::session::SessionCommand{pike::session::InterruptRun{}});
        !st.has_value()) {
      SendError("", kJsonRpcInternalError,
                diagnostic + "; interrupt failed: " + st.error().message);
    }
    if (const pike::Status st = sess.coordinator->Submit(
            pike::session::SessionCommand{pike::session::CloseSession{}});
        !st.has_value()) {
      SendError("", kJsonRpcInternalError,
                diagnostic + "; session close failed: " + st.error().message);
    }
  }

  // Submits an ACP-owned prompt and tracks `entry` until its run finishes.
  // Returns the synchronous Submit status; on failure `entry` is untracked.
  pike::Status SubmitAcpPrompt(AttachedSession& sess, PendingAcpPrompt entry,
                               pike::session::PromptDelivery delivery) {
    const bool enqueues = sess.coordinator->Snapshot().status ==
                          pike::session::SessionStatus::kRunning;
    pike::session::SessionCommand command{pike::session::SubmitPrompt{
        .prompt = entry.raw_prompt,
        .images = entry.images,
        .delivery = delivery,
        .restore_queued_id = enqueues ? entry.queued_id : 0,
    }};
    if (enqueues) {
      PIKE_TRY(sess.coordinator->Submit(command));
      const auto& queued = sess.coordinator->Snapshot().queued_prompts;
      entry.queued_id = queued.empty() ? 0 : queued.back().id;
      sess.pending_prompts.push_back(std::move(entry));
      return pike::Ok();
    }
    // Track before submitting: a synchronous adapter may finish the run (and
    // publish RunFinished) inside Submit.
    entry.queued_id = 0;
    const std::string rpc_id = entry.rpc_id;
    sess.pending_prompts.push_back(std::move(entry));
    const pike::Status st = sess.coordinator->Submit(command);
    if (!st.has_value()) {
      const auto it = std::find_if(
          sess.pending_prompts.rbegin(), sess.pending_prompts.rend(),
          [&rpc_id](const PendingAcpPrompt& p) {
            return p.queued_id == 0 && p.rpc_id == rpc_id;
          });
      if (it != sess.pending_prompts.rend()) {
        sess.pending_prompts.erase(std::next(it).base());
      }
    }
    return st;
  }

  AcpModelsStateWire BuildModelsState(
      const pike::session::ReadModelBase& snap) const {
    AcpModelsStateWire state;
    state.currentModelId = snap.model;
    for (const pike::ai::ModelInfo& m : available_models) {
      const std::string full_id =
          m.provider.empty() ? m.id : (m.provider + "/" + m.id);
      state.availableModels.push_back(AcpModelEntryWire{
          .modelId = full_id,
          .name = m.name.empty() ? m.id : m.name,
          .provider = m.provider,
      });
    }
    return state;
  }

  void ReplayUserContentBlock(std::string_view session_id,
                              const pike::ai::ContentBlock& blk) {
    std::visit(
        [this, session_id](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            if (!item.text.empty()) {
              SendSessionUpdate(
                  session_id,
                  glz::write_json(
                      ChunkUpdateWire{.sessionUpdate = "user_message_chunk",
                                      .content = {.text = item.text}})
                      .value_or("{}"));
            }
          } else if constexpr (std::is_same_v<T, pike::ai::ImageBlock>) {
            SendSessionUpdate(
                session_id,
                glz::write_json(ImageChunkUpdateWire{
                                    .content = {.data = item.data,
                                                .mimeType = item.mime_type}})
                    .value_or("{}"));
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled user content block");
          }
        },
        blk);
  }

  void ReplayAssistantBlock(
      std::string_view session_id, std::string_view stop_reason,
      const pike::ai::AssistantBlock& blk,
      const std::unordered_map<std::string, bool>& tool_outcomes,
      std::unordered_set<std::string>& emitted_tool_ids) {
    std::visit(
        [this, session_id, stop_reason, &tool_outcomes,
         &emitted_tool_ids](const auto& item) {
          using T = std::decay_t<decltype(item)>;
          if constexpr (std::is_same_v<T, pike::ai::ThinkingBlock>) {
            if (!item.thinking.empty()) {
              SendSessionUpdate(
                  session_id,
                  glz::write_json(
                      ChunkUpdateWire{.sessionUpdate = "agent_thought_chunk",
                                      .content = {.text = item.thinking}})
                      .value_or("{}"));
            }
          } else if constexpr (std::is_same_v<T, pike::ai::TextBlock>) {
            if (!item.text.empty()) {
              SendSessionUpdate(
                  session_id,
                  glz::write_json(
                      ChunkUpdateWire{.sessionUpdate = "agent_message_chunk",
                                      .content = {.text = item.text}})
                      .value_or("{}"));
            }
          } else if constexpr (std::is_same_v<T, pike::ai::ToolUseBlock>) {
            emitted_tool_ids.insert(item.id);
            std::string status = "in_progress";
            if (const auto it = tool_outcomes.find(item.id);
                it != tool_outcomes.end()) {
              status = it->second ? "completed" : "failed";
            } else if (stop_reason == "aborted" || stop_reason == "error") {
              status = "failed";
            }
            SendSessionUpdate(
                session_id,
                glz::write_json(ToolCallUpdateWire{.sessionUpdate = "tool_call",
                                                   .toolCallId = item.id,
                                                   .title = item.name,
                                                   .rawInput = item.input_json,
                                                   .status = std::move(status)})
                    .value_or("{}"));
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled assistant block");
          }
        },
        blk);
  }

  static std::string ResolveInitialReplayToolStatus(
      const std::unordered_map<std::string, bool>& tool_outcomes,
      const std::string& tc_id, std::string_view stop_reason) {
    if (const auto it = tool_outcomes.find(tc_id); it != tool_outcomes.end()) {
      return it->second ? "completed" : "failed";
    }
    if (stop_reason == "aborted" || stop_reason == "error") {
      return "failed";
    }
    return "in_progress";
  }

  void ReplayUserPromptRecord(std::string_view session_id,
                              const pike::session::UserPromptRecord& rec) {
    if (!rec.content_blocks.empty()) {
      const bool saw_text_block =
          std::any_of(rec.content_blocks.begin(), rec.content_blocks.end(),
                      [](const pike::ai::ContentBlock& blk) {
                        return std::holds_alternative<pike::ai::TextBlock>(blk);
                      });
      if (!saw_text_block && !rec.text.empty()) {
        SendSessionUpdate(
            session_id,
            glz::write_json(
                ChunkUpdateWire{.sessionUpdate = "user_message_chunk",
                                .content = {.text = rec.text}})
                .value_or("{}"));
      }
      for (const pike::ai::ContentBlock& blk : rec.content_blocks) {
        ReplayUserContentBlock(session_id, blk);
      }
      return;
    }
    if (!rec.text.empty()) {
      SendSessionUpdate(
          session_id,
          glz::write_json(ChunkUpdateWire{.sessionUpdate = "user_message_chunk",
                                          .content = {.text = rec.text}})
              .value_or("{}"));
    }
  }

  void ReplayAssistantTurnRecord(
      std::string_view session_id,
      const pike::session::AssistantTurnRecord& rec,
      const std::unordered_map<std::string, bool>& tool_outcomes) {
    std::unordered_set<std::string> emitted_tool_ids;
    if (!rec.blocks.empty()) {
      for (const pike::ai::AssistantBlock& blk : rec.blocks) {
        ReplayAssistantBlock(session_id, rec.stop_reason, blk, tool_outcomes,
                             emitted_tool_ids);
      }
    } else {
      if (!rec.reasoning.empty()) {
        SendSessionUpdate(
            session_id,
            glz::write_json(
                ChunkUpdateWire{.sessionUpdate = "agent_thought_chunk",
                                .content = {.text = rec.reasoning}})
                .value_or("{}"));
      }
      if (!rec.text.empty()) {
        SendSessionUpdate(
            session_id,
            glz::write_json(
                ChunkUpdateWire{.sessionUpdate = "agent_message_chunk",
                                .content = {.text = rec.text}})
                .value_or("{}"));
      }
    }
    for (const pike::session::ToolCallRecord& tc : rec.tool_calls) {
      if (emitted_tool_ids.contains(tc.id)) {
        continue;
      }
      SendSessionUpdate(
          session_id,
          glz::write_json(
              ToolCallUpdateWire{.sessionUpdate = "tool_call",
                                 .toolCallId = tc.id,
                                 .title = tc.name,
                                 .rawInput = tc.arguments,
                                 .status = ResolveInitialReplayToolStatus(
                                     tool_outcomes, tc.id, rec.stop_reason)})
              .value_or("{}"));
    }
  }

  void ReplayHistoryUpdates(std::string_view session_id,
                            const pike::session::ReadModelBase& snap) {
    using namespace pike::session;
    const std::vector<const ReadRecord*> lineage = ActiveLineageRecords(snap);

    std::unordered_map<std::string, bool> tool_outcomes;
    for (const ReadRecord* entry : lineage) {
      if (entry == nullptr) {
        continue;
      }
      if (const auto* exec = std::get_if<ToolExecutionRecord>(&entry->record)) {
        tool_outcomes.insert_or_assign(exec->tool_call_id, exec->success);
      }
    }

    for (const ReadRecord* entry : lineage) {
      if (entry == nullptr) {
        continue;
      }
      std::visit(
          [this, session_id, &tool_outcomes](const auto& rec) {
            using T = std::decay_t<decltype(rec)>;
            if constexpr (std::is_same_v<T, UserPromptRecord>) {
              ReplayUserPromptRecord(session_id, rec);
            } else if constexpr (std::is_same_v<T, AssistantTurnRecord>) {
              ReplayAssistantTurnRecord(session_id, rec, tool_outcomes);
            } else if constexpr (std::is_same_v<T, ToolExecutionRecord>) {
              SendSessionUpdate(
                  session_id,
                  glz::write_json(
                      ToolCallUpdateWire{
                          .sessionUpdate = "tool_call_update",
                          .toolCallId = rec.tool_call_id,
                          .status = rec.success ? "completed" : "failed",
                          .content =
                              std::vector<TextContentWire>{
                                  {.text = rec.content}}})
                      .value_or("{}"));
            } else if constexpr (std::is_same_v<T, SubagentExecutionRecord>) {
              SendSessionUpdate(
                  session_id,
                  glz::write_json(
                      SubagentUpdateWire{
                          .agentId = rec.child_session_id,
                          .role = rec.agent_role,
                          .status = rec.success ? "completed" : "failed",
                          .summary = rec.result_summary})
                      .value_or("{}"));
            } else if constexpr (std::is_same_v<T, SessionGenesisRecord> ||
                                 std::is_same_v<T, RuntimeContextDeltaRecord> ||
                                 std::is_same_v<T, UserBashRecord> ||
                                 std::is_same_v<T, ModelChangeRecord> ||
                                 std::is_same_v<T, ThinkingLevelChangeRecord> ||
                                 std::is_same_v<T, UsageRecord> ||
                                 std::is_same_v<T, BranchSummaryRecord> ||
                                 std::is_same_v<T, CompactionBoundaryRecord> ||
                                 std::is_same_v<T, LabelRecord> ||
                                 std::is_same_v<T, SessionInfoRecord> ||
                                 std::is_same_v<T, CheckpointRecord>) {
              // Non-replay bookkeeping records.
            } else {
              static_assert(kAlwaysFalse<T>, "unhandled record replay");
            }
          },
          entry->record);
    }
  }

  void ScheduleQueueReconciliation(
      const std::string& session_id,
      std::vector<pike::session::QueuedPrompt> expected) {
    const std::shared_ptr<bool> alive_ref = alive;
    (void)engine.Loop().ScheduleTimerAfter(
        std::chrono::milliseconds{0},
        [this, alive_ref, session_id, expected = std::move(expected)]() {
          if (!*alive_ref) {
            return;
          }
          const auto it = attached.find(session_id);
          if (it == attached.end()) {
            return;
          }
          ReconcileQueuedPrompts(*it->second, expected);
        });
  }

  void ReconcileQueuedPrompts(
      AttachedSession& sess,
      const std::vector<pike::session::QueuedPrompt>& expected) {
    if (sess.pending_prompts.empty() || sess.coordinator == nullptr) {
      return;
    }
    const auto& snap = sess.coordinator->Snapshot();
    if (snap.status == pike::session::SessionStatus::kRunning ||
        snap.status == pike::session::SessionStatus::kClosed) {
      return;
    }
    const std::vector<pike::session::QueuedPrompt> leftovers =
        snap.queued_prompts;
    if (leftovers.size() != expected.size() ||
        !std::equal(leftovers.begin(), leftovers.end(), expected.begin(),
                    [](const pike::session::QueuedPrompt& a,
                       const pike::session::QueuedPrompt& b) {
                      return a.id == b.id;
                    })) {
      // Another ACP subscriber already rebuilt this queue, or a newer queue
      // state supersedes this deferred notification.
      return;
    }
    if (leftovers.empty()) {
      return;
    }

    if (const pike::Status st = sess.coordinator->Submit(
            pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
        !st.has_value()) {
      FailQueueRestoration(sess, "queue restoration failed while clearing: " +
                                     st.error().message);
      return;
    }
    // Restore every later entry before starting the first. A synchronous
    // adapter may finish the first run inside Submit; it must observe a full,
    // stable queue rather than a half-rebuilt one.
    for (std::size_t i = 1; i < leftovers.size(); ++i) {
      const pike::session::QueuedPrompt& qp = leftovers[i];
      const pike::Status st = sess.coordinator->Submit(
          pike::session::SessionCommand{pike::session::SubmitPrompt{
              .prompt = qp.raw_text,
              .images = qp.images,
              .delivery = qp.delivery,
              .queue_only = true,
              .restore_queued_id = qp.id,
          }});
      if (!st.has_value()) {
        FailQueueRestoration(
            sess, "queue restoration failed for queued prompt " +
                      std::to_string(qp.id) + ": " + st.error().message);
        return;
      }
    }
    const pike::session::QueuedPrompt& first = leftovers.front();
    if (const pike::Status st = sess.coordinator->Submit(
            pike::session::SessionCommand{pike::session::SubmitPrompt{
                .prompt = first.raw_text,
                .images = first.images,
                .delivery = first.delivery,
            }});
        !st.has_value()) {
      FailQueueRestoration(
          sess, "queue restoration failed while restarting prompt " +
                    std::to_string(first.id) + ": " + st.error().message);
    }
  }

  void HandleRunFinished(AttachedSession& sess,
                         const pike::session::RunFinished& p) {
    ErasePendingPermissions(sess.session_id);
    if (sess.pending_prompts.empty()) {
      return;
    }

    if (p.outcome == pike::session::RunOutcome::kAborted) {
      if (sess.coordinator != nullptr) {
        const auto& snap = sess.coordinator->Snapshot();
        if (!snap.queued_prompts.empty()) {
          (void)sess.coordinator->Submit(pike::session::SessionCommand{
              pike::session::ClearQueuedPrompts{}});
        }
      }
      DrainPendingPromptsAsCancelled(sess);
      return;
    }

    // The finished run absorbed every pending ACP prompt that is no longer in
    // the coordinator queue (`queued_id == 0` started the run itself). Match by
    // `QueuedPrompt::id`, never by queue length: background notifications and
    // other clients' prompts share the queue.
    std::vector<pike::session::QueuedPrompt> leftovers;
    if (sess.coordinator != nullptr) {
      leftovers = sess.coordinator->Snapshot().queued_prompts;
    }
    const auto still_queued = [&leftovers](std::uint64_t queued_id) {
      return queued_id != 0 &&
             std::any_of(leftovers.begin(), leftovers.end(),
                         [queued_id](const pike::session::QueuedPrompt& qp) {
                           return qp.id == queued_id;
                         });
    };

    SessionPromptResultWire res{
        .stopReason = MapAcpStopReason(p.outcome, p.finish_reason),
    };
    if (p.outcome == pike::session::RunOutcome::kError &&
        !p.error_message.empty()) {
      res.errorMessage = p.error_message;
    }
    const std::string res_json = glz::write_json(res).value_or("{}");

    std::vector<std::string> completed;
    std::deque<PendingAcpPrompt> unabsorbed;
    for (PendingAcpPrompt& entry : sess.pending_prompts) {
      if (still_queued(entry.queued_id)) {
        unabsorbed.push_back(std::move(entry));
      } else {
        completed.push_back(std::move(entry.rpc_id));
      }
    }
    sess.pending_prompts.clear();
    for (const std::string& rpc_id : completed) {
      SendResult(rpc_id, res_json);
    }

    // Queued ACP prompts left behind by a run that ended early never drain on
    // their own. Re-queue in order, re-submitting ACP prompts from their raw
    // text (the queued copy is already expanded) and keeping other entries'
    // raw text; the first ACP prompt starts the next run.
    if (unabsorbed.empty() || sess.coordinator == nullptr) {
      sess.pending_prompts = std::move(unabsorbed);
      return;
    }
    sess.pending_prompts = std::move(unabsorbed);
    ScheduleQueueReconciliation(sess.session_id, std::move(leftovers));
  }

  void HandleSessionPatch(AttachedSession& sess,
                          const pike::session::ReadModelPatch& patch) {
    using namespace pike::session;
    const std::string sid = sess.session_id;
    std::visit(
        [this, &sess, &sid](const auto& p) {
          using T = std::decay_t<decltype(p)>;
          if constexpr (std::is_same_v<T, AssistantTextDelta>) {
            SendSessionUpdate(
                sid, glz::write_json(
                         ChunkUpdateWire{.sessionUpdate = "agent_message_chunk",
                                         .content = {.text = p.text}})
                         .value_or("{}"));
          } else if constexpr (std::is_same_v<T, AssistantReasoningDelta>) {
            SendSessionUpdate(
                sid, glz::write_json(
                         ChunkUpdateWire{.sessionUpdate = "agent_thought_chunk",
                                         .content = {.text = p.text}})
                         .value_or("{}"));
          } else if constexpr (std::is_same_v<T, ToolStarted>) {
            SendSessionUpdate(
                sid, glz::write_json(
                         ToolCallUpdateWire{.sessionUpdate = "tool_call",
                                            .toolCallId = p.tool.tool_call_id,
                                            .title = p.tool.tool_name,
                                            .rawInput = p.tool.arguments_json,
                                            .status = "in_progress"})
                         .value_or("{}"));
          } else if constexpr (std::is_same_v<T, ToolOutputDelta>) {
            SendSessionUpdate(
                sid, glz::write_json(
                         ToolCallUpdateWire{.sessionUpdate = "tool_call_update",
                                            .toolCallId = p.tool_call_id,
                                            .status = "in_progress",
                                            .content =
                                                std::vector<TextContentWire>{
                                                    {.text = p.text}}})
                         .value_or("{}"));
          } else if constexpr (std::is_same_v<T, ToolCompleted>) {
            if (const auto* exec =
                    std::get_if<ToolExecutionRecord>(&p.record)) {
              SendSessionUpdate(
                  sid, glz::write_json(
                           ToolCallUpdateWire{
                               .sessionUpdate = "tool_call_update",
                               .toolCallId = p.tool_call_id,
                               .status = exec->success ? "completed" : "failed",
                               .content =
                                   std::vector<TextContentWire>{
                                       {.text = exec->content}}})
                           .value_or("{}"));
            }
          } else if constexpr (std::is_same_v<T, SubagentStateChanged>) {
            SendSessionUpdate(
                sid,
                glz::write_json(
                    SubagentUpdateWire{
                        .agentId = p.subagent.agent_id,
                        .role = p.subagent.role,
                        .status = MapSubagentStatus(p.subagent.status),
                        .worktreePath =
                            p.subagent.worktree_path.empty()
                                ? std::nullopt
                                : std::optional<
                                      std::string>{p.subagent.worktree_path},
                        .summary =
                            p.subagent.result_summary.empty()
                                ? std::nullopt
                                : std::optional<
                                      std::string>{p.subagent.result_summary}})
                    .value_or("{}"));
          } else if constexpr (std::is_same_v<T, ApprovalRequested>) {
            const std::string bare_id =
                "perm-" + std::to_string(next_server_req_seq++);
            pending_permissions.insert_or_assign(
                bare_id, PendingPermissionReq{
                             .session_id = sid,
                             .approval_id = p.approval.approval_id,
                         });
            RequestPermissionParamsWire perm_params{
                .sessionId = sid,
                .approvalId = p.approval.approval_id,
                .toolCall =
                    PermissionToolCallWire{
                        .toolCallId = p.approval.tool_call_id,
                        .title = p.approval.summary,
                        .toolName = p.approval.tool_name,
                        .riskCategory = p.approval.risk_category,
                        .reason = p.approval.reason,
                    },
                .options =
                    {
                        {.optionId = "allow_once",
                         .name = "Approve once",
                         .kind = "allow_once"},
                        {.optionId = "allow_always",
                         .name = "Always allow in session",
                         .kind = "allow_always"},
                        {.optionId = "reject_once",
                         .name = "Reject",
                         .kind = "reject_once"},
                    },
            };
            JsonRpcServerRequestWire srv_req{
                .id = bare_id,
                .method = "session/request_permission",
            };
            srv_req.params.str = glz::write_json(perm_params).value_or("{}");
            EmitLine(glz::write_json(srv_req).value_or("{}"));
          } else if constexpr (std::is_same_v<T, ApprovalResolved>) {
            ErasePendingPermissions(sid, p.approval_id);
          } else if constexpr (std::is_same_v<T, RunFinished>) {
            HandleRunFinished(sess, p);
          } else if constexpr (std::is_same_v<T, SessionReplaced>) {
            ErasePendingPermissions(sid);
          } else if constexpr (std::is_same_v<T, SessionClosed>) {
            ErasePendingPermissions(sid);
            DrainPendingPromptsAsCancelled(sess);
          } else if constexpr (std::is_same_v<T, PromptAdmitted> ||
                               std::is_same_v<T, QueuedPromptsChanged> ||
                               std::is_same_v<T, RecordAppended> ||
                               std::is_same_v<T, ToolPhaseChanged> ||
                               std::is_same_v<T, UserBashOutputDelta> ||
                               std::is_same_v<T, BranchSwitched> ||
                               std::is_same_v<T, InterruptRequested> ||
                               std::is_same_v<T, RecoveryRetryScheduled> ||
                               std::is_same_v<T, RecoveryRetryCountdown> ||
                               std::is_same_v<T, RecoveryRetryStarted> ||
                               std::is_same_v<T, CompactionStarted> ||
                               std::is_same_v<T, CompactionFinished> ||
                               std::is_same_v<T, SessionSettingsChanged> ||
                               std::is_same_v<T, SessionExported> ||
                               std::is_same_v<T, ResourcesReloaded> ||
                               std::is_same_v<T, McpStateUpdated> ||
                               std::is_same_v<T, BackgroundProcessesUpdated> ||
                               std::is_same_v<T, WorkspaceRestored>) {
            (void)p;
          } else {
            static_assert(kAlwaysFalse<T>, "unhandled ACP patch");
          }
        },
        patch.payload);
  }

  AttachedSession* EnsureAttached(
      const std::string& session_id,
      pike::session::SessionCoordinator* coordinator) {
    if (const auto it = attached.find(session_id); it != attached.end()) {
      return it->second.get();
    }
    auto entry = std::make_unique<AttachedSession>();
    entry->session_id = session_id;
    entry->coordinator = coordinator;
    AttachedSession* raw = entry.get();
    const std::shared_ptr<bool> alive_ref = alive;
    entry->sub = coordinator->Subscribe(
        256, [this, alive_ref, raw](const pike::session::ReadModelEvent& ev) {
          if (!*alive_ref) {
            return;
          }
          if (const auto* patch =
                  std::get_if<pike::session::ReadModelPatch>(&ev)) {
            HandleSessionPatch(*raw, *patch);
          }
        });
    (void)entry->sub.Drain();
    attached.emplace(session_id, std::move(entry));
    return raw;
  }

  AttachedSession* ResolveSession(std::string_view session_id) {
    if (session_id.empty()) {
      return nullptr;
    }
    if (const auto it = attached.find(std::string{session_id});
        it != attached.end()) {
      return it->second.get();
    }
    if (auto* coord = engine.GetSession(session_id); coord != nullptr) {
      return EnsureAttached(std::string{session_id}, coord);
    }
    return nullptr;
  }

  void HandleClientResponse(const RpcEnvelopeWire& env) {
    if (env.id.str.empty()) {
      return;
    }
    std::string req_id;
    if (glz::read_json(req_id, env.id.str)) {
      req_id = env.id.str;
    }
    const auto it = pending_permissions.find(req_id);
    if (it == pending_permissions.end()) {
      return;
    }
    const PendingPermissionReq pending = it->second;
    pending_permissions.erase(it);

    std::string option_id = "reject_once";
    if (!env.result.str.empty()) {
      glz::generic doc{};
      if (!glz::read<kLenient>(doc, env.result.str) && doc.is_object()) {
        if (doc.contains("optionId") && doc["optionId"].is_string()) {
          option_id = doc["optionId"].get<std::string>();
        } else if (doc.contains("outcome") && doc["outcome"].is_object()) {
          const auto& out_obj = doc["outcome"];
          if (out_obj.contains("optionId") && out_obj["optionId"].is_string()) {
            option_id = out_obj["optionId"].get<std::string>();
          } else if (out_obj.contains("outcome") &&
                     out_obj["outcome"].is_string() &&
                     out_obj["outcome"].get<std::string>() == "cancelled") {
            option_id = "reject_once";
          }
        }
      }
    }
    if (AttachedSession* sess = ResolveSession(pending.session_id);
        sess != nullptr && sess->coordinator != nullptr) {
      (void)sess->coordinator->Submit(
          pike::session::SessionCommand{pike::session::ResolveApproval{
              .approval_id = pending.approval_id,
              .decision = MapPermissionOption(option_id),
          }});
    }
  }

  void HandleSessionNew(std::string_view id, std::string_view params_json) {
    SessionNewParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams, "invalid session/new params");
      return;
    }
    auto parsed_mcp = ParseAcpMcpServers(params.mcpServers.str);
    if (!parsed_mcp.has_value()) {
      SendError(id, kJsonRpcInvalidParams, parsed_mcp.error().message);
      return;
    }

    pike::session::SessionOpenSpec spec = pike::session::SessionOpenSpec::New();
    const std::string cwd = params.cwd.value_or("");
    if (!cwd.empty()) {
      spec.cwd = cwd;
    }
    // When explicit `mcpServers` are provided on `session/new`, start them
    // synchronously so they are immediately registered before a subsequent
    // `session/prompt`; otherwise use the controller's default startup mode.
    const std::optional<bool> async_override =
        parsed_mcp->empty() ? std::nullopt : std::optional<bool>{false};
    auto opened = ActiveMcpController().OpenSession(
        std::move(spec), std::move(*parsed_mcp), async_override);
    if (!opened.has_value()) {
      SendError(id, kJsonRpcInternalError, opened.error().message);
      return;
    }
    const auto& snap = (*opened)->Snapshot();
    const std::string sid = snap.session_id;
    SessionOpenResultWire res{
        .sessionId = sid,
        .models = BuildModelsState(snap),
    };
    (void)EnsureAttached(sid, *opened);
    SendResult(id, glz::write_json(res).value_or("{}"));
  }

  void HandleSessionLoad(std::string_view id, std::string_view params_json) {
    SessionLoadParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/load requires non-empty sessionId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      SendError(id, kJsonRpcInvalidParams,
                "session/load requires non-empty sessionId");
      return;
    }
    pike::session::SessionOpenSpec spec =
        pike::session::SessionOpenSpec::Open(sid);
    const std::string cwd = params.cwd.value_or("");
    if (!cwd.empty()) {
      spec.cwd = cwd;
    }
    auto opened = ActiveMcpController().OpenSession(std::move(spec));
    if (!opened.has_value()) {
      SendError(id, kJsonRpcInvalidParams, opened.error().message);
      return;
    }
    const auto& snap = (*opened)->Snapshot();
    const std::string resolved_sid = snap.session_id;
    (void)EnsureAttached(resolved_sid, *opened);
    if (params.replayHistory.value_or(true)) {
      ReplayHistoryUpdates(resolved_sid, snap);
    }
    SessionOpenResultWire res{
        .sessionId = resolved_sid,
        .models = BuildModelsState(snap),
    };
    SendResult(id, glz::write_json(res).value_or("{}"));
  }

  static bool ParseAcpPromptPayload(std::string_view raw_prompt,
                                    std::string& prompt_text,
                                    std::vector<pike::ai::ImageBlock>& images) {
    if (raw_prompt.empty()) {
      return false;
    }
    if (raw_prompt.front() == '"') {
      std::string direct;
      if (glz::read_json(direct, raw_prompt)) {
        return false;
      }
      prompt_text = std::move(direct);
      return true;
    }
    std::vector<PromptBlockWire> blocks;
    if (glz::read<kLenient>(blocks, raw_prompt)) {
      return false;
    }
    for (const PromptBlockWire& blk : blocks) {
      if (blk.type == "text") {
        const std::string txt = blk.text.value_or("");
        if (!prompt_text.empty() && !txt.empty()) {
          prompt_text.push_back('\n');
        }
        prompt_text += txt;
      } else if (blk.type == "image") {
        const std::string data = blk.data.value_or("");
        if (!data.empty()) {
          const std::string mime =
              blk.mimeType.value_or(blk.mime_type.value_or("image/png"));
          images.push_back(
              pike::ai::ImageBlock{.data = data, .mime_type = mime});
        }
      }
    }
    return true;
  }

  void HandleSessionPrompt(std::string_view id, std::string_view params_json) {
    SessionPromptParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/prompt requires sessionId and prompt");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    std::string prompt_text;
    std::vector<pike::ai::ImageBlock> images;
    if (sid.empty() ||
        !ParseAcpPromptPayload(params.prompt.str, prompt_text, images)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/prompt requires sessionId and prompt array");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    const pike::Status st =
        id.empty() ? sess->coordinator->Submit(pike::session::SessionCommand{
                         pike::session::SubmitPrompt{
                             .prompt = std::move(prompt_text),
                             .images = std::move(images),
                         }})
                   : SubmitAcpPrompt(*sess,
                                     PendingAcpPrompt{
                                         .rpc_id = std::string{id},
                                         .raw_prompt = std::move(prompt_text),
                                         .images = std::move(images),
                                     },
                                     pike::session::PromptDelivery::kSteer);
    if (!st.has_value()) {
      SendError(id, kJsonRpcInvalidParams, st.error().message);
    }
  }

  void HandleSessionCancel(std::string_view id, std::string_view params_json) {
    SessionCancelParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      if (!id.empty()) {
        SendError(id, kJsonRpcInvalidParams,
                  "session/cancel requires sessionId");
      }
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      if (!id.empty()) {
        SendError(id, kJsonRpcInvalidParams,
                  "session/cancel requires sessionId");
      }
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      if (!id.empty()) {
        SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      }
      return;
    }
    ErasePendingPermissions(sid);
    (void)sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
    (void)sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::InterruptRun{}});
    if (!sess->coordinator->HasActiveWork()) {
      DrainPendingPromptsAsCancelled(*sess);
    }
    if (!id.empty()) {
      SendResult(id, EmptyResultJson());
    }
  }

  void HandleSessionSetModel(std::string_view id,
                             std::string_view params_json) {
    SessionSetModelParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/set_model requires sessionId and modelId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    const std::string model =
        params.modelId.value_or(params.model.value_or(""));
    if (sid.empty() || model.empty()) {
      SendError(id, kJsonRpcInvalidParams,
                "session/set_model requires sessionId and modelId");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    const auto st = sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::SwitchModel{
            .model = model,
        }});
    if (!st.has_value()) {
      SendError(id, kJsonRpcInvalidParams, st.error().message);
      return;
    }
    const auto& snap = sess->coordinator->Snapshot();
    SendResult(id,
               glz::write_json(SessionSetModelResultWire{.modelId = snap.model})
                   .value_or("{}"));
  }

  void HandleSessionSetThinking(std::string_view id,
                                std::string_view params_json) {
    SessionSetThinkingParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/set_thinking_level requires sessionId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      SendError(id, kJsonRpcInvalidParams,
                "session/set_thinking_level requires sessionId");
      return;
    }
    const std::string raw_lvl =
        params.thinkingLevel.value_or(params.level.value_or(""));
    const auto parsed = pike::ai::ParseThinkingLevel(raw_lvl);
    if (!parsed.has_value()) {
      SendError(id, kJsonRpcInvalidParams,
                "invalid thinkingLevel '" + raw_lvl + "'");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    const auto st = sess->coordinator->Submit(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = *parsed}});
    if (!st.has_value()) {
      SendError(id, kJsonRpcInvalidParams, st.error().message);
      return;
    }
    const auto& snap = sess->coordinator->Snapshot();
    SendResult(id, glz::write_json(SessionSetThinkingResultWire{
                                       .thinkingLevel = snap.thinking_level})
                       .value_or("{}"));
  }

  void HandleSessionUndo(std::string_view id, std::string_view params_json) {
    SessionUndoParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams, "session/undo requires sessionId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      SendError(id, kJsonRpcInvalidParams, "session/undo requires sessionId");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    const auto st = sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::UndoLastTurn{
            .restore_workspace = params.restoreWorkspace.value_or(true)}});
    if (!st.has_value()) {
      SendError(id, kJsonRpcInvalidParams, st.error().message);
      return;
    }
    const auto& snap = sess->coordinator->Snapshot();
    SendResult(id, glz::write_json(SessionUndoResultWire{
                                       .activeCursor = snap.active_cursor})
                       .value_or("{}"));
  }

  void HandleResolvePermission(std::string_view id,
                               std::string_view params_json) {
    ResolvePermissionParamsWire params{};
    if (glz::read<kLenient>(params, params_json)) {
      SendError(id, kJsonRpcInvalidParams,
                "session/resolve_permission requires sessionId");
      return;
    }
    const std::string sid = params.sessionId.value_or("");
    if (sid.empty()) {
      SendError(id, kJsonRpcInvalidParams,
                "session/resolve_permission requires sessionId");
      return;
    }
    AttachedSession* sess = ResolveSession(sid);
    if (sess == nullptr || sess->coordinator == nullptr) {
      SendError(id, kJsonRpcInvalidParams, "unknown session '" + sid + "'");
      return;
    }
    const std::string approval_id = params.approvalId.value_or("");
    const auto st = sess->coordinator->Submit(
        pike::session::SessionCommand{pike::session::ResolveApproval{
            .approval_id = approval_id,
            .decision =
                MapPermissionOption(params.optionId.value_or("reject_once")),
        }});
    if (!st.has_value()) {
      SendError(id, kJsonRpcInvalidParams, st.error().message);
      return;
    }
    ErasePendingPermissions(sid, approval_id);
    if (!id.empty()) {
      SendResult(id, EmptyResultJson());
    }
  }

  void HandleMethod(std::string_view id, std::string_view method,
                    std::string_view params_raw) {
    const std::string_view params_json =
        params_raw.empty() ? std::string_view{"{}"} : params_raw;

    if (method == "initialize") {
      SendResult(id, glz::write_json(InitializeResultWire{}).value_or("{}"));
      return;
    }
    if (method == "initialized" || method == "notifications/initialized") {
      if (!id.empty()) {
        SendResult(id, EmptyResultJson());
      }
      return;
    }
    if (method == "session/new") {
      HandleSessionNew(id, params_json);
      return;
    }
    if (method == "session/load") {
      HandleSessionLoad(id, params_json);
      return;
    }
    if (method == "session/prompt") {
      HandleSessionPrompt(id, params_json);
      return;
    }
    if (method == "session/cancel") {
      HandleSessionCancel(id, params_json);
      return;
    }
    if (method == "session/set_model") {
      HandleSessionSetModel(id, params_json);
      return;
    }
    if (method == "session/set_thinking_level") {
      HandleSessionSetThinking(id, params_json);
      return;
    }
    if (method == "session/undo") {
      HandleSessionUndo(id, params_json);
      return;
    }
    if (method == "session/resolve_permission") {
      HandleResolvePermission(id, params_json);
      return;
    }
    if (!id.empty()) {
      SendError(id, kJsonRpcMethodNotFound,
                "method not found: " + std::string{method});
    }
  }
};

AcpServer::AcpServer(pike::session::WorkspaceEngine& engine,
                     std::vector<pike::ai::ModelInfo> available_models,
                     OutputCallback output,
                     SessionMcpController* mcp_controller)
    : impl_(std::make_unique<Impl>(engine, std::move(available_models),
                                   std::move(output), mcp_controller)) {}

AcpServer::~AcpServer() = default;

void AcpServer::HandleLine(std::string_view line) {
  const std::size_t first = line.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) {
    return;
  }
  const std::string_view trimmed = line.substr(first);
  RpcEnvelopeWire env{};
  if (glz::read<kLenient>(env, trimmed)) {
    impl_->SendError("null", kJsonRpcParseError, "Parse error");
    return;
  }
  const std::string method = env.method.value_or("");
  if (method.empty()) {
    if (!env.result.str.empty() || !env.error.str.empty()) {
      impl_->HandleClientResponse(env);
      return;
    }
    impl_->SendError(env.id.str, kJsonRpcInvalidRequest, "Invalid Request");
    return;
  }
  impl_->HandleMethod(env.id.str, method, env.params.str);
}

std::size_t AcpServer::PendingPermissionCount() const noexcept {
  return impl_->pending_permissions.size();
}

namespace {

// Returns false when stdin reached EOF, fatal read error, or exceeded
// `kMaxDaemonFrameBytes`.
bool DrainAcpStdinFd(int fd, std::string& in_buf, AcpServer& server) {
  char buf[16384];
  while (true) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      in_buf.append(buf, static_cast<std::size_t>(n));
      std::size_t nl = 0;
      while ((nl = in_buf.find('\n')) != std::string::npos) {
        if (nl > kMaxDaemonFrameBytes) {
          in_buf.clear();
          return false;
        }
        std::string line = in_buf.substr(0, nl);
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        in_buf.erase(0, nl + 1);
        server.HandleLine(line);
      }
      if (in_buf.size() > kMaxDaemonFrameBytes) {
        in_buf.clear();
        return false;
      }
      continue;
    }
    if (n == 0) {
      if (!in_buf.empty()) {
        if (in_buf.size() <= kMaxDaemonFrameBytes) {
          server.HandleLine(in_buf);
        }
        in_buf.clear();
      }
      return false;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return true;
    }
    return false;
  }
}

void FlushNonBlockingStdout(std::string& out_buf, pike::EventLoop& loop,
                            bool& out_registered) {
  while (!out_buf.empty()) {
    const ssize_t n = ::write(STDOUT_FILENO, out_buf.data(), out_buf.size());
    if (n > 0) {
      out_buf.erase(0, static_cast<std::size_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (out_buf.empty() && out_registered) {
    (void)loop.RemoveFd(STDOUT_FILENO);
    out_registered = false;
  }
}

// Bounded exit drain of `out_buf` to non-blocking stdout through the reactor:
// waits at most `kAcpExitDrainTimeout` for the peer to accept buffered frames,
// then drops whatever remains instead of stalling process exit.
constexpr std::chrono::milliseconds kAcpExitDrainTimeout{2000};

void DrainStdoutBounded(std::string& out_buf, pike::EventLoop& loop) {
  bool registered = false;
  FlushNonBlockingStdout(out_buf, loop, registered);
  if (out_buf.empty()) {
    return;
  }
  const pike::OpId drained = loop.CreateOp();
  bool done = false;
  const pike::Status reg =
      loop.RegisterFd(STDOUT_FILENO, EPOLLOUT, [&](std::uint32_t events) {
        FlushNonBlockingStdout(out_buf, loop, registered);
        if (!done &&
            (out_buf.empty() || (events & (EPOLLERR | EPOLLHUP)) != 0U)) {
          done = true;
          loop.Complete(drained);
        }
      });
  if (reg.has_value()) {
    registered = true;
    (void)loop.RunUntil(drained, pike::EventLoop::Now() + kAcpExitDrainTimeout);
  }
  if (registered) {
    (void)loop.RemoveFd(STDOUT_FILENO);
  }
  if (!done) {
    loop.Complete(drained);
  }
  out_buf.clear();
}

}  // namespace

int RunAcpStdio(FrontendRuntime& runtime) {
  pike::EventLoop& loop = runtime.Loop();
  // Both stdio ends are non-blocking for the whole session (including the
  // exit drain) so a stalled ACP peer never blocks the single-threaded
  // reactor; original flags are restored only after the final drain.
  const int orig_in_flags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
  const int orig_out_flags = ::fcntl(STDOUT_FILENO, F_GETFL, 0);
  if (orig_in_flags >= 0) {
    (void)::fcntl(STDIN_FILENO, F_SETFL, orig_in_flags | O_NONBLOCK);
  }
  if (orig_out_flags >= 0) {
    (void)::fcntl(STDOUT_FILENO, F_SETFL, orig_out_flags | O_NONBLOCK);
  }

  std::string out_buf;
  bool out_registered = false;
  bool shutting_down = false;

  std::optional<AcpServer> server;
  server.emplace(
      runtime.Engine(), runtime.AvailableModels(),
      [&](std::string_view json_line) {
        out_buf.append(json_line);
        out_buf.push_back('\n');
        if (shutting_down) {
          return;
        }
        FlushNonBlockingStdout(out_buf, loop, out_registered);
        if (!out_buf.empty() && !out_registered) {
          if (loop.RegisterFd(STDOUT_FILENO, EPOLLOUT,
                              [&](std::uint32_t) {
                                FlushNonBlockingStdout(out_buf, loop,
                                                       out_registered);
                              })
                  .has_value()) {
            out_registered = true;
          }
        }
      },
      &runtime.McpController());

  const pike::OpId done_op = loop.CreateOp();
  bool finished = false;
  auto finish = [&]() {
    if (!finished) {
      finished = true;
      loop.Complete(done_op);
    }
  };

  sigset_t mask{};
  sigset_t prev_mask{};
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);
  int sig_fd = -1;
  const bool mask_set = (::sigprocmask(SIG_BLOCK, &mask, &prev_mask) == 0);
  if (mask_set) {
    sig_fd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sig_fd >= 0) {
      (void)loop.RegisterFd(sig_fd, EPOLLIN, [sig_fd, &finish](std::uint32_t) {
        signalfd_siginfo info{};
        while (::read(sig_fd, &info, sizeof(info)) > 0) {
        }
        finish();
      });
    }
  }

  std::string in_buf;
  const pike::Status in_reg =
      loop.RegisterFd(STDIN_FILENO, EPOLLIN, [&](std::uint32_t) {
        if (!DrainAcpStdinFd(STDIN_FILENO, in_buf, *server)) {
          finish();
        }
      });

  if (in_reg.has_value() && !finished) {
    (void)loop.RunUntil(done_op,
                        pike::EventLoop::Now() + std::chrono::hours{24 * 365});
  }

  (void)loop.RemoveFd(STDIN_FILENO);
  if (out_registered) {
    (void)loop.RemoveFd(STDOUT_FILENO);
    out_registered = false;
  }
  // Tear the server down while stdout is still non-blocking: its destructor
  // answers outstanding prompts with "cancelled", which only buffer now.
  shutting_down = true;
  server.reset();
  DrainStdoutBounded(out_buf, loop);
  if (orig_in_flags >= 0) {
    (void)::fcntl(STDIN_FILENO, F_SETFL, orig_in_flags);
  }
  if (orig_out_flags >= 0) {
    (void)::fcntl(STDOUT_FILENO, F_SETFL, orig_out_flags);
  }
  if (sig_fd >= 0) {
    (void)loop.RemoveFd(sig_fd);
    (void)::close(sig_fd);
  }
  if (mask_set) {
    (void)::sigprocmask(SIG_SETMASK, &prev_mask, nullptr);
  }
  return 0;
}

}  // namespace pike::frontend
