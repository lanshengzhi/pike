#include "pike/tools/McpStdioClient.hpp"

#include <pike/support/ProcDriver.hpp>
#include <pike/tools/McpPeer.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <algorithm>
#include <format>
#include <utility>

namespace pike::tools {
namespace {

std::string ExitDescription(const ProcDriver::Outcome& outcome) {
  switch (outcome.reason) {
    case ProcDriver::ExitReason::kExited:
      return "server exited with code " + std::to_string(outcome.exit_code);
    case ProcDriver::ExitReason::kSignaled:
      return "server was killed by signal " +
             std::to_string(outcome.term_signal);
    case ProcDriver::ExitReason::kTimeout:
      return "server exceeded its deadline";
    case ProcDriver::ExitReason::kCancelled:
      return "server was cancelled";
  }
  return "server stopped";
}

}  // namespace

// MCP stdio transport: the peer owns the JSON-RPC conversation; this Impl
// owns the child process -- spawn, the stdin/stdout pipes, stderr capture,
// the recording seam, and the process-group teardown.
struct McpStdioClient::Impl {
  // One request awaiting its response on the reactor: OnFrame resolves it
  // (or a timeout/exit failure does) and the Exchange pump observes it.
  // The single slot is the stdio transport's real concurrency budget: the
  // reactor runs one nested pump at a time.
  struct Pending {
    std::int64_t id{0};
    pike::OpId op{0};
    std::optional<McpIncoming> response{};
    McpProtocolError failure{};
    bool has_failure{false};
  };

  explicit Impl(pike::EventLoop& loop_ref) : loop(loop_ref), procs(loop_ref) {}

  // ---- transport seam (what the peer cannot know) ----

