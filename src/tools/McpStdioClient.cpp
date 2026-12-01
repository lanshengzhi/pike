#include "McpStdioClient.hpp"

#include "McpAsync.hpp"
#include "McpPeer.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include <pike/support/ProcDriver.hpp>

#include <algorithm>
#include <charconv>
#include "pike/support/StrFormat.hpp"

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
  const char* end = frame.id.data() + frame.id.size();
  const auto [ptr, ec] = std::from_chars(frame.id.data(), end, value);
  return (ec == std::errc{} && ptr == end) ? std::optional<std::int64_t>{value}
                                           : std::nullopt;
}

}  // namespace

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
    FailAllPending(
        peer.Error(McpErrorKind::kTransportClosed, "MCP stdio client stopped"));
    if (server_op != 0 && !server_exited) (void)procs.Cancel(server_op);
  }

  void ResolvePending(const std::shared_ptr<PendingRequest>& req,
                      McpResult<McpIncoming> result) {
    if (req->done) return;
    req->done = true;
    if (req->timer != 0) {
      (void)loop.CancelTimer(req->timer);
      req->timer = 0;
    }
    pending_requests.erase(req->id);
    pike::EventLoop& loop_ref = loop;
    const pike::OpId op = req->op;
    if (auto cb = std::move(req->on_complete)) cb(std::move(result));
    loop_ref.Complete(op);
  }

  pike::AsyncOp StartExchange(std::int64_t id, std::string_view method,
                              std::string_view frame,
                              std::chrono::milliseconds timeout,
                              McpExchangeCallback on_complete) {
    const pike::OpId op = loop.CreateOp();
    auto req = std::make_shared<PendingRequest>(PendingRequest{
        .id = id,
        .method = std::string{method},
        .op = op,
        .on_complete = std::move(on_complete),
    });
    const auto weak = lifetime.Weak();
    req->timer = loop.ScheduleTimerAfter(timeout, [weak, req, timeout]() {
      Impl* self = weak.Get();
      if (self == nullptr || req->done) return;
      req->timer = 0;
      self->abandoned_ids.insert(req->id);
      self->ResolvePending(
          req, std::unexpected(self->peer.Error(
                   McpErrorKind::kTimeout,
                   pike::StrCat({"request '", req->method, "' timed out after ",
                                 std::to_string(timeout.count()), "ms"}))));
    });
    pending_requests.emplace(id, req);
    if (!QueueOutbound(frame)) return pike::AsyncOp{.op = op};
    return pike::AsyncOp{
        .op = op,
        .cancel =
            [weak, req]() {
              Impl* self = weak.Get();
              if (self == nullptr || req->done) return;
              self->abandoned_ids.insert(req->id);
              self->ResolvePending(
                  req, std::unexpected(self->peer.Error(
                           McpErrorKind::kCancelled, "Operation aborted")));
            },
    };
  }

  McpExchange MakeExchange() {
    return [this](std::int64_t id, McpRequestKind, std::string_view method,
                  std::string_view frame, std::chrono::milliseconds timeout,
                  McpExchangeCallback cb) {
      return StartExchange(id, method, frame, timeout, std::move(cb));
    };
  }

  McpNotify MakeNotify() {
    return
        [this](std::string_view frame, McpNotifyCallback cb) -> pike::AsyncOp {
          (void)QueueOutbound(frame);
          if (cb) {
            if (peer.Ended()) {
              cb(std::unexpected(peer.TerminalError().value_or(peer.Error(
                  McpErrorKind::kTransportClosed, "client already failed"))));
            } else {
              cb({});
            }
          }
          return {};
        };
  }

  bool QueueOutbound(std::string_view frame) {
    if (!outbound.empty()) {
      FlushOutbound();
      if (peer.Ended()) return false;
    }
    const std::size_t scaled =
        config.max_frame_bytes > (kHardMaxOutboundBufferBytes / 2)
            ? kHardMaxOutboundBufferBytes
            : config.max_frame_bytes * 2;
    const std::size_t max_out = std::clamp<std::size_t>(
        scaled, kMinOutboundBufferBytes, kHardMaxOutboundBufferBytes);
    if (frame.size() >= max_out ||
        outbound.size() + frame.size() + 1 > max_out) {
      FailClient(peer.Error(McpErrorKind::kTransportClosed,
                            "MCP stdio outbound buffer exceeded limit"));
      return false;
    }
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
    for (const auto& req : to_fail) ResolvePending(req, std::unexpected(error));
  }

  McpProtocolError TerminalErrorOrFallback() const {
    return peer.TerminalError().value_or(peer.Error(
        McpErrorKind::kTransportClosed, "MCP stdio client terminated"));
  }

  void FailClient(McpProtocolError error) {
    const auto weak = lifetime.Weak();
    peer.Fail(std::move(error));
    FailAllPending(TerminalErrorOrFallback());
    if (weak.Alive() && server_op != 0 && !server_exited) {
      (void)procs.Cancel(server_op);
    }
  }

  void FlushOutbound() {
    if (server_op == 0) return;
    while (!outbound.empty()) {
      auto written = procs.WriteStdin(server_op, outbound);
      if (!written.has_value()) {
        std::string msg =
            written.error().code == pike::ErrorCode::kSubprocessFailed
                ? "failed to spawn MCP server '" + config.name +
                      "': " + written.error().message
                : "cannot write to server stdin: " + written.error().message;
        FailClient(peer.Error(McpErrorKind::kTransportClosed, std::move(msg)));
        return;
      }
      if (*written == 0) return;
      outbound.erase(0, *written);
    }
  }

  void OnStderr(std::string_view data) {
    if (data.empty()) return;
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
      const std::size_t keep = cap > data.size() ? (cap - data.size()) : 0U;
      if (keep == 0)
        stderr_buffer.clear();
      else if (stderr_buffer.size() > keep) {
        stderr_buffer.erase(0, stderr_buffer.size() - keep);
      }
    }
    stderr_buffer.append(data);
    std::size_t start = 0;
    for (std::size_t nl = stderr_buffer.find('\n'); nl != std::string::npos;
         nl = stderr_buffer.find('\n', start)) {
      std::size_t end =
          (nl > start && stderr_buffer[nl - 1] == '\r') ? nl - 1 : nl;
      std::string_view line =
          std::string_view{stderr_buffer}.substr(start, end - start);
      if (line.size() > cap) line = line.substr(line.size() - cap);
      stderr_lines.emplace_back(line);
      start = nl + 1;
    }
    if (start > 0) stderr_buffer.erase(0, start);
    if (stderr_buffer.size() > cap) {
      stderr_buffer.erase(0, stderr_buffer.size() - cap);
    }
    std::size_t total = stderr_buffer.size();
    for (const auto& l : stderr_lines) total += l.size() + 1;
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
    std::string msg = outcome.reason == ProcDriver::ExitReason::kSpawnFailed
                          ? "failed to spawn MCP server '" + config.name +
                                "': " + ExitDescription(outcome)
                          : ExitDescription(outcome);
    if (!stderr_lines.empty())
      msg += " (last stderr: " + stderr_lines.back() + ")";
    FailAllPending(peer.Error(McpErrorKind::kTransportClosed, std::move(msg)));
  }

  void OnFrame(McpIncoming frame) {
    if (peer.Ended()) return;
    if (frame.kind == McpIncoming::Kind::kNotification) return;
    if (frame.kind == McpIncoming::Kind::kRequest) {
      auto reply = EncodeMcpErrorResponse(
          frame.id_kind, frame.id, kMcpMethodNotFound,
          "method '" + frame.method + "' is not supported by this client");
      if (!reply.has_value()) {
        FailClient(peer.RejectIncoming(std::move(reply.error())));
      } else {
        (void)QueueOutbound(*reply);
      }
      return;
    }
    if (const auto id = ParseResponseId(frame); id.has_value()) {
      if (abandoned_ids.erase(*id) > 0) return;
      if (const auto it = pending_requests.find(*id);
          it != pending_requests.end()) {
        const auto req = it->second;
        auto matched = peer.MatchResponse(req->id, std::move(frame));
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
    if (pending_requests.empty()) return;
    auto matched =
        peer.MatchResponse(pending_requests.begin()->first, std::move(frame));
    if (!matched.has_value()) FailClient(std::move(matched.error()));
  }

  void OnStdout(std::string_view data) {
    if (peer.Ended()) return;
    const auto weak = lifetime.Weak();
    auto st = decoder.Feed(data, [weak](McpIncoming&& f) {
      if (Impl* s = weak.Get()) s->OnFrame(std::move(f));
    });
    if (weak.Alive() && !st.has_value()) {
      FailClient(peer.RejectIncoming(std::move(st.error())));
    }
  }

  static pike::Task<McpResult<void>> RunStart(pike::WeakHandle<Impl> owner) {
    Impl* self = owner.Get();
    if (self == nullptr) co_return McpResult<void>{};
    auto hs = co_await detail::AwaitOp<McpResult<void>>(
        [self](McpPeer::VoidCallback cb) {
          return self->peer.StartInitializeHandshake(
              self->loop, self->MakeExchange(), self->MakeNotify(),
              self->config.initialize_timeout, std::move(cb));
        });
    self = owner.Get();
    if (self == nullptr) co_return McpResult<void>{};
    if (!hs.has_value()) {
      self->FailClient(std::move(hs.error()));
      co_return std::unexpected(self->TerminalErrorOrFallback());
    }
    auto disc = co_await detail::AwaitOp<McpResult<void>>(
        [self](McpPeer::VoidCallback cb) {
          return self->peer.StartDiscoverTools(self->loop, self->MakeExchange(),
                                               self->config.request_timeout,
                                               std::move(cb));
        });
    self = owner.Get();
    if (self == nullptr) co_return McpResult<void>{};
    if (!disc.has_value()) {
      self->FailClient(std::move(disc.error()));
      co_return std::unexpected(self->TerminalErrorOrFallback());
    }
    co_return McpResult<void>{};
  }

  pike::AsyncOp Start(McpServerConfig new_config, StartCallback on_complete) {
    auto fail_now = [&](McpProtocolError err) {
      return detail::CompleteNow<McpResult<void>>(
          loop, on_complete, std::unexpected(std::move(err)));
    };
    if (server_op != 0 || peer.Running()) {
      return fail_now(peer.Error(McpErrorKind::kProtocolError,
                                 "MCP client is already started"));
    }
    if (!IsPortableMcpServerName(new_config.name)) {
      return fail_now(peer.Error(McpErrorKind::kProtocolError,
                                 "MCP server name '" + new_config.name +
                                     "' must match [A-Za-z0-9_-]{1,64}"));
    }
    if (new_config.argv.empty() || new_config.argv[0].empty()) {
      return fail_now(peer.Error(
          McpErrorKind::kTransportClosed,
          "MCP server '" + new_config.name + "' has an empty command"));
    }
    if (auto valid = ValidateMcpTimeouts(new_config.initialize_timeout,
                                         new_config.request_timeout);
        !valid.has_value()) {
      return fail_now(std::move(valid.error()));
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

    ProcDriver::SpawnConfig spawn;
    spawn.retain_output = false;
    spawn.stdin_pipe = true;
    if (!config.cwd.empty()) spawn.working_directory = config.cwd;
    spawn.env_set = config.env;
    auto spawned = procs.Spawn(
        config.argv, spawn,
        [this](ProcDriver::Stream s, std::string_view d) {
          if (s == ProcDriver::Stream::kStdout)
            OnStdout(d);
          else
            OnStderr(d);
        },
        [this](pike::OpId op_id, const ProcDriver::Outcome& o) {
          OnServerExit(op_id, o);
        });
    if (!spawned.has_value()) {
      return fail_now(peer.Error(McpErrorKind::kTransportClosed,
                                 "failed to spawn MCP server '" + config.name +
                                     "': " + spawned.error().message));
    }
    server_op = *spawned;
    peer.MarkRunning();

    if (const pike::Status w = procs.SetStdinWritableCallback(
            server_op, [this](pike::OpId) { FlushOutbound(); });
        !w.has_value()) {
      FailClient(
          peer.Error(McpErrorKind::kTransportClosed,
                     "cannot register the server stdin: " + w.error().message));
      return fail_now(TerminalErrorOrFallback());
    }

    const auto weak = lifetime.Weak();
    return detail::LaunchCancelableTask<McpResult<void>>(
        loop, RunStart(weak), std::move(on_complete),
        [weak]() -> std::optional<McpResult<void>> {
          Impl* self = weak.Get();
          if (self == nullptr) return std::nullopt;
          self->FailClient(
              self->peer.Error(McpErrorKind::kCancelled, "Operation aborted"));
          self = weak.Get();
          if (self == nullptr) return std::nullopt;
          return McpResult<void>{
              std::unexpected(self->TerminalErrorOrFallback())};
        });
  }

  void Stop(std::chrono::milliseconds grace) {
    peer.MarkEnded();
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
        if (self == nullptr) return;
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
