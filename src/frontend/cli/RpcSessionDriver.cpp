#include "RpcSessionDriver.hpp"

#include "JsonProjection.hpp"
#include "JsonRpcWire.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/Result.hpp"

#include <glaze/glaze.hpp>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli {
namespace {

constexpr glz::opts kCommandReadOpts{.error_on_unknown_keys = false};

template <typename WireT>
Result<WireT> ParseCommandWire(std::string_view line) {
  WireT cmd{};
  if (const auto ec = glz::read<kCommandReadOpts>(cmd, line); ec) {
    return Fail(ErrorCode::kInvalidArgument,
                "Invalid command payload: " + glz::format_error(ec, line));
  }
  return cmd;
}

Result<std::vector<pike::ai::ImageBlock>> ConvertOptionalImages(
    const std::optional<std::vector<wire::RpcImageInputWire>>& raw_images) {
  std::vector<pike::ai::ImageBlock> images;
  if (!raw_images.has_value()) {
    return images;
  }
  images.reserve(raw_images->size());
  for (const wire::RpcImageInputWire& img : *raw_images) {
    if (img.type.has_value() && *img.type != "image") {
      return Fail(ErrorCode::kInvalidArgument,
                  "image attachment `type` must be \"image\"");
    }
    if (!img.data.has_value() || img.data->empty() ||
        !img.mimeType.has_value() || img.mimeType->empty()) {
      return Fail(ErrorCode::kInvalidArgument,
                  "image attachment requires non-empty `data` and `mimeType`");
    }
    images.push_back(pike::ai::ImageBlock{
        .data = *img.data,
        .mime_type = *img.mimeType,
    });
  }
  return images;
}

std::string TrimWhitespace(std::string_view s) {
  const std::size_t begin = s.find_first_not_of(" \t\r\n\v\f");
  if (begin == std::string_view::npos) {
    return {};
  }
  const std::size_t end = s.find_last_not_of(" \t\r\n\v\f");
  return std::string{s.substr(begin, end - begin + 1)};
}

std::optional<pike::config::QueueDeliveryMode> ParseQueueMode(
    std::string_view mode) {
  if (mode == "all") {
    return pike::config::QueueDeliveryMode::kAll;
  }
  if (mode == "one-at-a-time") {
    return pike::config::QueueDeliveryMode::kOneAtATime;
  }
  return std::nullopt;
}

std::optional<pike::session::ApprovalDecision> ParseApprovalDecision(
    std::string_view raw) {
  if (raw == "approve" || raw == "approve_once" || raw == "once") {
    return pike::session::ApprovalDecision::kApproveOnce;
  }
  if (raw == "session" || raw == "approve_session" ||
      raw == "approve_for_session") {
    return pike::session::ApprovalDecision::kApproveForSession;
  }
  if (raw == "reject" || raw == "deny") {
    return pike::session::ApprovalDecision::kReject;
  }
  return std::nullopt;
}

std::string MakeVoidResponse(const std::optional<std::string>& id,
                             std::string_view command) {
  return wire::WriteWireJson(wire::RpcVoidSuccessResponseWire{
      .id = id,
      .command = std::string{command},
  });
}

template <typename DataT>
std::string MakeDataResponse(const std::optional<std::string>& id,
                             std::string_view command, DataT data) {
  return wire::WriteWireJson(wire::RpcSuccessResponseWire<DataT>{
      .id = id,
      .command = std::string{command},
      .data = std::move(data),
  });
}

std::string MakeErrorResponse(const std::optional<std::string>& id,
                              std::string_view command,
                              std::string_view message) {
  return wire::WriteWireJson(wire::RpcErrorResponseWire{
      .id = id,
      .command = std::string{command},
      .error = std::string{message},
  });
}

}  // namespace

struct RpcSessionDriver::Impl {
  struct PendingRpc {
    std::optional<std::string> id{};
    std::string command{};
  };

  Impl(pike::frontend::FrontendRuntime& runtime_ref, OutputSink sink)
      : runtime(runtime_ref),
        emit_line(std::move(sink)),
        subscription(runtime.Session().Subscribe(
            0, [this](const pike::session::ReadModelEvent& event) {
              OnReadModelEvent(event);
            })) {}

  ~Impl() {
    *alive = false;
    active_model_refresh_op.Cancel();
  }
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void Emit(std::string_view line) const {
    if (emit_line) {
      emit_line(line);
    }
  }

  void HandleLine(std::string_view line) {
    wire::RpcCommandEnvelopeWire env{};
    if (const auto ec = glz::read<kCommandReadOpts>(env, line); ec) {
      Emit(MakeErrorResponse(
          std::nullopt, "parse",
          "Failed to parse command: " + glz::format_error(ec, line)));
      return;
    }

    if (!env.type.has_value() || env.type->empty()) {
      Emit(MakeErrorResponse(env.id, "parse",
                             "Failed to parse command: missing `type` field"));
      return;
    }

    // Ignore extension_ui_response cleanly (no in-process TS extensions).
    if (*env.type == "extension_ui_response") {
      return;
    }

    DispatchCommand(env.id, *env.type, line);
  }

