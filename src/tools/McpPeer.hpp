#pragma once

#include "pike/ai/ModelMessage.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/LifetimeGuard.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"
#include "pike/support/Version.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace pike::tools {

// ---- Async Bridges ----------------------------------------------------------

namespace detail {

// Completes a synchronous early-return AsyncOp on `loop` after invoking `cb`.
template <typename T, typename Callback>
[[nodiscard]] pike::AsyncOp CompleteNow(pike::EventLoop& loop, Callback& cb,
                                        T value) {
  const pike::OpId op = loop.CreateOp();
  if (auto done = std::move(cb)) {
    done(std::move(value));
  }
  loop.Complete(op);
  return pike::AsyncOp{.op = op};
}

// Runs `task` via `pike::StartTask` and bridges `.Cancel()` to destroy the
// coroutine frame (RAII-cancelling its active child op) and deliver `on_cancel`
// to `on_complete`.
template <typename T, typename OnCancel>
[[nodiscard]] pike::AsyncOp LaunchCancelableTask(
    pike::EventLoop& loop, pike::Task<T> task,
    std::move_only_function<void(T)> on_complete, OnCancel&& on_cancel) {
  struct Bridge {
    std::move_only_function<void(T)> cb{};
    std::decay_t<OnCancel> cancel_fn;
    bool done{false};
    pike::AsyncOp inner{};
  };

  auto bridge = std::make_shared<Bridge>(Bridge{
      std::move(on_complete), std::forward<OnCancel>(on_cancel), false, {}});
  bridge->inner = pike::StartTask<T>(loop, std::move(task), [bridge](T result) {
    if (bridge->done) {
      return;
    }
    bridge->done = true;
    bridge->inner = {};
    if (auto cb = std::move(bridge->cb)) {
      cb(std::move(result));
    }
  });
  const pike::OpId op = bridge->inner.op;
  if (bridge->done) {
    return pike::AsyncOp{.op = op};
  }
  return pike::AsyncOp{
      .op = op,
      .cancel =
          [bridge]() {
            if (bridge->done) {
              return;
            }
            bridge->done = true;
            auto inner = std::exchange(bridge->inner, {});
            inner.Cancel();
            auto cb = std::move(bridge->cb);
            using CancelRet = std::invoke_result_t<decltype(bridge->cancel_fn)>;
            if constexpr (std::is_same_v<CancelRet, std::optional<T>>) {
              if (auto val = bridge->cancel_fn(); cb && val.has_value()) {
                cb(std::move(*val));
              }
            } else {
              T val = bridge->cancel_fn();
              if (cb) {
                cb(std::move(val));
              }
            }
          },
  };
}

inline constexpr std::string_view kMcpInitPrefix =
    R"({"protocolVersion":"2025-06-18","capabilities":{"roots":{"listChanged":true}},"clientInfo":{"name":"pike","version":")";
inline constexpr std::string_view kMcpInitSuffix = R"("}})";

inline constexpr auto kMcpInitParamsBuf = [] {
  std::array<char, kMcpInitPrefix.size() + pike::kVersion.size() +
                       kMcpInitSuffix.size()>
      buf{};
  std::size_t pos = 0;
  for (const char c : kMcpInitPrefix) buf[pos++] = c;
  for (const char c : pike::kVersion) buf[pos++] = c;
  for (const char c : kMcpInitSuffix) buf[pos++] = c;
  return buf;
}();

}  // namespace detail

// ---- MCP JSON-RPC Protocol Contracts ----------------------------------------

enum class McpErrorKind : std::uint8_t {
  kProtocolError = 0,
  kTransportClosed,
  kTimeout,
  kRemoteError,
  kAuthRequired,
  kHttpError,
  kCancelled,
};

struct McpProtocolError {
  McpErrorKind kind{McpErrorKind::kProtocolError};
  std::string message{};
  std::string server{};
  std::int64_t json_rpc_code{0};
  std::string json_rpc_data{};
  long http_status{0};
  std::string authorization_url{};

