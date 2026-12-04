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
#include "pike/support/JsonCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StringUtils.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>

namespace pike::json {

template <>
struct JsonStruct<pike::session::ForkableUserMessage> {
  static constexpr auto Fields() noexcept {
    using T = pike::session::ForkableUserMessage;
    return std::make_tuple(Field("entryId", &T::entry_id),
                           Field("text", &T::text));
  }
};

}  // namespace pike::json

namespace pike::cli::rpc_wire {

struct ImageWire {
  std::string type{"image"}, data{}, mimeType{};
  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::make_tuple(Field("type", &ImageWire::type),
                           Field("data", &ImageWire::data),
                           Field("mimeType", &ImageWire::mimeType));
  }
};

// Single-source Wire Struct for incoming RPC JSONL commands (ADR-0013).
struct RequestWire {
  std::optional<std::string> id{}, streamingBehavior{}, parentSession{},
      provider{}, customInstructions{}, job_id{}, outputPath{}, since{}, name{};
  std::string type{}, message{}, modelId{}, level{}, mode{}, command{},
      sessionPath{}, entryId{};
  std::vector<ImageWire> images{};
  std::optional<bool> enabled{};
  bool excludeFromContext{false};

  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::make_tuple(
        Field("id", &RequestWire::id), Field("type", &RequestWire::type),
        Field("message", &RequestWire::message),
        Field("images", &RequestWire::images),
        Field("streamingBehavior", &RequestWire::streamingBehavior),
        Field("parentSession", &RequestWire::parentSession),
        Field("provider", &RequestWire::provider),
        Field("modelId", &RequestWire::modelId),
        Field("level", &RequestWire::level), Field("mode", &RequestWire::mode),
        Field("customInstructions", &RequestWire::customInstructions),
        Field("enabled", &RequestWire::enabled),
        Field("command", &RequestWire::command),
        Field("excludeFromContext", &RequestWire::excludeFromContext),
        Field("job_id", &RequestWire::job_id),
        Field("outputPath", &RequestWire::outputPath),
        Field("sessionPath", &RequestWire::sessionPath),
        Field("entryId", &RequestWire::entryId),
        Field("since", &RequestWire::since), Field("name", &RequestWire::name));
  }
};

}  // namespace pike::cli::rpc_wire

namespace pike::cli {
namespace {

namespace rw = rpc_wire;
constexpr pike::json::DecodePolicy kRpcDecodePolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
    .invalid_fields = pike::json::InvalidFieldPolicy::kFail,
};

std::optional<pike::config::QueueDeliveryMode> ParseCanonicalQueueMode(
    std::string_view raw) noexcept {
  if (raw == "all") return pike::config::QueueDeliveryMode::kAll;
  if (raw == "one-at-a-time")
    return pike::config::QueueDeliveryMode::kOneAtATime;
  return std::nullopt;
}

std::optional<pike::ai::ThinkingLevel> ParseCanonicalThinkingLevel(
    std::string_view raw) noexcept {
  const auto p = pike::ai::ParseThinkingLevel(raw);
  return (p && pike::ai::ThinkingLevelName(*p) == raw) ? p : std::nullopt;
}

std::vector<pike::ai::ImageBlock> ConvertImages(
    const std::vector<rw::ImageWire>& wire_images) {
  std::vector<pike::ai::ImageBlock> out;
  out.reserve(wire_images.size());
  for (const auto& img : wire_images) {
    out.push_back({.data = img.data, .mime_type = img.mimeType});
  }
  return out;
}

std::size_t CountActiveMessages(const pike::session::ReadModelBase& snap) {
  std::size_t count = 0;
  for (const auto* rec : pike::session::ActiveLineageRecords(snap)) {
    const auto& r = rec->record;
    if (std::holds_alternative<pike::session::SessionGenesisRecord>(r) ||
        std::holds_alternative<pike::session::RuntimeContextDeltaRecord>(r) ||
        std::holds_alternative<pike::session::UserPromptRecord>(r) ||
        std::holds_alternative<pike::session::AssistantTurnRecord>(r) ||
        std::holds_alternative<pike::session::ToolExecutionRecord>(r) ||
        std::holds_alternative<pike::session::UserBashRecord>(r)) {
      ++count;
    }
  }
  return count;
}

std::optional<pike::ai::ModelInfo> ResolveActiveModel(
    const pike::session::ReadModelBase& snap,
    pike::ai::ModelRuntime::ConstCatalogView catalog) {
  if (snap.model.empty()) return std::nullopt;
  if (auto info = catalog.ResolveModel(snap.model)) return info;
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
    std::string command{}, disposition{};
  };

