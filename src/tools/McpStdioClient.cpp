#include "McpTransports.hpp"

#include "pike/support/StrFormat.hpp"

#include <algorithm>
#include <charconv>
#include <memory>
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
  const char* end = frame.id.data() + frame.id.size();
  const auto [ptr, ec] = std::from_chars(frame.id.data(), end, value);
  return (ec == std::errc{} && ptr == end) ? std::optional<std::int64_t>{value}
                                           : std::nullopt;
}

}  // namespace

McpStdioClient::McpStdioClient(pike::EventLoop& loop)
    : loop_(loop), procs_(loop), stop_timer_(loop) {}

McpStdioClient::~McpStdioClient() {
  lifetime_.Invalidate();
  stop_timer_.Cancel();
  peer_.MarkEnded();
  FailAllPending(
      peer_.Error(McpErrorKind::kTransportClosed, "MCP stdio client stopped"));
  if (server_op_ != 0 && !server_exited_) (void)procs_.Cancel(server_op_);
}

void McpStdioClient::ResolvePending(const std::shared_ptr<PendingRequest>& req,
                                    McpResult<McpIncoming> result) {
  if (req->done) return;
  req->done = true;
  req->timer.Cancel();
  pending_requests_.erase(req->id);
  pike::EventLoop& loop_ref = loop_;
  const pike::OpId op = req->op;
  if (auto cb = std::move(req->on_complete)) cb(std::move(result));
  loop_ref.Complete(op);
}

pike::AsyncOp McpStdioClient::StartExchange(std::int64_t id,
                                            std::string_view method,
                                            std::string_view frame,
                                            std::chrono::milliseconds timeout,
                                            McpExchangeCallback on_complete) {
  const pike::OpId op = loop_.CreateOp();
  auto req = std::make_shared<PendingRequest>(PendingRequest{
      .id = id,
      .method = std::string{method},
      .op = op,
      .timer = pike::ScopedLoopTimer{loop_},
      .on_complete = std::move(on_complete),
  });
  const auto weak = lifetime_.Weak();
  req->timer.ScheduleAfter(timeout, [weak, req, timeout]() {
    McpStdioClient* self = weak.Get();
    if (self == nullptr || req->done) return;
    self->abandoned_ids_.insert(req->id);
    self->ResolvePending(
        req, std::unexpected(self->peer_.Error(
                 McpErrorKind::kTimeout,
                 pike::StrCat({"request '", req->method, "' timed out after ",
                               std::to_string(timeout.count()), "ms"}))));
  });
  pending_requests_.emplace(id, req);
  if (!QueueOutbound(frame)) return pike::AsyncOp{.op = op};
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [weak, req]() {
            McpStdioClient* self = weak.Get();
            if (self == nullptr || req->done) return;
            self->abandoned_ids_.insert(req->id);
            self->ResolvePending(
                req, std::unexpected(self->peer_.Error(McpErrorKind::kCancelled,
                                                       "Operation aborted")));
          },
  };
}

McpExchange McpStdioClient::MakeExchange() {
  return [this](std::int64_t id, McpRequestKind, std::string_view method,
                std::string_view frame, std::chrono::milliseconds timeout,
                McpExchangeCallback cb) {
    return StartExchange(id, method, frame, timeout, std::move(cb));
  };
}

McpNotify McpStdioClient::MakeNotify() {
  return [this](std::string_view frame, McpNotifyCallback cb) -> pike::AsyncOp {
    (void)QueueOutbound(frame);
    if (cb) {
      if (peer_.Ended()) {
        cb(std::unexpected(peer_.TerminalError().value_or(peer_.Error(
            McpErrorKind::kTransportClosed, "client already failed"))));
      } else {
        cb({});
      }
    }
    return {};
  };
}

void McpStdioClient::FlushOutbound() {
  if (server_op_ == 0) return;
  auto flushed = framer_.Flush([this](std::string_view chunk) {
    return procs_.WriteStdin(server_op_, chunk);
  });
  if (!flushed.has_value()) {
    std::string msg =
        flushed.error().code == pike::ErrorCode::kSubprocessFailed
            ? "failed to spawn MCP server '" + config_.name +
                  "': " + flushed.error().message
            : "cannot write to server stdin: " + flushed.error().message;
    FailClient(peer_.Error(McpErrorKind::kTransportClosed, std::move(msg)));
  }
}

