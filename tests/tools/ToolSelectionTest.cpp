#include "PropertyTest.hpp"
#include "TestDsl.hpp"

#include <optional>
#include <string>
#include <vector>

TEST_CASE(
    "Tool Selection respects dynamic exclusions across search and replay") {
  using namespace pike::test;
  using namespace pike::tools;
  using Names = std::vector<std::string>;
  const std::string target = "mcp__docs__lookup";
  const auto saved =
      ToolSelectionState{.active = {target}, .promoted = {target}};
  ToolSelectionOptions options{.cli_tools =
                                   Names{"+tool_search", "+tool_call"}};
  bool reload = false;
  SUBCASE("CLI minus") { options.cli_tools->push_back("-" + target); }
  SUBCASE("settings reload") { reload = true; }
  ToolHarness h{{.selection = options}};
  h.Register(MakeStaticDynamicTool(target, "ok", ToolExposure::kDeferred));
  if (reload) {
    REQUIRE(h.Call("tool_search", R"({"query":"lookup"})").success);
    REQUIRE(h.HasActive(target));
    h.pipeline.ReloadDefaultTools(Names{"-" + target});
  }
  CHECK_FALSE(h.HasActive(target));
  CHECK_FALSE(h.pipeline.CanReachTool(target));
  const auto search = h.Call("tool_search", R"({"query":"lookup"})");
  REQUIRE(search.success);
  CheckLacks(search.content, target);
  h.pipeline.RestoreToolSelection(saved);
  CHECK_FALSE(h.HasActive(target));
  CHECK_FALSE(
      h.Call("tool_call", R"({"name":"mcp__docs__lookup","arguments":{}})")
          .success);
  h.pipeline.SuspendTool(target);
  h.pipeline.RestoreToolSelection(saved);
  h.Register(MakeStaticDynamicTool(target, "ok", ToolExposure::kDeferred));
  CHECK_FALSE(h.HasActive(target));
}

TEST_CASE("Tool Selection never promotes an unselected MCP target") {
  using namespace pike;
  using namespace pike::test;
  using namespace pike::tools;
  using Names = std::vector<std::string>;
  enum class Op { kConnect, kDisconnect, kSearch, kRestore, kReset };
  const std::vector<Op> ops{Op::kConnect, Op::kDisconnect, Op::kSearch,
                            Op::kRestore, Op::kReset};
  property::Property<Op> model;
  model.generate = [&](property::Rng& rng) { return ops[rng.Below(5)]; };
  model.print = [](Op op) {
    return std::string{
        std::vector{"connect", "disconnect", "search", "restore", "reset"}.at(
            static_cast<std::size_t>(op))};
  };
  model.run = [](const std::vector<Op>& actions) -> std::optional<std::string> {
    const std::string target = "mcp__docs__lookup";
    for (bool selected : {false, true}) {
      Names names{"tool_search", "tool_call"};
      if (selected) names.push_back(target);
      ToolHarness h{{.selection = {.cli_tools = names}}};
      bool connected = false;
      bool promoted = false;
      for (Op op : actions) {
        switch (op) {
          case Op::kConnect:
            if (!connected) {
              h.Register(
                  MakeStaticDynamicTool(target, "ok", ToolExposure::kDeferred));
              connected = true;
            }
            break;
          case Op::kDisconnect:
            h.pipeline.UnregisterTool(target);
            connected = promoted = false;
            break;
          case Op::kSearch: {
            const auto result = h.Call("tool_search", R"({"query":"lookup"})");
            if (!result.success || result.content.contains(target) !=
                                       (selected && connected && !promoted))
              return "unexpected search result";
            if (connected) promoted = selected;
            break;
          }
          case Op::kRestore:
            h.pipeline.RestoreToolSelection(
                {.active = {target}, .promoted = {target}});
            promoted = selected;
            break;
          case Op::kReset:
            h.pipeline.ResetToolSelection();
            promoted = false;
            break;
        }
        if (h.HasActive(target) != (connected && promoted))
          return "unexpected declaration";
        if (h.Call("tool_call",
                   R"({"name":"mcp__docs__lookup","arguments":{}})")
                .success != (selected && connected))
          return "unexpected wrapper access";
      }
    }
    return std::nullopt;
  };
  property::Check(model);
  property::CheckExhaustive(model, ops, {.depth = 3});
}