  // One complete request/response exchange over the pipes: queue the frame
  // and pump the reactor until OnFrame resolves the pending slot, the
  // server exits, or the deadline passes.
  [[nodiscard]] McpResult<McpIncoming> Exchange(
      std::int64_t id, std::string_view method, std::string_view frame,
      std::chrono::milliseconds timeout) {
    if (pending.has_value()) {
      return std::unexpected(peer.Error(McpErrorKind::kProtocolError,
                                        "a request is already in flight"));
    }
    const pike::OpId op = loop.CreateOp();
    pending.emplace(Pending{.id = id, .op = op});
    AppendOutbound(frame);
    FlushOutbound();

    const pike::Status pump =
        loop.RunUntil(op, pike::EventLoop::Now() + timeout);
    std::optional<Pending> done = std::move(pending);
    pending.reset();

    if (!done.has_value()) {
      return std::unexpected(peer.Error(
          McpErrorKind::kProtocolError,
          std::format("in-flight request '{}' state was cleared", method)));
    }
    if (done->has_failure) {
      return std::unexpected(std::move(done->failure));
    }
    if (done->response.has_value()) {
      return std::move(*done->response);
    }
    if (!pump.has_value()) {
      if (pump.error().code == pike::ErrorCode::kTimeout) {
        // Consume the abandoned op so the reactor's completion registry does
        // not grow with every timed-out request (a no-op at the pump limit).
        loop.Complete(done->op);
        (void)loop.RunUntil(done->op, pike::EventLoop::Now());
        return std::unexpected(
            peer.Error(McpErrorKind::kTimeout,
                       std::format("request '{}' timed out after {}ms", method,
                                   timeout.count())));
      }
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     std::format("reactor pump failed while awaiting '{}': {}",
                                 method, pump.error().message)));
    }
    return std::unexpected(peer.Error(
        McpErrorKind::kProtocolError,
        std::format("request '{}' resolved without a response", method)));
  }

  [[nodiscard]] McpExchange MakeExchange() {
    return [this](std::int64_t id, McpRequestKind, std::string_view method,
                  std::string_view frame, std::chrono::milliseconds timeout) {
      return Exchange(id, method, frame, timeout);
    };
  }

  // One notification on the pipe; a flush that kills the conversation is
  // the only failure surface.
  [[nodiscard]] McpResult<void> Notify(std::string_view frame) {
    AppendOutbound(frame);
    FlushOutbound();
    if (peer.Ended()) {
      return std::unexpected(peer.TerminalError().value_or(
          peer.Error(McpErrorKind::kTransportClosed, "client already failed")));
    }
    return {};
  }

  [[nodiscard]] McpNotify MakeNotify() {
    return [this](std::string_view frame) { return Notify(frame); };
  }

  // ---- pipe internals ----

  void AppendOutbound(std::string_view frame) {
    // The recording seam: every complete frame on its way from the peer to
    // the child's stdin pipe, before any backpressure-driven partial
    // write, so a recording captures whole messages byte-for-byte. No-op
    // unless McpServerConfig::record_path enabled it.
    recorder.RecordFrame(frame);
    outbound.append(frame);
    outbound.push_back('\n');
  }

  void CompletePending() {
    if (pending.has_value()) {
      loop.Complete(pending->op);
    }
  }

  void FailPending(McpProtocolError error) {
    if (!pending.has_value() || pending->response.has_value() ||
        pending->has_failure) {
      return;
    }
    pending->failure = std::move(error);
    pending->has_failure = true;
    CompletePending();
  }

  // A protocol violation (the peer recorded it under its kEnd policy) or a
  // transport loss is terminal: resolve any pumping request with the
  // recorded failure and kill the server so it cannot linger.
  [[nodiscard]] McpProtocolError TerminalErrorOrFallback() const {
    if (const auto& terminal = peer.TerminalError(); terminal.has_value()) {
      return *terminal;
    }
    return peer.Error(McpErrorKind::kTransportClosed,
                      "MCP stdio client terminated");
  }

  void FailClient(McpProtocolError error) {
    peer.Fail(std::move(error));
    FailPending(TerminalErrorOrFallback());
    if (server_op != 0 && !server_exited) {
      (void)procs.Cancel(server_op);
    }
  }

  void FlushOutbound() {
    if (server_op == 0) {
      return;
    }
    while (!outbound.empty()) {
      auto written = procs.WriteStdin(server_op, outbound);
      if (!written.has_value()) {
        FailClient(peer.Error(
            McpErrorKind::kTransportClosed,
            "cannot write to server stdin: " + written.error().message));
        return;
      }
      if (*written == 0) {
        return;  // Backpressure; the writable callback resumes the flush.
      }
      outbound.erase(0, *written);
    }
  }

  void OnStderr(std::string_view data) {
    if (data.empty()) {
      return;
    }
    const std::size_t cap = config.max_stderr_bytes;
    stderr_partial.append(data);
    std::size_t start = 0;
    while (true) {
      const std::size_t newline = stderr_partial.find('\n', start);
      if (newline == std::string::npos) {
        break;
      }
      std::size_t end = newline;
      if (end > start && stderr_partial[end - 1] == '\r') {
        --end;
      }
      stderr_lines.emplace_back(stderr_partial, start, end - start);
      start = newline + 1;
    }
    if (start > 0) {
      stderr_partial.erase(0, start);
    }
    // Bound both the captured tail and an unterminated trailing line.
    if (stderr_partial.size() > cap) {
      stderr_partial.erase(0, stderr_partial.size() - cap);
    }
    std::size_t total = stderr_partial.size();
    for (const std::string& line : stderr_lines) {
      total += line.size() + 1;
    }
    while (total > cap && !stderr_lines.empty()) {
      total -= stderr_lines.front().size() + 1;
      stderr_lines.erase(stderr_lines.begin());
    }
  }

  void OnServerExit(pike::OpId, const ProcDriver::Outcome& outcome) {
    server_exited = true;
    peer.MarkEnded();
    std::string message = ExitDescription(outcome);
    if (!stderr_lines.empty()) {
      message += " (last stderr: " + stderr_lines.back() + ")";
    }
    FailPending(peer.Error(McpErrorKind::kTransportClosed, std::move(message)));
  }

  void OnFrame(McpIncoming frame) {
    if (peer.Ended()) {
      return;
    }
    switch (frame.kind) {
      case McpIncoming::Kind::kNotification:
        return;  // e.g. notifications/tools/list_changed: advisory only.
      case McpIncoming::Kind::kRequest: {
        // The client exposes no server-facing capabilities: answer every
        // server-initiated request with JSON-RPC method-not-found so the
        // server never waits on us.
        auto reply = EncodeMcpErrorResponse(
            frame.id_kind, frame.id, kMcpMethodNotFound,
            "method '" + frame.method + "' is not supported by this client");
        if (!reply.has_value()) {
          FailClient(peer.RejectIncoming(std::move(reply.error())));
          return;
        }
        AppendOutbound(*reply);
        FlushOutbound();
        return;
      }
      case McpIncoming::Kind::kResponse: {
        if (!pending.has_value() || pending->response.has_value() ||
            pending->has_failure) {
          // Late response after a timeout, or an unsolicited response: the
          // request it names is no longer pending; pi reports it and reads
          // on, and the stdio transport has no report surface beyond
          // dropping it.
          return;
        }
        auto matched = peer.MatchResponse(pending->id, std::move(frame));
        if (!matched.has_value()) {
          if (matched.error().kind == McpErrorKind::kRemoteError) {
            FailPending(std::move(matched.error()));
          } else {
            // kEnd policy: the peer recorded the violation and ended the
            // conversation; tear the process down.
            FailClient(std::move(matched.error()));
          }
          return;
        }
        pending->response = std::move(*matched);
        CompletePending();
        return;
      }
    }
  }

  void OnStdout(std::string_view data) {
    if (peer.Ended()) {
      return;
    }
    auto status = decoder.Feed(
        data, [this](McpIncoming&& frame) { OnFrame(std::move(frame)); });
    if (!status.has_value()) {
      // kEnd policy: a frame that cannot be decoded ends the conversation.
      FailClient(peer.RejectIncoming(std::move(status.error())));
    }
  }

  [[nodiscard]] McpResult<void> Start(McpServerConfig new_config) {
    if (server_op != 0 || peer.Running()) {
      return std::unexpected(peer.Error(McpErrorKind::kProtocolError,
                                        "MCP client is already started"));
    }
    if (!IsPortableMcpServerName(new_config.name)) {
      return std::unexpected(
          peer.Error(McpErrorKind::kProtocolError,
                     "MCP server name '" + new_config.name +
                         "' must match [A-Za-z0-9_-]{1,64}"));
    }
    if (new_config.argv.empty() || new_config.argv[0].empty()) {
      return std::unexpected(peer.Error(
          McpErrorKind::kTransportClosed,
          "MCP server '" + new_config.name + "' has an empty command"));
    }
    auto valid_timeouts = ValidateMcpTimeouts(new_config.initialize_timeout,
                                              new_config.request_timeout);
    if (!valid_timeouts.has_value()) {
      return std::unexpected(std::move(valid_timeouts.error()));
    }

    config = std::move(new_config);
    // Fresh conversation state for this server; the stdio transport's kEnd
    // policy: a broken frame ends the conversation (see McpViolationPolicy).
    peer = McpPeer{config.name, McpViolationPolicy::kEnd};
    decoder = McpFrameDecoder{config.max_frame_bytes};
    server_exited = false;
    stop_started = false;
    stderr_lines.clear();
    stderr_partial.clear();
    outbound.clear();

    // Recording is diagnostics, never protocol: an unopenable path disables
    // it and the session proceeds; the sticky failure stays on the recorder.
    recorder.Stop();
    if (!config.record_path.empty()) {
      (void)recorder.Start(config.record_path);
    }

    ProcDriver::SpawnConfig spawn;
    spawn.retain_output =
        false;  // Streaming coprocess: never cap frame delivery.
    spawn.stdin_pipe = true;
    auto spawned = procs.Spawn(
        config.argv, spawn,
        [this](ProcDriver::Stream stream, std::string_view data) {
          if (stream == ProcDriver::Stream::kStdout) {
            OnStdout(data);
          } else {
            OnStderr(data);
          }
        },
        [this](pike::OpId op, const ProcDriver::Outcome& outcome) {
          OnServerExit(op, outcome);
        });
    if (!spawned.has_value()) {
      return std::unexpected(peer.Error(McpErrorKind::kTransportClosed,
                                        "failed to spawn MCP server '" +
                                            config.name +
                                            "': " + spawned.error().message));
    }
    server_op = *spawned;
    // The process lives, so the conversation is admitted (initialize is
    // exempt from the running rule either way; tools/list needs this).
    peer.MarkRunning();

    const pike::Status writable = procs.SetStdinWritableCallback(
        server_op, [this](pike::OpId) { FlushOutbound(); });
    if (!writable.has_value()) {
      FailClient(peer.Error(
          McpErrorKind::kTransportClosed,
          "cannot register the server stdin: " + writable.error().message));
      return std::unexpected(TerminalErrorOrFallback());
    }

    const McpExchange exchange = MakeExchange();
    const McpNotify notify = MakeNotify();
    auto handshake =
        peer.InitializeHandshake(exchange, notify, config.initialize_timeout);
    if (!handshake.has_value()) {
      FailClient(std::move(handshake.error()));
      return std::unexpected(TerminalErrorOrFallback());
    }
    auto discovered = peer.DiscoverTools(exchange, config.request_timeout);
    if (!discovered.has_value()) {
      FailClient(std::move(discovered.error()));
      return std::unexpected(TerminalErrorOrFallback());
    }
    return {};
  }

  void Stop(std::chrono::milliseconds grace) {
    peer.MarkEnded();
    recorder.Stop();
    if (server_op == 0 || server_exited) {
      server_op = 0;
      return;
    }
    if (!stop_started) {
      stop_started = true;
      (void)procs.CloseStdin(server_op);
    }
    const pike::OpId op = server_op;
    const auto grace_deadline = pike::EventLoop::Now() + grace;
    const pike::Status graceful = loop.RunUntil(op, grace_deadline);
    if (server_exited) {
      server_op = 0;
      return;
    }
    (void)graceful;
    // Either the grace window expired or no pump can run at this nesting
    // depth: kill the process group, then give the reactor a short bounded
    // window to reap it.
    (void)procs.Cancel(op);
    (void)loop.RunUntil(op, pike::EventLoop::Now() + grace);
    server_op = 0;
  }

  pike::EventLoop& loop;
  ProcDriver procs;
  McpServerConfig config{};
  McpPeer peer{"", McpViolationPolicy::kEnd};
  std::vector<std::string> stderr_lines{};
  std::string stderr_partial{};
  McpFrameDecoder decoder{};
  // Opt-in recording seam on the framed write path (AppendOutbound).
  McpStdioRecorder recorder{};
  std::string outbound{};
  pike::OpId server_op{0};
  bool stop_started{false};
  bool server_exited{false};
  std::optional<Pending> pending{};
};

