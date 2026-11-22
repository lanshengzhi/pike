#include "pike/tools/McpStdioClient.hpp"

#include <pike/support/ProcDriver.hpp>
#include <pike/tools/McpPeer.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <algorithm>
#include <charconv>
#include <format>
#include <memory>
#include <unordered_map>
#include <unordered_set>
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

// Non-blocking MCP stdio transport (ADR-0012): McpPeer owns the JSON-RPC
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
    *alive = false;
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

  [[nodiscard]] McpOperation StartExchange(std::int64_t id,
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

    const std::shared_ptr<bool> alive_ref = alive;
    req->timer = loop.ScheduleTimerAfter(timeout, [this, alive_ref, req,
                                                   timeout]() {
      if (!*alive_ref || req->done) {
        return;
      }
      req->timer = 0;
      abandoned_ids.insert(req->id);
      ResolvePending(req, std::unexpected(peer.Error(
                              McpErrorKind::kTimeout,
                              std::format("request '{}' timed out after {}ms",
                                          req->method, timeout.count()))));
    });

    pending_requests.emplace(id, req);
    AppendOutbound(frame);
    FlushOutbound();

    return McpOperation{
        .op = op,
        .cancel =
            [this, alive_ref, req]() {
              if (!*alive_ref || req->done) {
                return;
              }
              abandoned_ids.insert(req->id);
              ResolvePending(
                  req, std::unexpected(peer.Error(McpErrorKind::kCancelled,
                                                  "Operation aborted")));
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

  [[nodiscard]] McpOperation StartNotify(std::string_view frame,
                                         McpNotifyCallback on_complete) {
    AppendOutbound(frame);
    FlushOutbound();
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

  void AppendOutbound(std::string_view frame) {
    recorder.RecordFrame(frame);
    outbound.append(frame);
    outbound.push_back('\n');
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
    peer.Fail(std::move(error));
    FailAllPending(TerminalErrorOrFallback());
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
    if (stop_timer != 0) {
      (void)loop.CancelTimer(stop_timer);
      stop_timer = 0;
    }
    peer.MarkEnded();
    std::string message = ExitDescription(outcome);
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
        AppendOutbound(*reply);
        FlushOutbound();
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
    const std::shared_ptr<bool> alive_ref = alive;
    auto status = decoder.Feed(data, [this, alive_ref](McpIncoming&& frame) {
      if (!*alive_ref) {
        return;
      }
      OnFrame(std::move(frame));
    });
    if (!*alive_ref) {
      return;
    }
    if (!status.has_value()) {
      FailClient(peer.RejectIncoming(std::move(status.error())));
    }
  }

  [[nodiscard]] McpOperation Start(McpServerConfig new_config,
                                   StartCallback on_complete) {
    const pike::OpId op = loop.CreateOp();
    auto finish_now = [this, op, &on_complete](McpResult<void> result) {
      StartCallback cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      loop.Complete(op);
      return McpOperation{.op = op};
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
    stderr_partial.clear();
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
      Impl* impl{nullptr};
      std::shared_ptr<bool> alive{};
      pike::OpId op{0};
      StartCallback on_complete{};
      McpOperation active{};
      bool done{false};

      void Finish(McpResult<void> result) {
        if (done) {
          return;
        }
        done = true;
        active = {};
        pike::EventLoop& loop_ref = impl->loop;
        const pike::OpId op_id = op;
        auto cb = std::move(on_complete);
        if (cb) {
          cb(std::move(result));
        }
        loop_ref.Complete(op_id);
      }
    };

    auto state = std::make_shared<StartState>();
    state->impl = this;
    state->alive = alive;
    state->op = op;
    state->on_complete = std::move(on_complete);
    return StartHandshakeAndDiscover(op, std::move(state));
  }

  // Helper to keep Start clean without touching lambda captures.
  template <typename StartStatePtr>
  McpOperation StartHandshakeAndDiscover(pike::OpId op, StartStatePtr state) {
    state->active = peer.StartInitializeHandshake(
        MakeExchange(), MakeNotify(), config.initialize_timeout,
        [this, state](McpResult<void> handshake) {
          if (!*state->alive || state->done) {
            return;
          }
          if (!handshake.has_value()) {
            FailClient(std::move(handshake.error()));
            state->Finish(std::unexpected(TerminalErrorOrFallback()));
            return;
          }
          state->active = peer.StartDiscoverTools(
              MakeExchange(), config.request_timeout,
              [this, state](McpResult<void> discovered) {
                if (!*state->alive || state->done) {
                  return;
                }
                if (!discovered.has_value()) {
                  FailClient(std::move(discovered.error()));
                  state->Finish(std::unexpected(TerminalErrorOrFallback()));
                  return;
                }
                state->Finish({});
              });
        });

    return McpOperation{
        .op = op,
        .cancel =
            [state]() {
              if (!*state->alive || state->done) {
                return;
              }
              auto cancel = std::move(state->active.cancel);
              state->active = {};
              if (cancel) {
                cancel();
              }
              state->impl->FailClient(state->impl->peer.Error(
                  McpErrorKind::kCancelled, "Operation aborted"));
              state->Finish(
                  std::unexpected(state->impl->TerminalErrorOrFallback()));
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
      const std::shared_ptr<bool> alive_ref = alive;
      stop_timer = loop.ScheduleTimerAfter(grace, [this, alive_ref, op]() {
        if (!*alive_ref) {
          return;
        }
        stop_timer = 0;
        if (!server_exited && server_op == op) {
          (void)procs.Cancel(op);
          server_op = 0;
        }
      });
    }
  }

  pike::EventLoop& loop;
  ProcDriver procs;
  McpServerConfig config{};
  McpPeer peer{"", McpViolationPolicy::kEnd};
  std::vector<std::string> stderr_lines{};
  std::string stderr_partial{};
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
  std::shared_ptr<bool> alive{std::make_shared<bool>(true)};
};

McpStdioClient::McpStdioClient(pike::EventLoop& loop)
    : impl_(std::make_unique<Impl>(loop)) {}

McpStdioClient::~McpStdioClient() = default;

McpOperation McpStdioClient::Start(McpServerConfig config,
                                   StartCallback on_complete) {
  return impl_->Start(std::move(config), std::move(on_complete));
}

bool McpStdioClient::Running() const noexcept { return impl_->peer.Running(); }

const std::string& McpStdioClient::ServerName() const noexcept {
  return impl_->peer.ServerName();
}

const McpServerInfo& McpStdioClient::Info() const noexcept {
  return impl_->peer.Info();
}

bool McpStdioClient::HasResources() const noexcept {
  return impl_->peer.HasResources();
}

const std::string& McpStdioClient::Instructions() const noexcept {
  return impl_->peer.Instructions();
}

const std::vector<McpToolDescriptor>& McpStdioClient::Tools() const noexcept {
  return impl_->peer.Tools();
}

const std::vector<std::string>& McpStdioClient::StderrLines() const noexcept {
  return impl_->stderr_lines;
}

McpOperation McpStdioClient::StartCallTool(
    std::string_view tool_name, std::string_view arguments_json,
    CallToolCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const pike::OpId op = impl.loop.CreateOp();
  auto inner = impl.peer.StartCallTool(
      tool_name, arguments_json, timeout.value_or(impl.config.request_timeout),
      impl.MakeExchange(),
      [&loop = impl.loop, op,
       cb = std::move(on_complete)](McpResult<McpCallResult> result) mutable {
        if (cb) {
          cb(std::move(result));
        }
        loop.Complete(op);
      });
  return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
}

McpOperation McpStdioClient::StartListResources(
    std::string_view cursor, ListResourcesCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const pike::OpId op = impl.loop.CreateOp();
  auto inner = impl.peer.StartListResources(
      cursor, timeout.value_or(impl.config.request_timeout),
      impl.MakeExchange(),
      [&loop = impl.loop, op, cb = std::move(on_complete)](
          McpResult<McpResourcesPage> result) mutable {
        if (cb) {
          cb(std::move(result));
        }
        loop.Complete(op);
      });
  return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
}

McpOperation McpStdioClient::StartListResourceTemplates(
    std::string_view cursor, ListResourceTemplatesCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const pike::OpId op = impl.loop.CreateOp();
  auto inner = impl.peer.StartListResourceTemplates(
      cursor, timeout.value_or(impl.config.request_timeout),
      impl.MakeExchange(),
      [&loop = impl.loop, op, cb = std::move(on_complete)](
          McpResult<McpResourceTemplatesPage> result) mutable {
        if (cb) {
          cb(std::move(result));
        }
        loop.Complete(op);
      });
  return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
}

McpOperation McpStdioClient::StartReadResource(
    std::string_view uri, ReadResourceCallback on_complete,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  const pike::OpId op = impl.loop.CreateOp();
  auto inner = impl.peer.StartReadResource(
      uri, timeout.value_or(impl.config.request_timeout), impl.MakeExchange(),
      [&loop = impl.loop, op, cb = std::move(on_complete)](
          McpResult<McpReadResourceResult>&& result) mutable {
        if (cb) {
          cb(std::move(result));
        }
        loop.Complete(op);
      });
  return McpOperation{.op = op, .cancel = std::move(inner.cancel)};
}

void McpStdioClient::Stop(std::chrono::milliseconds grace) {
  impl_->Stop(grace);
}

}  // namespace pike::tools
