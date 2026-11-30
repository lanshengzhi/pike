#pragma once

#include "McpHttpClient.hpp"
#include "McpOAuth.hpp"
#include "McpStdioClient.hpp"
#include "McpToolSource.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::test {

// The callback owns the result slot so a timed-out operation can still
// deliver its completion after the caller returns.
template <typename ResultType, typename Start>
ResultType RunOpSync(EventLoop& loop, Start start,
                     std::chrono::milliseconds timeout, ResultType on_timeout) {
  auto result = std::make_shared<std::optional<ResultType>>();
  const auto started =
      start([result](ResultType value) { result->emplace(std::move(value)); });
  if (!result->has_value()) {
    OpId op;
    if constexpr (requires { started.op; }) {
      op = started.op;
    } else {
      op = started;
    }
    (void)loop.RunUntil(op, EventLoop::Now() + timeout);
  }
  return std::move(*result).value_or(std::move(on_timeout));
}

inline std::vector<tools::ToolOutcome> ExecuteBatchSync(
    EventLoop& loop, tools::ToolPipeline& pipeline,
    std::span<const tools::ToolCallRequest> calls,
    tools::ToolBatchContext context,
    std::chrono::milliseconds timeout = std::chrono::seconds{60}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return pipeline.StartBatch(calls, std::move(context),
                                   std::move(complete));
      },
      timeout, std::vector<tools::ToolOutcome>{});
}

inline std::vector<tools::ToolOutcome> ExecuteBatchSync(
    EventLoop& loop, tools::ToolPipeline& pipeline,
    std::span<const tools::ToolCallRequest> calls,
    std::chrono::milliseconds timeout = std::chrono::seconds{60}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return pipeline.StartBatch(calls, std::move(complete));
      },
      timeout, std::vector<tools::ToolOutcome>{});
}

template <typename T = void>
tools::McpResult<T> McpTimeout(std::string message) {
  return std::unexpected(tools::McpProtocolError{
      .kind = tools::McpErrorKind::kTimeout, .message = std::move(message)});
}

inline tools::McpResult<void> StartMcpStdioSync(
    EventLoop& loop, tools::McpStdioClient& client,
    tools::McpServerConfig config,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return client.Start(std::move(config), std::move(complete));
      },
      timeout, McpTimeout("McpStdioClient::Start timed out in test"));
}

inline tools::McpResult<void> StartMcpHttpSync(
    EventLoop& loop, tools::McpHttpClient& client,
    tools::McpHttpServerConfig config,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return client.Start(std::move(config), std::move(complete));
      },
      timeout, McpTimeout("McpHttpClient::Start timed out in test"));
}

inline tools::McpResult<tools::McpCallResult> CallMcpToolSync(
    EventLoop& loop, tools::McpToolSource& source, std::string_view tool_name,
    std::string_view arguments_json,
    std::optional<std::chrono::milliseconds> timeout = std::nullopt,
    std::chrono::milliseconds pump_timeout = std::chrono::seconds{30}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return source.StartCallTool(tool_name, arguments_json,
                                    std::move(complete), timeout);
      },
      pump_timeout,
      McpTimeout<tools::McpCallResult>(
          "McpToolSource::StartCallTool timed out in test"));
}

inline Result<tools::McpHost> StartMcpHostSync(
    EventLoop& loop, tools::ToolPipeline& pipeline,
    const tools::McpConfig& config, HttpClient* shared_http = nullptr,
    tools::McpHost::OAuthPromptCallback on_oauth = {},
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  return RunOpSync<Result<tools::McpHost>>(
      loop,
      [&](auto complete) {
        return tools::McpHost::Start(
            loop, pipeline, config, std::move(complete),
            {.shared_http = shared_http, .on_oauth = std::move(on_oauth)});
      },
      timeout, Fail(ErrorCode::kTimeout, "McpHost::Start timed out in test"));
}

inline tools::McpResult<std::unique_ptr<tools::McpOAuthSession>>
OpenMcpOAuthSync(EventLoop& loop, std::string server_name,
                 std::string server_url, tools::McpOAuthConfig config,
                 std::string credential_store_path = {},
                 tools::McpOAuthSession::AuthorizationPresenter presenter = {},
                 std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return tools::McpOAuthSession::StartOpen(
            loop, std::move(server_name), std::move(server_url),
            std::move(config), std::move(complete),
            std::move(credential_store_path), std::move(presenter));
      },
      timeout,
      McpTimeout<std::unique_ptr<tools::McpOAuthSession>>(
          "McpOAuthSession::StartOpen timed out in test"));
}

inline tools::McpResult<std::string> PrepareBearerSync(
    EventLoop& loop, tools::McpOAuthSession& session,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return session.StartPrepareBearerHeader(std::move(complete));
      },
      timeout,
      McpTimeout<std::string>("PrepareBearerHeader timed out in test"));
}

inline tools::McpResult<void> RecoverUnauthorizedSync(
    EventLoop& loop, tools::McpOAuthSession& session,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  return RunOpSync(
      loop,
      [&](auto complete) {
        return session.StartRecoverFromUnauthorized(std::move(complete));
      },
      timeout, McpTimeout("RecoverFromUnauthorized timed out in test"));
}

}  // namespace pike::test