  [[nodiscard]] pike::Error ToError() const;
};

template <typename T>
using McpResult = std::expected<T, McpProtocolError>;

inline constexpr std::string_view kMcpProtocolVersion = "2025-06-18";

inline constexpr int kMcpMethodNotFound = -32601;

inline constexpr std::string_view kMcpInitializeParams{
    detail::kMcpInitParamsBuf.data(), detail::kMcpInitParamsBuf.size()};

enum class McpIdKind : std::uint8_t { kNone = 0, kString, kNumber };

struct McpToolDescriptor {
  std::string name{};
  std::string description{};
  std::string input_schema_json{R"({"type":"object"})"};
  std::string output_schema_json{};
};

struct McpServerInfo {
  std::string name{};
  std::string version{};
  std::string protocol_version{};
  std::string instructions{};
  bool has_resources{false};
};

struct McpToolsPage {
  std::vector<McpToolDescriptor> tools{};
  std::string next_cursor{};
};

struct McpCallResult {
  bool is_error{false};
  std::string content_text{};
  std::vector<pike::ai::ContentBlock> content_blocks{};
  std::string structured_json{};
  std::string result_without_meta_json{};
  std::string raw_result_json{};
};

struct McpResourceDescriptor {
  std::string uri{};
  std::string name{};
  std::string title{};
  std::string description{};
  std::string mime_type{};
  std::optional<std::int64_t> size{};
};

struct McpResourceTemplateDescriptor {
  std::string uri_template{};
  std::string name{};
  std::string title{};
  std::string description{};
  std::string mime_type{};
};

struct McpResourceContent {
  std::string uri{};
  std::string mime_type{};
  std::string text{};
  std::string blob{};
  bool is_blob{false};
};

struct McpResourcesPage {
  std::vector<McpResourceDescriptor> resources{};
  std::string next_cursor{};
};

struct McpResourceTemplatesPage {
  std::vector<McpResourceTemplateDescriptor> templates{};
  std::string next_cursor{};
};

struct McpReadResourceResult {
  std::vector<McpResourceContent> contents{};
};

struct McpIncoming {
  enum class Kind : std::uint8_t { kResponse = 0, kRequest, kNotification };

  Kind kind{Kind::kResponse};
  McpIdKind id_kind{McpIdKind::kNone};
  std::string id{};
  bool id_is_null{false};
  std::string method{};
  std::string params_json{};
  std::string result_json{};
  bool has_error{false};
  std::int64_t error_code{0};
  std::string error_message{};
  std::string error_data_json{};
};

[[nodiscard]] bool IsMcpUiResource(std::string_view uri,
                                   std::string_view mime_type = {}) noexcept;

[[nodiscard]] std::string EncodeMcpToolsListParams(
    std::string_view next_cursor);
[[nodiscard]] std::string EncodeMcpReadResourceParams(std::string_view uri);
[[nodiscard]] McpResult<std::string> EncodeMcpCallToolParams(
    std::string_view tool_name, std::string_view arguments_json);
[[nodiscard]] McpResult<std::string> EncodeMcpRequest(
    std::int64_t id, std::string_view method,
    std::string_view params_json = {});
[[nodiscard]] McpResult<std::string> EncodeMcpNotification(
    std::string_view method, std::string_view params_json = {});
[[nodiscard]] McpResult<std::string> EncodeMcpErrorResponse(
    McpIdKind id_kind, std::string_view id, int code, std::string_view message);

[[nodiscard]] McpResult<McpIncoming> DecodeMcpFrame(std::string_view line);
[[nodiscard]] McpResult<void> ValidateMcpArguments(
    std::string_view arguments_json);
[[nodiscard]] McpResult<McpServerInfo> ParseInitializeResult(
    std::string_view result_json);
