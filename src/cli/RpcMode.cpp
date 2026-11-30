#include "pike/cli/RpcMode.hpp"

#include "HeadlessRuntime.hpp"
#include "JsonEventStream.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"

#include <glaze/glaze.hpp>

#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace pike::cli::rpc_wire {

struct ImageWire {
  std::string type{"image"};
  std::string data{};
  std::string mimeType{};
};

// Single-source wire struct for incoming RPC JSONL commands.
struct RequestWire {
  std::optional<std::string> id{};
  std::string type{};

  // prompt / steer / follow_up
  std::string message{};
  std::vector<ImageWire> images{};
  std::optional<std::string> streamingBehavior{};

  // new_session
  std::optional<std::string> parentSession{};

  // set_model
  std::optional<std::string> provider{};
  std::string modelId{};

  // set_thinking_level
  std::string level{};

  // set_steering_mode / set_follow_up_mode
  std::string mode{};

  // compact
  std::optional<std::string> customInstructions{};

  // set_auto_compaction / set_auto_retry
  std::optional<bool> enabled{};

  // bash
  std::string command{};
  bool excludeFromContext{false};

  // stop_background_job
  std::optional<std::string> job_id{};

  // export_html / switch_session / fork / get_entries / set_session_name
  std::optional<std::string> outputPath{};
  std::string sessionPath{};
  std::string entryId{};
  std::optional<std::string> since{};
  std::optional<std::string> name{};
};

struct OkNoDataWire {
  std::optional<std::string> id{};
  std::string type{"response"};
  std::string command{};
  bool success{true};
};

struct OkRawDataWire {
  std::optional<std::string> id{};
  std::string type{"response"};
  std::string command{};
  bool success{true};
  glz::raw_json data{};
};

struct ErrorWire {
  std::optional<std::string> id{};
  std::string type{"response"};
  std::string command{};
  bool success{false};
  std::string error{};
};

}  // namespace pike::cli::rpc_wire

namespace pike::cli {
namespace {

constexpr glz::opts kReadOpts{.error_on_unknown_keys = false};
constexpr glz::opts kWriteOpts{.skip_null_members = true};

std::string TrimAscii(std::string_view text) {
  std::size_t start = 0;
  while (start < text.size() &&
         std::isspace(static_cast<unsigned char>(text[start])) != 0) {
    ++start;
  }
  std::size_t end = text.size();
  while (end > start &&
         std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
    --end;
  }
  return std::string{text.substr(start, end - start)};
}

// Preserve exact 64-bit unsigned/signed integers (e.g., file_identity.mtime_ns)
// across RPC responses such as get_messages.
using JsonValue = glz::generic_u64;

std::string WriteJsonObj(const JsonValue::object_t& obj) {
  JsonValue wrapped;
  wrapped.data = obj;
  std::string out;
  (void)glz::write_json(wrapped, out);
  return out;
}

JsonValue ParseJsonOrNull(std::string_view raw) {
  JsonValue parsed{};
  if (!raw.empty() && !glz::read_json(parsed, raw)) {
    return parsed;
  }
  return JsonValue{nullptr};
}

std::optional<pike::config::QueueDeliveryMode> ParseCanonicalQueueMode(
    std::string_view raw) noexcept {
  if (raw == "all") {
    return pike::config::QueueDeliveryMode::kAll;
  }
  if (raw == "one-at-a-time") {
    return pike::config::QueueDeliveryMode::kOneAtATime;
  }
  return std::nullopt;
}

std::vector<pike::ai::ImageBlock> ConvertImages(
    const std::vector<rpc_wire::ImageWire>& wire_images) {
  std::vector<pike::ai::ImageBlock> out;
  out.reserve(wire_images.size());
  for (const rpc_wire::ImageWire& img : wire_images) {
    out.push_back(pike::ai::ImageBlock{
        .data = img.data,
        .mime_type = img.mimeType,
    });
  }
  return out;
}

std::optional<pike::ai::ThinkingLevel> ParseCanonicalThinkingLevel(
    std::string_view raw) noexcept {
  if (raw == "off") {
    return pike::ai::ThinkingLevel::kOff;
  }
  if (raw == "minimal") {
    return pike::ai::ThinkingLevel::kMinimal;
  }
  if (raw == "low") {
    return pike::ai::ThinkingLevel::kLow;
  }
  if (raw == "medium") {
    return pike::ai::ThinkingLevel::kMedium;
  }
  if (raw == "high") {
    return pike::ai::ThinkingLevel::kHigh;
  }
  if (raw == "xhigh") {
    return pike::ai::ThinkingLevel::kXHigh;
  }
  if (raw == "max") {
    return pike::ai::ThinkingLevel::kMax;
  }
  return std::nullopt;
}

bool IsConversationMessage(const pike::session::ConversationRecord& rec) {
  return std::holds_alternative<pike::session::SessionGenesisRecord>(rec) ||
         std::holds_alternative<pike::session::RuntimeContextDeltaRecord>(
             rec) ||
         std::holds_alternative<pike::session::UserPromptRecord>(rec) ||
         std::holds_alternative<pike::session::AssistantTurnRecord>(rec) ||
         std::holds_alternative<pike::session::ToolExecutionRecord>(rec) ||
         std::holds_alternative<pike::session::UserBashRecord>(rec);
}

std::size_t CountActiveMessages(const pike::session::ReadModelBase& snap) {
  std::size_t count = 0;
  for (const pike::session::ReadRecord* rec :
       pike::session::ActiveLineageRecords(snap)) {
    if (IsConversationMessage(rec->record)) {
      ++count;
    }
  }
  return count;
}

template <typename Wire>
std::string WriteWire(const Wire& wire) {
  std::string out;
  (void)glz::write<kWriteOpts>(wire, out);
  return out;
}

}  // namespace

struct RpcSessionHost::Impl {
  struct PendingRequest {
    std::optional<std::string> id{};
    std::string command{};
  };

