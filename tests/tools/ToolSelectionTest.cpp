#include "PropertyTest.hpp"
#include "TestDsl.hpp"

#include <optional>
#include <string>
#include <vector>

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
