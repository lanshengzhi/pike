#pragma once

#include "TestUtils.hpp"

#include <optional>
#include <string>
#include <utility>

namespace pike::test {

struct MockProviderEnvironment {
  struct Script {
    std::optional<std::string> models{};
    std::optional<std::string> sse{HelloFixturePath()};
    std::optional<std::string> sse_directory{};
    std::optional<std::string> error{};
    std::optional<std::string> mcp_config{};
  };

  MockProviderEnvironment(const std::string& workspace,
                          const std::string& config)
      : MockProviderEnvironment(workspace, config, Script{}) {}

  MockProviderEnvironment(const std::string& workspace,
                          const std::string& config, Script script)
      : models("PIKE_MOCK_MODELS", std::move(script.models)),
        sse("PIKE_MOCK_SSE", std::move(script.sse)),
        sse_directory("PIKE_MOCK_SSE_DIR", std::move(script.sse_directory)),
        error("PIKE_MOCK_ERROR", std::move(script.error)),
        config_dir("PIKE_CONFIG_DIR", config),
        workspace_dir("PIKE_WORKSPACE", workspace),
        mcp_config("PIKE_MCP_CONFIG", std::move(script.mcp_config)) {}

  ScopedEnv provider{"PIKE_PROVIDER", "mock"};
  ScopedEnv models;
  ScopedEnv sse;
  ScopedEnv sse_directory;
  ScopedEnv error;
  ScopedEnv config_dir;
  ScopedEnv workspace_dir;
  ScopedEnv mcp_config;
};

}  // namespace pike::test