  pike::frontend::SessionChannel& channel;
  OutputLineFn write_line;
  pike::LifetimeOwner<Impl> lifetime{this};
  pike::session::ReadModelSubscription subscription{};
  detail::JsonEventEmitter emitter{};
  std::optional<PendingPromptAck> pending_prompt_ack{};
  std::optional<PendingRequest> pending_compaction{}, pending_bash{};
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
    if (write_line) write_line(line);
  }

  template <typename Fn>
  void EmitResponse(const std::optional<std::string>& id,
                    std::string_view command, bool success, const Fn& extra) {
    pike::json::Writer w;
    w.BeginObject();
    w.OptField("id", id);
    w.Field("type", "response");
    w.Field("command", command);
    w.Field("success", success);
    extra(w);
    w.EndObject();
    EmitLine(w.Finish());
  }

  void EmitOk(const std::optional<std::string>& id, std::string_view cmd) {
    EmitResponse(id, cmd, true, [](pike::json::Writer&) {});
  }
  template <typename Fn>
  void EmitOkValue(const std::optional<std::string>& id, std::string_view cmd,
                   const Fn& fn) {
    EmitResponse(id, cmd, true, [&](pike::json::Writer& w) {
      w.Key("data");
      fn(w);
    });
  }
  template <typename Fn>
  void EmitOkData(const std::optional<std::string>& id, std::string_view cmd,
                  const Fn& fn) {
    EmitResponse(id, cmd, true, [&](pike::json::Writer& w) {
      w.BeginObject("data");
      fn(w);
      w.EndObject();
    });
  }
  void EmitError(const std::optional<std::string>& id, std::string_view cmd,
                 std::string_view msg) {
    EmitResponse(id, cmd, false,
                 [&](pike::json::Writer& w) { w.Field("error", msg); });
  }

  template <typename CmdT, typename OnOk>
  void SubmitAndReply(const rw::RequestWire& req, CmdT&& cmd,
                      const OnOk& on_ok) {
    const auto weak = lifetime.Weak();
    const auto res =
        channel.Submit(pike::session::SessionCommand{std::forward<CmdT>(cmd)});
    if (!weak.Alive()) return;
    if (!res) return EmitError(req.id, req.type, res.error().message);
    on_ok();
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

  template <typename ResT, typename WriteFn>
  void ReplyOpt(const rw::RequestWire& req,
                const pike::Result<std::optional<ResT>>& res,
                const WriteFn& write_data) {
    if (!res) return EmitError(req.id, req.type, res.error().message);
    if (!*res) {
      return EmitOkValue(req.id, req.type,
                         [](pike::json::Writer& w) { w.NullElem(); });
    }
    EmitOkData(req.id, req.type,
               [&](pike::json::Writer& w) { write_data(w, **res); });
  }

  [[nodiscard]] bool IsIdle() const noexcept {
    return channel.Snapshot().status !=
               pike::session::SessionStatus::kRunning &&
           !pending_compaction && !pending_bash && pending_aborts.empty();
  }

  void NotifyIfIdle() {
    const auto weak = lifetime.Weak();
    if (IsIdle() && on_idle) {
      auto cb = on_idle;
      cb();
      (void)weak.Alive();
    }
  }

  void FlushPendingAborts() {
    const auto weak = lifetime.Weak();
    auto aborts = std::move(pending_aborts);
    pending_aborts.clear();
    for (const auto& req : aborts) {
      EmitOk(req.id, req.command);
      if (!weak.Alive()) return;
    }
  }

  void OnEvent(const pike::session::ReadModelEvent& event) {
    const auto weak = lifetime.Weak();
    if (pending_prompt_ack) {
      const auto ack = std::move(*pending_prompt_ack);
      pending_prompt_ack.reset();
      EmitOkData(ack.id, ack.command, [&](pike::json::Writer& w) {
        w.Field("disposition", ack.disposition);
      });
      if (!weak.Alive()) return;
    }
    std::vector<std::string> lines;
    emitter.OnEvent(event, channel.Snapshot(), lines,
                    channel.Models().Catalog());
    for (const std::string& line : lines) {
      EmitLine(line);
      if (!weak.Alive()) return;
    }
    const auto* patch = std::get_if<pike::session::ReadModelPatch>(&event);
    if (!patch) return;
    std::visit(
        pike::Overloaded{
            [&](const pike::session::CompactionFinished& p) {
              if (!pending_compaction) return;
              const auto req = std::move(*pending_compaction);
              pending_compaction.reset();
              if (p.success) {
                EmitOkValue(req.id, req.command, [&](pike::json::Writer& w) {
                  detail::WriteWireCompactionResultJson(w, p);
                });
              } else {
                EmitError(req.id, req.command,
                          p.error_message.empty()
                              ? std::string_view{"compaction failed"}
                              : std::string_view{p.error_message});
              }
            },
            [&](const pike::session::UserBashFinished& p) {
              if (!pending_bash) return;
              const auto req = std::move(*pending_bash);
              pending_bash.reset();
              if (!p.persist_error.empty()) {
                return EmitError(req.id, req.command, p.persist_error);
              }
              EmitOkData(req.id, req.command, [&](pike::json::Writer& w) {
                w.Field("output", p.record.output);
                if (!p.record.cancelled && p.record.exit_code >= 0) {
                  w.Field("exitCode", p.record.exit_code);
                }
                w.Field("cancelled", p.record.cancelled);
                w.Field("truncated", p.record.truncated);
                detail::WriteOptNonEmpty(w, "fullOutputPath",
                                         p.record.full_output_path);
              });
            },
            [&](const pike::session::RunFinished&) { FlushPendingAborts(); },
            [&](const pike::session::SessionClosed&) {
              for (auto* slot : {&pending_compaction, &pending_bash}) {
                if (!slot->has_value()) continue;
                const auto req = std::move(**slot);
                slot->reset();
                EmitError(req.id, req.command, "session closed");
                if (!weak.Alive()) return;
              }
              FlushPendingAborts();
            },
            [](const auto&) {},
        },
        patch->payload);
    if (weak.Alive()) NotifyIfIdle();
  }

  void SubmitPromptWithAck(const rw::RequestWire& req,
                           pike::session::SubmitPrompt cmd,
                           std::string disposition) {
    const auto weak = lifetime.Weak();
    pending_prompt_ack = {req.id, req.type, std::move(disposition)};
    const auto res =
        channel.Submit(pike::session::SessionCommand{std::move(cmd)});
    if (!weak.Alive() || !pending_prompt_ack) return;
    const auto ack = std::move(*pending_prompt_ack);
    pending_prompt_ack.reset();
    if (!res) return EmitError(ack.id, ack.command, res.error().message);
    EmitOkData(ack.id, ack.command, [&](pike::json::Writer& w) {
      w.Field("disposition", ack.disposition);
    });
  }

  template <typename CmdT>
  void SubmitSlot(const rw::RequestWire& req,
                  std::optional<PendingRequest>& slot,
                  std::string_view busy_msg, CmdT&& cmd) {
    if (slot) return EmitError(req.id, req.type, busy_msg);
    const auto weak = lifetime.Weak();
    slot = {req.id, req.type};
    const auto res =
        channel.Submit(pike::session::SessionCommand{std::forward<CmdT>(cmd)});
    if (!weak.Alive()) return;
    if (!res && slot) {
      slot.reset();
      EmitError(req.id, req.type, res.error().message);
    }
  }

  void CmdPrompt(const rw::RequestWire& r) {
    if (r.message.empty() && r.images.empty()) {
      return EmitError(r.id, r.type, "prompt requires a non-empty message");
    }
    const bool busy =
        channel.Snapshot().status == pike::session::SessionStatus::kRunning;
    pike::session::SubmitPrompt cmd{
        .prompt = r.message,
        .images = ConvertImages(r.images),
        .delivery = pike::session::PromptDelivery::kSteer,
        .reject_if_busy = !r.streamingBehavior.has_value(),
    };
    if (r.streamingBehavior) {
      if (*r.streamingBehavior == "steer") {
        cmd.delivery = pike::session::PromptDelivery::kSteer;
      } else if (*r.streamingBehavior == "followUp") {
        cmd.delivery = pike::session::PromptDelivery::kFollowUp;
      } else {
        return EmitError(
            r.id, r.type,
            "invalid streamingBehavior: expected 'steer' or 'followUp'");
      }
    }
    SubmitPromptWithAck(r, std::move(cmd), busy ? "queued" : "started");
  }

  void CmdAbort(const rw::RequestWire& r) {
    const auto weak = lifetime.Weak();
    const bool running =
        channel.Snapshot().status == pike::session::SessionStatus::kRunning;
    if (running) pending_aborts.push_back({r.id, r.type});
    const auto res = channel.Submit(
        pike::session::SessionCommand{pike::session::InterruptRun{}});
    if (!weak.Alive()) return;
    if (!res) {
      if (running && !pending_aborts.empty()) pending_aborts.pop_back();
      return EmitError(r.id, r.type, res.error().message);
    }
    if (!running)
      EmitOk(r.id, r.type);
    else if (channel.Snapshot().status !=
                 pike::session::SessionStatus::kRunning &&
             !pending_aborts.empty()) {
      FlushPendingAborts();
    }
  }

  void CmdClearQueue(const rw::RequestWire& r) {
    std::vector<std::string> steering, follow_up;
    for (const auto& qp : channel.Snapshot().queued_prompts) {
      if (!qp.synthetic) {
        (qp.delivery == pike::session::PromptDelivery::kFollowUp ? follow_up
                                                                 : steering)
            .push_back(qp.text);
      }
    }
    SubmitAndReply(r, pike::session::ClearQueuedPrompts{}, [&]() {
      EmitOkData(r.id, r.type, [&](pike::json::Writer& w) {
        w.StrArrayField("steering", steering);
        w.StrArrayField("followUp", follow_up);
      });
    });
  }

  void CmdGetState(const rw::RequestWire& r) {
    const auto& snap = channel.Snapshot();
    const auto catalog = channel.Models().Catalog();
    const auto info = ResolveActiveModel(snap, catalog);
    EmitOkData(r.id, r.type, [&](pike::json::Writer& w) {
      if (info) {
        w.Key("model");
        detail::WriteWireModelJson(w, *info, catalog);
      }
      w.Field("thinkingLevel", snap.thinking_level);
      w.Field("isStreaming",
              snap.status == pike::session::SessionStatus::kRunning);
      w.Field("isCompacting",
              snap.recovery.phase == pike::session::RecoveryPhase::kCompacting);
      w.Field("steeringMode", detail::FormatWireQueueMode(snap.steering_mode));
      w.Field("followUpMode", detail::FormatWireQueueMode(snap.follow_up_mode));
      if (snap.persisted) {
        detail::WriteOptNonEmpty(w, "sessionFile", snap.session_locator);
      }
      w.Field("sessionId", snap.session_id);
      detail::WriteOptNonEmpty(w, "sessionName", snap.session_name);
      w.Field("autoCompactionEnabled", snap.auto_compaction_enabled);
      w.Field("messageCount", CountActiveMessages(snap));
      w.Field("pendingMessageCount", snap.queued_prompts.size());
      w.Field("turn_settled", snap.turn_settled());
      w.Field("quiescent", snap.quiescent());
      w.BeginArray("active_background_jobs");
      for (const auto& j : snap.active_background_jobs) {
        detail::WriteActiveBackgroundJobJson(w, j);
      }
      w.EndArray();
    });
  }

  void CmdSetModel(const rw::RequestWire& r) {
    if (r.modelId.empty() || !r.provider || r.provider->empty()) {
      return EmitError(r.id, r.type, "set_model requires provider and modelId");
    }
    const auto catalog = channel.Models().Catalog();
    std::optional<pike::ai::ModelInfo> found;
    for (const auto& m : catalog.AvailableModels()) {
      if (m.kind == pike::ai::ModelKind::kChat && m.provider == *r.provider &&
          m.id == r.modelId) {
        found = m;
        break;
      }
    }
    if (!found) {
      return EmitError(r.id, r.type,
                       "Model not found: " + *r.provider + "/" + r.modelId);
    }
    const auto weak = lifetime.Weak();
    const auto res = channel.SwitchModel(*r.provider + "/" + r.modelId);
    if (!weak.Alive()) return;
    if (!res) return EmitError(r.id, r.type, res.error().message);
    EmitOkValue(r.id, r.type, [&](pike::json::Writer& w) {
      detail::WriteWireModelJson(w, *found, catalog);
    });
  }

  void CmdGetAvailableModels(const rw::RequestWire& r) {
    const auto catalog = channel.Models().Catalog();
    EmitOkData(r.id, r.type, [&](pike::json::Writer& w) {
      w.BeginArray("models");
      bool emitted = false;
      for (const auto& m : catalog.AvailableModels()) {
        if (m.kind == pike::ai::ModelKind::kChat) {
          detail::WriteWireModelJson(w, m, catalog);
          emitted = true;
        }
      }
      if (!emitted && channel.Models().Inference().IsMock()) {
        detail::WriteWireModelJson(
            w, {.id = "mock", .name = "mock", .provider = "mock"}, catalog);
      }
      w.EndArray();
    });
  }

  void CmdGetEntries(const rw::RequestWire& r) {
    const auto& snap = channel.Snapshot();
    std::size_t start = 0;
    if (r.since) {
      bool found = false;
      for (std::size_t i = 0; i < snap.records.size(); ++i) {
        if (snap.records[i].id == *r.since) {
          start = i + 1;
          found = true;
          break;
        }
      }
      if (!found)
        return EmitError(r.id, r.type, "Entry not found: " + *r.since);
    }
    EmitOkData(r.id, r.type, [&](pike::json::Writer& w) {
      w.BeginArray("entries");
      for (std::size_t i = start; i < snap.records.size(); ++i) {
        const auto& rec = snap.records[i];
        pike::session::WriteSessionEntryJson(w, rec.id, rec.parent_id,
                                             rec.timestamp, rec.record);
      }
      w.EndArray();
      detail::WriteNullableString(w, "leafId", snap.active_cursor);
    });
  }

  void CmdGetCommands(const rw::RequestWire& r) {
    const auto& snap = channel.Snapshot();
    EmitOkData(r.id, r.type, [&](pike::json::Writer& w) {
      w.BeginArray("commands");
      for (const auto& cmd : pike::session::ListResourceCommands(snap)) {
        w.BeginObject();
        w.Field("name", cmd.name);
        detail::WriteOptNonEmpty(w, "description", cmd.description);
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

  void DispatchCommand(const rw::RequestWire& req);

  void HandleLine(std::string_view raw_line) {
    const auto weak = lifetime.Weak();
    const std::string_view trimmed = pike::TrimAscii(raw_line);
    if (trimmed.empty()) return;
    rw::RequestWire req{};
    if (!pike::json::FromJsonString(trimmed, req, kRpcDecodePolicy)) {
      return EmitError(std::nullopt, "parse",
                       "Failed to parse command: invalid JSON");
    }
    if (req.type == "extension_ui_response") return;
    if (req.type.empty()) {
      return EmitError(req.id, "parse", "Missing required command 'type'");
    }
    DispatchCommand(req);
    if (weak.Alive()) NotifyIfIdle();
  }

  void RequestShutdown() {
    const auto weak = lifetime.Weak();
    if (channel.Snapshot().status == pike::session::SessionStatus::kRunning) {
      (void)channel.Submit(
          pike::session::SessionCommand{pike::session::InterruptRun{}});
      if (!weak.Alive()) return;
    }
    if (pending_bash) {
      (void)channel.Submit(
          pike::session::SessionCommand{pike::session::AbortUserBash{}});
    }
  }
};

void RpcSessionHost::Impl::DispatchCommand(const rw::RequestWire& req) {
  using S = Impl;
  using R = const rw::RequestWire&;
  using Fn = void (*)(S&, R);

  auto steer_or_fu = [](S& s, R r) {
    if (r.message.empty() && r.images.empty()) {
      return s.EmitError(r.id, r.type,
                         r.type + " requires a non-empty message");
    }
    s.SubmitPromptWithAck(
        r,
        {.prompt = r.message,
         .images = ConvertImages(r.images),
         .delivery = r.type == "follow_up"
                         ? pike::session::PromptDelivery::kFollowUp
                         : pike::session::PromptDelivery::kSteer,
         .reject_if_busy = false},
        "queued");
  };
  auto set_queue = [](S& s, R r) {
    const auto p = ParseCanonicalQueueMode(r.mode);
    if (!p) {
      return s.EmitError(
          r.id, r.type,
          "invalid queue mode: expected 'all' or 'one-at-a-time'");
    }
    pike::session::SetQueueMode cmd{};
    if (r.type == "set_steering_mode")
      cmd.steering_mode = p;
    else
      cmd.follow_up_mode = p;
    s.SubmitOk(r, cmd);
  };
  auto set_bool = [](S& s, R r) {
    if (!r.enabled) {
      return s.EmitError(r.id, r.type, r.type + " requires boolean enabled");
    }
    if (r.type == "set_auto_compaction") {
      s.SubmitOk(r, pike::session::SetAutoCompaction{.enabled = *r.enabled});
    } else {
      s.SubmitOk(r, pike::session::SetAutoRetry{.enabled = *r.enabled});
    }
  };

  static constexpr std::array<std::pair<std::string_view, Fn>, 34> kCmds = {{
      {"prompt", [](S& s, R r) { s.CmdPrompt(r); }},
      {"steer", steer_or_fu},
      {"follow_up", steer_or_fu},
      {"abort", [](S& s, R r) { s.CmdAbort(r); }},
      {"clear_queue", [](S& s, R r) { s.CmdClearQueue(r); }},
      {"new_session",
       [](S& s, R r) {
         s.SubmitNotCancelled(
             r, pike::session::NewSession{r.parentSession.value_or("")});
       }},
      {"get_state", [](S& s, R r) { s.CmdGetState(r); }},
      {"set_model", [](S& s, R r) { s.CmdSetModel(r); }},
      {"cycle_model",
       [](S& s, R r) {
         const auto w = s.lifetime.Weak();
         const auto c = s.channel.CycleModel(false);
         if (!w.Alive()) return;
         s.ReplyOpt(r, c, [&](pike::json::Writer& jw, const auto& v) {
           jw.Key("model");
           detail::WriteWireModelJson(jw, v.model,
                                      s.channel.Models().Catalog());
           jw.Field("thinkingLevel",
                    pike::ai::ThinkingLevelName(v.thinking_level));
           jw.Field("isScoped", v.is_scoped);
         });
       }},
      {"get_available_models", [](S& s, R r) { s.CmdGetAvailableModels(r); }},
      {"set_thinking_level",
       [](S& s, R r) {
         const auto p = ParseCanonicalThinkingLevel(r.level);
         if (!p) {
           return s.EmitError(r.id, r.type,
                              "invalid thinking level: expected off, minimal, "
                              "low, medium, high, xhigh, or max");
         }
         s.SubmitOk(r, pike::session::SetThinkingLevel{*p});
       }},
      {"cycle_thinking_level",
       [](S& s, R r) {
         const auto w = s.lifetime.Weak();
         const auto c = s.channel.CycleThinkingLevel();
         if (!w.Alive()) return;
         s.ReplyOpt(r, c, [](pike::json::Writer& jw, auto lvl) {
           jw.Field("level", pike::ai::ThinkingLevelName(lvl));
         });
       }},
      {"get_available_thinking_levels",
       [](S& s, R r) {
         const auto active = ResolveActiveModel(s.channel.Snapshot(),
                                                s.channel.Models().Catalog());
         s.EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
           jw.BeginArray("levels");
           for (auto lvl : pike::ai::AvailableThinkingLevels(active)) {
             jw.Elem(pike::ai::ThinkingLevelName(lvl));
           }
           jw.EndArray();
         });
       }},
      {"set_steering_mode", set_queue},
      {"set_follow_up_mode", set_queue},
      {"compact",
       [](S& s, R r) {
         s.SubmitSlot(
             r, s.pending_compaction, "compaction already in progress",
             pike::session::CompactSession{r.customInstructions.value_or("")});
       }},
      {"set_auto_compaction", set_bool},
      {"set_auto_retry", set_bool},
      {"abort_retry",
       [](S& s, R r) { s.SubmitOk(r, pike::session::AbortRetry{}); }},
      {"bash",
       [](S& s, R r) {
         if (r.command.empty()) {
           return s.EmitError(r.id, r.type,
                              "bash requires a non-empty command");
         }
         s.SubmitSlot(r, s.pending_bash, "bash command already in progress",
                      pike::session::RunUserBash{
                          .command = r.command,
                          .exclude_from_context = r.excludeFromContext,
                          .request_id = r.id});
       }},
      {"abort_bash",
       [](S& s, R r) { s.SubmitOk(r, pike::session::AbortUserBash{}); }},
      {"stop_background_job",
       [](S& s, R r) {
         s.SubmitOk(r, pike::session::StopBackgroundJob{r.job_id.value_or("")});
       }},
      {"get_session_stats",
       [](S& s, R r) {
         const auto& snap = s.channel.Snapshot();
         const auto stats = pike::session::ComputeSessionStats(
             snap, ResolveActiveModel(snap, s.channel.Models().Catalog()));
         s.EmitOkValue(r.id, r.type, [&](pike::json::Writer& jw) {
           detail::WriteWireSessionStatsJson(jw, stats, snap);
         });
       }},
      {"export_html",
       [](S& s, R r) {
         s.EmitError(r.id, r.type, "export_html is not supported");
       }},
      {"switch_session",
       [](S& s, R r) {
         if (r.sessionPath.empty()) {
           return s.EmitError(r.id, r.type,
                              "switch_session requires sessionPath");
         }
         s.SubmitNotCancelled(r, pike::session::ResumeSession{r.sessionPath});
       }},
      {"fork",
       [](S& s, R r) {
         if (r.entryId.empty()) {
           return s.EmitError(r.id, r.type, "fork requires entryId");
         }
         s.SubmitAndReply(
             r, pike::session::ForkSession{r.entryId, false}, [&]() {
               s.EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
                 jw.Field("text", s.channel.Snapshot().forked_editor_text);
                 jw.Field("cancelled", false);
               });
             });
       }},
      {"clone",
       [](S& s, R r) {
         s.SubmitNotCancelled(r, pike::session::CloneSession{});
       }},
      {"get_fork_messages",
       [](S& s, R r) {
         const auto msgs =
             pike::session::ListForkableUserMessages(s.channel.Snapshot());
         s.EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
           pike::json::ToJsonField(jw, "messages", msgs);
         });
       }},
      {"get_entries", [](S& s, R r) { s.CmdGetEntries(r); }},
      {"get_tree",
       [](S& s, R r) {
         const auto& snap = s.channel.Snapshot();
         s.EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
           jw.Key("tree");
           detail::WriteWireSessionTreeJson(jw, snap);
           detail::WriteNullableString(jw, "leafId", snap.active_cursor);
         });
       }},
      {"get_last_assistant_text",
       [](S& s, R r) {
         const auto text =
             pike::session::ExtractLastAssistantText(s.channel.Snapshot());
         s.EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
           jw.NullableField("text", text);
         });
       }},
      {"set_session_name",
       [](S& s, R r) {
         const std::string trimmed{pike::TrimAscii(r.name.value_or(""))};
         if (trimmed.empty()) {
           return s.EmitError(r.id, r.type, "Session name cannot be empty");
         }
         s.SubmitOk(r, pike::session::SetSessionName{trimmed});
       }},
      {"get_messages",
       [](S& s, R r) {
         s.EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
           jw.BeginArray("messages");
           for (const auto* rec :
                pike::session::ActiveLineageRecords(s.channel.Snapshot())) {
             (void)pike::session::WriteSessionMessageJson(jw, rec->record, 0);
           }
           jw.EndArray();
         });
       }},
      {"get_commands", [](S& s, R r) { s.CmdGetCommands(r); }},
  }};
  for (const auto& [name, handler] : kCmds) {
    if (name == req.type) return handler(*this, req);
  }
  EmitError(req.id, req.type, "Unknown command: " + req.type);
}

