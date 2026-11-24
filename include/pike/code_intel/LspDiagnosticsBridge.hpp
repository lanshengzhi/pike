#pragma once

#include "pike/support/CancelToken.hpp"
#include "pike/support/EventLoop.hpp"
#include "pike/support/ProcDriver.hpp"
#include "pike/support/Result.hpp"
#include "pike/support/Task.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pike::code_intel {

enum class LspDiagnosticSeverity : std::uint8_t {
  kError = 1,
  kWarning = 2,
  kInformation = 3,
  kHint = 4,
};

struct LspDiagnostic {
  std::uint32_t line{1};       // 1-based
  std::uint32_t character{1};  // 1-based
  LspDiagnosticSeverity severity{LspDiagnosticSeverity::kError};
  std::string source{};
  std::string code{};
  std::string message{};
};

struct LspServerConfig {
  std::vector<std::string> argv{};
  std::string workspace_root{};
  std::vector<std::pair<std::string, std::string>> env_set{};
};

// Non-blocking `Content-Length` stdio JSON-RPC 2.0 LSP diagnostics client
// running on `EventLoop` via `ProcDriver`.
class LspDiagnosticsBridge {
 public:
  LspDiagnosticsBridge(EventLoop& loop, ProcDriver& proc_driver,
                       LspServerConfig config);
  ~LspDiagnosticsBridge();

  LspDiagnosticsBridge(const LspDiagnosticsBridge&) = delete;
  LspDiagnosticsBridge& operator=(const LspDiagnosticsBridge&) = delete;
  LspDiagnosticsBridge(LspDiagnosticsBridge&&) = delete;
  LspDiagnosticsBridge& operator=(LspDiagnosticsBridge&&) = delete;

  [[nodiscard]] Task<Status> Start(CancelToken cancel_token = {});
  void Stop() noexcept;
  [[nodiscard]] bool IsRunning() const noexcept;

  [[nodiscard]] Task<Result<std::vector<LspDiagnostic>>> NotifyFileChanged(
      const std::string& file_path, std::string_view content,
      EventLoop::Milliseconds settle_timeout = EventLoop::Milliseconds{500},
      CancelToken cancel_token = {});

  [[nodiscard]] std::vector<LspDiagnostic> GetCachedDiagnostics(
      const std::string& file_path) const;

  [[nodiscard]] static std::string PathToFileUri(const std::string& file_path);

  [[nodiscard]] static std::string FormatDiagnosticsSummary(
      std::string_view display_path,
      const std::vector<LspDiagnostic>& diagnostics,
      std::size_t max_items = 10);

 private:
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

}  // namespace pike::code_intel
