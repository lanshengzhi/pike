#pragma once

namespace pike::test {

// Runtime paths injected exclusively into tests/test_main.cpp so all test
// translation units stay free of worktree/build-directory macros and share
// ccache entries across worktrees.
[[nodiscard]] const char* PikeBin() noexcept;
[[nodiscard]] const char* TestFixtureDir() noexcept;
[[nodiscard]] const char* FakeMcpServerBin() noexcept;
[[nodiscard]] const char* RunnerFixtureBin() noexcept;
[[nodiscard]] const char* CheckScriptPath() noexcept;

}  // namespace pike::test