  struct PendingPromptAck {
    std::optional<std::string> id{};
    std::string command{};
    std::string disposition{};
  };

  using CommandHandler = void (Impl::*)(const rpc_wire::RequestWire&);

  pike::frontend::SessionChannel& channel;
  OutputLineFn write_line;
  pike::LifetimeOwner<Impl> lifetime{this};
  pike::frontend::ChannelSubscription subscription{};
  detail::JsonEventEmitter emitter{};
  std::optional<PendingPromptAck> pending_prompt_ack{};
  std::optional<PendingRequest> pending_compaction{};
  std::optional<PendingRequest> pending_bash{};
  std::vector<PendingRequest> pending_aborts{};
  std::function<void()> on_idle{};
  bool started{false};

  Impl(pike::frontend::SessionChannel& ch, OutputLineFn out)
      : channel(ch), write_line(std::move(out)) {}

  ~Impl() {
    lifetime.Invalidate();
    subscription.Reset();
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  void EmitLine(std::string_view line) {
    if (!write_line) {
      return;
    }
    write_line(line);
  }

  void EmitOk(const std::optional<std::string>& id, std::string_view command) {
    EmitLine(WriteWire(rpc_wire::OkNoDataWire{
        .id = id,
        .command = std::string{command},
    }));
  }

  void EmitOkRaw(const std::optional<std::string>& id, std::string_view command,
                 std::string raw_data_json) {
    EmitLine(WriteWire(rpc_wire::OkRawDataWire{
        .id = id,
        .command = std::string{command},
        .data = glz::raw_json{std::move(raw_data_json)},
    }));
  }

  void EmitError(const std::optional<std::string>& id, std::string_view command,
                 std::string_view message) {
    EmitLine(WriteWire(rpc_wire::ErrorWire{
        .id = id,
        .command = std::string{command},
        .error = std::string{message},
    }));
  }

  [[nodiscard]] bool IsIdle() const noexcept {
    return channel.Snapshot().status !=
               pike::session::SessionStatus::kRunning &&
           !pending_compaction.has_value() && !pending_bash.has_value() &&
           pending_aborts.empty();
  }

  void NotifyIfIdle() {
    const auto weak = lifetime.Weak();
    if (IsIdle() && on_idle) {
      auto cb = on_idle;
      cb();
      (void)weak.Alive();
    }
  }

  bool EmitLines(const std::vector<std::string>& lines) {
    const auto weak = lifetime.Weak();
    for (const std::string& line : lines) {
      EmitLine(line);
      if (!weak.Alive()) {
        return false;
      }
    }
    return true;
  }

  bool FlushPendingAborts() {
    const auto weak = lifetime.Weak();
    std::vector<PendingRequest> aborts = std::move(pending_aborts);
    pending_aborts.clear();
    for (const PendingRequest& req : aborts) {
      EmitOk(req.id, req.command);
      if (!weak.Alive()) {
        return false;
      }
    }
    return true;
  }

  void FlushPendingPromptAck() {
    if (!pending_prompt_ack.has_value()) {
      return;
    }
    const PendingPromptAck ack = std::move(*pending_prompt_ack);
    pending_prompt_ack.reset();
    JsonValue::object_t data;
    data["disposition"] = ack.disposition;
    EmitOkRaw(ack.id, ack.command, WriteJsonObj(data));
  }

  void OnEvent(const pike::session::ReadModelEvent& event) {
    const auto weak = lifetime.Weak();
    if (pending_prompt_ack.has_value()) {
      FlushPendingPromptAck();
      if (!weak.Alive()) {
        return;
      }
    }
    std::vector<std::string> lines;
    emitter.OnEvent(event, channel.Snapshot(), lines,
                    channel.ProviderStatuses());
    if (!EmitLines(lines)) {
      return;
    }

    const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
    if (patch == nullptr) {
      return;
    }

    std::visit(
        [this, weak](const auto& payload) {
          using T = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<T, pike::session::CompactionFinished>) {
            if (pending_compaction.has_value()) {
              const PendingRequest req = std::move(*pending_compaction);
              pending_compaction.reset();
              if (payload.success) {
                EmitOkRaw(req.id, req.command,
                          detail::EncodeWireCompactionResultJson(payload));
              } else {
                EmitError(req.id, req.command,
                          payload.error_message.empty()
                              ? std::string{"compaction failed"}
                              : payload.error_message);
              }
            }
          } else if constexpr (std::is_same_v<
                                   T, pike::session::UserBashFinished>) {
            if (pending_bash.has_value()) {
              const PendingRequest req = std::move(*pending_bash);
              pending_bash.reset();
              if (!payload.persist_error.empty()) {
                EmitError(req.id, req.command, payload.persist_error);
              } else {
                JsonValue::object_t data;
                data["output"] = payload.record.output;
                if (!payload.record.cancelled &&
                    payload.record.exit_code >= 0) {
                  data["exitCode"] =
                      static_cast<double>(payload.record.exit_code);
                }
                data["cancelled"] = payload.record.cancelled;
                data["truncated"] = payload.record.truncated;
                if (!payload.record.full_output_path.empty()) {
                  data["fullOutputPath"] = payload.record.full_output_path;
                }
                EmitOkRaw(req.id, req.command, WriteJsonObj(data));
              }
            }
          } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
            (void)FlushPendingAborts();
          } else if constexpr (std::is_same_v<T,
                                              pike::session::SessionClosed>) {
            if (pending_compaction.has_value()) {
              const PendingRequest req = std::move(*pending_compaction);
              pending_compaction.reset();
              EmitError(req.id, req.command, "session closed");
              if (!weak.Alive()) {
                return;
              }
            }
            if (pending_bash.has_value()) {
              const PendingRequest req = std::move(*pending_bash);
              pending_bash.reset();
              EmitError(req.id, req.command, "session closed");
              if (!weak.Alive()) {
                return;
              }
            }
            (void)FlushPendingAborts();
          }
        },
        patch->payload);

