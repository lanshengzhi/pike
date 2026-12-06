#include "pike/cli/PrintMode.hpp"
#include "pike/cli/RpcMode.hpp"

#include "CliUtils.hpp"
#include "JsonEventStream.hpp"
#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelMessage.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/ModelRuntime.hpp"
#include "pike/ai/StreamEvent.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/config/Settings.hpp"
#include "pike/frontend/SessionChannel.hpp"
#include "pike/session/ConversationRecord.hpp"
#include "pike/session/PromptQueue.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionDirectory.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ImageUtils.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Overloaded.hpp"
#include "pike/support/PipeFramer.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"
#include "pike/support/UniqueFd.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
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
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen RPC camelCase wire contract.
  static constexpr auto Fields() noexcept {
    using T = pike::session::ForkableUserMessage;
    return std::make_tuple(Field("entryId", &T::entry_id),
                           Field("text", &T::text));
  }
};

}  // namespace pike::json

namespace pike::cli::rpc_wire {

struct ImageWire {
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen RPC camelCase wire contract.
  std::string type{"image"}, data{}, mimeType{};
  static constexpr auto JsonFields() noexcept {
    using pike::json::Field;
    return std::make_tuple(Field("type", &ImageWire::type),
                           Field("data", &ImageWire::data),
                           Field("mimeType", &ImageWire::mimeType));
  }
};

struct RequestWire {
  static constexpr bool kAllowNonSnakeCase =
      true;  // Frozen RPC camelCase wire contract.
  std::optional<std::string> id{}, streamingBehavior{}, parentSession{},
      provider{}, customInstructions{}, job_id{}, outputPath{}, since{}, name{};
  std::string type{}, message{}, modelId{}, level{}, mode{}, command{},
      sessionPath{}, entryId{};
  std::vector<ImageWire> images{};
  std::optional<bool> enabled{};
  bool excludeFromContext{false};
  bool include_compacted{false};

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
        Field("include_compacted", &RequestWire::include_compacted),
        Field("job_id", &RequestWire::job_id),
        Field("outputPath", &RequestWire::outputPath),
        Field("sessionPath", &RequestWire::sessionPath),
        Field("entryId", &RequestWire::entryId),
        Field("since", &RequestWire::since), Field("name", &RequestWire::name));
  }
};

}  // namespace pike::cli::rpc_wire

namespace pike::cli {
namespace headless_detail {

namespace rw = rpc_wire;
constexpr pike::json::DecodePolicy kRpcDecodePolicy{
    .unknown_keys = pike::json::UnknownKeyPolicy::kIgnore,
    .invalid_fields = pike::json::InvalidFieldPolicy::kFail,
};

void IgnoreSigpipe() noexcept { (void)::signal(SIGPIPE, SIG_IGN); }

pike::Status EnableNonBlockingFd(int fd, std::string_view label) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      pike::StrCat({"fcntl(", label, ", F_GETFL) failed: ",
                                    std::strerror(errno)}));
  }
  if ((flags & O_NONBLOCK) == 0 &&
      ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
    return pike::Fail(pike::ErrorCode::kIoError,
                      pike::StrCat({"fcntl(", label, ", F_SETFL) failed: ",
                                    std::strerror(errno)}));
  }
  return pike::Ok();
}

class ReactorLineWriter {
 public:
  ReactorLineWriter(pike::EventLoop& loop, int fd,
                    std::function<void()> on_drained,
                    std::function<void(std::string_view)> on_error)
      : loop_(loop),
        fd_(fd),
        framer_(
            {.max_outbound_bytes = std::numeric_limits<std::size_t>::max()}),
        on_drained_(std::move(on_drained)),
        on_error_(std::move(on_error)) {
    IgnoreSigpipe();
    struct stat st{};
    if (::fstat(fd_, &st) != 0) {
      init_error_ = std::string{"fstat failed: "} + std::strerror(errno);
    } else if (!S_ISREG(st.st_mode)) {
      if (const auto nb = EnableNonBlockingFd(fd_, "stdout"); !nb) {
        init_error_ = nb.error().message;
      }
    }
  }
  ~ReactorLineWriter() { UnregisterWriteWatch(); }
  ReactorLineWriter(const ReactorLineWriter&) = delete;
  ReactorLineWriter& operator=(const ReactorLineWriter&) = delete;
  ReactorLineWriter(ReactorLineWriter&&) = delete;
  ReactorLineWriter& operator=(ReactorLineWriter&&) = delete;

