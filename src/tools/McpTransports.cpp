#include "McpInternal.hpp"

#include "pike/support/PipeFramer.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/ScopedLoopTimer.hpp"
#include "pike/support/SseParser.hpp"
#include "pike/support/StrFormat.hpp"
#include "pike/support/StringUtils.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pike::tools {
namespace {

constexpr std::size_t kMinOutboundBufferBytes = std::size_t{4} << 20;
constexpr std::size_t kHardMaxOutboundBufferBytes = std::size_t{16} << 20;
constexpr std::size_t kHardMaxStderrBytes = std::size_t{1} << 20;
constexpr std::string_view kProtocolVersionHeader = "MCP-Protocol-Version";
constexpr std::string_view kSessionHeader = "Mcp-Session-Id";
constexpr std::size_t kHardMaxHttpResponseBytes = std::size_t{32} << 20;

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

std::string BodySnippet(std::string_view body) {
  constexpr std::size_t kLimit = 512;
  return body.size() <= kLimit ? std::string{body}
                               : (std::string{body.substr(0, kLimit)} + "...");
}

McpProtocolError TransportCancelledError() {
  return {.kind = McpErrorKind::kCancelled, .message = "Operation aborted"};
}

McpProtocolError MapHttpTransportError(const McpPeer& peer,
                                       const pike::Error& error) {
  McpErrorKind kind = McpErrorKind::kProtocolError;
  if (error.code == pike::ErrorCode::kCancelled) {
    kind = McpErrorKind::kCancelled;
  } else if (error.code == pike::ErrorCode::kTimeout) {
    kind = McpErrorKind::kTimeout;
  } else if (error.code == pike::ErrorCode::kNetworkError ||
             error.code == pike::ErrorCode::kIoError) {
    kind = McpErrorKind::kTransportClosed;
  }
  return peer.Error(kind, error.message);
}

// ---- Stdio Transport -------------------------------------------------------

class McpStdioClient final : public McpToolSource {
 public:
  explicit McpStdioClient(pike::EventLoop& loop)
      : McpToolSource(loop, McpViolationPolicy::kEnd),
        procs_(loop),
        stop_timer_(loop) {}
  McpStdioClient(const McpStdioClient&) = delete;
  McpStdioClient& operator=(const McpStdioClient&) = delete;
  McpStdioClient(McpStdioClient&&) = delete;
  McpStdioClient& operator=(McpStdioClient&&) = delete;

  ~McpStdioClient() override {
    lifetime_.Invalidate();
    stop_timer_.Cancel();
    peer_.MarkEnded();
    FailAllPending(peer_.Error(McpErrorKind::kTransportClosed,
                               "MCP stdio client stopped"));
    if (server_op_ != 0 && !server_exited_) (void)procs_.Cancel(server_op_);
  }

