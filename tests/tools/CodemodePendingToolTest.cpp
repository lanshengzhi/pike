#include "TestDsl.hpp"

#include <doctest/doctest.h>

#include "pike/support/EventLoop.hpp"
#include "pike/tools/ToolPipeline.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace codemode_pending_tool_test {

using namespace std::chrono_literals;
using namespace pike::test;
using pike::AsyncOp;
using pike::tools::ToolCallRequest;
using pike::tools::ToolExposure;
using pike::tools::ToolNamespace;

TEST_CASE("Codemode: writes to a connecting MCP server do not overlap") {
  ToolHarness h{{.selection = {.implicit_activate_codemode = true}}};
  bool connecting = true;
  std::vector<std::move_only_function<void(bool)>> waiters;
  h.pipeline.SetPendingNamespaceHooks(
      [&]() -> std::vector<std::string> {
        return connecting ? std::vector<std::string>{"slow"}
                          : std::vector<std::string>{};
      },
      [&](std::string_view,
          std::move_only_function<void(bool)> done) -> AsyncOp {
        if (connecting) {
          waiters.push_back(std::move(done));
        } else {
          done(true);
        }
        return {};
      });

  std::size_t running = 0;
  std::size_t peak = 0;
  (void)h.loop.ScheduleTimerAfter(50ms, [&] {
    auto tool = MakeDelayedTool(
        h.loop, "mcp__slow__put", 30ms, "done", /*read_only=*/false, false,
        [&](const ToolCallRequest&) { peak = std::max(peak, ++running); },
        [&](const ToolCallRequest&) { --running; });
    tool.exposure = ToolExposure::kCodemode;
    tool.tool_namespace = ToolNamespace{.name = "mcp__slow"};
    h.Register(std::move(tool));
    connecting = false;
    for (auto& wake : std::exchange(waiters, {})) wake(true);
  });

  const auto out = h.CodeJson(R"JS(
    const [a, b] = await Promise.all([
      tools.mcp__slow__put({ n: 1 }),
      tools.mcp__slow__put({ n: 2 }),
    ]);
    return { a, b };
  )JS");
  CHECK(out.GetString("a") == "done");
  CHECK(out.GetString("b") == "done");
  CHECK(running == 0U);
  CHECK(peak == 1U);
}

}  // namespace codemode_pending_tool_test