  [[nodiscard]] bool HasPending() const noexcept {
    return framer_.HasPendingWrite();
  }
  [[nodiscard]] bool Failed() const noexcept {
    return failed_ || !init_error_.empty();
  }
  [[nodiscard]] const std::string& InitError() const noexcept {
    return init_error_;
  }

  void WriteLine(std::string_view line) {
    if (failed_) return;
    if (!init_error_.empty()) return ReportError(init_error_);
    if (const auto enq = framer_.EnqueueLine(line); !enq) {
      return ReportError(enq.error().message);
    }
    Flush();
  }

 private:
  void Flush() {
    const auto res = framer_.FlushToFd(fd_);
    if (!res) return ReportError(res.error().message);
    if (!*res) {
      if (!watch_registered_ && !failed_) {
        const auto reg = loop_.RegisterFd(
            fd_, EPOLLOUT | EPOLLERR | EPOLLHUP, [this](std::uint32_t ev) {
              if ((ev & EPOLLERR) != 0U)
                return ReportError("stdout stream error");
              Flush();
            });
        if (!reg) {
          return ReportError("failed to register stdout EPOLLOUT watch: " +
                             reg.error().message);
        }
        watch_registered_ = true;
      }
      return;
    }
    UnregisterWriteWatch();
    if (on_drained_) {
      auto cb = on_drained_;
      cb();
    }
  }

  void UnregisterWriteWatch() {
    if (watch_registered_) {
      (void)loop_.RemoveFd(fd_);
      watch_registered_ = false;
    }
  }

  void ReportError(std::string_view msg) {
    failed_ = true;
    framer_.ClearOutbound();
    UnregisterWriteWatch();
    if (on_error_) {
      auto cb = on_error_;
      cb(msg);
    }
  }

  pike::EventLoop& loop_;
  int fd_{-1};
  pike::PipeFramer framer_{};
  bool watch_registered_{false}, failed_{false};
  std::string init_error_{};
  std::function<void()> on_drained_{};
  std::function<void(std::string_view)> on_error_{};
};

pike::Result<std::unique_ptr<pike::frontend::SessionChannel>>
OpenHeadlessRuntime(pike::frontend::SessionChannel::Options options) {
  ::setenv("AI_AGENT", "pike", 1);
  ::setenv("PIKE_CODING_AGENT", "true", 1);
  options.prepare_exec_catalog = true;
  return pike::frontend::SessionChannel::Open(
      std::move(options), [](std::string_view name, std::string_view url) {
        detail::EmitErr(
            pike::StrCat({"MCP server '", name,
                          "' requires OAuth authorization; open:\n", url}));
      });
}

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
  for (const auto* rec : pike::session::ActiveContextRecords(snap)) {
    if (!rec->record) continue;
    const auto& r = *rec->record;
    if (const auto* boundary =
            std::get_if<pike::session::CompactionBoundaryRecord>(&r)) {
      count += boundary->system_checkpoint.has_value() ? 2U : 1U;
      continue;
    }
    if (std::holds_alternative<pike::session::SessionGenesisRecord>(r) ||
        std::holds_alternative<pike::session::RuntimeContextDeltaRecord>(r) ||
        std::holds_alternative<pike::session::UserPromptRecord>(r) ||
        std::holds_alternative<pike::session::AssistantTurnRecord>(r) ||
        std::holds_alternative<pike::session::ToolExecutionRecord>(r) ||
        std::holds_alternative<pike::session::UserBashRecord>(r) ||
        std::holds_alternative<pike::session::CustomMessageRecord>(r) ||
        std::holds_alternative<pike::session::BranchSummaryRecord>(r)) {
      ++count;
    }
  }
  return count;
}

