#include "BashKernelTypes.hpp"
#include "BashPrepare.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>

namespace {

using pike::tools::BashSessionEnv;
using pike::tools::bash_kernel::BashPrepareConfig;
using pike::tools::bash_kernel::BashRequest;
using pike::tools::bash_kernel::BuildChildEnv;
using pike::tools::bash_kernel::ChildEnv;
using pike::tools::bash_kernel::ChildEnvPolicy;
using pike::tools::bash_kernel::ExecutionPolicyDecision;
using pike::tools::bash_kernel::PrepareBashRequest;
using pike::tools::bash_kernel::ResolveBashShell;
using pike::tools::bash_kernel::ShellKind;
using pike::tools::bash_kernel::ShellSpec;
using pike::tools::bash_kernel::StripLeadingWorkspaceCdForDisplay;
using pike::tools::tool_wire::BashWire;

std::optional<std::string_view> FindEnvSet(const ChildEnv& env,
                                           std::string_view key) {
  for (const auto& [k, v] : env.env_set) {
    if (k == key) {
      return v;
    }
  }
  return std::nullopt;
}

bool HasEnvUnset(const ChildEnv& env, std::string_view key) {
  return std::any_of(env.env_unset.begin(), env.env_unset.end(),
                     [key](const std::string& k) { return k == key; });
}

}  // namespace