  std::optional<pike::ai::ModelInfo> ResolveCurrentModelInfo(
      const pike::session::ReadModelBase& base) const {
    if (auto info = runtime.CurrentModelInfo(); info.has_value()) {
      return info;
    }
    if (!base.model.empty()) {
      return pike::ai::ModelInfo{
          .id = base.model,
          .name = base.model,
          .provider = base.provider.empty()
                          ? std::string{runtime.ProviderName()}
                          : base.provider,
          .input_modalities = {pike::ai::InputModality::kText,
                               pike::ai::InputModality::kImage},
          .reasoning_levels =
              pike::ai::ThinkingLevelsUpTo(pike::ai::ThinkingLevel::kMax),
      };
    }
    if (runtime.ProviderName() == "mock") {
      return pike::ai::ModelInfo{
          .id = "mock",
          .name = "Mock Model",
          .provider = "mock",
          .input_modalities = {pike::ai::InputModality::kText,
                               pike::ai::InputModality::kImage},
          .reasoning_levels =
              pike::ai::ThinkingLevelsUpTo(pike::ai::ThinkingLevel::kMax),
          .context_window = 200000,
          .max_output_tokens = 16384,
      };
    }
    return std::nullopt;
  }

  template <typename T>
  std::optional<T> ParseOrEmitCommand(const std::optional<std::string>& id,
                                      std::string_view command_name,
                                      std::string_view line) {
    auto cmd = ParseCommandWire<T>(line);
    if (!cmd.has_value()) {
      Emit(MakeErrorResponse(id, command_name, cmd.error().message));
      return std::nullopt;
    }
    return std::move(*cmd);
  }

  void HandleBoolSettingCommand(const std::optional<std::string>& id,
                                std::string_view command_name,
                                std::string_view line, bool is_compaction) {
    const auto cmd = ParseOrEmitCommand<wire::RpcSetBoolEnabledCommandWire>(
        id, command_name, line);
    if (!cmd.has_value()) {
      return;
    }
    if (!cmd->enabled.has_value()) {
      Emit(MakeErrorResponse(id, command_name,
                             "Missing boolean `enabled` field"));
      return;
    }
    if (is_compaction) {
      SubmitSimpleCommand(id, command_name,
                          pike::session::SessionCommand{
                              pike::session::SetAutoCompaction{*cmd->enabled}});
    } else {
      SubmitSimpleCommand(id, command_name,
                          pike::session::SessionCommand{
                              pike::session::SetAutoRetry{*cmd->enabled}});
    }
  }

  void HandleQueueModeCommand(const std::optional<std::string>& id,
                              std::string_view command_name,
                              std::string_view line, bool is_steering) {
    const auto cmd = ParseOrEmitCommand<wire::RpcSetQueueModeCommandWire>(
        id, command_name, line);
    if (!cmd.has_value()) {
      return;
    }
    const auto parsed =
        cmd->mode.has_value() ? ParseQueueMode(*cmd->mode) : std::nullopt;
    if (!parsed.has_value()) {
      Emit(MakeErrorResponse(
          id, command_name,
          is_steering
              ? "Invalid steering mode; expected \"all\" or \"one-at-a-time\""
              : "Invalid follow-up mode; expected \"all\" or "
                "\"one-at-a-time\""));
      return;
    }
    pike::session::SetQueueMode mode_cmd{};
    if (is_steering) {
      mode_cmd.steering_mode = parsed;
    } else {
      mode_cmd.follow_up_mode = parsed;
    }
    SubmitSimpleCommand(id, command_name,
                        pike::session::SessionCommand{mode_cmd});
  }

