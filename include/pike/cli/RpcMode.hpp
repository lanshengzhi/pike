#pragma once

#include "pike/ai/Thinking.hpp"
#include "pike/config/ResourceLoader.hpp"
#include "pike/frontend/FrontendRuntime.hpp"
#include "pike/session/SessionCoordinator.hpp"

#include <optional>
#include <string>
#include <vector>

namespace pike::cli {

struct RpcOptions {
  pike::session::SessionOpenSpec session{};
  pike::config::ResourceLoaderOptions resources{};
  pike::frontend::FrontendRuntime::ToolFlags tools{};
  std::string model_pattern{};
  std::vector<std::string> model_scope_patterns{};
  std::optional<pike::ai::ThinkingLevel> thinking_level{};
  bool offline{false};
  bool verbose{false};
};

// Runs Pike in headless JSONL RPC mode (`--mode rpc`) over non-blocking
// stdin/stdout driven by the single-threaded EventLoop (ADR-0004, ADR-0008,
// ADR-0012). Returns 0 on clean EOF shutdown, 2 on startup/config failure.
[[nodiscard]] int RunRpcMode(const RpcOptions& options);

}  // namespace pike::cli
