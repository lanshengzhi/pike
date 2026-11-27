#pragma once

#include "pike/support/EventLoop.hpp"

#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pike::cli {

struct ProviderCommandOptions {
  std::string cwd{};
  std::string config_dir{};
  std::string data_dir{};
  std::string state_dir{};
  // Optional deterministic test hooks overriding stdin/TTY/EventLoop.
  std::optional<std::string> stdin_text{};
  std::optional<bool> stdin_tty{};
  std::optional<bool> stdout_tty{};
  pike::EventLoop* external_loop{nullptr};
};

// Executes `pike provider <list|add|remove|login|logout|test> [...]`.
// `args` contains the arguments following `provider`. Returns process exit
// code.
[[nodiscard]] int RunProviderCommand(std::span<const std::string_view> args,
                                     const ProviderCommandOptions& options = {},
                                     std::string* output_capture = nullptr,
                                     std::string* error_capture = nullptr);

}  // namespace pike::cli