[[nodiscard]] McpResult<McpToolsPage> ParseToolsListResult(
    std::string_view result_json);
[[nodiscard]] McpResult<McpCallResult> ParseCallToolResult(
    std::string_view result_json);
[[nodiscard]] McpResult<McpResourcesPage> ParseResourcesListResult(
    std::string_view result_json);
[[nodiscard]] McpResult<McpResourceTemplatesPage>
ParseResourceTemplatesListResult(std::string_view result_json);
[[nodiscard]] McpResult<McpReadResourceResult> ParseReadResourceResult(
    std::string_view result_json);

// ---- MCP Peer (Transport-Neutral Conversation State Machine) ----------------

enum class McpViolationPolicy : std::uint8_t {
  kTolerate = 0,  // Per-exchange failure (Streamable HTTP).
  kEnd,           // Fatal conversation termination (stdio pipe).
};

enum class McpRequestKind : std::uint8_t {
  kInitialize = 0,
  kNormal,
};

using McpExchangeCallback =
    std::move_only_function<void(McpResult<McpIncoming>)>;
using McpExchange = std::function<pike::AsyncOp(
    std::int64_t id, McpRequestKind kind, std::string_view method,
    std::string_view frame, std::chrono::milliseconds timeout,
    McpExchangeCallback on_complete)>;

using McpNotifyCallback = std::move_only_function<void(McpResult<void>)>;
using McpNotify =
    std::function<pike::AsyncOp(std::string_view frame, McpNotifyCallback)>;

[[nodiscard]] bool IsPortableMcpServerName(std::string_view name) noexcept;
[[nodiscard]] McpResult<void> ValidateMcpTimeouts(
    std::chrono::milliseconds initialize_timeout,
    std::chrono::milliseconds request_timeout);

class McpPeer {
 public:
  using CallToolCallback =
      std::move_only_function<void(McpResult<McpCallResult>)>;
  using ListResourcesCallback =
      std::move_only_function<void(McpResult<McpResourcesPage>)>;
  using ListResourceTemplatesCallback =
      std::move_only_function<void(McpResult<McpResourceTemplatesPage>)>;
  using ReadResourceCallback =
      std::move_only_function<void(McpResult<McpReadResourceResult>)>;

  McpPeer(std::string server_name, McpViolationPolicy policy);
  ~McpPeer() = default;
  McpPeer(const McpPeer&) = delete;
  McpPeer& operator=(const McpPeer&) = delete;
  McpPeer(McpPeer&&) = delete;
  McpPeer& operator=(McpPeer&&) = delete;

  void Reset(std::string server_name, McpViolationPolicy policy);
  [[nodiscard]] pike::WeakHandle<McpPeer> Weak() const noexcept {
    return lifetime_.Weak();
  }

  [[nodiscard]] const std::string& ServerName() const noexcept {
    return server_name_;
  }
  [[nodiscard]] bool Running() const noexcept { return running_; }
  [[nodiscard]] bool Ended() const noexcept { return ended_; }
  [[nodiscard]] const McpServerInfo& Info() const noexcept { return info_; }
  [[nodiscard]] bool HasResources() const noexcept {
    return info_.has_resources;
  }
  [[nodiscard]] const std::string& Instructions() const noexcept {
    return info_.instructions;
  }
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools() const noexcept {
    return tools_;
  }
  [[nodiscard]] const std::optional<McpProtocolError>& TerminalError()
      const noexcept {
    return terminal_error_;
  }

  void MarkRunning();
  void MarkEnded();
  void Fail(McpProtocolError error);

  // Shared transport-neutral handshake and discovery coroutines.
  [[nodiscard]] static pike::Task<McpResult<void>> InitializeHandshake(
      pike::WeakHandle<McpPeer> peer, McpExchange exchange, McpNotify notify,
      std::chrono::milliseconds initialize_timeout);

