#include "pike/cli/RpcMode.hpp"

#include "HeadlessRuntime.hpp"
#include "JsonEventStream.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StringUtils.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
  std::string message{};
  std::vector<ImageWire> images{};
  std::optional<std::string> streamingBehavior{};
  std::optional<std::string> parentSession{};
  std::optional<std::string> provider{};
  std::string modelId{};
  std::string level{};
  std::string mode{};
  std::optional<std::string> customInstructions{};
  std::optional<bool> enabled{};
  std::string command{};
  bool excludeFromContext{false};
  std::optional<std::string> job_id{};
  std::optional<std::string> outputPath{};
  std::string sessionPath{};
  std::string entryId{};
  std::optional<std::string> since{};
  std::optional<std::string> name{};
};

}  // namespace pike::cli::rpc_wire

namespace pike::cli {
namespace {

namespace rw = rpc_wire;

namespace rpc_json {

void WriteOptNonEmpty(pike::json::Writer& w, std::string_view key,
                      const std::string& s) {
  if (!s.empty()) {
    w.Field(key, std::string_view{s});
  }
}

void WriteOptNonEmpty(pike::json::Writer& w, std::string_view key,
                      const std::optional<std::string>& opt) {
  if (opt.has_value() && !opt->empty()) {
    w.Field(key, *opt);
  }
}

void WriteNullableString(pike::json::Writer& w, std::string_view key,
                         std::string_view sv) {
  if (sv.empty()) {
    w.NullField(key);
  } else {
    w.Field(key, sv);
  }
}

bool ReadStrField(pike::json::View obj, std::string_view key,
                  std::string& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return false;
  }
  out.assign(*s);
  return true;
}

bool ReadOptStrField(pike::json::View obj, std::string_view key,
                     std::optional<std::string>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return true;
  }
  const auto s = v.AsString();
  if (!s.has_value()) {
    return false;
  }
  out.emplace(*s);
  return true;
}

bool ReadBoolField(pike::json::View obj, std::string_view key, bool& out) {
  const pike::json::View v = obj.Find(key);
  if (!v) {
    return true;
  }
  const auto b = v.AsBool();
  if (!b.has_value()) {
    return false;
  }
  out = *b;
  return true;
}

bool ReadOptBoolField(pike::json::View obj, std::string_view key,
                      std::optional<bool>& out) {
  const pike::json::View v = obj.Find(key);
  if (!v || v.IsNull()) {
    return true;
  }
  const auto b = v.AsBool();
  if (!b.has_value()) {
    return false;
  }
  out = b;
  return true;
}

bool ReadImagesField(pike::json::View obj, std::vector<rw::ImageWire>& out) {
  const pike::json::View v = obj.Find("images");
  if (!v) {
    return true;
  }
  if (!v.IsArray()) {
    return false;
  }
  out.reserve(v.Size());
  for (auto it = v.ArrayIter(); it.Next();) {
    const pike::json::View elem = it.Value();
    if (!elem.IsObject()) {
      return false;
    }
    rw::ImageWire img{};
    if (!ReadStrField(elem, "type", img.type) ||
        !ReadStrField(elem, "data", img.data) ||
        !ReadStrField(elem, "mimeType", img.mimeType)) {
      return false;
    }
    out.push_back(std::move(img));
  }
  return true;
}

bool ParseRequestWire(std::string_view trimmed, rw::RequestWire& req) {
  auto doc = pike::json::ParseDoc(trimmed);
  if (!doc.has_value()) {
    return false;
  }
  const pike::json::View root = doc->Root();
  if (!root.IsObject()) {
    return false;
  }
  return ReadOptStrField(root, "id", req.id) &&
         ReadStrField(root, "type", req.type) &&
         ReadStrField(root, "message", req.message) &&
         ReadImagesField(root, req.images) &&
         ReadOptStrField(root, "streamingBehavior", req.streamingBehavior) &&
         ReadOptStrField(root, "parentSession", req.parentSession) &&
         ReadOptStrField(root, "provider", req.provider) &&
         ReadStrField(root, "modelId", req.modelId) &&
         ReadStrField(root, "level", req.level) &&
         ReadStrField(root, "mode", req.mode) &&
         ReadOptStrField(root, "customInstructions", req.customInstructions) &&
         ReadOptBoolField(root, "enabled", req.enabled) &&
         ReadStrField(root, "command", req.command) &&
         ReadBoolField(root, "excludeFromContext", req.excludeFromContext) &&
         ReadOptStrField(root, "job_id", req.job_id) &&
         ReadOptStrField(root, "outputPath", req.outputPath) &&
         ReadStrField(root, "sessionPath", req.sessionPath) &&
         ReadStrField(root, "entryId", req.entryId) &&
         ReadOptStrField(root, "since", req.since) &&
         ReadOptStrField(root, "name", req.name);
}

}  // namespace rpc_json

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
    const std::vector<rw::ImageWire>& wire_images) {
  std::vector<pike::ai::ImageBlock> out;
  out.reserve(wire_images.size());
  for (const rw::ImageWire& img : wire_images) {
    out.push_back({.data = img.data, .mime_type = img.mimeType});
  }
  return out;
}

