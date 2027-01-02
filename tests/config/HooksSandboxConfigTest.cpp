#include "TestDsl.hpp"
#include "TestUtils.hpp"

#include "pike/config/HooksConfig.hpp"
#include "pike/support/JsonCodec.hpp"
#include "pike/support/Result.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <string>
#include <vector>

TEST_CASE("HooksConfig sandbox: each Hook owns its write allowlist") {
  using namespace pike::test;
  TempDir dir;
  const auto path = dir.Path() + "/hooks.json";
  const auto load = [&](std::string_view body) {
    WriteFile(path, std::string{body});
    return pike::config::LoadHooksConfig(
        {.cwd = dir.Path(), .explicit_path = path});
  };
  SUBCASE("per-Hook paths and explicit empty list") {
    const auto loaded = load(R"({"hooks":{"pre_tool_use":[
      {"command":["a"],"sandbox":{"enabled":true,"writable_paths":["work"]}},
      {"command":["b"],"sandbox":{"enabled":true,"writable_paths":[]}},
      {"command":["c"]}]}})");
    REQUIRE(loaded.has_value());
    const auto& entries = loaded->config.pre_tool_use;
    REQUIRE(entries.size() == 3);
    REQUIRE(entries[0].sandbox.has_value());
    CHECK(entries[0].sandbox->writable_paths ==
          std::vector<std::string>{"work"});
    CHECK_FALSE(entries[0].sandbox->allow_tmp);
    REQUIRE(entries[1].sandbox.has_value());
    CHECK(entries[1].sandbox->writable_paths.empty());
    CHECK_FALSE(entries[2].sandbox.has_value());
  }
  SUBCASE("global and incomplete sandboxes fail") {
    for (
        auto body :
        {R"({"sandbox":{"enabled":false}})",
         R"({"hooks":{"stop":[{"command":["x"],"sandbox":{"enabled":true}}]}})",
         R"({"hooks":{"stop":[{"command":["x"],"sandbox":{"enabled":true,"writable_paths":[""]}}]}})",
         R"({"hooks":{"stop":[{"command":["x"],"sandbox":{"max_processes":1}}]}})",
         R"({"hooks":{"stop":[{"command":["x"],"sandbox":{"max_memory_bytes":1}}]}})"}) {
      CHECK_FALSE(load(body).has_value());
    }
  }
}