void WriteContextMessageJson(pike::json::Writer& writer,
                             const pike::session::ReadRecord& rec) {
  if (!rec.record) return;
  if (const auto* boundary =
          std::get_if<pike::session::CompactionBoundaryRecord>(
              rec.record.get());
      boundary && boundary->system_checkpoint.has_value()) {
    const pike::session::ConversationRecord checkpoint{
        *boundary->system_checkpoint};
    (void)pike::session::WriteSessionMessageJson(writer, checkpoint, 0);
  }
  (void)pike::session::WriteSessionMessageJson(writer, *rec.record, 0);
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

void AppendLineBreak(std::string& text) {
  if (!text.empty() && text.back() != '\n') text.push_back('\n');
}

struct PrintRunView {
  std::string final_text{}, error_code{}, outcome_detail{};
  pike::ai::FinishReason finish_reason{pike::ai::FinishReason::kStop};
  pike::session::RunOutcome outcome{pike::session::RunOutcome::kCompleted};
  bool finished{false};
};

int RunPrintPromptBatch(pike::frontend::SessionChannel& channel,
                        const PrintOptions& options, PrintRunView& current,
                        PrintRunView& final_view, pike::OpId& run_done_op,
                        const bool& write_failed) {
  for (std::size_t i = 0; i < options.prompts.size(); ++i) {
    current = {};
    run_done_op = channel.Loop().CreateOp();
    pike::session::SubmitPrompt cmd{.prompt = options.prompts[i]};
    if (i == 0 && !options.initial_images.empty()) {
      cmd.images = options.initial_images;
    }
    if (const auto admitted =
            channel.Submit(pike::session::SessionCommand{std::move(cmd)});
        !admitted) {
      channel.Loop().Complete(run_done_op);
      run_done_op = 0;
      detail::EmitErr(pike::FormatError(admitted.error()));
      return 1;
    }
    if (!current.finished) {
      if (const auto pumped = channel.Loop().RunUntil(
              run_done_op, pike::EventLoop::Now() + std::chrono::hours{24});
          !pumped) {
        detail::EmitErr(pike::FormatError(pumped.error()));
        return 1;
      }
    }
    run_done_op = 0;
    if (!current.finished) {
      detail::EmitErr(
          "Error[Internal]: prompt run finished without RunFinished");
      return 1;
    }
    if (current.outcome == pike::session::RunOutcome::kAborted) {
      detail::EmitErr(current.outcome_detail.empty()
                          ? std::string_view{"Request aborted"}
                          : std::string_view{current.outcome_detail});
      return 1;
    }
    if (current.outcome == pike::session::RunOutcome::kError) {
      if (const auto err = channel.LastRunError()) {
        detail::EmitErr(pike::FormatError(*err));
      } else {
        detail::EmitErr(pike::StrCat(
            {"Error[", current.error_code, "]: ", current.outcome_detail}));
      }
      return 1;
    }
    if (write_failed) return 1;
    final_view = current;
  }
  return 0;
}

}  // namespace headless_detail

// ---- Print / JSON Mode ----

Result<std::string> ReadPipedStdin() {
  return detail::ReadAllFromFd(STDIN_FILENO, "stdin");
}

Result<BuiltPrompts> BuildPrintInput(std::span<const std::string> positionals,
                                     std::string_view stdin_content) {
  std::vector<std::string> messages, file_paths;
  for (const auto& pos : positionals) {
    if (!pike::HasNonWhitespace(pos)) continue;
    if (pos.front() == '@') {
      if (pos.size() == 1) {
        return Fail(ErrorCode::kInvalidArgument,
                    "empty @file argument; expected @path");
      }
      file_paths.push_back(pos.substr(1));
    } else {
      messages.push_back(pos);
    }
  }

  BuiltPrompts built;
  std::string first_prompt;
  if (const auto s = pike::TrimAscii(stdin_content); !s.empty()) {
    first_prompt.append(s);
    headless_detail::AppendLineBreak(first_prompt);
  }

  for (const auto& path : file_paths) {
    auto content = pike::ReadFileToString(pike::config::ExpandTilde(path));
    if (!content) {
      return Fail(ErrorCode::kIoError, "cannot read @file '" + path +
                                           "': " + content.error().message);
    }
    if (content->empty()) continue;
    const auto bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(content->data()),
        content->size());
    if (const auto mime = pike::DetectSupportedImageMimeType(bytes)) {
      built.initial_images.push_back(
          {.data = pike::Base64Encode(bytes), .mime_type = *mime});
      const auto dims = pike::ParseImageDimensions(bytes, *mime);
      first_prompt +=
          pike::StrCat({"<file name=\"", path, "\">",
                        dims ? pike::StrCat({"[Image dimensions: ",
                                             std::to_string(dims->width), "x",
                                             std::to_string(dims->height), "]"})
                             : std::string{},
                        "</file>\n"});
      continue;
    }
    first_prompt += pike::StrCat(
        {"<file name=\"", path, "\">\n", pike::StripUtf8BomView(*content)});
    headless_detail::AppendLineBreak(first_prompt);
    first_prompt += "</file>\n";
  }

  if (!messages.empty()) {
    headless_detail::AppendLineBreak(first_prompt);
    first_prompt += messages.front();
    built.prompts.push_back(std::move(first_prompt));
    for (std::size_t i = 1; i < messages.size(); ++i) {
      built.prompts.push_back(std::move(messages[i]));
    }
  } else if (pike::HasNonWhitespace(first_prompt) ||
             !built.initial_images.empty()) {
    built.prompts.push_back(std::move(first_prompt));
  }
  return built;
}