std::optional<pike::ai::ThinkingLevel> ParseCanonicalThinkingLevel(
    std::string_view raw) noexcept {
  constexpr std::array<std::pair<std::string_view, pike::ai::ThinkingLevel>, 7>
      kLevels = {{
          {"off", pike::ai::ThinkingLevel::kOff},
          {"minimal", pike::ai::ThinkingLevel::kMinimal},
          {"low", pike::ai::ThinkingLevel::kLow},
          {"medium", pike::ai::ThinkingLevel::kMedium},
          {"high", pike::ai::ThinkingLevel::kHigh},
          {"xhigh", pike::ai::ThinkingLevel::kXHigh},
          {"max", pike::ai::ThinkingLevel::kMax},
      }};
  for (const auto& [name, lvl] : kLevels) {
    if (name == raw) {
      return lvl;
    }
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

std::optional<pike::ai::ModelInfo> ResolveActiveModel(
    const pike::session::ReadModelBase& snap,
    pike::ai::ModelRuntime::ConstCatalogView catalog) {
  if (snap.model.empty()) {
    return std::nullopt;
  }
  if (auto info = catalog.ResolveModel(snap.model); info.has_value()) {
    return info;
  }
  if (!snap.provider.empty() && snap.model.find('/') == std::string::npos) {
    return catalog.ResolveModel(snap.provider + "/" + snap.model);
  }
  return std::nullopt;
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

  using CommandHandler = void (Impl::*)(const rw::RequestWire&);

  pike::frontend::SessionChannel& channel;
  OutputLineFn write_line;
  pike::LifetimeOwner<Impl> lifetime{this};
  pike::session::ReadModelSubscription subscription{};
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
    if (write_line) {
      write_line(line);
    }
  }

  void EmitOk(const std::optional<std::string>& id, std::string_view command) {
    pike::json::Writer w;
    w.BeginObject();
    w.OptField("id", id);
    w.Field("type", "response");
    w.Field("command", command);
    w.Field("success", true);
    w.EndObject();
    EmitLine(w.Finish());
  }

  void EmitOkRaw(const std::optional<std::string>& id, std::string_view command,
                 std::string_view raw_data_json) {
    pike::json::Writer w;
    w.BeginObject();
    w.OptField("id", id);
    w.Field("type", "response");
    w.Field("command", command);
    w.Field("success", true);
    w.RawField("data", raw_data_json);
    w.EndObject();
    EmitLine(w.Finish());
  }

  template <typename Fn>
  void EmitOkData(const std::optional<std::string>& id,
                  std::string_view command, Fn&& write_data) {
    pike::json::Writer w;
    w.BeginObject();
    w.OptField("id", id);
    w.Field("type", "response");
    w.Field("command", command);
    w.Field("success", true);
    w.BeginObject("data");
    std::forward<Fn>(write_data)(w);
    w.EndObject();
    w.EndObject();
    EmitLine(w.Finish());
  }

  void EmitError(const std::optional<std::string>& id, std::string_view command,
                 std::string_view message) {
    pike::json::Writer w;
    w.BeginObject();
    w.OptField("id", id);
    w.Field("type", "response");
    w.Field("command", command);
    w.Field("success", false);
    w.Field("error", message);
    w.EndObject();
    EmitLine(w.Finish());
  }

  template <typename CmdT, typename OnOk>
  void SubmitAndReply(const rw::RequestWire& req, CmdT&& cmd, OnOk&& on_ok) {
    const auto weak = lifetime.Weak();
    const auto res =
        channel.Submit(pike::session::SessionCommand{std::forward<CmdT>(cmd)});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    std::forward<OnOk>(on_ok)();
  }

  template <typename CmdT>
  void SubmitOk(const rw::RequestWire& req, CmdT&& cmd) {
    SubmitAndReply(req, std::forward<CmdT>(cmd),
                   [&]() { EmitOk(req.id, req.type); });
  }

  template <typename CmdT>
  void SubmitNotCancelled(const rw::RequestWire& req, CmdT&& cmd) {
    SubmitAndReply(req, std::forward<CmdT>(cmd), [&]() {
      EmitOkData(req.id, req.type,
                 [](pike::json::Writer& w) { w.Field("cancelled", false); });
    });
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
    EmitOkData(ack.id, ack.command, [&](pike::json::Writer& w) {
      w.Field("disposition", ack.disposition);
    });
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
                    channel.Models().Catalog());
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
                EmitOkData(req.id, req.command, [&](pike::json::Writer& w) {
                  w.Field("output", payload.record.output);
                  if (!payload.record.cancelled &&
                      payload.record.exit_code >= 0) {
                    w.Field("exitCode", payload.record.exit_code);
                  }
                  w.Field("cancelled", payload.record.cancelled);
                  w.Field("truncated", payload.record.truncated);
                  rpc_json::WriteOptNonEmpty(w, "fullOutputPath",
                                             payload.record.full_output_path);
                });
              }
            }
          } else if constexpr (std::is_same_v<T, pike::session::RunFinished>) {
            (void)FlushPendingAborts();
          } else if constexpr (std::is_same_v<T,
                                              pike::session::SessionClosed>) {
            for (std::optional<PendingRequest>* slot :
                 {&pending_compaction, &pending_bash}) {
              if (slot->has_value()) {
                const PendingRequest req = std::move(**slot);
                slot->reset();
                EmitError(req.id, req.command, "session closed");
                if (!weak.Alive()) {
                  return;
                }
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

  void SubmitPromptWithAck(const rw::RequestWire& req,
                           pike::session::SubmitPrompt cmd,
                           std::string disposition) {
    const auto weak = lifetime.Weak();
    pending_prompt_ack = {.id = req.id,
                          .command = req.type,
                          .disposition = std::move(disposition)};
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
        EmitOkData(ack.id, ack.command, [&](pike::json::Writer& w) {
          w.Field("disposition", ack.disposition);
        });
      }
    }
  }

  void CmdPrompt(const rw::RequestWire& req) {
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
        .reject_if_busy = !req.streamingBehavior.has_value(),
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
    }
    SubmitPromptWithAck(req, std::move(cmd),
                        was_running ? "queued" : "started");
  }

  void CmdSteerOrFollowUp(const rw::RequestWire& req) {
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

  void CmdAbort(const rw::RequestWire& req) {
    const auto weak = lifetime.Weak();
    const bool running =
        channel.Snapshot().status == pike::session::SessionStatus::kRunning;
    if (running) {
      pending_aborts.push_back({.id = req.id, .command = req.type});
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
    } else if (channel.Snapshot().status !=
                   pike::session::SessionStatus::kRunning &&
               !pending_aborts.empty()) {
      (void)FlushPendingAborts();
    }
  }

  void CmdClearQueue(const rw::RequestWire& req) {
    std::vector<std::string> steering;
    std::vector<std::string> follow_up;
    for (const pike::session::QueuedPrompt& qp :
         channel.Snapshot().queued_prompts) {
      if (qp.synthetic) {
        continue;
      }
      (qp.delivery == pike::session::PromptDelivery::kFollowUp ? follow_up
                                                               : steering)
          .push_back(qp.text);
    }
    SubmitAndReply(req, pike::session::ClearQueuedPrompts{}, [&]() {
      EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
        w.StrArrayField("steering", steering);
        w.StrArrayField("followUp", follow_up);
      });
    });
  }

  void CmdNewSession(const rw::RequestWire& req) {
    SubmitNotCancelled(
        req, pike::session::NewSession{.parent_session =
                                           req.parentSession.value_or("")});
  }

  void CmdGetState(const rw::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    const auto catalog = channel.Models().Catalog();
    const auto info = ResolveActiveModel(snap, catalog);
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      if (info.has_value()) {
        w.RawField("model", detail::EncodeWireModelJson(*info, catalog));
      }
      w.Field("thinkingLevel", snap.thinking_level);
      w.Field("isStreaming",
              snap.status == pike::session::SessionStatus::kRunning);
      w.Field("isCompacting",
              snap.recovery.phase == pike::session::RecoveryPhase::kCompacting);
      w.Field("steeringMode", detail::FormatWireQueueMode(snap.steering_mode));
      w.Field("followUpMode", detail::FormatWireQueueMode(snap.follow_up_mode));
      if (snap.persisted) {
        rpc_json::WriteOptNonEmpty(w, "sessionFile", snap.session_locator);
      }
      w.Field("sessionId", snap.session_id);
      rpc_json::WriteOptNonEmpty(w, "sessionName", snap.session_name);
      w.Field("autoCompactionEnabled", snap.auto_compaction_enabled);
      w.Field("messageCount", CountActiveMessages(snap));
      w.Field("pendingMessageCount", snap.queued_prompts.size());
      w.Field("turn_settled", snap.turn_settled());
      w.Field("quiescent", snap.quiescent());
      w.BeginArray("active_background_jobs");
      for (const pike::session::ActiveBackgroundJob& job :
           snap.active_background_jobs) {
        w.BeginObject();
        w.Field("job_id", job.job_id);
        w.Field("tool_call_id", job.tool_call_id);
        w.Field("display_command", job.display_command);
        w.Field("started_ms", job.started_ms);
        rpc_json::WriteOptNonEmpty(w, "spill_path", job.spill_path);
        w.Field("running", job.running);
        w.Field("auto_backgrounded", job.auto_backgrounded);
        w.EndObject();
      }
      w.EndArray();
    });
  }

  void CmdSetModel(const rw::RequestWire& req) {
    if (req.modelId.empty() || !req.provider.has_value() ||
        req.provider->empty()) {
      EmitError(req.id, req.type, "set_model requires provider and modelId");
      return;
    }
    const auto catalog = channel.Models().Catalog();
    std::optional<pike::ai::ModelInfo> found;
    for (const pike::ai::ModelInfo& m : catalog.AvailableModels()) {
      if (m.kind == pike::ai::ModelKind::kChat && m.provider == *req.provider &&
          m.id == req.modelId) {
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
    const auto res = channel.SwitchModel(*req.provider + "/" + req.modelId);
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value()) {
      EmitError(req.id, req.type, res.error().message);
      return;
    }
    EmitOkRaw(req.id, req.type, detail::EncodeWireModelJson(*found, catalog));
  }

  void CmdCycleModel(const rw::RequestWire& req) {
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
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      w.RawField("model", detail::EncodeWireModelJson(
                              (*cycled)->model, channel.Models().Catalog()));
      w.Field("thinkingLevel",
              pike::ai::ThinkingLevelName((*cycled)->thinking_level));
      w.Field("isScoped", (*cycled)->is_scoped);
    });
  }

  void CmdGetAvailableModels(const rw::RequestWire& req) {
    const auto catalog = channel.Models().Catalog();
    const auto avail = catalog.AvailableModels();
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      w.BeginArray("models");
      bool emitted_any = false;
      for (const pike::ai::ModelInfo& m : avail) {
        if (m.kind == pike::ai::ModelKind::kChat) {
          w.Elem(pike::json::RawJson{detail::EncodeWireModelJson(m, catalog)});
          emitted_any = true;
        }
      }
      if (!emitted_any && channel.Models().Inference().IsMock()) {
        pike::ai::ModelInfo fallback{};
        fallback.id = "mock";
        fallback.name = "mock";
        fallback.provider = "mock";
        w.Elem(pike::json::RawJson{
            detail::EncodeWireModelJson(fallback, catalog)});
      }
      w.EndArray();
    });
  }

  void CmdSetThinkingLevel(const rw::RequestWire& req) {
    const auto parsed = ParseCanonicalThinkingLevel(req.level);
    if (!parsed.has_value()) {
      EmitError(req.id, req.type,
                "invalid thinking level: expected off, minimal, low, medium, "
                "high, xhigh, or max");
      return;
    }
    SubmitOk(req, pike::session::SetThinkingLevel{.level = *parsed});
  }

  void CmdCycleThinkingLevel(const rw::RequestWire& req) {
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
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      w.Field("level", pike::ai::ThinkingLevelName(**cycled));
    });
  }

  void CmdGetAvailableThinkingLevels(const rw::RequestWire& req) {
    const auto catalog = channel.Models().Catalog();
    const auto active = ResolveActiveModel(channel.Snapshot(), catalog);
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      w.BeginArray("levels");
      for (const pike::ai::ThinkingLevel lvl :
           pike::ai::AvailableThinkingLevels(active)) {
        w.Elem(pike::ai::ThinkingLevelName(lvl));
      }
      w.EndArray();
    });
  }

  void CmdSetQueueMode(const rw::RequestWire& req) {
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
    SubmitOk(req, cmd);
  }

  void CmdCompact(const rw::RequestWire& req) {
    if (pending_compaction.has_value()) {
      EmitError(req.id, req.type, "compaction already in progress");
      return;
    }
    const auto weak = lifetime.Weak();
    pending_compaction = {.id = req.id, .command = req.type};
    const auto res = channel.Submit(
        pike::session::SessionCommand{pike::session::CompactSession{
            .instructions = req.customInstructions.value_or("")}});
    if (!weak.Alive()) {
      return;
    }
    if (!res.has_value() && pending_compaction.has_value()) {
      pending_compaction.reset();
      EmitError(req.id, req.type, res.error().message);
    }
  }

  void CmdSetAutoCompaction(const rw::RequestWire& req) {
    if (!req.enabled.has_value()) {
      EmitError(req.id, req.type,
                "set_auto_compaction requires boolean enabled");
      return;
    }
    SubmitOk(req, pike::session::SetAutoCompaction{.enabled = *req.enabled});
  }

  void CmdSetAutoRetry(const rw::RequestWire& req) {
    if (!req.enabled.has_value()) {
      EmitError(req.id, req.type, "set_auto_retry requires boolean enabled");
      return;
    }
    SubmitOk(req, pike::session::SetAutoRetry{.enabled = *req.enabled});
  }

  void CmdAbortRetry(const rw::RequestWire& req) {
    SubmitOk(req, pike::session::AbortRetry{});
  }

  void CmdBash(const rw::RequestWire& req) {
    if (req.command.empty()) {
      EmitError(req.id, req.type, "bash requires a non-empty command");
      return;
    }
    if (pending_bash.has_value()) {
      EmitError(req.id, req.type, "bash command already in progress");
      return;
    }
    const auto weak = lifetime.Weak();
    pending_bash = {.id = req.id, .command = req.type};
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

  void CmdAbortBash(const rw::RequestWire& req) {
    SubmitOk(req, pike::session::AbortUserBash{});
  }

  void CmdStopBackgroundJob(const rw::RequestWire& req) {
    SubmitOk(req, pike::session::StopBackgroundJob{
                      .job_id = req.job_id.value_or(""),
                  });
  }

  void CmdGetSessionStats(const rw::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    const auto stats = pike::session::ComputeSessionStats(
        snap, ResolveActiveModel(snap, channel.Models().Catalog()));
    EmitOkRaw(req.id, req.type,
              detail::EncodeWireSessionStatsJson(stats, snap));
  }

  void CmdExportHtml(const rw::RequestWire& req) {
    EmitError(req.id, req.type, "export_html is not supported");
  }

  void CmdSwitchSession(const rw::RequestWire& req) {
    if (req.sessionPath.empty()) {
      EmitError(req.id, req.type, "switch_session requires sessionPath");
      return;
    }
    SubmitNotCancelled(req, pike::session::ResumeSession{.session_path_or_id =
                                                             req.sessionPath});
  }

  void CmdFork(const rw::RequestWire& req) {
    if (req.entryId.empty()) {
      EmitError(req.id, req.type, "fork requires entryId");
      return;
    }
    SubmitAndReply(
        req,
        pike::session::ForkSession{.entry_id = req.entryId, .at_entry = false},
        [&]() {
          EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
            w.Field("text", channel.Snapshot().forked_editor_text);
            w.Field("cancelled", false);
          });
        });
  }

  void CmdClone(const rw::RequestWire& req) {
    SubmitNotCancelled(req, pike::session::CloneSession{});
  }

  void CmdGetForkMessages(const rw::RequestWire& req) {
    const auto forkable =
        pike::session::ListForkableUserMessages(channel.Snapshot());
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      w.BeginArray("messages");
      for (const pike::session::ForkableUserMessage& item : forkable) {
        w.BeginObject();
        w.Field("entryId", item.entry_id);
        w.Field("text", item.text);
        w.EndObject();
      }
      w.EndArray();
    });
  }

  void CmdGetEntries(const rw::RequestWire& req) {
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
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      w.BeginArray("entries");
      for (std::size_t i = start_idx; i < snap.records.size(); ++i) {
        const pike::session::ReadRecord& rec = snap.records[i];
        w.Elem(pike::json::RawJson{pike::session::EncodeSessionEntryJson(
            rec.id, rec.parent_id, rec.timestamp, rec.record)});
      }
      w.EndArray();
      rpc_json::WriteNullableString(w, "leafId", snap.active_cursor);
    });
  }

  void CmdGetTree(const rw::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      w.RawField("tree", detail::EncodeWireSessionTreeJson(snap));
      rpc_json::WriteNullableString(w, "leafId", snap.active_cursor);
    });
  }

  void CmdGetLastAssistantText(const rw::RequestWire& req) {
    const auto text =
        pike::session::ExtractLastAssistantText(channel.Snapshot());
    EmitOkData(req.id, req.type,
               [&](pike::json::Writer& w) { w.NullableField("text", text); });
  }

  void CmdSetSessionName(const rw::RequestWire& req) {
    const std::string trimmed{pike::TrimAscii(req.name.value_or(""))};
    if (trimmed.empty()) {
      EmitError(req.id, req.type, "Session name cannot be empty");
      return;
    }
    SubmitOk(req, pike::session::SetSessionName{.name = trimmed});
  }

  void CmdGetMessages(const rw::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      w.BeginArray("messages");
      for (const pike::session::ReadRecord* rec :
           pike::session::ActiveLineageRecords(snap)) {
        if (!IsConversationMessage(rec->record)) {
          continue;
        }
        if (auto enc = pike::session::EncodeSessionMessageJson(rec->record, 0);
            enc.has_value()) {
          w.Elem(pike::json::RawJson{std::move(*enc)});
        }
      }
      w.EndArray();
    });
  }

  void CmdGetCommands(const rw::RequestWire& req) {
    const pike::session::ReadModelBase& snap = channel.Snapshot();
    const auto cmds = pike::session::ListResourceCommands(snap);
    EmitOkData(req.id, req.type, [&](pike::json::Writer& w) {
      w.BeginArray("commands");
      for (const pike::session::ResourceCommand& cmd : cmds) {
        w.BeginObject();
        w.Field("name", cmd.name);
        rpc_json::WriteOptNonEmpty(w, "description", cmd.description);
        w.Field("source",
                cmd.source == pike::session::ResourceCommandSource::kSkill
                    ? "skill"
                    : "prompt");
        w.BeginObject("sourceInfo");
        w.Field("path", cmd.file_path);
        w.Field("source", "local");
        w.Field("scope",
                (!snap.cwd.empty() && cmd.file_path.starts_with(snap.cwd))
                    ? "project"
                    : "user");
        w.Field("origin", "top-level");
        w.EndObject();
        w.EndObject();
      }
      w.EndArray();
    });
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
    const std::string_view trimmed = pike::TrimAscii(raw_line);
    if (trimmed.empty()) {
      return;
    }
    rw::RequestWire req{};
    if (!rpc_json::ParseRequestWire(trimmed, req)) {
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

enum class StdinReadResult : std::uint8_t { kWouldBlock = 0, kEof, kError };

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
    return (errno == EAGAIN || errno == EWOULDBLOCK)
               ? StdinReadResult::kWouldBlock
               : StdinReadResult::kError;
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
    if (errno != EINTR) {
      return false;
    }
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
  auto channel = detail::OpenHeadlessRuntime(options.runtime);
  if (!channel.has_value()) {
    detail::WriteStderrLine(pike::FormatError(channel.error()));
    return 2;
  }

  return RunRpcOverChannel(**channel);
}

}  // namespace pike::cli
