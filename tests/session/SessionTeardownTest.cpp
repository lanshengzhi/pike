#include "TestDsl.hpp"

#include "pike/session/ReadModel.hpp"
#include "pike/session/SessionCommand.hpp"
#include "pike/session/SessionCoordinator.hpp"

#include <memory>
#include <optional>
#include <string>
#include <variant>

namespace {

using namespace pike;
using namespace pike::ai;
using namespace pike::session;
using namespace pike::test;

TEST_CASE(
    "SessionCoordinator: destroyed from its own Read Model callback, it "
    "releases the session once the call unwinds") {
  EventLoop loop;
  TempDir ws;
  TempSessionDir sdir;
  tools::ToolPipeline pipe{loop, {.workspace_root = ws.Path()}};
  auto rt = ModelRuntime::CreateMock({.turns = {TextTurn("hello")}});
  std::unique_ptr<SessionCoordinator> c =
      OpenDurableSession(loop, rt, pipe, SessionOpenSpec::New({}, sdir.path()),
                         {.model = "mock-model"});
  REQUIRE(PromptSync(loop, *c, "persist the session").has_value());
  const std::string locator = c->Snapshot().session_locator;
  REQUIRE_FALSE(locator.empty());

  auto reopen = [&] {
    return SessionCoordinator::Open(
        loop, rt, pipe, {.model = "mock-model"},
        SessionOpenSpec::Open(locator, sdir.path()));
  };

  std::optional<ErrorCode> reopen_inside_callback;
  bool destroyed = false;
  ReadModelSubscription sub = c->Subscribe([&](const ReadModelEvent& event) {
    if (destroyed || !std::holds_alternative<ReadModelPatch>(event)) return;
    destroyed = true;
    c.reset();
    auto inside = reopen();
    reopen_inside_callback =
        inside.has_value() ? std::nullopt
                           : std::optional<ErrorCode>{inside.error().code};
  });

  SessionCoordinator* raw = c.get();
  (void)raw->Submit(SetSessionName{.name = "renamed"});

  REQUIRE(destroyed);
  // The Submit frame was still running inside the session, so it kept the
  // session file locked...
  CHECK(reopen_inside_callback == std::optional<ErrorCode>{ErrorCode::kBusy});
  // ...and released it as soon as Submit returned.
  auto after = reopen();
  REQUIRE(after.has_value());
  CHECK((*after)->Snapshot().session_name == "renamed");
}

}  // namespace
