#include "HostClient.hpp"
#include "TestDsl.hpp"
#include "TestUtils.hpp"
#include "pike/cli/HostProtocol.hpp"
#include "pike/session/ReadModel.hpp"
#include "pike/tools/HookRunner.hpp"

#include <doctest/doctest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace hook_rm_test {

pike::tools::HookEntry Entry(std::string kind, std::string text) {
  return pike::tools::HookEntry{.kind = std::move(kind),
                                .text = std::move(text)};
}

}  // namespace hook_rm_test

TEST_CASE(
    "HookReadModel: HookStarted/HookCompleted patch algebra and wire JSON") {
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

  // Both namespaces alias to the exact same types.
  const pike::tools::HookStarted& tools_alias = started;
  CHECK(tools_alias == started);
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

  // Host Protocol wire encoding for HookStarted.
  const std::string started_line = pike::cli::EncodeHostPatchEvent(patches[0]);
  pike::test::AssertJsonLineSnakeCase(started_line);
  {
    const auto doc = pike::json::ParseDoc(started_line);
    REQUIRE(doc.has_value());
    const auto root = doc->Root();
    CHECK(root.GetString("type") == std::optional<std::string_view>{"event"});
    CHECK(root.GetString("event") == std::optional<std::string_view>{"patch"});
    CHECK(root.GetUint64("revision") == std::optional<std::uint64_t>{11});
    const auto patch = root.Find("patch");
    REQUIRE(patch.IsObject());
    CHECK(patch.GetString("kind") ==
          std::optional<std::string_view>{"hook_started"});
    CHECK(patch.GetString("hook_run_id") ==
          std::optional<std::string_view>{"hook_7"});
    CHECK(patch.GetString("event") ==
          std::optional<std::string_view>{"pre_tool_use"});
    CHECK(patch.GetString("tool_call_id") ==
          std::optional<std::string_view>{"tc-99"});
    CHECK(patch.GetString("name") ==
          std::optional<std::string_view>{"guard-bash"});
    CHECK(patch.GetString("source") == std::optional<std::string_view>{"user"});
    CHECK(patch.GetString("status_message") ==
          std::optional<std::string_view>{"Running safety guard"});
    CHECK(patch.GetString("status") ==
          std::optional<std::string_view>{"running"});
    CHECK(patch.GetUint64("duration_ms") == std::optional<std::uint64_t>{0});
    const auto entries = patch.Find("entries");
    REQUIRE(entries.IsArray());
    CHECK(entries.Size() == 1U);
    CHECK(entries.At(0).GetString("kind") ==
          std::optional<std::string_view>{"context"});
    CHECK(entries.At(0).GetString("text") ==
          std::optional<std::string_view>{"initial"});
  }

  // Host Protocol wire encoding for HookCompleted with all entry kinds.
  const std::string completed_line =
      pike::cli::EncodeHostPatchEvent(patches[1]);
  pike::test::AssertJsonLineSnakeCase(completed_line);
  {
    const auto doc = pike::json::ParseDoc(completed_line);
    REQUIRE(doc.has_value());
    const auto patch = doc->Root().Find("patch");
    REQUIRE(patch.IsObject());
    CHECK(patch.GetString("kind") ==
          std::optional<std::string_view>{"hook_completed"});
    CHECK(patch.GetString("hook_run_id") ==
          std::optional<std::string_view>{"hook_7"});
    CHECK(patch.GetString("status") ==
          std::optional<std::string_view>{"blocked"});
    CHECK(patch.GetUint64("duration_ms") == std::optional<std::uint64_t>{42});
    const auto entries = patch.Find("entries");
    REQUIRE(entries.IsArray());
    REQUIRE(entries.Size() == 5U);
    const std::vector<std::string_view> expected_kinds{
        "context", "feedback", "system_message", "warning", "error"};
    for (std::size_t i = 0; i < expected_kinds.size(); ++i) {
      CHECK(entries.At(i).GetString("kind") ==
            std::optional<std::string_view>{expected_kinds[i]});
      CHECK(entries.At(i).GetString("text").has_value());
    }
  }

  // Optional string fields omitted when empty (non-tool event).
  HookCompleted compact{};
  compact.hook_run_id = "hook_8";
  compact.event = "stop";
  compact.name = "stop-gate";
  compact.source = "project";
  compact.status = "completed";
  compact.duration_ms = 3;
  const std::string compact_line = pike::cli::EncodeHostPatchEvent(
      ReadModelPatch{.revision = 13, .payload = compact});
  pike::test::AssertJsonLineSnakeCase(compact_line);
  {
    const auto doc = pike::json::ParseDoc(compact_line);
    REQUIRE(doc.has_value());
    const auto patch = doc->Root().Find("patch");
    REQUIRE(patch.IsObject());
    CHECK(!patch.Find("tool_call_id"));
    CHECK(!patch.Find("status_message"));
    CHECK(patch.Find("entries").IsArray());
    CHECK(patch.GetString("source") ==
          std::optional<std::string_view>{"project"});
    CHECK(patch.GetString("status") ==
          std::optional<std::string_view>{"completed"});
  }

  // kKind strings exposed on wire match static constants.
  CHECK(std::string_view{HookStarted::kKind} == "hook_started");
  CHECK(std::string_view{HookCompleted::kKind} == "hook_completed");
}