int RunPrintMode(const PrintOptions& options) {
  if (options.prompts.empty()) {
    detail::EmitErr("Error: no prompt provided");
    return 2;
  }
  auto ch_res = headless_detail::OpenHeadlessRuntime(options.runtime);
  if (!ch_res) {
    detail::EmitErr(pike::FormatError(ch_res.error()));
    return 2;
  }
  auto& channel = **ch_res;
  headless_detail::IgnoreSigpipe();
  for (const auto& d : channel.StartupDiagnostics())
    detail::EmitErr("Warning: " + d);
  for (const auto& d : channel.Snapshot().resources.diagnostics) {
    if (d.scope == "compaction" && !d.message.empty()) {
      detail::EmitErr("Warning: " + d.message);
    }
  }

  const bool json_mode = options.output_mode == PrintOutputMode::kJson;
  detail::JsonEventEmitter emitter;
  bool write_failed = false;
  pike::OpId drain_op{0};
  std::unique_ptr<headless_detail::ReactorLineWriter> writer;
  if (json_mode) {
    writer = std::make_unique<headless_detail::ReactorLineWriter>(
        channel.Loop(), STDOUT_FILENO,
        [&]() {
          if (drain_op != 0) channel.Loop().Complete(drain_op);
        },
        [&](std::string_view msg) {
          write_failed = true;
          detail::EmitErr("Error: failed to write stdout: " + std::string{msg});
          if (drain_op != 0) channel.Loop().Complete(drain_op);
        });
    if (writer->Failed()) {
      detail::EmitErr("Error: failed to initialize stdout: " +
                      writer->InitError());
      return 1;
    }
    const auto& snap = channel.Snapshot();
    if (snap.persisted) {
      writer->WriteLine(pike::session::EncodeSessionHeaderJson(
          snap.session_id, snap.session_timestamp, snap.cwd,
          snap.parent_session));
      if (write_failed) return 1;
    }
  }

  headless_detail::PrintRunView current, final_view;
  pike::OpId run_done_op{0};
  [[maybe_unused]] auto sub =
      channel.Subscribe([&](const pike::session::ReadModelEvent& event) {
        if (json_mode && !write_failed) {
          std::vector<std::string> lines;
          emitter.OnEvent(event, channel.Snapshot(), lines,
                          channel.Models().Catalog());
          for (const auto& line : lines) {
            writer->WriteLine(line);
            if (write_failed) break;
          }
        }
        if (const auto* patch =
                std::get_if<pike::session::ReadModelPatch>(&event)) {
          std::visit(
              pike::Overloaded{
                  [&](const pike::session::PromptAdmitted&) { current = {}; },
                  [&](const pike::session::RecordAppended& p) {
                    if (const auto* a =
                            std::get_if<pike::session::AssistantTurnRecord>(
                                &p.record)) {
                      current.final_text = a->text;
                    }
                  },
                  [&](const pike::session::RunFinished& p) {
                    current.finish_reason = p.finish_reason;
                    current.outcome = p.outcome;
                    current.error_code = p.error_code;
                    current.outcome_detail = p.error_message;
                    current.finished = true;
                    if (run_done_op != 0) channel.Loop().Complete(run_done_op);
                  },
                  [](const auto&) {},
              },
              patch->payload);
        }
      });

  if (const int rc = headless_detail::RunPrintPromptBatch(
          channel, options, current, final_view, run_done_op, write_failed);
      rc != 0) {
    return rc;
  }

  if (json_mode) {
    if (writer->HasPending() && !write_failed) {
      drain_op = channel.Loop().CreateOp();
      const auto drained = channel.Loop().RunUntil(
          drain_op, pike::EventLoop::Now() + std::chrono::seconds{30});
      drain_op = 0;
      if (!drained) {
        detail::EmitErr(pike::FormatError(drained.error()));
        return 1;
      }
    }
    return (write_failed ||
            final_view.finish_reason == pike::ai::FinishReason::kLength)
               ? 1
               : 0;
  }
  if (!final_view.final_text.empty()) {
    detail::EmitOut(final_view.final_text);
    std::fflush(stdout);
  }
  if (final_view.finish_reason == pike::ai::FinishReason::kLength) {
    detail::EmitErr(
        "Warning: response truncated: the model reached its output token "
        "limit (finish reason: length)");
    return 1;
  }
  return 0;
}

