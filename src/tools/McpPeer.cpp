#include "McpPeer.hpp"

#include "McpAsync.hpp"

#include <algorithm>
#include <utility>

namespace pike::tools {

namespace {

template <typename T, typename ParseFn>
pike::AsyncOp StartParsedCall(
    McpPeer& peer, std::string_view method, std::string_view params,
    std::chrono::milliseconds timeout, const McpExchange& exchange,
    std::function<pike::AsyncOp(std::string_view, std::string_view,
                                McpRequestKind, std::chrono::milliseconds,
                                const McpExchange&, McpExchangeCallback)>
        start_req,
    ParseFn&& parse, std::move_only_function<void(McpResult<T>)> on_complete) {
  return start_req(
      method, params, McpRequestKind::kNormal, timeout, exchange,
      [&peer, parse = std::forward<ParseFn>(parse),
       cb = std::move(on_complete)](McpResult<McpIncoming> reply) mutable {
        if (!cb) return;
        if (!reply.has_value()) {
          cb(std::unexpected(std::move(reply.error())));
          return;
        }
        auto parsed = parse(reply->result_json);
        if (!parsed.has_value()) {
          McpProtocolError err = std::move(parsed.error());
          if (err.server.empty()) err.server = peer.ServerName();
          cb(std::unexpected(std::move(err)));
          return;
        }
        cb(std::move(*parsed));
      });
}

}  // namespace

bool IsPortableMcpServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) return false;
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

McpResult<void> ValidateMcpTimeouts(
    std::chrono::milliseconds initialize_timeout,
    std::chrono::milliseconds request_timeout) {
  if (initialize_timeout.count() <= 0 || request_timeout.count() <= 0) {
    return std::unexpected(
        McpProtocolError{.kind = McpErrorKind::kProtocolError,
                         .message = "MCP server timeouts must be positive"});
  }
  return {};
}

McpPeer::McpPeer(std::string server_name, McpViolationPolicy policy)
    : server_name_(std::move(server_name)), policy_(policy) {}

const std::string& McpPeer::ServerName() const noexcept { return server_name_; }
bool McpPeer::Running() const noexcept { return running_; }
bool McpPeer::Ended() const noexcept { return ended_; }
const McpServerInfo& McpPeer::Info() const noexcept { return info_; }
const std::vector<McpToolDescriptor>& McpPeer::Tools() const noexcept {
  return tools_;
}
const std::optional<McpProtocolError>& McpPeer::TerminalError() const noexcept {
  return terminal_error_;
}

void McpPeer::MarkRunning() {
  running_ = true;
  ended_ = false;
}

void McpPeer::MarkEnded() {
  running_ = false;
  ended_ = true;
}

void McpPeer::Fail(McpProtocolError error) {
  if (!terminal_error_.has_value()) terminal_error_ = std::move(error);
  running_ = false;
  ended_ = true;
}

McpProtocolError McpPeer::Error(McpErrorKind kind, std::string message) const {
  return McpProtocolError{
      .kind = kind, .message = std::move(message), .server = server_name_};
}

McpProtocolError McpPeer::Attribute(McpProtocolError error) const {
  if (error.server.empty()) error.server = server_name_;
  return error;
}

McpProtocolError McpPeer::RejectIncoming(McpProtocolError error) {
  error = Attribute(std::move(error));
  if (policy_ == McpViolationPolicy::kEnd) Fail(error);
  return error;
}

McpResult<McpIncoming> McpPeer::MatchResponse(std::int64_t pending_id,
                                              McpIncoming frame) {
  if (frame.id_kind == McpIdKind::kNone) {
    return std::unexpected(RejectIncoming(
        Error(McpErrorKind::kProtocolError,
              "response has a null id, so it names no pending request")));
  }
  const std::string expected_id = std::to_string(pending_id);
  if (frame.id != expected_id) {
    return std::unexpected(RejectIncoming(Error(
        McpErrorKind::kProtocolError,
        "response id '" + frame.id +
            "' does not match the pending request id '" + expected_id + "'")));
  }
  if (frame.has_error) {
    McpProtocolError err =
        Error(McpErrorKind::kRemoteError, std::move(frame.error_message));
    err.json_rpc_code = frame.error_code;
    err.json_rpc_data = std::move(frame.error_data_json);
    return std::unexpected(std::move(err));
  }
  return frame;
}