    if (!weak.Alive()) {
      return;
    }
    NotifyIfIdle();
  }

  // ---- Command Handlers (one method per command family, single dispatch) ----

  void SubmitPromptWithAck(const rpc_wire::RequestWire& req,
                           pike::session::SubmitPrompt cmd,
                           std::string disposition) {
    const auto weak = lifetime.Weak();
    pending_prompt_ack = PendingPromptAck{
        .id = req.id,
        .command = req.type,
        .disposition = std::move(disposition),
    };
    const auto res =
        channel.Submit(pike::session::SessionCommand{std::move(cmd)});
    if (!weak.Alive()) {
      return;
    }
    if (pending_prompt_ack.has_value()) {
      const PendingPromptAck ack = std::move(*pending_prompt_ack);
      pending_prompt_ack.reset();
      if (!res.has_value()) {
        EmitError(ack.id, ack.command, res.error().message);
      } else {
        JsonValue::object_t data;
        data["disposition"] = ack.disposition;
        EmitOkRaw(ack.id, ack.command, WriteJsonObj(data));
      }
    }
  }

  void CmdPrompt(const rpc_wire::RequestWire& req) {
    if (req.message.empty() && req.images.empty()) {
      EmitError(req.id, req.type, "prompt requires a non-empty message");
      return;
    }
    const bool was_running =
        channel.Snapshot().status == pike::session::SessionStatus::kRunning;
    pike::session::SubmitPrompt cmd{
        .prompt = req.message,
        .images = ConvertImages(req.images),
        .delivery = pike::session::PromptDelivery::kSteer,
        .reject_if_busy = false,
    };
    if (req.streamingBehavior.has_value()) {
      if (*req.streamingBehavior == "steer") {
        cmd.delivery = pike::session::PromptDelivery::kSteer;
      } else if (*req.streamingBehavior == "followUp") {
        cmd.delivery = pike::session::PromptDelivery::kFollowUp;
      } else {
        EmitError(req.id, req.type,
                  "invalid streamingBehavior: expected 'steer' or 'followUp'");
        return;
      }
    } else {
      cmd.reject_if_busy = true;
    }
    SubmitPromptWithAck(req, std::move(cmd),
                        was_running ? "queued" : "started");
  }

  void CmdSteerOrFollowUp(const rpc_wire::RequestWire& req) {
    if (req.message.empty() && req.images.empty()) {
      EmitError(req.id, req.type, req.type + " requires a non-empty message");
      return;
    }
    SubmitPromptWithAck(
        req,
        pike::session::SubmitPrompt{
            .prompt = req.message,
            .images = ConvertImages(req.images),
            .delivery = req.type == "follow_up"
                            ? pike::session::PromptDelivery::kFollowUp
                            : pike::session::PromptDelivery::kSteer,
            .reject_if_busy = false,
        },
        "queued");
  }

