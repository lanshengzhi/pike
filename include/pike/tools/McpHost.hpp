#pragma once

#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"
#include "pike/tools/McpConfig.hpp"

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

[[nodiscard]] constexpr std::string_view McpServerStateToString(
    McpServerState state) noexcept {
  switch (state) {
    case McpServerState::kConnected:
      return "connected";
    case McpServerState::kDisabled:
      return "disabled";
    case McpServerState::kFailed:
      return "failed";
    case McpServerState::kNeedsAuth:
      return "needs-auth";
  }
  return "failed";
}

struct McpServerSnapshot {
  std::string name{};
  McpConfigScope scope{McpConfigScope::kUser};
  std::string source_path{};
  std::string override_path{};
  McpTransport transport{McpTransport::kStdio};
  bool enabled{true};
  ToolExposure exposure{ToolExposure::kDeferred};
  McpServerState state{McpServerState::kDisabled};
  std::size_t tool_count{0};
  std::vector<std::string> tool_names{};
  bool has_resources{false};
  std::string summary{};
  std::string error_message{};
  std::string authorization_url{};
  bool operator==(const McpServerSnapshot&) const = default;
};

using McpOAuthPromptCallback =
    std::function<void(std::string_view server_name, std::string_view url)>;

struct McpHostStartOptions {
  pike::HttpClient* shared_http{nullptr};
  McpOAuthPromptCallback on_oauth{};
  // Optional config-discovery options (used by StartFromEnv).
  const LoadMcpConfigOptions* config_options{nullptr};
  // When true (default), any server startup failure aborts Start() and rolls
  // back all started servers. When false (interactive/CLI runtime), failed or
  // needs-auth servers are recorded in ServerSnapshots() while healthy
  // servers remain connected.
  bool fail_fast{true};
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
  using OAuthPromptCallback = McpOAuthPromptCallback;
  using StartOptions = McpHostStartOptions;

  McpHost() noexcept;
  ~McpHost();
  McpHost(McpHost&&) noexcept;
  McpHost& operator=(McpHost&&) noexcept;
  McpHost(const McpHost&) = delete;
  McpHost& operator=(const McpHost&) = delete;

  using StartCallback = std::move_only_function<void(Result<McpHost>)>;

  [[nodiscard]] static pike::AsyncOp Start(pike::EventLoop& loop,
                                           ToolPipeline& pipeline,
                                           const McpConfig& config,
                                           StartCallback on_complete,
                                           StartOptions options = {});

  [[nodiscard]] static pike::AsyncOp StartFromEnv(pike::EventLoop& loop,
                                                  ToolPipeline& pipeline,
                                                  StartCallback on_complete,
                                                  StartOptions options = {});

  // Runs a one-shot Streamable-HTTP MCP OAuth login handshake for `config`,
  // stops the temporary client once authenticated, and delivers Status.
  [[nodiscard]] static pike::AsyncOp StartAuthenticateHttpServer(
      pike::EventLoop& loop, pike::HttpClient& transport,
      McpHttpServerConfig config,
      std::move_only_function<void(Status)> on_complete,
      std::function<void(std::string_view)> authorization_presenter = {});

  // Removes any stored OAuth credential for `server_url` from the credential
  // store. Returns true if removed, false if none was stored.
  [[nodiscard]] static Result<bool> RemoveOAuthCredential(
      std::string_view server_url, std::string credential_store_path = {});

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
  [[nodiscard]] pike::AsyncOp StartReconnect(
      pike::EventLoop& loop, std::string_view server_name,
      std::move_only_function<void(Status)> on_complete,
      bool enable_if_disabled = false);

 private:
  struct Impl;
  explicit McpHost(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::tools
