#include "pike/tools/McpStdioClient.hpp"

#include <glaze/glaze.hpp>

#include <pike/support/ProcDriver.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <algorithm>
#include <format>
#include <limits>
#include <utility>

namespace pike::tools {
namespace {

constexpr std::string_view kInitializeParams =
    R"({"protocolVersion":"2025-06-18","capabilities":{"roots":{"listChanged":true}},"clientInfo":{"name":"pike","version":"0.1.0"}})";

// Protocol revisions this client can speak after negotiate; the client speaks
// 2025-06-18 and accepts the compatible revisions still deployed in the wild.
bool IsSupportedProtocolVersion(std::string_view version) noexcept {
  return version == "2024-11-05" || version == "2025-03-26" ||
         version == "2025-06-18" || version == "2025-11-25";
}

bool IsPortableServerName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 64) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
  });
}

void AppendEscapedJsonString(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const unsigned char c : text) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
}

const glz::generic* FindField(const glz::generic& object, std::string_view key) {
  if (!object.is_object()) {
    return nullptr;
  }
  const auto& fields = object.get_object();
  const auto it = fields.find(key);
  return it == fields.end() ? nullptr : &it->second;
}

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

struct McpStdioClient::Impl {
  struct Pending {
    std::int64_t id{0};
    pike::OpId op{0};
    std::optional<McpIncoming> response{};
    McpProtocolError failure{};
    bool has_failure{false};
  };

  explicit Impl(pike::EventLoop& loop) : loop(loop), procs(loop) {}

  [[nodiscard]] McpProtocolError Error(McpErrorKind kind,
                                       std::string message) const {
    McpProtocolError error{.kind = kind, .server = config.name};
    error.message = std::move(message);
    return error;
  }