pike::AsyncOp McpPeer::StartRequest(std::string_view method,
                                    std::string_view params,
                                    McpRequestKind kind,
                                    std::chrono::milliseconds timeout,
                                    const McpExchange& exchange,
                                    McpExchangeCallback on_complete) {
  if (ended_) {
    if (on_complete) {
      on_complete(std::unexpected(terminal_error_.value_or(
          Error(McpErrorKind::kTransportClosed, "client already failed"))));
    }
    return {};
  }
  if (!running_ && kind != McpRequestKind::kInitialize) {
    if (on_complete) {
      on_complete(std::unexpected(
          Error(McpErrorKind::kTransportClosed, "server is not running")));
    }
    return {};
  }
  const std::int64_t id = next_id_++;
  auto frame = EncodeMcpRequest(id, method, params);
  if (!frame.has_value()) {
    if (on_complete) {
      on_complete(std::unexpected(Attribute(std::move(frame.error()))));
    }
    return {};
  }
  return exchange(id, kind, method, *frame, timeout,
                  [this, cb = std::move(on_complete)](
                      McpResult<McpIncoming> reply) mutable {
                    if (!cb) return;
                    if (!reply.has_value()) {
                      cb(std::unexpected(Attribute(std::move(reply.error()))));
                      return;
                    }
                    cb(std::move(reply));
                  });
}

pike::AsyncOp McpPeer::StartInitializeHandshake(
    pike::EventLoop& loop, McpExchange exchange, McpNotify notify,
    std::chrono::milliseconds initialize_timeout, VoidCallback on_complete) {
  auto run =
      [](McpPeer* peer, McpExchange ex, McpNotify nf,
         std::chrono::milliseconds timeout) -> pike::Task<McpResult<void>> {
    auto reply = co_await detail::AwaitOp<McpResult<McpIncoming>>(
        [peer, &ex, timeout](McpExchangeCallback cb) {
          return peer->StartRequest("initialize", kMcpInitializeParams,
                                    McpRequestKind::kInitialize, timeout, ex,
                                    std::move(cb));
        });
    if (!reply.has_value()) co_return std::unexpected(std::move(reply.error()));
    auto parsed = ParseInitializeResult(reply->result_json);
    if (!parsed.has_value()) {
      co_return std::unexpected(peer->Attribute(std::move(parsed.error())));
    }
    peer->info_ = std::move(*parsed);
    auto notif = EncodeMcpNotification("notifications/initialized");
    if (!notif.has_value()) {
      co_return std::unexpected(peer->Attribute(std::move(notif.error())));
    }
    auto sent = co_await detail::AwaitOp<McpResult<void>>(
        [&nf, frame = *notif](McpNotifyCallback cb) {
          return nf(frame, std::move(cb));
        });
    if (!sent.has_value()) {
      co_return std::unexpected(peer->Attribute(std::move(sent.error())));
    }
    co_return McpResult<void>{};
  };
  return detail::LaunchCancelableTask<McpResult<void>>(
      loop,
      run(this, std::move(exchange), std::move(notify), initialize_timeout),
      std::move(on_complete), [this]() -> McpResult<void> {
        return std::unexpected(
            Error(McpErrorKind::kCancelled, "Operation aborted"));
      });
}

