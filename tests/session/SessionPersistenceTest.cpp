#include "JsonTestHelpers.hpp"
#include "SessionTestFixture.hpp"
#include "TempSessionDir.hpp"
#include "TestUtils.hpp"

#include <doctest/doctest.h>

#include <pike/ai/ModelRuntime.hpp>
#include <pike/session/ConversationRecord.hpp>
#include <pike/session/SessionCommand.hpp>
#include <pike/session/SessionCoordinator.hpp>
#include <pike/session/SessionDirectory.hpp>
#include <pike/support/EventLoop.hpp>
#include <pike/support/Json.hpp>
#include <pike/tools/CodemodeDetailsWire.hpp>
#include <pike/tools/ToolPipeline.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using pike::ai::MockScript;
using pike::ai::ModelRuntime;
using pike::session::SessionCommand;
using pike::session::SessionCoordinator;
using pike::session::SessionOpenSpec;
using pike::session::SubmitPrompt;
using pike::test::OpenDurableSession;
using pike::test::SubmitPromptAndWait;
using pike::test::TempDir;
using pike::test::TextTurn;

}  // namespace

TEST_CASE(
    "Persisted sessions survive reopen, support search and resolution, and "
    "stay lazily created until first commit") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::test::TempSessionDir session_dir;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  // Opening a fresh session does not write to disk until a turn commits.
  {
    auto idle_adapter = ModelRuntime::CreateMock(MockScript{});
    auto coord =
        OpenDurableSession(loop, idle_adapter, pipeline,
                           SessionOpenSpec::New("empty", session_dir.path()),
                           {.model = "mock-model"});
    const auto listed = pike::session::ListPersistedSessions(session_dir.path(),
                                                             workspace.Path());
    REQUIRE(listed.has_value());
    CHECK(listed->empty());
  }

  // Committing turns persists history; reopening replays it to the model.
  std::string locator;
  std::string session_id;
  {
    auto adapter = ModelRuntime::CreateMock(
        MockScript{.turns = {TextTurn("alpha reply")}});
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::New("alpha session", session_dir.path()),
        {.model = "mock-model"});
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"alpha question"})
                .has_value());
    session_id = coord->Snapshot().session_id;
    locator = coord->Snapshot().session_locator;
    CHECK(!locator.empty());
    CHECK(std::filesystem::is_regular_file(locator));
  }

  // Listing, searching, and resolving find the committed session.
  const auto listed = pike::session::ListPersistedSessions(session_dir.path(),
                                                           workspace.Path());
  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].session_id == session_id);
  CHECK((*listed)[0].title == "alpha session");

  const auto hits = pike::session::SearchPersistedSessions(
      "alpha question", /*all_workspaces=*/false, /*limit=*/10,
      workspace.Path(), session_dir.path());
  REQUIRE(hits.has_value());
  REQUIRE(!hits->empty());
  CHECK((*hits)[0].session_id == session_id);

  const auto resolved = pike::session::ResolveSessionPath(
      session_id.substr(0, 8), workspace.Path(), session_dir.path());
  REQUIRE(resolved.has_value());
  CHECK(resolved->session_id == session_id);
  CHECK(resolved->path == locator);

  // Reopening replays the persisted history in the next InferenceRequest.
  {
    auto adapter =
        ModelRuntime::CreateMock(MockScript{.turns = {TextTurn("beta reply")}});
    auto coord =
        OpenDurableSession(loop, adapter, pipeline,
                           SessionOpenSpec::Open(locator, session_dir.path()),
                           {.model = "mock-model"});
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"beta question"})
                .has_value());
    REQUIRE(adapter.Inference().RecordedRequests().size() == 1);
    CHECK(adapter.Inference().RecordedRequests()[0].messages.size() == 3);
    CHECK(adapter.Inference().RecordedRequests()[0].messages[0].content ==
          "alpha question");
    CHECK(adapter.Inference().RecordedRequests()[0].messages[1].content ==
          "alpha reply");
    CHECK(adapter.Inference().RecordedRequests()[0].messages[2].content ==
          "beta question");
  }
}