  void AppendOutbound(std::string_view frame) {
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

  // A protocol violation or transport loss is terminal: record it, resolve any
  // waiting request, and kill the server so it cannot linger.
  void FailClient(McpProtocolError error) {
    failed = true;
    running = false;
    if (!terminal_error.has_value()) {
      terminal_error = error;
    }
    FailPending(std::move(error));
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
        FailClient(Error(McpErrorKind::kTransportClosed,
                         "cannot write to server stdin: " +
                             written.error().message));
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
    exit_outcome = outcome;
    running = false;
    std::string message = ExitDescription(outcome);
    if (!stderr_lines.empty()) {
      message += " (last stderr: " + stderr_lines.back() + ")";
    }
    FailPending(Error(McpErrorKind::kTransportClosed, std::move(message)));
  }

  void OnFrame(McpIncoming frame) {
    if (failed) {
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
          FailClient(std::move(reply.error()));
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
          // request it belongs to no longer exists.
          return;
        }
        const bool null_id = frame.id_kind == McpIdKind::kNone;
        if (null_id && !frame.has_error) {
          FailClient(Error(McpErrorKind::kProtocolError,
                           "response has a null id and no error object"));
          return;
        }
        if (!null_id && frame.id != std::to_string(pending->id)) {
          FailClient(Error(McpErrorKind::kProtocolError,
                           "response id '" + frame.id +
                               "' does not match the pending request id '" +
                               std::to_string(pending->id) + "'"));
          return;
        }
        if (frame.has_error) {
          McpProtocolError error =
              Error(McpErrorKind::kRemoteError, frame.error_message);
          error.json_rpc_code = frame.error_code;
          error.json_rpc_data = std::move(frame.error_data_json);
          pending->failure = std::move(error);
          pending->has_failure = true;
        } else {
          pending->response = std::move(frame);
        }
        CompletePending();
        return;
      }
    }
  }

  void OnStdout(std::string_view data) {
    if (failed) {
      return;
    }
    auto status = decoder.Feed(data, [this](McpIncoming&& frame) {
      OnFrame(std::move(frame));
    });
    if (!status.has_value()) {
      FailClient(std::move(status.error()));
    }
  }

  [[nodiscard]] McpResult<McpIncoming> Request(
      std::string_view method, std::string_view params_json,
      std::chrono::milliseconds timeout) {
    if (failed) {
      return std::unexpected(
          terminal_error.value_or(Error(McpErrorKind::kTransportClosed,
                                        "client already failed")));
    }
    if (!running) {
      return std::unexpected(
          Error(McpErrorKind::kTransportClosed, "server is not running"));
    }
    if (pending.has_value()) {
      return std::unexpected(Error(McpErrorKind::kProtocolError,
                                   "a request is already in flight"));
    }
    auto frame = EncodeMcpRequest(next_id, method, params_json);
    if (!frame.has_value()) {
      auto error = frame.error();
      error.server = config.name;
      return std::unexpected(std::move(error));
    }
    pending.emplace(Pending{.id = next_id, .op = loop.CreateOp()});
    ++next_id;
    AppendOutbound(*frame);
    FlushOutbound();

    const pike::Status pump =
        loop.RunUntil(pending->op, pike::EventLoop::Now() + timeout);
    std::optional<Pending> done = std::move(pending);
    pending.reset();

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
        return std::unexpected(Error(
            McpErrorKind::kTimeout,
            std::format("request '{}' timed out after {}ms", method,
                        timeout.count())));
      }
      return std::unexpected(
          Error(McpErrorKind::kProtocolError,
                std::format("reactor pump failed while awaiting '{}': {}",
                            method, pump.error().message)));
    }
    return std::unexpected(
        Error(McpErrorKind::kProtocolError,
              std::format("request '{}' resolved without a response", method)));
  }

  [[nodiscard]] McpResult<McpServerInfo> ParseInitializeResult(
      std::string_view result_json) const {
    glz::generic doc{};
    if (const auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(
            doc, result_json);
        ec) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError,
          std::string{"initialize result is not valid JSON: "} +
              glz::format_error(ec, result_json)));
    }
    if (!doc.is_object()) {
      return std::unexpected(Error(McpErrorKind::kProtocolError,
                                   "initialize result must be an object"));
    }
    const auto* version = FindField(doc, "protocolVersion");
    if (version == nullptr || !version->is_string()) {
      return std::unexpected(
          Error(McpErrorKind::kProtocolError,
                "initialize result is missing \"protocolVersion\""));
    }
    McpServerInfo parsed;
    parsed.protocol_version = version->get<std::string>();
    if (!IsSupportedProtocolVersion(parsed.protocol_version)) {
      return std::unexpected(Error(
          McpErrorKind::kProtocolError,
          "server negotiated unsupported protocol version '" +
              parsed.protocol_version + "'"));
    }
    if (const auto* server_info = FindField(doc, "serverInfo")) {
      if (!server_info->is_object()) {
        return std::unexpected(Error(McpErrorKind::kProtocolError,
                                     "serverInfo must be an object"));
      }
      if (const auto* name = FindField(*server_info, "name");
          name != nullptr && name->is_string()) {
        parsed.name = name->get<std::string>();
      }
      if (const auto* info_version = FindField(*server_info, "version");
          info_version != nullptr && info_version->is_string()) {
        parsed.version = info_version->get<std::string>();
      }
    }
    return parsed;
  }

  void Stop(std::chrono::milliseconds grace) {
    running = false;
    failed = true;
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
  McpServerInfo info{};
  std::vector<McpToolDescriptor> tools{};
  std::vector<std::string> stderr_lines{};
  std::string stderr_partial{};
  McpFrameDecoder decoder{};
  std::string outbound{};
  pike::OpId server_op{0};
  bool running{false};
  bool failed{false};
  bool stop_started{false};
  bool server_exited{false};
  ProcDriver::Outcome exit_outcome{};
  std::int64_t next_id{1};
  std::optional<Pending> pending{};
  std::optional<McpProtocolError> terminal_error{};
};

McpStdioClient::McpStdioClient(pike::EventLoop& loop)
    : impl_(std::make_unique<Impl>(loop)) {}

McpStdioClient::~McpStdioClient() {
  impl_->Stop(std::chrono::milliseconds{50});
}