  void OnReadModelEvent(const pike::session::ReadModelEvent& event) {
    // Emit prompt acknowledgement BEFORE `agent_start` so RPC clients always
    // observe the `prompt` response before run events (even with synchronous
    // MockAdapter turns).
    if (const auto* patch =
            std::get_if<pike::session::ReadModelPatch>(&event)) {
      if (std::holds_alternative<pike::session::PromptAdmitted>(
              patch->payload) &&
          pending_prompt_ack.has_value()) {
        PendingRpc ack = std::move(*pending_prompt_ack);
        pending_prompt_ack.reset();
        Emit(MakeDataResponse(
            ack.id, ack.command,
            wire::RpcDispositionDataWire{.disposition = "started"}));
      }
    }

    for (const std::string& json_line : projector.OnEvent(event)) {
      Emit(json_line);
    }

    const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
    if (patch == nullptr) {
      return;
    }

    if (const auto* appended =
            std::get_if<pike::session::RecordAppended>(&patch->payload)) {
      if (const auto* bash =
              std::get_if<pike::session::UserBashRecord>(&appended->record);
          bash != nullptr && pending_bash.has_value()) {
        PendingRpc req = std::move(*pending_bash);
        pending_bash.reset();
        Emit(MakeDataResponse(req.id, req.command, BuildBashResultWire(*bash)));
      }
    } else if (const auto* compact =
                   std::get_if<pike::session::CompactionFinished>(
                       &patch->payload)) {
      if (pending_compact.has_value()) {
        PendingRpc req = std::move(*pending_compact);
        pending_compact.reset();
        if (compact->success) {
          Emit(MakeDataResponse(req.id, req.command,
                                BuildCompactionResultWire(*compact)));
        } else {
          const std::string err =
              compact->error_message.empty()
                  ? (compact->aborted ? std::string{"Compaction aborted"}
                                      : std::string{"Compaction failed"})
                  : compact->error_message;
          Emit(MakeErrorResponse(req.id, req.command, err));
        }
      }
    } else if (const auto* restored =
                   std::get_if<pike::session::WorkspaceRestored>(
                       &patch->payload)) {
      if (pending_undo.has_value()) {
        PendingRpc req = std::move(*pending_undo);
        pending_undo.reset();
        if (restored->success) {
          Emit(MakeVoidResponse(req.id, req.command));
        } else {
          Emit(MakeErrorResponse(req.id, req.command,
                                 restored->error_message.empty()
                                     ? std::string{"Workspace restore failed"}
                                     : restored->error_message));
        }
      }
    }
  }

  void SubmitSimpleCommand(const std::optional<std::string>& id,
                           std::string_view cmd_name,
                           const pike::session::SessionCommand& cmd) {
    auto st = runtime.Session().Submit(cmd);
    if (!st.has_value()) {
      Emit(MakeErrorResponse(id, cmd_name, st.error().message));
      return;
    }
    Emit(MakeVoidResponse(id, cmd_name));
  }

  void HandleClearQueue(const std::optional<std::string>& id) {
    const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
    wire::RpcClearQueueDataWire data;
    for (const pike::session::QueuedPrompt& qp : snap.queued_prompts) {
      if (qp.delivery == pike::session::PromptDelivery::kSteer) {
        data.steering.push_back(qp.text);
      } else {
        data.followUp.push_back(qp.text);
      }
    }
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
    if (!st.has_value()) {
      Emit(MakeErrorResponse(id, "clear_queue", st.error().message));
      return;
    }
    Emit(MakeDataResponse(id, "clear_queue", std::move(data)));
  }