bool McpStdioClient::QueueOutbound(std::string_view frame) {
  if (framer_.HasPendingWrite()) {
    FlushOutbound();
    if (peer_.Ended()) return false;
  }
  if (const Status enq = framer_.EnqueueLine(frame); !enq.has_value()) {
    FailClient(peer_.Error(McpErrorKind::kTransportClosed,
                           "MCP stdio outbound buffer exceeded limit"));
    return false;
  }
  FlushOutbound();
  return !peer_.Ended();
}

void McpStdioClient::FailAllPending(const McpProtocolError& error) {
  std::vector<std::shared_ptr<PendingRequest>> to_fail;
  to_fail.reserve(pending_requests_.size());
  for (auto& [id, req] : pending_requests_) {
    (void)id;
    to_fail.push_back(req);
  }
  for (const auto& req : to_fail) ResolvePending(req, std::unexpected(error));
}

McpProtocolError McpStdioClient::TerminalErrorOrFallback() const {
  return peer_.TerminalError().value_or(peer_.Error(
      McpErrorKind::kTransportClosed, "MCP stdio client terminated"));
}

void McpStdioClient::FailClient(McpProtocolError error) {
  const auto weak = lifetime_.Weak();
  peer_.Fail(std::move(error));
  FailAllPending(TerminalErrorOrFallback());
  if (weak.Alive() && server_op_ != 0 && !server_exited_) {
    (void)procs_.Cancel(server_op_);
  }
}

void McpStdioClient::OnStderr(std::string_view data) {
  if (data.empty()) return;
  const std::size_t cap =
      std::min<std::size_t>(config_.max_stderr_bytes, kHardMaxStderrBytes);
  if (cap == 0) {
    stderr_buffer_.clear();
    stderr_lines_.clear();
    return;
  }
  if (data.size() > cap) {
    data = data.substr(data.size() - cap);
    stderr_buffer_.clear();
    stderr_lines_.clear();
  } else if (stderr_buffer_.size() + data.size() > cap * 2) {
    const std::size_t keep = cap > data.size() ? (cap - data.size()) : 0U;
    if (keep == 0) {
      stderr_buffer_.clear();
    } else if (stderr_buffer_.size() > keep) {
      stderr_buffer_.erase(0, stderr_buffer_.size() - keep);
    }
  }
  stderr_buffer_.append(data);
  std::size_t start = 0;
  for (std::size_t nl = stderr_buffer_.find('\n'); nl != std::string::npos;
       nl = stderr_buffer_.find('\n', start)) {
    const std::size_t end =
        (nl > start && stderr_buffer_[nl - 1] == '\r') ? nl - 1 : nl;
    std::string_view line =
        std::string_view{stderr_buffer_}.substr(start, end - start);
    if (line.size() > cap) line = line.substr(line.size() - cap);
    stderr_lines_.emplace_back(line);
    start = nl + 1;
  }
  if (start > 0) stderr_buffer_.erase(0, start);
  if (stderr_buffer_.size() > cap) {
    stderr_buffer_.erase(0, stderr_buffer_.size() - cap);
  }
  std::size_t total = stderr_buffer_.size();
  for (const auto& l : stderr_lines_) total += l.size() + 1;
  while (total > cap && !stderr_lines_.empty()) {
    total -= stderr_lines_.front().size() + 1;
    stderr_lines_.erase(stderr_lines_.begin());
  }
}

void McpStdioClient::OnServerExit(pike::OpId,
                                  const ProcDriver::Outcome& outcome) {
  server_exited_ = true;
  stop_timer_.Cancel();
  peer_.MarkEnded();
  std::string msg = outcome.reason == ProcDriver::ExitReason::kSpawnFailed
                        ? "failed to spawn MCP server '" + config_.name +
                              "': " + ExitDescription(outcome)
                        : ExitDescription(outcome);
  if (!stderr_lines_.empty()) {
    msg += " (last stderr: " + stderr_lines_.back() + ")";
  }
  FailAllPending(peer_.Error(McpErrorKind::kTransportClosed, std::move(msg)));
}