McpResult<void> McpStdioClient::Start(McpServerConfig config) {
  Impl& impl = *impl_;
  if (impl.server_op != 0 || impl.running) {
    return std::unexpected(impl.Error(McpErrorKind::kProtocolError,
                                     "MCP client is already started"));
  }
  if (!IsPortableServerName(config.name)) {
    return std::unexpected(impl.Error(
        McpErrorKind::kProtocolError,
        "MCP server name '" + config.name +
            "' must match [A-Za-z0-9_-]{1,64}"));
  }
  if (config.argv.empty() || config.argv[0].empty()) {
    return std::unexpected(impl.Error(
        McpErrorKind::kTransportClosed,
        "MCP server '" + config.name + "' has an empty command"));
  }
  if (config.initialize_timeout.count() <= 0 ||
      config.request_timeout.count() <= 0) {
    return std::unexpected(impl.Error(
        McpErrorKind::kProtocolError,
        "MCP server timeouts must be positive"));
  }

  impl.config = std::move(config);
  impl.decoder = McpFrameDecoder{impl.config.max_frame_bytes};
  impl.next_id = 1;
  impl.failed = false;
  impl.stop_started = false;
  impl.server_exited = false;
  impl.terminal_error.reset();
  impl.tools.clear();
  impl.stderr_lines.clear();
  impl.stderr_partial.clear();
  impl.outbound.clear();

  ProcDriver::SpawnConfig spawn;
  spawn.retain_output = false;  // Streaming coprocess: never cap frame delivery.
  spawn.stdin_pipe = true;
  auto spawned = impl.procs.Spawn(
      impl.config.argv, spawn,
      [&impl](ProcDriver::Stream stream, std::string_view data) {
        if (stream == ProcDriver::Stream::kStdout) {
          impl.OnStdout(data);
        } else {
          impl.OnStderr(data);
        }
      },
      [&impl](pike::OpId op, const ProcDriver::Outcome& outcome) {
        impl.OnServerExit(op, outcome);
      });
  if (!spawned.has_value()) {
    return std::unexpected(impl.Error(
        McpErrorKind::kTransportClosed,
        "failed to spawn MCP server '" + impl.config.name +
            "': " + spawned.error().message));
  }
  impl.server_op = *spawned;
  impl.running = true;

  const pike::Status writable = impl.procs.SetStdinWritableCallback(
      impl.server_op, [&impl](pike::OpId) { impl.FlushOutbound(); });
  if (!writable.has_value()) {
    impl.FailClient(impl.Error(McpErrorKind::kTransportClosed,
                              "cannot register the server stdin: " +
                                  writable.error().message));
    return std::unexpected(*impl.terminal_error);
  }

  std::string init_params{kInitializeParams};
  auto initialize =
      impl.Request("initialize", init_params, impl.config.initialize_timeout);
  if (!initialize.has_value()) {
    impl.FailClient(initialize.error());
    return std::unexpected(*impl.terminal_error);
  }
  auto parsed_info = impl.ParseInitializeResult(initialize->result_json);
  if (!parsed_info.has_value()) {
    impl.FailClient(parsed_info.error());
    return std::unexpected(*impl.terminal_error);
  }
  impl.info = std::move(*parsed_info);

  auto initialized = EncodeMcpNotification("notifications/initialized");
  if (!initialized.has_value()) {
    impl.FailClient(std::move(initialized.error()));
    return std::unexpected(*impl.terminal_error);
  }
  impl.AppendOutbound(*initialized);
  impl.FlushOutbound();
  if (impl.failed) {
    return std::unexpected(*impl.terminal_error);
  }

  std::string cursor;
  for (std::size_t page = 0;; ++page) {
    if (page >= 64) {
      impl.FailClient(impl.Error(McpErrorKind::kProtocolError,
                                "tools/list pagination exceeded 64 pages"));
      return std::unexpected(*impl.terminal_error);
    }
    std::string params;
    if (!cursor.empty()) {
      params = R"({"cursor":)";
      AppendEscapedJsonString(params, cursor);
      params.push_back('}');
    }
    auto response =
        impl.Request("tools/list", params, impl.config.request_timeout);
    if (!response.has_value()) {
      impl.FailClient(response.error());
      return std::unexpected(*impl.terminal_error);
    }
    auto parsed = ParseToolsListResult(response->result_json);
    if (!parsed.has_value()) {
      auto error = parsed.error();
      error.server = impl.config.name;
      impl.FailClient(std::move(error));
      return std::unexpected(*impl.terminal_error);
    }
    for (McpToolDescriptor& tool : parsed->tools) {
      // Keep the first occurrence of a duplicated name so registration stays
      // deterministic.
      const bool duplicate =
          std::any_of(impl.tools.begin(), impl.tools.end(),
                      [&tool](const McpToolDescriptor& existing) {
                        return existing.name == tool.name;
                      });
      if (!duplicate) {
        impl.tools.push_back(std::move(tool));
      }
    }
    if (parsed->next_cursor.empty()) {
      break;
    }
    cursor = std::move(parsed->next_cursor);
  }
  return {};
}

bool McpStdioClient::Running() const noexcept { return impl_->running; }

