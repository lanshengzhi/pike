#include "McpPeer.hpp"

#include <algorithm>
#include <memory>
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
                    if (!cb) {
                      return;
                    }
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
  struct HandshakeState {
    pike::EventLoop* loop{nullptr};
    pike::OpId outer_op{0};
    McpPeer* peer{nullptr};
    McpNotify notify{};
    VoidCallback on_complete{};
    pike::AsyncOp active{};
    bool done{false};
    bool cancelled{false};

    void Finish(McpResult<void> result) {
      if (done) {
        return;
      }
      done = true;
      active = {};
      pike::EventLoop* loop_ptr = loop;
      const pike::OpId op_id = outer_op;
      auto cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      if (loop_ptr != nullptr && op_id != 0) {
        loop_ptr->Complete(op_id);
      }
    }
  };

  const pike::OpId outer_op = loop.CreateOp();
  auto state = std::make_shared<HandshakeState>();
  state->loop = &loop;
  state->outer_op = outer_op;
  state->peer = this;
  state->notify = std::move(notify);
  state->on_complete = std::move(on_complete);

  state->active = StartRequest(
      "initialize", kMcpInitializeParams, McpRequestKind::kInitialize,
      initialize_timeout, exchange, [state](McpResult<McpIncoming> reply) {
        if (state->done) {
          return;
        }
        if (!reply.has_value()) {
          state->Finish(std::unexpected(std::move(reply.error())));
          return;
        }
        auto parsed = ParseInitializeResult(reply->result_json);
        if (!parsed.has_value()) {
          state->Finish(std::unexpected(
              state->peer->Attribute(std::move(parsed.error()))));
          return;
        }
        state->peer->info_ = std::move(*parsed);

        auto notification = EncodeMcpNotification("notifications/initialized");
        if (!notification.has_value()) {
          state->Finish(std::unexpected(
              state->peer->Attribute(std::move(notification.error()))));
          return;
        }
        state->active =
            state->notify(*notification, [state](McpResult<void> sent) {
              if (state->done) {
                return;
              }
              if (!sent.has_value()) {
                state->Finish(std::unexpected(
                    state->peer->Attribute(std::move(sent.error()))));
                return;
              }
              state->Finish({});
            });
      });

  return pike::AsyncOp{
      .op = outer_op,
      .cancel =
          [state]() {
            if (state->done || state->cancelled) {
              return;
            }
            state->cancelled = true;
            auto cancel = std::move(state->active.cancel);
            state->active = {};
            if (cancel) {
              cancel();
            }
            state->Finish(std::unexpected(state->peer->Error(
                McpErrorKind::kCancelled, "Operation aborted")));
          },
  };
}