TEST_CASE("BashPrepare: validates command, timeout, and background gating") {
  const auto fake_exec = [](std::string_view path) {
    return path == "/bin/bash";
  };
  BashPrepareConfig cfg{
      .workspace_root = "/ws/project",
      .background_tasks_enabled = false,
      .executable_check = fake_exec,
  };

  SUBCASE("rejects missing, empty, or whitespace-only command") {
    for (const std::optional<std::string>& cmd :
         std::vector<std::optional<std::string>>{std::nullopt, "", "   ",
                                                 "\t\n \r"}) {
      const BashWire wire{.command = cmd};
      const auto res = PrepareBashRequest(wire, cfg);
      REQUIRE(!res.has_value());
      CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
    }
  }

  SUBCASE("rejects non-positive, NaN, and Inf timeout before spawn") {
    const std::array<double, 6> bad_timeouts{{
        0.0,
        -1.0,
        -0.001,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
    }};
    for (const double t : bad_timeouts) {
      const BashWire wire{.command = "echo hi", .timeout = t};
      const auto res = PrepareBashRequest(wire, cfg);
      REQUIRE(!res.has_value());
      CHECK(res.error().code == pike::ErrorCode::kInvalidArgument);
    }
  }

  SUBCASE("clamps foreground timeout above ceiling silently") {
    const BashWire wire{.command = "make -j", .timeout = 3600.0};
    const auto res = PrepareBashRequest(wire, cfg);
    REQUIRE(res.has_value());
    CHECK(res->timeout_clamped == true);
    CHECK(res->foreground_timeout_ms ==
          pike::tools::bash_kernel::kMaxForegroundYieldMs);
    CHECK(res->requested_timeout_ms == 3'600'000U);
  }

  SUBCASE("respects configurable foreground timeout ceiling") {
    BashPrepareConfig custom_cfg = cfg;
    custom_cfg.max_foreground_timeout_ms = 60'000U;
    const BashWire wire{.command = "make -j", .timeout = 120.0};
    const auto res = PrepareBashRequest(wire, custom_cfg);
    REQUIRE(res.has_value());
    CHECK(res->timeout_clamped == true);
    CHECK(res->foreground_timeout_ms == 60'000U);
    CHECK(res->requested_timeout_ms == 120'000U);
  }

  SUBCASE("uses default foreground timeout when timeout is omitted") {
    const BashWire wire{.command = "echo ok"};
    const auto res = PrepareBashRequest(wire, cfg);
    REQUIRE(res.has_value());
    CHECK(res->timeout_clamped == false);
    CHECK(res->foreground_timeout_ms ==
          pike::tools::bash_kernel::kDefaultForegroundYieldMs);
    CHECK_FALSE(res->requested_timeout_ms.has_value());
  }

  SUBCASE("rejects background when background_tasks_enabled is false") {
    const BashWire wire{.command = "sleep 10", .background = true};
    const auto res = PrepareBashRequest(wire, cfg);
    REQUIRE(!res.has_value());
    CHECK(res.error().code == pike::ErrorCode::kToolValidationFailed);
    CHECK(res.error().message.find("background") != std::string::npos);
  }

  SUBCASE("accepts background when background_tasks_enabled is true") {
    BashPrepareConfig bg_cfg = cfg;
    bg_cfg.background_tasks_enabled = true;
    const BashWire wire{
        .command = "sleep 10", .timeout = 2400.0, .background = true};
    const auto res = PrepareBashRequest(wire, bg_cfg);
    REQUIRE(res.has_value());
    CHECK(res->background_requested == true);
    CHECK(res->background_hard_timeout_ms == 2'400'000U);
    CHECK_FALSE(res->timeout_clamped);
  }
}

TEST_CASE(
    "BashPrepare: resolves bash shell with /bin/sh fallback and override") {
  SUBCASE("prefers /bin/bash when present") {
    const auto res =
        ResolveBashShell("", "/usr/local/bin:/usr/bin", [](std::string_view p) {
          return p == "/bin/bash" || p == "/usr/bin/bash" || p == "/bin/sh";
        });
    REQUIRE(res.has_value());
    CHECK(res->executable == "/bin/bash");
    CHECK(res->kind == ShellKind::kBash);
  }

  SUBCASE("falls back to PATH bash when /bin/bash is absent") {
    const auto res = ResolveBashShell(
        "", "/opt/empty:/usr/local/bin:/usr/bin", [](std::string_view p) {
          return p == "/usr/local/bin/bash" || p == "/bin/sh";
        });
    REQUIRE(res.has_value());
    CHECK(res->executable == "/usr/local/bin/bash");
    CHECK(res->kind == ShellKind::kBash);
  }

  SUBCASE("falls back to /bin/sh when bash is absent") {
    const auto res =
        ResolveBashShell("", "/usr/local/bin:/usr/bin",
                         [](std::string_view p) { return p == "/bin/sh"; });
    REQUIRE(res.has_value());
    CHECK(res->executable == "/bin/sh");
    CHECK(res->kind == ShellKind::kPosixSh);
  }

  SUBCASE(
      "configured override succeeds when executable and fails when absent") {
    const auto ok = ResolveBashShell(
        "/custom/bin/bash", "/usr/bin",
        [](std::string_view p) { return p == "/custom/bin/bash"; });
    REQUIRE(ok.has_value());
    CHECK(ok->executable == "/custom/bin/bash");
    CHECK(ok->kind == ShellKind::kBash);

    const auto missing =
        ResolveBashShell("/custom/missing/bash", "/usr/bin",
                         [](std::string_view p) { return p == "/bin/bash"; });
    REQUIRE(!missing.has_value());
    CHECK(missing.error().code == pike::ErrorCode::kInvalidArgument);
  }
}

TEST_CASE("BashPrepare: ChildEnvPolicy hardens non-interactive environment") {
  const BashSessionEnv session_env{
      .session_id = "sess_42",
      .session_locator = "/tmp/s.jsonl",
      .model = "claude-sonnet",
      .reasoning_level = "high",
      .provider = "anthropic",
  };
  const ChildEnv env = BuildChildEnv(session_env, ChildEnvPolicy{});

  CHECK(FindEnvSet(env, "PAGER") == "cat");
  CHECK(FindEnvSet(env, "GIT_PAGER") == "cat");
  CHECK(FindEnvSet(env, "MANPAGER") == "cat");
  CHECK(FindEnvSet(env, "SYSTEMD_PAGER") == "cat");
  CHECK(FindEnvSet(env, "GH_PAGER") == "cat");
  CHECK(FindEnvSet(env, "EDITOR") == "false");
  CHECK(FindEnvSet(env, "GIT_EDITOR") == "false");
  CHECK(FindEnvSet(env, "GIT_SEQUENCE_EDITOR") == "false");
  CHECK(FindEnvSet(env, "VISUAL") == "false");
  CHECK(FindEnvSet(env, "GIT_TERMINAL_PROMPT") == "0");
  CHECK(FindEnvSet(env, "TERM") == "dumb");
  CHECK(FindEnvSet(env, "COLORTERM") == "");
  CHECK(FindEnvSet(env, "PYTHONUNBUFFERED") == "1");
  CHECK(FindEnvSet(env, "TQDM_DISABLE") == "1");
  CHECK(FindEnvSet(env, "AI_AGENT") == "pike");

  // NO_COLOR must NOT be forced (avoids FORCE_COLOR conflicts).
  CHECK_FALSE(FindEnvSet(env, "NO_COLOR").has_value());

  // Session vars are unset first, then non-empty ones are populated.
  CHECK(HasEnvUnset(env, "PIKE_SESSION_ID"));
  CHECK(HasEnvUnset(env, "PIKE_MODEL"));
  CHECK(FindEnvSet(env, "PIKE_SESSION_ID") == "sess_42");
  CHECK(FindEnvSet(env, "PIKE_SESSION_LOCATOR") == "/tmp/s.jsonl");
  CHECK(FindEnvSet(env, "PIKE_MODEL") == "claude-sonnet");
  CHECK(FindEnvSet(env, "PIKE_REASONING_LEVEL") == "high");
  CHECK(FindEnvSet(env, "PIKE_PROVIDER") == "anthropic");
}

TEST_CASE("BashPrepare: display-only cd stripping never mutates raw_command") {
  CHECK(StripLeadingWorkspaceCdForDisplay("cd /ws/proj && make test",
                                          "/ws/proj") == "make test");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd /ws/proj/ && make test",
                                          "/ws/proj") == "make test");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd '/ws/my proj' && make test",
                                          "/ws/my proj") == "make test");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd \"/ws/my proj\" && make test",
                                          "/ws/my proj") == "make test");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd . && git status", "/ws/proj") ==
        "git status");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd ./ && git status", "/ws/proj") ==
        "git status");
  CHECK(StripLeadingWorkspaceCdForDisplay("  cd /ws/proj && cd . && echo hi",
                                          "/ws/proj") == "echo hi");

  // Non-provably-no-op forms MUST NOT be stripped.
  CHECK(StripLeadingWorkspaceCdForDisplay("cd \"$DIR\" && make", "/ws/proj") ==
        "cd \"$DIR\" && make");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd /other && make", "/ws/proj") ==
        "cd /other && make");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd /ws/proj/sub && make",
                                          "/ws/proj") ==
        "cd /ws/proj/sub && make");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd /ws/proj; make", "/ws/proj") ==
        "cd /ws/proj; make");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd /ws/proj || make", "/ws/proj") ==
        "cd /ws/proj || make");
  CHECK(StripLeadingWorkspaceCdForDisplay(
            "cd -P /ws/proj && make", "/ws/proj") == "cd -P /ws/proj && make");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd $(pwd) && make", "/ws/proj") ==
        "cd $(pwd) && make");
  CHECK(StripLeadingWorkspaceCdForDisplay("cd /ws/proj &&", "/ws/proj") ==
        "cd /ws/proj &&");

  // PrepareBashRequest preserves raw_command verbatim while stripping display.
  BashPrepareConfig cfg{
      .workspace_root = "/ws/proj",
      .executable_check = [](std::string_view p) { return p == "/bin/bash"; },
  };
  const auto res =
      PrepareBashRequest(BashWire{.command = "cd /ws/proj && make test"}, cfg);
  REQUIRE(res.has_value());
  CHECK(res->raw_command == "cd /ws/proj && make test");
  CHECK(res->display_command == "make test");
}

