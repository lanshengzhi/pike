#include "McpPeer.hpp"

#include <algorithm>
#include <utility>

namespace pike::tools {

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

void McpPeer::Reset(std::string server_name, McpViolationPolicy policy) {
  server_name_ = std::move(server_name);
  policy_ = policy;
  info_ = {};
  tools_.clear();
  next_id_ = 1;
  running_ = false;
  ended_ = false;
  terminal_error_.reset();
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

pike::Task<McpResult<void>> McpPeer::InitializeHandshake(
    pike::WeakHandle<McpPeer> peer, McpExchange exchange, McpNotify notify,
    std::chrono::milliseconds initialize_timeout) {
  McpPeer* self = peer.Get();
  if (self == nullptr) {
    co_return std::unexpected(McpProtocolError{.kind = McpErrorKind::kCancelled,
                                               .message = "Operation aborted"});
  }
  auto reply = co_await pike::AwaitAsyncOp<McpResult<McpIncoming>>(
      [self, &exchange, initialize_timeout](McpExchangeCallback cb) {
        return self->StartRequest("initialize", kMcpInitializeParams,
                                  McpRequestKind::kInitialize,
                                  initialize_timeout, exchange, std::move(cb));
      });
  self = peer.Get();
  if (self == nullptr) {
    co_return std::unexpected(McpProtocolError{.kind = McpErrorKind::kCancelled,
                                               .message = "Operation aborted"});
  }
  if (!reply.has_value()) co_return std::unexpected(std::move(reply.error()));
  auto parsed = ParseInitializeResult(reply->result_json);
  if (!parsed.has_value()) {
    co_return std::unexpected(self->Attribute(std::move(parsed.error())));
  }
  self->info_ = std::move(*parsed);
  auto notif = EncodeMcpNotification("notifications/initialized");
  if (!notif.has_value()) {
    co_return std::unexpected(self->Attribute(std::move(notif.error())));
  }
  auto sent = co_await pike::AwaitAsyncOp<McpResult<void>>(
      [&notify, frame = *notif](McpNotifyCallback cb) {
        return notify(frame, std::move(cb));
      });
  self = peer.Get();
  if (self == nullptr) {
    co_return std::unexpected(McpProtocolError{.kind = McpErrorKind::kCancelled,
                                               .message = "Operation aborted"});
  }
  if (!sent.has_value()) {
    co_return std::unexpected(self->Attribute(std::move(sent.error())));
  }
  co_return McpResult<void>{};
}

pike::Task<McpResult<void>> McpPeer::DiscoverTools(
    pike::WeakHandle<McpPeer> peer, McpExchange exchange,
    std::chrono::milliseconds timeout) {
  std::string cursor;
  for (std::size_t page = 0;; ++page) {
    McpPeer* self = peer.Get();
    if (self == nullptr) {
      co_return std::unexpected(McpProtocolError{
          .kind = McpErrorKind::kCancelled, .message = "Operation aborted"});
    }
    if (page >= 64) {
      co_return std::unexpected(
          self->Error(McpErrorKind::kProtocolError,
                      "tools/list pagination exceeded 64 pages"));
    }
    auto reply = co_await pike::AwaitAsyncOp<McpResult<McpIncoming>>(
        [self, &exchange, timeout,
         params = EncodeMcpToolsListParams(cursor)](McpExchangeCallback cb) {
          return self->StartRequest("tools/list", params,
                                    McpRequestKind::kNormal, timeout, exchange,
                                    std::move(cb));
        });
    self = peer.Get();
    if (self == nullptr) {
      co_return std::unexpected(McpProtocolError{
          .kind = McpErrorKind::kCancelled, .message = "Operation aborted"});
    }
    if (!reply.has_value()) co_return std::unexpected(std::move(reply.error()));
    auto parsed = ParseToolsListResult(reply->result_json);
    if (!parsed.has_value()) {
      co_return std::unexpected(self->Attribute(std::move(parsed.error())));
    }
    for (McpToolDescriptor& tool : parsed->tools) {
      const bool dup = std::ranges::any_of(
          self->tools_,
          [&tool](const McpToolDescriptor& e) { return e.name == tool.name; });
      if (!dup) self->tools_.push_back(std::move(tool));
    }
    if (parsed->next_cursor.empty()) co_return McpResult<void>{};
    cursor = std::move(parsed->next_cursor);
  }
}

pike::Task<McpResult<void>> McpPeer::InitializeAndDiscover(
    pike::WeakHandle<McpPeer> peer, McpExchange exchange, McpNotify notify,
    std::chrono::milliseconds initialize_timeout,
    std::chrono::milliseconds request_timeout) {
  auto hs = co_await InitializeHandshake(peer, exchange, std::move(notify),
                                         initialize_timeout);
  if (!hs.has_value()) co_return std::unexpected(std::move(hs.error()));
  McpPeer* self = peer.Get();
  if (self == nullptr) {
    co_return std::unexpected(McpProtocolError{.kind = McpErrorKind::kCancelled,
                                               .message = "Operation aborted"});
  }
  self->MarkRunning();
  co_return co_await DiscoverTools(std::move(peer), std::move(exchange),
                                   request_timeout);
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
  return StartParsedRequest<McpCallResult>("tools/call", *params, timeout,
                                           exchange, &ParseCallToolResult,
                                           std::move(on_complete));
}

pike::AsyncOp McpPeer::StartListResources(std::string_view cursor,
                                          std::chrono::milliseconds timeout,
                                          McpExchange exchange,
                                          ListResourcesCallback on_complete) {
  return StartParsedRequest<McpResourcesPage>(
      "resources/list", EncodeMcpToolsListParams(cursor), timeout, exchange,
      &ParseResourcesListResult, std::move(on_complete));
}

pike::AsyncOp McpPeer::StartListResourceTemplates(
    std::string_view cursor, std::chrono::milliseconds timeout,
    McpExchange exchange, ListResourceTemplatesCallback on_complete) {
  return StartParsedRequest<McpResourceTemplatesPage>(
      "resources/templates/list", EncodeMcpToolsListParams(cursor), timeout,
      exchange, &ParseResourceTemplatesListResult, std::move(on_complete));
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
  return StartParsedRequest<McpReadResourceResult>(
      "resources/read", EncodeMcpReadResourceParams(uri), timeout, exchange,
      &ParseReadResourceResult, std::move(on_complete));
}

}  // namespace pike::tools