RpcSessionHost::RpcSessionHost(pike::frontend::SessionChannel& channel,
                               OutputLineFn write_line)
    : impl_(std::make_unique<Impl>(channel, std::move(write_line))) {}
RpcSessionHost::~RpcSessionHost() = default;
void RpcSessionHost::Start() {
  if (impl_->started) return;
  impl_->started = true;
  const auto weak = impl_->lifetime.Weak();
  impl_->subscription = impl_->channel.Subscribe(
      [weak](const pike::session::ReadModelEvent& event) {
        if (Impl* self = weak.Get()) self->OnEvent(event);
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

void FlushTrailingInbound(pike::PipeFramer& framer, RpcSessionHost& host) {
  std::string_view pending = framer.PendingInboundView();
  if (!pending.empty() && pending.back() == '\r') pending.remove_suffix(1);
  if (!pending.empty()) {
    const std::string line{pending};
    framer.ClearInbound();
    host.HandleLine(line);
  }
}

int RunRpcOverChannel(pike::frontend::SessionChannel& channel) {
  detail::IgnoreSigpipe();
  for (const std::string& diag : channel.StartupDiagnostics()) {
    detail::WriteStderrLine("Warning: " + diag);
  }

  pike::EventLoop& loop = channel.Loop();
  const pike::OpId done_op = loop.CreateOp();
  bool shutdown_requested = false, io_failed = false, stdin_registered = false;
  pike::PipeFramer stdin_framer{{
      .max_inbound_line_bytes = std::numeric_limits<std::size_t>::max(),
      .skip_empty_lines = true,
  }};
  std::unique_ptr<RpcSessionHost> host;
  std::unique_ptr<detail::ReactorLineWriter> writer;

  auto maybe_complete = [&]() {
    if (io_failed ||
        (shutdown_requested && host->IsIdle() && !writer->HasPending())) {
      loop.Complete(done_op);
    }
  };
  auto abort_io = [&](std::string_view msg) {
    detail::WriteStderrLine(msg);
    io_failed = shutdown_requested = true;
    if (stdin_registered) {
      (void)loop.RemoveFd(STDIN_FILENO);
      stdin_registered = false;
    }
    if (host) host->RequestShutdown();
    loop.Complete(done_op);
  };

  writer = std::make_unique<detail::ReactorLineWriter>(
      loop, STDOUT_FILENO, maybe_complete, [&](std::string_view err_msg) {
        abort_io("Error: failed to write stdout: " + std::string{err_msg});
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

  auto begin_eof = [&]() {
    if (shutdown_requested) return;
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

  auto on_stdin = [&](std::uint32_t) {
    std::array<char, 8192> chunk{};
    while (true) {
      const ssize_t n = ::read(STDIN_FILENO, chunk.data(), chunk.size());
      if (n > 0) {
        (void)stdin_framer.Feed(
            {chunk.data(), static_cast<std::size_t>(n)},
            [&](std::string_view line) -> Status {
              host->HandleLine(line);
              return io_failed ? Fail(ErrorCode::kIoError, "") : Ok();
            });
        if (io_failed) return;
      } else if (n == 0) {
        FlushTrailingInbound(stdin_framer, *host);
        (void)loop.RemoveFd(STDIN_FILENO);
        stdin_registered = false;
        begin_eof();
        return;
      } else if (errno == EINTR) {
        continue;
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return;
      } else {
        abort_io(std::string{"Error: failed to read stdin: "} +
                 std::strerror(errno));
        return;
      }
    }
  };

  if (!S_ISREG(st.st_mode)) {
    if (const Status nb = detail::EnableNonBlockingFd(STDIN_FILENO, "stdin");
        !nb) {
      detail::WriteStderrLine("Error: " + nb.error().message);
      loop.Complete(done_op);
      return 1;
    }
    if (const Status reg = loop.RegisterFd(
            STDIN_FILENO, EPOLLIN | EPOLLHUP | EPOLLERR, on_stdin);
        reg) {
      stdin_registered = true;
    } else if (reg.error().sys_or_http_code != EPERM) {
      detail::WriteStderrLine("Error: failed to watch stdin: " +
                              reg.error().message);
      loop.Complete(done_op);
      return 1;
    }
  }

  std::string buffered_stdin;
  if (!stdin_registered) {
    if (auto all = detail::ReadAllFromFd(STDIN_FILENO, "stdin")) {
      buffered_stdin = std::move(*all);
    } else {
      detail::WriteStderrLine("Error: " + all.error().message);
      io_failed = true;
    }
    (void)loop.ScheduleTimer(pike::EventLoop::Now(), [&]() {
      if (!io_failed) {
        (void)stdin_framer.Feed(buffered_stdin, [&](std::string_view line) {
          host->HandleLine(line);
        });
        FlushTrailingInbound(stdin_framer, *host);
        begin_eof();
      } else {
        loop.Complete(done_op);
      }
    });
  }

  const Status pumped =
      loop.RunUntil(done_op, pike::EventLoop::Now() + std::chrono::hours{24});
  if (stdin_registered) (void)loop.RemoveFd(STDIN_FILENO);
  if (!pumped) {
    detail::WriteStderrLine(pike::FormatError(pumped.error()));
    return 1;
  }
  return io_failed ? 1 : 0;
}

}  // namespace

int RunRpcMode(const RpcOptions& options) {
  auto channel = detail::OpenHeadlessRuntime(options.runtime);
  if (!channel) {
    detail::WriteStderrLine(pike::FormatError(channel.error()));
    return 2;
  }
  return RunRpcOverChannel(**channel);
}

}  // namespace pike::cli