TEST_CASE(
    "Reopening a session with a truncated trailing JSONL line recovers cleanly "
    "without losing prior turns") {
  pike::EventLoop loop;
  TempDir workspace;
  pike::test::TempSessionDir session_dir;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};

  std::string locator;
  {
    auto adapter = ModelRuntime::CreateMock(
        MockScript{.turns = {TextTurn("saved answer")}});
    auto coord =
        OpenDurableSession(loop, adapter, pipeline,
                           SessionOpenSpec::New("crash", session_dir.path()),
                           {.model = "mock-model"});
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"saved prompt"})
                .has_value());
    locator = coord->Snapshot().session_locator;
  }

  // Simulate a mid-write crash leaving an incomplete JSON line at EOF.
  {
    std::ofstream out(locator, std::ios::app);
    out << R"({"type":"message","id":"partial-crash","message":{"role":"user")";
  }

  auto adapter = ModelRuntime::CreateMock(
      MockScript{.turns = {TextTurn("after recovery")}});
  auto coord =
      OpenDurableSession(loop, adapter, pipeline,
                         SessionOpenSpec::Open(locator, session_dir.path()),
                         {.model = "mock-model"});
  REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"next prompt"})
              .has_value());
  REQUIRE(adapter.Inference().RecordedRequests().size() == 1);
  CHECK(adapter.Inference().RecordedRequests()[0].messages.size() == 3);
  CHECK(adapter.Inference().RecordedRequests()[0].messages[0].content ==
        "saved prompt");
  CHECK(adapter.Inference().RecordedRequests()[0].messages[1].content ==
        "saved answer");
  CHECK(adapter.Inference().RecordedRequests()[0].messages[2].content ==
        "next prompt");
}

TEST_CASE("SessionDirectory validates session IDs and isolates workspaces") {
  CHECK(pike::session::IsValidSessionId("abc-123_def.0"));
  CHECK_FALSE(pike::session::IsValidSessionId(""));
  CHECK_FALSE(pike::session::IsValidSessionId("../escape"));
  CHECK_FALSE(pike::session::IsValidSessionId("-leading-dash"));

  pike::EventLoop loop;
  TempDir ws_a;
  TempDir ws_b;
  pike::test::TempSessionDir root_dir;
  pike::tools::ToolPipeline pipe_a{loop, {.workspace_root = ws_a.Path()}};
  pike::tools::ToolPipeline pipe_b{loop, {.workspace_root = ws_b.Path()}};

  auto a1 = ModelRuntime::CreateMock(MockScript{.turns = {TextTurn("ok a")}});
  auto ca = OpenDurableSession(loop, a1, pipe_a,
                               SessionOpenSpec::New("ws-a", root_dir.path()),
                               {.model = "mock-model"});
  REQUIRE(SubmitPromptAndWait(loop, *ca, SubmitPrompt{"in a"}).has_value());

  auto a2 = ModelRuntime::CreateMock(MockScript{.turns = {TextTurn("ok b")}});
  auto cb = OpenDurableSession(loop, a2, pipe_b,
                               SessionOpenSpec::New("ws-b", root_dir.path()),
                               {.model = "mock-model"});
  REQUIRE(SubmitPromptAndWait(loop, *cb, SubmitPrompt{"in b"}).has_value());

  const auto only_a =
      pike::session::ListPersistedSessions(root_dir.path(), ws_a.Path());
  REQUIRE(only_a.has_value());
  REQUIRE(only_a->size() == 1);
  CHECK((*only_a)[0].title == "ws-a");

  const auto all = pike::session::ListAllPersistedSessions(root_dir.path());
  REQUIRE(all.has_value());
  CHECK(all->size() == 2);
}

TEST_CASE(
    "ListPersistedSessions does not create a directory that never "
    "existed") {
  pike::test::TempSessionDir temp;
  REQUIRE(!temp.path().empty());
  const std::string path = temp.path();

  std::error_code ec;
  const auto listed = pike::session::ListPersistedSessions(path);
  REQUIRE(listed.has_value());
  CHECK(listed->empty());
  CHECK(!std::filesystem::exists(path, ec));
}

