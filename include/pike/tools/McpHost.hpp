#pragma once

#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"
#include "pike/tools/McpPeer.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike {

class EventLoop;
class HttpClient;

}  // namespace pike

namespace pike::tools {

class ToolPipeline;

enum class McpServerState : std::uint8_t {
  kConnected = 0,
  kDisabled,
  kFailed,
  kNeedsAuth,
};

struct McpServerSnapshot {
  std::string name{};
  McpConfigScope scope{McpConfigScope::kUser};
  std::string source_path{};
  std::string override_path{};
  McpTransport transport{McpTransport::kStdio};
  bool enabled{true};
  ToolExposure exposure{ToolExposure::kCodemode};
  McpServerState state{McpServerState::kDisabled};
  std::size_t tool_count{0};
  std::vector<std::string> tool_names{};
  bool has_resources{false};
  std::string summary{};
  std::string error_message{};
  std::string authorization_url{};
};

// Owns all configured MCP server clients (stdio and Streamable-HTTP) and
// their dynamic tool + resource tool registrations on a ToolPipeline.
//
// Start() takes the target ToolPipeline by reference so lexical and member
// destruction order guarantees McpHost destroys before ToolPipeline; on
// Stop() or destruction, every registered MCP tool and resource tool is
// unregistered from the pipeline before any client stops, so dynamic tool
// handlers never outlive their backing MCP client.
class McpHost {
 public:
  using OAuthPromptCallback =
      std::function<void(std::string_view server_name, std::string_view url)>;

  struct StartOptions {
    pike::HttpClient* shared_http{nullptr};
    OAuthPromptCallback on_oauth{};
    // When true (default), any server startup failure aborts Start() and rolls
    // back all started servers. When false (interactive/CLI runtime), failed or
    // needs-auth servers are recorded in ServerSnapshots() while healthy
    // servers remain connected.
    bool fail_fast{true};
  };

  McpHost() noexcept;
  ~McpHost();
  McpHost(McpHost&&) noexcept;
  McpHost& operator=(McpHost&&) noexcept;
  McpHost(const McpHost&) = delete;
  McpHost& operator=(const McpHost&) = delete;

  using StartCallback = std::move_only_function<void(Result<McpHost>)>;

  [[nodiscard]] static McpOperation Start(
      pike::EventLoop& loop, ToolPipeline& pipeline, const McpConfig& config,
      StartCallback on_complete, pike::HttpClient* shared_http = nullptr,
      OAuthPromptCallback on_oauth = {}, bool fail_fast = true);

  [[nodiscard]] static McpOperation StartFromEnv(
      pike::EventLoop& loop, ToolPipeline& pipeline, StartCallback on_complete,
      pike::HttpClient* shared_http = nullptr,
      OAuthPromptCallback on_oauth = {},
      const LoadMcpConfigOptions* config_options = nullptr,
      bool fail_fast = true);

  // Unregisters every MCP tool from the attached ToolPipeline and stops all
  // running MCP clients. Safe to call repeatedly.
  void Stop() noexcept;

  [[nodiscard]] std::size_t ServerCount() const noexcept;
  [[nodiscard]] std::size_t ToolCount() const noexcept;
  [[nodiscard]] bool HasTools() const noexcept { return ToolCount() > 0; }

  // Per-server status snapshots (connected, disabled, failed, needs-auth).
  [[nodiscard]] std::vector<McpServerSnapshot> ServerSnapshots() const;

  // Renders the system-prompt MCP Servers section for connected non-hidden
  // servers (empty when none are visible).
  [[nodiscard]] std::string RenderMcpServersSection() const;

  // Returns the configured HTTP URL for a named HTTP server, if any.
  [[nodiscard]] std::optional<std::string> ServerHttpUrl(
      std::string_view server_name) const;

  // Updates exposure mode live for one server's already-registered tools and
  // re-evaluates MCP auto-activation on the pipeline.
  [[nodiscard]] Status SetServerExposure(std::string_view server_name,
                                         ToolExposure exposure);

  // Disables and disconnects a single server live, unregistering its tools.
  [[nodiscard]] Status DisableServer(std::string_view server_name);

  // Reconnects one named server (or all enabled servers when `server_name` is
  // empty) using the stored config (updating `enabled = true` if enabling a
  // single server).
  [[nodiscard]] McpOperation StartReconnect(
      pike::EventLoop& loop, std::string_view server_name,
      std::move_only_function<void(Status)> on_complete,
      bool enable_if_disabled = false);

 private:
  struct Impl;
  explicit McpHost(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