  void CmdAbort(const rpc_wire::RequestWire& req) {
    const auto weak = lifetime.Weak();
    const bool running =
        channel.Snapshot().status == pike::session::SessionStatus::kRunning;
    if (running) {
      pending_aborts.push_back(
          PendingRequest{.id = req.id, .command = req.type});
    }
    const auto res = channel.Submit(
        pike::session::SessionCommand{pike::session::InterruptRun{}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      if (running && !pending_aborts.empty()) {
        pending_aborts.pop_back();
      }
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    if (!running) {
      EmitOk(req.id, req.type);
      return;
    }
    if (channel.Snapshot().status != pike::session::SessionStatus::kRunning &&
        !pending_aborts.empty()) {
      (void)FlushPendingAborts();
    }
  }

  void CmdClearQueue(const rpc_wire::RequestWire& req) {
    const auto weak = lifetime.Weak();
    JsonValue::array_t steering;
    JsonValue::array_t follow_up;
    for (const pike::session::QueuedPrompt& qp :
         channel.Snapshot().queued_prompts) {
      if (qp.synthetic) {
        continue;
      }
      if (qp.delivery == pike::session::PromptDelivery::kFollowUp) {
        follow_up.emplace_back(qp.text);
      } else {
        steering.emplace_back(qp.text);
      }
    }
    const auto res = channel.Submit(
        pike::session::SessionCommand{pike::session::ClearQueuedPrompts{}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    JsonValue::object_t data;
    data["steering"].data = std::move(steering);
    data["followUp"].data = std::move(follow_up);
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdNewSession(const rpc_wire::RequestWire& req) {
    const auto weak = lifetime.Weak();
    const auto res =
        channel.Submit(pike::session::SessionCommand{pike::session::NewSession{
            .parent_session = req.parentSession.value_or(""),
        }});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    JsonValue::object_t data;
    data["cancelled"] = false;
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdGetState(const rpc_wire::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    JsonValue::object_t state;
    if (const auto info = channel.CurrentModelInfo(); info.has_value()) {
      state["model"] = ParseJsonOrNull(
          detail::EncodeWireModelJson(*info, channel.ProviderStatuses()));
    }
    state["thinkingLevel"] = snap.thinking_level;
    state["isStreaming"] =
        snap.status == pike::session::SessionStatus::kRunning;
    state["isCompacting"] =
        snap.recovery.phase == pike::session::RecoveryPhase::kCompacting;
    state["steeringMode"] = detail::FormatWireQueueMode(snap.steering_mode);
    state["followUpMode"] = detail::FormatWireQueueMode(snap.follow_up_mode);
    if (snap.persisted && !snap.session_locator.empty()) {
      state["sessionFile"] = snap.session_locator;
    }
    state["sessionId"] = snap.session_id;
    if (!snap.session_name.empty()) {
      state["sessionName"] = snap.session_name;
    }
    state["autoCompactionEnabled"] = snap.auto_compaction_enabled;
    state["messageCount"] = static_cast<double>(CountActiveMessages(snap));
    state["pendingMessageCount"] =
        static_cast<double>(snap.queued_prompts.size());
    state["turn_settled"] = snap.turn_settled();
    state["quiescent"] = snap.quiescent();
    JsonValue::array_t bg_jobs;
    bg_jobs.reserve(snap.active_background_jobs.size());
    for (const pike::session::ActiveBackgroundJob& job :
         snap.active_background_jobs) {
      JsonValue::object_t j;
      j["job_id"] = job.job_id;
      j["tool_call_id"] = job.tool_call_id;
      j["display_command"] = job.display_command;
      j["started_ms"] = job.started_ms;
      if (job.spill_path.has_value() && !job.spill_path->empty()) {
        j["spill_path"] = *job.spill_path;
      }
      j["running"] = job.running;
      j["auto_backgrounded"] = job.auto_backgrounded;
      bg_jobs.emplace_back(std::move(j));
    }
    state["active_background_jobs"].data = std::move(bg_jobs);
    EmitOkRaw(req.id, req.type, WriteJsonObj(state));
  }

  void CmdSetModel(const rpc_wire::RequestWire& req) {
    if (req.modelId.empty() || !req.provider.has_value() ||
        req.provider->empty()) {
      EmitError(req.id, req.type, "set_model requires provider and modelId");
      return;
    }
    std::optional<pike::ai::ModelInfo> found;
    for (const pike::ai::ModelInfo& m : channel.AvailableModels()) {
      if (m.provider == *req.provider && m.id == req.modelId) {
        found = m;
        break;
      }
    }
    if (!found.has_value()) {
      EmitError(req.id, req.type,
                "Model not found: " + *req.provider + "/" + req.modelId);
      return;
    }
    const auto weak = lifetime.Weak();
    const std::string target = *req.provider + "/" + req.modelId;
    const auto res = channel.SwitchModel(target);
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOkRaw(req.id, req.type,
              detail::EncodeWireModelJson(*found, channel.ProviderStatuses()));
  }

  void CmdCycleModel(const rpc_wire::RequestWire& req) {
    const auto weak = lifetime.Weak();
    const auto cycled = channel.CycleModel(/*backward=*/false);
    if (!weak.Alive()) {
      return;
    }
    if (!cycled.has_value()) {
      EmitError(req.id, req.type, cycled.error().message);
      return;
    }
    if (!cycled->has_value()) {
      EmitOkRaw(req.id, req.type, "null");
      return;
    }
    JsonValue::object_t data;
    data["model"] = ParseJsonOrNull(detail::EncodeWireModelJson(
        (*cycled)->model, channel.ProviderStatuses()));
    data["thinkingLevel"] =
        std::string{pike::ai::ThinkingLevelName((*cycled)->thinking_level)};
    data["isScoped"] = (*cycled)->is_scoped;
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdGetAvailableModels(const rpc_wire::RequestWire& req) {
    JsonValue::array_t models;
    const auto& avail = channel.AvailableModels();
    const auto& providers = channel.ProviderStatuses();
    if (!avail.empty()) {
      models.reserve(avail.size());
      for (const pike::ai::ModelInfo& m : avail) {
        models.emplace_back(
            ParseJsonOrNull(detail::EncodeWireModelJson(m, providers)));
      }
    } else {
      const auto& ids = channel.ModelIds();
      models.reserve(ids.size());
      for (const std::string& id : ids) {
        pike::ai::ModelInfo fallback{};
        fallback.id = id;
        fallback.name = id;
        fallback.provider = std::string{channel.ProviderName()};
        models.emplace_back(
            ParseJsonOrNull(detail::EncodeWireModelJson(fallback, providers)));
      }
    }
    JsonValue::object_t data;
    data["models"].data = std::move(models);
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdSetThinkingLevel(const rpc_wire::RequestWire& req) {
    const auto parsed = ParseCanonicalThinkingLevel(req.level);
    if (!parsed.has_value()) {
      EmitError(req.id, req.type,
                "invalid thinking level: expected off, minimal, low, medium, "
                "high, xhigh, or max");
      return;
    }
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(pike::session::SessionCommand{
        pike::session::SetThinkingLevel{.level = *parsed}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOk(req.id, req.type);
  }

  void CmdCycleThinkingLevel(const rpc_wire::RequestWire& req) {
    const auto weak = lifetime.Weak();
    const auto cycled = channel.CycleThinkingLevel();
    if (!weak.Alive()) {
      return;
    }
    if (!cycled.has_value()) {
      EmitError(req.id, req.type, cycled.error().message);
      return;
    }
    if (!cycled->has_value()) {
      EmitOkRaw(req.id, req.type, "null");
      return;
    }
    JsonValue::object_t data;
    data["level"] = std::string{pike::ai::ThinkingLevelName(**cycled)};
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdGetAvailableThinkingLevels(const rpc_wire::RequestWire& req) {
    JsonValue::array_t levels;
    for (const pike::ai::ThinkingLevel lvl :
         channel.AvailableThinkingLevels()) {
      levels.emplace_back(std::string{pike::ai::ThinkingLevelName(lvl)});
    }
    JsonValue::object_t data;
    data["levels"].data = std::move(levels);
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdSetQueueMode(const rpc_wire::RequestWire& req) {
    const auto parsed = ParseCanonicalQueueMode(req.mode);
    if (!parsed.has_value()) {
      EmitError(req.id, req.type,
                "invalid queue mode: expected 'all' or 'one-at-a-time'");
      return;
    }
    pike::session::SetQueueMode cmd{};
    if (req.type == "set_steering_mode") {
      cmd.steering_mode = parsed;
    } else {
      cmd.follow_up_mode = parsed;
    }
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(pike::session::SessionCommand{cmd});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOk(req.id, req.type);
  }

  void CmdCompact(const rpc_wire::RequestWire& req) {
    if (pending_compaction.has_value()) {
      EmitError(req.id, req.type, "compaction already in progress");
      return;
    }
    const auto weak = lifetime.Weak();
    pending_compaction = PendingRequest{.id = req.id, .command = req.type};
    const auto res = channel.Submit(
        pike::session::SessionCommand{pike::session::CompactSession{
            .instructions = req.customInstructions.value_or(""),
        }});
    if (!weak.Alive()) {
      return;
    }
    // `SubmitCompact` may synchronously emit `CompactionFinished` (which
    // already responded and cleared `pending_compaction`) before returning
    // an error; emit an error here only if no response was emitted yet.
    if (!res.has_value() && pending_compaction.has_value()) {
      pending_compaction.reset();
      EmitError(req.id, req.type, res.error().message);
    }
  }

  void CmdSetAutoCompaction(const rpc_wire::RequestWire& req) {
    if (!req.enabled.has_value()) {
      EmitError(req.id, req.type,
                "set_auto_compaction requires boolean enabled");
      return;
    }
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(pike::session::SessionCommand{
        pike::session::SetAutoCompaction{.enabled = *req.enabled}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOk(req.id, req.type);
  }

  void CmdSetAutoRetry(const rpc_wire::RequestWire& req) {
    if (!req.enabled.has_value()) {
      EmitError(req.id, req.type, "set_auto_retry requires boolean enabled");
      return;
    }
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(pike::session::SessionCommand{
        pike::session::SetAutoRetry{.enabled = *req.enabled}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOk(req.id, req.type);
  }

  void CmdAbortRetry(const rpc_wire::RequestWire& req) {
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(
        pike::session::SessionCommand{pike::session::AbortRetry{}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOk(req.id, req.type);
  }

  void CmdBash(const rpc_wire::RequestWire& req) {
    if (req.command.empty()) {
      EmitError(req.id, req.type, "bash requires a non-empty command");
      return;
    }
    if (pending_bash.has_value()) {
      EmitError(req.id, req.type, "bash command already in progress");
      return;
    }
    const auto weak = lifetime.Weak();
    pending_bash = PendingRequest{.id = req.id, .command = req.type};
    const auto res =
        channel.Submit(pike::session::SessionCommand{pike::session::RunUserBash{
            .command = req.command,
            .exclude_from_context = req.excludeFromContext,
            .request_id = req.id,
        }});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value() && pending_bash.has_value()) {
      pending_bash.reset();
      EmitError(req.id, req.type, res.error().message);
    }
  }

  void CmdAbortBash(const rpc_wire::RequestWire& req) {
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(
        pike::session::SessionCommand{pike::session::AbortUserBash{}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOk(req.id, req.type);
  }

  void CmdStopBackgroundJob(const rpc_wire::RequestWire& req) {
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(
        pike::session::SessionCommand{pike::session::StopBackgroundJob{
            .job_id = req.job_id.value_or(""),
        }});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOk(req.id, req.type);
  }

  void CmdGetSessionStats(const rpc_wire::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    const pike::session::SessionStats stats =
        pike::session::ComputeSessionStats(snap, channel.CurrentModelInfo());
    EmitOkRaw(req.id, req.type,
              detail::EncodeWireSessionStatsJson(stats, snap));
  }

  void CmdExportHtml(const rpc_wire::RequestWire& req) {
    EmitError(req.id, req.type, "export_html is not supported");
  }

  void CmdSwitchSession(const rpc_wire::RequestWire& req) {
    if (req.sessionPath.empty()) {
      EmitError(req.id, req.type, "switch_session requires sessionPath");
      return;
    }
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(pike::session::SessionCommand{
        pike::session::ResumeSession{.session_path_or_id = req.sessionPath}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    JsonValue::object_t data;
    data["cancelled"] = false;
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdFork(const rpc_wire::RequestWire& req) {
    if (req.entryId.empty()) {
      EmitError(req.id, req.type, "fork requires entryId");
      return;
    }
    const auto weak = lifetime.Weak();
    const auto res =
        channel.Submit(pike::session::SessionCommand{pike::session::ForkSession{
            .entry_id = req.entryId, .at_entry = false}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    JsonValue::object_t data;
    data["text"] = channel.Snapshot().forked_editor_text;
    data["cancelled"] = false;
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdClone(const rpc_wire::RequestWire& req) {
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(
        pike::session::SessionCommand{pike::session::CloneSession{}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    JsonValue::object_t data;
    data["cancelled"] = false;
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdGetForkMessages(const rpc_wire::RequestWire& req) {
    JsonValue::array_t messages;
    for (const pike::session::ForkableUserMessage& item :
         pike::session::ListForkableUserMessages(channel.Snapshot())) {
      JsonValue::object_t m;
      m["entryId"] = item.entry_id;
      m["text"] = item.text;
      messages.emplace_back(std::move(m));
    }
    JsonValue::object_t data;
    data["messages"].data = std::move(messages);
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdGetEntries(const rpc_wire::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    std::size_t start_idx = 0;
    if (req.since.has_value()) {
      bool found = false;
      for (std::size_t i = 0; i < snap.records.size(); ++i) {
        if (snap.records[i].id == *req.since) {
          start_idx = i + 1;
          found = true;
          break;
        }
      }
      if (!found) {
        EmitError(req.id, req.type, "Entry not found: " + *req.since);
        return;
      }
    }
    JsonValue::array_t entries;
    for (std::size_t i = start_idx; i < snap.records.size(); ++i) {
      const pike::session::ReadRecord& rec = snap.records[i];
      entries.emplace_back(
          ParseJsonOrNull(pike::session::EncodeSessionEntryJson(
              rec.id, rec.parent_id, rec.timestamp, rec.record)));
    }
    JsonValue::object_t data;
    data["entries"].data = std::move(entries);
    if (snap.active_cursor.empty()) {
      data["leafId"] = nullptr;
    } else {
      data["leafId"] = snap.active_cursor;
    }
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdGetTree(const rpc_wire::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    JsonValue::object_t data;
    data["tree"] = ParseJsonOrNull(detail::EncodeWireSessionTreeJson(snap));
    if (snap.active_cursor.empty()) {
      data["leafId"] = nullptr;
    } else {
      data["leafId"] = snap.active_cursor;
    }
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdGetLastAssistantText(const rpc_wire::RequestWire& req) {
    const auto text =
        pike::session::ExtractLastAssistantText(channel.Snapshot());
    JsonValue::object_t data;
    if (text.has_value()) {
      data["text"] = *text;
    } else {
      data["text"] = nullptr;
    }
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdSetSessionName(const rpc_wire::RequestWire& req) {
    const std::string trimmed = TrimAscii(req.name.value_or(""));
    if (trimmed.empty()) {
      EmitError(req.id, req.type, "Session name cannot be empty");
      return;
    }
    const auto weak = lifetime.Weak();
    const auto res = channel.Submit(pike::session::SessionCommand{
        pike::session::SetSessionName{.name = trimmed}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOk(req.id, req.type);
  }

  void CmdGetMessages(const rpc_wire::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    JsonValue::array_t messages;
    for (const pike::session::ReadRecord* rec :
         pike::session::ActiveLineageRecords(snap)) {
      if (!IsConversationMessage(rec->record)) {
        continue;
      }
      if (const auto encoded =
              pike::session::EncodeSessionMessageJson(rec->record, 0);
          encoded.has_value()) {
        messages.emplace_back(ParseJsonOrNull(*encoded));
      }
    }
    JsonValue::object_t data;
    data["messages"].data = std::move(messages);
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  void CmdGetCommands(const rpc_wire::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    JsonValue::array_t commands;
    for (const pike::session::ResourceCommand& cmd :
         pike::session::ListResourceCommands(snap)) {
      JsonValue::object_t src;
      src["path"] = cmd.file_path;
      src["source"] = "local";
      src["scope"] = (!snap.cwd.empty() && cmd.file_path.starts_with(snap.cwd))
                         ? "project"
                         : "user";
      src["origin"] = "top-level";

      JsonValue::object_t item;
      item["name"] = cmd.name;
      if (!cmd.description.empty()) {
        item["description"] = cmd.description;
      }
      item["source"] =
          cmd.source == pike::session::ResourceCommandSource::kSkill ? "skill"
                                                                     : "prompt";
      item["sourceInfo"].data = std::move(src);
      commands.emplace_back(std::move(item));
    }
    JsonValue::object_t data;
    data["commands"].data = std::move(commands);
    EmitOkRaw(req.id, req.type, WriteJsonObj(data));
  }

  static const std::unordered_map<std::string_view, CommandHandler>&
  DispatchTable() {
    static const std::unordered_map<std::string_view, CommandHandler> kTable = {
        {"prompt", &Impl::CmdPrompt},
        {"steer", &Impl::CmdSteerOrFollowUp},
        {"follow_up", &Impl::CmdSteerOrFollowUp},
        {"abort", &Impl::CmdAbort},
        {"clear_queue", &Impl::CmdClearQueue},
        {"new_session", &Impl::CmdNewSession},
        {"get_state", &Impl::CmdGetState},
        {"set_model", &Impl::CmdSetModel},
        {"cycle_model", &Impl::CmdCycleModel},
        {"get_available_models", &Impl::CmdGetAvailableModels},
        {"set_thinking_level", &Impl::CmdSetThinkingLevel},
        {"cycle_thinking_level", &Impl::CmdCycleThinkingLevel},
        {"get_available_thinking_levels", &Impl::CmdGetAvailableThinkingLevels},
        {"set_steering_mode", &Impl::CmdSetQueueMode},
        {"set_follow_up_mode", &Impl::CmdSetQueueMode},
        {"compact", &Impl::CmdCompact},
        {"set_auto_compaction", &Impl::CmdSetAutoCompaction},
        {"set_auto_retry", &Impl::CmdSetAutoRetry},
        {"abort_retry", &Impl::CmdAbortRetry},
        {"bash", &Impl::CmdBash},
        {"abort_bash", &Impl::CmdAbortBash},
        {"stop_background_job", &Impl::CmdStopBackgroundJob},
        {"get_session_stats", &Impl::CmdGetSessionStats},
        {"export_html", &Impl::CmdExportHtml},
        {"switch_session", &Impl::CmdSwitchSession},
        {"fork", &Impl::CmdFork},
        {"clone", &Impl::CmdClone},
        {"get_fork_messages", &Impl::CmdGetForkMessages},
        {"get_entries", &Impl::CmdGetEntries},
        {"get_tree", &Impl::CmdGetTree},
        {"get_last_assistant_text", &Impl::CmdGetLastAssistantText},
        {"set_session_name", &Impl::CmdSetSessionName},
        {"get_messages", &Impl::CmdGetMessages},
        {"get_commands", &Impl::CmdGetCommands},
    };
    return kTable;
  }

  void HandleLine(std::string_view raw_line) {
    const auto weak = lifetime.Weak();
    const std::string trimmed = TrimAscii(raw_line);
    if (trimmed.empty()) {
      return;
    }
    rpc_wire::RequestWire req{};
    if (const auto ec = glz::read<kReadOpts>(req, trimmed); ec) {
      // Never echo raw input bytes back on parse error (ADR-0005 §5).
      EmitError(std::nullopt, "parse", "Failed to parse command: invalid JSON");
      return;
    }
    if (req.type == "extension_ui_response") {
      return;
    }
    if (req.type.empty()) {
      EmitError(req.id, "parse", "Missing required command 'type'");
      return;
    }

    const auto& table = DispatchTable();
    if (const auto it = table.find(req.type); it != table.end()) {
      (this->*(it->second))(req);
    } else {
      EmitError(req.id, req.type, "Unknown command: " + req.type);
    }
    if (!weak.Alive()) {
      return;
    }
    NotifyIfIdle();
  }

  void RequestShutdown() {
    const auto weak = lifetime.Weak();
    if (channel.Snapshot().status == pike::session::SessionStatus::kRunning) {
      (void)channel.Submit(
          pike::session::SessionCommand{pike::session::InterruptRun{}});
      if (!weak.Alive()) {
        return;
      }
    }
    if (pending_bash.has_value()) {
      (void)channel.Submit(
          pike::session::SessionCommand{pike::session::AbortUserBash{}});
    }
  }
};

RpcSessionHost::RpcSessionHost(pike::frontend::SessionChannel& channel,
                               OutputLineFn write_line)
    : impl_(std::make_unique<Impl>(channel, std::move(write_line))) {}

RpcSessionHost::~RpcSessionHost() = default;

void RpcSessionHost::Start() {
  if (impl_->started) {
    return;
  }
  impl_->started = true;
  const auto weak = impl_->lifetime.Weak();
  impl_->subscription = impl_->channel.Subscribe(
      [weak](const pike::session::ReadModelEvent& event) {
        if (Impl* self = weak.Get()) {
          self->OnEvent(event);
        }
      });
}

void RpcSessionHost::HandleLine(std::string_view line) {
  impl_->HandleLine(line);
}

void RpcSessionHost::RequestShutdown() { impl_->RequestShutdown(); }

bool RpcSessionHost::IsIdle() const noexcept { return impl_->IsIdle(); }

void RpcSessionHost::SetOnIdle(std::function<void()> cb) {
  impl_->on_idle = std::move(cb);
}

namespace {

void DrainCompleteLines(std::string& buffer, RpcSessionHost& host) {
  std::size_t pos = 0;
  while (true) {
    const std::size_t nl = buffer.find('\n', pos);
    if (nl == std::string::npos) {
      break;
    }
    std::string_view line{buffer.data() + pos, nl - pos};
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    host.HandleLine(line);
    pos = nl + 1;
  }
  if (pos > 0) {
    buffer.erase(0, pos);
  }
}

void FlushTrailingBuffer(std::string& buffer, RpcSessionHost& host) {
  if (buffer.empty()) {
    return;
  }
  std::string_view line{buffer};
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  host.HandleLine(line);
  buffer.clear();
}

enum class StdinReadResult : std::uint8_t {
  kWouldBlock = 0,
  kEof,
  kError,
};

StdinReadResult DrainNonBlockingStdin(int fd, std::string& line_buffer,
                                      RpcSessionHost& host,
                                      const bool& io_failed) {
  std::array<char, 8192> chunk{};
  while (true) {
    const ssize_t n = ::read(fd, chunk.data(), chunk.size());
    if (n > 0) {
      line_buffer.append(chunk.data(), static_cast<std::size_t>(n));
      DrainCompleteLines(line_buffer, host);
      if (io_failed) {
        return StdinReadResult::kWouldBlock;
      }
      continue;
    }
    if (n == 0) {
      FlushTrailingBuffer(line_buffer, host);
      return StdinReadResult::kEof;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return StdinReadResult::kWouldBlock;
    }
    return StdinReadResult::kError;
  }
}

bool ReadStdinToEof(int fd, std::string& line_buffer) {
  std::array<char, 8192> chunk{};
  while (true) {
    const ssize_t n = ::read(fd, chunk.data(), chunk.size());
    if (n > 0) {
      line_buffer.append(chunk.data(), static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      return true;
    }
    if (errno == EINTR) {
      continue;
    }
    return false;
  }
}

pike::Status EnableNonBlockingStdin(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        std::string{"fcntl(stdin, F_GETFL) failed: "} + std::strerror(errno));
  }
  if ((flags & O_NONBLOCK) == 0 &&
      ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
    return pike::Fail(
        pike::ErrorCode::kIoError,
        std::string{"fcntl(stdin, F_SETFL) failed: "} + std::strerror(errno));
  }
  return pike::Ok();
}

int RunRpcOverChannel(pike::frontend::SessionChannel& channel) {
  detail::IgnoreSigpipe();
  for (const std::string& diag : channel.StartupDiagnostics()) {
    detail::WriteStderrLine("Warning: " + diag);
  }

  pike::EventLoop& loop = channel.Loop();
  const pike::OpId done_op = loop.CreateOp();
  bool shutdown_requested = false;
  bool io_failed = false;
  bool stdin_registered = false;
  std::string line_buffer;

  std::unique_ptr<RpcSessionHost> host;
  std::unique_ptr<detail::ReactorLineWriter> writer;

  auto maybe_complete = [&]() {
    if (io_failed ||
        (shutdown_requested && host->IsIdle() && !writer->HasPending())) {
      loop.Complete(done_op);
    }
  };

  writer = std::make_unique<detail::ReactorLineWriter>(
      loop, STDOUT_FILENO, maybe_complete, [&](std::string_view err_msg) {
        detail::WriteStderrLine("Error: failed to write stdout: " +
                                std::string{err_msg});
        io_failed = true;
        shutdown_requested = true;
        if (stdin_registered) {
          (void)loop.RemoveFd(STDIN_FILENO);
          stdin_registered = false;
        }
        if (host != nullptr) {
          host->RequestShutdown();
        }
        loop.Complete(done_op);
      });
  if (writer->Failed()) {
    detail::WriteStderrLine("Error: failed to initialize stdout: " +
                            writer->InitError());
    loop.Complete(done_op);
    return 1;
  }

  host = std::make_unique<RpcSessionHost>(
      channel, [&writer](std::string_view line) { writer->WriteLine(line); });
  host->SetOnIdle(maybe_complete);
  host->Start();

  auto begin_eof_shutdown = [&]() {
    if (shutdown_requested) {
      return;
    }
    shutdown_requested = true;
    host->RequestShutdown();
    maybe_complete();
  };

  struct stat st{};
  if (::fstat(STDIN_FILENO, &st) != 0) {
    detail::WriteStderrLine(std::string{"Error: fstat(stdin) failed: "} +
                            std::strerror(errno));
    loop.Complete(done_op);
    return 1;
  }

  if (!S_ISREG(st.st_mode)) {
    if (const pike::Status nb = EnableNonBlockingStdin(STDIN_FILENO);
        !nb.has_value()) {
      detail::WriteStderrLine("Error: " + nb.error().message);
      loop.Complete(done_op);
      return 1;
    }
    const pike::Status reg =
        loop.RegisterFd(STDIN_FILENO, EPOLLIN | EPOLLHUP | EPOLLERR,
                        [&](std::uint32_t /*events*/) {
                          const StdinReadResult res = DrainNonBlockingStdin(
                              STDIN_FILENO, line_buffer, *host, io_failed);
                          if (res == StdinReadResult::kEof) {
                            (void)loop.RemoveFd(STDIN_FILENO);
                            stdin_registered = false;
                            begin_eof_shutdown();
                          } else if (res == StdinReadResult::kError) {
                            detail::WriteStderrLine(
                                std::string{"Error: failed to read stdin: "} +
                                std::strerror(errno));
                            io_failed = true;
                            (void)loop.RemoveFd(STDIN_FILENO);
                            stdin_registered = false;
                            host->RequestShutdown();
                            loop.Complete(done_op);
                          }
                        });
    if (reg.has_value()) {
      stdin_registered = true;
    } else if (reg.error().sys_or_http_code != EPERM) {
      detail::WriteStderrLine("Error: failed to watch stdin: " +
                              reg.error().message);
      loop.Complete(done_op);
      return 1;
    }
  }

  if (!stdin_registered) {
    if (!ReadStdinToEof(STDIN_FILENO, line_buffer)) {
      detail::WriteStderrLine(std::string{"Error: failed to read stdin: "} +
                              std::strerror(errno));
      io_failed = true;
    }
    (void)loop.ScheduleTimer(pike::EventLoop::Now(), [&]() {
      if (!io_failed) {
        DrainCompleteLines(line_buffer, *host);
        FlushTrailingBuffer(line_buffer, *host);
        begin_eof_shutdown();
      } else {
        loop.Complete(done_op);
      }
    });
  }

  const pike::Status pumped =
      loop.RunUntil(done_op, pike::EventLoop::Now() + std::chrono::hours{24});
  if (stdin_registered) {
    (void)loop.RemoveFd(STDIN_FILENO);
  }
  if (!pumped.has_value()) {
    detail::WriteStderrLine(pike::FormatError(pumped.error()));
    return 1;
  }
  return io_failed ? 1 : 0;
}

}  // namespace

int RunRpcMode(const RpcOptions& options) {
  auto runtime = detail::OpenHeadlessRuntime(options.runtime);
  if (!runtime.has_value()) {
    detail::WriteStderrLine(pike::FormatError(runtime.error()));
    return 2;
  }

  auto channel = pike::frontend::SessionChannel::CreateInProcess(**runtime);
  return RunRpcOverChannel(*channel);
}

}  // namespace pike::cli