// ---- RPC Mode ----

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
  std::size_t flushing_responses{0};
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
    if (auto fn = write_line) fn(line);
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
  bool EnsureHydrated(const rpc_wire::RequestWire& r) {
    const auto weak = lifetime.Weak();
    const auto st = channel.EnsureFullHistoryLoaded();
    if (!weak.Alive()) return false;
    if (!st) {
      EmitError(r.id, r.type, st.error().message);
      return false;
    }
    return true;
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
  void SubmitAndReply(const rpc_wire::RequestWire& req, CmdT&& cmd,
                      const OnOk& on_ok) {
    const auto weak = lifetime.Weak();
    const auto res =
        channel.Submit(pike::session::SessionCommand{std::forward<CmdT>(cmd)});
    if (!weak.Alive()) return;
    if (!res) return EmitError(req.id, req.type, res.error().message);
    on_ok();
  }
  template <typename CmdT>
  void SubmitOk(const rpc_wire::RequestWire& req, CmdT&& cmd) {
    SubmitAndReply(req, std::forward<CmdT>(cmd),
                   [&]() { EmitOk(req.id, req.type); });
  }
  template <typename CmdT>
  void SubmitNotCancelled(const rpc_wire::RequestWire& req, CmdT&& cmd) {
    SubmitAndReply(req, std::forward<CmdT>(cmd), [&]() {
      EmitOkData(req.id, req.type,
                 [](pike::json::Writer& w) { w.Field("cancelled", false); });
    });
  }

  template <typename ResT, typename WriteFn>
  void ReplyOpt(const rpc_wire::RequestWire& req,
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
           !pending_compaction && !pending_bash && pending_aborts.empty() &&
           flushing_responses == 0;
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
    if (aborts.empty()) return;
    flushing_responses += aborts.size();
    for (const auto& req : aborts) {
      --flushing_responses;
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
    for (const auto& line : lines) {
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

  void SubmitPromptWithAck(const rpc_wire::RequestWire& req,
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
  void SubmitSlot(const rpc_wire::RequestWire& req,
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

  void HandlePromptCmd(const rpc_wire::RequestWire& r);
  void HandleAbortCmd(const rpc_wire::RequestWire& r);
  void HandleClearQueueCmd(const rpc_wire::RequestWire& r);
  void HandleGetStateCmd(const rpc_wire::RequestWire& r);
  void HandleSetModelCmd(const rpc_wire::RequestWire& r);
  void HandleGetAvailableModelsCmd(const rpc_wire::RequestWire& r);
  void HandleGetEntriesCmd(const rpc_wire::RequestWire& r);
  void HandleGetCommandsCmd(const rpc_wire::RequestWire& r);
  void DispatchCommand(const rpc_wire::RequestWire& req);

  void HandleLine(std::string_view raw_line) {
    const auto weak = lifetime.Weak();
    const std::string_view trimmed = pike::TrimAscii(raw_line);
    if (trimmed.empty()) return;
    rpc_wire::RequestWire req{};
    if (!pike::json::FromJsonString(trimmed, req,
                                    headless_detail::kRpcDecodePolicy)) {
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

void RpcSessionHost::Impl::HandlePromptCmd(const rpc_wire::RequestWire& r) {
  if (r.message.empty() && r.images.empty()) {
    return EmitError(r.id, r.type, "prompt requires a non-empty message");
  }
  const bool busy =
      channel.Snapshot().status == pike::session::SessionStatus::kRunning;
  pike::session::SubmitPrompt cmd{
      .prompt = r.message,
      .images = headless_detail::ConvertImages(r.images),
      .delivery = pike::session::PromptDelivery::kSteer,
      .reject_if_busy = !r.streamingBehavior.has_value()};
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

void RpcSessionHost::Impl::HandleAbortCmd(const rpc_wire::RequestWire& r) {
  const auto w = lifetime.Weak();
  const bool running =
      channel.Snapshot().status == pike::session::SessionStatus::kRunning;
  if (running) pending_aborts.push_back({r.id, r.type});
  const auto res = channel.Submit(
      pike::session::SessionCommand{pike::session::InterruptRun{}});
  if (!w.Alive()) return;
  if (!res) {
    if (running && !pending_aborts.empty()) pending_aborts.pop_back();
    return EmitError(r.id, r.type, res.error().message);
  }
  if (!running) {
    EmitOk(r.id, r.type);
  } else if (channel.Snapshot().status !=
                 pike::session::SessionStatus::kRunning &&
             !pending_aborts.empty()) {
    FlushPendingAborts();
  }
}

void RpcSessionHost::Impl::HandleClearQueueCmd(const rpc_wire::RequestWire& r) {
  std::vector<std::string> steering, follow_up;
  for (const auto& qp : channel.Snapshot().queued_prompts) {
    if (!qp.synthetic) {
      (qp.delivery == pike::session::PromptDelivery::kFollowUp ? follow_up
                                                               : steering)
          .push_back(qp.text);
    }
  }
  SubmitAndReply(r, pike::session::ClearQueuedPrompts{}, [&]() {
    EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
      jw.StrArrayField("steering", steering);
      jw.StrArrayField("followUp", follow_up);
    });
  });
}

void RpcSessionHost::Impl::HandleGetStateCmd(const rpc_wire::RequestWire& r) {
  const auto& snap = channel.Snapshot();
  const auto catalog = channel.Models().Catalog();
  const auto info = headless_detail::ResolveActiveModel(snap, catalog);
  EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
    if (info) {
      jw.Key("model");
      detail::WriteWireModelJson(jw, *info, catalog);
    }
    jw.Field("thinkingLevel", snap.thinking_level);
    jw.Field("isStreaming",
             snap.status == pike::session::SessionStatus::kRunning);
    jw.Field("isCompacting",
             snap.recovery.phase == pike::session::RecoveryPhase::kCompacting);
    jw.Field("steeringMode", detail::FormatWireQueueMode(snap.steering_mode));
    jw.Field("followUpMode", detail::FormatWireQueueMode(snap.follow_up_mode));
    if (snap.persisted) {
      detail::WriteOptNonEmpty(jw, "sessionFile", snap.session_locator);
    }
    jw.Field("sessionId", snap.session_id);
    detail::WriteOptNonEmpty(jw, "sessionName", snap.session_name);
    jw.Field("autoCompactionEnabled", snap.auto_compaction_enabled);
    jw.Field("messageCount", headless_detail::CountActiveMessages(snap));
    jw.Field("unsupported_record_count", snap.unsupported_record_count);
    jw.Field("pendingMessageCount", snap.queued_prompts.size());
    jw.Field("turn_settled", snap.turn_settled());
    jw.Field("quiescent", snap.quiescent());
    jw.BeginArray("active_background_jobs");
    for (const auto& j : snap.active_background_jobs) {
      detail::WriteActiveBackgroundJobJson(jw, j);
    }
    jw.EndArray();
  });
}

void RpcSessionHost::Impl::HandleSetModelCmd(const rpc_wire::RequestWire& r) {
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
  const auto w = lifetime.Weak();
  const auto res = channel.SwitchModel(*r.provider + "/" + r.modelId);
  if (!w.Alive()) return;
  if (!res) return EmitError(r.id, r.type, res.error().message);
  EmitOkValue(r.id, r.type, [&](pike::json::Writer& jw) {
    detail::WriteWireModelJson(jw, *found, catalog);
  });
}

void RpcSessionHost::Impl::HandleGetAvailableModelsCmd(
    const rpc_wire::RequestWire& r) {
  const auto catalog = channel.Models().Catalog();
  EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
    jw.BeginArray("models");
    bool emitted = false;
    for (const auto& m : catalog.AvailableModels()) {
      if (m.kind == pike::ai::ModelKind::kChat) {
        detail::WriteWireModelJson(jw, m, catalog);
        emitted = true;
      }
    }
    if (!emitted && channel.Models().Inference().IsMock()) {
      detail::WriteWireModelJson(
          jw, {.id = "mock", .name = "mock", .provider = "mock"}, catalog);
    }
    jw.EndArray();
  });
}

void RpcSessionHost::Impl::HandleGetEntriesCmd(const rpc_wire::RequestWire& r) {
  if (!EnsureHydrated(r)) return;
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
    if (!found) {
      return EmitError(r.id, r.type, "Entry not found: " + *r.since);
    }
  }
  EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
    jw.BeginArray("entries");
    for (std::size_t i = start; i < snap.records.size(); ++i) {
      const auto& rec = snap.records[i];
      if (!rec.record) continue;
      pike::session::WriteSessionEntryJson(jw, rec.id, rec.parent_id,
                                           rec.timestamp, *rec.record);
    }
    jw.EndArray();
    detail::WriteNullableString(jw, "leafId", snap.active_cursor);
  });
}