void McpStdioClient::OnFrame(McpIncoming frame) {
  if (peer_.Ended()) return;
  if (frame.kind == McpIncoming::Kind::kNotification) return;
  if (frame.kind == McpIncoming::Kind::kRequest) {
    auto reply = EncodeMcpErrorResponse(
        frame.id_kind, frame.id, kMcpMethodNotFound,
        "method '" + frame.method + "' is not supported by this client");
    if (!reply.has_value()) {
      FailClient(peer_.RejectIncoming(std::move(reply.error())));
    } else {
      (void)QueueOutbound(*reply);
    }
    return;
  }
  if (const auto id = ParseResponseId(frame); id.has_value()) {
    if (abandoned_ids_.erase(*id) > 0) return;
    if (const auto it = pending_requests_.find(*id);
        it != pending_requests_.end()) {
      const auto req = it->second;
      auto matched = peer_.MatchResponse(req->id, std::move(frame));
      if (!matched.has_value()) {
        if (matched.error().kind == McpErrorKind::kRemoteError) {
          ResolvePending(req, std::unexpected(std::move(matched.error())));
        } else {
          FailClient(std::move(matched.error()));
        }
        return;
      }
      ResolvePending(req, std::move(*matched));
      return;
    }
  }
  if (pending_requests_.empty()) return;
  auto matched =
      peer_.MatchResponse(pending_requests_.begin()->first, std::move(frame));
  if (!matched.has_value()) FailClient(std::move(matched.error()));
}

void McpStdioClient::OnStdout(std::string_view data) {
  if (peer_.Ended()) return;
  const auto weak = lifetime_.Weak();
  std::optional<McpProtocolError> decode_error;
  const Status st = framer_.Feed(
      data, [weak, &decode_error](std::string_view line) -> Status {
        McpStdioClient* self = weak.Get();
        if (self == nullptr || self->peer_.Ended()) {
          return Fail(ErrorCode::kCancelled, "client stopped");
        }
        auto frame = DecodeMcpFrame(line);
        if (!frame.has_value()) {
          decode_error = std::move(frame.error());
          return Fail(ErrorCode::kProtocolError, decode_error->message);
        }
        self->OnFrame(std::move(*frame));
        if (!weak.Alive() || self->peer_.Ended()) {
          return Fail(ErrorCode::kCancelled, "client stopped");
        }
        return Ok();
      });
  if (!weak.Alive() || peer_.Ended()) return;
  if (!st.has_value()) {
    McpProtocolError err =
        decode_error.has_value()
            ? std::move(*decode_error)
            : peer_.Error(McpErrorKind::kProtocolError, st.error().message);
    FailClient(peer_.RejectIncoming(std::move(err)));
  }
}

pike::Task<McpResult<void>> McpStdioClient::RunStart(
    pike::WeakHandle<McpStdioClient> owner) {
  McpStdioClient* self = owner.Get();
  if (self == nullptr) co_return McpResult<void>{};
  auto res = co_await McpPeer::InitializeAndDiscover(
      self->peer_.Weak(), self->MakeExchange(), self->MakeNotify(),
      self->config_.initialize_timeout, self->config_.request_timeout);
  self = owner.Get();
  if (self == nullptr) co_return McpResult<void>{};
  if (!res.has_value()) {
    self->FailClient(std::move(res.error()));
    co_return std::unexpected(self->TerminalErrorOrFallback());
  }
  co_return McpResult<void>{};
}

