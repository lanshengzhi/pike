#pragma once

#include "pike/ai/ModelInfo.hpp"
#include "pike/ai/ModelResolver.hpp"
#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/session/SessionCoordinator.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/Result.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pike::frontend {

// Compiled RAII composition root shared by the CLI frontends (print mode and
// the interactive TUI).
//
// Owns the single-threaded EventLoop, shared HttpClient, ProviderAdapter,
// ToolPipeline, McpHost, and active SessionCoordinator in one Pimpl with a
// fixed, acyclic destruction order:
//   coordinator -> mcp_host (unregisters MCP tools, stops servers)
//   -> pipeline -> adapter -> http_client -> loop.
//
// Frontends include only this header plus the sanctioned pike_session protocol
// surface (SessionCommand, ReadModel, SessionDirectory, etc.) and never need
// to wire pike_ai or pike_tools directly (ADR-0004).
class FrontendRuntime {
 public:
  using OAuthPromptCallback =
      std::function<void(std::string_view server_name, std::string_view url)>;

  struct ToolFlags {
    // `--tools` / `-t` values (comma-separated allowlist or `+name`/`-name`).
    std::vector<std::string> tools{};
    // `--exclude-tools` / `-xt` values (comma-separated exclusions).
    std::vector<std::string> exclude_tools{};
    // `--no-builtin-tools` / `-nbt`.
    bool no_builtin_tools{false};
    // `--no-tools` / `-nt`.
    bool no_tools{false};
    // `--no-mcp`.
    bool no_mcp{false};
  };

  struct Options {
    pike::session::SessionOpenSpec session{};
    pike::config::ResourceLoaderOptions resources{};
    ToolFlags tools{};
    // `--model <pattern>[:<thinking>]`.
    std::string model_pattern{};
    // `--models <patterns>` (comma-separated patterns, repeatable).
    std::vector<std::string> model_scope_patterns{};
    // Explicit `--thinking <level>` override (takes precedence over
    // `:<thinking>` suffixes on `--model` or `--models`).
    std::optional<pike::ai::ThinkingLevel> thinking_level{};
    // `--offline` or truthy `PIKE_OFFLINE`.
    bool offline{false};
    // `--verbose` (overrides quietStartup).
    bool verbose{false};
  };

  ~FrontendRuntime();
  FrontendRuntime(FrontendRuntime&&) noexcept;
  FrontendRuntime& operator=(FrontendRuntime&&) noexcept;
  FrontendRuntime(const FrontendRuntime&) = delete;
  FrontendRuntime& operator=(const FrontendRuntime&) = delete;

  // Resolves provider, workspace, PIKE_RECOVERY_MAX_RETRIES, and MCP
  // configuration from the environment, starts MCP servers and registers
  // their tools on the ToolPipeline, and opens the initial session.
  [[nodiscard]] static pike::Result<std::unique_ptr<FrontendRuntime>> Open(
      Options options, OAuthPromptCallback on_oauth = {});

  // Discovers available chat models for `--list-models [search]`. Uses
  // MockAdapter when `PIKE_PROVIDER=mock`, otherwise queries the local Model
  // Gateway.
  [[nodiscard]] static pike::Result<std::vector<pike::ai::ModelInfo>>
  DiscoverModels(bool offline = false);

  [[nodiscard]] pike::EventLoop& Loop() noexcept;
  [[nodiscard]] pike::session::SessionCoordinator& Session() noexcept;

  // Opens a different session (resume, fork, or new) on the owned runtime and
  // swaps it in on success. If opening fails, the current session remains
  // active and unchanged. When `spec.session_dir` is empty, the runtime's
  // active session directory override (if any) is reused.
  [[nodiscard]] pike::Result<void> SwitchSession(
      pike::session::SessionOpenSpec spec);

  // Submits SwitchModel to the active session and records the active model so
  // subsequent SwitchSession() calls inherit it.
  [[nodiscard]] pike::Result<void> SwitchModel(std::string_view model);

  [[nodiscard]] std::string_view ActiveModel() const noexcept;
  [[nodiscard]] std::string_view ProviderName() const noexcept;
  [[nodiscard]] const std::vector<std::string>& ModelIds() const noexcept;
  [[nodiscard]] const std::vector<pike::ai::ModelInfo>& AvailableModels()
      const noexcept;
  [[nodiscard]] const std::vector<pike::ai::ScopedModel>& ScopedModels()
      const noexcept;
  void SetScopedModels(std::vector<pike::ai::ScopedModel> scoped);
  [[nodiscard]] const std::vector<std::string>& StartupDiagnostics()
      const noexcept;
  [[nodiscard]] bool IsOffline() const noexcept;
  [[nodiscard]] bool IsVerbose() const noexcept;
  [[nodiscard]] std::string_view WorkspaceRoot() const noexcept;
  [[nodiscard]] std::string_view SessionDir() const noexcept;
  [[nodiscard]] std::size_t McpToolCount() const noexcept;
  [[nodiscard]] std::uint32_t RecoveryMaxRetries() const noexcept;
  [[nodiscard]] std::vector<std::string> ActiveToolNames() const;

 private:
  struct Impl;
  explicit FrontendRuntime(std::unique_ptr<Impl> impl) noexcept;

  std::unique_ptr<Impl> impl_;
};

}  // namespace pike::frontend