void RpcSessionHost::Impl::HandleGetCommandsCmd(
    const rpc_wire::RequestWire& r) {
  const auto& snap = channel.Snapshot();
  EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
    jw.BeginArray("commands");
    for (const auto& cmd : pike::session::ListResourceCommands(snap)) {
      jw.BeginObject();
      jw.Field("name", cmd.name);
      detail::WriteOptNonEmpty(jw, "description", cmd.description);
      jw.Field("source",
               cmd.source == pike::session::ResourceCommandSource::kSkill
                   ? "skill"
                   : "prompt");
      jw.BeginObject("sourceInfo");
      jw.Field("path", cmd.file_path);
      jw.Field("source", "local");
      jw.Field("scope",
               (!snap.cwd.empty() && cmd.file_path.starts_with(snap.cwd))
                   ? "project"
                   : "user");
      jw.Field("origin", "top-level");
      jw.EndObject();
      jw.EndObject();
    }
    jw.EndArray();
  });
}

void RpcSessionHost::Impl::DispatchCommand(const rpc_wire::RequestWire& req) {
  using S = Impl;
  using R = const rpc_wire::RequestWire&;
  using Fn = void (*)(S&, R);
  namespace hd = headless_detail;

  auto steer_or_fu = [](S& s, R r) {
    if (r.message.empty() && r.images.empty()) {
      return s.EmitError(r.id, r.type,
                         r.type + " requires a non-empty message");
    }
    s.SubmitPromptWithAck(
        r,
        {.prompt = r.message,
         .images = hd::ConvertImages(r.images),
         .delivery = r.type == "follow_up"
                         ? pike::session::PromptDelivery::kFollowUp
                         : pike::session::PromptDelivery::kSteer,
         .reject_if_busy = false},
        "queued");
  };
  auto set_queue = [](S& s, R r) {
    const auto p = hd::ParseCanonicalQueueMode(r.mode);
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
      {"prompt", [](S& s, R r) { s.HandlePromptCmd(r); }},
      {"steer", steer_or_fu},
      {"follow_up", steer_or_fu},
      {"abort", [](S& s, R r) { s.HandleAbortCmd(r); }},
      {"clear_queue", [](S& s, R r) { s.HandleClearQueueCmd(r); }},
      {"new_session",
       [](S& s, R r) {
         s.SubmitNotCancelled(
             r, pike::session::NewSession{r.parentSession.value_or("")});
       }},
      {"get_state", [](S& s, R r) { s.HandleGetStateCmd(r); }},
      {"set_model", [](S& s, R r) { s.HandleSetModelCmd(r); }},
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
      {"get_available_models",
       [](S& s, R r) { s.HandleGetAvailableModelsCmd(r); }},
      {"set_thinking_level",
       [](S& s, R r) {
         const auto p = hd::ParseCanonicalThinkingLevel(r.level);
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
         const auto active = hd::ResolveActiveModel(
             s.channel.Snapshot(), s.channel.Models().Catalog());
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
         if (!s.EnsureHydrated(r)) return;
         const auto& snap = s.channel.Snapshot();
         const auto stats = pike::session::ComputeSessionStats(
             snap, hd::ResolveActiveModel(snap, s.channel.Models().Catalog()));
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
         if (!s.EnsureHydrated(r)) return;
         const auto msgs =
             pike::session::ListForkableUserMessages(s.channel.Snapshot());
         s.EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
           pike::json::ToJsonField(jw, "messages", msgs);
         });
       }},
      {"get_entries", [](S& s, R r) { s.HandleGetEntriesCmd(r); }},
      {"get_tree",
       [](S& s, R r) {
         if (!s.EnsureHydrated(r)) return;
         const auto& snap = s.channel.Snapshot();
         s.EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
           jw.Key("tree");
           detail::WriteWireSessionTreeJson(jw, snap);
           detail::WriteNullableString(jw, "leafId", snap.active_cursor);
         });
       }},
      {"get_last_assistant_text",
       [](S& s, R r) {
         auto text =
             pike::session::ExtractLastAssistantText(s.channel.Snapshot());
         if (!text && s.channel.Snapshot().has_deferred_prefix) {
           if (!s.EnsureHydrated(r)) return;
           text = pike::session::ExtractLastAssistantText(s.channel.Snapshot());
         }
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
         if (r.include_compacted && !s.EnsureHydrated(r)) return;
         s.EmitOkData(r.id, r.type, [&](pike::json::Writer& jw) {
           jw.BeginArray("messages");
           const auto& snap = s.channel.Snapshot();
           const auto records = r.include_compacted
                                    ? pike::session::ActiveLineageRecords(snap)
                                    : pike::session::ActiveContextRecords(snap);
           for (const auto* rec : records) {
             headless_detail::WriteContextMessageJson(jw, *rec);
           }
           jw.EndArray();
         });
       }},
      {"get_commands", [](S& s, R r) { s.HandleGetCommandsCmd(r); }},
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

