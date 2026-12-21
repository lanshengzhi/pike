#pragma once

#include "pike/ai/ProviderTypes.hpp"
#include "pike/support/Result.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike {
class EventLoop;
class HttpClient;
}  // namespace pike

namespace pike::ai {

enum class OAuthFlowKind : std::uint8_t {
  kNone = 0,
  kPkceBrowser,
  kOpenRouterPkce,
  kOpenAiDeviceCode,
  kDeviceCode,
};

struct BuiltinOAuthProviderInfo {
  std::string_view name{};
  std::string_view display_name{};
  OAuthFlowKind default_flow{OAuthFlowKind::kNone};
  bool supports_api_key{true};
  bool supports_device_code{false};
};

// Canonical table of providers with built-in OAuth login support
// (`anthropic`, `openai`, `openrouter`, `github-copilot`).
[[nodiscard]] std::span<const BuiltinOAuthProviderInfo>
BuiltinOAuthProviders() noexcept;

[[nodiscard]] const BuiltinOAuthProviderInfo* FindBuiltinOAuthProvider(
    std::string_view name) noexcept;

[[nodiscard]] bool SupportsBuiltinOAuth(std::string_view name) noexcept;

struct OAuthLoginOptions {
  bool no_browser{false};
  bool device_code{false};
  std::optional<std::string> redirect_url{};
  std::optional<std::string> authorize_url{};
  std::optional<std::string> token_url{};
  std::optional<std::string> device_code_url{};
  std::optional<std::string> client_id{};
  std::optional<std::string> scope{};
  std::optional<std::uint16_t> callback_port{};
  std::chrono::milliseconds timeout{std::chrono::minutes{15}};
};

struct OAuthLoginOutcome {
  // Engaged for OAuth Bearer flows (`anthropic`, `openai`, `github-copilot`,
  // custom OAuth). Empty for OpenRouter OAuth, which exchanges into `api_key`.
  std::optional<OAuthCredentialData> oauth{};
  std::string api_key{};
};

struct OAuthLoginCallbacks {
  // Invoked for PKCE / OpenRouter flows once the authorize URL is ready.
  std::function<void(std::string_view authorize_url,
                     std::string_view redirect_uri)>
      on_authorize_url{};
  // Invoked for device code flows once user verification info arrives.
  std::function<void(std::string_view verification_uri,
                     std::string_view user_code)>
      on_device_code{};
  // Optional progress updates (e.g. "Exchanging authorization code...").
  std::function<void(std::string_view status)> on_status{};
  // Invoked at most once on terminal success or error. Never invoked after
  // `Cancel()` or session destruction.
  std::function<void(pike::Result<OAuthLoginOutcome>)> on_complete{};
};

// Non-blocking, EventLoop-driven OAuth login controller shared by CLI
// (`pike provider login --oauth`) and TUI (`/login`). Supports browser PKCE
// with loopback callback + manual URL/code paste, OpenRouter PKCE key
// exchange, and device code polling with cooperative cancellation.
class OAuthLoginSession {
 public:
  OAuthLoginSession(pike::EventLoop& loop, pike::HttpClient& http);
  ~OAuthLoginSession();

  OAuthLoginSession(const OAuthLoginSession&) = delete;
  OAuthLoginSession& operator=(const OAuthLoginSession&) = delete;
  OAuthLoginSession(OAuthLoginSession&&) noexcept;
  OAuthLoginSession& operator=(OAuthLoginSession&&) noexcept;

  void Start(std::string provider_name, OAuthLoginOptions options,
             OAuthLoginCallbacks callbacks);

  // Accepts a pasted redirect URL, `code#state`, query string, or raw
  // authorization code while waiting for a PKCE / OpenRouter callback.
  // On validation error the session remains active so callers may retry.
  [[nodiscard]] pike::Status SubmitManualInput(std::string_view raw_input);

  // Immediately cancels any active loopback socket, HTTP transfer, browser
  // spawn, and timers. Safe to call repeatedly or from inside callbacks.
  void Cancel() noexcept;

  [[nodiscard]] bool Active() const noexcept;
  [[nodiscard]] bool IsLoopbackListening() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_{};
};

}  // namespace pike::ai