const std::string& McpStdioClient::ServerName() const noexcept {
  return impl_->config.name;
}

const McpServerInfo& McpStdioClient::Info() const noexcept {
  return impl_->info;
}

const std::vector<McpToolDescriptor>& McpStdioClient::Tools() const noexcept {
  return impl_->tools;
}

const std::vector<std::string>& McpStdioClient::StderrLines() const noexcept {
  return impl_->stderr_lines;
}

McpResult<McpCallResult> McpStdioClient::CallTool(
    std::string_view tool_name, std::string_view arguments_json,
    std::optional<std::chrono::milliseconds> timeout) {
  Impl& impl = *impl_;
  if (!impl.running) {
    return std::unexpected(
        impl.Error(McpErrorKind::kTransportClosed, "server is not running"));
  }
  if (tool_name.empty()) {
    return std::unexpected(impl.Error(McpErrorKind::kProtocolError,
                                     "tool name must be non-empty"));
  }
  auto valid_arguments = ValidateMcpArguments(arguments_json);
  if (!valid_arguments.has_value()) {
    auto error = valid_arguments.error();
    error.server = impl.config.name;
    return std::unexpected(std::move(error));
  }
  std::string params = R"({"name":)";
  AppendEscapedJsonString(params, tool_name);
  params += R"(,"arguments":)";
  params += arguments_json.empty() ? "{}" : arguments_json;
  params.push_back('}');

  auto response = impl.Request("tools/call", params,
                               timeout.value_or(impl.config.request_timeout));
  if (!response.has_value()) {
    return std::unexpected(std::move(response.error()));
  }
  auto parsed = ParseCallToolResult(response->result_json);
  if (!parsed.has_value()) {
    auto error = parsed.error();
    error.server = impl.config.name;
    return std::unexpected(std::move(error));
  }
  return parsed;
}

void McpStdioClient::Stop(std::chrono::milliseconds grace) {
  impl_->Stop(grace);
}

std::string McpQualifiedToolName(std::string_view server, std::string_view tool) {
  std::string name = "mcp__";
  name.append(server);
  name.append("__");
  name.append(tool);
  return name;
}

Status RegisterMcpTools(ToolPipeline& pipeline, McpStdioClient& client) {
  if (!client.Running()) {
    return Fail(ErrorCode::kInvalidArgument,
                "cannot register tools from a stopped MCP server '" +
                    client.ServerName() + "'");
  }
  const std::string& server = client.ServerName();
  std::vector<std::string> names;
  names.reserve(client.Tools().size());
  for (const McpToolDescriptor& tool : client.Tools()) {
    names.push_back(McpQualifiedToolName(server, tool.name));
    if (pipeline.HasTool(names.back())) {
      return Fail(ErrorCode::kAlreadyExists,
                  "MCP tool '" + names.back() + "' conflicts with an existing tool");
    }
  }
  for (std::size_t index = 0; index < client.Tools().size(); ++index) {
    const McpToolDescriptor& tool = client.Tools()[index];
    std::string qualified = names[index];
    DynamicTool dynamic;
    dynamic.schema = pike::ai::ToolSchema{
        .name = qualified,
        .description = tool.description,
        .parameters_json = tool.input_schema_json,
    };
    dynamic.handler =
        [&client, tool_name = tool.name,
         server_name = server](const ToolCallRequest& request)
        -> pike::Result<std::string> {
      auto result = client.CallTool(tool_name, request.arguments);
      if (!result.has_value()) {
        auto error = result.error();
        return std::unexpected(error.ToError());
      }
      if (result->is_error) {
        std::string message = "MCP tool '" + server_name + "__" + tool_name +
                              "' reported an error";
        if (!result->content_text.empty()) {
          message += ": ";
          message += result->content_text;
        }
        return std::unexpected(
            MakeError(ErrorCode::kToolExecutionFailed, std::move(message)));
      }
      if (!result->content_text.empty()) {
        return result->content_text;
      }
      if (!result->structured_json.empty()) {
        return result->structured_json;
      }
      return std::string{};
    };
    const Status registered = pipeline.RegisterTool(std::move(dynamic));
    if (!registered.has_value()) {
      // Best-effort rollback keeps the catalog unchanged on a late conflict.
      for (std::size_t rollback = 0; rollback < index; ++rollback) {
        (void)pipeline.UnregisterTool(names[rollback]);
      }
      return registered;
    }
  }
  return Ok();
}

}  // namespace pike::tools