McpStdioClient::McpStdioClient(pike::EventLoop& loop)
    : impl_(std::make_unique<Impl>(loop)) {}

McpStdioClient::~McpStdioClient() {
  impl_->Stop(std::chrono::milliseconds{50});
}

McpResult<void> McpStdioClient::Start(McpServerConfig config) {
  return impl_->Start(std::move(config));
}

bool McpStdioClient::Running() const noexcept { return impl_->peer.Running(); }

const std::string& McpStdioClient::ServerName() const noexcept {
  return impl_->peer.ServerName();
}

const McpServerInfo& McpStdioClient::Info() const noexcept {
  return impl_->peer.Info();
}

const std::vector<McpToolDescriptor>& McpStdioClient::Tools() const noexcept {
  return impl_->peer.Tools();
}

const std::vector<std::string>& McpStdioClient::StderrLines() const noexcept {
  return impl_->stderr_lines;
}

McpResult<McpCallResult> McpStdioClient::CallTool(
    std::string_view tool_name, std::string_view arguments_json,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const McpExchange exchange = impl.MakeExchange();
  return impl.peer.CallTool(tool_name, arguments_json,
                            timeout.value_or(impl.config.request_timeout),
                            exchange);
}

void McpStdioClient::Stop(std::chrono::milliseconds grace) {
  impl_->Stop(grace);
}

}  // namespace pike::tools
