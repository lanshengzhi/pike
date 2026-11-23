#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "McpHttpClient.hpp"
#include "McpOAuth.hpp"
#include "McpPeer.hpp"
#include "McpStdioClient.hpp"
#include "McpToolSource.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::test {

inline std::vector<pike::tools::ToolOutcome> ExecuteBatchSync(
    pike::EventLoop& loop, pike::tools::ToolPipeline& pipeline,
    std::span<const pike::tools::ToolCallRequest> calls,
    pike::tools::ToolBatchContext context,
    std::chrono::milliseconds timeout = std::chrono::seconds{60}) {
  std::optional<std::vector<pike::tools::ToolOutcome>> outcomes{};
  const pike::OpId op = pipeline.StartBatch(
      calls, std::move(context),
      [&outcomes](std::vector<pike::tools::ToolOutcome> res) {
        outcomes = std::move(res);
      });
  if (!outcomes.has_value()) {
    (void)loop.RunUntil(op, pike::EventLoop::Now() + timeout);
  }
  return outcomes.has_value() ? std::move(*outcomes)
                              : std::vector<pike::tools::ToolOutcome>{};
}

inline std::vector<pike::tools::ToolOutcome> ExecuteBatchSync(
    pike::EventLoop& loop, pike::tools::ToolPipeline& pipeline,
    std::span<const pike::tools::ToolCallRequest> calls,
    std::chrono::milliseconds timeout = std::chrono::seconds{60}) {
  std::optional<std::vector<pike::tools::ToolOutcome>> outcomes{};
  const pike::OpId op = pipeline.StartBatch(
      calls, [&outcomes](std::vector<pike::tools::ToolOutcome> res) {
        outcomes = std::move(res);
      });
  if (!outcomes.has_value()) {
    (void)loop.RunUntil(op, pike::EventLoop::Now() + timeout);
  }
  return outcomes.has_value() ? std::move(*outcomes)
                              : std::vector<pike::tools::ToolOutcome>{};
}

inline pike::tools::McpResult<void> StartMcpStdioSync(
    pike::EventLoop& loop, pike::tools::McpStdioClient& client,
    pike::tools::McpServerConfig config,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  std::optional<pike::tools::McpResult<void>> result{};
  auto op = client.Start(
      std::move(config),
      [&result](pike::tools::McpResult<void> res) { result = std::move(res); });
  if (!result.has_value()) {
    (void)loop.RunUntil(op.op, pike::EventLoop::Now() + timeout);
  }
  return result.has_value()
             ? std::move(*result)
             : std::unexpected(pike::tools::McpProtocolError{
                   .kind = pike::tools::McpErrorKind::kTimeout,
                   .message = "McpStdioClient::Start timed out in test"});
}

inline pike::tools::McpResult<void> StartMcpHttpSync(
    pike::EventLoop& loop, pike::tools::McpHttpClient& client,
    pike::tools::McpHttpServerConfig config,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  std::optional<pike::tools::McpResult<void>> result{};
  auto op = client.Start(
      std::move(config),
      [&result](pike::tools::McpResult<void> res) { result = std::move(res); });
  if (!result.has_value()) {
    (void)loop.RunUntil(op.op, pike::EventLoop::Now() + timeout);
  }
  return result.has_value()
             ? std::move(*result)
             : std::unexpected(pike::tools::McpProtocolError{
                   .kind = pike::tools::McpErrorKind::kTimeout,
                   .message = "McpHttpClient::Start timed out in test"});
}

inline pike::tools::McpResult<pike::tools::McpCallResult> CallMcpToolSync(
    pike::EventLoop& loop, pike::tools::McpToolSource& source,
    std::string_view tool_name, std::string_view arguments_json,
    std::optional<std::chrono::milliseconds> timeout = std::nullopt,
    std::chrono::milliseconds pump_timeout = std::chrono::seconds{30}) {
  std::optional<pike::tools::McpResult<pike::tools::McpCallResult>> result{};
  auto op = source.StartCallTool(
      tool_name, arguments_json,
      [&result](pike::tools::McpResult<pike::tools::McpCallResult> res) {
        result = std::move(res);
      },
      timeout);
  if (!result.has_value()) {
    (void)loop.RunUntil(op.op, pike::EventLoop::Now() + pump_timeout);
  }
  return result.has_value()
             ? std::move(*result)
             : std::unexpected(pike::tools::McpProtocolError{
                   .kind = pike::tools::McpErrorKind::kTimeout,
                   .message =
                       "McpToolSource::StartCallTool timed out in test"});
}

