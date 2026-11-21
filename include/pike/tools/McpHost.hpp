#pragma once

#include "pike/support/Result.hpp"
#include "pike/tools/McpPeer.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string_view>

namespace pike {

class EventLoop;
class HttpClient;

}  // namespace pike

namespace pike::tools {

struct McpConfig;
struct LoadMcpConfigOptions;
class ToolPipeline;

// Owns all configured MCP server clients (stdio and Streamable-HTTP) and
// their dynamic tool registration on a ToolPipeline.
//
// Start() takes the target ToolPipeline by reference so lexical and member
// destruction order guarantees McpHost destroys before ToolPipeline; on
// Stop() or destruction, every registered mcp__<server>__<tool> entry is
// unregistered from the pipeline before any client stops, so dynamic tool
// handlers never outlive their backing MCP client.
class McpHost {
 public:
  using OAuthPromptCallback =
      std::function<void(std::string_view server_name, std::string_view url)>;

  McpHost() noexcept;
  ~McpHost();
  McpHost(McpHost&&) noexcept;
  McpHost& operator=(McpHost&&) noexcept;
  McpHost(const McpHost&) = delete;
  McpHost& operator=(const McpHost&) = delete;

  using StartCallback = std::function<void(Result<McpHost>)>;

  // Starts every server in `config` asynchronously on `loop` and registers
  // its discovered tools on `pipeline`. Streamable-HTTP servers reuse
  // `shared_http` when non-null (so PIKE_TRACE orders provider and MCP
  // transfers together); otherwise McpHost creates and owns an HttpClient on
  // demand. On any startup or registration failure, every tool registered so
  // far is unregistered and every started server is stopped before delivering
  // the error.
  [[nodiscard]] static McpOperation Start(
      pike::EventLoop& loop, ToolPipeline& pipeline, const McpConfig& config,
      StartCallback on_complete, pike::HttpClient* shared_http = nullptr,
      OAuthPromptCallback on_oauth = {});

  // Loads MCP configuration via LoadMcpConfig() and starts all configured
  // servers asynchronously on `pipeline`.
  [[nodiscard]] static McpOperation StartFromEnv(
      pike::EventLoop& loop, ToolPipeline& pipeline, StartCallback on_complete,
      pike::HttpClient* shared_http = nullptr,
      OAuthPromptCallback on_oauth = {},
      const LoadMcpConfigOptions* config_options = nullptr);

  // Unregisters every MCP tool from the attached ToolPipeline and stops all
  // running MCP clients. Safe to call repeatedly.
  void Stop() noexcept;

  [[nodiscard]] std::size_t ServerCount() const noexcept;
  [[nodiscard]] std::size_t ToolCount() const noexcept;
  [[nodiscard]] bool HasTools() const noexcept { return ToolCount() > 0; }

 private:
  struct Impl;
  explicit McpHost(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