  bool TryDispatchQueryCommand(const std::optional<std::string>& id,
                               const std::string& type, std::string_view line) {
    if (type == "get_state") {
      HandleGetState(id);
      return true;
    }
    if (type == "get_messages") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      Emit(MakeDataResponse(id, "get_messages",
                            wire::RpcMessagesDataWire{
                                .messages = BuildBranchMessagesWire(snap),
                            }));
      return true;
    }
    if (type == "get_last_assistant_text") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      const auto text = pike::session::ExtractLastAssistantText(snap);
      wire::RpcLastAssistantTextDataWire data;
      if (text.has_value()) {
        data.text = *text;
      } else {
        data.text = nullptr;
      }
      Emit(MakeDataResponse(id, "get_last_assistant_text", std::move(data)));
      return true;
    }
    if (type == "get_session_stats") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      const auto model_info = ResolveCurrentModelInfo(snap);
      Emit(MakeDataResponse(id, "get_session_stats",
                            BuildSessionStatsWire(snap, model_info)));
      return true;
    }
    if (type == "get_commands") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      Emit(MakeDataResponse(id, "get_commands",
                            wire::RpcCommandsDataWire{
                                .commands = BuildCommandsWire(snap),
                            }));
      return true;
    }
    if (type == "get_fork_messages") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      Emit(MakeDataResponse(id, "get_fork_messages",
                            wire::RpcForkMessagesDataWire{
                                .messages = BuildForkMessagesWire(snap),
                            }));
      return true;
    }
    if (type == "get_entries") {
      auto cmd = ParseCommandWire<wire::RpcGetEntriesCommandWire>(line);
      if (!cmd.has_value()) {
        Emit(MakeErrorResponse(id, "get_entries", cmd.error().message));
        return true;
      }
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      auto entries = BuildEntriesWire(snap, cmd->since);
      if (!entries.has_value()) {
        Emit(MakeErrorResponse(id, "get_entries", entries.error().message));
        return true;
      }
      Emit(MakeDataResponse(id, "get_entries", std::move(*entries)));
      return true;
    }
    if (type == "get_tree") {
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      Emit(MakeDataResponse(id, "get_tree", BuildTreeWire(snap)));
      return true;
    }
    if (type == "get_available_models") {
      auto cmd = ParseCommandWire<wire::RpcGetAvailableModelsCommandWire>(line);
      if (!cmd.has_value()) {
        Emit(
            MakeErrorResponse(id, "get_available_models", cmd.error().message));
        return true;
      }
      if (cmd->refresh.value_or(false)) {
        HandleRefreshModels(id, "get_available_models");
      } else {
        HandleGetAvailableModels(id);
      }
      return true;
    }
    if (type == "refresh_models") {
      HandleRefreshModels(id, "refresh_models");
      return true;
    }
    if (type == "get_available_thinking_levels") {
      HandleGetAvailableThinkingLevels(id);
      return true;
    }
    return false;
  }

  bool TryDispatchSettingsCommand(const std::optional<std::string>& id,
                                  const std::string& type,
                                  std::string_view line) {
    if (type == "set_model") {
      HandleSetModel(id, line);
      return true;
    }
    if (type == "cycle_model") {
      HandleCycleModel(id, line);
      return true;
    }
    if (type == "set_thinking_level") {
      HandleSetThinkingLevel(id, line);
      return true;
    }
    if (type == "cycle_thinking_level") {
      HandleCycleThinkingLevel(id);
      return true;
    }
    if (type == "set_auto_compaction") {
      HandleBoolSettingCommand(id, "set_auto_compaction", line,
                               /*is_compaction=*/true);
      return true;
    }
    if (type == "set_steering_mode") {
      HandleQueueModeCommand(id, "set_steering_mode", line,
                             /*is_steering=*/true);
      return true;
    }
    if (type == "set_follow_up_mode") {
      HandleQueueModeCommand(id, "set_follow_up_mode", line,
                             /*is_steering=*/false);
      return true;
    }
    if (type == "set_auto_retry") {
      HandleBoolSettingCommand(id, "set_auto_retry", line,
                               /*is_compaction=*/false);
      return true;
    }
    return false;
  }

  bool TryDispatchSessionCommand(const std::optional<std::string>& id,
                                 const std::string& type,
                                 std::string_view line) {
    if (type == "new_session") {
      auto cmd = ParseCommandWire<wire::RpcNewSessionCommandWire>(line);
      if (!cmd.has_value()) {
        Emit(MakeErrorResponse(id, "new_session", cmd.error().message));
        return true;
      }
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::NewSession{
              .parent_session = cmd->parentSession.value_or(std::string{}),
          }});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "new_session", st.error().message));
        return true;
      }
      Emit(MakeDataResponse(id, "new_session",
                            wire::RpcCancelledDataWire{.cancelled = false}));
      return true;
    }
    if (type == "switch_session") {
      auto cmd = ParseCommandWire<wire::RpcSwitchSessionCommandWire>(line);
      if (!cmd.has_value()) {
        Emit(MakeErrorResponse(id, "switch_session", cmd.error().message));
        return true;
      }
      if (!cmd->sessionPath.has_value() || cmd->sessionPath->empty()) {
        Emit(MakeErrorResponse(id, "switch_session",
                               "Missing `sessionPath` field"));
        return true;
      }
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::ResumeSession{
              .session_path_or_id = *cmd->sessionPath}});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "switch_session", st.error().message));
        return true;
      }
      Emit(MakeDataResponse(id, "switch_session",
                            wire::RpcCancelledDataWire{.cancelled = false}));
      return true;
    }
    if (type == "fork") {
      auto cmd = ParseCommandWire<wire::RpcForkCommandWire>(line);
      if (!cmd.has_value()) {
        Emit(MakeErrorResponse(id, "fork", cmd.error().message));
        return true;
      }
      if (!cmd->entryId.has_value() || cmd->entryId->empty()) {
        Emit(MakeErrorResponse(id, "fork", "Missing `entryId` field"));
        return true;
      }
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::ForkSession{
              .entry_id = *cmd->entryId, .at_entry = false}});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "fork", st.error().message));
        return true;
      }
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      Emit(MakeDataResponse(id, "fork",
                            wire::RpcForkDataWire{
                                .text = snap.forked_editor_text,
                                .cancelled = false,
                            }));
      return true;
    }
    if (type == "clone") {
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::CloneSession{}});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "clone", st.error().message));
        return true;
      }
      Emit(MakeDataResponse(id, "clone",
                            wire::RpcCancelledDataWire{.cancelled = false}));
      return true;
    }
    if (type == "set_session_name") {
      auto cmd = ParseCommandWire<wire::RpcSetSessionNameCommandWire>(line);
      if (!cmd.has_value()) {
        Emit(MakeErrorResponse(id, "set_session_name", cmd.error().message));
        return true;
      }
      const std::string name =
          cmd->name.has_value() ? TrimWhitespace(*cmd->name) : std::string{};
      if (name.empty()) {
        Emit(MakeErrorResponse(id, "set_session_name",
                               "Session name cannot be empty"));
        return true;
      }
      SubmitSimpleCommand(
          id, "set_session_name",
          pike::session::SessionCommand{pike::session::SetSessionName{name}});
      return true;
    }
    if (type == "export_html" || type == "export_session") {
      auto cmd = ParseCommandWire<wire::RpcExportHtmlCommandWire>(line);
      if (!cmd.has_value()) {
        Emit(MakeErrorResponse(id, type, cmd.error().message));
        return true;
      }
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::ExportSession{
              .output_path = cmd->outputPath.value_or(std::string{}),
              .format = pike::session::SessionExportFormat::kJsonl,
          }});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, type, st.error().message));
        return true;
      }
      const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
      Emit(MakeDataResponse(id, type,
                            wire::RpcExportHtmlDataWire{
                                .path = snap.last_export_path,
                            }));
      return true;
    }
    if (type == "undo") {
      auto cmd = ParseCommandWire<wire::RpcUndoCommandWire>(line);
      if (!cmd.has_value()) {
        Emit(MakeErrorResponse(id, "undo", cmd.error().message));
        return true;
      }
      auto st = runtime.Session().Submit(
          pike::session::SessionCommand{pike::session::UndoLastTurn{
              .restore_workspace = cmd->restoreWorkspace.value_or(true),
          }});
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "undo", st.error().message));
        return true;
      }
      if (runtime.Session().HasActiveWork()) {
        pending_undo = PendingRpc{.id = id, .command = "undo"};
      } else {
        Emit(MakeVoidResponse(id, "undo"));
      }
      return true;
    }
    return false;
  }

  void DispatchCommand(const std::optional<std::string>& id,
                       const std::string& type, std::string_view line) {
    if (type == "prompt") {
      HandlePrompt(id, line);
      return;
    }
    if (type == "steer") {
      HandleQueuedInput(id, "steer", pike::session::PromptDelivery::kSteer,
                        line);
      return;
    }
    if (type == "follow_up") {
      HandleQueuedInput(id, "follow_up",
                        pike::session::PromptDelivery::kFollowUp, line);
      return;
    }
    if (type == "abort") {
      SubmitSimpleCommand(
          id, "abort",
          pike::session::SessionCommand{pike::session::InterruptRun{}});
      return;
    }
    if (type == "clear_queue") {
      HandleClearQueue(id);
      return;
    }
    if (type == "bash") {
      HandleBash(id, line);
      return;
    }
    if (type == "abort_bash") {
      SubmitSimpleCommand(
          id, "abort_bash",
          pike::session::SessionCommand{pike::session::AbortUserBash{}});
      return;
    }
    if (type == "compact") {
      HandleCompact(id, line);
      return;
    }
    if (type == "abort_retry") {
      SubmitSimpleCommand(
          id, "abort_retry",
          pike::session::SessionCommand{pike::session::AbortRetry{}});
      return;
    }
    if (type == "resolve_approval" || type == "approve" || type == "reject") {
      HandleResolveApproval(id, type, line);
      return;
    }
    if (TryDispatchQueryCommand(id, type, line) ||
        TryDispatchSettingsCommand(id, type, line) ||
        TryDispatchSessionCommand(id, type, line)) {
      return;
    }

    Emit(MakeErrorResponse(id, type, "Unknown command: " + type));
  }

  void HandlePrompt(const std::optional<std::string>& id,
                    std::string_view line) {
    auto cmd = ParseCommandWire<wire::RpcPromptCommandWire>(line);
    if (!cmd.has_value()) {
      Emit(MakeErrorResponse(id, "prompt", cmd.error().message));
      return;
    }
    if (!cmd->message.has_value()) {
      Emit(MakeErrorResponse(id, "prompt", "Missing string `message` field"));
      return;
    }
    auto images = ConvertOptionalImages(cmd->images);
    if (!images.has_value()) {
      Emit(MakeErrorResponse(id, "prompt", images.error().message));
      return;
    }

    const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
    const bool is_streaming =
        snap.status == pike::session::SessionStatus::kRunning;

    if (is_streaming) {
      if (!cmd->streamingBehavior.has_value()) {
        Emit(MakeErrorResponse(
            id, "prompt",
            "Agent is already processing. Specify streamingBehavior ('steer' "
            "or 'followUp') to queue the message."));
        return;
      }
      pike::session::PromptDelivery delivery =
          pike::session::PromptDelivery::kSteer;
      if (*cmd->streamingBehavior == "steer") {
        delivery = pike::session::PromptDelivery::kSteer;
      } else if (*cmd->streamingBehavior == "followUp") {
        delivery = pike::session::PromptDelivery::kFollowUp;
      } else {
        Emit(MakeErrorResponse(
            id, "prompt",
            "Invalid streamingBehavior; expected \"steer\" or \"followUp\""));
        return;
      }
      SubmitQueuedPrompt(id, "prompt", std::move(*cmd->message),
                         std::move(*images), delivery);
      return;
    }

    pending_prompt_ack = PendingRpc{.id = id, .command = "prompt"};
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = std::move(*cmd->message),
            .images = std::move(*images),
            .delivery = pike::session::PromptDelivery::kSteer,
            .queue_only = false,
        }});
    if (!st.has_value()) {
      pending_prompt_ack.reset();
      Emit(MakeErrorResponse(id, "prompt", st.error().message));
      return;
    }
    // If PromptAdmitted was not emitted synchronously (defensive fallback),
    // still acknowledge immediately.
    if (pending_prompt_ack.has_value()) {
      PendingRpc ack = std::move(*pending_prompt_ack);
      pending_prompt_ack.reset();
      Emit(MakeDataResponse(
          ack.id, ack.command,
          wire::RpcDispositionDataWire{.disposition = "started"}));
    }
  }

  void SubmitQueuedPrompt(const std::optional<std::string>& id,
                          std::string_view command_name, std::string message,
                          std::vector<pike::ai::ImageBlock> images,
                          pike::session::PromptDelivery delivery) {
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::SubmitPrompt{
            .prompt = std::move(message),
            .images = std::move(images),
            .delivery = delivery,
            .queue_only = true,
        }});
    if (!st.has_value()) {
      Emit(MakeErrorResponse(id, command_name, st.error().message));
      return;
    }
    Emit(MakeDataResponse(
        id, command_name,
        wire::RpcDispositionDataWire{.disposition = "queued"}));
  }

  void HandleQueuedInput(const std::optional<std::string>& id,
                         std::string_view command_name,
                         pike::session::PromptDelivery delivery,
                         std::string_view line) {
    auto cmd = ParseCommandWire<wire::RpcQueuedInputCommandWire>(line);
    if (!cmd.has_value()) {
      Emit(MakeErrorResponse(id, command_name, cmd.error().message));
      return;
    }
    if (!cmd->message.has_value()) {
      Emit(MakeErrorResponse(id, command_name,
                             "Missing string `message` field"));
      return;
    }
    auto images = ConvertOptionalImages(cmd->images);
    if (!images.has_value()) {
      Emit(MakeErrorResponse(id, command_name, images.error().message));
      return;
    }
    SubmitQueuedPrompt(id, command_name, std::move(*cmd->message),
                       std::move(*images), delivery);
  }

  void HandleBash(const std::optional<std::string>& id, std::string_view line) {
    auto cmd = ParseCommandWire<wire::RpcBashCommandWire>(line);
    if (!cmd.has_value()) {
      Emit(MakeErrorResponse(id, "bash", cmd.error().message));
      return;
    }
    if (!cmd->command.has_value() || cmd->command->empty()) {
      Emit(MakeErrorResponse(id, "bash", "Missing non-empty `command` field"));
      return;
    }
    if (pending_bash.has_value()) {
      Emit(MakeErrorResponse(id, "bash",
                             "a user bash command is already running"));
      return;
    }
    pending_bash = PendingRpc{.id = id, .command = "bash"};
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::RunUserBash{
            .command = *cmd->command,
            .exclude_from_context = cmd->excludeFromContext.value_or(false),
            .request_id = id,
        }});
    if (!st.has_value()) {
      pending_bash.reset();
      Emit(MakeErrorResponse(id, "bash", st.error().message));
    }
  }

  void HandleGetState(const std::optional<std::string>& id) {
    const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
    const auto model_info = ResolveCurrentModelInfo(snap);

    wire::RpcSessionStateWire state;
    if (model_info.has_value()) {
      state.model = BuildModelInfoWire(*model_info, runtime.ProviderName());
    }
    state.thinkingLevel = snap.thinking_level;
    state.isStreaming = snap.status == pike::session::SessionStatus::kRunning;
    state.isCompacting =
        snap.recovery.phase == pike::session::RecoveryPhase::kCompacting;
    state.steeringMode = snap.steering_mode;
    state.followUpMode = snap.follow_up_mode;
    if (!snap.session_file.empty()) {
      state.sessionFile = snap.session_file;
    }
    state.sessionId = snap.session_id;
    if (!snap.session_name.empty()) {
      state.sessionName = snap.session_name;
    }
    state.autoCompactionEnabled = snap.auto_compaction_enabled;
    state.messageCount = CountBranchMessages(snap);
    state.pendingMessageCount = snap.queued_prompts.size();
    if (snap.pending_approval.has_value()) {
      state.pendingApproval = wire::PendingApprovalWire{
          .approvalId = snap.pending_approval->approval_id,
          .toolCallId = snap.pending_approval->tool_call_id,
          .toolName = snap.pending_approval->tool_name,
          .summary = snap.pending_approval->summary,
          .riskCategory = snap.pending_approval->risk_category,
          .reason = snap.pending_approval->reason,
      };
    }

    Emit(MakeDataResponse(id, "get_state", std::move(state)));
  }

  void HandleSetModel(const std::optional<std::string>& id,
                      std::string_view line) {
    auto cmd = ParseCommandWire<wire::RpcSetModelCommandWire>(line);
    if (!cmd.has_value()) {
      Emit(MakeErrorResponse(id, "set_model", cmd.error().message));
      return;
    }
    if (!cmd->modelId.has_value() || cmd->modelId->empty()) {
      Emit(MakeErrorResponse(id, "set_model", "Missing `modelId` field"));
      return;
    }
    const auto& available = runtime.AvailableModels();
    if (!available.empty()) {
      const pike::ai::ModelInfo* found = nullptr;
      for (const pike::ai::ModelInfo& m : available) {
        if (m.id == *cmd->modelId &&
            (!cmd->provider.has_value() || cmd->provider->empty() ||
             m.provider == *cmd->provider)) {
          found = &m;
          break;
        }
      }
      if (found == nullptr) {
        const std::string ref =
            (cmd->provider.has_value() && !cmd->provider->empty())
                ? (*cmd->provider + "/" + *cmd->modelId)
                : *cmd->modelId;
        Emit(MakeErrorResponse(id, "set_model", "Model not found: " + ref));
        return;
      }
      auto st = runtime.SwitchModel(found->id);
      if (!st.has_value()) {
        Emit(MakeErrorResponse(id, "set_model", st.error().message));
        return;
      }
      Emit(MakeDataResponse(
          id, "set_model", BuildModelInfoWire(*found, runtime.ProviderName())));
      return;
    }

    // Unmanaged mock adapter fallback.
    auto st = runtime.SwitchModel(*cmd->modelId);
    if (!st.has_value()) {
      Emit(MakeErrorResponse(id, "set_model", st.error().message));
      return;
    }
    const pike::session::ReadModelBase snap = runtime.Session().Snapshot();
    const auto info = ResolveCurrentModelInfo(snap);
    pike::ai::ModelInfo fallback = info.value_or(
        pike::ai::ModelInfo{.id = *cmd->modelId, .name = *cmd->modelId});
    Emit(MakeDataResponse(
        id, "set_model", BuildModelInfoWire(fallback, runtime.ProviderName())));
  }

  void HandleCycleModel(const std::optional<std::string>& id,
                        std::string_view line) {
    auto cmd = ParseCommandWire<wire::RpcCycleModelCommandWire>(line);
    if (!cmd.has_value()) {
      Emit(MakeErrorResponse(id, "cycle_model", cmd.error().message));
      return;
    }
    const bool backward =
        cmd->direction.has_value() && *cmd->direction == "backward";

    auto cycled = runtime.CycleModel(backward);
    if (!cycled.has_value()) {
      Emit(MakeErrorResponse(id, "cycle_model", cycled.error().message));
      return;
    }
    if (!cycled->has_value()) {
      Emit(MakeDataResponse(
          id, "cycle_model",
          wire::Nullable<wire::RpcCycleModelDataWire>{nullptr}));
      return;
    }
    const pike::frontend::FrontendRuntime::ModelCycleResult& res = **cycled;
    Emit(MakeDataResponse(
        id, "cycle_model",
        wire::Nullable<wire::RpcCycleModelDataWire>{wire::RpcCycleModelDataWire{
            .model = BuildModelInfoWire(res.model, runtime.ProviderName()),
            .thinkingLevel =
                std::string{pike::ai::ThinkingLevelName(res.thinking_level)},
            .isScoped = res.is_scoped,
        }}));
  }

  wire::RpcModelsDataWire BuildAvailableModelsData() const {
    wire::RpcModelsDataWire data;
    if (!runtime.AvailableModels().empty()) {
      data.models.reserve(runtime.AvailableModels().size());
      for (const pike::ai::ModelInfo& m : runtime.AvailableModels()) {
        data.models.push_back(BuildModelInfoWire(m, runtime.ProviderName()));
      }
    } else if (const auto cur =
                   ResolveCurrentModelInfo(runtime.Session().Snapshot());
               cur.has_value()) {
      data.models.push_back(BuildModelInfoWire(*cur, runtime.ProviderName()));
    }
    return data;
  }

  void HandleGetAvailableModels(const std::optional<std::string>& id) {
    Emit(MakeDataResponse(id, "get_available_models",
                          BuildAvailableModelsData()));
  }

  void HandleRefreshModels(const std::optional<std::string>& id,
                           std::string_view command_name) {
    if (pending_model_refresh.has_value()) {
      Emit(MakeErrorResponse(id, command_name,
                             "model catalog refresh is already running"));
      return;
    }
    pending_model_refresh =
        PendingRpc{.id = id, .command = std::string{command_name}};
    active_model_refresh_op = runtime.RefreshModels(
        [this, alive_ref = alive](pike::Result<std::size_t> res) {
          if (!*alive_ref || !pending_model_refresh.has_value()) {
            return;
          }
          PendingRpc req = std::move(*pending_model_refresh);
          pending_model_refresh.reset();
          active_model_refresh_op = {};
          if (!res.has_value()) {
            Emit(MakeErrorResponse(req.id, req.command, res.error().message));
            return;
          }
          Emit(MakeDataResponse(req.id, req.command,
                                BuildAvailableModelsData()));
        });
  }

  void HandleSetThinkingLevel(const std::optional<std::string>& id,
                              std::string_view line) {
    auto cmd = ParseCommandWire<wire::RpcSetThinkingLevelCommandWire>(line);
    if (!cmd.has_value()) {
      Emit(MakeErrorResponse(id, "set_thinking_level", cmd.error().message));
      return;
    }
    const auto parsed = cmd->level.has_value()
                            ? pike::ai::ParseThinkingLevel(*cmd->level)
                            : std::nullopt;
    if (!parsed.has_value()) {
      Emit(MakeErrorResponse(
          id, "set_thinking_level",
          "Invalid thinking level; expected off, minimal, low, medium, high, "
          "xhigh, or max"));
      return;
    }
    SubmitSimpleCommand(id, "set_thinking_level",
                        pike::session::SessionCommand{
                            pike::session::SetThinkingLevel{.level = *parsed}});
  }

  void HandleCycleThinkingLevel(const std::optional<std::string>& id) {
    auto cycled = runtime.CycleThinkingLevel();
    if (!cycled.has_value()) {
      Emit(MakeErrorResponse(id, "cycle_thinking_level",
                             cycled.error().message));
      return;
    }
    if (!cycled->has_value()) {
      Emit(MakeDataResponse(
          id, "cycle_thinking_level",
          wire::Nullable<wire::RpcCycleThinkingLevelDataWire>{nullptr}));
      return;
    }
    Emit(MakeDataResponse(
        id, "cycle_thinking_level",
        wire::Nullable<wire::RpcCycleThinkingLevelDataWire>{
            wire::RpcCycleThinkingLevelDataWire{
                .level = std::string{pike::ai::ThinkingLevelName(**cycled)},
            }}));
  }

  void HandleGetAvailableThinkingLevels(const std::optional<std::string>& id) {
    wire::RpcThinkingLevelsDataWire data;
    for (const pike::ai::ThinkingLevel lvl :
         runtime.AvailableThinkingLevels()) {
      data.levels.emplace_back(pike::ai::ThinkingLevelName(lvl));
    }
    Emit(
        MakeDataResponse(id, "get_available_thinking_levels", std::move(data)));
  }

  void HandleCompact(const std::optional<std::string>& id,
                     std::string_view line) {
    auto cmd = ParseCommandWire<wire::RpcCompactCommandWire>(line);
    if (!cmd.has_value()) {
      Emit(MakeErrorResponse(id, "compact", cmd.error().message));
      return;
    }
    if (pending_compact.has_value()) {
      Emit(MakeErrorResponse(id, "compact", "compaction is already running"));
      return;
    }
    pending_compact = PendingRpc{.id = id, .command = "compact"};
    auto st = runtime.Session().Submit(
        pike::session::SessionCommand{pike::session::CompactSession{
            .instructions = cmd->customInstructions.value_or(std::string{}),
        }});
    if (!st.has_value() && pending_compact.has_value()) {
      pending_compact.reset();
      Emit(MakeErrorResponse(id, "compact", st.error().message));
    }
  }

  void HandleResolveApproval(const std::optional<std::string>& id,
                             const std::string& command_name,
                             std::string_view line) {
    auto cmd = ParseCommandWire<wire::RpcResolveApprovalCommandWire>(line);
    if (!cmd.has_value()) {
      Emit(MakeErrorResponse(id, command_name, cmd.error().message));
      return;
    }
    std::optional<pike::session::ApprovalDecision> decision;
    if (command_name == "reject") {
      decision = pike::session::ApprovalDecision::kReject;
    } else if (command_name == "approve") {
      if (cmd->session.value_or(false)) {
        decision = pike::session::ApprovalDecision::kApproveForSession;
      } else if (cmd->decision.has_value()) {
        decision = ParseApprovalDecision(*cmd->decision);
      } else {
        decision = pike::session::ApprovalDecision::kApproveOnce;
      }
    } else if (cmd->decision.has_value()) {
      decision = ParseApprovalDecision(*cmd->decision);
    }
    if (!decision.has_value()) {
      Emit(MakeErrorResponse(
          id, command_name,
          "Invalid or missing approval `decision` (expected approve_once, "
          "approve_session, or reject)"));
      return;
    }
    SubmitSimpleCommand(
        id, command_name,
        pike::session::SessionCommand{pike::session::ResolveApproval{
            .approval_id = cmd->approvalId.value_or(std::string{}),
            .decision = *decision,
        }});
  }

  pike::frontend::FrontendRuntime& runtime;
  OutputSink emit_line{};
  JsonEventProjector projector{};
  std::optional<PendingRpc> pending_prompt_ack{};
  std::optional<PendingRpc> pending_bash{};
  std::optional<PendingRpc> pending_compact{};
  std::optional<PendingRpc> pending_undo{};
  std::optional<PendingRpc> pending_model_refresh{};
  pike::AsyncOp active_model_refresh_op{};
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
  pike::session::ReadModelSubscription subscription;
};

RpcSessionDriver::RpcSessionDriver(pike::frontend::FrontendRuntime& runtime,
                                   OutputSink emit_line)
    : impl_(std::make_unique<Impl>(runtime, std::move(emit_line))) {}

RpcSessionDriver::~RpcSessionDriver() = default;

void RpcSessionDriver::HandleLine(std::string_view line) {
  impl_->HandleLine(line);
}

}  // namespace pike::cli