pike::AsyncOp McpPeer::StartDiscoverTools(pike::EventLoop& loop,
                                          McpExchange exchange,
                                          std::chrono::milliseconds timeout,
                                          VoidCallback on_complete) {
  auto run =
      [](McpPeer* peer, McpExchange ex,
         std::chrono::milliseconds req_timeout) -> pike::Task<McpResult<void>> {
    std::string cursor;
    for (std::size_t page = 0;; ++page) {
      if (page >= 64) {
        co_return std::unexpected(
            peer->Error(McpErrorKind::kProtocolError,
                        "tools/list pagination exceeded 64 pages"));
      }
      auto reply = co_await detail::AwaitOp<McpResult<McpIncoming>>(
          [peer, &ex, req_timeout,
           params = EncodeMcpToolsListParams(cursor)](McpExchangeCallback cb) {
            return peer->StartRequest("tools/list", params,
                                      McpRequestKind::kNormal, req_timeout, ex,
                                      std::move(cb));
          });
      if (!reply.has_value())
        co_return std::unexpected(std::move(reply.error()));
      auto parsed = ParseToolsListResult(reply->result_json);
      if (!parsed.has_value()) {
        co_return std::unexpected(peer->Attribute(std::move(parsed.error())));
      }
      for (McpToolDescriptor& tool : parsed->tools) {
        const bool dup = std::any_of(peer->tools_.begin(), peer->tools_.end(),
                                     [&tool](const McpToolDescriptor& e) {
                                       return e.name == tool.name;
                                     });
        if (!dup) peer->tools_.push_back(std::move(tool));
      }
      if (parsed->next_cursor.empty()) co_return McpResult<void>{};
      cursor = std::move(parsed->next_cursor);
    }
  };
  return detail::LaunchCancelableTask<McpResult<void>>(
      loop, run(this, std::move(exchange), timeout), std::move(on_complete),
      [this]() -> McpResult<void> {
        return std::unexpected(
            Error(McpErrorKind::kCancelled, "Operation aborted"));
      });
}

pike::AsyncOp McpPeer::StartCallTool(std::string_view tool_name,
                                     std::string_view arguments_json,
                                     std::chrono::milliseconds timeout,
                                     McpExchange exchange,
                                     CallToolCallback on_complete) {
  if (!running_) {
    if (on_complete) {
      on_complete(std::unexpected(
          Error(McpErrorKind::kTransportClosed, "server is not running")));
    }
    return {};
  }
  if (tool_name.empty()) {
    if (on_complete) {
      on_complete(std::unexpected(
          Error(McpErrorKind::kProtocolError, "tool name must be non-empty")));
    }
    return {};
  }
  auto params = EncodeMcpCallToolParams(tool_name, arguments_json);
  if (!params.has_value()) {
    if (on_complete) {
      on_complete(std::unexpected(Attribute(std::move(params.error()))));
    }
    return {};
  }
  return StartParsedCall<McpCallResult>(
      *this, "tools/call", *params, timeout, exchange,
      [this](auto m, auto p, auto k, auto t, const auto& ex, auto cb) {
        return StartRequest(m, p, k, t, ex, std::move(cb));
      },
      &ParseCallToolResult, std::move(on_complete));
}

pike::AsyncOp McpPeer::StartListResources(std::string_view cursor,
                                          std::chrono::milliseconds timeout,
                                          McpExchange exchange,
                                          ListResourcesCallback on_complete) {
  return StartParsedCall<McpResourcesPage>(
      *this, "resources/list", EncodeMcpToolsListParams(cursor), timeout,
      exchange,
      [this](auto m, auto p, auto k, auto t, const auto& ex, auto cb) {
        return StartRequest(m, p, k, t, ex, std::move(cb));
      },
      &ParseResourcesListResult, std::move(on_complete));
}

pike::AsyncOp McpPeer::StartListResourceTemplates(
    std::string_view cursor, std::chrono::milliseconds timeout,
    McpExchange exchange, ListResourceTemplatesCallback on_complete) {
  return StartParsedCall<McpResourceTemplatesPage>(
      *this, "resources/templates/list", EncodeMcpToolsListParams(cursor),
      timeout, exchange,
      [this](auto m, auto p, auto k, auto t, const auto& ex, auto cb) {
        return StartRequest(m, p, k, t, ex, std::move(cb));
      },
      &ParseResourceTemplatesListResult, std::move(on_complete));
}

pike::AsyncOp McpPeer::StartReadResource(std::string_view uri,
                                         std::chrono::milliseconds timeout,
                                         McpExchange exchange,
                                         ReadResourceCallback on_complete) {
  if (uri.empty()) {
    if (on_complete) {
      on_complete(std::unexpected(Error(McpErrorKind::kProtocolError,
                                        "resource uri must be non-empty")));
    }
    return {};
  }
  return StartParsedCall<McpReadResourceResult>(
      *this, "resources/read", EncodeMcpReadResourceParams(uri), timeout,
      exchange,
      [this](auto m, auto p, auto k, auto t, const auto& ex, auto cb) {
        return StartRequest(m, p, k, t, ex, std::move(cb));
      },
      &ParseReadResourceResult, std::move(on_complete));
}

}  // namespace pike::tools