int RunRpcMode(const RpcOptions& options) {
  auto ch_res = headless_detail::OpenHeadlessRuntime(options.runtime);
  if (!ch_res) {
    detail::EmitErr(pike::FormatError(ch_res.error()));
    return 2;
  }
  auto& channel = **ch_res;
  headless_detail::IgnoreSigpipe();
  for (const auto& d : channel.StartupDiagnostics()) {
    detail::EmitErr("Warning: " + d);
  }

  pike::EventLoop& loop = channel.Loop();
  const pike::OpId done_op = loop.CreateOp();
  bool shutdown_requested = false, io_failed = false, stdin_registered = false;
  pike::PipeFramer stdin_framer{{
      .max_inbound_line_bytes = std::numeric_limits<std::size_t>::max(),
      .skip_empty_lines = true,
  }};
  std::unique_ptr<RpcSessionHost> host;
  std::unique_ptr<headless_detail::ReactorLineWriter> writer;

  auto maybe_complete = [&]() {
    if (io_failed ||
        (shutdown_requested && host->IsIdle() && !writer->HasPending())) {
      loop.Complete(done_op);
    }
  };
  auto abort_io = [&](std::string_view msg) {
    detail::EmitErr(msg);
    io_failed = shutdown_requested = true;
    if (stdin_registered) {
      (void)loop.RemoveFd(STDIN_FILENO);
      stdin_registered = false;
    }
    if (host) host->RequestShutdown();
    loop.Complete(done_op);
  };

  writer = std::make_unique<headless_detail::ReactorLineWriter>(
      loop, STDOUT_FILENO, maybe_complete, [&](std::string_view msg) {
        abort_io("Error: failed to write stdout: " + std::string{msg});
      });
  if (writer->Failed()) {
    detail::EmitErr("Error: failed to initialize stdout: " +
                    writer->InitError());
    loop.Complete(done_op);
    return 1;
  }

  host = std::make_unique<RpcSessionHost>(
      channel, [&writer](std::string_view line) { writer->WriteLine(line); });
  host->SetOnIdle(maybe_complete);
  host->Start();

  auto flush_trailing = [&]() {
    std::string_view pending = stdin_framer.PendingInboundView();
    if (!pending.empty() && pending.back() == '\r') pending.remove_suffix(1);
    if (!pending.empty()) {
      const std::string line{pending};
      stdin_framer.ClearInbound();
      host->HandleLine(line);
    }
  };
  auto begin_eof = [&]() {
    if (shutdown_requested) return;
    shutdown_requested = true;
    host->RequestShutdown();
    maybe_complete();
  };

  struct stat st{};
  if (::fstat(STDIN_FILENO, &st) != 0) {
    detail::EmitErr(std::string{"Error: fstat(stdin) failed: "} +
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
        flush_trailing();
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
    if (const auto nb =
            headless_detail::EnableNonBlockingFd(STDIN_FILENO, "stdin");
        !nb) {
      detail::EmitErr("Error: " + nb.error().message);
      loop.Complete(done_op);
      return 1;
    }
    if (const auto reg = loop.RegisterFd(
            STDIN_FILENO, EPOLLIN | EPOLLHUP | EPOLLERR, on_stdin);
        reg) {
      stdin_registered = true;
    } else if (reg.error().sys_or_http_code != EPERM) {
      detail::EmitErr("Error: failed to watch stdin: " + reg.error().message);
      loop.Complete(done_op);
      return 1;
    }
  }

  std::string buffered_stdin;
  if (!stdin_registered) {
    if (auto all = detail::ReadAllFromFd(STDIN_FILENO, "stdin")) {
      buffered_stdin = std::move(*all);
    } else {
      detail::EmitErr("Error: " + all.error().message);
      io_failed = true;
    }
    (void)loop.ScheduleTimer(pike::EventLoop::Now(), [&]() {
      if (!io_failed) {
        (void)stdin_framer.Feed(buffered_stdin, [&](std::string_view line) {
          host->HandleLine(line);
        });
        flush_trailing();
        begin_eof();
      } else {
        loop.Complete(done_op);
      }
    });
  }

  const auto pumped =
      loop.RunUntil(done_op, pike::EventLoop::Now() + std::chrono::hours{24});
  if (stdin_registered) (void)loop.RemoveFd(STDIN_FILENO);
  if (!pumped) {
    detail::EmitErr(pike::FormatError(pumped.error()));
    return 1;
  }
  return io_failed ? 1 : 0;
}

}  // namespace pike::cli
