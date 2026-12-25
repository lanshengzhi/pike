#include <doctest/doctest.h>

#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/config/AgentPaths.hpp"
#include "pike/frontend/SessionSpec.hpp"
#include "pike/support/Json.hpp"
#include "pike/support/JsonCodec.hpp"

#include <filesystem>
#include <string>
#include <unistd.h>

namespace {

using pike::ErrorCode;
using pike::frontend::CheckSessionReuseCompatibility;
using pike::frontend::SessionReuseTarget;
using pike::frontend::SessionSpec;
using pike::session::SessionOpenSpec;
using pike::test::CheckHas;

SessionReuseTarget MakeTarget(const std::string& ws) {
  return SessionReuseTarget{
      .key = "k-hooks",
      .session_id = "sid-hooks",
      .session_locator = ws + "/sid-hooks.jsonl",
      .cwd = ws,
      .session_dir = ws,
      .persisted = false,
  };
}

}  // namespace

TEST_CASE("SessionSpec hooks: wire defaults, round-trip, and path resolution") {
  const SessionSpec def{};
  CHECK_FALSE(def.no_hooks);
  CHECK(def.hooks_config_path.empty());

  // Default JSON encodes snake_case no_hooks and round-trips equal.
  const std::string def_json = pike::json::ToJsonString(def);
  CheckHas(def_json, "\"no_hooks\":false");
  const auto def_rt = pike::json::FromJsonString<SessionSpec>(def_json);
  REQUIRE(def_rt.has_value());
  CHECK(*def_rt == def);

  // Backward wire compatibility: JSON without hook keys decodes to defaults.
  const auto legacy = pike::json::FromJsonString<SessionSpec>(
      R"({"session_mode":"new","no_mcp":true})");
  REQUIRE(legacy.has_value());
  CHECK_FALSE(legacy->no_hooks);
  CHECK(legacy->hooks_config_path.empty());

  SUBCASE("absolute explicit hooks_config_path round-trips after normalize") {
    pike::test::TempDir dir;
    SessionSpec s{};
    s.no_hooks = true;
    s.hooks_config_path = dir.Path() + "/hooks.json";
    const SessionSpec norm = s.ResolvePathsForWire();
    const std::string raw = pike::json::ToJsonString(norm);
    CheckHas(raw, "\"hooks_config_path\"");
    CheckHas(raw, "\"no_hooks\":true");
    const auto rt = pike::json::FromJsonString<SessionSpec>(raw);
    REQUIRE(rt.has_value());
    CHECK(*rt == norm);
    CHECK(rt->no_hooks);
    CHECK(rt->hooks_config_path == dir.Path() + "/hooks.json");

    // Empty hooks_config_path with no_hooks=true also round-trips cleanly.
    SessionSpec s2{};
    s2.no_hooks = true;
    const auto rt2 =
        pike::json::FromJsonString<SessionSpec>(pike::json::ToJsonString(s2));
    REQUIRE(rt2.has_value());
    CHECK(*rt2 == s2);
    CHECK(rt2->hooks_config_path.empty());
  }

  SUBCASE(
      "relative hooks_config_path resolves against process cwd and is "
      "idempotent, empty stays empty") {
    std::error_code ec;
    const std::string cwd =
        std::filesystem::current_path(ec).lexically_normal().string();
    REQUIRE_FALSE(cwd.empty());

    SessionSpec s{};
    s.cwd = cwd + "/some-workspace";  // cwd field does not override base dir.
    s.hooks_config_path = "cfg/../cfg/hooks.json";
    const SessionSpec norm = s.ResolvePathsForWire();
    CHECK(norm.hooks_config_path == cwd + "/cfg/hooks.json");
    CHECK(norm.ResolvePathsForWire() == norm);

    SessionSpec empty{};
    CHECK(empty.ResolvePathsForWire().hooks_config_path.empty());
  }
}

TEST_CASE("SessionSpec hooks: CheckSessionReuseCompatibility rejects drift") {
  pike::test::TempDir dir;
  const std::string ws = dir.Path() + "/ws";
  pike::test::CreateDirectories(ws);
  const std::string p1 = dir.Path() + "/hooks-a.json";
  const std::string p2 = dir.Path() + "/hooks-b.json";
  const auto target = MakeTarget(ws);

  SessionSpec created{};
  created.cwd = ws;
  created.session_mode = SessionOpenSpec::Mode::kNew;
  created.no_hooks = true;
  created.hooks_config_path = p1;

  SUBCASE("identical hooks settings allow reuse, hot fields may vary") {
    SessionSpec req = created;
    req.model = "mock/other";
    req.thinking = pike::ai::ThinkingLevel::kLow;
    req.session_name = "renamed";
    CHECK(CheckSessionReuseCompatibility(created, req, target).has_value());
  }

  SUBCASE("flipped no_hooks fails kInvalidArgument naming no_hooks") {
    SessionSpec req = created;
    req.no_hooks = false;
    const auto st = CheckSessionReuseCompatibility(created, req, target);
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kInvalidArgument);
    CheckHas(st.error().message, "no_hooks");
  }

  SUBCASE("changed hooks_config_path fails kInvalidArgument naming field") {
    for (const std::string& changed : {p2, std::string{}}) {
      SessionSpec req = created;
      req.hooks_config_path = changed;
      const auto st = CheckSessionReuseCompatibility(created, req, target);
      REQUIRE_FALSE(st.has_value());
      CHECK(st.error().code == ErrorCode::kInvalidArgument);
      CheckHas(st.error().message, "hooks_config_path");
    }
    // Empty -> non-empty is also drift.
    SessionSpec empty_created = created;
    empty_created.hooks_config_path.clear();
    const auto st =
        CheckSessionReuseCompatibility(empty_created, created, target);
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().code == ErrorCode::kInvalidArgument);
  }

  SUBCASE("unnormalized path to the same file does not false-drift") {
    SessionSpec abs_spec = created;
    abs_spec.hooks_config_path = ws + "/hooks-local.json";
    abs_spec.no_hooks = false;
    SessionSpec dotted_spec = abs_spec;
    dotted_spec.hooks_config_path = ws + "/./hooks-local.json";
    CHECK(CheckSessionReuseCompatibility(abs_spec, dotted_spec, target)
              .has_value());
  }
}
