#pragma once

#include <doctest/doctest.h>
#include <glaze/glaze.hpp>

#include "pike/support/EventLoop.hpp"
#include "pike/support/HttpClient.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/BashDetailsWire.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpHost.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <chrono>
#include <memory>
#include <optional>
#include <span>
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

inline tools::bash_kernel::BashDetailsWire ParseBashDetailsJson(
    std::string_view json) {
  glz::generic_u64 doc{};
  INFO(json);
  REQUIRE(!glz::read_json(doc, json));
  REQUIRE(doc.is_object());
  CHECK_FALSE(doc.contains("output"));
  tools::bash_kernel::BashDetailsWire wire{};
  REQUIRE(!glz::read_json(wire, json));
  return wire;
}

inline tools::bash_kernel::BashDetailsWire ParseBashDetails(
    const tools::ToolOutcome& outcome) {
  REQUIRE(outcome.structured_json.has_value());
  return ParseBashDetailsJson(*outcome.structured_json);
}

}  // namespace pike::test