TEST_CASE("BashPrepare: injectable ExecutionPolicy seam allows or denies") {
  BashPrepareConfig cfg{
      .workspace_root = "/ws/proj",
      .executable_check = [](std::string_view p) { return p == "/bin/bash"; },
  };

  SUBCASE("defaults to unrestricted execution") {
    const auto res =
        PrepareBashRequest(BashWire{.command = "echo allowed"}, cfg);
    REQUIRE(res.has_value());
  }

  SUBCASE("custom policy can inspect normalized request and deny") {
    std::string observed_raw;
    std::string observed_shell;
    cfg.execution_policy = [&](const BashRequest& req) {
      observed_raw = req.raw_command;
      observed_shell = req.shell.executable;
      if (req.raw_command.find("forbidden") != std::string::npos) {
        return ExecutionPolicyDecision{
            .allowed = false,
            .deny_reason = "blocked by workspace policy",
        };
      }
      return ExecutionPolicyDecision{.allowed = true};
    };

    const auto ok = PrepareBashRequest(BashWire{.command = "echo ok"}, cfg);
    REQUIRE(ok.has_value());
    CHECK(observed_raw == "echo ok");
    CHECK(observed_shell == "/bin/bash");

    const auto denied =
        PrepareBashRequest(BashWire{.command = "run forbidden"}, cfg);
    REQUIRE(!denied.has_value());
    CHECK(denied.error().code == pike::ErrorCode::kPermissionDenied);
    CHECK(denied.error().message.find("blocked by workspace policy") !=
          std::string::npos);
  }
}
