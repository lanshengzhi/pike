#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/support/LinuxSandbox.hpp"
#include "pike/support/ProcDriver.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

struct SandboxTempDir {
  fs::path path{};

  SandboxTempDir() {
    std::error_code ec;
    path = fs::temp_directory_path(ec) /
           ("pike_sandbox_test_" +
            std::to_string(pike::EventLoop::Now().time_since_epoch().count()));
    (void)fs::create_directories(path, ec);
  }
  ~SandboxTempDir() {
    std::error_code ec;
    (void)fs::remove_all(path, ec);
  }
  SandboxTempDir(const SandboxTempDir&) = delete;
  SandboxTempDir& operator=(const SandboxTempDir&) = delete;
  SandboxTempDir(SandboxTempDir&&) = delete;
  SandboxTempDir& operator=(SandboxTempDir&&) = delete;
};

}  // namespace

TEST_CASE("LinuxSandbox: capability probing and protected path checks") {
  const pike::LinuxSandboxCapabilities caps =
      pike::ProbeLinuxSandboxCapabilities();
  if (caps.landlock_supported) {
    CHECK(caps.landlock_abi >= 1);
  } else {
    CHECK(caps.landlock_abi == 0);
  }

  SandboxTempDir tmp;
  const fs::path ws = tmp.path / "workspace";
  std::error_code ec;
  (void)fs::create_directories(ws / ".git" / "hooks", ec);
  (void)fs::create_directories(ws / ".pike", ec);
  (void)fs::create_directories(ws / "src", ec);

  pike::LinuxSandboxSpec spec{};
  spec.workspace_root = ws.string();

  CHECK(pike::CheckProtectedPathWrite(spec, "src/main.cpp").has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, ".git/hooks/pre-commit")
             .has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, ".git/config").has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, ".pike/config.json").has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, "~/.ssh/authorized_keys")
             .has_value());
  CHECK(!pike::CheckProtectedPathWrite(spec, "~/.gnupg/gpg.conf").has_value());
}

TEST_CASE("LinuxSandbox: Landlock blocks writes outside writable directories") {
  const auto caps = pike::ProbeLinuxSandboxCapabilities();
  if (!caps.landlock_supported) {
    MESSAGE(
        "Landlock unsupported on running kernel; skipping enforcement "
        "subcheck");
    return;
  }

  SandboxTempDir tmp;
  const fs::path allowed = tmp.path / "allowed";
  const fs::path forbidden = tmp.path / "forbidden";
  std::error_code ec;
  (void)fs::create_directories(allowed, ec);
  (void)fs::create_directories(forbidden, ec);

  pike::EventLoop loop;
  pike::ProcDriver driver{loop};

  pike::LinuxSandboxSpec sb{};
  sb.enabled = true;
  sb.allow_network = false;
  sb.workspace_root = allowed.string();
  sb.writable_paths = {allowed.string()};
  sb.readable_paths = {forbidden.string()};
  sb.max_memory_mb = 512;

  pike::ProcDriver::SpawnConfig ok_cfg{};
  ok_cfg.working_directory = allowed.string();
  ok_cfg.sandbox = sb;

  pike::ProcDriver::Outcome ok_outcome{};
  auto ok_op = driver.Spawn(
      {"/bin/sh", "-c", "echo ok > inside.txt"}, std::move(ok_cfg), nullptr,
      [&](pike::OpId, const pike::ProcDriver::Outcome& out) {
        ok_outcome = out;
      });
  REQUIRE(ok_op.has_value());
  REQUIRE(
      loop.RunUntil(*ok_op, loop.Now() + pike::EventLoop::Milliseconds{5000})
          .has_value());
  CHECK(ok_outcome.reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(ok_outcome.exit_code == 0);
  CHECK(fs::exists(allowed / "inside.txt", ec));

  pike::ProcDriver::SpawnConfig deny_cfg{};
  deny_cfg.working_directory = allowed.string();
  deny_cfg.sandbox = sb;
  const std::string outside_target = (forbidden / "escape.txt").string();

  pike::ProcDriver::Outcome deny_outcome{};
  auto deny_op =
      driver.Spawn({"/bin/sh", "-c", "echo nope > '" + outside_target + "'"},
                   std::move(deny_cfg), nullptr,
                   [&](pike::OpId, const pike::ProcDriver::Outcome& out) {
                     deny_outcome = out;
                   });
  REQUIRE(deny_op.has_value());
  REQUIRE(
      loop.RunUntil(*deny_op, loop.Now() + pike::EventLoop::Milliseconds{5000})
          .has_value());
  CHECK(deny_outcome.reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(deny_outcome.exit_code != 0);
  CHECK(!fs::exists(forbidden / "escape.txt", ec));
}

TEST_CASE("ProcDriver PTY: interactive echo, resize, and clean EIO EOF") {
  pike::EventLoop loop;
  pike::ProcDriver driver{loop};

  pike::ProcDriver::SpawnConfig cfg{};
  cfg.allocate_pty = true;
  cfg.pty_cols = 100;
  cfg.pty_rows = 30;

  std::string captured;
  pike::ProcDriver::Outcome final_outcome{};
  bool exited = false;

  auto spawned = driver.Spawn(
      {"/bin/sh", "-c", "read line; stty size; printf 'REPLY:%s\\n' \"$line\""},
      std::move(cfg),
      [&](pike::ProcDriver::Stream, std::string_view chunk) {
        captured.append(chunk);
      },
      [&](pike::OpId, const pike::ProcDriver::Outcome& out) {
        final_outcome = out;
        exited = true;
      });
  REQUIRE(spawned.has_value());

  // Pump briefly so exec confirmation completes, then resize & send stdin.
  const pike::OpId settle_timer =
      loop.ScheduleTimerAfter(pike::EventLoop::Milliseconds{30}, [&]() {
        CHECK(driver.ResizePty(*spawned, 132, 42).has_value());
        auto wrote = driver.WriteStdin(*spawned, "hello_pty\n");
        CHECK(wrote.has_value());
      });
  (void)settle_timer;

  REQUIRE(
      loop.RunUntil(*spawned, loop.Now() + pike::EventLoop::Milliseconds{5000})
          .has_value());
  CHECK(exited);
  CHECK(final_outcome.reason == pike::ProcDriver::ExitReason::kExited);
  CHECK(final_outcome.exit_code == 0);
  CHECK(captured.find("42 132") != std::string::npos);
  CHECK(captured.find("REPLY:hello_pty") != std::string::npos);
}