  [[nodiscard]] static pike::Task<McpResult<void>> DiscoverTools(
      pike::WeakHandle<McpPeer> peer, McpExchange exchange,
      std::chrono::milliseconds timeout);

  [[nodiscard]] static pike::Task<McpResult<void>> InitializeAndDiscover(
      pike::WeakHandle<McpPeer> peer, McpExchange exchange, McpNotify notify,
      std::chrono::milliseconds initialize_timeout,
      std::chrono::milliseconds request_timeout);

  [[nodiscard]] pike::AsyncOp StartCallTool(std::string_view tool_name,
                                            std::string_view arguments_json,
                                            std::chrono::milliseconds timeout,
                                            McpExchange exchange,
                                            CallToolCallback on_complete);

  [[nodiscard]] pike::AsyncOp StartListResources(
      std::string_view cursor, std::chrono::milliseconds timeout,
      McpExchange exchange, ListResourcesCallback on_complete);

  [[nodiscard]] pike::AsyncOp StartListResourceTemplates(
      std::string_view cursor, std::chrono::milliseconds timeout,
      McpExchange exchange, ListResourceTemplatesCallback on_complete);

  [[nodiscard]] pike::AsyncOp StartReadResource(
      std::string_view uri, std::chrono::milliseconds timeout,
      McpExchange exchange, ReadResourceCallback on_complete);

  [[nodiscard]] McpResult<McpIncoming> MatchResponse(std::int64_t pending_id,
                                                     McpIncoming frame);
  [[nodiscard]] McpProtocolError RejectIncoming(McpProtocolError error);
  [[nodiscard]] McpProtocolError Error(McpErrorKind kind,
                                       std::string message) const;

 private:
  [[nodiscard]] pike::AsyncOp StartRequest(std::string_view method,
                                           std::string_view params,
                                           McpRequestKind kind,
                                           std::chrono::milliseconds timeout,
                                           const McpExchange& exchange,
                                           McpExchangeCallback on_complete);

  template <typename T, typename ParseFn>
  [[nodiscard]] pike::AsyncOp StartParsedRequest(
      std::string_view method, std::string_view params,
      std::chrono::milliseconds timeout, const McpExchange& exchange,
      ParseFn&& parse,
      std::move_only_function<void(McpResult<T>)> on_complete) {
    return StartRequest(
        method, params, McpRequestKind::kNormal, timeout, exchange,
        [this, parse = std::forward<ParseFn>(parse),
         cb = std::move(on_complete)](McpResult<McpIncoming> reply) mutable {
          if (!cb) return;
          if (!reply.has_value()) {
            cb(std::unexpected(std::move(reply.error())));
            return;
          }
          auto parsed = parse(reply->result_json);
          if (!parsed.has_value()) {
            cb(std::unexpected(Attribute(std::move(parsed.error()))));
            return;
          }
          cb(std::move(*parsed));
        });
  }

  [[nodiscard]] McpProtocolError Attribute(McpProtocolError error) const;

  std::string server_name_{};
  McpViolationPolicy policy_{McpViolationPolicy::kTolerate};
  McpServerInfo info_{};
  std::vector<McpToolDescriptor> tools_{};
  std::int64_t next_id_{1};
  bool running_{false};
  bool ended_{false};
  std::optional<McpProtocolError> terminal_error_{};
  pike::LifetimeOwner<McpPeer> lifetime_{this};
};

// ---- Tool Source & Pipeline Registration ------------------------------------

class McpToolSource {
 public:
  using CallToolCallback = McpPeer::CallToolCallback;
  using ListResourcesCallback = McpPeer::ListResourcesCallback;
  using ListResourceTemplatesCallback = McpPeer::ListResourceTemplatesCallback;
  using ReadResourceCallback = McpPeer::ReadResourceCallback;

  virtual ~McpToolSource() = default;

