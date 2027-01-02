#pragma once

#include "TestPaths.hpp"
#include "TestUtils.hpp"
#include "pike/support/ProcDriver.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace pike::test {

#if defined(__SANITIZE_ADDRESS__)
inline constexpr bool kAddressSanitizerActive = true;
#elif defined(__has_feature)
inline constexpr bool kAddressSanitizerActive =
    __has_feature(address_sanitizer);
#else
inline constexpr bool kAddressSanitizerActive = false;
#endif

// Sibling executable built alongside pike by CMake (see TestLauncher.cpp).
[[nodiscard]] inline std::string TestLauncherBin() {
  return (std::filesystem::path{PikeBin()}.parent_path() / "pike_test_launcher")
      .string();
}

// Isolated workspace + XDG profile directories and SpawnConfig defaults shared
// by safety-rule tests so ambient host env vars never leak into child runs.
struct IsolatedSafetyEnv {
  TempDir root{};
  std::string ws{root.Path() + "/ws"};
  std::string home{root.Path() + "/home"};
  std::string config{root.Path() + "/config"};
  std::string data{root.Path() + "/data"};
  std::string state{root.Path() + "/state"};

  IsolatedSafetyEnv() {
    for (const std::string& dir : {ws, home, config, data, state}) {
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      REQUIRE_FALSE(ec);
    }
  }

  [[nodiscard]] std::vector<std::pair<std::string, std::string>> EnvPairs()
      const {
    return {
        {"HOME", home},          {"PIKE_CONFIG_DIR", config},
        {"PIKE_DATA_DIR", data}, {"PIKE_STATE_DIR", state},
        {"PIKE_WORKSPACE", ws},
    };
  }

  [[nodiscard]] pike::ProcDriver::SpawnConfig SpawnConfig() const {
    pike::ProcDriver::SpawnConfig cfg;
    cfg.retain_output = false;
    cfg.stdin_pipe = true;
    cfg.termination_grace = std::chrono::milliseconds{200};
    cfg.working_directory = ws;
    cfg.env_set = EnvPairs();
    cfg.env_unset = {"PIKE_AGENT_DIR", "PIKE_CODEMODE_SECCOMP",
                     "PIKE_MCP_CONFIG", "PIKE_MCP_CREDENTIALS",
                     "PIKE_SESSION_DIR"};
    return cfg;
  }
};

}  // namespace pike::test