TEST_CASE(
    "ListPersistedSessions lists JSONL sessions inside a "
    "read-only directory") {
  if (::geteuid() == 0) {
    return;
  }
  pike::test::TempSessionDir temp;
  REQUIRE_FALSE(temp.path().empty());
  TempDir workspace;
  pike::EventLoop loop;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  auto adapter =
      ModelRuntime::CreateMock(MockScript{.turns = {TextTurn("reply")}});
  auto coordinator = OpenDurableSession(loop, adapter, pipeline,
                                        SessionOpenSpec::New("", temp.path()),
                                        {.model = "mock-model"});
  REQUIRE(SubmitPromptAndWait(loop, *coordinator, SubmitPrompt{"first prompt"})
              .has_value());
  coordinator.reset();

  REQUIRE(::chmod(temp.path().c_str(), 0555) == 0);
  const auto listed =
      pike::session::ListPersistedSessions(temp.path(), workspace.Path());
  REQUIRE(::chmod(temp.path().c_str(), 0755) == 0);

  REQUIRE(listed.has_value());
  REQUIRE(listed->size() == 1);
  CHECK((*listed)[0].title == "first prompt");
}

TEST_CASE(
    "Persisted sessions preserve body-free Script Execution details across "
    "save and reopen") {
  using pike::ai::FinishReason;
  using pike::ai::MockTurn;
  using pike::ai::StreamFinished;
  using pike::ai::TextDelta;
  using pike::ai::ToolCall;
  using pike::session::ToolExecutionRecord;
  using pike::tools::codemode::CodemodeDetailsWire;

  pike::EventLoop loop;
  TempDir workspace;
  pike::test::TempSessionDir session_dir;
  const std::string artifacts_dir = workspace.Path() + "/artifacts";
  pike::test::WriteFile(workspace.Path() + "/fixture.txt",
                        "SENSITIVE_DISK_BODY_DATA");
  pike::tools::ToolPipeline pipeline{
      loop,
      {.workspace_root = workspace.Path(), .artifacts_dir = artifacts_dir}};

  const std::string cm_args = pike::json::Write(pike::json::Value::MakeObject({
      {"code",
       "const f = await tools.read({ path: 'fixture.txt' });\n"
       "const lines = [];\n"
       "for (let i = 1; i <= 2500; ++i) {\n"
       "  lines.push('PERSIST-LINE-' + String(i).padStart(4, '0'));\n"
       "}\n"
       "return f.trim() + '\\n' + lines.join('\\n');\n"},
  }));

  std::string locator;
  CodemodeDetailsWire original_details{};
  {
    MockScript script;
    script.turns = {
        MockTurn{
            .events = {ToolCall{.index = 0,
                                .id = "cm_persist_1",
                                .name = "codemode",
                                .arguments = cm_args},
                       StreamFinished{.reason = FinishReason::kToolCalls}}},
        MockTurn{.events = {TextDelta{.text = "persisted-codemode-reply"},
                            StreamFinished{.reason = FinishReason::kStop}}},
    };
    auto adapter = ModelRuntime::CreateMock(std::move(script));
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::New("codemode persistence", session_dir.path()),
        {.model = "mock-model"});
    REQUIRE(SubmitPromptAndWait(loop, *coord, SubmitPrompt{"run codemode"})
                .has_value());
    locator = coord->Snapshot().session_locator;
    REQUIRE_FALSE(locator.empty());

    const ToolExecutionRecord* cm_rec = nullptr;
    for (const auto& entry : coord->Snapshot().records) {
      if (const auto* tr = std::get_if<ToolExecutionRecord>(&entry.record)) {
        if (tr->tool_call_id == "cm_persist_1") {
          cm_rec = tr;
        }
      }
    }
    REQUIRE(cm_rec != nullptr);
    CHECK(cm_rec->details_json.find("SENSITIVE_DISK_BODY_DATA") ==
          std::string::npos);
    CHECK(cm_rec->details_json.find("PERSIST-LINE-0001") == std::string::npos);
    original_details =
        pike::test::ParseCodemodeDetailsJson(cm_rec->details_json);
    CHECK(original_details.script_stop == "completed");
    CHECK(original_details.truncated);
    CHECK(original_details.total_lines >= 2500U);
    CHECK(original_details.budget_used.lines > 0U);
    CHECK(original_details.budget_used.chars > 0U);
    CHECK(original_details.budget_used.est_tokens > 0U);
    REQUIRE(original_details.spill_path.has_value());
    CHECK_FALSE(original_details.spill_path->empty());
    CHECK(original_details.nested_calls_total == 1U);
    CHECK(original_details.nested_calls_ok == 1U);
    REQUIRE(original_details.calls.size() == 1U);
    CHECK(original_details.calls[0].name == "read");
    CHECK(original_details.calls[0].status == "ok");
  }

  // Reopen the JSONL session from disk and verify exact CodemodeDetailsWire
  // restoration.
  {
    auto adapter = ModelRuntime::CreateMock(MockScript{});
    auto reopened =
        OpenDurableSession(loop, adapter, pipeline,
                           SessionOpenSpec::Open(locator, session_dir.path()),
                           {.model = "mock-model"});
    const ToolExecutionRecord* cm_rec = nullptr;
    for (const auto& entry : reopened->Snapshot().records) {
      if (const auto* tr = std::get_if<ToolExecutionRecord>(&entry.record)) {
        if (tr->tool_call_id == "cm_persist_1") {
          cm_rec = tr;
        }
      }
    }
    REQUIRE(cm_rec != nullptr);
    CHECK(cm_rec->details_json.find("SENSITIVE_DISK_BODY_DATA") ==
          std::string::npos);
    CHECK(cm_rec->details_json.find("PERSIST-LINE-0001") == std::string::npos);
    const CodemodeDetailsWire restored_details =
        pike::test::ParseCodemodeDetailsJson(cm_rec->details_json);
    CHECK(restored_details == original_details);
  }
}