  [[nodiscard]] virtual bool Running() const noexcept = 0;
  [[nodiscard]] virtual const std::string& ServerName() const noexcept = 0;
  [[nodiscard]] virtual const std::vector<McpToolDescriptor>& Tools()
      const noexcept = 0;
  [[nodiscard]] virtual bool HasResources() const noexcept { return false; }
  [[nodiscard]] virtual const std::string& Instructions() const noexcept {
    static const std::string kEmpty;
    return kEmpty;
  }

  [[nodiscard]] virtual pike::AsyncOp StartCallTool(
      std::string_view tool_name, std::string_view arguments_json,
      CallToolCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) = 0;

  [[nodiscard]] virtual pike::AsyncOp StartListResources(
      std::string_view cursor, ListResourcesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) = 0;

  [[nodiscard]] virtual pike::AsyncOp StartListResourceTemplates(
      std::string_view cursor, ListResourceTemplatesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) = 0;

  [[nodiscard]] virtual pike::AsyncOp StartReadResource(
      std::string_view uri, ReadResourceCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) = 0;
};

class McpPeerClientBase : public McpToolSource {
 public:
  [[nodiscard]] bool Running() const noexcept override {
    return Peer().Running();
  }
  [[nodiscard]] const std::string& ServerName() const noexcept override {
    return Peer().ServerName();
  }
  [[nodiscard]] bool HasResources() const noexcept override {
    return Peer().HasResources();
  }
  [[nodiscard]] const std::string& Instructions() const noexcept override {
    return Peer().Instructions();
  }
  [[nodiscard]] const std::vector<McpToolDescriptor>& Tools()
      const noexcept override {
    return Peer().Tools();
  }

  [[nodiscard]] pike::AsyncOp StartCallTool(
      std::string_view tool_name, std::string_view arguments_json,
      CallToolCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] pike::AsyncOp StartListResources(
      std::string_view cursor, ListResourcesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] pike::AsyncOp StartListResourceTemplates(
      std::string_view cursor, ListResourceTemplatesCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

  [[nodiscard]] pike::AsyncOp StartReadResource(
      std::string_view uri, ReadResourceCallback on_complete,
      std::optional<std::chrono::milliseconds> timeout = std::nullopt) override;

 protected:
  [[nodiscard]] virtual pike::EventLoop& PeerLoop() const noexcept = 0;
  [[nodiscard]] virtual McpPeer& Peer() noexcept = 0;
  [[nodiscard]] virtual const McpPeer& Peer() const noexcept = 0;
  [[nodiscard]] virtual std::chrono::milliseconds DefaultRequestTimeout()
      const noexcept = 0;
  [[nodiscard]] virtual McpExchange MakePeerExchange() = 0;
};

[[nodiscard]] std::string McpNamespace(std::string_view server);
[[nodiscard]] std::string McpServerSummary(std::string_view description,
                                           std::string_view instructions);
[[nodiscard]] std::string McpQualifiedToolName(
    std::string_view server, std::string_view tool,
    const std::function<bool(std::string_view)>& is_taken = {});
[[nodiscard]] ToolExposure ResolveMcpToolExposure(
    ToolExposure server_exposure,
    const std::vector<std::pair<std::string, ToolExposure>>& tool_exposure,
    std::string_view raw_tool_name);

struct McpToolRegistrationOptions {
  ToolExposure default_exposure{ToolExposure::kDirect};
  std::vector<std::pair<std::string, ToolExposure>> tool_exposure{};
  std::string server_description{};
  std::vector<std::string>* registered_names_out{nullptr};
};

[[nodiscard]] Status RegisterMcpTools(
    ToolPipeline& pipeline, McpToolSource& source,
    const McpToolRegistrationOptions& options = {});

[[nodiscard]] Result<std::vector<std::string>> RegisterMcpResourceTools(
    pike::EventLoop& loop, ToolPipeline& pipeline,
    std::vector<McpToolSource*> resource_sources, ToolExposure exposure);

}  // namespace pike::tools
