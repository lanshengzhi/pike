#include "pike/tools/McpPeer.hpp"

#include <algorithm>
#include <utility>

namespace pike::tools {

bool IsPortableMcpServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) {
    return false;
  }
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
  if (!terminal_error_.has_value()) {
    terminal_error_ = std::move(error);
  }
  running_ = false;
  ended_ = true;
}

McpProtocolError McpPeer::Error(McpErrorKind kind, std::string message) const {
  McpProtocolError error{.kind = kind, .server = server_name_};
  error.message = std::move(message);
  return error;
}

McpProtocolError McpPeer::Attribute(McpProtocolError error) const {
  if (error.server.empty()) {
    error.server = server_name_;
  }
  return error;
}

McpProtocolError McpPeer::RejectIncoming(McpProtocolError error) {
  error = Attribute(std::move(error));
  if (policy_ == McpViolationPolicy::kEnd) {
    Fail(error);
  }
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
    McpProtocolError error =
        Error(McpErrorKind::kRemoteError, std::move(frame.error_message));
    error.json_rpc_code = frame.error_code;
    error.json_rpc_data = std::move(frame.error_data_json);
    return std::unexpected(std::move(error));
  }
  return frame;
}

McpResult<McpIncoming> McpPeer::Request(std::string_view method,
                                        std::string_view params,
                                        McpRequestKind kind,
                                        std::chrono::milliseconds timeout,
                                        const McpExchange& exchange) {
  if (ended_) {
    return std::unexpected(terminal_error_.value_or(
        Error(McpErrorKind::kTransportClosed, "client already failed")));
  }
  if (!running_ && kind != McpRequestKind::kInitialize) {
    return std::unexpected(
        Error(McpErrorKind::kTransportClosed, "server is not running"));
  }
  const std::int64_t id = next_id_++;
  auto frame = EncodeMcpRequest(id, method, params);
  if (!frame.has_value()) {
    return std::unexpected(Attribute(std::move(frame.error())));
  }
  auto reply = exchange(id, kind, method, *frame, timeout);
  if (!reply.has_value()) {
    return std::unexpected(Attribute(std::move(reply.error())));
  }
  return reply;
}

McpResult<void> McpPeer::InitializeHandshake(
    const McpExchange& exchange, const McpNotify& notify,
    std::chrono::milliseconds initialize_timeout) {
  auto reply =
      Request("initialize", kMcpInitializeParams, McpRequestKind::kInitialize,
              initialize_timeout, exchange);
  if (!reply.has_value()) {
    return std::unexpected(std::move(reply.error()));
  }
  auto parsed = ParseInitializeResult(reply->result_json);
  if (!parsed.has_value()) {
    return std::unexpected(Attribute(std::move(parsed.error())));
  }
  info_ = std::move(*parsed);

  auto notification = EncodeMcpNotification("notifications/initialized");
  if (!notification.has_value()) {
    return std::unexpected(Attribute(std::move(notification.error())));
  }
  auto sent = notify(*notification);
  if (!sent.has_value()) {
    return std::unexpected(Attribute(std::move(sent.error())));
  }
  return {};
}

McpResult<void> McpPeer::DiscoverTools(const McpExchange& exchange,
                                       std::chrono::milliseconds timeout) {
  std::string cursor;
  for (std::size_t page = 0;; ++page) {
    if (page >= 64) {
      return std::unexpected(Error(McpErrorKind::kProtocolError,
                                   "tools/list pagination exceeded 64 pages"));
    }
    auto reply = Request("tools/list", EncodeMcpToolsListParams(cursor),
                         McpRequestKind::kNormal, timeout, exchange);
    if (!reply.has_value()) {
      return std::unexpected(std::move(reply.error()));
    }
    auto parsed = ParseToolsListResult(reply->result_json);
    if (!parsed.has_value()) {
      return std::unexpected(Attribute(std::move(parsed.error())));
    }
    for (McpToolDescriptor& tool : parsed->tools) {
      // Keep the first occurrence of a duplicated name so registration
      // stays deterministic.
      const bool duplicate =
          std::any_of(tools_.begin(), tools_.end(),
                      [&tool](const McpToolDescriptor& existing) {
                        return existing.name == tool.name;
                      });
      if (!duplicate) {
        tools_.push_back(std::move(tool));
      }
    }
    if (parsed->next_cursor.empty()) {
      break;
    }
    cursor = std::move(parsed->next_cursor);
  }
  return {};
}

McpResult<McpCallResult> McpPeer::CallTool(std::string_view tool_name,
                                           std::string_view arguments_json,
                                           std::chrono::milliseconds timeout,
                                           const McpExchange& exchange) {
  if (!running_) {
    return std::unexpected(
        Error(McpErrorKind::kTransportClosed, "server is not running"));
  }
  if (tool_name.empty()) {
    return std::unexpected(
        Error(McpErrorKind::kProtocolError, "tool name must be non-empty"));
  }
  auto params = EncodeMcpCallToolParams(tool_name, arguments_json);
  if (!params.has_value()) {
    return std::unexpected(Attribute(std::move(params.error())));
  }
  auto reply = Request("tools/call", *params, McpRequestKind::kNormal, timeout,
                       exchange);
  if (!reply.has_value()) {
    return std::unexpected(std::move(reply.error()));
  }
  auto parsed = ParseCallToolResult(reply->result_json);
  if (!parsed.has_value()) {
    return std::unexpected(Attribute(std::move(parsed.error())));
  }
  return parsed;
}

}  // namespace pike::tools
