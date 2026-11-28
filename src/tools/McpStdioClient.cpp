#include "McpStdioClient.hpp"

#include "McpPeer.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include <pike/support/ProcDriver.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace pike::tools {
namespace {

constexpr std::size_t kMinOutboundBufferBytes = std::size_t{4} << 20;
constexpr std::size_t kHardMaxOutboundBufferBytes = std::size_t{16} << 20;
constexpr std::size_t kHardMaxStderrBytes = std::size_t{1} << 20;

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
    case ProcDriver::ExitReason::kSpawnFailed:
      return outcome.SpawnError("failed to exec server").message;
  }
  return "server stopped";
}

std::optional<std::int64_t> ParseResponseId(const McpIncoming& frame) noexcept {
  if (frame.id_kind != McpIdKind::kNumber || frame.id.empty()) {
    return std::nullopt;
  }
  std::int64_t value = 0;
  const char* begin = frame.id.data();
  const char* end = begin + frame.id.size();
  const auto [ptr, ec] = std::from_chars(begin, end, value);
  if (ec != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

}  // namespace

// Non-blocking MCP stdio transport (ADR-0001): McpPeer owns the JSON-RPC
// conversation; this Impl owns the child process, stdin/stdout pipes, stderr
// capture, recording seam, and multiplexed pending request table.
struct McpStdioClient::Impl {
  struct PendingRequest {
    std::int64_t id{0};
    std::string method{};
    pike::OpId op{0};
    pike::OpId timer{0};
    McpExchangeCallback on_complete{};
    bool done{false};
  };

  explicit Impl(pike::EventLoop& loop_ref) : loop(loop_ref), procs(loop_ref) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    lifetime.Invalidate();
    if (stop_timer != 0) {
      (void)loop.CancelTimer(stop_timer);
      stop_timer = 0;
    }
    peer.MarkEnded();
    recorder.Stop();
    FailAllPending(
        peer.Error(McpErrorKind::kTransportClosed, "MCP stdio client stopped"));
    if (server_op != 0 && !server_exited) {
      (void)procs.Cancel(server_op);
    }
  }

  // ---- transport seam (what the peer cannot know) ----

  void ResolvePending(const std::shared_ptr<PendingRequest>& req,
                      McpResult<McpIncoming> result) {
    if (req->done) {
      return;
    }
    req->done = true;
    if (req->timer != 0) {
      (void)loop.CancelTimer(req->timer);
      req->timer = 0;
    }
    pending_requests.erase(req->id);
    pike::EventLoop& loop_ref = loop;
    const pike::OpId op = req->op;
    McpExchangeCallback cb = std::move(req->on_complete);
    if (cb) {
      cb(std::move(result));
    }
    loop_ref.Complete(op);
  }

  [[nodiscard]] pike::AsyncOp StartExchange(std::int64_t id,
                                            std::string_view method,
                                            std::string_view frame,
                                            std::chrono::milliseconds timeout,
                                            McpExchangeCallback on_complete) {
    const pike::OpId op = loop.CreateOp();
    auto req = std::make_shared<PendingRequest>();
    req->id = id;
    req->method = std::string{method};
    req->op = op;
    req->on_complete = std::move(on_complete);

    const auto weak = lifetime.Weak();
    req->timer = loop.ScheduleTimerAfter(timeout, [weak, req, timeout]() {
      Impl* self = weak.Get();
      if (self == nullptr || req->done) {
        return;
      }
      req->timer = 0;
      self->abandoned_ids.insert(req->id);
      self->ResolvePending(
          req, std::unexpected(self->peer.Error(
                   McpErrorKind::kTimeout,
                   std::format("request '{}' timed out after {}ms", req->method,
                               timeout.count()))));
    });

    pending_requests.emplace(id, req);
    if (!QueueOutbound(frame)) {
      return pike::AsyncOp{.op = op};
    }

    return pike::AsyncOp{
        .op = op,
        .cancel =
            [weak, req]() {
              Impl* self = weak.Get();
              if (self == nullptr || req->done) {
                return;
              }
              self->abandoned_ids.insert(req->id);
              self->ResolvePending(
                  req, std::unexpected(self->peer.Error(
                           McpErrorKind::kCancelled, "Operation aborted")));
            },
    };
  }

  [[nodiscard]] McpExchange MakeExchange() {
    return [this](std::int64_t id, McpRequestKind, std::string_view method,
                  std::string_view frame, std::chrono::milliseconds timeout,
                  McpExchangeCallback on_complete) {
      return StartExchange(id, method, frame, timeout, std::move(on_complete));
    };
  }

  [[nodiscard]] pike::AsyncOp StartNotify(std::string_view frame,
                                          McpNotifyCallback on_complete) {
    (void)QueueOutbound(frame);
    if (peer.Ended()) {
      if (on_complete) {
        on_complete(std::unexpected(peer.TerminalError().value_or(peer.Error(
            McpErrorKind::kTransportClosed, "client already failed"))));
      }
      return {};
    }
    if (on_complete) {
      on_complete({});
    }
    return {};
  }

  [[nodiscard]] McpNotify MakeNotify() {
    return [this](std::string_view frame, McpNotifyCallback on_complete) {
      return StartNotify(frame, std::move(on_complete));
    };
  }

  // ---- pipe internals ----

  [[nodiscard]] std::size_t MaxOutboundBytes() const noexcept {
    const std::size_t scaled =
        config.max_frame_bytes > (kHardMaxOutboundBufferBytes / 2)
            ? kHardMaxOutboundBufferBytes
            : config.max_frame_bytes * 2;
    return std::clamp<std::size_t>(scaled, kMinOutboundBufferBytes,
                                   kHardMaxOutboundBufferBytes);
  }

  bool QueueOutbound(std::string_view frame) {
    if (!outbound.empty()) {
      FlushOutbound();
      if (peer.Ended()) {
        return false;
      }
    }
    const std::size_t max_outbound = MaxOutboundBytes();
    if (frame.size() >= max_outbound ||
        outbound.size() + frame.size() + 1 > max_outbound) {
      FailClient(peer.Error(McpErrorKind::kTransportClosed,
                            "MCP stdio outbound buffer exceeded limit"));
      return false;
    }
    recorder.RecordFrame(frame);
    outbound.append(frame);
    outbound.push_back('\n');
    FlushOutbound();
    return !peer.Ended();
  }

  void FailAllPending(const McpProtocolError& error) {
    std::vector<std::shared_ptr<PendingRequest>> to_fail;
    to_fail.reserve(pending_requests.size());
    for (auto& [id, req] : pending_requests) {
      (void)id;
      to_fail.push_back(req);
    }
    for (const std::shared_ptr<PendingRequest>& req : to_fail) {
      ResolvePending(req, std::unexpected(error));
    }
  }

  [[nodiscard]] McpProtocolError TerminalErrorOrFallback() const {
    if (const auto& terminal = peer.TerminalError(); terminal.has_value()) {
      return *terminal;
    }
    return peer.Error(McpErrorKind::kTransportClosed,
                      "MCP stdio client terminated");
  }

  void FailClient(McpProtocolError error) {
    const auto weak = lifetime.Weak();
    peer.Fail(std::move(error));
    FailAllPending(TerminalErrorOrFallback());
    if (!weak.Alive()) {
      return;
    }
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
        std::string message =
            written.error().code == pike::ErrorCode::kSubprocessFailed
                ? "failed to spawn MCP server '" + config.name +
                      "': " + written.error().message
                : "cannot write to server stdin: " + written.error().message;
        FailClient(
            peer.Error(McpErrorKind::kTransportClosed, std::move(message)));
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
    const std::size_t cap =
        std::min<std::size_t>(config.max_stderr_bytes, kHardMaxStderrBytes);
    if (cap == 0) {
      stderr_buffer.clear();
      stderr_lines.clear();
      return;
    }
    if (data.size() > cap) {
      data = data.substr(data.size() - cap);
      stderr_buffer.clear();
      stderr_lines.clear();
    } else if (stderr_buffer.size() + data.size() > cap * 2) {
      const std::size_t keep =
          cap > data.size() ? (cap - data.size()) : std::size_t{0};
      if (keep == 0) {
        stderr_buffer.clear();
      } else if (stderr_buffer.size() > keep) {
        stderr_buffer.erase(0, stderr_buffer.size() - keep);
      }
    }
    stderr_buffer.append(data);
    std::size_t start = 0;
    while (true) {
      const std::size_t newline = stderr_buffer.find('\n', start);
      if (newline == std::string::npos) {
        break;
      }
      std::size_t end = newline;
      if (end > start && stderr_buffer[end - 1] == '\r') {
        --end;
      }
      std::string_view line_sv =
          std::string_view{stderr_buffer}.substr(start, end - start);
      if (line_sv.size() > cap) {
        line_sv = line_sv.substr(line_sv.size() - cap);
      }
      stderr_lines.emplace_back(line_sv);
      start = newline + 1;
    }
    if (start > 0) {
      stderr_buffer.erase(0, start);
    }
    if (stderr_buffer.size() > cap) {
      stderr_buffer.erase(0, stderr_buffer.size() - cap);
    }
    std::size_t total = stderr_buffer.size();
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
    if (stop_timer != 0) {
      (void)loop.CancelTimer(stop_timer);
      stop_timer = 0;
    }
    peer.MarkEnded();
    std::string message = outcome.reason == ProcDriver::ExitReason::kSpawnFailed
                              ? "failed to spawn MCP server '" + config.name +
                                    "': " + ExitDescription(outcome)
                              : ExitDescription(outcome);
    if (!stderr_lines.empty()) {
      message += " (last stderr: " + stderr_lines.back() + ")";
    }
    FailAllPending(
        peer.Error(McpErrorKind::kTransportClosed, std::move(message)));
  }

  void OnFrame(McpIncoming frame) {
    if (peer.Ended()) {
      return;
    }
    switch (frame.kind) {
      case McpIncoming::Kind::kNotification:
        return;  // e.g. notifications/tools/list_changed: advisory only.
      case McpIncoming::Kind::kRequest: {
        auto reply = EncodeMcpErrorResponse(
            frame.id_kind, frame.id, kMcpMethodNotFound,
            "method '" + frame.method + "' is not supported by this client");
        if (!reply.has_value()) {
          FailClient(peer.RejectIncoming(std::move(reply.error())));
          return;
        }
        (void)QueueOutbound(*reply);
        return;
      }
      case McpIncoming::Kind::kResponse: {
        const std::optional<std::int64_t> parsed_id = ParseResponseId(frame);
        if (parsed_id.has_value()) {
          if (const auto abandoned = abandoned_ids.find(*parsed_id);
              abandoned != abandoned_ids.end()) {
            abandoned_ids.erase(abandoned);
            return;  // Late response to a timed-out or cancelled request.
          }
          if (const auto it = pending_requests.find(*parsed_id);
              it != pending_requests.end()) {
            const std::shared_ptr<PendingRequest> req = it->second;
            auto matched = peer.MatchResponse(req->id, std::move(frame));
            if (!matched.has_value()) {
              if (matched.error().kind == McpErrorKind::kRemoteError) {
                ResolvePending(req,
                               std::unexpected(std::move(matched.error())));
              } else {
                FailClient(std::move(matched.error()));
              }
              return;
            }
            ResolvePending(req, std::move(*matched));
            return;
          }
        }

        if (pending_requests.empty()) {
          // Unsolicited response while nothing is in flight: drop it.
          return;
        }

        // A response with a null or mismatched id while a request is pending
        // violates the stdio protocol (kEnd policy).
        const std::int64_t awaited_id = pending_requests.begin()->first;
        auto matched = peer.MatchResponse(awaited_id, std::move(frame));
        if (!matched.has_value()) {
          FailClient(std::move(matched.error()));
        }
        return;
      }
    }
  }

  void OnStdout(std::string_view data) {
    if (peer.Ended()) {
      return;
    }
    const auto weak = lifetime.Weak();
    auto status = decoder.Feed(data, [weak](McpIncoming&& frame) {
      if (Impl* self = weak.Get()) {
        self->OnFrame(std::move(frame));
      }
    });
    if (!weak.Alive()) {
      return;
    }
    if (!status.has_value()) {
      FailClient(peer.RejectIncoming(std::move(status.error())));
    }
  }

  [[nodiscard]] pike::AsyncOp Start(McpServerConfig new_config,
                                    StartCallback on_complete) {
    pike::EventLoop& loop_ref = loop;
    const pike::OpId op = loop_ref.CreateOp();
    auto finish_now = [&loop_ref, op, &on_complete](McpResult<void> result) {
      StartCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      loop_ref.Complete(op);
      return pike::AsyncOp{.op = op};
    };

    if (server_op != 0 || peer.Running()) {
      return finish_now(std::unexpected(peer.Error(
          McpErrorKind::kProtocolError, "MCP client is already started")));
    }
    if (!IsPortableMcpServerName(new_config.name)) {
      return finish_now(
          std::unexpected(peer.Error(McpErrorKind::kProtocolError,
                                     "MCP server name '" + new_config.name +
                                         "' must match [A-Za-z0-9_-]{1,64}")));
    }
    if (new_config.argv.empty() || new_config.argv[0].empty()) {
      return finish_now(std::unexpected(peer.Error(
          McpErrorKind::kTransportClosed,
          "MCP server '" + new_config.name + "' has an empty command")));
    }
    auto valid_timeouts = ValidateMcpTimeouts(new_config.initialize_timeout,
                                              new_config.request_timeout);
    if (!valid_timeouts.has_value()) {
      return finish_now(std::unexpected(std::move(valid_timeouts.error())));
    }

    config = std::move(new_config);
    peer = McpPeer{config.name, McpViolationPolicy::kEnd};
    decoder = McpFrameDecoder{config.max_frame_bytes};
    server_exited = false;
    stop_started = false;
    stderr_lines.clear();
    stderr_buffer.clear();
    outbound.clear();
    pending_requests.clear();
    abandoned_ids.clear();

    recorder.Stop();
    if (!config.record_path.empty()) {
      (void)recorder.Start(config.record_path);
    }

    ProcDriver::SpawnConfig spawn;
    spawn.retain_output = false;
    spawn.stdin_pipe = true;
    if (!config.cwd.empty()) {
      spawn.working_directory = config.cwd;
    }
    spawn.env_set = config.env;
    auto spawned = procs.Spawn(
        config.argv, spawn,
        [this](ProcDriver::Stream stream, std::string_view data) {
          if (stream == ProcDriver::Stream::kStdout) {
            OnStdout(data);
          } else {
            OnStderr(data);
          }
        },
        [this](pike::OpId spawned_op, const ProcDriver::Outcome& outcome) {
          OnServerExit(spawned_op, outcome);
        });
    if (!spawned.has_value()) {
      return finish_now(std::unexpected(
          peer.Error(McpErrorKind::kTransportClosed,
                     "failed to spawn MCP server '" + config.name +
                         "': " + spawned.error().message)));
    }
    server_op = *spawned;
    peer.MarkRunning();

    const pike::Status writable = procs.SetStdinWritableCallback(
        server_op, [this](pike::OpId) { FlushOutbound(); });
    if (!writable.has_value()) {
      FailClient(peer.Error(
          McpErrorKind::kTransportClosed,
          "cannot register the server stdin: " + writable.error().message));
      return finish_now(std::unexpected(TerminalErrorOrFallback()));
    }

    struct StartState {
      pike::WeakHandle<Impl> owner{};
      pike::OpId op{0};
      StartCallback on_complete{};
      pike::AsyncOp active{};
      bool done{false};

      void Finish(McpResult<void> result) {
        if (done) {
          return;
        }
        done = true;
        active = {};
        pike::EventLoop* loop_ptr = nullptr;
        if (Impl* impl = owner.Get()) {
          loop_ptr = &impl->loop;
        }
        const pike::OpId op_id = op;
        auto cb = std::move(on_complete);
        if (cb) {
          cb(std::move(result));
        }
        if (loop_ptr != nullptr) {
          loop_ptr->Complete(op_id);
        }
      }
    };

    auto state = std::make_shared<StartState>();
    state->owner = lifetime.Weak();
    state->op = op;
    state->on_complete = std::move(on_complete);
    return StartHandshakeAndDiscover(op, std::move(state));
  }

  // Helper to keep Start clean without touching lambda captures.
  template <typename StartStatePtr>
  pike::AsyncOp StartHandshakeAndDiscover(pike::OpId op, StartStatePtr state) {
    state->active = peer.StartInitializeHandshake(
        loop, MakeExchange(), MakeNotify(), config.initialize_timeout,
        [state](McpResult<void> handshake) {
          Impl* self = state->owner.Get();
          if (self == nullptr || state->done) {
            return;
          }
          if (!handshake.has_value()) {
            self->FailClient(std::move(handshake.error()));
            state->Finish(std::unexpected(self->TerminalErrorOrFallback()));
            return;
          }
          state->active = self->peer.StartDiscoverTools(
              self->loop, self->MakeExchange(), self->config.request_timeout,
              [state](McpResult<void> discovered) {
                Impl* cur = state->owner.Get();
                if (cur == nullptr || state->done) {
                  return;
                }
                if (!discovered.has_value()) {
                  cur->FailClient(std::move(discovered.error()));
                  state->Finish(
                      std::unexpected(cur->TerminalErrorOrFallback()));
                  return;
                }
                state->Finish({});
              });
        });

    return pike::AsyncOp{
        .op = op,
        .cancel =
            [state]() {
              Impl* self = state->owner.Get();
              if (self == nullptr || state->done) {
                return;
              }
              auto cancel = std::move(state->active.cancel);
              state->active = {};
              if (cancel) {
                cancel();
              }
              self = state->owner.Get();
              if (self == nullptr || state->done) {
                return;
              }
              self->FailClient(self->peer.Error(McpErrorKind::kCancelled,
                                                "Operation aborted"));
              self = state->owner.Get();
              if (self == nullptr || state->done) {
                return;
              }
              state->Finish(std::unexpected(self->TerminalErrorOrFallback()));
            },
    };
  }

  void Stop(std::chrono::milliseconds grace) {
    peer.MarkEnded();
    recorder.Stop();
    FailAllPending(
        peer.Error(McpErrorKind::kTransportClosed, "MCP stdio client stopped"));
    if (server_op == 0 || server_exited) {
      server_op = 0;
      return;
    }
    const pike::OpId op = server_op;
    if (!stop_started) {
      stop_started = true;
      (void)procs.CloseStdin(op);
    }
    if (grace.count() <= 0) {
      (void)procs.Cancel(op);
      server_op = 0;
      return;
    }
    if (stop_timer == 0) {
      const auto weak = lifetime.Weak();
      stop_timer = loop.ScheduleTimerAfter(grace, [weak, op]() {
        Impl* self = weak.Get();
        if (self == nullptr) {
          return;
        }
        self->stop_timer = 0;
        if (!self->server_exited && self->server_op == op) {
          (void)self->procs.Cancel(op);
          self->server_op = 0;
        }
      });
    }
  }

  pike::EventLoop& loop;
  ProcDriver procs;
  McpServerConfig config{};
  McpPeer peer{"", McpViolationPolicy::kEnd};
  std::vector<std::string> stderr_lines{};
  std::string stderr_buffer{};
  McpFrameDecoder decoder{};
  McpStdioRecorder recorder{};
  std::string outbound{};
  pike::OpId server_op{0};
  pike::OpId stop_timer{0};
  bool stop_started{false};
  bool server_exited{false};
  std::unordered_map<std::int64_t, std::shared_ptr<PendingRequest>>
      pending_requests{};
  std::unordered_set<std::int64_t> abandoned_ids{};
  pike::LifetimeOwner<Impl> lifetime{this};
};

McpStdioClient::McpStdioClient(pike::EventLoop& loop)
    : impl_(std::make_unique<Impl>(loop)) {}

McpStdioClient::~McpStdioClient() = default;

pike::AsyncOp McpStdioClient::Start(McpServerConfig config,
                                    StartCallback on_complete) {
  return impl_->Start(std::move(config), std::move(on_complete));
}

const std::vector<std::string>& McpStdioClient::StderrLines() const noexcept {
  return impl_->stderr_lines;
}

void McpStdioClient::Stop(std::chrono::milliseconds grace) {
  impl_->Stop(grace);
}

pike::EventLoop& McpStdioClient::PeerLoop() const noexcept {
  return impl_->loop;
}

McpPeer& McpStdioClient::Peer() noexcept { return impl_->peer; }

const McpPeer& McpStdioClient::Peer() const noexcept { return impl_->peer; }

std::chrono::milliseconds McpStdioClient::DefaultRequestTimeout()
    const noexcept {
  return impl_->config.request_timeout;
}

McpExchange McpStdioClient::MakePeerExchange() { return impl_->MakeExchange(); }

}  // namespace pike::tools