pike::AsyncOp McpPeer::StartDiscoverTools(pike::EventLoop& loop,
                                          McpExchange exchange,
                                          std::chrono::milliseconds timeout,
                                          VoidCallback on_complete) {
  struct DiscoverState : std::enable_shared_from_this<DiscoverState> {
    pike::EventLoop* loop{nullptr};
    pike::OpId outer_op{0};
    McpPeer* peer{nullptr};
    McpExchange exchange{};
    std::chrono::milliseconds timeout{};
    VoidCallback on_complete{};
    pike::AsyncOp active{};
    std::size_t page{0};
    bool done{false};
    bool cancelled{false};

    void Finish(McpResult<void> result) {
      if (done) {
        return;
      }
      done = true;
      active = {};
      pike::EventLoop* loop_ptr = loop;
      const pike::OpId op_id = outer_op;
      auto cb = std::move(on_complete);
      if (cb) {
        cb(std::move(result));
      }
      if (loop_ptr != nullptr && op_id != 0) {
        loop_ptr->Complete(op_id);
      }
    }

    void FetchPage(std::string cursor) {
      if (done) {
        return;
      }
      if (page >= 64) {
        Finish(std::unexpected(
            peer->Error(McpErrorKind::kProtocolError,
                        "tools/list pagination exceeded 64 pages")));
        return;
      }
      ++page;
      auto self = shared_from_this();
      active = peer->StartRequest(
          "tools/list", EncodeMcpToolsListParams(cursor),
          McpRequestKind::kNormal, timeout, exchange,
          [self](McpResult<McpIncoming> reply) {
            if (self->done) {
              return;
            }
            if (!reply.has_value()) {
              self->Finish(std::unexpected(std::move(reply.error())));
              return;
            }
            auto parsed = ParseToolsListResult(reply->result_json);
            if (!parsed.has_value()) {
              self->Finish(std::unexpected(
                  self->peer->Attribute(std::move(parsed.error()))));
              return;
            }
            for (McpToolDescriptor& tool : parsed->tools) {
              const bool duplicate = std::any_of(
                  self->peer->tools_.begin(), self->peer->tools_.end(),
                  [&tool](const McpToolDescriptor& existing) {
                    return existing.name == tool.name;
                  });
              if (!duplicate) {
                self->peer->tools_.push_back(std::move(tool));
              }
            }
            if (parsed->next_cursor.empty()) {
              self->Finish({});
              return;
            }
            self->FetchPage(std::move(parsed->next_cursor));
          });
    }
  };

  const pike::OpId outer_op = loop.CreateOp();
  auto state = std::make_shared<DiscoverState>();
  state->loop = &loop;
  state->outer_op = outer_op;
  state->peer = this;
  state->exchange = std::move(exchange);
  state->timeout = timeout;
  state->on_complete = std::move(on_complete);
  state->FetchPage({});

  return pike::AsyncOp{
      .op = outer_op,
      .cancel =
          [state]() {
            if (state->done || state->cancelled) {
              return;
            }
            state->cancelled = true;
            auto cancel = std::move(state->active.cancel);
            state->active = {};
            if (cancel) {
              cancel();
            }
            state->Finish(std::unexpected(state->peer->Error(
                McpErrorKind::kCancelled, "Operation aborted")));
          },
  };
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
  return StartRequest(
      "tools/call", *params, McpRequestKind::kNormal, timeout, exchange,
      [this,
       cb = std::move(on_complete)](McpResult<McpIncoming> reply) mutable {
        if (!cb) {
          return;
        }
        if (!reply.has_value()) {
          cb(std::unexpected(std::move(reply.error())));
          return;
        }
        auto parsed = ParseCallToolResult(reply->result_json);
        if (!parsed.has_value()) {
          cb(std::unexpected(Attribute(std::move(parsed.error()))));
          return;
        }
        cb(std::move(*parsed));
      });
}

pike::AsyncOp McpPeer::StartListResources(std::string_view cursor,
                                          std::chrono::milliseconds timeout,
                                          McpExchange exchange,
                                          ListResourcesCallback on_complete) {
  return StartRequest(
      "resources/list", EncodeMcpToolsListParams(cursor),
      McpRequestKind::kNormal, timeout, exchange,
      [this,
       cb = std::move(on_complete)](McpResult<McpIncoming> reply) mutable {
        if (!cb) {
          return;
        }
        if (!reply.has_value()) {
          cb(std::unexpected(std::move(reply.error())));
          return;
        }
        auto parsed = ParseResourcesListResult(reply->result_json);
        if (!parsed.has_value()) {
          cb(std::unexpected(Attribute(std::move(parsed.error()))));
          return;
        }
        cb(std::move(*parsed));
      });
}

pike::AsyncOp McpPeer::StartListResourceTemplates(
    std::string_view cursor, std::chrono::milliseconds timeout,
    McpExchange exchange, ListResourceTemplatesCallback on_complete) {
  return StartRequest(
      "resources/templates/list", EncodeMcpToolsListParams(cursor),
      McpRequestKind::kNormal, timeout, exchange,
      [this,
       cb = std::move(on_complete)](McpResult<McpIncoming> reply) mutable {
        if (!cb) {
          return;
        }
        if (!reply.has_value()) {
          cb(std::unexpected(std::move(reply.error())));
          return;
        }
        auto parsed = ParseResourceTemplatesListResult(reply->result_json);
        if (!parsed.has_value()) {
          cb(std::unexpected(Attribute(std::move(parsed.error()))));
          return;
        }
        cb(std::move(*parsed));
      });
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
  return StartRequest(
      "resources/read", EncodeMcpReadResourceParams(uri),
      McpRequestKind::kNormal, timeout, exchange,
      [this,
       cb = std::move(on_complete)](McpResult<McpIncoming> reply) mutable {
        if (!cb) {
          return;
        }
        if (!reply.has_value()) {
          cb(std::unexpected(std::move(reply.error())));
          return;
        }
        auto parsed = ParseReadResourceResult(reply->result_json);
        if (!parsed.has_value()) {
          cb(std::unexpected(Attribute(std::move(parsed.error()))));
          return;
        }
        cb(std::move(*parsed));
      });
}

}  // namespace pike::tools