  pike::AsyncOp Start(
      McpServerConfig new_config,
      std::move_only_function<void(McpResult<void>)> on_complete) {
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
    request_timeout_ = config_.request_timeout;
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

    ProcDriver::SpawnConfig spawn{
        .retain_output = false,
        .stdin_pipe = true,
        .working_directory = config_.cwd.empty()
                                 ? std::nullopt
                                 : std::optional<std::string>{config_.cwd},
        .env_set = config_.env};
    auto spawned = procs_.Spawn(
        config_.argv, spawn,
        [this](ProcDriver::Stream s, std::string_view d) {
          if (s == ProcDriver::Stream::kStdout)
            OnStdout(d);
          else
            OnStderr(d);
        },
        [this](pike::OpId, const ProcDriver::Outcome& o) { OnServerExit(o); });
    if (!spawned.has_value()) {
      return fail_now(peer_.Error(McpErrorKind::kTransportClosed,
                                  "failed to spawn MCP server '" +
                                      config_.name +
                                      "': " + spawned.error().message));
    }
    server_op_ = *spawned;
    if (const pike::Status w = procs_.SetStdinWritableCallback(
            server_op_, [this](pike::OpId) { FlushOutbound(); });
        !w.has_value()) {
      FailClient(peer_.Error(
          McpErrorKind::kTransportClosed,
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
          return self == nullptr
                     ? std::nullopt
                     : std::optional<McpResult<void>>{
                           std::unexpected(self->TerminalErrorOrFallback())};
        });
  }

  void Stop() override {
    peer_.MarkEnded();
    FailAllPending(peer_.Error(McpErrorKind::kTransportClosed,
                               "MCP stdio client stopped"));
    if (server_op_ == 0 || server_exited_) {
      server_op_ = 0;
      return;
    }
    const pike::OpId op = server_op_;
    if (!stop_started_) {
      stop_started_ = true;
      (void)procs_.CloseStdin(op);
    }
    if (!stop_timer_.Active()) {
      const auto weak = lifetime_.Weak();
      stop_timer_.ScheduleAfter(std::chrono::milliseconds{200}, [weak, op]() {
        if (McpStdioClient* self = weak.Get(); self != nullptr &&
                                               !self->server_exited_ &&
                                               self->server_op_ == op) {
          (void)self->procs_.Cancel(op);
          self->server_op_ = 0;
        }
      });
    }
  }

 private:
  struct PendingRequest {
    std::int64_t id{0};
    std::string method{};
    pike::OpId op{0};
    pike::ScopedLoopTimer timer{};
    McpExchangeCallback on_complete{};
    bool done{false};
  };

  void ResolvePending(const std::shared_ptr<PendingRequest>& req,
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

  McpExchange MakeExchange() override {
    return [this](std::int64_t id, McpRequestKind, std::string_view method,
                  std::string_view frame, std::chrono::milliseconds timeout,
                  McpExchangeCallback on_complete) -> pike::AsyncOp {
      const pike::OpId op = loop_.CreateOp();
      auto req = std::make_shared<PendingRequest>(PendingRequest{
          id, std::string{method}, op, pike::ScopedLoopTimer{loop_},
          std::move(on_complete), false});
      const auto weak = lifetime_.Weak();
      req->timer.ScheduleAfter(timeout, [weak, req, timeout]() {
        if (McpStdioClient* self = weak.Get(); self != nullptr && !req->done) {
          self->abandoned_ids_.insert(req->id);
          self->ResolvePending(
              req,
              std::unexpected(self->peer_.Error(
                  McpErrorKind::kTimeout,
                  pike::StrCat({"request '", req->method, "' timed out after ",
                                std::to_string(timeout.count()), "ms"}))));
        }
      });
      pending_requests_.emplace(id, req);
      if (!QueueOutbound(frame)) return pike::AsyncOp{.op = op};
      return pike::AsyncOp{
          .op = op,
          .cancel =
              [weak, req]() {
                if (McpStdioClient* self = weak.Get();
                    self != nullptr && !req->done) {
                  self->abandoned_ids_.insert(req->id);
                  self->ResolvePending(
                      req, std::unexpected(self->peer_.Error(
                               McpErrorKind::kCancelled, "Operation aborted")));
                }
              },
      };
    };
  }

  McpNotify MakeNotify() {
    return
        [this](std::string_view frame, McpNotifyCallback cb) -> pike::AsyncOp {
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

  void FlushOutbound() {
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

  bool QueueOutbound(std::string_view frame) {
    if (framer_.HasPendingWrite()) {
      FlushOutbound();
      if (peer_.Ended()) return false;
    }
    if (!framer_.EnqueueLine(frame).has_value()) {
      FailClient(peer_.Error(McpErrorKind::kTransportClosed,
                             "MCP stdio outbound buffer exceeded limit"));
      return false;
    }
    FlushOutbound();
    return !peer_.Ended();
  }

  void FailAllPending(const McpProtocolError& error) {
    std::vector<std::shared_ptr<PendingRequest>> to_fail;
    to_fail.reserve(pending_requests_.size());
    for (auto& [id, req] : pending_requests_) to_fail.push_back(req);
    for (const auto& req : to_fail) ResolvePending(req, std::unexpected(error));
  }

  McpProtocolError TerminalErrorOrFallback() const {
    return peer_.TerminalError().value_or(peer_.Error(
        McpErrorKind::kTransportClosed, "MCP stdio client terminated"));
  }

  void FailClient(McpProtocolError error) {
    const auto weak = lifetime_.Weak();
    peer_.Fail(std::move(error));
    FailAllPending(TerminalErrorOrFallback());
    if (weak.Alive() && server_op_ != 0 && !server_exited_) {
      (void)procs_.Cancel(server_op_);
    }
  }

  void OnStderr(std::string_view data) {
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
      if (keep == 0)
        stderr_buffer_.clear();
      else if (stderr_buffer_.size() > keep) {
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

  void OnServerExit(const ProcDriver::Outcome& outcome) {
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

  void OnFrame(McpIncoming frame) {
    if (peer_.Ended() || frame.kind == McpIncoming::Kind::kNotification) return;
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
        if (!matched.has_value() &&
            matched.error().kind != McpErrorKind::kRemoteError) {
          FailClient(std::move(matched.error()));
        } else {
          ResolvePending(req, std::move(matched));
        }
        return;
      }
    }
    if (pending_requests_.empty()) return;
    auto matched =
        peer_.MatchResponse(pending_requests_.begin()->first, std::move(frame));
    if (!matched.has_value()) FailClient(std::move(matched.error()));
  }

  void OnStdout(std::string_view data) {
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
          return (!weak.Alive() || self->peer_.Ended())
                     ? Fail(ErrorCode::kCancelled, "client stopped")
                     : Ok();
        });
    if (!weak.Alive() || peer_.Ended() || st.has_value()) return;
    FailClient(peer_.RejectIncoming(
        decode_error.has_value()
            ? std::move(*decode_error)
            : peer_.Error(McpErrorKind::kProtocolError, st.error().message)));
  }

  static pike::Task<McpResult<void>> RunStart(
      pike::WeakHandle<McpStdioClient> owner) {
    McpStdioClient* self = owner.Get();
    if (self == nullptr) co_return std::unexpected(TransportCancelledError());
    auto res = co_await McpPeer::InitializeAndDiscover(
        self->peer_.Weak(), self->MakeExchange(), self->MakeNotify(),
        self->config_.initialize_timeout, self->config_.request_timeout);
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(TransportCancelledError());
    if (!res.has_value()) {
      self->FailClient(std::move(res.error()));
      co_return std::unexpected(self->TerminalErrorOrFallback());
    }
    co_return McpResult<void>{};
  }

  ProcDriver procs_;
  McpServerConfig config_{};
  std::vector<std::string> stderr_lines_{};
  std::string stderr_buffer_{};
  pike::PipeFramer framer_{};
  pike::OpId server_op_{0};
  pike::ScopedLoopTimer stop_timer_;
  bool stop_started_{false};
  bool server_exited_{false};
  std::unordered_map<std::int64_t, std::shared_ptr<PendingRequest>>
      pending_requests_{};
  std::unordered_set<std::int64_t> abandoned_ids_{};
  pike::LifetimeOwner<McpStdioClient> lifetime_{this};
};

// ---- Streamable HTTP Transport ---------------------------------------------

class McpHttpClient final : public McpToolSource {
 public:
  McpHttpClient(pike::EventLoop& loop, pike::HttpClient& transport,
                McpOAuthSession::AuthorizationPresenter presenter,
                McpAuthRefreshCallback on_auth_refresh = {},
                McpHeadersUpdatedCallback on_headers_updated = {})
      : McpToolSource(loop, McpViolationPolicy::kTolerate),
        transport_(transport),
        presenter_(std::move(presenter)),
        auth_refresh_(std::move(on_auth_refresh)),
        on_headers_updated_(std::move(on_headers_updated)) {}
  McpHttpClient(const McpHttpClient&) = delete;
  McpHttpClient& operator=(const McpHttpClient&) = delete;
  McpHttpClient(McpHttpClient&&) = delete;
  McpHttpClient& operator=(McpHttpClient&&) = delete;

  ~McpHttpClient() override {
    Stop();
    lifetime_.Invalidate();
  }

  pike::AsyncOp Start(
      McpHttpServerConfig cfg,
      std::move_only_function<void(McpResult<void>)> on_complete) {
    auto fail_now = [&](McpProtocolError err) {
      return detail::CompleteNow<McpResult<void>>(
          loop_, on_complete, std::unexpected(std::move(err)));
    };
    if (peer_.Running()) {
      return fail_now(peer_.Error(McpErrorKind::kProtocolError,
                                  "MCP client is already started"));
    }
    if (!IsPortableMcpServerName(cfg.name)) {
      return fail_now(peer_.Error(
          McpErrorKind::kProtocolError,
          "MCP server name '" + cfg.name + "' must match [A-Za-z0-9_-]{1,64}"));
    }
    if (cfg.url.empty() ||
        (!cfg.url.starts_with("http://") && !cfg.url.starts_with("https://"))) {
      return fail_now(peer_.Error(McpErrorKind::kProtocolError,
                                  "MCP HTTP server '" + cfg.name +
                                      "' needs an http:// or https:// url"));
    }
    if (auto v =
            ValidateMcpTimeouts(cfg.initialize_timeout, cfg.request_timeout);
        !v.has_value()) {
      return fail_now(std::move(v.error()));
    }
    if (cfg.max_response_bytes == 0) {
      return fail_now(peer_.Error(McpErrorKind::kProtocolError,
                                  "max_response_bytes must be positive"));
    }
    config_ = std::move(cfg);
    request_timeout_ = config_.request_timeout;
    peer_.Reset(config_.name, McpViolationPolicy::kTolerate);
    session_id_.clear();
    oauth_session_.reset();
    initialized_ = false;

    const auto weak = lifetime_.Weak();
    return detail::LaunchCancelableTask<McpResult<void>>(
        loop_, RunStart(weak), std::move(on_complete),
        [weak]() -> std::optional<McpResult<void>> {
          McpHttpClient* s = weak.Get();
          if (s == nullptr) return std::nullopt;
          McpProtocolError err =
              s->peer_.Error(McpErrorKind::kCancelled, "Operation aborted");
          s->FailClient(err);
          return McpResult<void>{std::unexpected(std::move(err))};
        });
  }

  void Stop() override {
    if (!session_id_.empty()) DeleteSession();
    session_id_.clear();
    peer_.MarkEnded();
    initialized_ = false;
  }

 private:
  std::vector<pike::HttpHeader> BuildHeaders(
      bool is_post, bool with_session, bool with_protocol_version,
      std::string_view auth_header) const {
    std::vector<pike::HttpHeader> headers;
    headers.reserve(6 + config_.headers.size());
    for (const auto& [name, value] : config_.headers) {
      if (name.empty()) continue;
      if ((is_post && (pike::EqualsIgnoreCaseAscii(name, "Content-Type") ||
                       pike::EqualsIgnoreCaseAscii(name, "Accept"))) ||
          pike::EqualsIgnoreCaseAscii(name, kSessionHeader) ||
          pike::EqualsIgnoreCaseAscii(name, kProtocolVersionHeader) ||
          (!auth_header.empty() &&
           pike::EqualsIgnoreCaseAscii(name, "Authorization"))) {
        continue;
      }
      headers.push_back({name, value});
    }
    if (is_post) {
      headers.push_back({"Content-Type", "application/json"});
      headers.push_back({"Accept", "application/json, text/event-stream"});
    }
    if (with_session && !session_id_.empty()) {
      headers.push_back({std::string{kSessionHeader}, session_id_});
    }
    if (with_protocol_version) {
      headers.push_back({std::string{kProtocolVersionHeader},
                         std::string{kMcpProtocolVersion}});
    }
    if (!auth_header.empty()) {
      headers.push_back({"Authorization", std::string{auth_header}});
    }
    return headers;
  }

  static pike::Task<McpResult<pike::HttpResponse>> PostWithAuthRetry(
      pike::WeakHandle<McpHttpClient> owner, std::string body,
      std::chrono::milliseconds timeout, bool with_session,
      bool with_protocol_version) {
    bool auth_retried = false;
    for (;;) {
      McpHttpClient* self = owner.Get();
      if (self == nullptr) co_return std::unexpected(TransportCancelledError());
      std::string auth;
      if (self->oauth_session_ != nullptr) {
        auto header = co_await pike::AwaitAsyncOp<McpResult<std::string>>(
            [self](McpOAuthSession::BearerCallback cb) {
              return self->oauth_session_->StartPrepareBearerHeader(
                  std::move(cb));
            });
        self = owner.Get();
        if (self == nullptr)
          co_return std::unexpected(TransportCancelledError());
        if (!header.has_value()) {
          co_return std::unexpected(std::move(header.error()));
        }
        auth = std::move(*header);
      }
      const std::size_t max_bytes = std::min<std::size_t>(
          self->config_.max_response_bytes, kHardMaxHttpResponseBytes);
      pike::HttpRequest req{
          .method = "POST",
          .url = self->config_.url,
          .headers = self->BuildHeaders(true, with_session,
                                        with_protocol_version, auth),
          .body = body,
          .connect_timeout = timeout,
          .total_timeout = timeout,
      };
      auto resp = co_await pike::AwaitAsyncOp<Result<pike::HttpResponse>>(
          [self, owner, req = std::move(req), max_bytes](auto cb) mutable {
            return detail::StartBufferedHttp(self->transport_, owner,
                                             std::move(req), max_bytes,
                                             std::move(cb));
          });
      self = owner.Get();
      if (self == nullptr) co_return std::unexpected(TransportCancelledError());
      if (!resp.has_value()) {
        co_return std::unexpected(
            MapHttpTransportError(self->peer_, resp.error()));
      }
      if (resp->http_status != 401 && resp->http_status != 403) {
        co_return std::move(*resp);
      }
      const long failed_status = resp->http_status;
      if (self->oauth_session_ == nullptr) {
        if (!self->auth_refresh_) {
          McpProtocolError err =
              self->peer_.Error(McpErrorKind::kAuthRequired,
                                "MCP server requires authorization (HTTP " +
                                    std::to_string(failed_status) + ")");
          err.http_status = failed_status;
          co_return std::unexpected(std::move(err));
        }
        if (auth_retried) {
          McpProtocolError err = self->peer_.Error(
              McpErrorKind::kAuthRequired,
              "MCP server rejected refreshed credentials (HTTP " +
                  std::to_string(failed_status) + ")");
          err.http_status = failed_status;
          co_return std::unexpected(std::move(err));
        }
        auth_retried = true;
        auto refresh_cb = self->auth_refresh_;
        const McpAuthRefreshRequest refresh_req{
            .server_name = self->config_.name,
            .http_status = failed_status,
        };
        auto refreshed =
            co_await pike::AwaitAsyncOp<Result<McpAuthRefreshResponse>>(
                [cb = std::move(refresh_cb), req = refresh_req](
                    auto done) mutable { return cb(req, std::move(done)); });
        self = owner.Get();
        if (self == nullptr)
          co_return std::unexpected(TransportCancelledError());
        if (!refreshed.has_value()) {
          if (refreshed.error().code == ErrorCode::kCancelled) {
            co_return std::unexpected(self->peer_.Error(
                McpErrorKind::kCancelled, "Operation aborted"));
          }
          McpProtocolError err = self->peer_.Error(McpErrorKind::kAuthRequired,
                                                   refreshed.error().message);
          err.http_status = failed_status;
          co_return std::unexpected(std::move(err));
        }
        if (!refreshed->refreshed) {
          McpProtocolError err =
              self->peer_.Error(McpErrorKind::kAuthRequired,
                                !refreshed->error_message.empty()
                                    ? refreshed->error_message
                                    : "MCP server requires authentication");
          err.http_status = failed_status;
          co_return std::unexpected(std::move(err));
        }
        self->config_.headers = refreshed->headers;
        if (auto on_hdrs = self->on_headers_updated_) {
          on_hdrs(refreshed->headers);
        }
        self = owner.Get();
        if (self == nullptr)
          co_return std::unexpected(TransportCancelledError());
        continue;
      }
      if (auth_retried) {
        co_return std::unexpected(self->oauth_session_->AuthRequiredError(
            "MCP server rejected the access token after re-authentication"));
      }
      auth_retried = true;
      auto rec = co_await pike::AwaitAsyncOp<McpResult<void>>(
          [self](McpOAuthSession::RecoverCallback cb) {
            return self->oauth_session_->StartRecoverFromUnauthorized(
                std::move(cb));
          });
      if (!rec.has_value()) co_return std::unexpected(std::move(rec.error()));
    }
  }

  McpResult<McpIncoming> DecodeReply(const pike::HttpResponse& response,
                                     std::int64_t request_id,
                                     std::string_view method) {
    if (response.http_status == 202) {
      return std::unexpected(
          peer_.Error(McpErrorKind::kProtocolError,
                      "server accepted '" + std::string{method} +
                          "' with HTTP 202 but returned no JSON-RPC response"));
    }
    if (response.http_status < 200 || response.http_status >= 300) {
      McpProtocolError err = peer_.Error(
          McpErrorKind::kHttpError,
          "MCP request '" + std::string{method} + "' returned HTTP " +
              std::to_string(response.http_status) +
              (response.body.empty() ? "" : ": " + BodySnippet(response.body)));
      err.http_status = response.http_status;
      return std::unexpected(std::move(err));
    }
    const std::size_t max_bytes = std::min<std::size_t>(
        config_.max_response_bytes, kHardMaxHttpResponseBytes);
    if (response.truncated || response.body.size() > max_bytes) {
      return std::unexpected(peer_.Error(
          McpErrorKind::kProtocolError,
          "MCP response exceeded " + std::to_string(max_bytes) + " bytes"));
    }
    std::optional<McpIncoming> matched;
    const auto ct = pike::FindHttpHeader(response.headers, "content-type");
    if (ct.has_value() &&
        ct->find("text/event-stream") != std::string_view::npos) {
      const std::string expected_id = std::to_string(request_id);
      pike::SseParser parser{
          [&](const pike::SseParser::Event& ev) {
            if (matched.has_value() || ev.data.empty()) return;
            if (auto f = DecodeMcpFrame(ev.data);
                f.has_value() && f->kind == McpIncoming::Kind::kResponse &&
                f->id_kind != McpIdKind::kNone && f->id == expected_id) {
              matched = std::move(*f);
            }
          },
          max_bytes};
      if ((!parser.Feed(response.body) || !parser.Complete()) &&
          !matched.has_value()) {
        return std::unexpected(peer_.Error(
            McpErrorKind::kProtocolError,
            "MCP SSE event exceeded " + std::to_string(max_bytes) + " bytes"));
      }
    } else {
      auto frame = DecodeMcpFrame(response.body);
      if (!frame.has_value()) {
        return std::unexpected(peer_.RejectIncoming(std::move(frame.error())));
      }
      matched = std::move(*frame);
    }
    if (!matched.has_value()) {
      return std::unexpected(
          peer_.Error(McpErrorKind::kProtocolError,
                      "MCP response to '" + std::string{method} +
                          "' contained no matching JSON-RPC response"));
    }
    if (matched->kind != McpIncoming::Kind::kResponse) {
      return std::unexpected(
          peer_.Error(McpErrorKind::kProtocolError,
                      "MCP '" + std::string{method} +
                          "' reply is not a JSON-RPC response"));
    }
    return peer_.MatchResponse(request_id, std::move(*matched));
  }

  static pike::Task<McpResult<McpIncoming>> RunExchange(
      pike::WeakHandle<McpHttpClient> owner, std::int64_t id, bool is_init,
      std::string method, std::string frame,
      std::chrono::milliseconds timeout) {
    bool session_retried = false;
    for (;;) {
      McpHttpClient* self = owner.Get();
      if (self == nullptr) co_return std::unexpected(TransportCancelledError());
      auto resp = co_await PostWithAuthRetry(owner, frame, timeout, !is_init,
                                             self->initialized_);
      self = owner.Get();
      if (self == nullptr) co_return std::unexpected(TransportCancelledError());
      if (!resp.has_value()) co_return std::unexpected(std::move(resp.error()));
      if (resp->http_status == 404 && !self->session_id_.empty() && !is_init &&
          !session_retried) {
        session_retried = true;
        self->session_id_.clear();
        self->initialized_ = false;
        auto reinit = co_await McpPeer::InitializeHandshake(
            self->peer_.Weak(), self->MakeExchange(), self->MakeNotify(),
            self->config_.initialize_timeout);
        if (!reinit.has_value()) {
          co_return std::unexpected(std::move(reinit.error()));
        }
        continue;
      }
      auto decoded = self->DecodeReply(*resp, id, method);
      if (!decoded.has_value()) {
        co_return std::unexpected(std::move(decoded.error()));
      }
      if (is_init) {
        const auto sid = pike::FindHttpHeader(resp->headers, kSessionHeader);
        self->session_id_ = sid.has_value() ? std::string{*sid} : std::string{};
        self->initialized_ = true;
      }
      co_return std::move(*decoded);
    }
  }

  template <typename T>
  auto CancelIfAlive(pike::WeakHandle<McpHttpClient> weak) {
    return [weak = std::move(weak)]() -> std::optional<McpResult<T>> {
      McpHttpClient* s = weak.Get();
      return s == nullptr
                 ? std::nullopt
                 : std::optional<McpResult<T>>{std::unexpected(s->peer_.Error(
                       McpErrorKind::kCancelled, "Operation aborted"))};
    };
  }

  McpExchange MakeExchange() override {
    return [this](std::int64_t id, McpRequestKind kind, std::string_view method,
                  std::string_view frame, std::chrono::milliseconds timeout,
                  McpExchangeCallback on_complete) {
      const auto weak = lifetime_.Weak();
      return detail::LaunchCancelableTask<McpResult<McpIncoming>>(
          loop_,
          RunExchange(weak, id, kind == McpRequestKind::kInitialize,
                      std::string{method}, std::string{frame}, timeout),
          std::move(on_complete), CancelIfAlive<McpIncoming>(weak));
    };
  }

  static pike::Task<McpResult<void>> RunNotify(
      pike::WeakHandle<McpHttpClient> owner, std::string frame) {
    McpHttpClient* self = owner.Get();
    if (self == nullptr) co_return std::unexpected(TransportCancelledError());
    auto resp = co_await PostWithAuthRetry(
        owner, std::move(frame), self->config_.request_timeout, true, true);
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(TransportCancelledError());
    if (!resp.has_value()) co_return std::unexpected(std::move(resp.error()));
    if (resp->http_status == 200 || resp->http_status == 202 ||
        resp->http_status == 204) {
      co_return McpResult<void>{};
    }
    McpProtocolError err = self->peer_.Error(
        McpErrorKind::kHttpError,
        "notifications/initialized returned HTTP " +
            std::to_string(resp->http_status) +
            (resp->body.empty() ? "" : ": " + BodySnippet(resp->body)));
    err.http_status = resp->http_status;
    co_return std::unexpected(std::move(err));
  }

  McpNotify MakeNotify() {
    return [this](std::string_view frame, McpNotifyCallback on_complete) {
      const auto weak = lifetime_.Weak();
      return detail::LaunchCancelableTask<McpResult<void>>(
          loop_, RunNotify(weak, std::string{frame}), std::move(on_complete),
          CancelIfAlive<void>(weak));
    };
  }

  void DeleteSession() {
    if (session_id_.empty()) return;
    const std::string auth =
        oauth_session_ != nullptr ? oauth_session_->CurrentBearerHeader() : "";
    const auto timeout =
        std::min(config_.request_timeout, std::chrono::milliseconds{5000});
    (void)transport_.Start(
        pike::HttpRequest{.method = "DELETE",
                          .url = config_.url,
                          .headers = BuildHeaders(false, true, true, auth),
                          .connect_timeout = timeout,
                          .total_timeout = timeout},
        {});
  }

  void FailClient(McpProtocolError error) {
    if (!session_id_.empty()) DeleteSession();
    peer_.Fail(std::move(error));
    initialized_ = false;
    session_id_.clear();
  }

  static pike::Task<McpResult<void>> RunStart(
      pike::WeakHandle<McpHttpClient> owner) {
    McpHttpClient* self = owner.Get();
    if (self == nullptr) co_return std::unexpected(TransportCancelledError());
    if (self->config_.oauth.has_value()) {
      auto opened = co_await pike::AwaitAsyncOp<
          McpResult<std::unique_ptr<McpOAuthSession>>>(
          [self](McpOAuthSession::OpenCallback cb) {
            return McpOAuthSession::StartOpen(
                self->loop_, self->config_.name, self->config_.url,
                *self->config_.oauth, std::move(cb),
                self->config_.credential_store_path, self->presenter_);
          });
      self = owner.Get();
      if (self == nullptr) co_return std::unexpected(TransportCancelledError());
      if (!opened.has_value()) {
        co_return std::unexpected(std::move(opened.error()));
      }
      self->oauth_session_ = std::move(*opened);
    }
    auto res = co_await McpPeer::InitializeAndDiscover(
        self->peer_.Weak(), self->MakeExchange(), self->MakeNotify(),
        self->config_.initialize_timeout, self->config_.request_timeout);
    self = owner.Get();
    if (self == nullptr) co_return std::unexpected(TransportCancelledError());
    if (!res.has_value()) {
      McpProtocolError err = std::move(res.error());
      self->FailClient(err);
      co_return std::unexpected(std::move(err));
    }
    co_return McpResult<void>{};
  }

  pike::HttpClient& transport_;
  McpOAuthSession::AuthorizationPresenter presenter_{};
  McpAuthRefreshCallback auth_refresh_{};
  McpHeadersUpdatedCallback on_headers_updated_{};
  McpHttpServerConfig config_{};
  std::unique_ptr<McpOAuthSession> oauth_session_{};
  std::string session_id_{};
  bool initialized_{false};
  pike::LifetimeOwner<McpHttpClient> lifetime_{this};
};

}  // namespace

StartedMcpClient StartMcpStdioClient(
    pike::EventLoop& loop, McpServerConfig config,
    std::move_only_function<void(McpResult<void>)> on_complete) {
  auto client = std::make_unique<McpStdioClient>(loop);
  pike::AsyncOp op = client->Start(std::move(config), std::move(on_complete));
  return {.client = std::move(client), .op = std::move(op)};
}

StartedMcpClient StartMcpHttpClient(
    pike::EventLoop& loop, pike::HttpClient& transport,
    McpHttpServerConfig config,
    McpOAuthSession::AuthorizationPresenter presenter,
    std::move_only_function<void(McpResult<void>)> on_complete,
    McpAuthRefreshCallback on_auth_refresh,
    McpHeadersUpdatedCallback on_headers_updated) {
  auto client = std::make_unique<McpHttpClient>(
      loop, transport, std::move(presenter), std::move(on_auth_refresh),
      std::move(on_headers_updated));
  pike::AsyncOp op = client->Start(std::move(config), std::move(on_complete));
  return {.client = std::move(client), .op = std::move(op)};
}

}  // namespace pike::tools
