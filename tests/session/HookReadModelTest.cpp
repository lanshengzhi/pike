#include "pike/session/ReadModel.hpp"
#include "pike/tools/HookRunner.hpp"

#include <doctest/doctest.h>

#include <string>
#include <utility>
#include <vector>

namespace hook_rm_test {

pike::tools::HookEntry Entry(std::string kind, std::string text) {
  return pike::tools::HookEntry{.kind = std::move(kind),
                                .text = std::move(text)};
}

}  // namespace hook_rm_test

TEST_CASE("HookReadModel: HookStarted/HookCompleted patch algebra") {
  using namespace pike::session;

  ReadModelBase base{};
  base.revision = 10;
  base.session_id = "sess-rm-hooks";

  HookStarted started{};
  started.hook_run_id = "hook_7";
  started.event = "pre_tool_use";
  started.tool_call_id = "tc-99";
  started.name = "guard-bash";
  started.source = "user";
  started.status_message = "Running safety guard";
  started.status = "running";
  started.duration_ms = 0;
  started.entries = {hook_rm_test::Entry("context", "initial")};

  HookCompleted completed{};
  completed.hook_run_id = "hook_7";
  completed.event = "pre_tool_use";
  completed.tool_call_id = "tc-99";
  completed.name = "guard-bash";
  completed.source = "user";
  completed.status_message = "Running safety guard";
  completed.status = "blocked";
  completed.duration_ms = 42;
  completed.entries = {
      hook_rm_test::Entry("context", "ctx body"),
      hook_rm_test::Entry("feedback", "do not force push"),
      hook_rm_test::Entry("system_message", "guard blocked push"),
      hook_rm_test::Entry("warning", "minor warning"),
      hook_rm_test::Entry("error", "hard error"),
  };

  const std::vector<ReadModelPatch> patches{
      ReadModelPatch{.revision = 11, .payload = started},
      ReadModelPatch{.revision = 12, .payload = completed},
  };

  auto applied = ApplyReadModelPatches(base, patches);
  REQUIRE(applied.has_value());
  CHECK(applied->revision == 12U);

  ReadModelBase in_place = base;
  ApplyReadModelPatchInPlace(in_place, patches[0]);
  ApplyReadModelPatchInPlace(in_place, patches[1]);
  CHECK(*applied == in_place);
  // Patch-only projection does not mutate snapshot fields beyond revision.
  ReadModelBase expected_base = base;
  expected_base.revision = 12;
  CHECK(*applied == expected_base);

  // Non-contiguous revision rejected as usual.
  const std::vector<ReadModelPatch> bad_seq{
      ReadModelPatch{.revision = 14, .payload = started},
  };
  CHECK_FALSE(ApplyReadModelPatches(*applied, bad_seq).has_value());
}