pike::AsyncOp McpStdioClient::Start(McpServerConfig new_config,
                                    StartCallback on_complete) {
  auto fail_now = [&](McpProtocolError err) {
    return detail::CompleteNow<McpResult<void>>(
        loop_, on_complete, std::unexpected(std::move(err)));
  };
  if (server_op_ != 0 || peer_.Running()) {
    return fail_now(peer_.Error(McpErrorKind::kProtocolError,
                                "MCP client is already started"));
  }
  if (!IsPortableMcpServerName(new_config.name)) {
    return fail_now(peer_.Error(McpErrorKind::kProtocolError,
                                "MCP server name '" + new_config.name +
                                    "' must match [A-Za-z0-9_-]{1,64}"));
  }
  if (new_config.argv.empty() || new_config.argv[0].empty()) {
    return fail_now(peer_.Error(
        McpErrorKind::kTransportClosed,
        "MCP server '" + new_config.name + "' has an empty command"));
  }
  if (auto valid = ValidateMcpTimeouts(new_config.initialize_timeout,
                                       new_config.request_timeout);
      !valid.has_value()) {
    return fail_now(std::move(valid.error()));
  }

  config_ = std::move(new_config);
  peer_.Reset(config_.name, McpViolationPolicy::kEnd);
  const std::size_t scaled =
      config_.max_frame_bytes > (kHardMaxOutboundBufferBytes / 2)
          ? kHardMaxOutboundBufferBytes
          : config_.max_frame_bytes * 2;
  framer_ = pike::PipeFramer{pike::PipeFramerLimits{
      .max_inbound_line_bytes = config_.max_frame_bytes,
      .max_outbound_bytes = std::clamp<std::size_t>(
          scaled, kMinOutboundBufferBytes, kHardMaxOutboundBufferBytes),
      .skip_empty_lines = true,
  }};
  server_exited_ = false;
  stop_started_ = false;
  stderr_lines_.clear();
  stderr_buffer_.clear();
  pending_requests_.clear();
  abandoned_ids_.clear();

  ProcDriver::SpawnConfig spawn;
  spawn.retain_output = false;
  spawn.stdin_pipe = true;
  if (!config_.cwd.empty()) spawn.working_directory = config_.cwd;
  spawn.env_set = config_.env;
  auto spawned = procs_.Spawn(
      config_.argv, spawn,
      [this](ProcDriver::Stream s, std::string_view d) {
        if (s == ProcDriver::Stream::kStdout) {
          OnStdout(d);
        } else {
          OnStderr(d);
        }
      },
      [this](pike::OpId op_id, const ProcDriver::Outcome& o) {
        OnServerExit(op_id, o);
      });
  if (!spawned.has_value()) {
    return fail_now(peer_.Error(McpErrorKind::kTransportClosed,
                                "failed to spawn MCP server '" + config_.name +
                                    "': " + spawned.error().message));
  }
  server_op_ = *spawned;

  if (const pike::Status w = procs_.SetStdinWritableCallback(
          server_op_, [this](pike::OpId) { FlushOutbound(); });
      !w.has_value()) {
    FailClient(
        peer_.Error(McpErrorKind::kTransportClosed,
                    "cannot register the server stdin: " + w.error().message));
    return fail_now(TerminalErrorOrFallback());
  }

  const auto weak = lifetime_.Weak();
  return detail::LaunchCancelableTask<McpResult<void>>(
      loop_, RunStart(weak), std::move(on_complete),
      [weak]() -> std::optional<McpResult<void>> {
        McpStdioClient* self = weak.Get();
        if (self == nullptr) return std::nullopt;
        self->FailClient(
            self->peer_.Error(McpErrorKind::kCancelled, "Operation aborted"));
        self = weak.Get();
        if (self == nullptr) return std::nullopt;
        return McpResult<void>{
            std::unexpected(self->TerminalErrorOrFallback())};
      });
}

void McpStdioClient::Stop(std::chrono::milliseconds grace) {
  peer_.MarkEnded();
  FailAllPending(
      peer_.Error(McpErrorKind::kTransportClosed, "MCP stdio client stopped"));
  if (server_op_ == 0 || server_exited_) {
    server_op_ = 0;
    return;
  }
  const pike::OpId op = server_op_;
  if (!stop_started_) {
    stop_started_ = true;
    (void)procs_.CloseStdin(op);
  }
  if (grace.count() <= 0) {
    (void)procs_.Cancel(op);
    server_op_ = 0;
    return;
  }
  if (!stop_timer_.Active()) {
    const auto weak = lifetime_.Weak();
    stop_timer_.ScheduleAfter(grace, [weak, op]() {
      McpStdioClient* self = weak.Get();
      if (self == nullptr) return;
      if (!self->server_exited_ && self->server_op_ == op) {
        (void)self->procs_.Cancel(op);
        self->server_op_ = 0;
      }
    });
  }
}

}  // namespace pike::tools