inline pike::Result<pike::tools::McpHost> StartMcpHostSync(
    pike::EventLoop& loop, pike::tools::ToolPipeline& pipeline,
    const pike::tools::McpConfig& config,
    pike::HttpClient* shared_http = nullptr,
    pike::tools::McpHost::OAuthPromptCallback on_oauth = {},
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  std::optional<pike::Result<pike::tools::McpHost>> result{};
  auto op = pike::tools::McpHost::Start(
      loop, pipeline, config,
      [&result](pike::Result<pike::tools::McpHost> res) {
        result = std::move(res);
      },
      pike::tools::McpHost::StartOptions{
          .shared_http = shared_http,
          .on_oauth = std::move(on_oauth),
      });
  if (!result.has_value()) {
    (void)loop.RunUntil(op.op, pike::EventLoop::Now() + timeout);
  }
  return result.has_value() ? std::move(*result)
                            : pike::Fail(pike::ErrorCode::kTimeout,
                                         "McpHost::Start timed out in test");
}

inline pike::tools::McpResult<std::unique_ptr<pike::tools::McpOAuthSession>>
OpenMcpOAuthSync(
    pike::EventLoop& loop, std::string server_name, std::string server_url,
    pike::tools::McpOAuthConfig config, std::string credential_store_path = {},
    pike::tools::McpOAuthSession::AuthorizationPresenter presenter = {},
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  std::optional<
      pike::tools::McpResult<std::unique_ptr<pike::tools::McpOAuthSession>>>
      result{};
  auto op = pike::tools::McpOAuthSession::StartOpen(
      loop, std::move(server_name), std::move(server_url), std::move(config),
      [&result](
          pike::tools::McpResult<std::unique_ptr<pike::tools::McpOAuthSession>>
              res) { result = std::move(res); },
      std::move(credential_store_path), std::move(presenter));
  if (!result.has_value()) {
    (void)loop.RunUntil(op.op, pike::EventLoop::Now() + timeout);
  }
  return result.has_value()
             ? std::move(*result)
             : std::unexpected(pike::tools::McpProtocolError{
                   .kind = pike::tools::McpErrorKind::kTimeout,
                   .message = "McpOAuthSession::StartOpen timed out in test"});
}

inline pike::tools::McpResult<std::string> PrepareBearerSync(
    pike::EventLoop& loop, pike::tools::McpOAuthSession& session,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  std::optional<pike::tools::McpResult<std::string>> result{};
  auto op = session.StartPrepareBearerHeader(
      [&result](pike::tools::McpResult<std::string> res) {
        result = std::move(res);
      });
  if (!result.has_value()) {
    (void)loop.RunUntil(op.op, pike::EventLoop::Now() + timeout);
  }
  return result.has_value()
             ? std::move(*result)
             : std::unexpected(pike::tools::McpProtocolError{
                   .kind = pike::tools::McpErrorKind::kTimeout,
                   .message = "PrepareBearerHeader timed out in test"});
}

inline pike::tools::McpResult<void> RecoverUnauthorizedSync(
    pike::EventLoop& loop, pike::tools::McpOAuthSession& session,
    std::chrono::milliseconds timeout = std::chrono::seconds{30}) {
  std::optional<pike::tools::McpResult<void>> result{};
  auto op = session.StartRecoverFromUnauthorized(
      [&result](pike::tools::McpResult<void> res) { result = std::move(res); });
  if (!result.has_value()) {
    (void)loop.RunUntil(op.op, pike::EventLoop::Now() + timeout);
  }
  return result.has_value()
             ? std::move(*result)
             : std::unexpected(pike::tools::McpProtocolError{
                   .kind = pike::tools::McpErrorKind::kTimeout,
                   .message = "RecoverFromUnauthorized timed out in test"});
}

}  // namespace pike::test