TEST_CASE(
    "Persisted sessions preserve ASCII control characters verbatim across save "
    "and reopen") {
  using pike::ai::FinishReason;
  using pike::ai::MockTurn;
  using pike::ai::StreamFinished;
  using pike::ai::TextDelta;
  using pike::session::AssistantTurnRecord;
  using pike::session::UserPromptRecord;

  pike::EventLoop loop;
  TempDir workspace;
  pike::test::TempSessionDir session_dir;

  using namespace std::string_literals;
  pike::tools::ToolPipeline pipeline{loop,
                                     {.workspace_root = workspace.Path()}};
  const std::string prompt_with_controls =
      "Inspect \x1b[31mred\x1b[0m\x07\x01\0tail"s;
  const std::string reply_with_controls = "Reply \x1b]52;c;abc\x07\x02\0done"s;
  std::string locator;

  {
    MockScript script;
    script.turns = {
        MockTurn{.events = {TextDelta{.text = reply_with_controls},
                            StreamFinished{.reason = FinishReason::kStop}}}};
    auto adapter = ModelRuntime::CreateMock(std::move(script));
    auto coord = OpenDurableSession(
        loop, adapter, pipeline,
        SessionOpenSpec::New("control escape persistence", session_dir.path()),
        {.model = "mock-model"});
    locator = coord->Snapshot().session_locator;
    REQUIRE(
        SubmitPromptAndWait(loop, *coord, SubmitPrompt{prompt_with_controls})
            .has_value());
  }

  {
    auto adapter = ModelRuntime::CreateMock(MockScript{});
    auto reopened =
        OpenDurableSession(loop, adapter, pipeline,
                           SessionOpenSpec::Open(locator, session_dir.path()),
                           {.model = "mock-model"});
    std::string restored_prompt;
    std::string restored_reply;
    for (const auto& entry : reopened->Snapshot().records) {
      if (const auto* u = std::get_if<UserPromptRecord>(&entry.record)) {
        restored_prompt = u->text;
      } else if (const auto* a =
                     std::get_if<AssistantTurnRecord>(&entry.record)) {
        restored_reply = a->text;
      }
    }
    CHECK(restored_prompt == prompt_with_controls);
    CHECK(restored_reply == reply_with_controls);
  }
}
