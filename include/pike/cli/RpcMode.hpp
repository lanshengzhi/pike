#pragma once

#include "pike/frontend/FrontendRuntime.hpp"

namespace pike::cli {

// Runs Pike in headless JSONL RPC mode (`--mode rpc`) over non-blocking
// stdin/stdout driven by the single-threaded EventLoop (ADR-0004, ADR-0008,
// ADR-0012). Returns 0 on clean EOF shutdown, 2 on startup/config failure.
[[nodiscard]] int RunRpcMode(
    const pike::frontend::FrontendRuntime::Options& options);

}  // namespace pike::cli
